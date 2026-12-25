#include "models/kube_models.hpp"
#include "models/resources.hpp"
#include "models/probe.hpp"
#include "osal/system.hpp"
#include <random>
#include <cstdio>
#if defined(ESP_PLATFORM)
#include "esp_random.h"
#endif

#include <cctype>
#include <charconv>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <stdexcept>
#include <algorithm>

namespace kube32::models {

// =============================================================================
// JsonValue Methods
// =============================================================================

JsonValue::JsonValue() = default;
JsonValue::JsonValue(JsonType t) { reset(t); }
JsonValue::JsonValue(const JsonValue&) = default;
JsonValue::JsonValue(JsonValue&&) noexcept = default;
JsonValue& JsonValue::operator=(const JsonValue&) = default;
JsonValue& JsonValue::operator=(JsonValue&&) noexcept = default;
JsonValue::~JsonValue() = default;

JsonValue jstr(std::string_view text) {
    JsonValue out(JsonType::String);
    if (!text.empty()) out.mutable_string().assign(text);
    return out;
}

JsonValue jnum(double value) {
    JsonValue out;
    out.set_number(value);
    return out;
}

JsonValue jbool(bool value) {
    JsonValue out;
    out.set_bool(value);
    return out;
}

void JsonValue::reset(JsonType t) {
    switch (t) {
        case JsonType::Null: value_.emplace<std::monostate>(); break;
        case JsonType::Boolean: value_.emplace<bool>(); break;
        case JsonType::Number: value_.emplace<double>(); break;
        case JsonType::String: value_.emplace<std::string>(); break;
        case JsonType::Array: value_.emplace<Array>(); break;
        case JsonType::Object: value_.emplace<Object>(); break;
    }
}

void JsonValue::set_number(double value) { value_ = value; }
void JsonValue::set_bool(bool value) { value_ = value; }
std::string& JsonValue::mutable_string() { return std::get<std::string>(value_); }
JsonValue::Array& JsonValue::mutable_items() { return std::get<Array>(value_); }
JsonValue::Object& JsonValue::mutable_members() { return std::get<Object>(value_); }

bool JsonValue::boolean() const {
    const auto* v = std::get_if<bool>(&value_);
    return v && *v;
}
double JsonValue::number() const {
    const auto* v = std::get_if<double>(&value_);
    return v ? *v : 0;
}
const std::string& JsonValue::string() const & {
    static const std::string empty;
    const auto* v = std::get_if<std::string>(&value_);
    return v ? *v : empty;
}
const JsonValue::Array& JsonValue::items() const & {
    static const Array empty;
    const auto* v = std::get_if<Array>(&value_);
    return v ? *v : empty;
}
const JsonValue::Object& JsonValue::members() const & {
    static const Object empty;
    const auto* v = std::get_if<Object>(&value_);
    return v ? *v : empty;
}

const JsonValue* JsonValue::get(std::string_view key) const {
    if (const auto* fields = std::get_if<Object>(&value_)) {
        for (const auto& kv : *fields) if (kv.first == key) return &kv.second;
    }
    return nullptr;
}

JsonValue* JsonValue::get_mut(std::string_view key) {
    if (auto* fields = std::get_if<Object>(&value_)) {
        for (auto& kv : *fields) if (kv.first == key) return &kv.second;
    }
    return nullptr;
}

void JsonValue::set(std::string_view key, JsonValue val) {
    if (!is_object()) {
        // The key can be a view into the value we are about to replace.
        Object fields;
        fields.emplace_back(key, std::move(val));
        value_ = std::move(fields);
        return;
    }
    auto& fields = mutable_members();
    for (auto& kv : fields) {
        if (kv.first == key) {
            kv.second = std::move(val);
            return;
        }
    }
    fields.emplace_back(key, std::move(val));
}

bool JsonValue::remove(std::string_view key) {
    if (!is_object()) return false;
    auto& fields = mutable_members();
    for (auto it = fields.begin(); it != fields.end(); ++it) {
        if (it->first == key) {
            fields.erase(it);
            return true;
        }
    }
    return false;
}

std::string JsonValue::get_string(std::string_view key, std::string_view def) const {
    const JsonValue* v = get(key);
    if (v && v->is_string()) return v->string();
    return std::string(def);
}

int64_t JsonValue::get_int(std::string_view key, int64_t def) const {
    const JsonValue* v = get(key);
    if (!v || !v->is_number()) return def;
    const double n = v->number();
    if (std::isnan(n)) return def;
    // Numbers outside int64_t clamp to its range: casting them is undefined.
    if (n >= 9223372036854775808.0) return INT64_MAX;
    if (n < -9223372036854775808.0) return INT64_MIN;
    return static_cast<int64_t>(n);
}

bool JsonValue::get_bool(std::string_view key, bool def) const {
    const JsonValue* v = get(key);
    if (v && v->is_bool()) return v->boolean();
    return def;
}

static void escape_json_string(std::string_view s, std::string& out) {
    static constexpr char kHex[] = "0123456789abcdef";
    out.push_back('"');
    size_t run = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        const unsigned char uc = static_cast<unsigned char>(c);
        if (uc >= 0x20 && c != '"' && c != '\\') continue;
        if (i > run) out.append(s.data() + run, i - run);
        switch (c) {
            case '"': out.append("\\\"", 2); break;
            case '\\': out.append("\\\\", 2); break;
            case '\b': out.append("\\b", 2); break;
            case '\f': out.append("\\f", 2); break;
            case '\n': out.append("\\n", 2); break;
            case '\r': out.append("\\r", 2); break;
            case '\t': out.append("\\t", 2); break;
            default: {
                char buf[6] = {'\\', 'u', '0', '0', kHex[(uc >> 4) & 0x0F], kHex[uc & 0x0F]};
                out.append(buf, 6);
                break;
            }
        }
        run = i + 1;
    }
    if (run < s.size()) out.append(s.data() + run, s.size() - run);
    out.push_back('"');
}

// Bytes escape_json_string() appends for `s`
static size_t escaped_size(std::string_view s) {
    size_t n = 2 + s.size();
    for (char c : s) {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (uc >= 0x20 && c != '"' && c != '\\') continue;
        switch (c) {
            case '"': case '\\': case '\b': case '\f': case '\n': case '\r': case '\t': n += 1; break;
            default: n += 5; break;
        }
    }
    return n;
}

static size_t format_number(double v, char* buf, size_t cap) {
    if (v >= -9223372036854775808.0 && v < 9223372036854775808.0 && v == std::trunc(v)) {
        const auto res = std::to_chars(buf, buf + cap, static_cast<long long>(v));
        if (res.ec == std::errc{}) return static_cast<size_t>(res.ptr - buf);
    }
    // A resource amount must have the same value after admission,
    // storage and a later parse by the scheduler or kubelet.
    const int n = snprintf(buf, cap, "%.17g", v);
    return n > 0 ? static_cast<size_t>(n) : 0;
}

// The text is written into one string, sized first: a document costs one
// allocation, not one per member and level
static size_t serialized_size(const JsonValue& v, bool pretty, int level) {
    switch (v.type()) {
        case JsonType::Null: return 4;
        case JsonType::Boolean: return v.boolean() ? 4 : 5;
        case JsonType::Number: {
            char buf[64];
            return format_number(v.number(), buf, sizeof(buf));
        }
        case JsonType::String: return escaped_size(v.string());
        case JsonType::Array: {
            if (v.items().empty()) return 2;
            size_t n = 2 + (v.items().size() - 1);
            if (pretty) n += 1 + v.items().size() * (1 + (level + 1) * 2) + level * 2;
            for (const auto& item : v.items()) n += serialized_size(item, pretty, level + 1);
            return n;
        }
        case JsonType::Object: {
            if (v.members().empty()) return 2;
            size_t n = 2 + (v.members().size() - 1) + v.members().size();
            if (pretty) n += 1 + v.members().size() * (2 + (level + 1) * 2) + level * 2;
            for (const auto& kv : v.members()) n += escaped_size(kv.first) + serialized_size(kv.second, pretty, level + 1);
            return n;
        }
    }
    return 0;
}

static void write_json(const JsonValue& v, std::string& out, bool pretty, int level) {
    auto indent = [&](int l) { if (pretty) out.append(static_cast<size_t>(l) * 2, ' '); };
    switch (v.type()) {
        case JsonType::Null:
            out += "null";
            break;
        case JsonType::Boolean:
            out += v.boolean() ? "true" : "false";
            break;
        case JsonType::Number: {
            char buf[64];
            out.append(buf, format_number(v.number(), buf, sizeof(buf)));
            break;
        }
        case JsonType::String:
            escape_json_string(v.string(), out);
            break;
        case JsonType::Array:
            if (v.items().empty()) {
                out += "[]";
                break;
            }
            out += '[';
            if (pretty) out += '\n';
            for (size_t i = 0; i < v.items().size(); ++i) {
                indent(level + 1);
                write_json(v.items()[i], out, pretty, level + 1);
                if (i + 1 < v.items().size()) out += ',';
                if (pretty) out += '\n';
            }
            indent(level);
            out += ']';
            break;
        case JsonType::Object:
            if (v.members().empty()) {
                out += "{}";
                break;
            }
            out += '{';
            if (pretty) out += '\n';
            for (size_t i = 0; i < v.members().size(); ++i) {
                indent(level + 1);
                escape_json_string(v.members()[i].first, out);
                out += ':';
                if (pretty) out += ' ';
                write_json(v.members()[i].second, out, pretty, level + 1);
                if (i + 1 < v.members().size()) out += ',';
                if (pretty) out += '\n';
            }
            indent(level);
            out += '}';
            break;
    }
}

size_t compact_json_size(const JsonValue& value) { return serialized_size(value, false, 0); }

namespace {
inline uint64_t fnv_mix_byte(uint64_t h, uint8_t b) {
    return (h ^ b) * 1099511628211ULL;
}
inline uint64_t fnv_mix_bytes(uint64_t h, const void* p, size_t n) {
    const auto* b = static_cast<const uint8_t*>(p);
    for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 1099511628211ULL;
    return h;
}
inline uint64_t fnv_mix_u64(uint64_t h, uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        h = (h ^ static_cast<uint8_t>(v & 0xFFu)) * 1099511628211ULL;
        v >>= 8;
    }
    return h;
}
} // namespace

uint64_t hash_json(uint64_t h, const JsonValue& v) {
    h = fnv_mix_byte(h, static_cast<uint8_t>(v.type()));
    switch (v.type()) {
        case JsonType::Null:
            break;
        case JsonType::Boolean:
            h = fnv_mix_byte(h, v.boolean() ? 1 : 0);
            break;
        case JsonType::Number: {
            double d = v.number();
            if (d == 0.0) d = 0.0; // canonicalize -0.0
            uint64_t bits = 0;
            std::memcpy(&bits, &d, sizeof(bits));
            h = fnv_mix_u64(h, bits);
            break;
        }
        case JsonType::String: {
            const auto& s = v.string();
            h = fnv_mix_u64(h, s.size());
            h = fnv_mix_bytes(h, s.data(), s.size());
            break;
        }
        case JsonType::Array:
            for (const auto& item : v.items()) {
                h = fnv_mix_byte(h, 0x01);
                h = hash_json(h, item);
            }
            h = fnv_mix_byte(h, 0x00);
            break;
        case JsonType::Object:
            for (const auto& kv : v.members()) {
                h = fnv_mix_byte(h, 0x01);
                h = fnv_mix_u64(h, kv.first.size());
                h = fnv_mix_bytes(h, kv.first.data(), kv.first.size());
                h = hash_json(h, kv.second);
            }
            h = fnv_mix_byte(h, 0x00);
            break;
    }
    return fnv_mix_byte(h, 0xFF);
}

std::string JsonValue::to_string(bool pretty, int indent_level) const {
    switch (type()) {
        case JsonType::Null:
            return "null";
        case JsonType::Boolean:
            return boolean() ? "true" : "false";
        case JsonType::Number: {
            char buf[64];
            return std::string(buf, format_number(number(), buf, sizeof(buf)));
        }
        case JsonType::String: {
            std::string out;
            out.reserve(escaped_size(string()));
            escape_json_string(string(), out);
            return out;
        }
        case JsonType::Array:
            if (items().empty()) return "[]";
            break;
        case JsonType::Object:
            if (members().empty()) return "{}";
            break;
    }
    std::string out;
    out.reserve(serialized_size(*this, pretty, indent_level));
    write_json(*this, out, pretty, indent_level);
    return out;
}

// =============================================================================
// RFC 8259 Strict JSON Parser
// =============================================================================

class StrictJsonParser {
public:
    static constexpr size_t MAX_RECURSION_DEPTH = 32;

    explicit StrictJsonParser(std::string_view input) : input_(input), pos_(0), depth_(0) {}

    bool parse(JsonValue& out, std::string& err) {
        skip_whitespace();
        if (pos_ >= input_.size()) {
            err = "empty body";
            return false;
        }

        if (!parse_value(out, err)) {
            return false;
        }

        skip_whitespace();
        if (pos_ < input_.size()) {
            err = "unexpected trailing characters";
            return false;
        }
        return true;
    }

private:
    struct DepthGuard {
        size_t& d_;
        explicit DepthGuard(size_t& d) : d_(d) { ++d_; }
        ~DepthGuard() { --d_; }
    };

    void skip_whitespace() {
        while (pos_ < input_.size()) {
            char c = input_[pos_];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                pos_++;
            } else {
                break;
            }
        }
    }

    char peek() const {
        if (pos_ < input_.size()) return input_[pos_];
        return '\0';
    }

    char get() {
        if (pos_ < input_.size()) return input_[pos_++];
        return '\0';
    }

    bool parse_value(JsonValue& val, std::string& err) {
        if (depth_ >= MAX_RECURSION_DEPTH) {
            err = "maximum JSON nesting depth exceeded";
            return false;
        }
        DepthGuard guard(depth_);

        skip_whitespace();
        if (pos_ >= input_.size()) {
            err = "unexpected end of input";
            return false;
        }

        char c = peek();
        if (c == '{') return parse_object(val, err);
        if (c == '[') return parse_array(val, err);
        if (c == '"') {
            val.reset(JsonType::String);
            return parse_string(val.mutable_string(), err);
        }
        if (c == 't' || c == 'f') return parse_bool(val, err);
        if (c == 'n') return parse_null(val, err);
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) return parse_number(val, err);

        err = std::string("invalid character: '") + c + "'";
        return false;
    }

    bool parse_object(JsonValue& val, std::string& err) {
        get(); // consume '{'
        val.reset(JsonType::Object);

        skip_whitespace();
        if (peek() == '}') {
            get();
            return true;
        }

        while (pos_ < input_.size()) {
            skip_whitespace();
            if (peek() != '"') {
                err = "expected string key in object";
                return false;
            }

            std::string key;
            if (!parse_string(key, err)) return false;

            skip_whitespace();
            if (peek() != ':') {
                err = "expected ':' after key in object";
                return false;
            }
            get(); // consume ':'

            JsonValue item_val;
            if (!parse_value(item_val, err)) return false;

            val.mutable_members().emplace_back(std::move(key), std::move(item_val));

            skip_whitespace();
            if (peek() == '}') {
                get();
                return true;
            } else if (peek() == ',') {
                get(); // consume ','
                skip_whitespace();
                // Prohibit trailing comma: {"a": "b",}
                if (peek() == '}') {
                    err = "trailing comma in object";
                    return false;
                }
            } else {
                err = "expected ',' or '}' in object";
                return false;
            }
        }

        err = "unclosed object brace";
        return false;
    }

    bool parse_array(JsonValue& val, std::string& err) {
        get(); // consume '['
        val.reset(JsonType::Array);

        skip_whitespace();
        if (peek() == ']') {
            get();
            return true;
        }

        while (pos_ < input_.size()) {
            JsonValue item_val;
            if (!parse_value(item_val, err)) return false;

            val.mutable_items().push_back(std::move(item_val));

            skip_whitespace();
            if (peek() == ']') {
                get();
                return true;
            } else if (peek() == ',') {
                get(); // consume ','
                skip_whitespace();
                // Prohibit trailing comma: [1, 2,]
                if (peek() == ']') {
                    err = "trailing comma in array";
                    return false;
                }
            } else {
                err = "expected ',' or ']' in array";
                return false;
            }
        }

        err = "unclosed array bracket";
        return false;
    }

    bool hex_quad(uint32_t& value) {
        if (input_.size() - pos_ < 4) return false;
        const auto* p = input_.data() + pos_;
        const auto converted = std::from_chars(p, p + 4, value, 16);
        if (converted.ec != std::errc{} || converted.ptr != p + 4) return false;
        pos_ += 4;
        return true;
    }

    // JSON escapes encode UTF-16 code units. Decode a pair before emitting
    // any bytes so an unpaired surrogate cannot enter the object store.
    bool append_unicode(std::string& out) {
        uint32_t code;
        if (!hex_quad(code)) return false;
        if (code >= 0xd800 && code <= 0xdbff) {
            if (input_.substr(pos_, 2) != "\\u") return false;
            pos_ += 2;
            uint32_t low;
            if (!hex_quad(low) || low < 0xdc00 || low > 0xdfff) return false;
            code = 0x10000 + ((code - 0xd800) << 10) + (low - 0xdc00);
        } else if (code >= 0xdc00 && code <= 0xdfff) return false;

        if (code < 0x80) {
            out.push_back(static_cast<char>(code));
            return true;
        }
        if (code < 0x800) {
            out.push_back(static_cast<char>(0xc0 | (code >> 6)));
        } else {
            if (code < 0x10000) {
                out.push_back(static_cast<char>(0xe0 | (code >> 12)));
            } else {
                out.push_back(static_cast<char>(0xf0 | (code >> 18)));
                out.push_back(static_cast<char>(0x80 | ((code >> 12) & 0x3f)));
            }
            out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3f)));
        }
        out.push_back(static_cast<char>(0x80 | (code & 0x3f)));
        return true;
    }

    bool parse_string(std::string& out, std::string& err) {
        get(); // opening quote
        out.clear();
        // The text decodes to at most its raw length: the string is
        // allocated once, at that size, not grown a character at a time
        size_t end = pos_;
        bool escapes = false;
        bool control = false;
        while (end < input_.size() && input_[end] != '"') {
            if (input_[end] == '\\') {
                escapes = true;
                end += 2;
                continue;
            }
            if (static_cast<unsigned char>(input_[end]) < 0x20) control = true;
            ++end;
        }
        if (end < input_.size() && !control) {
            if (!escapes) {
                out.assign(input_.data() + pos_, end - pos_);
                pos_ = end + 1;
                return true;
            }
            out.reserve(end - pos_);
        }

        while (pos_ < input_.size()) {
            char c = get();
            if (c == '"') {
                return true;
            }
            if (c == '\\') {
                if (pos_ >= input_.size()) {
                    err = "unterminated escape sequence in string";
                    return false;
                }
                char esc = get();
                switch (esc) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u':
                        if (!append_unicode(out)) {
                            err = "invalid Unicode escape or surrogate pair";
                            return false;
                        }
                        break;
                    default:
                        err = std::string("invalid escape character '\\") + esc + "'";
                        return false;
                }
            } else if (static_cast<unsigned char>(c) < 0x20) {
                err = "control character inside unescaped string";
                return false;
            } else {
                out.push_back(c);
            }
        }

        err = "unterminated string";
        return false;
    }

    bool parse_number(JsonValue& val, std::string& err) {
        size_t start = pos_;
        const bool negative = (peek() == '-');
        if (negative) pos_++;

        if (pos_ >= input_.size()) {
            err = "invalid number format";
            return false;
        }

        if (peek() == '0') {
            pos_++;
        } else if (std::isdigit(static_cast<unsigned char>(peek()))) {
            while (pos_ < input_.size() && std::isdigit(static_cast<unsigned char>(peek()))) {
                pos_++;
            }
        } else {
            err = "invalid number format";
            return false;
        }

        bool has_frac_or_exp = false;
        if (peek() == '.') {
            has_frac_or_exp = true;
            pos_++;
            if (pos_ >= input_.size() || !std::isdigit(static_cast<unsigned char>(peek()))) {
                err = "invalid fraction in number";
                return false;
            }
            while (pos_ < input_.size() && std::isdigit(static_cast<unsigned char>(peek()))) {
                pos_++;
            }
        }

        if (peek() == 'e' || peek() == 'E') {
            has_frac_or_exp = true;
            pos_++;
            if (peek() == '+' || peek() == '-') pos_++;
            if (pos_ >= input_.size() || !std::isdigit(static_cast<unsigned char>(peek()))) {
                err = "invalid exponent in number";
                return false;
            }
            while (pos_ < input_.size() && std::isdigit(static_cast<unsigned char>(peek()))) {
                pos_++;
            }
        }

        const size_t len = pos_ - start;
        const size_t digits = len - (negative ? 1 : 0);
        // Any decimal integer with <= 15 digits is exact in IEEE-754 double (< 2^53).
        if (!has_frac_or_exp && digits <= 15 && !(negative && digits == 1 && input_[start + 1] == '0')) {
            int64_t iv = 0;
            const char* p = input_.data() + start;
            const auto res = std::from_chars(p, p + len, iv);
            if (res.ec == std::errc{} && res.ptr == p + len) {
                val.set_number(static_cast<double>(iv));
                return true;
            }
        }

        char num_buf[64];
        std::string num_str;
        const char* num_cstr = nullptr;
        if (len < sizeof(num_buf)) {
            std::memcpy(num_buf, input_.data() + start, len);
            num_buf[len] = '\0';
            num_cstr = num_buf;
        } else {
            num_str.assign(input_.data() + start, len);
            num_cstr = num_str.c_str();
        }
        char* end_p = nullptr;
        errno = 0;
        double d = std::strtod(num_cstr, &end_p);
        if (!std::isfinite(d) || (d == 0 && errno == ERANGE) || *end_p) {
            err = "number outside supported range";
            return false;
        }
        val.set_number(d);
        return true;
    }

    bool parse_bool(JsonValue& val, std::string& err) {
        if (input_.substr(pos_).rfind("true", 0) == 0) {
            pos_ += 4;
            val.set_bool(true);
            return true;
        }
        if (input_.substr(pos_).rfind("false", 0) == 0) {
            pos_ += 5;
            val.set_bool(false);
            return true;
        }
        err = "invalid boolean literal";
        return false;
    }

    bool parse_null(JsonValue& val, std::string& err) {
        if (input_.substr(pos_).rfind("null", 0) == 0) {
            pos_ += 4;
            val.reset(JsonType::Null);
            return true;
        }
        err = "invalid null literal";
        return false;
    }

    std::string_view input_;
    size_t pos_{0};
    size_t depth_{0};
};

bool parse_json(std::string_view input, JsonValue& out_value, std::string& out_error) {
    StrictJsonParser parser(input);
    return parser.parse(out_value, out_error);
}

void merge_json(JsonValue& target, const JsonValue& patch) {
    if (patch.type() != JsonType::Object) {
        target = patch;
        return;
    }
    if (!target.is_object()) target.reset(JsonType::Object);

    for (const auto& kv : patch.members()) {
        if (kv.second.is_null()) {
            target.remove(kv.first);
            continue;
        }
        JsonValue* existing = target.get_mut(kv.first);
        if (existing) {
            if (existing->type() == JsonType::Object && kv.second.type() == JsonType::Object) {
                merge_json(*existing, kv.second);
            } else {
                *existing = kv.second;
            }
        } else {
            JsonValue fresh;
            merge_json(fresh, kv.second);   // drops nulls inside a new member
            target.set(kv.first, std::move(fresh));
        }
    }
}

namespace {

constexpr std::string_view kSetElementOrder = "$setElementOrder/";
constexpr std::string_view kDeleteFromPrimitiveList = "$deleteFromPrimitiveList/";

bool starts_with(const std::string& s, std::string_view prefix) {
    return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

bool is_directive(const std::string& key) {
    return key == "$patch" || key == "$retainKeys" || starts_with(key, kSetElementOrder) || starts_with(key, kDeleteFromPrimitiveList);
}

// A patch value without its directives, for members the target does not have
JsonValue strip_directives(const JsonValue& v) {
    if (v.is_object()) {
        JsonValue out(JsonType::Object);
        for (const auto& kv : v.members()) {
            if (is_directive(kv.first) || kv.second.is_null()) continue;
            out.mutable_members().emplace_back(kv.first, strip_directives(kv.second));
        }
        return out;
    }
    if (v.is_array()) {
        JsonValue out(JsonType::Array);
        for (const auto& e : v.items()) {
            if (e.is_object() && e.get("$patch")) continue;
            out.mutable_items().push_back(strip_directives(e));
        }
        return out;
    }
    return v;
}

} // namespace

// The merge key of a list field (patchMergeKey in the Kubernetes API types),
// or nullptr for a list that a patch replaces whole. Fields are matched by
// name: the names below mean the same list wherever they appear.
const char* list_merge_key(std::string_view field, const JsonValue& patch_list) {
    if (field == "containers" || field == "initContainers" || field == "ephemeralContainers" || field == "env" ||
        field == "volumes" || field == "imagePullSecrets") {
        return "name";
    }
    if (field == "ports") {
        // Container ports merge by containerPort, Service ports by port
        for (const auto& e : patch_list.items()) {
            if (e.is_object() && e.get("containerPort")) return "containerPort";
        }
        return "port";
    }
    if (field == "volumeMounts") return "mountPath";
    if (field == "volumeDevices") return "devicePath";
    if (field == "hostAliases") return "ip";
    if (field == "conditions") return "type";
    if (field == "ownerReferences") return "uid";
    if (field == "topologySpreadConstraints") return "topologyKey";
    return nullptr;
}

namespace {

bool same_value(const JsonValue& a, const JsonValue& b) {
    return json_equal(a, b);
}

void merge_list(const std::string& field, JsonValue& target, const JsonValue& patch) {
    for (const auto& e : patch.items()) {
        if (e.is_object() && e.get_string("$patch") == "replace") {
            target = strip_directives(patch);
            return;
        }
    }
    const char* key = list_merge_key(field, patch);
    if (!key) {
        if (field == "finalizers") {
            // A list of strings that merges: what the patch adds is kept with the rest
            for (const auto& e : patch.items()) {
                bool have = false;
                for (const auto& t : target.items()) have = have || same_value(t, e);
                if (!have) target.mutable_items().push_back(e);
            }
        } else {
            target = strip_directives(patch);
        }
        return;
    }
    for (const auto& e : patch.items()) {
        const JsonValue* k = e.is_object() ? e.get(key) : nullptr;
        if (!k) {
            if (!(e.is_object() && e.get("$patch"))) target.mutable_items().push_back(strip_directives(e));
            continue;
        }
        auto it = target.mutable_items().begin();
        for (; it != target.items().end(); ++it) {
            const JsonValue* tk = it->is_object() ? it->get(key) : nullptr;
            if (tk && same_value(*tk, *k)) break;
        }
        if (e.get_string("$patch") == "delete") {
            if (it != target.items().end()) target.mutable_items().erase(it);
        } else if (it != target.items().end()) {
            strategic_merge_json(*it, e);
        } else {
            target.mutable_items().push_back(strip_directives(e));
        }
    }
}

// $setElementOrder/<field>: the list in the order the patch gives, members
// it does not name after them
void order_list(JsonValue& list, const JsonValue& order, const char* key) {
    if (!list.is_array() || !order.is_array()) return;
    std::vector<JsonValue> rest = std::move(list.mutable_items());
    list.mutable_items().clear();
    for (const auto& o : order.items()) {
        const JsonValue* want = (key && o.is_object()) ? o.get(key) : &o;
        if (!want) continue;
        for (auto it = rest.begin(); it != rest.end(); ++it) {
            const JsonValue* have = (key && it->is_object()) ? it->get(key) : &*it;
            if (have && same_value(*have, *want)) {
                list.mutable_items().push_back(std::move(*it));
                rest.erase(it);
                break;
            }
        }
    }
    for (auto& r : rest) list.mutable_items().push_back(std::move(r));
}

} // namespace

void strategic_merge_json(JsonValue& target, const JsonValue& patch) {
    if (!patch.is_object()) {
        target = strip_directives(patch);
        return;
    }
    if (patch.get_string("$patch") == "replace" || !target.is_object()) {
        target = strip_directives(patch);
        return;
    }
    for (const auto& kv : patch.members()) {
        if (is_directive(kv.first)) continue;
        if (kv.second.is_null() || (kv.second.is_object() && kv.second.get_string("$patch") == "delete")) {
            target.remove(kv.first);
            continue;
        }
        JsonValue* existing = target.get_mut(kv.first);
        if (!existing) {
            target.set(kv.first, strip_directives(kv.second));
        } else if (existing->is_object() && kv.second.is_object()) {
            strategic_merge_json(*existing, kv.second);
        } else if (existing->is_array() && kv.second.is_array()) {
            merge_list(kv.first, *existing, kv.second);
        } else {
            *existing = strip_directives(kv.second);
        }
    }
    for (const auto& kv : patch.members()) {
        if (starts_with(kv.first, kDeleteFromPrimitiveList)) {
            JsonValue* list = target.get_mut(kv.first.substr(kDeleteFromPrimitiveList.size()));
            if (!list || !list->is_array() || !kv.second.is_array()) continue;
            auto& a = list->mutable_items();
            for (const auto& gone : kv.second.items()) {
                for (auto it = a.begin(); it != a.end();) it = same_value(*it, gone) ? a.erase(it) : it + 1;
            }
        } else if (starts_with(kv.first, kSetElementOrder)) {
            const std::string field = kv.first.substr(kSetElementOrder.size());
            JsonValue* list = target.get_mut(field);
            if (list) order_list(*list, kv.second, list_merge_key(field, kv.second));
        }
    }
    if (const JsonValue* retain = patch.get("$retainKeys")) {
        if (retain->is_array()) {
            auto& members = target.mutable_members();
            for (auto it = members.begin(); it != members.end();) {
                bool keep = false;
                for (const auto& r : retain->items()) keep = keep || (r.is_string() && r.string() == it->first);
                it = keep ? it + 1 : members.erase(it);
            }
        }
    }
}

int apply_patch(JsonValue& target, const JsonValue& patch, std::string_view content_type, std::string* error) {
    if (is_json_patch(content_type)) {
        std::string why;
        const int status = apply_json_patch(target, patch, why);
        if (error) *error = std::move(why);
        return status;
    }
    if (content_type.rfind("application/strategic-merge-patch+json", 0) == 0) strategic_merge_json(target, patch);
    else merge_json(target, patch);
    return 0;
}

static const JsonValue* condition_of_type(const JsonValue* conditions, const std::string& type) {
    if (!conditions || !conditions->is_array()) return nullptr;
    for (const auto& c : conditions->items()) {
        if (c.is_object() && c.get_string("type", "") == type) return &c;
    }
    return nullptr;
}

const JsonValue* node_conditions(const JsonValue& node) {
    const JsonValue* status = node.get("status");
    const JsonValue* conditions = status ? status->get("conditions") : nullptr;
    return conditions && conditions->is_array() ? conditions : nullptr;
}

void settle_node_condition_times(JsonValue& node, const JsonValue* stored, const JsonValue* sent, uint64_t now_ms) {
    JsonValue* status = node.get_mut("status");
    JsonValue* conditions = status ? status->get_mut("conditions") : nullptr;
    if (!conditions || !conditions->is_array() || !sent || !sent->is_array()) return;
    const std::string now = now_ms ? format_rfc3339(now_ms) : std::string();
    auto set_time = [&](JsonValue& c, const char* field, const std::string& value) {
        if (value.empty()) c.remove(field);
        else c.set(field, jstr(value));
    };
    for (auto& c : conditions->mutable_items()) {
        if (!c.is_object()) continue;
        const std::string type = c.get_string("type", "");
        const JsonValue* written = condition_of_type(sent, type);
        if (!written) continue;   // not part of this write: as it was
        if (written->get_string("lastHeartbeatTime", "").empty()) set_time(c, "lastHeartbeatTime", now);
        const JsonValue* old = condition_of_type(stored, type);
        const std::string old_since = old ? old->get_string("lastTransitionTime", "") : std::string();
        if (old && old->get_string("status", "") == c.get_string("status", "")) {
            if (!old_since.empty()) set_time(c, "lastTransitionTime", old_since);
            continue;
        }
        // The status changed: the writer's time when it saw the change, which
        // is after the stored one; otherwise the change is happening now
        const std::string since = written->get_string("lastTransitionTime", "");
        uint64_t since_ms = 0, old_ms = 0;
        const bool newer = !since.empty() && parse_rfc3339(since, since_ms) &&
                           (old_since.empty() || !parse_rfc3339(old_since, old_ms) || since_ms > old_ms);
        set_time(c, "lastTransitionTime", newer ? since : now);
    }
}

// =============================================================================
// Model Manifest Parsers
// =============================================================================

KubeNode parse_node_manifest(const std::string& json_str) {
    KubeNode node;
    JsonValue doc;
    std::string err;
    if (!parse_json(json_str, doc, err) || !doc.is_object()) {
        return node;
    }

    const JsonValue* meta = doc.get("metadata");
    if (meta && meta->is_object()) {
        node.name = meta->get_string("name", "");
        node.age_seconds = age_seconds_since(meta->get_string("creationTimestamp", ""));
        const JsonValue* labels = meta->get("labels");
        if (labels && labels->is_object()) {
            for (const auto& kv : labels->members()) {
                if (kv.second.is_string()) {
                    node.labels[kv.first] = kv.second.string();
                }
            }
            if (node.labels.count("node-role.kubernetes.io/control-plane") ||
                node.labels.count("node-role.kubernetes.io/master")) {
                node.roles = "control-plane";
            } else if (node.labels.count("node-role.kubernetes.io/worker")) {
                node.roles = "worker";
            } else {
                node.roles = "worker";
            }
        }
    }

    const JsonValue* status = doc.get("status");
    if (status && status->is_object()) {
        const JsonValue* conds = status->get("conditions");
        if (conds && conds->is_array()) {
            node.is_ready = false;
            for (const auto& c : conds->items()) {
                if (c.is_object() && c.get_string("type") == "Ready" && c.get_string("status") == "True") {
                    node.is_ready = true;
                    break;
                }
            }
        }

        const JsonValue* addrs = status->get("addresses");
        if (addrs && addrs->is_array()) {
            for (const auto& a : addrs->items()) {
                if (a.is_object()) {
                    std::string atype = a.get_string("type");
                    std::string aaddr = a.get_string("address");
                    if (atype == "InternalIP") node.internal_ip = aaddr;
                    else if (atype == "ExternalIP") node.external_ip = aaddr;
                }
            }
        }

        const JsonValue* ninfo = status->get("nodeInfo");
        if (ninfo && ninfo->is_object()) {
            node.version = ninfo->get_string("kubeletVersion", "");
            node.os_image = ninfo->get_string("osImage", "");
            node.kernel_version = ninfo->get_string("kernelVersion", "");
            node.container_runtime = ninfo->get_string("containerRuntimeVersion", "");
        }
    }

    return node;
}

bool has_owner(const JsonValue& obj, const std::string& kind, const std::string& uid) {
    const JsonValue* meta = obj.get("metadata");
    const JsonValue* refs = meta ? meta->get("ownerReferences") : nullptr;
    if (!refs || !refs->is_array()) return false;
    for (const auto& r : refs->items()) {
        if (r.get_string("kind", "") == kind && (uid.empty() || r.get_string("uid", "") == uid)) return true;
    }
    return false;
}

uint16_t node_pod_port(const JsonValue& node) {
    const JsonValue* st = node.get("status");
    const JsonValue* de = st ? st->get("daemonEndpoints") : nullptr;
    const JsonValue* ke = de ? de->get("kubeletEndpoint") : nullptr;
    const int64_t port = ke ? ke->get_int("Port", 0) : 0;
    return port > 0 && port <= 65535 ? static_cast<uint16_t>(port) : 0;
}

std::map<std::string, uint16_t> node_pod_ports(const std::vector<std::string>& node_jsons) {
    std::map<std::string, uint16_t> out;
    for (const auto& json : node_jsons) {
        JsonValue doc;
        std::string err;
        if (!parse_json(json, doc, err) || !doc.is_object()) continue;
        const JsonValue* meta = doc.get("metadata");
        const uint16_t port = node_pod_port(doc);
        if (meta && port) out[meta->get_string("name", "")] = port;
    }
    return out;
}

KubePod parse_pod_manifest(const std::string& json_str) {
    KubePod pod;
    JsonValue doc;
    std::string err;
    if (!parse_json(json_str, doc, err) || !doc.is_object()) {
        return pod;
    }

    const JsonValue* meta = doc.get("metadata");
    if (meta && meta->is_object()) {
        pod.name = meta->get_string("name", "");
        pod.namespace_name = meta->get_string("namespace", "default");
        pod.uid = meta->get_string("uid", "");
        pod.deletion_timestamp = meta->get_string("deletionTimestamp", "");
        pod.deletion_requested = deleting(meta);
        pod.age_seconds = age_seconds_since(meta->get_string("creationTimestamp", ""));
    }

    if (meta && meta->is_object()) {
        const JsonValue* labels = meta->get("labels");
        if (labels && labels->is_object()) {
            for (const auto& kv : labels->members()) {
                if (kv.second.is_string()) pod.labels[kv.first] = kv.second.string();
            }
        }
        const JsonValue* ann = meta->get("annotations");
        if (ann && ann->is_object()) {
            for (const auto& kv : ann->members()) {
                if (kv.second.is_string()) pod.annotations[kv.first] = kv.second.string();
            }
        }
    }

    const JsonValue* spec = doc.get("spec");
    if (spec && spec->is_object()) {
        pod.node_name = spec->get_string("nodeName", "<none>");
        pod.restart_policy = spec->get_string("restartPolicy", "Always");
        pod.invalid_probes = !parse_probes(*spec, pod.probes).empty();
        const JsonValue* sel = spec->get("nodeSelector");
        if (sel && sel->is_object()) {
            for (const auto& kv : sel->members()) {
                if (kv.second.is_string()) pod.node_selector[kv.first] = kv.second.string();
            }
        }
        const JsonValue* containers = spec->get("containers");
        if (containers && containers->is_array()) {
            pod.total_containers = static_cast<uint32_t>(containers->items().size());
            uint64_t total_req = 0;
            uint64_t total_lim = 0;
            uint64_t cpu_request = milli_quantity(spec->get("overhead") ? spec->get("overhead")->get("cpu") : nullptr).value;
            for (size_t ci = 0; ci < containers->items().size(); ++ci) {
                const JsonValue& c = containers->items()[ci];
                if (!c.is_object()) continue;
                if (ci == 0) {
                    pod.image = c.get_string("image", "");
                    pod.container_name = c.get_string("name", "");
                    const JsonValue* env = c.get("env");
                    if (env && env->is_array()) {
                        for (const auto& e : env->items()) {
                            if (!e.is_object()) continue;
                            std::string name = e.get_string("name", "");
                            if (name.empty()) continue;
                            const JsonValue* v = e.get("value");
                            std::string value;
                            if (v) {
                                if (v->is_string()) value = v->string();
                                else if (v->is_number()) value = std::to_string(static_cast<long long>(v->number()));
                                else if (v->is_bool()) value = v->boolean() ? "true" : "false";
                            }
                            pod.env.emplace_back(name, value);
                        }
                    }
                }
                const JsonValue* res = c.get("resources");
                if (!res || !res->is_object()) continue;
                const JsonValue* req = res->get("requests");
                const auto mem = container_memory(c);
                const auto cpu = container_cpu(c);
                cpu_request += std::min(cpu.request, UINT64_MAX - cpu_request);
                if (ci == 0) pod.cpu_limit_milli = static_cast<uint32_t>(std::min<uint64_t>(cpu.limit, UINT32_MAX));
                total_req += mem.request;
                total_lim += mem.limit;
                pod.psram_request_bytes += mem.psram;
                if (req && req->is_object()) {
                    const auto* gpio = req->get("esp32.io/gpio");
                    pod.gpio_request += static_cast<uint32_t>(quantity(gpio ? gpio : req->get("esp.io/gpio")).value);
                }
            }
            if (total_req > 0) {
                pod.memory_request_bytes = total_req;
                pod.memory_request_set = true;
            }
            pod.memory_limit_bytes = total_lim;
            pod.cpu_request_milli = static_cast<uint32_t>(std::min<uint64_t>(cpu_request, UINT32_MAX));
        }
    }

    const JsonValue* status = doc.get("status");
    if (status && status->is_object()) {
        pod.status = status->get_string("phase", "Pending");
        pod.phase = pod.status;
        // kubectl's pod printer: a waiting/terminated container reason wins
        // over the phase, and a deletionTimestamp shows as Terminating.
        const JsonValue* cst = status->get("containerStatuses");
        if (cst && cst->is_array()) {
            for (const auto& cs : cst->items()) {
                const JsonValue* state = cs.get("state");
                if (!state) continue;
                if (const JsonValue* w = state->get("waiting")) {
                    std::string r = w->get_string("reason", "");
                    if (!r.empty()) pod.status = r;
                } else if (const JsonValue* t = state->get("terminated")) {
                    std::string r = t->get_string("reason", "");
                    if (!r.empty() && pod.status != "Running") pod.status = r;
                }
            }
        }
        if (pod.deleting() && pod.status != "Succeeded" && pod.status != "Failed") pod.status = "Terminating";
        pod.ip = status->get_string("podIP", "<none>");
        const JsonValue* cstatuses = status->get("containerStatuses");
        if (cstatuses && cstatuses->is_array()) {
            uint32_t ready_c = 0;
            uint32_t restarts = 0;
            for (const auto& cs : cstatuses->items()) {
                if (cs.is_object()) {
                    if (cs.get_bool("ready", false)) ready_c++;
                    restarts += static_cast<uint32_t>(cs.get_int("restartCount", 0));
                }
            }
            pod.ready_containers = ready_c;
            pod.restart_count = restarts;
        } else {
            pod.ready_containers = (pod.status == "Running") ? pod.total_containers : 0;
        }
        pod.start_time = status->get_string("startTime", "");
        const JsonValue* first = (cstatuses && cstatuses->is_array() && !cstatuses->items().empty() && cstatuses->items()[0].is_object())
                                     ? &cstatuses->items()[0] : nullptr;
        if (first) {
            pod.first_restart_count = static_cast<uint32_t>(first->get_int("restartCount", 0));
            const JsonValue* state = first->get("state");
            const JsonValue* last = first->get("lastState");
            const JsonValue* running = state ? state->get("running") : nullptr;
            const JsonValue* waiting = state ? state->get("waiting") : nullptr;
            const JsonValue* ended = state ? state->get("terminated") : nullptr;
            if (!ended && last) ended = last->get("terminated");
            if (running && running->is_object()) {
                pod.container_running = true;
                pod.container_started_at = running->get_string("startedAt", "");
            }
            if (ended && ended->is_object()) {
                pod.has_last_state = true;
                pod.last_exit_code = static_cast<int32_t>(ended->get_int("exitCode", 0));
                pod.last_reason = ended->get_string("reason", "");
                pod.last_message = ended->get_string("message", "");
                pod.last_started_at = ended->get_string("startedAt", "");
                pod.last_finished_at = ended->get_string("finishedAt", "");
            }
            pod.container_ran = pod.container_running || pod.has_last_state || pod.first_restart_count > 0 ||
                                (waiting && waiting->get_string("reason", "") == "CrashLoopBackOff");
        }
    }

    return pod;
}

// A LabelSelector as kubectl prints it (metav1.FormatLabelSelector):
// requirements sorted by key, "k=v", "k in (a,b)", "k notin (a,b)", "k", "!k"
std::string format_label_selector(const JsonValue* sel) {
    std::vector<std::pair<std::string, std::string>> parts;
    if (sel && sel->is_object()) {
        if (const JsonValue* ml = sel->get("matchLabels"); ml && ml->is_object()) {
            for (const auto& kv : ml->members()) parts.emplace_back(kv.first, kv.first + "=" + (kv.second.is_string() ? kv.second.string() : ""));
        }
        if (const JsonValue* me = sel->get("matchExpressions"); me && me->is_array()) {
            for (const auto& e : me->items()) {
                const std::string key = e.get_string("key", "");
                const std::string op = e.get_string("operator", "");
                std::vector<std::string> values;
                if (const JsonValue* v = e.get("values"); v && v->is_array()) {
                    for (const auto& s : v->items()) if (s.is_string()) values.push_back(s.string());
                }
                std::sort(values.begin(), values.end());
                std::string list;
                for (const auto& v : values) list += (list.empty() ? "" : ",") + v;
                if (op == "In") parts.emplace_back(key, key + " in (" + list + ")");
                else if (op == "NotIn") parts.emplace_back(key, key + " notin (" + list + ")");
                else if (op == "Exists") parts.emplace_back(key, key);
                else if (op == "DoesNotExist") parts.emplace_back(key, "!" + key);
            }
        }
    }
    std::stable_sort(parts.begin(), parts.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::string out;
    for (const auto& p : parts) out += (out.empty() ? "" : ",") + p.second;
    return out.empty() ? "<none>" : out;
}

KubeDeployment parse_deployment_manifest(const std::string& json_str) {
    KubeDeployment deploy;
    JsonValue doc;
    std::string err;
    if (!parse_json(json_str, doc, err) || !doc.is_object()) {
        return deploy;
    }

    const JsonValue* meta = doc.get("metadata");
    if (meta && meta->is_object()) {
        if (const auto* labels = meta->get("labels"); labels && labels->is_object()) {
            for (const auto& kv : labels->members()) {
                if (kv.second.is_string()) deploy.labels[kv.first] = kv.second.string();
            }
        }
        deploy.name = meta->get_string("name", "");
        deploy.namespace_name = meta->get_string("namespace", "default");
        deploy.age_seconds = age_seconds_since(meta->get_string("creationTimestamp", ""));
    }

    const JsonValue* spec = doc.get("spec");
    if (spec && spec->is_object()) {
        deploy.replicas = static_cast<uint32_t>(spec->get_int("replicas", 1));
        const JsonValue* tmpl = spec->get("template");
        if (tmpl && tmpl->is_object()) {
            const JsonValue* tspec = tmpl->get("spec");
            if (tspec && tspec->is_object()) {
                const JsonValue* containers = tspec->get("containers");
                if (containers && containers->is_array()) {
                    for (const auto& c : containers->items()) {
                        if (!c.is_object()) continue;
                        if (!deploy.containers.empty()) deploy.containers += ",";
                        if (!deploy.images.empty()) deploy.images += ",";
                        deploy.containers += c.get_string("name");
                        deploy.images += c.get_string("image");
                    }
                }
            }
        }
        deploy.selector = format_label_selector(spec->get("selector"));
    }

    const JsonValue* status = doc.get("status");
    if (status && status->is_object()) {
        deploy.ready_replicas = static_cast<uint32_t>(status->get_int("readyReplicas", 0));
        deploy.updated_replicas = static_cast<uint32_t>(status->get_int("updatedReplicas", 0));
        deploy.available_replicas = static_cast<uint32_t>(status->get_int("availableReplicas", 0));
    }

    return deploy;
}


// =============================================================================
// Time and identity helpers
// =============================================================================

void civil_from_days(int64_t z, int& y, unsigned& m, unsigned& d) {
    // Howard Hinnant's days-from-civil inverse (proleptic Gregorian, UTC)
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int64_t yy = static_cast<int64_t>(yoe) + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp < 10 ? mp + 3 : mp - 9;
    y = static_cast<int>(yy + (m <= 2 ? 1 : 0));
}

static int64_t days_from_civil(int y, unsigned m, unsigned d) {
    y -= m <= 2 ? 1 : 0;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

size_t format_rfc3339(uint64_t unix_ms, char* out, size_t cap) {
    int64_t secs = static_cast<int64_t>(unix_ms / 1000ULL);
    int64_t days = secs / 86400;
    int64_t rem = secs % 86400;
    int y; unsigned m, d;
    civil_from_days(days, y, m, d);
    int n = snprintf(out, cap, "%04d-%02u-%02uT%02lld:%02lld:%02lldZ", y, m, d,
                     static_cast<long long>(rem / 3600), static_cast<long long>((rem % 3600) / 60),
                     static_cast<long long>(rem % 60));
    return (n < 0 || static_cast<size_t>(n) >= cap) ? 0 : static_cast<size_t>(n);
}

std::string format_rfc3339(uint64_t unix_ms) {
    char buf[32];
    return std::string(buf, format_rfc3339(unix_ms, buf, sizeof(buf)));
}

std::string now_rfc3339() {
    uint64_t now = osal::System::get_unix_time_ms();
    return now == 0 ? std::string() : format_rfc3339(now);
}

bool deleting(const JsonValue* metadata) {
    if (!metadata) return false;
    const auto* grace = metadata->get("deletionGracePeriodSeconds");
    if (grace && grace->is_number()) return true;
    const auto* time = metadata->get("deletionTimestamp");
    return time && time->is_string() && !time->string().empty();
}

uint32_t pod_grace_period(const JsonValue* spec) {
    const auto seconds = spec ? spec->get_int("terminationGracePeriodSeconds", 30) : 30;
    return static_cast<uint32_t>(std::clamp<int64_t>(seconds, 0, UINT32_MAX));
}

void mark_deleting(JsonValue& metadata, uint64_t grace, const std::string& now) {
    if (!now.empty() && metadata.get_string("deletionTimestamp").empty())
        metadata.set("deletionTimestamp", jstr(now));
    metadata.set("deletionGracePeriodSeconds", jnum(static_cast<double>(grace)));
}

bool parse_rfc3339(std::string_view t, uint64_t& out_unix_ms) {
    // Minimal strict parser: YYYY-MM-DDTHH:MM:SS(.fraction)?(Z|+00:00|-00:00)
    if (t.size() < 20) return false;
    auto num = [&](size_t off, size_t len, int& out) {
        int v = 0;
        for (size_t i = off; i < off + len; ++i) {
            if (i >= t.size() || t[i] < '0' || t[i] > '9') return false;
            v = v * 10 + (t[i] - '0');
        }
        out = v;
        return true;
    };
    int y, mo, d, h, mi, s;
    if (!num(0, 4, y) || t[4] != '-' || !num(5, 2, mo) || t[7] != '-' || !num(8, 2, d) ||
        (t[10] != 'T' && t[10] != 't' && t[10] != ' ') || !num(11, 2, h) || t[13] != ':' ||
        !num(14, 2, mi) || t[16] != ':' || !num(17, 2, s)) return false;
    size_t pos = 19;
    uint64_t frac_ms = 0;
    if (pos < t.size() && t[pos] == '.') {
        ++pos;
        unsigned digits = 0;
        while (pos < t.size() && t[pos] >= '0' && t[pos] <= '9') {
            if (digits < 3) { frac_ms = frac_ms * 10 + static_cast<uint64_t>(t[pos] - '0'); ++digits; }
            ++pos;
        }
        if (digits == 0) return false;
        while (digits < 3) { frac_ms *= 10; ++digits; }
    }
    int64_t offset_s = 0;
    if (pos < t.size() && (t[pos] == 'Z' || t[pos] == 'z')) {
        ++pos;
    } else if (pos + 6 <= t.size() && (t[pos] == '+' || t[pos] == '-')) {
        int oh, om;
        if (!num(pos + 1, 2, oh) || t[pos + 3] != ':' || !num(pos + 4, 2, om)) return false;
        if (oh > 23 || om > 59) return false;
        offset_s = (oh * 3600 + om * 60) * (t[pos] == '+' ? 1 : -1);
        pos += 6;
    } else {
        return false;
    }
    if (pos != t.size() || mo < 1 || mo > 12 || d < 1 || h > 23 || mi > 59 || s > 60) return false;
    static constexpr int month_days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const bool leap = y % 4 == 0 && (y % 100 != 0 || y % 400 == 0);
    if (d > month_days[mo - 1] + (mo == 2 && leap)) return false;
    int64_t days = days_from_civil(y, static_cast<unsigned>(mo), static_cast<unsigned>(d));
    int64_t secs = days * 86400 + h * 3600 + mi * 60 + s - offset_s;
    if (secs < 0) return false;
    out_unix_ms = static_cast<uint64_t>(secs) * 1000ULL + frac_ms;
    return true;
}

uint64_t age_seconds_since(std::string_view ts) {
    uint64_t now = osal::System::get_unix_time_ms();
    uint64_t created = 0;
    if (now == 0 || ts.empty() || !parse_rfc3339(ts, created)) return AGE_UNKNOWN;
    return now >= created ? (now - created) / 1000ULL : 0;
}

std::string str_cat(std::initializer_list<std::string_view> parts) {
    size_t n = 0;
    for (const auto& p : parts) n += p.size();
    std::string out;
    out.reserve(n);
    for (const auto& p : parts) out.append(p.data(), p.size());
    return out;
}

std::string generate_uid() {
    uint32_t words[4];
#if defined(ESP_PLATFORM)
    for (auto& w : words) w = esp_random();
#else
    std::random_device rd;
    for (auto& w : words) w = rd();
#endif
    unsigned char b[16];
    for (int i = 0; i < 4; ++i) {
        b[i * 4 + 0] = static_cast<unsigned char>(words[i] >> 24);
        b[i * 4 + 1] = static_cast<unsigned char>(words[i] >> 16);
        b[i * 4 + 2] = static_cast<unsigned char>(words[i] >> 8);
        b[i * 4 + 3] = static_cast<unsigned char>(words[i]);
    }
    b[6] = static_cast<unsigned char>((b[6] & 0x0f) | 0x40); // version 4
    b[8] = static_cast<unsigned char>((b[8] & 0x3f) | 0x80); // RFC 4122 variant
    char out[37];
    snprintf(out, sizeof(out), "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
    return out;
}

} // namespace kube32::models

#pragma once

#include <string_view>

namespace kube32::models {

// These views are for already validated, serialized store objects with
// literal ASCII field names. They borrow the original buffer.
// Find a direct member of an object without allocating a DOM. A template
// can have its own metadata before the Deployment's, and quoted values can
// contain the field name. Only a key followed by a colon is a match.
inline size_t member_offset(std::string_view json, size_t open, std::string_view key) {
    int depth = 0;
    for (size_t i = open; i < json.size(); ++i) {
        const char c = json[i];
        if (c == '{' || c == '[') ++depth;
        else if (c == '}' || c == ']') {
            if (--depth == 0) break;
        } else if (c == '"') {
            const size_t start = i;
            while (++i < json.size() && json[i] != '"') {
                if (json[i] == '\\') ++i;
            }
            if (depth != 1 || i >= json.size() || i - start - 1 != key.size() ||
                json.compare(start + 1, key.size(), key) != 0) continue;
            const size_t colon = json.find_first_not_of(" \t\r\n", i + 1);
            if (colon != std::string_view::npos && json[colon] == ':') return json.find_first_not_of(" \t\r\n", colon + 1);
        }
    }
    return std::string_view::npos;
}

inline std::string_view member_view(std::string_view json, std::string_view key) {
    constexpr size_t missing = std::string_view::npos;
    const auto start = member_offset(json, 0, key);
    if (start == missing) return {};
    if (json[start] != '{' && json[start] != '[' && json[start] != '"') {
        const auto end = json.find_first_of(",} \n\t\r", start);
        return end == missing ? std::string_view{} : json.substr(start, end - start);
    }
    int depth = 0;
    bool quoted = false;
    for (size_t i = start; i < json.size(); ++i) {
        const char c = json[i];
        if (quoted && c == '\\') { ++i; continue; }
        if (c == '"') quoted = !quoted;
        else if (!quoted && (c == '{' || c == '[')) ++depth;
        else if (!quoted && (c == '}' || c == ']')) --depth;
        if (!quoted && !depth) return json.substr(start, i - start + 1);
    }
    return {};
}

} // namespace kube32::models

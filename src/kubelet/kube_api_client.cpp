#include "kubelet/kube_api_client.hpp"
#include "net/http_retry.hpp"
#include "osal/sha256.hpp"
#include "osal/socket.hpp"
#include "osal/system.hpp"
#include "osal/tls.hpp"
#include "models/kube_models.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <cctype>
#include <cstdlib>
#include <strings.h>
#include <new>

namespace kube32::kubelet {

HttpKubeClient::HttpKubeClient(std::string host, uint16_t port, net::TlsPeer::Ptr tls)
    : endpoint_(std::make_shared<const Endpoint>(Endpoint{std::move(host), port})), tls_(std::move(tls)) {}

std::shared_ptr<const HttpKubeClient::Endpoint> HttpKubeClient::endpoint() const {
    osal::LockGuard guard(endpoint_mutex_);
    return endpoint_;
}

bool HttpKubeClient::set_server(const std::string& host, uint16_t port) {
    if (host.empty()) return false;
    auto next = std::make_shared<const Endpoint>(Endpoint{host, port});
    {
        osal::LockGuard guard(endpoint_mutex_);
        endpoint_ = std::move(next);
    }
    clear_idle();
    return true;
}

osal::Socket HttpKubeClient::take_idle(const std::string& host, uint16_t port, bool tls, bool& reused) {
    osal::LockGuard guard(pool_mutex_);
    for (size_t i = idle_.size(); i > 0; --i) {
        auto& entry = idle_[i - 1];
        if (entry.host == host && entry.port == port && entry.tls == tls) {
            osal::Socket s = std::move(entry.sock);
            idle_.erase(idle_.begin() + static_cast<long>(i - 1));
            reused = true;
            return s;
        }
    }
    reused = false;
    return osal::Socket();
}

void HttpKubeClient::put_idle(osal::Socket sock, const std::string& host, uint16_t port, bool tls) {
    osal::LockGuard guard(pool_mutex_);
    constexpr size_t kMaxIdle = 2;
    while (idle_.size() >= kMaxIdle) {
        idle_.front().sock.close();
        idle_.erase(idle_.begin());
    }
    idle_.push_back(IdleConn{std::move(sock), host, port, tls});
}

void HttpKubeClient::clear_idle() {
    osal::LockGuard guard(pool_mutex_);
    for (auto& entry : idle_) entry.sock.close();
    idle_.clear();
}

bool HttpKubeClient::is_chunked_transfer_encoding(std::string_view headers) {
    size_t cur = 0;
    while (cur < headers.size()) {
        size_t next_line = headers.find("\r\n", cur);
        size_t sep_len = 2;
        if (next_line == std::string_view::npos) {
            next_line = headers.find('\n', cur);
            sep_len = 1;
        }
        if (next_line == std::string_view::npos) {
            next_line = headers.size();
            sep_len = 0;
        }

        std::string_view line = headers.substr(cur, next_line - cur);
        size_t colon = line.find(':');
        if (colon != std::string_view::npos) {
            std::string_view key = line.substr(0, colon);
            std::string_view val = line.substr(colon + 1);

            while (!key.empty() && (key.front() == ' ' || key.front() == '\t')) key.remove_prefix(1);
            while (!key.empty() && (key.back() == ' ' || key.back() == '\t' || key.back() == '\r')) key.remove_suffix(1);

            constexpr std::string_view te_key = "transfer-encoding";
            if (key.size() == te_key.size()) {
                bool key_match = true;
                for (size_t i = 0; i < key.size(); ++i) {
                    if (std::tolower(static_cast<unsigned char>(key[i])) != te_key[i]) {
                        key_match = false;
                        break;
                    }
                }
                if (key_match) {
                    constexpr std::string_view chunked_token = "chunked";
                    if (val.size() >= chunked_token.size()) {
                        for (size_t i = 0; i <= val.size() - chunked_token.size(); ++i) {
                            bool token_match = true;
                            for (size_t j = 0; j < chunked_token.size(); ++j) {
                                if (std::tolower(static_cast<unsigned char>(val[i + j])) != chunked_token[j]) {
                                    token_match = false;
                                    break;
                                }
                            }
                            if (token_match) {
                                return true;
                            }
                        }
                    }
                }
            }
        }
        if (sep_len == 0) break;
        cur = next_line + sep_len;
    }
    return false;
}

std::string HttpKubeClient::decode_chunked_body(std::string_view raw_body) {
    std::string decoded;
    decoded.reserve(raw_body.size());

    size_t offset = 0;
    while (offset < raw_body.size()) {
        // Skip leading CRLF/LF between chunks if present
        while (offset < raw_body.size() && (raw_body[offset] == '\r' || raw_body[offset] == '\n')) {
            offset++;
        }
        if (offset >= raw_body.size()) break;

        size_t line_end = raw_body.find("\r\n", offset);
        size_t sep_len = 2;
        if (line_end == std::string_view::npos) {
            line_end = raw_body.find('\n', offset);
            sep_len = 1;
        }
        if (line_end == std::string_view::npos) {
            break;
        }

        std::string_view header_line = raw_body.substr(offset, line_end - offset);

        // Strip chunk extensions starting with ';'
        size_t semi = header_line.find(';');
        std::string_view hex_view = (semi != std::string_view::npos) ? header_line.substr(0, semi) : header_line;

        while (!hex_view.empty() && (hex_view.front() == ' ' || hex_view.front() == '\t')) {
            hex_view.remove_prefix(1);
        }
        while (!hex_view.empty() && (hex_view.back() == ' ' || hex_view.back() == '\t' || hex_view.back() == '\r')) {
            hex_view.remove_suffix(1);
        }

        if (hex_view.empty()) {
            break;
        }

        // Parse hex chunk size
        size_t chunk_size = 0;
        bool valid_hex = true;
        for (char c : hex_view) {
            chunk_size <<= 4;
            if (c >= '0' && c <= '9') {
                chunk_size |= static_cast<size_t>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                chunk_size |= static_cast<size_t>(c - 'a' + 10);
            } else if (c >= 'A' && c <= 'F') {
                chunk_size |= static_cast<size_t>(c - 'A' + 10);
            } else {
                valid_hex = false;
                break;
            }
        }

        if (!valid_hex) {
            break;
        }

        // Terminal chunk
        if (chunk_size == 0) {
            break;
        }

        size_t data_start = line_end + sep_len;
        if (data_start >= raw_body.size()) {
            break;
        }

        size_t available = raw_body.size() - data_start;
        size_t to_copy = (chunk_size <= available) ? chunk_size : available;
        decoded.append(raw_body.data() + data_start, to_copy);

        if (chunk_size > available) {
            break;
        }

        offset = data_start + chunk_size;

        // Skip chunk trailer CRLF or LF
        if (offset + 1 < raw_body.size() && raw_body[offset] == '\r' && raw_body[offset + 1] == '\n') {
            offset += 2;
        } else if (offset < raw_body.size() && (raw_body[offset] == '\r' || raw_body[offset] == '\n')) {
            offset += 1;
        }
    }

    return decoded;
}

namespace {

// A request path put together on the stack
class PathBuf {
public:
    PathBuf& add(std::string_view part) {
        if (len_ + part.size() >= sizeof(buf_)) {
            ok_ = false;
            return *this;
        }
        std::memcpy(buf_ + len_, part.data(), part.size());
        len_ += part.size();
        return *this;
    }
    // Empty when the path did not fit: the request is not sent
    std::string_view view() const { return ok_ ? std::string_view(buf_, len_) : std::string_view(); }

private:
    char buf_[384];
    size_t len_{0};
    bool ok_{true};
};

// The value of header `name` in a response head, empty when absent
std::string_view header_value(std::string_view head, std::string_view name) {
    for (size_t line = head.find('\n'); line != std::string_view::npos; line = head.find('\n', line + 1)) {
        std::string_view rest = head.substr(line + 1);
        if (rest.size() <= name.size() || rest[name.size()] != ':' || strncasecmp(rest.data(), name.data(), name.size()) != 0) continue;
        rest.remove_prefix(name.size() + 1);
        while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t')) rest.remove_prefix(1);
        const size_t end = rest.find_first_of("\r\n");
        return end == std::string_view::npos ? rest : rest.substr(0, end);
    }
    return std::string_view();
}

} // namespace

// The request head and the response head are put together in buffers on the
// stack and the body reaches `on_data` as it arrives: an exchange takes
// nothing from the heap (lwIP's own buffers aside).
int HttpKubeClient::stream_request(const char* method, std::string_view path, std::string_view body,
                                   mem::FunctionRef<bool(const char*, size_t)> on_data, long* out_content_length,
                                   mem::FunctionRef<bool(int, std::string_view)>* on_head, const char* content_type, bool minimal) {
    if (out_content_length) *out_content_length = -1;
    if (path.empty()) return 0;
    const auto server = endpoint();
    bool use_tls = tls_ != nullptr;
    std::string host = server->host;
    uint16_t port = server->port;
    if (host.rfind("https://", 0) == 0) {
        use_tls = true;
        host = host.substr(8);
        port = 443;
    } else if (host.rfind("http://", 0) == 0) {
        if (tls_) return 0;
        host = host.substr(7);
    }
    while (!host.empty() && host.back() == '/') host.pop_back();
    const size_t colon = host.rfind(':');
    if (colon != std::string::npos && host.find(']') == std::string::npos) {
        const unsigned long parsed_port = std::strtoul(host.c_str() + colon + 1, nullptr, 10);
        if (parsed_port > 0 && parsed_port <= 65535) {
            port = static_cast<uint16_t>(parsed_port);
            host = host.substr(0, colon);
        }
    }
    if (port == 443) use_tls = true;
    const bool omit_port = (use_tls && port == 443) || (!use_tls && port == 80);
    char host_hdr[160];
    if (omit_port) {
        snprintf(host_hdr, sizeof(host_hdr), "%s", host.c_str());
    } else {
        snprintf(host_hdr, sizeof(host_hdr), "%s:%u", host.c_str(), static_cast<unsigned>(port));
    }

    const char* conn_hdr = use_tls ? "keep-alive" : "close";
    const uint32_t effective_timeout = (use_tls && timeout_ms_ < 8000) ? 8000 : timeout_ms_;
    // Reuse the two 1 KiB buffers as one. A lease, heartbeat or Pod status
    // usually fits with its head, avoiding a second small TCP packet.
    char buf[2048];

    for (int attempt = 0; attempt < 2; ++attempt) {
        const int head_len = snprintf(buf, sizeof(buf),
            "%s %.*s HTTP/1.1\r\nHost: %s\r\nUser-Agent: kubelet/v1.33.0\r\nAccept: application/json\r\n"
            "Content-Type: %s\r\nContent-Length: %u\r\n%s%s%s%sConnection: %s\r\n\r\n",
            method, static_cast<int>(path.size()), path.data(), host_hdr, content_type, static_cast<unsigned>(body.size()),
            token_.empty() ? "" : "Authorization: Bearer ", token_.c_str(), token_.empty() ? "" : "\r\n",
            minimal ? "Prefer: return=minimal\r\n" : "", conn_hdr);
        if (head_len <= 0 || static_cast<size_t>(head_len) >= sizeof(buf)) return 0;
        size_t send_len = static_cast<size_t>(head_len);
        const bool separate = body.size() > sizeof(buf) - send_len;
        if (!separate && !body.empty()) {
            std::memcpy(buf + send_len, body.data(), body.size());
            send_len += body.size();
        }
        bool reused = false;
        osal::Socket sock = (use_tls && attempt == 0) ? take_idle(host, port, use_tls, reused) : osal::Socket();
        if (!reused) {
            if (!sock.create(osal::SocketType::Tcp)) return 0;
            sock.set_timeout(effective_timeout, effective_timeout);
            // Larger bodies leave separately. Without Nagle the body does not
            // wait for the server to acknowledge the head
            sock.set_tcp_nodelay(true);
            if (!sock.connect(host.c_str(), port, effective_timeout)) return 0;
            if (tls_) {
                auto never_stop = [] { return false; };
                const auto result = tls_->handshake(sock, effective_timeout, never_stop);
                const bool changed = tls_->status_changed(result);
                if (result != osal::TlsStatus::Ok) {
                    if (changed) {
                        const char* cause = result == osal::TlsStatus::Certificate ? "API certificate rejected, check server name, CA and clock" :
                                            result == osal::TlsStatus::Timeout ? "API handshake timed out" : "API handshake failed";
                        std::fprintf(stderr, "[TLS] %s\n", cause);
                    }
                    return 0;
                }
            } else if (use_tls) {
                static std::unique_ptr<osal::TlsClient> tls_client = []() {
                    std::string err;
                    return osal::TlsClient::create("", err);
                }();
                if (!tls_client) return 0;
                auto never_stop = []() -> bool { return false; };
                if (sock.tls_connect(*tls_client, host, effective_timeout, never_stop) != osal::TlsStatus::Ok) return 0;
            }
        }
        // Handshakes use short polling timeouts. Give fresh and pooled
        // connections the same deadline for sending a request.
        sock.set_timeout(effective_timeout, effective_timeout);

        if (!sock.send_all(buf, send_len) || (separate && !sock.send_all(body.data(), body.size()))) {
            sock.close();
            if (reused && net::can_replay_http(method)) continue;
            return 0;
        }

        int status = 0;
        bool chunked = false;
        bool server_close = !use_tls;
        long content_length = -1;
        size_t body_read = 0;
        // Chunked decoding: bytes left in the current chunk, or reading a size line / trailer
        size_t chunk_left = 0;
        bool in_size_line = true;
        bool skip_crlf = false;
        bool in_trailer = false;
        size_t trailer_line_len = 0;
        char size_line[20];
        size_t size_len = 0;
        bool done = false;
        bool stop = false;
        auto feed = [&](const char* p, size_t len) {
            if (!chunked) {
                size_t take = len;
                if (content_length >= 0) {
                    const size_t rem = (body_read < static_cast<size_t>(content_length))
                                           ? (static_cast<size_t>(content_length) - body_read)
                                           : 0;
                    if (take > rem) take = rem;
                }
                if (take > 0 && !on_data(p, take)) { stop = true; return; }
                body_read += take;
                if (content_length >= 0 && body_read >= static_cast<size_t>(content_length)) done = true;
                return;
            }
            while (len > 0 && !done && !stop) {
                if (in_trailer) {
                    char c = *p++; --len;
                    if (c == '\n') {
                        if (trailer_line_len == 0) done = true;
                        trailer_line_len = 0;
                    } else if (c != '\r') {
                        ++trailer_line_len;
                    }
                } else if (skip_crlf) {
                    if (*p == '\n') skip_crlf = false;
                    ++p; --len;
                } else if (in_size_line) {
                    char c = *p++; --len;
                    if (c == '\n') {
                        size_line[size_len] = '\0';
                        chunk_left = std::strtoul(size_line, nullptr, 16);
                        size_len = 0;
                        in_size_line = false;
                        if (chunk_left == 0) {
                            in_trailer = true;
                            trailer_line_len = 0;
                        }
                    } else if (size_len + 1 < sizeof(size_line)) {
                        size_line[size_len++] = c;
                    }
                } else {
                    size_t take = len < chunk_left ? len : chunk_left;
                    if (!on_data(p, take)) { stop = true; return; }
                    p += take; len -= take; chunk_left -= take;
                    if (chunk_left == 0) { in_size_line = true; skip_crlf = true; }
                }
            }
        };
        auto recv_retry = [&](char* dst, size_t cap) -> int {
            const uint64_t deadline = osal::System::get_uptime_ms() + effective_timeout;
            while (true) {
                int n = sock.recv(dst, cap);
                if (n >= 0) return n;
                if (errno != EAGAIN && errno != EINTR) return n;
                if (osal::System::get_uptime_ms() >= deadline) return -1;
            }
        };

        // The response head is collected in `buf`
        size_t have = 0;
        bool stale = false;
        while (status == 0) {
            if (have == sizeof(buf)) { sock.close(); return 0; }   // head larger than the buffer
            int n = recv_retry(buf + have, sizeof(buf) - have);
            if (n <= 0) {
                if (have == 0 && reused && net::can_replay_http(method)) { stale = true; break; }
                sock.close();
                return 0;
            }
            have += static_cast<size_t>(n);
            const std::string_view head(buf, have);
            const size_t end = head.find("\r\n\r\n");
            if (end == std::string_view::npos) continue;
            const size_t sp = head.find(' ');
            if (sp == std::string_view::npos || sp > end) { sock.close(); return 0; }
            status = std::atoi(buf + sp + 1);
            if (status <= 0) { sock.close(); return 0; }
            const std::string_view hdrs = head.substr(0, end + 2);
            chunked = is_chunked_transfer_encoding(head.substr(0, end));
            const std::string_view cl = header_value(hdrs, "content-length");
            if (!cl.empty()) {
                content_length = std::strtol(cl.data(), nullptr, 10);
                if (out_content_length) *out_content_length = content_length;
            }
            const std::string_view conn = header_value(hdrs, "connection");
            if (conn.size() >= 5 && strncasecmp(conn.data(), "close", 5) == 0) {
                server_close = true;
            }
            if (on_head && !(*on_head)(status, head.substr(0, end))) { sock.close(); return status; }
            if ((!chunked && content_length == 0) || status == 204 || status == 304 || std::strcmp(method, "HEAD") == 0) {
                done = true;
            }
            // Body bytes that arrived with the head
            if (!done && have > end + 4) feed(buf + end + 4, have - end - 4);
        }
        if (stale) {
            sock.close();
            continue;
        }
        while (!done && !stop) {
            int n = recv_retry(buf, sizeof(buf));
            if (n <= 0) {
                // Only an unframed body ends at EOF. A declared length or
                // a chunk stream must finish before a write counts as accepted.
                if (n < 0 || chunked || content_length >= 0) return 0;
                server_close = true;
                break;
            }
            feed(buf, static_cast<size_t>(n));
        }
        const bool reusable = use_tls && !server_close && done && !stop && (chunked || content_length >= 0);
        if (reusable) {
            put_idle(std::move(sock), host, port, use_tls);
        } else {
            // A chunked body on Connection: close ends before the connection does:
            // let the server close passively when not keeping alive.
            if (!use_tls && done) {
                while (recv_retry(buf, sizeof(buf)) > 0) {}
            }
            sock.close();
        }
        return status;
    }
    return 0;
}

int HttpKubeClient::exchange(const char* method, std::string_view path, std::string_view body, BodyStart* start, const char* content_type) {
    if (start) start->len = 0;
    return stream_request(method, path, body, [&](const char* data, size_t len) {
        if (start && start->len < sizeof(start->text)) {
            const size_t take = std::min(len, sizeof(start->text) - start->len);
            std::memcpy(start->text + start->len, data, take);
            start->len += take;
        }
        return true;
    }, nullptr, nullptr, content_type, true);
}

bool HttpKubeClient::register_node(std::string_view node_json, bool& out_conflict) {
    out_conflict = false;
    const int status = exchange("POST", "/api/v1/nodes", node_json);
    if (status == 201) {
        return true;
    }
    if (status == 409) {
        out_conflict = true;
        return true;
    }
    // The kubelet retries every loop: one line per 10 s
    static uint64_t last_log_ms = 0;
    const uint64_t now = osal::System::get_uptime_ms();
    if (last_log_ms == 0 || now - last_log_ms >= 10000) {
        last_log_ms = now;
        std::printf("[KUBELET] node registration failed: http %d\n", status);
    }
    return false;
}

bool HttpKubeClient::patch_node_status(const std::string& node_name, std::string_view patch_json) {
    return patch_node_heartbeat(node_name, patch_json) == NodeHeartbeat::Accepted;
}

NodeHeartbeat HttpKubeClient::patch_node_heartbeat(const std::string& node_name, std::string_view patch_json) {
    PathBuf path;
    path.add("/api/v1/nodes/").add(node_name);
    BodyStart answer;
    // Strategic merge, as the Kubernetes kubelet patches its Node: conditions
    // merge by type, so the node lifecycle controller's and this kubelet's
    // entries stay side by side
    const int status = exchange("PATCH", path.view(), patch_json, &answer, "application/strategic-merge-patch+json");
    if (status != 200) {
        std::printf("[KUBELET] node status patch failed: http %d%s%.*s\n", status, (answer.len ? " " : ""),
                    static_cast<int>(std::min<size_t>(answer.len, 120)), answer.text);
    }
    if (status == 404) return NodeHeartbeat::Missing;
    return status == 200 ? NodeHeartbeat::Accepted : NodeHeartbeat::Unavailable;
}

bool HttpKubeClient::renew_node_lease(const std::string& node_name, uint32_t duration_sec, std::string_view renew_time_iso8601) {
    PathBuf path;
    path.add("/apis/coordination.k8s.io/v1/namespaces/kube-node-lease/leases/").add(node_name);
    // renewTime is omitted while the node has no wall clock; the API server
    // stamps the renewal on arrival.
    char lease_json[384];
    const int n = snprintf(lease_json, sizeof(lease_json),
                           "{\"apiVersion\":\"coordination.k8s.io/v1\",\"kind\":\"Lease\","
                           "\"metadata\":{\"name\":\"%s\",\"namespace\":\"kube-node-lease\"},"
                           "\"spec\":{\"holderIdentity\":\"%s\",\"leaseDurationSeconds\":%u%s%.*s%s}}",
                           node_name.c_str(), node_name.c_str(), static_cast<unsigned>(duration_sec),
                           renew_time_iso8601.empty() ? "" : ",\"renewTime\":\"", static_cast<int>(renew_time_iso8601.size()),
                           renew_time_iso8601.data(), renew_time_iso8601.empty() ? "" : "\"");
    if (n <= 0 || static_cast<size_t>(n) >= sizeof(lease_json)) return false;
    const std::string_view body(lease_json, static_cast<size_t>(n));

    const int status = exchange("PUT", path.view(), body);
    if (status == 200 || status == 201) {
        return true;
    }
    if (status == 404) {
        const int created = exchange("POST", "/apis/coordination.k8s.io/v1/namespaces/kube-node-lease/leases", body);
        return created == 200 || created == 201;
    }
    return false;
}

bool HttpKubeClient::list_pods(std::vector<models::KubePod>& out_pods) {
    std::string body;
    if (get("/api/v1/pods", body) != 200) {
        return false;
    }

    models::JsonValue doc;
    std::string err;
    if (!models::parse_json(body, doc, err) || !doc.is_object()) {
        return false;
    }

    const models::JsonValue* items = doc.get("items");
    if (items && items->is_array()) {
        for (const auto& item : items->arr_val) {
            out_pods.push_back(models::parse_pod_manifest(item.to_string()));
        }
    }
    return true;
}

namespace {

// One list item as it arrives: in storage the caller owns (an array on its
// stack) while it fits, on the heap for the rest of a larger item.
class ItemBuffer {
public:
    ItemBuffer(char* fixed, size_t capacity) : fixed_(fixed), cap_(capacity) {}
    void clear() {
        len_ = 0;
        spill_.clear();
        spilled_ = false;
    }
    void push_back(char c) {
        if (!spilled_) {
            if (len_ < cap_) {
                fixed_[len_++] = c;
                return;
            }
            spill_.assign(fixed_, len_);
            spilled_ = true;
        }
        spill_.push_back(c);
    }
    std::string_view view() const { return spilled_ ? std::string_view(spill_) : std::string_view(fixed_, len_); }
    std::string take() { return spilled_ ? std::move(spill_) : std::string(fixed_, len_); }

private:
    char* fixed_;
    size_t cap_;
    size_t len_{0};
    std::string spill_;
    bool spilled_{false};
};

// Splits a list response into its items as the bytes arrive: each element of
// the top-level "items" array is collected in `item` and handed over once
// complete.
class ListItemSplitter {
public:
    // `on_item` must outlive the splitter
    ListItemSplitter(ItemBuffer& item, mem::FunctionRef<void(ItemBuffer&)> on_item) : item_(item), on_item_(on_item) {
        item_.clear();
    }
    void feed(const char* p, size_t n) {
        for (size_t i = 0; i < n; ++i) {
            const char c = p[i];
            const bool in_item = in_items_ && depth_ >= 3;
            if (in_item) item_.push_back(c);
            if (in_string_) {
                if (escape_) escape_ = false;
                else if (c == '\\') escape_ = true;
                else if (c == '"') {
                    in_string_ = false;
                    if (depth_ == 1 && !in_items_) {
                        std::memcpy(last_key_, key_, key_len_);
                        last_key_len_ = key_len_;
                    }
                } else if (depth_ == 1 && key_len_ < sizeof(key_)) key_[key_len_++] = c;
                continue;
            }
            switch (c) {
                case '"':
                    in_string_ = true;
                    key_len_ = 0;
                    break;
                case '{':
                case '[':
                    if (c == '[' && depth_ == 1 && std::string_view(last_key_, last_key_len_) == "items") in_items_ = true;
                    ++depth_;
                    if (in_items_ && depth_ == 3 && c == '{') { item_.clear(); item_.push_back('{'); }
                    break;
                case '}':
                case ']':
                    --depth_;
                    if (depth_ == 0) complete_ = true;
                    if (in_items_ && depth_ == 2 && c == '}') {
                        on_item_(item_);
                        item_.clear();
                    } else if (in_items_ && depth_ == 1) {
                        in_items_ = false;
                        last_key_len_ = 0;
                    }
                    break;
                default:
                    break;
            }
        }
    }
    // The whole document arrived (its outermost value closed)
    bool complete() const { return complete_; }
private:
    ItemBuffer& item_;
    mem::FunctionRef<void(ItemBuffer&)> on_item_;
    bool complete_{false};
    char key_[16];
    char last_key_[16];
    size_t key_len_{0};
    size_t last_key_len_{0};
    int depth_{0};
    bool in_string_{false};
    bool escape_{false};
    bool in_items_{false};
};

// Read individual fields without building a tree for an entire Pod or
// Node. Names, UIDs and phases contain no escapes. Annotations are decoded
// separately, only for the key requested.
class ObjectScanner {
public:
    explicit ObjectScanner(std::string_view text) : p_(text.data()), end_(text.data() + text.size()) {}

    bool scan(PodListEntry& e) {
        return object([&](std::string_view key) {
            if (key == "metadata") {
                return object([&](std::string_view k) {
                    if (k == "name") return string(e.name);
                    if (k == "namespace") return string(e.namespace_name);
                    if (k == "uid") return string(e.uid);
                    if (k == "labels") return raw(e.labels);
                    if (k == "finalizers") {
                        std::string_view v;
                        if (!raw(v)) return false;
                        e.has_finalizers = v.find('"') != std::string_view::npos;
                        return true;
                    }
                    if (k == "deletionTimestamp") {
                        std::string_view v;
                        if (!string(v)) return false;
                        e.deleting |= !v.empty();
                        return true;
                    }
                    if (k == "deletionGracePeriodSeconds") {
                        std::string_view v;
                        if (!raw(v)) return false;
                        e.deleting |= !v.empty() && v.front() >= '0' && v.front() <= '9';
                        return true;
                    }
                    return skip();
                });
            }
            if (key == "spec") return object([&](std::string_view k) { return k == "nodeName" ? string(e.node_name) : skip(); });
            if (key == "status") return object([&](std::string_view k) {
                if (k == "phase") return string(e.phase);
                if (k == "conditions") return conditions(e.readiness_withdrawn);
                return skip();
            });
            return skip();
        });
    }

    // Older control planes ignore the projection and return a whole Node.
    // Only metadata.annotations can supply a firmware target.
    bool annotation(std::string_view key, std::string_view& value) {
        bool metadata = false;
        if (!object([&](std::string_view field) {
            if (field != "metadata") return skip();
            ws();
            if (p_ == end_ || *p_ != '{') return false;
            metadata = true;
            return object([&](std::string_view k) {
                if (k != "annotations") return skip();
                ws();
                if (end_ - p_ >= 4 && std::string_view(p_, 4) == "null") { p_ += 4; return true; }
                if (p_ == end_ || *p_ != '{') return false;
                return object([&](std::string_view label) { return label == key ? raw(value) : skip(); });
            });
        })) return false;
        ws();
        return metadata && p_ == end_;
    }

private:
    // Read the condition in place. A message or a different condition
    // mentioning NodeNotReady must not trigger repeated status writes.
    bool conditions(bool& withdrawn) {
        ws();
        if (p_ >= end_ || *p_ != '[') return skip();
        ++p_;
        ws();
        if (p_ < end_ && *p_ == ']') { ++p_; return true; }
        while (p_ < end_) {
            std::string_view type, status, reason;
            if (!object([&](std::string_view k) {
                if (k == "type") return string(type);
                if (k == "status") return string(status);
                if (k == "reason") return string(reason);
                return skip();
            })) return false;
            if (type == "Ready" && status == "False" && reason == "NodeNotReady") withdrawn = true;
            ws();
            if (p_ == end_) return false;
            if (*p_ == ']') { ++p_; return true; }
            if (*p_++ != ',') return false;
        }
        return false;
    }
    void ws() {
        while (p_ < end_ && (*p_ == ' ' || *p_ == '\n' || *p_ == '\r' || *p_ == '\t')) ++p_;
    }
    // At a '"': the raw text up to the closing quote
    bool raw_string(std::string_view& out) {
        if (p_ >= end_ || *p_ != '"') return false;
        const char* start = ++p_;
        while (p_ < end_ && *p_ != '"') {
            if (*p_++ == '\\') {
                if (p_ == end_) return false;
                ++p_;
            }
        }
        if (p_ >= end_) return false;
        out = std::string_view(start, static_cast<size_t>(p_ - start));
        ++p_;
        return true;
    }
    // A string value; anything else (null) is skipped and leaves `out` empty
    bool string(std::string_view& out) {
        ws();
        return (p_ < end_ && *p_ == '"') ? raw_string(out) : skip();
    }
    // Any value, as its JSON text
    bool raw(std::string_view& out) {
        ws();
        const char* start = p_;
        if (!skip()) return false;
        out = std::string_view(start, static_cast<size_t>(p_ - start));
        return true;
    }
    bool skip() {
        ws();
        if (p_ >= end_) return false;
        std::string_view unused;
        if (*p_ == '"') return raw_string(unused);
        if (*p_ != '{' && *p_ != '[') {   // number, true, false, null
            while (p_ < end_ && *p_ != ',' && *p_ != '}' && *p_ != ']') ++p_;
            return true;
        }
        int depth = 0;
        while (p_ < end_) {
            if (*p_ == '"') {
                if (!raw_string(unused)) return false;
                continue;
            }
            if (*p_ == '{' || *p_ == '[') {
                ++depth;
            } else if (*p_ == '}' || *p_ == ']') {
                if (--depth == 0) {
                    ++p_;
                    return true;
                }
            }
            ++p_;
        }
        return false;
    }
    // An object, each member's value read by `member(key)`; any other value
    // is skipped
    template <typename F>
    bool object(F&& member) {
        ws();
        if (p_ >= end_) return false;
        if (*p_ != '{') return skip();
        ++p_;
        ws();
        if (p_ < end_ && *p_ == '}') {
            ++p_;
            return true;
        }
        for (;;) {
            ws();
            std::string_view key;
            if (!raw_string(key)) return false;
            ws();
            if (p_ >= end_ || *p_ != ':') return false;
            ++p_;
            if (!member(key)) return false;
            ws();
            if (p_ >= end_) return false;
            if (*p_ == ',') {
                ++p_;
                continue;
            }
            if (*p_ != '}') return false;
            ++p_;
            return true;
        }
    }

    const char* p_;
    const char* end_;
};

// Finds "kube32.io/wasm-base64":"<value>" in a stream and decodes the value
class InlineImageExtractor {
public:
    explicit InlineImageExtractor(runtime::ModuleBytes& out) : out_(out) {}
    // False once the module found no room
    bool feed(const char* p, size_t n) {
        static const char kKey[] = "\"kube32.io/wasm-base64\":\"";
        for (size_t i = 0; i < n && !done_; ++i) {
            const char c = p[i];
            if (!in_value_) {
                if (c == kKey[matched_]) {
                    if (++matched_ == sizeof(kKey) - 1) in_value_ = true;
                } else {
                    matched_ = (c == kKey[0]) ? 1 : 0;
                }
                continue;
            }
            if (c == '"') { done_ = true; break; }
            if (c == '\\') continue;   // "\/" is an escaped '/'
            int v = (c >= 'A' && c <= 'Z') ? c - 'A' : (c >= 'a' && c <= 'z') ? c - 'a' + 26 : (c >= '0' && c <= '9') ? c - '0' + 52
                  : (c == '+' || c == '-') ? 62 : (c == '/' || c == '_') ? 63 : -1;
            if (v < 0) continue;   // padding, whitespace
            acc_ = (acc_ << 6) | static_cast<uint32_t>(v);
            bits_ += 6;
            if (bits_ >= 8) {
                bits_ -= 8;
                if (!out_.push_back(static_cast<uint8_t>((acc_ >> bits_) & 0xFF))) return false;
            }
        }
        return true;
    }
    bool found() const { return done_; }
private:
    runtime::ModuleBytes& out_;
    size_t matched_{0};
    bool in_value_{false};
    bool done_{false};
    uint32_t acc_{0};
    int bits_{0};
};

} // namespace

int KubeApiClient::list_items(const std::string& path, const std::function<void(std::string&&)>& on_item) {
    std::string body;
    const int status = get(path, body);
    if (status != 200) return status;
    models::JsonValue list;
    std::string err;
    if (!models::parse_json(body, list, err) || !list.is_object()) return 0;
    std::string().swap(body);
    if (const models::JsonValue* items = list.get("items"); items && items->is_array()) {
        for (const auto& item : items->arr_val) on_item(item.to_string());
    }
    return status;
}

bool KubeApiClient::for_each_node_pod(mem::FunctionRef<void(const PodListEntry&)> visit) {
    std::vector<std::pair<models::KubePod, std::string>> pods;
    if (!list_pods_raw(pods)) return false;
    for (const auto& item : pods) {
        const models::KubePod& pod = item.first;
        PodListEntry e;
        e.name = pod.name;
        e.namespace_name = pod.namespace_name;
        e.uid = pod.uid;
        e.node_name = pod.node_name;
        e.phase = pod.phase;
        e.deleting = pod.deleting();
        e.manifest = item.second;
        if (e.manifest.find("NodeNotReady") != std::string_view::npos ||
            (e.deleting && e.manifest.find("finalizers") != std::string_view::npos)) {
            PodListEntry scanned;
            if (ObjectScanner(e.manifest).scan(scanned)) {
                e.readiness_withdrawn = scanned.readiness_withdrawn;
                e.has_finalizers = scanned.has_finalizers;
            }
        }
        e.pod = &pod;
        visit(e);
    }
    return true;
}

int HttpKubeClient::list_items(const std::string& path, const std::function<void(std::string&&)>& on_item) {
    ItemBuffer item(nullptr, 0);
    auto hand_over = [&](ItemBuffer& done) { on_item(done.take()); };
    ListItemSplitter splitter(item, hand_over);
    const int status = stream_request("GET", path, std::string_view(), [&](const char* data, size_t len) {
        splitter.feed(data, len);
        return true;
    });
    return (status == 200 && !splitter.complete()) ? 0 : status;
}

bool HttpKubeClient::list_pods_raw(std::vector<std::pair<models::KubePod, std::string>>& out_pods_with_manifest) {
    std::string path = node_filter_.empty() ? std::string("/api/v1/pods?inlineImages=omit")
                                            : ("/api/v1/pods?fieldSelector=spec.nodeName%3D" + node_filter_ + "&inlineImages=omit");
    bool unreadable = false;
    const int status = list_items(path, [&](std::string&& item) {
        models::KubePod pod = models::parse_pod_manifest(item);
        // An item that does not parse (out of memory) must not read as a pod gone
        if (pod.name.empty()) unreadable = true;
        out_pods_with_manifest.emplace_back(std::move(pod), std::move(item));
    });
    // A list cut short (connection lost, node out of memory) is no list: the
    // pods missing from it must not be taken as deleted
    if (status != 200 || unreadable) {
        out_pods_with_manifest.clear();
        return false;
    }
    return true;
}

bool HttpKubeClient::for_each_node_pod(mem::FunctionRef<void(const PodListEntry&)> visit) {
    PathBuf path;
    if (node_filter_.empty()) path.add("/api/v1/pods?inlineImages=omit");
    else path.add("/api/v1/pods?fieldSelector=spec.nodeName%3D").add(node_filter_).add("&inlineImages=omit");
    // A pod whose fields cannot be read makes the list unreadable: it must
    // not count as a pod gone
    bool unreadable = false;
    auto read_pod = [&](ItemBuffer& item) {
        if (unreadable) return;
        PodListEntry e;
        if (!ObjectScanner(item.view()).scan(e) || e.name.empty()) {
            unreadable = true;
            return;
        }
        e.manifest = item.view();
        visit(e);
    };
    // A pod's JSON is collected on this stack (a few KiB; inline images are
    // left out of the list)
    char item_storage[3072];
    ItemBuffer item(item_storage, sizeof(item_storage));
    ListItemSplitter splitter(item, read_pod);
    const int status = stream_request("GET", path.view(), std::string_view(), [&](const char* data, size_t len) {
        splitter.feed(data, len);
        return !unreadable;
    });
    return status == 200 && splitter.complete() && !unreadable;
}

bool HttpKubeClient::get_pod_image(const std::string& ns, const std::string& name, runtime::ModuleBytes& out, std::string& why) {
    out.clear();
    InlineImageExtractor ex(out);
    bool reserved = false;
    size_t no_room = 0;   // the bytes that found no room
    long content_length = -1;
    const int status = stream_request("GET", "/api/v1/namespaces/" + ns + "/pods/" + name, "", [&](const char* data, size_t len) {
        if (!reserved) {
            reserved = true;
            // The image is most of the pod: three quarters of the response
            // bound it, one allocation instead of repeated growth
            const size_t most = content_length > 0 ? static_cast<size_t>(content_length) / 4 * 3 : 0;
            if (!out.reserve(most)) {
                no_room = most;
                return false;
            }
        }
        if (!ex.feed(data, len)) {
            no_room = out.size() + 1;
            return false;
        }
        return !ex.found();
    }, &content_length);
    if (no_room) {
        why = runtime::module_no_memory(no_room) + " (the image of pod " + ns + "/" + name + ")";
        out.clear();
        return false;
    }
    if (status != 200) {
        why = "pod " + ns + "/" + name + ": http " + std::to_string(status);
        out.clear();
        return false;
    }
    if (!ex.found() || out.empty()) {
        why = "pod " + ns + "/" + name + " has no kube32.io/wasm-base64 annotation";
        out.clear();
        return false;
    }
    out.shrink_to_fit();
    return true;
}

bool HttpKubeClient::get_image(const std::string& sha256, runtime::ModuleBytes& out, std::string& why) {
    out.clear();
    if (!osal::Sha256::valid_hex(sha256)) {
        why = "kube32.io/wasm-sha256 \"" + sha256 + "\" is not a SHA-256";
        return false;
    }
    PathBuf path;
    path.add("/apis/kube32.io/v1/images/").add(sha256);
    osal::Sha256 sha;
    long content_length = -1;
    bool reserved = false;
    size_t no_room = 0;   // the bytes that found no room
    const int status = stream_request("GET", path.view(), std::string_view(), [&](const char* data, size_t len) {
        // One allocation of the module's size, in pod memory
        if (!reserved) {
            reserved = true;
            if (content_length > 0 && !out.reserve(static_cast<size_t>(content_length))) {
                no_room = static_cast<size_t>(content_length);
                return false;
            }
        }
        sha.update(data, len);
        if (!out.append(data, len)) {
            no_room = out.size() + len;
            return false;
        }
        return true;
    }, &content_length);
    if (no_room) {
        why = runtime::module_no_memory(no_room) + " (image sha256:" + sha256.substr(0, 12) + ")";
        out.clear();
        return false;
    }
    if (status != 200) {
        why = "image sha256:" + sha256.substr(0, 12) + ": http " + std::to_string(status);
        out.clear();
        return false;
    }
    const std::string got = osal::Sha256::hex(sha.finish());
    std::string want = sha256;
    for (char& c : want) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (got != want || (content_length >= 0 && out.size() != static_cast<size_t>(content_length))) {
        why = "image sha256:" + sha256.substr(0, 12) + ": the bytes read (" + std::to_string(out.size()) + ") do not match the digest";
        out.clear();
        return false;
    }
    return true;
}

bool HttpKubeClient::patch_pod_status(const std::string& ns, const std::string& name, const std::string& status_patch_json) {
    PathBuf path;
    path.add("/api/v1/namespaces/").add(ns).add("/pods/").add(name).add("/status");
    // A migrated Pod keeps its UID. Discard reports from the old worker
    // once the checkpoint controller hands it to the next one.
    if (!node_filter_.empty()) path.add("?nodeName=").add(node_filter_);
    const int status = exchange("PATCH", path.view(), status_patch_json);
    if (status == 200) {
        return true;
    }
    // Also try PUT if PATCH returns 405
    if (status == 405) {
        return exchange("PUT", path.view(), status_patch_json) == 200;
    }
    return false;
}


bool HttpKubeClient::create_event(const std::string& ns, const std::string& event_json) {
    PathBuf path;
    path.add("/api/v1/namespaces/").add(ns).add("/events");
    const int status = exchange("POST", path.view(), event_json);
    return status == 201 || status == 200;
}

bool HttpKubeClient::push_pod_logs(const std::string& ns, const std::string& name, const std::string& ndjson) {
    PathBuf path;
    path.add("/api/v1/namespaces/").add(ns).add("/pods/").add(name).add("/log");
    return exchange("POST", path.view(), ndjson) == 200;
}

int HttpKubeClient::get(const std::string& path, std::string& out_body) {
    out_body.clear();
    bool too_big = false;
    int status = stream_request("GET", path, std::string_view(), [&](const char* data, size_t len) {
        if (max_body_ && out_body.size() + len > max_body_) {
            too_big = true;
            return false;
        }
        out_body.append(data, len);
        return true;
    });
    if (too_big) {
        std::printf("[KUBELET] GET %.80s: response over %zu bytes, dropped\n", path.c_str(), max_body_);
        status = 0;
        std::string().swap(out_body);
    }
    return status;
}

bool HttpKubeClient::delete_pod(const std::string& ns, const std::string& name, const std::string& uid) {
    PathBuf path;
    path.add("/api/v1/namespaces/").add(ns).add("/pods/").add(name).add("?gracePeriodSeconds=0");
    if (!node_filter_.empty() && !uid.empty()) path.add("&nodeName=").add(node_filter_);
    std::string body;
    if (!uid.empty()) {
        const models::JsonValue id{models::JsonType::String, false, 0, uid, {}, {}};
        body = "{\"preconditions\":{\"uid\":" + id.to_string() + "}}";
    }
    const int status = exchange("DELETE", path.view(), body);
    return status == 200 || status == 202 || status == 404;
}

bool HttpKubeClient::push_metrics(const std::string& node_name, std::string_view sample_json) {
    PathBuf path;
    path.add("/apis/metrics.k8s.io/v1beta1/nodes/").add(node_name);
    return exchange("POST", path.view(), sample_json) == 200;
}

int KubeApiClient::get_node_annotation(const std::string& node, std::string_view key, std::string& out) {
    out.clear();
    std::string body;
    const int status = get("/api/v1/nodes/" + node, body);
    if (status != 200) return status;
    models::JsonValue doc;
    std::string err;
    if (!models::parse_json(body, doc, err) || !doc.is_object()) return 0;
    const models::JsonValue* meta = doc.get("metadata");
    const models::JsonValue* ann = meta ? meta->get("annotations") : nullptr;
    if (ann) out = ann->get_string(std::string(key), "");
    return status;
}

int HttpKubeClient::stream_get(const std::string& path, mem::FunctionRef<bool(const char*, size_t)> on_data, long* out_length) {
    return stream_request("GET", path, std::string_view(), on_data, out_length);
}

int HttpKubeClient::get_node_annotation(const std::string& node, std::string_view key, std::string& out) {
    out.clear();
    constexpr auto allowed = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-._/";
    if (key.empty() || key.find_first_not_of(allowed) != std::string_view::npos) return 0;
    PathBuf path;
    path.add("/api/v1/nodes/").add(node).add("?kube32Annotation=").add(key);
    char fixed[256];
    ItemBuffer item(fixed, sizeof(fixed));
    bool overflow = false;
    const int status = stream_request("GET", path.view(), {}, [&](const char* data, size_t len) {
        if (max_body_ && item.view().size() + len > max_body_) {
            overflow = true;
            return false;
        }
        for (size_t i = 0; i < len; ++i) item.push_back(data[i]);
        return true;
    });
    if (status != 200) return status;
    std::string_view value;
    if (overflow || !ObjectScanner(item.view()).annotation(key, value)) return 0;
    if (!value.empty()) {
        models::JsonValue decoded;
        std::string err;
        if (!models::parse_json(value, decoded, err) || !decoded.is_string()) return 0;
        out = std::move(decoded.str_val);
    }
    return status;
}

} // namespace kube32::kubelet

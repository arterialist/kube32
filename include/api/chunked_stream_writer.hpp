#pragma once

#include "api/http_types.hpp"
#include "osal/socket.hpp"
#include "osal/thread.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <exception>
#include <string>
#include <string_view>

namespace kube32::api {

/**
 * @brief Output abstraction interface allowing mock unit testing of streaming writer.
 */
class ISink {
public:
    virtual ~ISink() = default;
    virtual bool write(const void* data, size_t len) = 0;
};

/**
 * @brief Production socket sink forwarding directly to osal::Socket::send_all.
 */
class SocketSink : public ISink {
public:
    explicit SocketSink(osal::Socket* socket = nullptr) : socket_(socket) {}
    bool write(const void* data, size_t len) override {
        return socket_ ? socket_->send_all(data, len) : false;
    }
private:
    osal::Socket* socket_{nullptr};
};

/**
 * @brief High-performance, zero-allocation HTTP chunked stream serializer.
 * 
 * One stack buffer holds 512 bytes of payload and the framing for a single write.
 */
class ChunkedStreamWriter {
public:
    static constexpr size_t CHUNK_CAPACITY = 512;

    explicit ChunkedStreamWriter(osal::Socket& socket, bool keep_alive = false, bool vary_accept = false)
        : socket_sink_(&socket), sink_(&socket_sink_), keep_alive_(keep_alive), vary_accept_(vary_accept) {}

    explicit ChunkedStreamWriter(ISink& sink)
        : socket_sink_(nullptr), sink_(&sink), pos_(0), finished_(false), has_error_(false) {}

    // Reuse the same serializers for in-process responses, pages and
    // watch events. Only the payload belongs in these bodies.
    explicit ChunkedStreamWriter(std::string& body) : body_(&body) {}

    ~ChunkedStreamWriter() {
        // A response cut short by an exception (out of memory while it is
        // built) does not end with the terminating chunk: that would present
        // a truncated body as complete, and before the headers it would put
        // a stray chunk ahead of the error response the server sends
        if (!body_ && !finished_ && !has_error_ && std::uncaught_exceptions() == 0) {
            finish();
        }
    }

    // Non-copyable, non-movable
    ChunkedStreamWriter(const ChunkedStreamWriter&) = delete;
    ChunkedStreamWriter& operator=(const ChunkedStreamWriter&) = delete;
    ChunkedStreamWriter(ChunkedStreamWriter&&) = delete;
    ChunkedStreamWriter& operator=(ChunkedStreamWriter&&) = delete;

    /**
     * @brief Send standard HTTP 200 OK headers for chunked streaming.
     */
    bool send_headers(const char* content_type = "application/json", int status_code = 200) {
        if (has_error_) return false;
        if (body_) return true;
        char header_buf[256];
        const char* status_text = http_reason_phrase(status_code);
        int len = snprintf(header_buf, sizeof(header_buf),
                           "HTTP/1.1 %d %s\r\n"
                           "Content-Type: %s\r\n"
                           "Transfer-Encoding: chunked\r\n"
                           "%sConnection: %s\r\n\r\n",
                           status_code, status_text, content_type, vary_accept_ ? "Vary: Accept\r\n" : "",
                           keep_alive_ ? "keep-alive" : "close");
        if (len <= 0 || static_cast<size_t>(len) >= sizeof(header_buf)) {
            has_error_ = true;
            return false;
        }
        if (!sink_->write(header_buf, static_cast<size_t>(len))) {
            has_error_ = true;
            return false;
        }
        return true;
    }

    /**
     * @brief Stream raw bytes into the chunked buffer, flushing chunks as capacity is reached.
     */
    bool write(const char* data, size_t len) {
        if (has_error_ || finished_) return false;

        while (len > 0) {
            size_t space = CHUNK_CAPACITY - pos_;
            if (len < space) {
                std::memcpy(buffer_ + kPrefix + pos_, data, len);
                pos_ += len;
                return true;
            } else {
                std::memcpy(buffer_ + kPrefix + pos_, data, space);
                pos_ += space;
                data += space;
                len -= space;
                if (!flush_chunk()) {
                    return false;
                }
            }
        }
        return true;
    }

    bool write(const char* str) {
        if (!str) return true;
        return write(str, std::strlen(str));
    }

    bool write(std::string_view sv) {
        return write(sv.data(), sv.size());
    }

    bool write_char(char c) {
        return write(&c, 1);
    }

    bool write_int(int64_t val) {
        char buf[32];
        int len = snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(val));
        if (len <= 0) return false;
        return write(buf, static_cast<size_t>(len));
    }

    bool write_uint(uint64_t val) {
        char buf[32];
        int len = snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(val));
        if (len <= 0) return false;
        return write(buf, static_cast<size_t>(len));
    }

    /**
     * @brief Write a string formatted and JSON-escaped (handling quotes, backslashes, controls).
     */
    bool write_escaped_json(std::string_view str) {
        size_t start = 0;
        for (size_t i = 0; i < str.size(); ++i) {
            const unsigned char c = static_cast<unsigned char>(str[i]);
            if (c >= 0x20 && c != '"' && c != '\\') continue;
            if (!write(str.substr(start, i - start))) return false;
            switch (c) {
                case '"':  if (!write("\\\"", 2)) return false; break;
                case '\\': if (!write("\\\\", 2)) return false; break;
                case '\b': if (!write("\\b", 2)) return false; break;
                case '\f': if (!write("\\f", 2)) return false; break;
                case '\n': if (!write("\\n", 2)) return false; break;
                case '\r': if (!write("\\r", 2)) return false; break;
                case '\t': if (!write("\\t", 2)) return false; break;
                default: {
                    char ubuf[8];
                    snprintf(ubuf, sizeof(ubuf), "\\u%04x", static_cast<unsigned>(c));
                    if (!write(ubuf, 6)) return false;
                    break;
                }
            }
            start = i + 1;
        }
        return write(str.substr(start));
    }

    bool write_escaped_json(const char* str) { return !str || write_escaped_json(std::string_view(str)); }

    bool flush_chunk() {
        if (has_error_) return false;
        return pos_ == 0 || send_frame(false);
    }

    bool finish() {
        if (finished_ || has_error_) return !has_error_;
        finished_ = true;
        return send_frame(true);
    }

    bool has_error() const { return has_error_; }
    size_t buffered_bytes() const { return pos_; }

private:
    // A worker's small receive ring can drop a burst of short writes.
    // Encode the size backwards in the reserved prefix, so the payload
    // stays put. Include the terminator with the last partial chunk.
    static constexpr size_t kPrefix = 5;  // up to FFF\r\n
    static constexpr size_t kSuffix = 7;  // \r\n0\r\n\r\n
    static_assert(CHUNK_CAPACITY <= 0xfff);

    bool send_frame(bool last) {
        char* begin = buffer_ + kPrefix;
        if (body_) {
            body_->append(begin, pos_);
            pos_ = 0;
            return true;
        }
        char* end = begin + pos_;
        if (pos_) {
            *--begin = '\n';
            *--begin = '\r';
            for (size_t n = pos_; n; n >>= 4) *--begin = "0123456789ABCDEF"[n & 15];
            *end++ = '\r';
            *end++ = '\n';
        }
        if (last) {
            std::memcpy(end, "0\r\n\r\n", 5);
            end += 5;
        }
        if (!sink_->write(begin, static_cast<size_t>(end - begin))) {
            has_error_ = true;
            return false;
        }
        pos_ = 0;
        osal::Thread::yield();
        return true;
    }

    SocketSink socket_sink_;
    ISink* sink_{nullptr};
    std::string* body_{nullptr};
    size_t pos_{0};
    bool finished_{false};
    bool has_error_{false};
    bool keep_alive_{false};
    bool vary_accept_{false};
    char buffer_[kPrefix + CHUNK_CAPACITY + kSuffix];
};

} // namespace kube32::api

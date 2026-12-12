#include "app/console_relay.hpp"

#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <utility>
#if defined(ESP_PLATFORM)
#include <lwip/sockets.h>
#else
#include <sys/select.h>
#endif

namespace kube32::app {

ConsoleFrameHeader ConsoleFrameHeader::parse(std::string_view line) {
    ConsoleFrameHeader h;
    if (line.substr(0, 9) == "K32_OPEN ") h.kind = Kind::Open;
    else if (line.substr(0, 9) == "K32_HTTP ") h.kind = Kind::Http;
    else if (line.substr(0, 10) == "K32_CLOSE ") h.kind = Kind::Close;
    else return {};
    line.remove_prefix(h.kind == Kind::Close ? 10 : 9);

    // Parse into the wire types. A port or length that would wrap, or a
    // malformed optional checksum, must never select a different request.
    auto skip_space = [&] {
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) line.remove_prefix(1);
    };
    auto number = [&](auto& value, int base = 10) {
        if (line.empty()) return false;
        const auto r = std::from_chars(line.data(), line.data() + line.size(), value, base);
        if (r.ec != std::errc{}) return false;
        line.remove_prefix(r.ptr - line.data());
        if (!line.empty() && line.front() != ' ' && line.front() != '\t') return false;
        skip_space();
        return true;
    };
    skip_space();
    if (h.kind != Kind::Http && !number(h.id)) return {};
    if (h.kind != Kind::Close) {
        if (!number(h.port) || !h.port || !number(h.length) || !h.length) return {};
        if (h.kind == Kind::Open || !line.empty()) {
            if (line.substr(0, 2) == "0x" || line.substr(0, 2) == "0X") line.remove_prefix(2);
            if (!number(h.crc, 16)) return {};
            h.has_crc = true;
        }
    }
    return line.empty() ? h : ConsoleFrameHeader{};
}

uint32_t ConsoleRelay::crc32(const void* data, size_t len) {
    const auto* p = static_cast<const uint8_t*>(data);
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        c ^= p[i];
        for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

ConsoleRelay::ConsoleRelay(ConsoleRelayOptions opts, FrameWriter write)
    : opts_(std::move(opts)), write_(std::move(write)) {
    if (opts_.slots == 0) opts_.slots = 1;
    if (opts_.chunk == 0) opts_.chunk = 512;
}

ConsoleRelay::~ConsoleRelay() {
    {
        osal::LockGuard<osal::Mutex> lock(mu_);
        stop_ = true;
    }
    cv_.notify_all();
    if (thread_.is_joinable()) thread_.join();
}

void ConsoleRelay::reset() { push({Kind::Reset, 0, 0, {}}); }

void ConsoleRelay::open(uint32_t id, uint16_t port, std::string request, uint32_t crc) {
    if (crc32(request.data(), request.size()) != crc) {
        char head[40];
        int n = snprintf(head, sizeof(head), "\x1e" "K32_ERR crc %u\n", static_cast<unsigned>(id));
        write_(head, static_cast<size_t>(n));
        return;
    }
    push({Kind::Open, id, port, std::move(request)});
}

void ConsoleRelay::close(uint32_t id) { push({Kind::Close, id, 0, {}}); }

void ConsoleRelay::push(Command c) {
    {
        osal::LockGuard<osal::Mutex> lock(mu_);
        if (stop_) return;
        inbox_.push_back(std::move(c));
        if (!started_) {
            started_ = true;
            osal::Thread::Config cfg;
            cfg.name = "k32_relay";
            cfg.stack_size = opts_.stack_size;
            cfg.priority = 6;
#if defined(ESP_PLATFORM)
            cfg.core_affinity = 0;
#endif
            cfg.stack_in_psram = opts_.stack_in_psram;
            if (!thread_.start(&ConsoleRelay::entry, this, cfg)) {
                started_ = false;
                inbox_.clear();
                return;
            }
        }
    }
    cv_.notify_one();
}

void ConsoleRelay::entry(void* self) { static_cast<ConsoleRelay*>(self)->run(); }

void ConsoleRelay::run() {
    std::vector<char> buf(opts_.chunk);
    std::deque<Command> commands;
    while (true) {
        {
            osal::UniqueLock<osal::Mutex> lock(mu_);
            if (streams_.empty()) cv_.wait(lock, [this] { return stop_ || !inbox_.empty(); });
            if (stop_) break;
            commands.swap(inbox_);
        }
        for (auto& c : commands) handle(c);
        commands.clear();
        if (streams_.empty()) continue;

        // A short timeout: new commands wait at most this long
        fd_set rd;
        FD_ZERO(&rd);
        int maxfd = -1;
        bool pending = false;
        for (const auto& s : streams_) {
            const int fd = s.socket.native_handle();
            FD_SET(fd, &rd);
            if (fd > maxfd) maxfd = fd;
            pending = pending || s.socket.tls_pending();
        }
        timeval tv{};
        tv.tv_usec = pending ? 0 : 5 * 1000;
        int ready = ::select(maxfd + 1, &rd, nullptr, nullptr, &tv);
        const uint64_t now = osal::Thread::get_time_ms();
        for (size_t i = 0; i < streams_.size();) {
            Stream& s = streams_[i];
            if (s.socket.tls_pending() || (ready > 0 && FD_ISSET(s.socket.native_handle(), &rd))) {
                ssize_t n = s.socket.recv(buf.data(), buf.size());
                if (n > 0) {
                    s.last_ms = now;
                    if (!data_frame(s.id, buf.data(), static_cast<size_t>(n))) {
                        end_stream(i, true);
                        continue;
                    }
                } else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                    end_stream(i, n < 0);
                    continue;
                }
            } else if (now - s.last_ms > opts_.idle_timeout_ms) {
                end_stream(i, true);
                continue;
            }
            ++i;
        }
    }
    streams_.clear();
}

void ConsoleRelay::handle(Command& c) {
    switch (c.kind) {
    case Kind::Reset: {
        while (!streams_.empty()) drop_stream(streams_.size() - 1);
        char head[64];
        int n = snprintf(head, sizeof(head), "\x1e" "K32_READY %u %s\n", static_cast<unsigned>(opts_.slots), opts_.role.c_str());
        send_frame(head, static_cast<size_t>(n), nullptr, 0);
        break;
    }
    case Kind::Open:
        for (size_t i = 0; i < streams_.size(); ++i) {
            if (streams_[i].id == c.id) {
                drop_stream(i);
                break;
            }
        }
        if (streams_.size() >= opts_.slots) {
            respond(c.id, "503 Service Unavailable\r\nRetry-After: 1");
            break;
        }
        start_stream(c.id, c.port, c.request);
        break;
    case Kind::Close:
        for (size_t i = 0; i < streams_.size(); ++i) {
            if (streams_[i].id == c.id) {
                drop_stream(i);
                break;
            }
        }
        break;
    }
}

void ConsoleRelay::start_stream(uint32_t id, uint16_t port, const std::string& request) {
    auto socket = connect_to(port);
    if (!socket.is_valid() || !socket.send_all(request.data(), request.size())) {
        respond(id, "502 Bad Gateway");
        return;
    }
    streams_.push_back({id, std::move(socket), osal::Thread::get_time_ms()});
}

// The server's side is done: the response ended (cut: it was cut short)
void ConsoleRelay::end_stream(size_t index, bool cut) {
    const uint32_t id = streams_[index].id;
    drop_stream(index);
    end_frame(id, cut);
}

// The gateway's side is done: no END frame
void ConsoleRelay::drop_stream(size_t index) {
    streams_.erase(streams_.begin() + static_cast<std::ptrdiff_t>(index));
}

osal::Socket ConsoleRelay::connect_to(uint16_t port) const {
    osal::Socket socket;
    auto never_stop = [] { return false; };
    uint32_t ipv4;
    if (osal::Socket::resolve_ipv4(opts_.host.c_str(), opts_.connect_timeout_ms, never_stop, ipv4) != 0 ||
        !socket.create(osal::SocketType::Tcp)) return {};
#if !defined(ESP_PLATFORM)
    if (socket.native_handle() >= FD_SETSIZE) return {};
#endif
    if (socket.connect_within(ipv4, port, opts_.connect_timeout_ms, never_stop) != 0) return {};
    socket.set_tcp_nodelay(true);
    if (port == opts_.api_port && opts_.api_tls &&
        opts_.api_tls->handshake(socket, 8000, never_stop) != osal::TlsStatus::Ok) return {};
    // A partial TLS record must not stall every other stream.
    socket.set_timeout(50, 5000);
    return socket;
}

bool ConsoleRelay::data_frame(uint32_t id, const char* data, size_t len) {
    char head[48];
    int n = snprintf(head, sizeof(head), "\x1e" "K32_DATA %u %u %08x\n", static_cast<unsigned>(id),
                     static_cast<unsigned>(len), static_cast<unsigned>(crc32(data, len)));
    return send_frame(head, static_cast<size_t>(n), data, len);
}

void ConsoleRelay::end_frame(uint32_t id, bool cut) {
    char head[32];
    int n = snprintf(head, sizeof(head), "\x1e" "K32_END %u %d\n", static_cast<unsigned>(id), cut ? 1 : 0);
    send_frame(head, static_cast<size_t>(n), nullptr, 0);
}

// A whole response from the relay itself
void ConsoleRelay::refuse(uint32_t id, const char* status) {
    respond(id, status);
}

void ConsoleRelay::respond(uint32_t id, const char* status) {
    std::string r = std::string("HTTP/1.1 ") + status + "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    if (data_frame(id, r.data(), r.size())) end_frame(id, false);
}

bool ConsoleRelay::send_frame(const char* head, size_t head_len, const char* data, size_t len) {
    frame_.assign(head, head_len);
    if (len) frame_.append(data, len);
    return write_(frame_.data(), frame_.size());
}

}  // namespace kube32::app

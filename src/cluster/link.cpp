#include "cluster/link.hpp"
#include "cluster/quorum.hpp"
#include "ipc/channel.hpp"
#include "osal/sha256.hpp"
#include "osal/system.hpp"
#include "osal/thread.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <map>
#include <memory>
#include <mutex>
#include <unistd.h>
#include <vector>

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_system.h"
#include "soc/soc_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "lwip/sockets.h"
#include <sys/select.h>
#include "mbedtls/build_info.h"
#if MBEDTLS_VERSION_MAJOR >= 4
#include "psa/crypto.h"
#else
#include "mbedtls/gcm.h"
#endif
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#ifdef KUBE32_HAS_OPENSSL
#include <openssl/evp.h>
#include <openssl/rand.h>
#endif
#endif

namespace kube32::cluster {

void Driver::wait(uint32_t timeout_ms) {
    if (timeout_ms > 0) osal::Thread::sleep_ms(std::min<uint32_t>(timeout_ms, 5));
}

namespace {

using KeyBytes = std::array<uint8_t, 32>;

// Wire layout (KL v2):
//   [0..1]   "KL"
//   [2]      version = 2
//   [3]      class: 0 = link/stream/discovery, 1 = voter consensus
//   [4..7]   src_id (uint32 LE)
//   [8..11]  dst_id (uint32 LE; 0 = broadcast to any voter)
//   [12..17] sender 48-bit boot salt (part of 96-bit GCM IV)
//   [18..23] sender 48-bit monotonic packet seq (part of 96-bit GCM IV)
//   [24..N]  AES-256-GCM ciphertext
//   [N..N+16] 128-bit GCM authentication tag
constexpr size_t kAadBytes = 24;
constexpr size_t kTagBytes = 16;
constexpr size_t kWireOverhead = kAadBytes + kTagBytes; // 40 bytes

#ifdef ESP_PLATFORM
constexpr size_t kMaxTcpBufferPsram = 24 * 1024;
#else
constexpr size_t kMaxTcpBufferHost = 64 * 1024;
#endif

size_t max_window_segs() {
#ifdef ESP_PLATFORM
    return osal::System::get_total_psram_bytes() > 0 ? 8 : 2;
#else
    return 8;
#endif
}

size_t max_streams_limit() {
#ifdef ESP_PLATFORM
    return osal::System::get_total_psram_bytes() > 0 ? 12 : 4;
#else
    return 16;
#endif
}

template <typename Map>
size_t active_streams_count(const Map& streams) {
    size_t n = 0;
    for (const auto& kv : streams) {
        if (kv.second.time_wait_until == 0) ++n;
    }
    return n;
}

size_t max_stream_buffer() {
#ifdef ESP_PLATFORM
    return osal::System::get_total_psram_bytes() > 0 ? kMaxTcpBufferPsram : 3072;
#else
    return kMaxTcpBufferHost;
#endif
}

bool from_hex(std::string_view s, uint8_t* dst, size_t n) {
    if (s.size() != 2 * n) return false;
    auto digit = [](char c) -> int {
        return (c >= '0' && c <= '9')   ? (c - '0')
               : (c >= 'a' && c <= 'f') ? (c - 'a' + 10)
               : (c >= 'A' && c <= 'F') ? (c - 'A' + 10)
                                        : -1;
    };
    for (size_t i = 0; i < n; ++i) {
        int a = digit(s[i * 2]), b = digit(s[i * 2 + 1]);
        if (a < 0 || b < 0) return false;
        dst[i] = static_cast<uint8_t>((a << 4) | b);
    }
    return true;
}

std::string to_hex(const uint8_t* src, size_t n) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(n * 2, '\0');
    for (size_t i = 0; i < n; ++i) {
        out[i * 2] = kHex[src[i] >> 4];
        out[i * 2 + 1] = kHex[src[i] & 0x0Fu];
    }
    return out;
}

bool csprng_bytes(void* dst, size_t n) {
#ifdef ESP_PLATFORM
    esp_fill_random(dst, n);
    return true;
#elif defined(KUBE32_HAS_OPENSSL)
    return RAND_bytes(static_cast<uint8_t*>(dst), static_cast<int>(n)) == 1;
#else
    (void)dst;
    (void)n;
    return false;
#endif
}

void write_le16(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

uint16_t read_le16(const void* p) {
    const auto* b = static_cast<const uint8_t*>(p);
    return static_cast<uint16_t>(b[0] | (static_cast<uint16_t>(b[1]) << 8));
}

void write_le32(uint8_t* p, uint32_t v) {
    for (unsigned i = 0; i < 4; ++i) p[i] = static_cast<uint8_t>((v >> (8 * i)) & 0xFFu);
}

uint32_t read_le32(const void* p) {
    const auto* b = static_cast<const uint8_t*>(p);
    uint32_t v = 0;
    for (unsigned i = 0; i < 4; ++i) v |= static_cast<uint32_t>(b[i]) << (8 * i);
    return v;
}

void write_le48(uint8_t* p, uint64_t v) {
    for (unsigned i = 0; i < 6; ++i) p[i] = static_cast<uint8_t>((v >> (8 * i)) & 0xFFu);
}

uint64_t read_le48(const void* p) {
    const auto* b = static_cast<const uint8_t*>(p);
    uint64_t v = 0;
    for (unsigned i = 0; i < 6; ++i) v |= static_cast<uint64_t>(b[i]) << (8 * i);
    return v;
}

void write_le64(uint8_t* p, uint64_t v) {
    for (unsigned i = 0; i < 8; ++i) p[i] = static_cast<uint8_t>((v >> (8 * i)) & 0xFFu);
}

uint64_t read_le64(const void* p) {
    const auto* b = static_cast<const uint8_t*>(p);
    uint64_t v = 0;
    for (unsigned i = 0; i < 8; ++i) v |= static_cast<uint64_t>(b[i]) << (8 * i);
    return v;
}

// Domain-separated per-sender, per-boot AES-256 subkey so deterministic
// monotonic packet sequence counters never collide across nodes or reboots.
KeyBytes derive_subkey(const KeyBytes& master, uint8_t cls, uint32_t src_id, const uint8_t salt[6]) {
    osal::Sha256 sha;
    sha.update(master.data(), master.size());
    static constexpr char kLabel[] = "KL2-SUBKEY";
    sha.update(kLabel, sizeof(kLabel) - 1);
    sha.update(&cls, 1);
    uint8_t id_le[4];
    write_le32(id_le, src_id);
    sha.update(id_le, 4);
    sha.update(salt, 6);
    return sha.finish();
}

bool aead_gcm(bool encrypt, const KeyBytes& key, const uint8_t* iv12,
              const uint8_t* aad, size_t aad_len,
              const uint8_t* in, size_t len,
              uint8_t* out, uint8_t* tag16) {
#ifdef ESP_PLATFORM
#if MBEDTLS_VERSION_MAJOR >= 4
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_ENCRYPT | PSA_KEY_USAGE_DECRYPT);
    psa_set_key_algorithm(&attr, PSA_ALG_GCM);
    psa_set_key_type(&attr, PSA_KEY_TYPE_AES);
    psa_key_id_t id = 0;
    if (psa_crypto_init() != PSA_SUCCESS || psa_import_key(&attr, key.data(), 32, &id) != PSA_SUCCESS) {
        return false;
    }
    if (len > Datagram::kMaxBytes) {
        psa_destroy_key(id);
        return false;
    }
    std::vector<uint8_t> scratch(len + 16);
    size_t out_len = 0;
    psa_status_t st;
    if (encrypt) {
        st = psa_aead_encrypt(id, PSA_ALG_GCM, iv12, 12, aad, aad_len, in, len, scratch.data(), scratch.size(), &out_len);
        if (st == PSA_SUCCESS && out_len == len + 16) {
            if (len) std::memcpy(out, scratch.data(), len);
            std::memcpy(tag16, scratch.data() + len, 16);
        } else {
            st = PSA_ERROR_GENERIC_ERROR;
        }
    } else {
        if (len) std::memcpy(scratch.data(), in, len);
        std::memcpy(scratch.data() + len, tag16, 16);
        st = psa_aead_decrypt(id, PSA_ALG_GCM, iv12, 12, aad, aad_len, scratch.data(), len + 16, out, len + 16, &out_len);
        if (st == PSA_SUCCESS && out_len != len) st = PSA_ERROR_GENERIC_ERROR;
    }
    psa_destroy_key(id);
    return st == PSA_SUCCESS;
#else
    if (len > Datagram::kMaxBytes) return false;
    // Reuse one DMA-capable internal-SRAM scratch buffer across GCM calls so
    // constrained zero-PSRAM boards never fragment or starve AES-DMA descriptors.
    static std::mutex gcm_mu;
    static uint8_t* gcm_buf = nullptr;
    std::lock_guard<std::mutex> gcm_lock(gcm_mu);
    if (!gcm_buf) {
        gcm_buf = static_cast<uint8_t*>(
            heap_caps_aligned_alloc(16, (Datagram::kMaxBytes + 15) & ~size_t{15}, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    }
    mbedtls_gcm_context ctx;
    mbedtls_gcm_init(&ctx);
    std::vector<uint8_t> fallback;
    uint8_t* scratch = gcm_buf;
    if (!scratch) {
        fallback.resize(len ? len : 16);
        scratch = fallback.data();
    }
    if (len) std::memcpy(scratch, in, len);
    const bool ok =
        mbedtls_gcm_setkey(&ctx, MBEDTLS_CIPHER_ID_AES, key.data(), 256) == 0 &&
        (encrypt ? mbedtls_gcm_crypt_and_tag(&ctx, MBEDTLS_GCM_ENCRYPT, len, iv12, 12, aad, aad_len, scratch, scratch, 16, tag16)
                 : mbedtls_gcm_auth_decrypt(&ctx, len, iv12, 12, aad, aad_len, tag16, 16, scratch, scratch)) == 0;
    mbedtls_gcm_free(&ctx);
    if (ok && len) std::memcpy(out, scratch, len);
    return ok;
#endif
#elif defined(KUBE32_HAS_OPENSSL)
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return false;
    int out_len = 0, fin_len = 0;
    uint8_t scratch[Datagram::kMaxBytes];
    if (len > sizeof(scratch)) {
        EVP_CIPHER_CTX_free(ctx);
        return false;
    }
    bool ok = EVP_CipherInit_ex(ctx, EVP_aes_256_gcm(), nullptr, key.data(), iv12, encrypt ? 1 : 0) == 1;
    if (ok && aad_len > 0) ok = EVP_CipherUpdate(ctx, nullptr, &out_len, aad, static_cast<int>(aad_len)) == 1;
    if (ok && len > 0) ok = EVP_CipherUpdate(ctx, scratch, &out_len, in, static_cast<int>(len)) == 1;
    if (ok && !encrypt) {
        ok = EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, 16, const_cast<uint8_t*>(tag16)) == 1;
    }
    if (ok) ok = EVP_CipherFinal_ex(ctx, scratch + out_len, &fin_len) == 1;
    if (ok && encrypt) {
        ok = EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, 16, tag16) == 1;
    }
    EVP_CIPHER_CTX_free(ctx);
    if (ok && len > 0) std::memcpy(out, scratch, len);
    return ok;
#else
    (void)encrypt; (void)key; (void)iv12; (void)aad; (void)aad_len;
    (void)in; (void)len; (void)out; (void)tag16;
    return false;
#endif
}

bool set_nonblocking_fd(int fd) {
    if (fd < 0) return false;
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) flags = 0;
    if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) return false;
#if defined(__APPLE__) && defined(SO_NOSIGPIPE)
    int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    return true;
}

void set_nodelay_fd(int fd) {
#ifdef TCP_NODELAY
    int one = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#else
    (void)fd;
#endif
}

sockaddr_in loopback_addr(uint16_t port) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return a;
}

bool parse_mac_token(std::string_view token, Endpoint& out) {
    Endpoint ep;
    ep.kind = Endpoint::Kind::Radio;
    if (!from_hex(token, ep.mac, 6)) return false;
    if ((ep.mac[0] & 1u) != 0) return false; // reject multicast/broadcast in voter roster
    bool any_nonzero = false;
    for (uint8_t b : ep.mac) if (b != 0) any_nonzero = true;
    if (!any_nonzero) return false;
    out = ep;
    return true;
}

bool parse_udp_token(std::string_view token, Endpoint& out) {
    const auto colon = token.find(':');
    if (colon == std::string_view::npos || colon == 0 || colon + 1 >= token.size()) return false;
    const std::string ip_str(token.substr(0, colon));
    const std::string_view port_sv = token.substr(colon + 1);
    if (port_sv.size() > 5) return false;
    unsigned port_val = 0;
    for (char c : port_sv) {
        if (c < '0' || c > '9') return false;
        port_val = port_val * 10 + static_cast<unsigned>(c - '0');
    }
    if (port_val == 0 || port_val > 65535) return false;
    in_addr addr{};
    if (inet_pton(AF_INET, ip_str.c_str(), &addr) != 1) return false;
    Endpoint ep;
    ep.kind = Endpoint::Kind::Udp;
    ep.ipv4 = addr.s_addr;
    ep.port = htons(static_cast<uint16_t>(port_val));
    out = ep;
    return true;
}

std::string format_endpoint(const Endpoint& ep) {
    if (ep.kind == Endpoint::Kind::Radio) {
        return to_hex(ep.mac, 6);
    }
    if (ep.kind == Endpoint::Kind::Udp) {
        in_addr a{};
        a.s_addr = ep.ipv4;
        char ip_buf[INET_ADDRSTRLEN] = {};
        inet_ntop(AF_INET, &a, ip_buf, sizeof(ip_buf));
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%s:%u", ip_buf, static_cast<unsigned>(ntohs(ep.port)));
        return buf;
    }
    return {};
}

std::vector<std::string_view> split_csv(std::string_view text) {
    std::vector<std::string_view> parts;
    size_t start = 0;
    while (start <= text.size()) {
        const size_t comma = text.find(',', start);
        if (comma == std::string_view::npos) {
            parts.push_back(text.substr(start));
            break;
        }
        parts.push_back(text.substr(start, comma - start));
        start = comma + 1;
    }
    return parts;
}

int parse_now_channel(std::string_view tok) {
    if (tok.substr(0, 4) != "now:") return 0;
    tok.remove_prefix(4);
    if (tok.empty() || tok.size() > 2) return 0;
    unsigned ch = 0;
    for (char c : tok) {
        if (c < '0' || c > '9') return 0;
        ch = ch * 10 + static_cast<unsigned>(c - '0');
    }
    return (ch >= 1 && ch <= 13) ? static_cast<int>(ch) : 0;
}

bool parse_uint(std::string_view tok, unsigned& out) {
    if (tok.empty() || tok.size() > 6) return false;
    unsigned v = 0;
    for (char c : tok) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + static_cast<unsigned>(c - '0');
    }
    out = v;
    return true;
}

#ifdef ESP_PLATFORM
struct RadioRaw {
    uint8_t mac[6];
    uint16_t size;
    uint8_t bytes[Datagram::kRadioMtu];
};
std::atomic<QueueHandle_t> g_radio_inbox{nullptr};
std::atomic<SemaphoreHandle_t> g_radio_wake{nullptr};
#endif

// Physical UDP or ESP-NOW driver with event-driven wakeup.
struct PhysicalDriver : Driver {
    Config cfg;
    int udp_fd{-1};
    int wake_fd{-1};
    uint16_t wake_port{0};
#ifdef ESP_PLATFORM
    QueueHandle_t queue{nullptr};
    SemaphoreHandle_t sem{nullptr};
#endif

    ~PhysicalDriver() override {
        close_all();
    }

    void close_all() {
#ifdef ESP_PLATFORM
        QueueHandle_t expected_q = queue;
        g_radio_inbox.compare_exchange_strong(expected_q, nullptr);
        SemaphoreHandle_t expected_s = sem;
        g_radio_wake.compare_exchange_strong(expected_s, nullptr);
        if (queue) {
            vQueueDelete(queue);
            queue = nullptr;
        }
        if (sem) {
            vSemaphoreDelete(sem);
            sem = nullptr;
        }
#endif
        if (udp_fd >= 0) {
            ::close(udp_fd);
            udp_fd = -1;
        }
        if (wake_fd >= 0) {
            ::close(wake_fd);
            wake_fd = -1;
            wake_port = 0;
        }
    }

    size_t mtu() const override {
#ifdef ESP_PLATFORM
        if (cfg.channel == 0 && osal::System::get_total_psram_bytes() == 0) {
            return 576;
        }
#endif
        return cfg.channel > 0 ? Datagram::kRadioMtu : Datagram::kUdpMtu;
    }

    bool init(const Config& c) {
        cfg = c;
        if (cfg.channel > 0) {
#if defined(ESP_PLATFORM) && SOC_WIFI_SUPPORTED
            if (cfg.is_voter()) {
                uint8_t own[6] = {};
                if (esp_read_mac(own, ESP_MAC_WIFI_STA) != ESP_OK ||
                    cfg.id - 1 >= cfg.voter_list.size() ||
                    std::memcmp(own, cfg.voter_list[cfg.id - 1].mac, 6) != 0) {
                    return false;
                }
            }
            const size_t queue_depth = (osal::System::get_total_psram_bytes() > 0 || cfg.is_voter()) ? 24 : 8;
            queue = xQueueCreate(queue_depth, sizeof(RadioRaw));
            sem = xSemaphoreCreateBinary();
            if (!queue || !sem) {
                close_all();
                return false;
            }
            g_radio_wake.store(sem, std::memory_order_release);
            g_radio_inbox.store(queue, std::memory_order_release);
            return true;
#else
            return false;
#endif
        }

        // UDP transport
        udp_fd = ::socket(AF_INET, SOCK_DGRAM, 0);
        if (!set_nonblocking_fd(udp_fd)) {
            close_all();
            return false;
        }
        int reuse = 1;
        ::setsockopt(udp_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

        sockaddr_in bind_addr{};
        bind_addr.sin_family = AF_INET;
        if (cfg.bind_endpoint.kind == Endpoint::Kind::Udp) {
            bind_addr.sin_port = cfg.bind_endpoint.port;
#ifdef ESP_PLATFORM
            // AP+STA may obtain its DHCP address after the link binds.
            bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
#else
            bind_addr.sin_addr.s_addr = cfg.bind_endpoint.ipv4;
#endif
        } else {
            // Dynamic UDP worker: bind an ephemeral UDP port on all interfaces.
            bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
            bind_addr.sin_port = 0;
        }
        if (::bind(udp_fd, reinterpret_cast<sockaddr*>(&bind_addr), sizeof(bind_addr)) != 0) {
            close_all();
            return false;
        }

        // Wakeup socket so local writers/streams wake select() immediately.
        wake_fd = ::socket(AF_INET, SOCK_DGRAM, 0);
        if (set_nonblocking_fd(wake_fd)) {
            auto lo = loopback_addr(0);
            socklen_t len = sizeof(lo);
            if (::bind(wake_fd, reinterpret_cast<sockaddr*>(&lo), sizeof(lo)) == 0 &&
                ::getsockname(wake_fd, reinterpret_cast<sockaddr*>(&lo), &len) == 0) {
                wake_port = ntohs(lo.sin_port);
            } else {
                ::close(wake_fd);
                wake_fd = -1;
            }
        }
        return true;
    }

    bool send(const Datagram& d) override {
        Endpoint target = d.endpoint;
        if (!target.valid()) {
            if (d.peer == 0 || d.peer > cfg.voter_list.size()) return false;
            target = cfg.voter_list[d.peer - 1];
        }
        if (cfg.channel > 0) {
            if (target.kind != Endpoint::Kind::Radio || d.size > Datagram::kRadioMtu) return false;
            return ipc::ChannelManager::instance().send_radio(target.mac, d.bytes, d.size);
        }
        if (udp_fd < 0 || target.kind != Endpoint::Kind::Udp) return false;
        sockaddr_in dst{};
        dst.sin_family = AF_INET;
        dst.sin_addr.s_addr = target.ipv4;
        dst.sin_port = target.port;
        return ::sendto(udp_fd, d.bytes, d.size, 0, reinterpret_cast<sockaddr*>(&dst), sizeof(dst)) ==
               static_cast<ssize_t>(d.size);
    }

    bool receive(Datagram& d) override {
        if (cfg.channel > 0) {
#ifdef ESP_PLATFORM
            if (!queue) return false;
            RadioRaw raw;
            if (xQueueReceive(queue, &raw, 0) != pdTRUE) return false;
            d.endpoint = Endpoint{};
            d.endpoint.kind = Endpoint::Kind::Radio;
            std::memcpy(d.endpoint.mac, raw.mac, 6);
            d.size = raw.size;
            std::memcpy(d.bytes, raw.bytes, raw.size);
            d.peer = 0;
            for (size_t i = 0; i < cfg.voter_list.size(); ++i) {
                if (std::memcmp(cfg.voter_list[i].mac, raw.mac, 6) == 0) {
                    d.peer = static_cast<unsigned>(i + 1);
                    break;
                }
            }
            return true;
#else
            (void)d;
            return false;
#endif
        }

        if (udp_fd < 0) return false;
        sockaddr_in src{};
        socklen_t len = sizeof(src);
        const ssize_t n = ::recvfrom(udp_fd, d.bytes, sizeof(d.bytes), 0, reinterpret_cast<sockaddr*>(&src), &len);
        if (n <= 0) return false;
        d.size = static_cast<size_t>(n);
        d.endpoint = Endpoint{};
        d.endpoint.kind = Endpoint::Kind::Udp;
        d.endpoint.ipv4 = src.sin_addr.s_addr;
        d.endpoint.port = src.sin_port;
        d.peer = 0;
        for (size_t i = 0; i < cfg.voter_list.size(); ++i) {
            if (cfg.voter_list[i].ipv4 == d.endpoint.ipv4 && cfg.voter_list[i].port == d.endpoint.port) {
                d.peer = static_cast<unsigned>(i + 1);
                break;
            }
        }
        return true;
    }

    void wake() override {
#ifdef ESP_PLATFORM
        if (sem) {
            xSemaphoreGive(sem);
            return;
        }
#endif
        if (wake_fd >= 0 && wake_port != 0) {
            auto lo = loopback_addr(wake_port);
            const uint8_t one = 1;
            (void)::sendto(wake_fd, &one, 1, 0, reinterpret_cast<sockaddr*>(&lo), sizeof(lo));
        }
    }

    void wait_with_sockets(const std::vector<int>& read_fds, const std::vector<int>& write_fds, uint32_t timeout_ms) {
#ifdef ESP_PLATFORM
        if (cfg.channel > 0 && sem) {
            // In radio mode wake_sem triggers in <20us when any ESP-NOW frame or
            // local wake() arrives; cap idle block to 1 tick so local loopback
            // sockets are serviced promptly.
            if (read_fds.empty() && write_fds.empty()) {
                TickType_t ticks = pdMS_TO_TICKS(std::min<uint32_t>(timeout_ms, 20));
                if (ticks == 0) ticks = 1;
                xSemaphoreTake(sem, ticks);
                return;
            }
            // Poll loopback descriptors non-blockingly first; only wait on sem if idle.
            fd_set rfds, wfds;
            FD_ZERO(&rfds);
            FD_ZERO(&wfds);
            int maxfd = -1;
            for (int f : read_fds) { if (f >= 0) { FD_SET(f, &rfds); maxfd = std::max(maxfd, f); } }
            for (int f : write_fds) { if (f >= 0) { FD_SET(f, &wfds); maxfd = std::max(maxfd, f); } }
            if (maxfd >= 0) {
                timeval zero{};
                if (::select(maxfd + 1, &rfds, &wfds, nullptr, &zero) > 0) return;
            }
            xSemaphoreTake(sem, 1);
            return;
        }
#endif
        fd_set rfds, wfds;
        FD_ZERO(&rfds);
        FD_ZERO(&wfds);
        int maxfd = -1;
        auto add_r = [&](int f) {
            if (f >= 0
#ifndef ESP_PLATFORM
                && f < FD_SETSIZE
#endif
            ) {
                FD_SET(f, &rfds);
                maxfd = std::max(maxfd, f);
            }
        };
        auto add_w = [&](int f) {
            if (f >= 0
#ifndef ESP_PLATFORM
                && f < FD_SETSIZE
#endif
            ) {
                FD_SET(f, &wfds);
                maxfd = std::max(maxfd, f);
            }
        };
        add_r(udp_fd);
        add_r(wake_fd);
        for (int f : read_fds) add_r(f);
        for (int f : write_fds) add_w(f);
        if (maxfd < 0) {
            Driver::wait(timeout_ms);
            return;
        }
        timeval tv{};
        tv.tv_sec = static_cast<long>(timeout_ms / 1000);
        tv.tv_usec = static_cast<long>((timeout_ms % 1000) * 1000);
        const int r = ::select(maxfd + 1, &rfds, &wfds, nullptr, &tv);
        if (r > 0 && wake_fd >= 0 && FD_ISSET(wake_fd, &rfds)) {
            uint8_t drain[32];
            while (::recv(wake_fd, drain, sizeof(drain), 0) > 0) {}
        }
    }
};

// Sliding 64-packet anti-replay state + boot-salt session verification.
struct ReplayPeer {
    uint8_t salt[6]{};
    uint64_t max_seq{0};
    uint64_t bitmap{0};
    bool has_salt{false};
    bool verified{false}; // for cls==1 voter traffic, requires challenge/response on salt change

    // Pending challenge for a new unverified voter salt
    bool challenging{false};
    uint8_t pending_salt[6]{};
    uint8_t challenge[8]{};
    uint64_t challenge_sent_ms{0};

    // Retired salts from earlier reboots (never accepted again)
    std::array<std::array<uint8_t, 6>, 4> retired{};
    size_t retired_idx{0};
    size_t retired_count{0};

    bool is_retired(const uint8_t s[6]) const {
        for (size_t i = 0; i < retired_count; ++i) {
            if (std::memcmp(retired[i].data(), s, 6) == 0) return true;
        }
        return false;
    }

    void retire_current() {
        if (!has_salt) return;
        std::memcpy(retired[retired_idx].data(), salt, 6);
        retired_idx = (retired_idx + 1) % retired.size();
        if (retired_count < retired.size()) ++retired_count;
    }

    bool check_and_record(uint64_t seq) {
        if (seq == 0) return false;
        if (max_seq == 0) {
            max_seq = seq;
            bitmap = 1ULL;
            return true;
        }
        if (seq > max_seq) {
            const uint64_t shift = seq - max_seq;
            bitmap = (shift >= 64) ? 1ULL : ((bitmap << shift) | 1ULL);
            max_seq = seq;
            return true;
        }
        const uint64_t diff = max_seq - seq;
        if (diff >= 64) return false;
        const uint64_t mask = (uint64_t{1} << diff);
        if (bitmap & mask) return false;
        bitmap |= mask;
        return true;
    }
};

struct SubkeyCacheEntry {
    uint8_t cls{0};
    uint32_t src_id{0};
    uint8_t salt[6]{};
    KeyBytes key{};
    uint64_t used_ms{0};
};

struct TxSegment {
    uint32_t seq{0};
    bool fin{false};
    bool sacked{false};
    std::string data;
    uint64_t sent_ms{0};
};

struct Stream {
    int fd{-1};
    bool initiator{false};
    bool reverse{false};
    bool tcp_connecting{false};
    uint32_t peer_id{0};
    Endpoint peer_ep{};
    uint16_t target_port{0};
    std::string cookie;

    uint32_t tx_next{1};
    std::deque<TxSegment> tx_win;
    bool local_eof{false};
    bool peer_win_open{true};

    uint32_t rx_next{1};
    std::map<uint32_t, std::pair<bool, std::string>> rx_ooo;
    std::string to_tcp;
    bool remote_eof{false};
    bool shutdown_wr_done{false};

    int local_fd{-1};
    bool local_connecting{false};
    std::string to_local;

    uint64_t open_retry_ms{0};
    uint64_t last_rx_ms{0};
    uint64_t last_tx_ms{0};
    uint64_t keepalive_ms{0};
    uint64_t time_wait_until{0};

    ~Stream() {
        if (fd >= 0) ::close(fd);
        if (local_fd >= 0) ::close(local_fd);
    }
    Stream() = default;
    Stream(const Stream&) = delete;
    Stream& operator=(const Stream&) = delete;
    Stream(Stream&& o) noexcept { *this = std::move(o); }
    Stream& operator=(Stream&& o) noexcept {
        if (this != &o) {
            if (fd >= 0) ::close(fd);
            if (local_fd >= 0) ::close(local_fd);
            fd = o.fd; o.fd = -1;
            local_fd = o.local_fd; o.local_fd = -1;
            local_connecting = o.local_connecting;
            to_local = std::move(o.to_local);
            initiator = o.initiator; reverse = o.reverse; tcp_connecting = o.tcp_connecting;
            peer_id = o.peer_id; peer_ep = o.peer_ep; target_port = o.target_port;
            cookie = std::move(o.cookie);
            tx_next = o.tx_next; tx_win = std::move(o.tx_win);
            local_eof = o.local_eof; peer_win_open = o.peer_win_open;
            rx_next = o.rx_next; rx_ooo = std::move(o.rx_ooo);
            to_tcp = std::move(o.to_tcp); remote_eof = o.remote_eof;
            shutdown_wr_done = o.shutdown_wr_done;
            open_retry_ms = o.open_retry_ms; last_rx_ms = o.last_rx_ms;
            last_tx_ms = o.last_tx_ms; keepalive_ms = o.keepalive_ms;
            time_wait_until = o.time_wait_until;
        }
        return *this;
    }
};

struct WorkerRecord {
    uint32_t node_id{0};
    Endpoint endpoint{};
    uint16_t kubelet_port{7000};
    uint64_t last_seen_ms{0};
};

struct ReverseListener {
    std::string node_name;
    int fd{-1};
    uint16_t local_port{0};
    uint64_t last_used_ms{0};
    ~ReverseListener() {
        if (fd >= 0) ::close(fd);
    }
    ReverseListener() = default;
    ReverseListener(const ReverseListener&) = delete;
    ReverseListener& operator=(const ReverseListener&) = delete;
    ReverseListener(ReverseListener&& o) noexcept
        : node_name(std::move(o.node_name)), fd(o.fd), local_port(o.local_port), last_used_ms(o.last_used_ms) {
        o.fd = -1;
    }
    ReverseListener& operator=(ReverseListener&& o) noexcept {
        if (this != &o) {
            if (fd >= 0) ::close(fd);
            node_name = std::move(o.node_name);
            fd = o.fd;
            o.fd = -1;
            local_port = o.local_port;
            last_used_ms = o.last_used_ms;
        }
        return *this;
    }
};

struct LinkRuntime {
    Config cfg;
    uint32_t self_id{0};
    KeyBytes worker_key{};
    KeyBytes vote_key{};
    bool has_vote_key{false};

    Driver* driver{nullptr};
    bool custom_driver{false};
    PhysicalDriver physical;
    std::unique_ptr<Quorum> quorum;

    // Packet transmission state (leaf lock: safe to call from any thread)
    std::mutex tx_mutex;
    uint8_t self_salt[6]{};
    uint64_t tx_seq{0};
    KeyBytes tx_subkey_cls0{};
    KeyBytes tx_subkey_cls1{};

    // Shared state between pump thread and external callers
    std::mutex state_mutex;
    std::string local_worker_name;
    uint16_t local_kubelet_port{0};
    std::function<void()> local_sync_cb;
    std::map<std::string, WorkerRecord> workers;
    std::map<uint32_t, Endpoint> peer_endpoints; // dynamic peer_id -> latest endpoint
    std::vector<ReverseListener> rev_listeners;

    // Pump-thread owned state
    int proxy_listener{-1};
    uint16_t bound_proxy_port{0};
    std::map<std::string, Stream> streams;
    std::deque<std::pair<uint32_t, std::string>> opened_ids; // anti-replay for 'O'
    uint8_t cookie_secret[32]{};

    // Cached leader discovery on workers / standbys
    uint32_t cached_leader_id{0};
    Endpoint cached_leader_ep{};
    uint64_t cached_leader_ballot{0};
    std::string cached_leader_cookie;
    uint64_t cached_leader_ms{0};
    std::string discovery_nonce;
    uint64_t next_discovery_ms{0};
    uint64_t next_worker_beacon_ms{0};

    // Anti-replay, subkey cache & reusable packet buffers (pump/tx owned, off thread stack)
    std::map<uint64_t, ReplayPeer> replay_peers; // key = (uint64_t(cls) << 32) | src_id
    std::array<SubkeyCacheEntry, 16> subkey_cache{};
    Datagram tx_datagram{};
    Datagram rx_datagram{};
    std::array<uint8_t, Datagram::kMaxBytes> rx_plain{};
    std::array<char, Datagram::kMaxBytes> io_buf{};

    std::atomic<bool> running{false};
    std::unique_ptr<osal::Thread> thread;

    ~LinkRuntime() {
        shutdown();
    }

    void shutdown() {
        running.store(false, std::memory_order_release);
        if (driver) driver->wake();
        if (thread && thread->is_joinable()) {
            thread->join();
            thread.reset();
        }
        if (proxy_listener >= 0) {
            ::close(proxy_listener);
            proxy_listener = -1;
        }
        streams.clear();
        rev_listeners.clear();
        physical.close_all();
    }

    bool is_serving_leader() const {
        if (!cfg.is_voter()) return false;
        return !quorum || quorum->leader();
    }

    uint64_t current_ballot() const {
        if (!cfg.is_voter()) return 0;
        return quorum ? quorum->ballot() : 1ULL;
    }

    size_t max_inner_msg() const {
        const size_t m = std::min(driver->mtu(), Datagram::kMaxBytes);
        return m > kWireOverhead ? (m - kWireOverhead) : 0;
    }

    size_t max_stream_data_chunk() const {
        const size_t m = max_inner_msg();
        return m > 22 ? (m - 22) : 0;
    }

    const KeyBytes& lookup_rx_subkey(uint8_t cls, uint32_t src_id, const uint8_t salt[6], uint64_t now) {
        size_t oldest = 0;
        for (size_t i = 0; i < subkey_cache.size(); ++i) {
            auto& e = subkey_cache[i];
            if (e.used_ms != 0 && e.cls == cls && e.src_id == src_id && std::memcmp(e.salt, salt, 6) == 0) {
                e.used_ms = now ? now : 1;
                return e.key;
            }
            if (e.used_ms < subkey_cache[oldest].used_ms) oldest = i;
        }
        auto& dst = subkey_cache[oldest];
        dst.cls = cls;
        dst.src_id = src_id;
        std::memcpy(dst.salt, salt, 6);
        dst.key = derive_subkey(cls == 1 ? vote_key : worker_key, cls, src_id, salt);
        dst.used_ms = now ? now : 1;
        return dst.key;
    }

    bool send_packet(uint32_t dst_id, unsigned voter_peer, const Endpoint& ep, uint8_t cls,
                     std::string_view payload) {
        if (payload.empty() || payload.size() > max_inner_msg()) return false;
        if (cls == 1 && !has_vote_key) return false;

        std::lock_guard<std::mutex> lock(tx_mutex);
        const uint64_t seq = ++tx_seq;
        if (seq >= (uint64_t{1} << 48)) return false;

        Datagram& d = tx_datagram;
        d.peer = voter_peer;
        d.endpoint = ep;
        d.size = kWireOverhead + payload.size();

        uint8_t* p = d.bytes;
        p[0] = 'K';
        p[1] = 'L';
        p[2] = 2;
        p[3] = cls;
        write_le32(p + 4, self_id);
        write_le32(p + 8, dst_id);
        std::memcpy(p + 12, self_salt, 6);
        write_le48(p + 18, seq);

        const KeyBytes& key = (cls == 1) ? tx_subkey_cls1 : tx_subkey_cls0;
        if (!aead_gcm(true, key, p + 12, p, kAadBytes,
                      reinterpret_cast<const uint8_t*>(payload.data()), payload.size(),
                      p + kAadBytes, p + kAadBytes + payload.size())) {
            return false;
        }
        return driver->send(d);
    }

    void send_to_voter(unsigned voter_id, std::string_view payload, uint8_t cls = 0) {
        if (voter_id == 0) return;
        Endpoint ep{};
        if (voter_id <= cfg.voter_list.size()) {
            ep = cfg.voter_list[voter_id - 1];
        } else {
            std::lock_guard<std::mutex> lock(state_mutex);
            auto it = peer_endpoints.find(voter_id);
            if (it != peer_endpoints.end()) ep = it->second;
        }
        send_packet(voter_id, voter_id, ep, cls, payload);
    }

    void broadcast_to_voters(std::string_view payload) {
        if (!cfg.voter_list.empty()) {
            for (unsigned i = 1; i <= cfg.voter_list.size(); ++i) {
                if (cfg.is_voter() && i == self_id) continue;
                send_packet(i, i, cfg.voter_list[i - 1], 0, payload);
            }
            return;
        }
        if (cfg.channel > 0) {
            Endpoint bcast;
            bcast.kind = Endpoint::Kind::Radio;
            std::memset(bcast.mac, 0xFF, 6);
            send_packet(0, 0, bcast, 0, payload);
        }
    }

    std::string make_stateless_cookie(uint32_t client_id, uint64_t bucket) const {
        osal::Sha256 sha;
        sha.update(cookie_secret, sizeof(cookie_secret));
        uint8_t buf[12];
        write_le32(buf, client_id);
        write_le64(buf + 4, bucket);
        sha.update(buf, sizeof(buf));
        auto d = sha.finish();
        return std::string(reinterpret_cast<const char*>(d.data()), 8);
    }

    bool verify_stateless_cookie(uint32_t client_id, std::string_view cookie, uint64_t now) const {
        if (cookie.size() != 8) return false;
        const uint64_t bucket = now / 30000ULL;
        if (make_stateless_cookie(client_id, bucket) == cookie) return true;
        if (bucket > 0 && make_stateless_cookie(client_id, bucket - 1) == cookie) return true;
        return false;
    }

    static std::string random_token8() {
        std::string s(8, '\0');
        if (!csprng_bytes(s.data(), s.size())) return {};
        return s;
    }

    void send_discovery_probe(uint64_t now) {
        if (discovery_nonce.size() != 8) discovery_nonce = random_token8();
        if (discovery_nonce.empty()) return;
        std::string msg;
        msg.reserve(9);
        msg.push_back('D');
        msg += discovery_nonce;
        broadcast_to_voters(msg);
        next_discovery_ms = now + 200;
    }

    void send_worker_beacon(uint64_t now) {
        std::string name;
        uint16_t kport = 0;
        {
            std::lock_guard<std::mutex> lock(state_mutex);
            name = local_worker_name;
            kport = local_kubelet_port;
        }
        if (name.empty() || name.size() > 63) return;
        std::string msg;
        msg.reserve(3 + name.size());
        msg.push_back('W');
        uint8_t pb[2];
        write_le16(pb, kport);
        msg.append(reinterpret_cast<const char*>(pb), 2);
        msg += name;

        if (is_serving_leader()) {
            // Leader registers itself locally without radio traffic.
            std::lock_guard<std::mutex> lock(state_mutex);
            workers[name] = WorkerRecord{self_id, Endpoint{}, kport, now};
        } else if (cached_leader_id != 0 && now - cached_leader_ms < 6000) {
            send_packet(cached_leader_id, cached_leader_id <= cfg.voters ? cached_leader_id : 0,
                        cached_leader_ep, 0, msg);
        } else {
            broadcast_to_voters(msg);
        }
        next_worker_beacon_ms = now + 4000;
    }

    void send_stream_ack(const std::string& id, Stream& s, uint64_t now) {
        uint8_t sack = 0;
        for (unsigned bit = 0; bit < 8; ++bit) {
            if (s.rx_ooo.count(s.rx_next + 1 + bit)) sack |= static_cast<uint8_t>(1u << bit);
        }
        const uint8_t win_open = (s.to_tcp.size() < max_stream_buffer() / 2) ? 1u : 0u;
        uint8_t tail[6];
        write_le32(tail, s.rx_next);
        tail[4] = sack;
        tail[5] = win_open;

        std::string msg;
        msg.reserve(23);
        msg.push_back('K');
        msg += id;
        msg += s.cookie;
        msg.append(reinterpret_cast<const char*>(tail), 6);
        send_packet(s.peer_id, s.peer_id <= cfg.voters ? s.peer_id : 0, s.peer_ep, 0, msg);
        s.last_tx_ms = now;
    }

    void send_stream_seg(const std::string& id, Stream& s, TxSegment& seg, uint64_t now) {
        uint8_t hdr[5];
        write_le32(hdr, seg.seq);
        hdr[4] = seg.fin ? 1u : 0u;

        std::string msg;
        msg.reserve(22 + seg.data.size());
        msg.push_back('B');
        msg += id;
        msg += s.cookie;
        msg.append(reinterpret_cast<const char*>(hdr), 5);
        msg += seg.data;
        send_packet(s.peer_id, s.peer_id <= cfg.voters ? s.peer_id : 0, s.peer_ep, 0, msg);
        seg.sent_ms = now;
        s.last_tx_ms = now;
    }

    void send_stream_reset(const std::string& id, uint32_t peer_id, const Endpoint& ep, const std::string& cookie) {
        if (id.size() != 8 || cookie.size() != 8 || peer_id == 0) return;
        std::string msg;
        msg.reserve(17);
        msg.push_back('R');
        msg += id;
        msg += cookie;
        send_packet(peer_id, peer_id <= cfg.voters ? peer_id : 0, ep, 0, msg);
    }

    bool connect_local_target(Stream& s, uint16_t port) {
        s.fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (s.fd < 0 || !set_nonblocking_fd(s.fd)) {
            if (s.fd >= 0) { ::close(s.fd); s.fd = -1; }
            return false;
        }
        set_nodelay_fd(s.fd);
        auto a = loopback_addr(port);
        if (::connect(s.fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0) {
            s.tcp_connecting = false;
            return true;
        }
        if (errno == EINPROGRESS) {
            s.tcp_connecting = true;
            return true;
        }
        ::close(s.fd);
        s.fd = -1;
        return false;
    }

    void handle_link_message(uint32_t src_id, const Endpoint& src_ep, const std::string& msg, uint64_t now) {
        if (msg.empty()) return;
        {
            std::lock_guard<std::mutex> lock(state_mutex);
            if (src_ep.valid()) peer_endpoints[src_id] = src_ep;
        }

        const char kind = msg[0];

        // 1. Leader Discovery Probe ('D' -> 'L')
        if (kind == 'D' && msg.size() == 9) {
            if (!is_serving_leader()) return;
            const std::string cookie = make_stateless_cookie(src_id, now / 30000ULL);
            uint8_t bbuf[8];
            write_le64(bbuf, current_ballot());
            std::string reply;
            reply.reserve(25);
            reply.push_back('L');
            reply.append(msg, 1, 8);
            reply.append(reinterpret_cast<const char*>(bbuf), 8);
            reply += cookie;
            send_packet(src_id, src_id <= cfg.voters ? src_id : 0, src_ep, 0, reply);
            return;
        }

        if (kind == 'L' && msg.size() == 25) {
            if (src_id == 0 || (cfg.voters > 0 && src_id > cfg.voters)) return;
            const uint64_t leader_b = read_le64(msg.data() + 9);
            const std::string cookie = msg.substr(17, 8);
            if (leader_b >= cached_leader_ballot || now - cached_leader_ms > 2500) {
                cached_leader_id = src_id;
                cached_leader_ep = src_ep;
                cached_leader_ballot = leader_b;
                cached_leader_cookie = cookie;
                cached_leader_ms = now;
                discovery_nonce = random_token8();
                // Immediately send 'O' for any pending streams waiting for a leader.
                for (auto& [sid, st] : streams) {
                    if (st.initiator && !st.reverse && st.peer_id == 0) {
                        st.open_retry_ms = 0;
                    }
                }
            }
            return;
        }

        // 2. Worker Presence ('W') and Instant Sync Wakeup ('N')
        if (kind == 'W' && msg.size() >= 4 && msg.size() <= 66) {
            if (!is_serving_leader()) return;
            const uint16_t kport = read_le16(msg.data() + 1);
            const std::string wname = msg.substr(3);
            {
                std::lock_guard<std::mutex> lock(state_mutex);
                workers[wname] = WorkerRecord{src_id, src_ep, kport, now};
            }
            // Reply with 'L' so workers without prior discovery cache the active leader at once.
            const std::string cookie = make_stateless_cookie(src_id, now / 30000ULL);
            uint8_t bbuf[8];
            write_le64(bbuf, current_ballot());
            std::string reply(1, 'L');
            reply.append(8, '\0');
            reply.append(reinterpret_cast<const char*>(bbuf), 8);
            reply += cookie;
            send_packet(src_id, src_id <= cfg.voters ? src_id : 0, src_ep, 0, reply);
            return;
        }

        if (kind == 'N' && msg.size() == 1) {
            std::function<void()> cb;
            {
                std::lock_guard<std::mutex> lock(state_mutex);
                cb = local_sync_cb;
            }
            if (cb) cb();
            return;
        }

        // 3. Forward Stream Open ('O', worker/standby -> leader API)
        if (kind == 'O' && msg.size() == 19) {
            if (!is_serving_leader()) return;
            const std::string sid = msg.substr(1, 8);
            const std::string_view cookie(msg.data() + 11, 8);
            if (!verify_stateless_cookie(src_id, cookie, now)) return;

            auto it = streams.find(sid);
            if (it == streams.end()) {
                for (const auto& prev : opened_ids) {
                    if (prev.first == src_id && prev.second == sid) return; // closed stream replay
                }
                if (active_streams_count(streams) >= max_streams_limit()) return;
                const std::string scookie = random_token8();
                if (scookie.empty()) return;
                Stream st;
                st.initiator = false;
                st.reverse = false;
                st.peer_id = src_id;
                st.peer_ep = src_ep;
                st.target_port = cfg.api;
                st.cookie = scookie;
                st.last_rx_ms = st.last_tx_ms = now;
                if (!connect_local_target(st, cfg.api)) return;
                opened_ids.emplace_back(src_id, sid);
                if (opened_ids.size() > 64) opened_ids.pop_front();
                it = streams.emplace(sid, std::move(st)).first;
            }
            if (it->second.peer_id == src_id && !it->second.initiator) {
                it->second.peer_ep = src_ep;
                std::string reply = "C" + sid + it->second.cookie;
                send_packet(src_id, src_id <= cfg.voters ? src_id : 0, src_ep, 0, reply);
            }
            return;
        }

        // 4. Reverse Stream Open ('o', leader -> worker PodServer)
        if (kind == 'o' && msg.size() == 11) {
            if (cfg.voters > 0 && (src_id == 0 || src_id > cfg.voters)) return;
            uint16_t allowed_port = 0;
            {
                std::lock_guard<std::mutex> lock(state_mutex);
                allowed_port = local_kubelet_port;
            }
            const std::string sid = msg.substr(1, 8);
            const uint16_t port = read_le16(msg.data() + 9);
            if (allowed_port == 0 || port != allowed_port) return;

            auto it = streams.find(sid);
            if (it == streams.end()) {
                for (const auto& prev : opened_ids) {
                    if (prev.first == src_id && prev.second == sid) return;
                }
                if (active_streams_count(streams) >= max_streams_limit()) return;
                const std::string scookie = random_token8();
                if (scookie.empty()) return;
                Stream st;
                st.initiator = false;
                st.reverse = true;
                st.peer_id = src_id;
                st.peer_ep = src_ep;
                st.target_port = allowed_port;
                st.cookie = scookie;
                st.last_rx_ms = st.last_tx_ms = now;
                if (!connect_local_target(st, allowed_port)) return;
                opened_ids.emplace_back(src_id, sid);
                if (opened_ids.size() > 64) opened_ids.pop_front();
                it = streams.emplace(sid, std::move(st)).first;
            }
            if (it->second.peer_id == src_id && !it->second.initiator) {
                it->second.peer_ep = src_ep;
                std::string reply = "C" + sid + it->second.cookie;
                send_packet(src_id, src_id <= cfg.voters ? src_id : 0, src_ep, 0, reply);
            }
            return;
        }

        // 5. Established stream frames ('C', 'B', 'K', 'P', 'R')
        if (msg.size() < 17) return;
        const std::string sid = msg.substr(1, 8);
        auto it = streams.find(sid);
        if (it == streams.end()) {
            // Unrecognized non-reset frame: tell peer to drop any stale half-open state.
            if (kind != 'R' && kind != 'C') {
                send_stream_reset(sid, src_id, src_ep, msg.substr(9, 8));
            }
            return;
        }
        Stream& s = it->second;

        if (kind == 'C' && msg.size() == 17) {
            if (!s.initiator) return;
            if (s.cookie.empty()) {
                if (!s.reverse && cached_leader_id != 0 && src_id != cached_leader_id) return;
                s.peer_id = src_id;
                s.peer_ep = src_ep;
                s.cookie = msg.substr(9, 8);
                s.last_rx_ms = now;
                s.open_retry_ms = 0;
            }
            return;
        }

        if (s.peer_id != src_id || s.cookie.size() != 8 || msg.compare(9, 8, s.cookie) != 0) return;
        s.peer_ep = src_ep;
        s.last_rx_ms = now;

        if (kind == 'R' && msg.size() == 17) {
            streams.erase(it);
            return;
        }

        if (kind == 'P' && msg.size() == 17) {
            send_stream_ack(sid, s, now);
            return;
        }

        if (kind == 'K' && msg.size() == 23) {
            const uint32_t ack_next = read_le32(msg.data() + 17);
            const uint8_t sack_mask = static_cast<uint8_t>(msg[21]);
            s.peer_win_open = (msg[22] != 0);

            while (!s.tx_win.empty() && s.tx_win.front().seq < ack_next) {
                s.tx_win.pop_front();
            }
            for (auto& seg : s.tx_win) {
                if (seg.seq > ack_next && seg.seq <= ack_next + 8) {
                    const unsigned bit = seg.seq - ack_next - 1;
                    if (sack_mask & (1u << bit)) seg.sacked = true;
                }
            }
            return;
        }

        if (kind == 'B' && msg.size() >= 22) {
            const uint32_t seq = read_le32(msg.data() + 17);
            const bool fin = (static_cast<uint8_t>(msg[21]) & 1u) != 0;
            const size_t dlen = msg.size() - 22;

            if (seq >= s.rx_next && seq < s.rx_next + max_window_segs()) {
                const size_t max_buf = max_stream_buffer();
                size_t ooo_bytes = 0;
                for (const auto& kv : s.rx_ooo) ooo_bytes += kv.second.second.size();
                if (seq == s.rx_next && (dlen == 0 || s.to_tcp.size() + dlen <= max_buf)) {
                    if (dlen > 0) s.to_tcp.append(msg, 22, dlen);
                    if (fin) s.remote_eof = true;
                    ++s.rx_next;
                    while (!s.remote_eof) {
                        auto oit = s.rx_ooo.find(s.rx_next);
                        if (oit == s.rx_ooo.end()) break;
                        if (!oit->second.second.empty() &&
                            s.to_tcp.size() + oit->second.second.size() > max_buf) {
                            break;
                        }
                        s.to_tcp += oit->second.second;
                        if (oit->second.first) s.remote_eof = true;
                        s.rx_ooo.erase(oit);
                        ++s.rx_next;
                    }
                } else if (seq > s.rx_next && !s.rx_ooo.count(seq) &&
                           s.rx_ooo.size() < max_window_segs() &&
                           s.to_tcp.size() + ooo_bytes + dlen <= max_buf) {
                    s.rx_ooo.emplace(seq, std::make_pair(fin, msg.substr(22, dlen)));
                }
            }
            send_stream_ack(sid, s, now);
        }
    }

    void process_datagram(const Datagram& d, uint64_t now) {
        if (d.size <= kWireOverhead || d.size > Datagram::kMaxBytes) return;
        const uint8_t* p = d.bytes;
        if (p[0] != 'K' || p[1] != 'L' || p[2] != 2) return;

        const uint8_t cls = p[3];
        if (cls > 1) return;
        if (cls == 1 && (!quorum || !has_vote_key)) return;

        const uint32_t src_id = read_le32(p + 4);
        const uint32_t dst_id = read_le32(p + 8);
        if (src_id == 0 || src_id == self_id) return;
        if (dst_id != 0 && dst_id != self_id) return;
        if (dst_id == 0 && (cls != 0 || !cfg.is_voter())) return;
        if (cls == 1 && src_id > cfg.voters) return;

        const uint8_t* salt = p + 12;
        const uint64_t seq = read_le48(p + 18);
        if (seq == 0) return;

        const size_t msg_len = d.size - kWireOverhead;
        const KeyBytes& subkey = lookup_rx_subkey(cls, src_id, salt, now);
        if (!aead_gcm(false, subkey, p + 12, p, kAadBytes,
                      p + kAadBytes, msg_len, rx_plain.data(),
                      const_cast<uint8_t*>(p + kAadBytes + msg_len))) {
            return;
        }
        const uint8_t* plain = rx_plain.data();

        const uint64_t replay_key = (static_cast<uint64_t>(cls) << 32) | src_id;
        if (replay_peers.size() > 128 && !replay_peers.count(replay_key)) {
            replay_peers.erase(replay_peers.begin());
        }
        ReplayPeer& rp = replay_peers[replay_key];

        if (rp.is_retired(salt)) return;

        if (cls == 1) {
            // Voter consensus session handshake prevents cross-boot replay of old ballots/heartbeats.
            if (msg_len == 15 && plain[0] == 'v') {
                if (std::memcmp(plain + 1, self_salt, 6) == 0) {
                    std::string resp(15, '\0');
                    resp[0] = 'w';
                    std::memcpy(resp.data() + 1, self_salt, 6);
                    std::memcpy(resp.data() + 7, plain + 7, 8);
                    send_to_voter(src_id, resp, 1);
                }
                return;
            }
            if (msg_len == 15 && plain[0] == 'w') {
                if (rp.challenging && std::memcmp(plain + 1, rp.pending_salt, 6) == 0 &&
                    std::memcmp(plain + 7, rp.challenge, 8) == 0) {
                    rp.retire_current();
                    std::memcpy(rp.salt, rp.pending_salt, 6);
                    rp.has_salt = true;
                    rp.verified = true;
                    rp.challenging = false;
                    rp.max_seq = 0;
                    rp.bitmap = 0;
                    rp.check_and_record(seq);
                }
                return;
            }
            if (!rp.has_salt || !rp.verified || std::memcmp(rp.salt, salt, 6) != 0) {
                if (!rp.challenging || std::memcmp(rp.pending_salt, salt, 6) != 0 ||
                    now - rp.challenge_sent_ms >= 150) {
                    std::memcpy(rp.pending_salt, salt, 6);
                    if (!csprng_bytes(rp.challenge, 8)) return;
                    rp.challenging = true;
                    rp.challenge_sent_ms = now;
                    std::string req(15, '\0');
                    req[0] = 'v';
                    std::memcpy(req.data() + 1, salt, 6);
                    std::memcpy(req.data() + 7, rp.challenge, 8);
                    send_to_voter(src_id, req, 1);
                }
                return;
            }
            if (!rp.check_and_record(seq)) return;

            if (d.endpoint.valid()) {
                std::lock_guard<std::mutex> lock(state_mutex);
                peer_endpoints[src_id] = d.endpoint;
            }
            std::string msg(reinterpret_cast<const char*>(plain), msg_len);
            quorum->receive(src_id, msg, now);
            return;
        }

        // Class 0 (link/stream/discovery): stream open uses stateless server cookies + opened_ids,
        // established streams use random 64-bit server cookies; track per-salt sliding replay window.
        if (!rp.has_salt || std::memcmp(rp.salt, salt, 6) != 0) {
            rp.retire_current();
            std::memcpy(rp.salt, salt, 6);
            rp.has_salt = true;
            rp.verified = true;
            rp.max_seq = 0;
            rp.bitmap = 0;
        }
        if (!rp.check_and_record(seq)) return;

        std::string msg(reinterpret_cast<const char*>(plain), msg_len);
        handle_link_message(src_id, d.endpoint, msg, now);
    }

    void accept_local_streams(uint64_t now) {
#ifdef ESP_PLATFORM
        // Cap active + TIME_WAIT stream table entries so delayed duplicates cannot grow unbounded.
        const size_t table_cap = osal::System::get_total_psram_bytes() > 0 ? 32 : 8;
        if (streams.size() >= table_cap) {
            for (auto tit = streams.begin(); tit != streams.end() && streams.size() >= table_cap;) {
                if (tit->second.time_wait_until != 0) tit = streams.erase(tit);
                else ++tit;
            }
        }
#endif
        // 1. Forward proxy listener (worker or standby voter -> leader API)
        const size_t max_st = max_streams_limit();
        size_t active_st = active_streams_count(streams);
        if (proxy_listener >= 0 && active_st < max_st) {
            for (int n = 0; n < 4 && active_st < max_st; ++n) {
                int fd = ::accept(proxy_listener, nullptr, nullptr);
                if (fd < 0) break;
                const std::string sid = random_token8();
                if (sid.empty() || !set_nonblocking_fd(fd) || streams.count(sid)) {
                    ::close(fd);
                    continue;
                }
                set_nodelay_fd(fd);
                Stream st;
                st.fd = fd;
                st.initiator = true;
                st.reverse = false;
                st.target_port = cfg.api;
                st.last_rx_ms = st.last_tx_ms = now;
                streams.emplace(sid, std::move(st));
                ++active_st;
            }
        }

        // 2. Reverse proxy listeners (leader -> linked worker PodServer)
        std::vector<std::tuple<int, uint32_t, Endpoint, uint16_t>> accepted_rev;
        {
            std::lock_guard<std::mutex> lock(state_mutex);
            for (auto it = rev_listeners.begin(); it != rev_listeners.end();) {
                if (it->fd >= 0 && active_st + accepted_rev.size() < max_st) {
                    int cfd = ::accept(it->fd, nullptr, nullptr);
                    if (cfd >= 0) {
                        it->last_used_ms = now;
                        auto wit = workers.find(it->node_name);
                        if (wit != workers.end() && set_nonblocking_fd(cfd)) {
                            set_nodelay_fd(cfd);
                            accepted_rev.emplace_back(cfd, wit->second.node_id,
                                                      wit->second.endpoint, wit->second.kubelet_port);
                        } else {
                            ::close(cfd);
                        }
                    }
                }
                if (now - it->last_used_ms > 20000) {
                    it = rev_listeners.erase(it);
                } else {
                    ++it;
                }
            }
        }
        for (auto& [cfd, wid, wep, wport] : accepted_rev) {
            const std::string sid = random_token8();
            if (sid.empty() || streams.count(sid)) {
                ::close(cfd);
                continue;
            }
            Stream st;
            st.fd = cfd;
            st.initiator = true;
            st.reverse = true;
            st.peer_id = wid;
            st.peer_ep = wep;
            st.target_port = wport;
            st.last_rx_ms = st.last_tx_ms = now;
            streams.emplace(sid, std::move(st));
        }
    }

    void service_streams(uint64_t now) {
        const size_t chunk_max = max_stream_data_chunk();
        if (chunk_max == 0) return;

        for (auto it = streams.begin(); it != streams.end();) {
            const std::string& sid = it->first;
            Stream& s = it->second;

            // If we were an acceptor of a forward API stream and lost leadership, abort it immediately.
            if (!s.initiator && !s.reverse && !is_serving_leader()) {
                send_stream_reset(sid, s.peer_id, s.peer_ep, s.cookie);
                it = streams.erase(it);
                continue;
            }

            if (s.time_wait_until != 0) {
                if (now >= s.time_wait_until) {
                    it = streams.erase(it);
                } else {
                    ++it;
                }
                continue;
            }

            const uint64_t idle_limit_ms = s.cookie.empty() ? 2500 : 15000;
            if (now - s.last_rx_ms > idle_limit_ms) {
                if (!s.cookie.empty()) send_stream_reset(sid, s.peer_id, s.peer_ep, s.cookie);
                it = streams.erase(it);
                continue;
            }

            // Direct local splice when this voter itself is the serving leader
            if (s.local_fd >= 0) {
                if (!is_serving_leader()) {
                    it = streams.erase(it);
                    continue;
                }
                if (s.local_connecting) {
                    fd_set wfds, efds;
                    FD_ZERO(&wfds); FD_ZERO(&efds);
                    FD_SET(s.local_fd, &wfds); FD_SET(s.local_fd, &efds);
                    timeval zero{};
                    if (::select(s.local_fd + 1, nullptr, &wfds, &efds, &zero) > 0) {
                        int err = 0; socklen_t elen = sizeof(err);
                        if (::getsockopt(s.local_fd, SOL_SOCKET, SO_ERROR, &err, &elen) != 0 || err != 0) {
                            it = streams.erase(it);
                            continue;
                        }
                        s.local_connecting = false;
                    }
                }
                int flags = 0;
#ifdef MSG_NOSIGNAL
                flags |= MSG_NOSIGNAL;
#endif
                const size_t max_buf = max_stream_buffer();
                if (!s.local_connecting) {
                    if (!s.local_eof && s.to_local.size() < max_buf) {
                        ssize_t n = ::recv(s.fd, io_buf.data(), std::min(io_buf.size(), max_buf - s.to_local.size()), 0);
                        if (n > 0) s.to_local.append(io_buf.data(), static_cast<size_t>(n));
                        else if (n == 0) { s.local_eof = true; }
                        else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                            it = streams.erase(it); continue;
                        }
                    }
                    if (!s.to_local.empty()) {
                        ssize_t n = ::send(s.local_fd, s.to_local.data(), s.to_local.size(), flags);
                        if (n > 0) s.to_local.erase(0, static_cast<size_t>(n));
                        else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                            it = streams.erase(it); continue;
                        }
                    }
                    if (s.local_eof && s.to_local.empty()) ::shutdown(s.local_fd, SHUT_WR);

                    if (!s.remote_eof && s.to_tcp.size() < max_buf) {
                        ssize_t n = ::recv(s.local_fd, io_buf.data(), std::min(io_buf.size(), max_buf - s.to_tcp.size()), 0);
                        if (n > 0) s.to_tcp.append(io_buf.data(), static_cast<size_t>(n));
                        else if (n == 0) { s.remote_eof = true; }
                        else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                            it = streams.erase(it); continue;
                        }
                    }
                    if (!s.to_tcp.empty()) {
                        ssize_t n = ::send(s.fd, s.to_tcp.data(), s.to_tcp.size(), flags);
                        if (n > 0) s.to_tcp.erase(0, static_cast<size_t>(n));
                        else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                            it = streams.erase(it); continue;
                        }
                    }
                    if (s.remote_eof && s.to_tcp.empty()) ::shutdown(s.fd, SHUT_WR);
                }
                if (s.local_eof && s.to_local.empty() && s.remote_eof && s.to_tcp.empty()) {
                    it = streams.erase(it);
                } else {
                    ++it;
                }
                continue;
            }

            // Waiting for open handshake ('C')
            if (s.initiator && s.cookie.empty()) {
                if (s.reverse) {
                    if (now >= s.open_retry_ms) {
                        uint8_t pb[2];
                        write_le16(pb, s.target_port);
                        std::string msg(1, 'o');
                        msg += sid;
                        msg.append(reinterpret_cast<const char*>(pb), 2);
                        send_packet(s.peer_id, s.peer_id <= cfg.voters ? s.peer_id : 0, s.peer_ep, 0, msg);
                        s.open_retry_ms = now + 120;
                    }
                } else {
                    // Forward stream to active leader.
                    if (is_serving_leader()) {
                        int lfd = ::socket(AF_INET, SOCK_STREAM, 0);
                        if (lfd >= 0 && set_nonblocking_fd(lfd)) {
                            set_nodelay_fd(lfd);
                            auto a = loopback_addr(cfg.api);
                            if (::connect(lfd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0) {
                                s.local_fd = lfd;
                                s.local_connecting = false;
                                continue;
                            } else if (errno == EINPROGRESS) {
                                s.local_fd = lfd;
                                s.local_connecting = true;
                                continue;
                            }
                        }
                        if (lfd >= 0) ::close(lfd);
                    }
                    const bool have_leader =
                        cached_leader_id != 0 && cached_leader_id != self_id &&
                        cached_leader_cookie.size() == 8 && (now - cached_leader_ms < 2500);
                    if (!have_leader) {
                        if (now >= next_discovery_ms) send_discovery_probe(now);
                    } else if (now >= s.open_retry_ms) {
                        uint8_t pb[2];
                        write_le16(pb, s.target_port);
                        std::string msg(1, 'O');
                        msg += sid;
                        msg.append(reinterpret_cast<const char*>(pb), 2);
                        msg += cached_leader_cookie;
                        send_packet(cached_leader_id,
                                    cached_leader_id <= cfg.voters ? cached_leader_id : 0,
                                    cached_leader_ep, 0, msg);
                        s.open_retry_ms = now + 120;
                        // Re-probe discovery if 'O' hasn't completed within 450 ms (leader may have changed).
                        if (now - s.last_rx_ms > 450 && now >= next_discovery_ms) {
                            cached_leader_id = 0;
                            send_discovery_probe(now);
                        }
                    }
                }
                ++it;
                continue;
            }

            // Check nonblocking TCP connect completion
            if (s.fd >= 0 && s.tcp_connecting) {
                fd_set wfds, efds;
                FD_ZERO(&wfds);
                FD_ZERO(&efds);
                FD_SET(s.fd, &wfds);
                FD_SET(s.fd, &efds);
                timeval zero{};
                const int r = ::select(s.fd + 1, nullptr, &wfds, &efds, &zero);
                if (r > 0) {
                    int err = 0;
                    socklen_t elen = sizeof(err);
                    if (::getsockopt(s.fd, SOL_SOCKET, SO_ERROR, &err, &elen) != 0 || err != 0) {
                        send_stream_reset(sid, s.peer_id, s.peer_ep, s.cookie);
                        it = streams.erase(it);
                        continue;
                    }
                    s.tcp_connecting = false;
                }
            }

            // Flush buffered inbound data to local TCP socket
            if (s.fd >= 0 && !s.tcp_connecting && !s.to_tcp.empty()) {
                int flags = 0;
#ifdef MSG_NOSIGNAL
                flags |= MSG_NOSIGNAL;
#endif
                const ssize_t sent = ::send(s.fd, s.to_tcp.data(), s.to_tcp.size(), flags);
                if (sent > 0) {
                    const bool was_full = (s.to_tcp.size() >= max_stream_buffer() / 2);
                    s.to_tcp.erase(0, static_cast<size_t>(sent));
                    if (s.to_tcp.empty() && s.to_tcp.capacity() > 1024) s.to_tcp.shrink_to_fit();
                    if (was_full && s.to_tcp.size() < max_stream_buffer() / 2) {
                        send_stream_ack(sid, s, now);
                    }
                } else if (sent < 0 && errno != EAGAIN && errno != EWOULDBLOCK &&
                           errno != EINTR && errno != EINPROGRESS && errno != ENOTCONN) {
                    send_stream_reset(sid, s.peer_id, s.peer_ep, s.cookie);
                    it = streams.erase(it);
                    continue;
                }
            }

            if (s.fd >= 0 && !s.tcp_connecting && s.remote_eof && s.to_tcp.empty() && !s.shutdown_wr_done) {
                ::shutdown(s.fd, SHUT_WR);
                s.shutdown_wr_done = true;
            }

            // Read outbound bytes from local TCP socket into sliding window
            if (s.fd >= 0 && !s.tcp_connecting && !s.local_eof && s.peer_win_open) {
                const size_t read_cap = std::min(chunk_max, io_buf.size());
                const size_t win_cap = max_window_segs();
                while (s.tx_win.size() < win_cap && !s.local_eof) {
                    const ssize_t n = ::recv(s.fd, io_buf.data(), read_cap, 0);
                    if (n > 0) {
                        TxSegment seg;
                        seg.seq = s.tx_next++;
                        seg.fin = false;
                        seg.data.assign(io_buf.data(), static_cast<size_t>(n));
                        s.tx_win.push_back(std::move(seg));
                        send_stream_seg(sid, s, s.tx_win.back(), now);
                    } else if (n == 0) {
                        s.local_eof = true;
                        TxSegment seg;
                        seg.seq = s.tx_next++;
                        seg.fin = true;
                        s.tx_win.push_back(std::move(seg));
                        send_stream_seg(sid, s, s.tx_win.back(), now);
                    } else {
                        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR || errno == ENOTCONN) {
                            break;
                        }
                        send_stream_reset(sid, s.peer_id, s.peer_ep, s.cookie);
                        s.local_eof = true;
                        s.remote_eof = true;
                        s.tx_win.clear();
                        s.to_tcp.clear();
                        break;
                    }
                }
            }

            // Retransmit un-SACKed segments past RTO (80 ms)
            for (auto& seg : s.tx_win) {
                if (!seg.sacked && now - seg.sent_ms >= 80) {
                    send_stream_seg(sid, s, seg, now);
                }
            }

            // Idle keepalive every 5s so long-lived WATCH streams never silently expire
            if (s.tx_win.empty() && now - s.last_rx_ms >= 5000 && now >= s.keepalive_ms) {
                send_packet(s.peer_id, s.peer_id <= cfg.voters ? s.peer_id : 0, s.peer_ep, 0,
                            "P" + sid + s.cookie);
                s.keepalive_ms = now + 2000;
            }

            // Enter TIME_WAIT once both sides finished and all segments are ACKed
            if (s.local_eof && s.tx_win.empty() && s.remote_eof && s.to_tcp.empty()) {
                if (s.fd >= 0) {
                    ::close(s.fd);
                    s.fd = -1;
                }
                s.rx_ooo.clear();
                std::string().swap(s.to_tcp);
                std::string().swap(s.to_local);
                s.time_wait_until = now + 400;
            }
            ++it;
        }
    }

    void pump_once(uint64_t now) {
        if (quorum) quorum->tick(now);

        for (int i = 0; i < 64 && driver->receive(rx_datagram); ++i) {
            process_datagram(rx_datagram, now);
        }

        if (now >= next_worker_beacon_ms) {
            send_worker_beacon(now);
        }

        accept_local_streams(now);
        service_streams(now);
    }

    void loop() {
        std::vector<int> rfds;
        std::vector<int> wfds;
        rfds.reserve(24);
        wfds.reserve(16);

        while (running.load(std::memory_order_acquire)) {
            const uint64_t now = osal::Thread::get_time_ms();
            try {
                pump_once(now);
            } catch (const std::bad_alloc&) {
                // Transient OOM on constrained no-PSRAM boards: shed idle/oldest stream
                // buffers rather than terminating the node.
                if (!streams.empty()) streams.erase(streams.begin());
                driver->wait(20);
                continue;
            } catch (const std::exception&) {
                driver->wait(10);
                continue;
            }

            if (!running.load(std::memory_order_acquire)) break;
            if (custom_driver) {
                driver->wait(2);
                continue;
            }

            rfds.clear();
            wfds.clear();
            const size_t max_st = max_streams_limit();
            const size_t active_st = active_streams_count(streams);
            if (proxy_listener >= 0 && active_st < max_st) rfds.push_back(proxy_listener);
            if (active_st < max_st) {
                std::lock_guard<std::mutex> lock(state_mutex);
                for (const auto& rl : rev_listeners) {
                    if (rl.fd >= 0) rfds.push_back(rl.fd);
                }
            }
            uint32_t wait_ms = 25;
            for (const auto& [_, s] : streams) {
                if (s.time_wait_until != 0) continue;
                if (s.local_fd >= 0) {
                    if (s.local_connecting || !s.to_local.empty()) wfds.push_back(s.local_fd);
                    if (!s.local_connecting && !s.remote_eof && s.to_tcp.size() < max_stream_buffer()) rfds.push_back(s.local_fd);
                    if (!s.to_tcp.empty()) wfds.push_back(s.fd);
                    if (!s.local_eof && s.to_local.size() < max_stream_buffer()) rfds.push_back(s.fd);
                    continue;
                }
                if (s.initiator && s.cookie.empty()) wait_ms = std::min<uint32_t>(wait_ms, 20);
                if (!s.tx_win.empty()) wait_ms = std::min<uint32_t>(wait_ms, 15);
                if (s.fd < 0) continue;
                if (s.tcp_connecting || !s.to_tcp.empty()) wfds.push_back(s.fd);
                if (!s.tcp_connecting && !s.local_eof && s.tx_win.size() < max_window_segs() && s.peer_win_open) {
                    rfds.push_back(s.fd);
                }
            }
            if (quorum && !quorum->leader()) wait_ms = std::min<uint32_t>(wait_ms, 20);
            physical.wait_with_sockets(rfds, wfds, wait_ms);
        }
    }
};

std::unique_ptr<LinkRuntime> g_link;

uint32_t generate_dynamic_worker_id(unsigned voters) {
    uint32_t id = 0;
#ifdef ESP_PLATFORM
    uint8_t mac[6] = {};
#if SOC_WIFI_SUPPORTED
    const esp_err_t mac_ok = esp_read_mac(mac, ESP_MAC_WIFI_STA);
#elif SOC_EMAC_SUPPORTED
    const esp_err_t mac_ok = (esp_read_mac(mac, ESP_MAC_ETH) == ESP_OK) ? ESP_OK : esp_read_mac(mac, ESP_MAC_BASE);
#else
    const esp_err_t mac_ok = esp_read_mac(mac, ESP_MAC_BASE);
#endif
    if (mac_ok == ESP_OK) {
        id = (static_cast<uint32_t>(mac[2]) << 24) |
             (static_cast<uint32_t>(mac[3]) << 16) |
             (static_cast<uint32_t>(mac[4]) << 8) |
             static_cast<uint32_t>(mac[5]);
    }
#endif
    if (id <= std::max<unsigned>(voters, 255)) {
        uint8_t rnd[4] = {};
        if (csprng_bytes(rnd, 4)) id = read_le32(rnd);
        if (id <= std::max<unsigned>(voters, 255)) id += 1024;
    }
    return id;
}

} // namespace

int Config::radio_channel() const {
    if (channel > 0) return channel;
    const auto parts = split_csv(endpoints);
    for (size_t i = 0; i < std::min<size_t>(parts.size(), 3); ++i) {
        if (int ch = parse_now_channel(parts[i])) return ch;
    }
    return 0;
}

std::string Config::voter_roster() const {
    std::string out = channel > 0 ? ("now:" + std::to_string(channel)) : std::string("udp");
    for (size_t i = 0; i < voter_list.size(); ++i) {
        out.push_back(',');
        out += format_endpoint(voter_list[i]);
    }
    return out;
}

bool Config::parse(const std::string& text) {
    channel = 0;
    voter_list.clear();
    bind_endpoint = Endpoint{};

    const auto parts = split_csv(text);
    if (parts.empty()) return false;

    size_t idx = 0;
    bool explicit_worker = false;

    // Form A: "now:<ch>[,<voter_mac1>,...]" (shorthand dynamic radio worker)
    if (parse_now_channel(parts[0]) > 0) {
        id = 0;
        explicit_worker = true;
        idx = 0;
    } else if (parts[0] == "worker") {
        // Form B: "worker,now:<ch>[,<voter_mac1>,...]" or "worker,udp,<voter_ip1:port1>,..."
        if (parts.size() < 2) return false;
        id = 0;
        explicit_worker = true;
        idx = 1;
    } else {
        // Form C: "<id>,<voters>,<transport>,<ep1>,..."
        if (parts.size() < 3) return false;
        if (!parse_uint(parts[0], id) || !parse_uint(parts[1], voters)) return false;
        if (voters > 255 || id > 65535) return false;
        if (id == 0) explicit_worker = true;
        idx = 2;
    }

    if (idx >= parts.size()) return false;
    const std::string_view transport = parts[idx++];
    if (transport == "udp") {
        channel = 0;
    } else if (int ch = parse_now_channel(transport); ch > 0) {
        channel = ch;
    } else {
        return false;
    }

    std::vector<Endpoint> all_eps;
    for (; idx < parts.size(); ++idx) {
        if (parts[idx].empty()) return false;
        Endpoint ep;
        const bool ok = (channel > 0) ? parse_mac_token(parts[idx], ep) : parse_udp_token(parts[idx], ep);
        if (!ok) return false;
        all_eps.push_back(ep);
    }

    if (explicit_worker) {
        voters = static_cast<unsigned>(all_eps.size());
        if (voters > 255) return false;
        // UDP requires at least one voter address; ESP-NOW can discover over broadcast (voters == 0).
        if (channel == 0 && voters == 0) return false;
        voter_list = all_eps;
    } else {
        if (voters == 0 || all_eps.size() < voters) return false;
        voter_list.assign(all_eps.begin(), all_eps.begin() + voters);
        if (id >= 1 && id <= all_eps.size()) {
            bind_endpoint = all_eps[id - 1];
        }
    }

    // Ensure no duplicate endpoints among the voting control planes.
    for (size_t i = 0; i < voter_list.size(); ++i) {
        for (size_t j = i + 1; j < voter_list.size(); ++j) {
            if (voter_list[i] == voter_list[j]) return false;
        }
    }

    // Rebuild canonical endpoints tail for callers inspecting endpoints.
    endpoints = transport;
    for (const auto& ep : all_eps) {
        endpoints.push_back(',');
        endpoints += format_endpoint(ep);
    }
    return true;
}

bool radio_receive(const uint8_t* mac, const uint8_t* bytes, size_t size) {
#ifdef ESP_PLATFORM
    if (!bytes || size <= kWireOverhead || size > Datagram::kRadioMtu) return false;
    if (bytes[0] != 'K' || bytes[1] != 'L' || (bytes[2] != 2 && bytes[2] != 1)) return false;
    if (bytes[2] != 2) return true; // consume stray v1 frames without passing to K32C
    QueueHandle_t q = g_radio_inbox.load(std::memory_order_acquire);
    if (q && mac) {
        RadioRaw r{};
        std::memcpy(r.mac, mac, 6);
        r.size = static_cast<uint16_t>(size);
        std::memcpy(r.bytes, bytes, size);
        if (xQueueSend(q, &r, 0) == pdTRUE) {
            if (SemaphoreHandle_t s = g_radio_wake.load(std::memory_order_acquire)) {
                xSemaphoreGive(s);
            }
        }
    }
    return true;
#else
    (void)mac; (void)bytes; (void)size;
    return false;
#endif
}

bool start(Config c, Driver* custom) {
#if !defined(ESP_PLATFORM) && !defined(KUBE32_HAS_OPENSSL)
    (void)c; (void)custom;
    return false;
#else
    if (g_link) return false;
    if (!custom && c.voter_list.empty() && c.channel == 0) {
        // Parse may not have been called if Config was constructed manually in tests.
        if (!c.endpoints.empty()) {
            std::string full = std::to_string(c.id) + "," + std::to_string(c.voters) + "," + c.endpoints;
            if (!c.parse(full)) return false;
        }
    }

    auto rt = std::make_unique<LinkRuntime>();
    rt->cfg = c;
    if (!from_hex(c.key, rt->worker_key.data(), 32)) return false;
    if (!csprng_bytes(rt->self_salt, sizeof(rt->self_salt)) ||
        !csprng_bytes(rt->cookie_secret, sizeof(rt->cookie_secret))) {
        return false;
    }

    if (c.is_voter()) {
        rt->self_id = c.id;
    } else {
        rt->self_id = (c.id > c.voters && c.id != 0) ? c.id : generate_dynamic_worker_id(c.voters);
    }

    rt->tx_subkey_cls0 = derive_subkey(rt->worker_key, 0, rt->self_id, rt->self_salt);

    if (!c.voter_key.empty()) {
        if (!from_hex(c.voter_key, rt->vote_key.data(), 32) || rt->vote_key == rt->worker_key) {
            return false;
        }
        rt->has_vote_key = true;
        rt->tx_subkey_cls1 = derive_subkey(rt->vote_key, 1, rt->self_id, rt->self_salt);
    }

    if (custom) {
        rt->driver = custom;
        rt->custom_driver = true;
    } else {
        if (!rt->physical.init(rt->cfg)) return false;
        rt->driver = &rt->physical;
        rt->custom_driver = false;
    }

    // Bind local forward proxy socket on workers AND on redundant voters (so
    // standby kubelets and USB ConsoleRelay reach whichever voter is leader).
    if (rt->cfg.is_worker() || rt->cfg.voters > 1) {
        int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (!set_nonblocking_fd(fd)) {
            if (fd >= 0) ::close(fd);
            return false;
        }
        int reuse = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        const uint16_t ask_port =
            (rt->cfg.is_voter() && rt->cfg.dynamic_proxy_on_voter) ? 0 : rt->cfg.proxy;
        auto addr = loopback_addr(ask_port);
        socklen_t alen = sizeof(addr);
        if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
            ::listen(fd, 8) != 0 ||
            ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &alen) != 0) {
            ::close(fd);
            return false;
        }
        rt->proxy_listener = fd;
        rt->bound_proxy_port = ntohs(addr.sin_port);
    }

    if (rt->cfg.is_voter() && rt->cfg.voters > 1) {
        if (rt->cfg.directory.empty() || !rt->has_vote_key) return false;
        LinkRuntime* raw_rt = rt.get();
        rt->quorum = std::make_unique<Quorum>(
            rt->cfg,
            [raw_rt](unsigned peer, const std::string& m) { raw_rt->send_to_voter(peer, m, 1); },
            [raw_rt]() {
                if (raw_rt->driver) raw_rt->driver->wake();
            },
            rt->max_inner_msg());
        if (!rt->quorum->load()) return false;
    }

    rt->running.store(true, std::memory_order_release);
    osal::Thread::Config tcfg;
    tcfg.name = "k32_link";
    tcfg.stack_size = rt->cfg.is_voter() ? 12288 : 6144;
#ifdef ESP_PLATFORM
    tcfg.stack_in_psram = osal::System::get_total_psram_bytes() > 0;
#endif
    tcfg.priority = 5;
    rt->thread = std::make_unique<osal::Thread>();
    LinkRuntime* ptr = rt.get();
    if (!rt->thread->start([](void* arg) { static_cast<LinkRuntime*>(arg)->loop(); }, ptr, tcfg)) {
        rt->running.store(false);
        return false;
    }

    g_link = std::move(rt);
    return true;
#endif
}

void stop() {
    if (g_link) {
        g_link->shutdown();
        g_link.reset();
    }
}

bool active() {
    return g_link != nullptr;
}

bool elected() {
    if (!g_link) return true;
    return g_link->is_serving_leader();
}

uint64_t leader_ballot() {
    return g_link ? g_link->current_ballot() : 0;
}

uint16_t proxy_port() {
    return g_link ? g_link->bound_proxy_port : 0;
}

void set_local_worker(const std::string& node_name, uint16_t kubelet_port, std::function<void()> on_sync) {
    if (!g_link) return;
    {
        std::lock_guard<std::mutex> lock(g_link->state_mutex);
        g_link->local_worker_name = node_name;
        g_link->local_kubelet_port = kubelet_port;
        g_link->local_sync_cb = std::move(on_sync);
    }
    g_link->next_worker_beacon_ms = 0;
    if (g_link->driver) g_link->driver->wake();
}

void notify_worker_sync(const std::string& node_name) {
    if (!g_link || !g_link->is_serving_leader() || node_name.empty()) return;
    WorkerRecord rec;
    bool is_self = false;
    std::function<void()> self_cb;
    {
        std::lock_guard<std::mutex> lock(g_link->state_mutex);
        if (node_name == g_link->local_worker_name) {
            is_self = true;
            self_cb = g_link->local_sync_cb;
        } else {
            auto it = g_link->workers.find(node_name);
            if (it == g_link->workers.end()) return;
            rec = it->second;
        }
    }
    if (is_self) {
        if (self_cb) self_cb();
        return;
    }
    if (rec.node_id != 0) {
        g_link->send_packet(rec.node_id, rec.node_id <= g_link->cfg.voters ? rec.node_id : 0,
                            rec.endpoint, 0, "N");
    }
}

bool reverse_endpoint(const std::string& node_name, std::string& ip, uint16_t& port) {
    if (!g_link || !g_link->is_serving_leader() || node_name.empty()) return false;
    const uint64_t now = osal::Thread::get_time_ms();
    std::lock_guard<std::mutex> lock(g_link->state_mutex);
    if (node_name == g_link->local_worker_name && g_link->local_kubelet_port != 0) {
        ip = "127.0.0.1";
        port = g_link->local_kubelet_port;
        return true;
    }
    auto wit = g_link->workers.find(node_name);
    if (wit == g_link->workers.end() || wit->second.kubelet_port == 0 ||
        now - wit->second.last_seen_ms > 30000) {
        return false;
    }
    for (auto& rl : g_link->rev_listeners) {
        if (rl.node_name == node_name && rl.fd >= 0) {
            rl.last_used_ms = now;
            ip = "127.0.0.1";
            port = rl.local_port;
            return true;
        }
    }
    if (g_link->rev_listeners.size() >= 4) {
        auto oldest = std::min_element(
            g_link->rev_listeners.begin(), g_link->rev_listeners.end(),
            [](const ReverseListener& a, const ReverseListener& b) { return a.last_used_ms < b.last_used_ms; });
        g_link->rev_listeners.erase(oldest);
    }
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (!set_nonblocking_fd(fd)) {
        if (fd >= 0) ::close(fd);
        return false;
    }
    auto lo = loopback_addr(0);
    socklen_t len = sizeof(lo);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&lo), sizeof(lo)) != 0 ||
        ::listen(fd, 4) != 0 ||
        ::getsockname(fd, reinterpret_cast<sockaddr*>(&lo), &len) != 0) {
        ::close(fd);
        return false;
    }
    ReverseListener rl;
    rl.node_name = node_name;
    rl.fd = fd;
    rl.local_port = ntohs(lo.sin_port);
    rl.last_used_ms = now;
    ip = "127.0.0.1";
    port = rl.local_port;
    g_link->rev_listeners.push_back(std::move(rl));
    if (g_link->driver) g_link->driver->wake();
    return true;
}

bool has_voter_key() {
    return g_link && g_link->has_vote_key;
}

bool seal_voter_secret(const std::string& plaintext, std::string& out_hex) {
    if (!g_link || !g_link->has_vote_key || plaintext.empty() || plaintext.size() > 1200) return false;
    uint8_t iv[12];
    if (!csprng_bytes(iv, sizeof(iv))) return false;
    static constexpr uint8_t kSecretSalt[6] = {'S', 'E', 'C', 'R', 'E', 'T'};
    const KeyBytes sk = derive_subkey(g_link->vote_key, 2, 0, kSecretSalt);
    std::vector<uint8_t> raw(12 + plaintext.size() + 16);
    std::memcpy(raw.data(), iv, 12);
    static constexpr uint8_t kAad[] = "KL2-VOTER-SECRET";
    if (!aead_gcm(true, sk, iv, kAad, sizeof(kAad) - 1,
                  reinterpret_cast<const uint8_t*>(plaintext.data()), plaintext.size(),
                  raw.data() + 12, raw.data() + 12 + plaintext.size())) {
        return false;
    }
    out_hex = to_hex(raw.data(), raw.size());
    return true;
}

bool open_voter_secret(const std::string& hex_blob, std::string& out_plaintext) {
    if (!g_link || !g_link->has_vote_key || (hex_blob.size() % 2) != 0 || hex_blob.size() < 58) return false;
    std::vector<uint8_t> raw(hex_blob.size() / 2);
    if (!from_hex(hex_blob, raw.data(), raw.size())) return false;
    const size_t pt_len = raw.size() - 28;
    if (pt_len > 1200) return false;
    static constexpr uint8_t kSecretSalt[6] = {'S', 'E', 'C', 'R', 'E', 'T'};
    const KeyBytes sk = derive_subkey(g_link->vote_key, 2, 0, kSecretSalt);
    out_plaintext.assign(pt_len, '\0');
    static constexpr uint8_t kAad[] = "KL2-VOTER-SECRET";
    if (!aead_gcm(false, sk, raw.data(), kAad, sizeof(kAad) - 1,
                  raw.data() + 12, pt_len,
                  reinterpret_cast<uint8_t*>(out_plaintext.data()),
                  raw.data() + 12 + pt_len)) {
        out_plaintext.clear();
        return false;
    }
    return true;
}

void configure_store(storage::StoreOptions& o) {
    if (g_link && g_link->quorum) {
        g_link->quorum->attach(o);
    }
}

} // namespace kube32::cluster

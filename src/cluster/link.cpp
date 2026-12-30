#include "cluster/quorum.hpp"
#include "osal/thread.hpp"
#include "ipc/channel.hpp"
#include <algorithm>
#include <array>
#include <cstring>
#include <cstdlib>
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <unistd.h>
#ifdef ESP_PLATFORM
#include "lwip/sockets.h"
#include "esp_random.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "mbedtls/build_info.h"
#if MBEDTLS_VERSION_MAJOR >= 4
#include "psa/crypto.h"
#else
#include "mbedtls/gcm.h"
#endif
#else
#include <arpa/inet.h>
#include <sys/socket.h>
#ifdef KUBE32_HAS_OPENSSL
#include <openssl/evp.h>
#include <openssl/rand.h>
#endif
#endif
namespace kube32::cluster {
namespace {
using Bytes = std::array<uint8_t, 32>;
bool hex(const std::string &s, uint8_t *dst, size_t n) {
    if (s.size() != 2 * n)
        return false;
    for (size_t i = 0; i < n; i++) {
        auto digit = [](char c) {
            return c >= '0' && c <= '9'   ? c - '0'
                   : c >= 'a' && c <= 'f' ? c - 'a' + 10
                   : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                          : 16;
        };
        int a = digit(s[i * 2]), b = digit(s[i * 2 + 1]);
        if (a > 15 || b > 15)
            return false;
        dst[i] = a * 16 + b;
    }
    return true;
}
bool random_bytes(void *p, size_t n) {
#ifdef ESP_PLATFORM
    esp_fill_random(p, n);
    return true;
#elif defined(KUBE32_HAS_OPENSSL)
    return RAND_bytes(static_cast<uint8_t *>(p), n) == 1;
#else
    return false;
#endif
}
// magic, version, source, destination, class, 96-bit IV, ciphertext, 128-bit tag
constexpr size_t aad = 6, head = aad + 12, overhead = head + 16;
bool crypt(bool enc, const Bytes &key, uint8_t *packet, size_t n) {
    auto iv = packet + aad, data = packet + head;
    [[maybe_unused]] auto tag = data + n;
#ifdef ESP_PLATFORM
#if MBEDTLS_VERSION_MAJOR >= 4
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_ENCRYPT | PSA_KEY_USAGE_DECRYPT);
    psa_set_key_algorithm(&attr, PSA_ALG_GCM);
    psa_set_key_type(&attr, PSA_KEY_TYPE_AES);
    psa_key_id_t id;
    if (psa_crypto_init() != PSA_SUCCESS || psa_import_key(&attr, key.data(), 32, &id) != PSA_SUCCESS)
        return false;
    uint8_t out[250];
    size_t len = 0;
    auto result =
        enc ? psa_aead_encrypt(id, PSA_ALG_GCM, iv, 12, packet, aad, data, n, out, sizeof out, &len)
            : psa_aead_decrypt(id, PSA_ALG_GCM, iv, 12, packet, aad, data, n + 16, out, sizeof out, &len);
    psa_destroy_key(id);
    if (result != PSA_SUCCESS)
        return false;
    memcpy(data, out, len);
    return true;
#else
    mbedtls_gcm_context ctx;
    mbedtls_gcm_init(&ctx);
    uint8_t out[250];
    bool ok = mbedtls_gcm_setkey(&ctx, MBEDTLS_CIPHER_ID_AES, key.data(), 256) == 0 &&
              (enc ? mbedtls_gcm_crypt_and_tag(&ctx, MBEDTLS_GCM_ENCRYPT, n, iv, 12, packet, aad, data, out,
                                               16, tag)
                   : mbedtls_gcm_auth_decrypt(&ctx, n, iv, 12, packet, aad, tag, 16, data, out)) == 0;
    mbedtls_gcm_free(&ctx);
    if (ok)
        memcpy(data, out, n);
    return ok;
#endif
#elif defined(KUBE32_HAS_OPENSSL)
    auto ctx = EVP_CIPHER_CTX_new();
    if (!ctx)
        return false;
    int len = 0;
    bool ok = EVP_CipherInit_ex(ctx, EVP_aes_256_gcm(), nullptr, key.data(), iv, enc) == 1 &&
              EVP_CipherUpdate(ctx, nullptr, &len, packet, aad) == 1 &&
              EVP_CipherUpdate(ctx, data, &len, data, n) == 1 &&
              (enc || EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, 16, tag) == 1) &&
              EVP_CipherFinal_ex(ctx, data + len, &len) == 1 &&
              (!enc || EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, 16, tag) == 1);
    EVP_CIPHER_CTX_free(ctx);
    return ok;
#else
    return false;
#endif
}
bool nonblock(int fd) { return fd >= 0 && fcntl(fd, F_SETFL, O_NONBLOCK) == 0; }
sockaddr_in local(uint16_t port) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return a;
}
#ifdef ESP_PLATFORM
std::atomic<QueueHandle_t> inbox{nullptr};
struct Raw {
    uint8_t mac[6];
    Datagram d;
};
#endif
struct Physical : Driver {
    std::vector<sockaddr_in> udp{{}};
    std::vector<std::array<uint8_t, 6>> mac{{}};
    int fd = -1;
    ~Physical() {
        if (fd >= 0)
            close(fd);
    }
    bool init(const Config &c) {
        auto p = c.endpoints.find(',');
        while (p != std::string::npos) {
            auto end = c.endpoints.find(',', p + 1);
            auto s = c.endpoints.substr(p + 1, end - p - 1);
            p = end;
            if (c.radio_channel()) {
                std::array<uint8_t, 6> m{};
                if (!hex(s, m.data(), 6) || (m[0] & 1) || std::find(mac.begin(), mac.end(), m) != mac.end())
                    return false;
                mac.push_back(m);
            } else {
                auto sep = s.find(':');
                unsigned port = 0;
                char extra;
                if (sep == s.npos || sscanf(s.c_str() + sep + 1, "%u%c", &port, &extra) != 1 || !port ||
                    port > 65535)
                    return false;
                auto a = local(port);
                if (inet_pton(AF_INET, s.substr(0, sep).c_str(), &a.sin_addr) != 1)
                    return false;
                for (auto &b : udp)
                    if (a.sin_port == b.sin_port && a.sin_addr.s_addr == b.sin_addr.s_addr)
                        return false;
                udp.push_back(a);
            }
        }
        if (c.radio_channel()) {
#ifdef ESP_PLATFORM
            uint8_t own[6];
            if (esp_read_mac(own, ESP_MAC_WIFI_STA) != ESP_OK || memcmp(own, mac[c.id].data(), 6))
                return false;
            inbox = xQueueCreate(8, sizeof(Raw));
            return inbox.load() != nullptr;
#else
            return false;
#endif
        }
        fd = socket(AF_INET, SOCK_DGRAM, 0);
        auto address = udp[c.id];
#ifdef ESP_PLATFORM
        // AP+STA may still be waiting for DHCP when the link starts.
        address.sin_addr.s_addr = htonl(INADDR_ANY);
#endif
        return nonblock(fd) && bind(fd, (sockaddr *)&address, sizeof(sockaddr_in)) == 0;
    }
    bool send(const Datagram &d) override {
        if (fd < 0)
            return d.peer < mac.size() &&
                   ipc::ChannelManager::instance().send_radio(mac[d.peer].data(), d.bytes, d.size);
        return d.peer < udp.size() && sendto(fd, d.bytes, d.size, 0, (sockaddr *)&udp[d.peer],
                                             sizeof(sockaddr_in)) == ssize_t(d.size);
    }
    bool receive(Datagram &d) override {
#ifdef ESP_PLATFORM
        if (fd < 0) {
            Raw raw;
            if (xQueueReceive(inbox.load(), &raw, 0) != pdTRUE)
                return false;
            for (unsigned i = 1; i < mac.size(); i++)
                if (!memcmp(mac[i].data(), raw.mac, 6)) {
                    d = raw.d;
                    d.peer = i;
                    return true;
                }
            return false;
        }
#endif
        sockaddr_in a{};
        socklen_t len = sizeof a;
        auto n = recvfrom(fd, d.bytes, sizeof d.bytes, 0, (sockaddr *)&a, &len);
        if (n <= 0)
            return false;
        for (unsigned i = 1; i < udp.size(); i++)
            if (udp[i].sin_port == a.sin_port && udp[i].sin_addr.s_addr == a.sin_addr.s_addr) {
                d.size = n;
                d.peer = i;
                return true;
            }
        return false;
    }
};
struct Stream {
    int fd = -1;
    unsigned peer = 0;
    std::string cookie, pending;
    uint32_t tx = 1, rx = 1;
    size_t delivered = 0;
    uint64_t retry = 0, last = 0;
    bool closed = false, fin = false;
    ~Stream() {
        if (fd >= 0)
            close(fd);
    }
};
struct Link {
    Config cfg;
    Bytes worker{}, vote{};
    Driver *driver = nullptr;
    Physical physical;
    std::unique_ptr<Quorum> quorum;
    std::map<std::string, Stream> streams;
    int listener = -1;
    ~Link() {
        if (listener >= 0)
            close(listener);
    }
    bool server() const { return cfg.id <= cfg.voters; }
    void send(unsigned peer, const std::string &msg, bool voting = false) {
        if (msg.empty() || msg.size() > 250 - overhead)
            return;
        Datagram d{
            peer, overhead + msg.size(), {'K', 'L', 1, uint8_t(cfg.id), uint8_t(peer), uint8_t(voting)}};
        memcpy(d.bytes + head, msg.data(), msg.size());
        if (random_bytes(d.bytes + aad, 12) && crypt(true, voting ? vote : worker, d.bytes, msg.size()))
            driver->send(d);
    }
    static std::string challenge() {
        std::string s(8, 0);
        if (!random_bytes(s.data(), s.size()))
            return {};
        return s;
    }
    void receive(unsigned peer, const std::string &msg, uint64_t now) {
        if (msg.size() < 9 || server() == (peer <= cfg.voters))
            return;
        auto id = msg.substr(1, 8);
        auto it = streams.find(id);
        if (msg[0] == 'O' && server() && (!quorum || quorum->leader())) {
            if (it == streams.end() && streams.size() < 12) {
                auto &s = streams[id];
                s.peer = peer;
                s.cookie = challenge();
                s.last = now;
            }
            if (streams.count(id) && streams[id].peer == peer)
                send(peer, "C" + id + streams[id].cookie);
            return;
        }
        if (it == streams.end() || msg.size() < 17)
            return;
        auto &s = it->second;
        if (msg[0] == 'C' && !server() && !s.peer && msg.size() == 17) {
            s.peer = peer;
            s.cookie = msg.substr(9);
            s.last = now;
            s.retry = 0;
            return;
        }
        if (s.peer != peer || s.cookie.size() != 8 || msg.compare(9, 8, s.cookie) != 0 || msg.size() < 21)
            return;
        uint32_t sequence = 0;
        memcpy(&sequence, msg.data() + 17, 4);
        sequence = ntohl(sequence);
        if (msg[0] == 'K' && !s.pending.empty() && sequence == s.tx) {
            s.pending.clear();
            ++s.tx;
            s.last = now;
            if (s.fin)
                s.closed = true;
            return;
        }
        if (msg[0] != 'B' && msg[0] != 'X')
            return;
        if (sequence > s.rx)
            return;
        if (sequence == s.rx) {
            if (msg[0] == 'X')
                s.closed = true;
            else {
                if (s.fd < 0 && server()) {
                    s.fd = socket(AF_INET, SOCK_STREAM, 0);
                    auto a = local(cfg.api);
                    if (!nonblock(s.fd) ||
                        (connect(s.fd, (sockaddr *)&a, sizeof a) != 0 && errno != EINPROGRESS)) {
                        s.closed = true;
                        return;
                    }
                }
                if (s.fd < 0)
                    return;
                // A nonblocking loopback write can accept only a prefix. On
                // retransmission resume at that byte, then ACK the whole frame.
                if (msg.size() <= 21 + s.delivered)
                    return;
                auto n = ::send(s.fd, msg.data() + 21 + s.delivered, msg.size() - 21 - s.delivered, 0);
                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINPROGRESS ||
                              errno == ENOTCONN || errno == EINTR))
                    return;
                if (n <= 0) {
                    s.closed = true;
                    return;
                }
                s.delivered += n;
                if (s.delivered != msg.size() - 21)
                    return;
                s.delivered = 0;
            }
            ++s.rx;
            s.last = now;
        }
        send(peer, "K" + msg.substr(1, 20));
    }
    void pump(uint64_t now) {
        if (quorum)
            quorum->tick(now);
        Datagram d;
        for (int i = 0; i < 32 && driver->receive(d); ++i) {
            auto p = d.bytes;
            if (d.size <= overhead || d.size > 250 || memcmp(p, "KL\1", 3) || p[3] != d.peer ||
                p[4] != cfg.id || p[5] > 1)
                continue;
            bool voting = p[5];
            if (voting && !quorum)
                continue;
            if (!crypt(false, voting ? vote : worker, p, d.size - overhead))
                continue;
            std::string msg(reinterpret_cast<char *>(p + head), d.size - overhead);
            if (voting)
                quorum->receive(d.peer, msg, now);
            else
                receive(d.peer, msg, now);
        }
        if (listener >= 0 && streams.size() < 12) {
            int fd = accept(listener, nullptr, nullptr);
            if (fd >= 0) {
                auto id = challenge();
                if (id.empty() || !nonblock(fd) || streams.count(id))
                    close(fd);
                else {
                    auto &s = streams[id];
                    s.fd = fd;
                    s.last = now;
                }
            }
        }
        for (auto it = streams.begin(); it != streams.end();) {
            auto &id = it->first;
            auto &s = it->second;
            if (s.closed || now - s.last > 15000) {
                it = streams.erase(it);
                continue;
            }
            ++it;
            if (!s.peer) {
                if (now >= s.retry) {
                    for (unsigned i = 1; i <= cfg.voters; i++)
                        send(i, "O" + id);
                    s.retry = now + 150;
                }
                continue;
            }
            if (s.fd < 0)
                continue;
            if (s.pending.empty()) {
                char buf[250 - overhead - 21];
                auto n = recv(s.fd, buf, sizeof buf, 0);
                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR || errno == ENOTCONN))
                    continue;
                auto seq = htonl(s.tx);
                s.fin = n <= 0;
                s.pending =
                    (s.fin ? "X" : "B") + id + s.cookie + std::string(reinterpret_cast<char *>(&seq), 4);
                if (n > 0)
                    s.pending.append(buf, n);
                s.retry = 0;
            }
            if (now >= s.retry) {
                send(s.peer, s.pending);
                s.retry = now + 75;
            }
        }
    }
};
Link *instance = nullptr;
} // namespace
bool Config::parse(const std::string &text) {
    int consumed = 0;
    if (sscanf(text.c_str(), "%u,%u,%n", &id, &voters, &consumed) != 2 || !consumed)
        return false;
    endpoints = text.substr(consumed);
    unsigned count = std::count(endpoints.begin(), endpoints.end(), ',');
    return id && id <= count && voters && voters <= count && count < 256 &&
           (endpoints.rfind("udp,", 0) == 0 || radio_channel() > 0);
}
int Config::radio_channel() const {
    unsigned c = 0;
    char sep;
    return sscanf(endpoints.c_str(), "now:%u%c", &c, &sep) == 2 && sep == ',' && c >= 1 && c <= 11 ? c : 0;
}
bool radio_receive(const uint8_t *mac, const uint8_t *bytes, size_t size) {
#ifdef ESP_PLATFORM
    if (size > 250 || size <= overhead || memcmp(bytes, "KL\1", 3))
        return false;
    auto q = inbox.load();
    if (q && mac) {
        Raw r{};
        memcpy(r.mac, mac, 6);
        r.d.size = size;
        memcpy(r.d.bytes, bytes, size);
        xQueueSend(q, &r, 0);
    }
    return true;
#else
    return false;
#endif
}
bool start(Config c, Driver *custom) {
#if !defined(ESP_PLATFORM) && !defined(KUBE32_HAS_OPENSSL)
    return false;
#endif
    if (instance || !c.id || !c.voters || c.id > 255 || c.voters > 255)
        return false;
    auto holder = std::make_unique<Link>();
    auto l = holder.get();
    l->cfg = c;
    if (!hex(c.key, l->worker.data(), 32))
        return false;
    if (!custom && (c.id > std::count(c.endpoints.begin(), c.endpoints.end(), ',') || !l->physical.init(c)))
        return false;
    l->driver = custom ? custom : &l->physical;
    if (!l->server()) {
        int fd = l->listener = socket(AF_INET, SOCK_STREAM, 0);
        auto a = local(c.proxy);
        if (!nonblock(fd) || bind(fd, (sockaddr *)&a, sizeof a) != 0 || listen(fd, 6) != 0)
            return false;
    } else if (c.voters > 1) {
        if (c.directory.empty() || !hex(c.voter_key, l->vote.data(), 32) || l->vote == l->worker)
            return false;
        l->quorum = std::make_unique<Quorum>(
            c, [l](unsigned p, const std::string &m) { l->send(p, m, true); },
            [] {
#ifdef ESP_PLATFORM
                esp_restart();
#else
                _exit(75);
#endif
            });
        if (!l->quorum->load())
            return false;
    }

    osal::Thread::Config t;
    t.name = "k32_link";
    t.stack_size = l->server() ? 12288 : 8192;
    t.priority = 5;
    bool started = osal::Thread::create(
        [](void *ptr) {
            auto link = static_cast<Link *>(ptr);
            for (;;) {
                link->pump(osal::Thread::get_time_ms());
#ifdef ESP_PLATFORM
                vTaskDelay(1);
#else
                osal::Thread::sleep_ms(1);
#endif
            }
        },
        l, t);
    if (started)
        instance = holder.release();
    return started;
}
bool elected() { return !instance || !instance->quorum || instance->quorum->leader(); }
void configure_store(storage::StoreOptions &o) {
    if (instance && instance->quorum)
        instance->quorum->attach(o);
}
} // namespace kube32::cluster

#include "osal/tls.hpp"

#include <cerrno>
#include <cstring>

#if defined(ESP_PLATFORM)

#include "osal/system.hpp"
#include "osal/thread.hpp"

#include <array>
#include <atomic>
#include <cstdio>
#include <ctime>
#include <mutex>
#include <new>
#include <vector>
#include <lwip/sockets.h>
#include <lwip/inet.h>

#include "esp_crt_bundle.h"
#include "mbedtls/build_info.h"
#include "mbedtls/asn1write.h"
#include "mbedtls/base64.h"
#include "mbedtls/error.h"
#include "mbedtls/net_sockets.h"
#include "mbedtls/pk.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"
#if MBEDTLS_VERSION_MAJOR >= 4
#include "psa/crypto.h"
#else
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/ecp.h"
#include "mbedtls/entropy.h"
#endif

#include "esp_heap_caps.h"

// mbedTLS allocations (CONFIG_MBEDTLS_CUSTOM_MEM_ALLOC): PSRAM first on a board
// that has it, so TLS sessions do not take internal RAM; internal otherwise.
extern "C" void* esp_mbedtls_mem_calloc(size_t n, size_t size) {
    static const bool psram = heap_caps_get_total_size(MALLOC_CAP_SPIRAM) > 0;
    if (psram) return heap_caps_calloc_prefer(n, size, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    return heap_caps_calloc(n, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

extern "C" void esp_mbedtls_mem_free(void* ptr) {
    heap_caps_free(ptr);
}

namespace kube32::osal {

struct TlsServer::Impl {
#if MBEDTLS_VERSION_MAJOR < 4
    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context drbg;
    std::mutex rng_mutex;   // the DRBG is shared by every handshake
#endif
    mbedtls_pk_context key;
    mbedtls_x509_crt cert;
    mbedtls_ssl_config conf;
    std::string pem;
};

namespace {

#if MBEDTLS_VERSION_MAJOR < 4
int locked_random(void* p, unsigned char* out, size_t len) {
    auto* impl = static_cast<TlsServer::Impl*>(p);
    std::lock_guard<std::mutex> lock(impl->rng_mutex);
    return mbedtls_ctr_drbg_random(&impl->drbg, out, len);
}
#endif

// 16 random bytes for a certificate's serial number
bool random_serial(TlsServer::Impl& impl, unsigned char (&serial)[16]) {
#if MBEDTLS_VERSION_MAJOR >= 4
    (void)impl;
    return psa_generate_random(serial, sizeof(serial)) == PSA_SUCCESS;
#else
    return locked_random(&impl, serial, sizeof(serial)) == 0;
#endif
}

// id-kp-serverAuth (1.3.6.1.5.5.7.3.1)
const char kServerAuthOid[] = "\x2B\x06\x01\x05\x05\x07\x03\x01";

std::string mbedtls_message(int rc) {
    char buf[96];
    mbedtls_strerror(rc, buf, sizeof(buf));
    return buf;
}

// Self-signed certificate for `key`, valid until 2050, usable for server
// authentication and as its own trust anchor.
bool make_certificate(TlsServer::Impl& impl, const std::vector<std::string>& dns, const std::vector<std::string>& ips,
                      std::string& out_der, std::string& error) {
    mbedtls_x509write_cert crt;
    mbedtls_x509write_crt_init(&crt);
    unsigned char serial[16];
    if (!random_serial(impl, serial)) {
        error = "certificate: no random bytes for the serial number";
        mbedtls_x509write_crt_free(&crt);
        return false;
    }
    serial[0] &= 0x7F;   // positive
    std::vector<mbedtls_x509_san_list> sans(dns.size() + ips.size());
    std::vector<std::array<unsigned char, 4>> ip_bytes(ips.size());
    size_t n = 0;
    for (const auto& d : dns) {
        sans[n].node.type = MBEDTLS_X509_SAN_DNS_NAME;
        sans[n].node.san.unstructured_name.p = reinterpret_cast<unsigned char*>(const_cast<char*>(d.data()));
        sans[n].node.san.unstructured_name.len = d.size();
        ++n;
    }
    size_t used_ips = 0;
    for (const auto& ip : ips) {
        struct in_addr a;
        if (inet_pton(AF_INET, ip.c_str(), &a) != 1) continue;
        std::memcpy(ip_bytes[used_ips].data(), &a, 4);
        sans[n].node.type = MBEDTLS_X509_SAN_IP_ADDRESS;
        sans[n].node.san.unstructured_name.p = ip_bytes[used_ips].data();
        sans[n].node.san.unstructured_name.len = 4;
        ++n;
        ++used_ips;
    }
    sans.resize(n);
    for (size_t i = 0; i + 1 < sans.size(); ++i) sans[i].next = &sans[i + 1];
    if (!sans.empty()) sans.back().next = nullptr;

    mbedtls_asn1_sequence eku;
    std::memset(&eku, 0, sizeof(eku));
    eku.buf.tag = MBEDTLS_ASN1_OID;
    eku.buf.p = reinterpret_cast<unsigned char*>(const_cast<char*>(kServerAuthOid));
    eku.buf.len = sizeof(kServerAuthOid) - 1;

    int rc = 0;
    mbedtls_x509write_crt_set_version(&crt, MBEDTLS_X509_CRT_VERSION_3);
    mbedtls_x509write_crt_set_md_alg(&crt, MBEDTLS_MD_SHA256);
    mbedtls_x509write_crt_set_subject_key(&crt, &impl.key);
    mbedtls_x509write_crt_set_issuer_key(&crt, &impl.key);
    if ((rc = mbedtls_x509write_crt_set_serial_raw(&crt, serial, sizeof(serial))) == 0 &&
        (rc = mbedtls_x509write_crt_set_subject_name(&crt, "CN=kube32-apiserver,O=kube32")) == 0 &&
        (rc = mbedtls_x509write_crt_set_issuer_name(&crt, "CN=kube32-apiserver,O=kube32")) == 0 &&
        (rc = mbedtls_x509write_crt_set_validity(&crt, "20240101000000", "20501231235959")) == 0 &&
        (rc = mbedtls_x509write_crt_set_basic_constraints(&crt, 1, 0)) == 0 &&
        (rc = mbedtls_x509write_crt_set_key_usage(&crt, MBEDTLS_X509_KU_DIGITAL_SIGNATURE | MBEDTLS_X509_KU_KEY_CERT_SIGN)) == 0 &&
        (rc = mbedtls_x509write_crt_set_ext_key_usage(&crt, &eku)) == 0 &&
        (rc = mbedtls_x509write_crt_set_subject_key_identifier(&crt)) == 0 &&
        (rc = mbedtls_x509write_crt_set_authority_key_identifier(&crt)) == 0 &&
        (sans.empty() || (rc = mbedtls_x509write_crt_set_subject_alternative_name(&crt, sans.data())) == 0)) {
        std::vector<unsigned char> buf(2048);
#if MBEDTLS_VERSION_MAJOR >= 4
        rc = mbedtls_x509write_crt_der(&crt, buf.data(), buf.size());
#else
        rc = mbedtls_x509write_crt_der(&crt, buf.data(), buf.size(), locked_random, &impl);
#endif
        if (rc > 0) out_der.assign(reinterpret_cast<const char*>(buf.data() + buf.size() - rc), static_cast<size_t>(rc));
    }
    mbedtls_x509write_crt_free(&crt);
    if (rc <= 0) {
        error = "certificate: " + mbedtls_message(rc);
        return false;
    }
    return true;
}

std::string der_to_pem(const std::string& der) {
    size_t olen = 0;
    mbedtls_base64_encode(nullptr, 0, &olen, reinterpret_cast<const unsigned char*>(der.data()), der.size());
    std::string b64(olen, '\0');
    mbedtls_base64_encode(reinterpret_cast<unsigned char*>(&b64[0]), b64.size(), &olen,
                          reinterpret_cast<const unsigned char*>(der.data()), der.size());
    b64.resize(olen);
    std::string pem = "-----BEGIN CERTIFICATE-----\n";
    for (size_t i = 0; i < b64.size(); i += 64) pem += b64.substr(i, 64) + "\n";
    pem += "-----END CERTIFICATE-----\n";
    return pem;
}

} // namespace

TlsServer::TlsServer() : impl_(std::make_unique<Impl>()) {}

TlsServer::~TlsServer() {
    mbedtls_ssl_config_free(&impl_->conf);
    mbedtls_x509_crt_free(&impl_->cert);
    mbedtls_pk_free(&impl_->key);
#if MBEDTLS_VERSION_MAJOR < 4
    mbedtls_ctr_drbg_free(&impl_->drbg);
    mbedtls_entropy_free(&impl_->entropy);
#endif
}

const std::string& TlsServer::certificate_pem() const { return impl_->pem; }
bool TlsServer::random_bytes(unsigned char* out, size_t size) {
#if MBEDTLS_VERSION_MAJOR >= 4
    return psa_generate_random(out, size) == PSA_SUCCESS;
#else
    return locked_random(impl_.get(), out, size) == 0;
#endif
}

bool tls_available() { return true; }

std::unique_ptr<TlsServer> TlsServer::create(const std::vector<std::string>& dns_names, const std::vector<std::string>& ip_addresses,
                                             const Loader& load, const Saver& save, std::string& error) {
    std::unique_ptr<TlsServer> server(new TlsServer());
    Impl& impl = *server->impl_;
    mbedtls_pk_init(&impl.key);
    mbedtls_x509_crt_init(&impl.cert);
    mbedtls_ssl_config_init(&impl.conf);
#if MBEDTLS_VERSION_MAJOR >= 4
    int rc = 0;
    if (psa_crypto_init() != PSA_SUCCESS) { error = "random generator: PSA Crypto did not start"; return nullptr; }
#else
    mbedtls_entropy_init(&impl.entropy);
    mbedtls_ctr_drbg_init(&impl.drbg);
    static const char kPers[] = "kube32-apiserver";
    int rc = mbedtls_ctr_drbg_seed(&impl.drbg, mbedtls_entropy_func, &impl.entropy,
                                   reinterpret_cast<const unsigned char*>(kPers), sizeof(kPers) - 1);
    if (rc != 0) { error = "random generator: " + mbedtls_message(rc); return nullptr; }
#endif

    std::string key_der, cert_der;
    bool loaded = load && load(key_der, cert_der) && !key_der.empty() && !cert_der.empty() &&
#if MBEDTLS_VERSION_MAJOR >= 4
                  mbedtls_pk_parse_key(&impl.key, reinterpret_cast<const unsigned char*>(key_der.data()), key_der.size(), nullptr, 0) == 0 &&
#else
                  mbedtls_pk_parse_key(&impl.key, reinterpret_cast<const unsigned char*>(key_der.data()), key_der.size(),
                                       nullptr, 0, locked_random, &impl) == 0 &&
#endif
                  mbedtls_x509_crt_parse_der(&impl.cert, reinterpret_cast<const unsigned char*>(cert_der.data()), cert_der.size()) == 0;
    if (!loaded) {
        mbedtls_pk_free(&impl.key);
        mbedtls_pk_init(&impl.key);
        mbedtls_x509_crt_free(&impl.cert);
        mbedtls_x509_crt_init(&impl.cert);
#if MBEDTLS_VERSION_MAJOR >= 4
        // A P-256 key made by PSA and copied out: mbedTLS 4 keeps no raw ECP context
        psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
        psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
        psa_set_key_bits(&attr, 256);
        psa_set_key_algorithm(&attr, PSA_ALG_ECDSA(PSA_ALG_SHA_256));
        psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_HASH | PSA_KEY_USAGE_EXPORT);
        mbedtls_svc_key_id_t key_id = MBEDTLS_SVC_KEY_ID_INIT;
        if (psa_generate_key(&attr, &key_id) != PSA_SUCCESS) { error = "key: PSA key generation failed"; return nullptr; }
        rc = mbedtls_pk_copy_from_psa(key_id, &impl.key);
        psa_destroy_key(key_id);
        psa_reset_key_attributes(&attr);
        if (rc != 0) { error = "key: " + mbedtls_message(rc); return nullptr; }
#else
        if ((rc = mbedtls_pk_setup(&impl.key, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY))) != 0 ||
            (rc = mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(impl.key), locked_random, &impl)) != 0) {
            error = "key: " + mbedtls_message(rc);
            return nullptr;
        }
#endif
        std::vector<unsigned char> buf(512);
        rc = mbedtls_pk_write_key_der(&impl.key, buf.data(), buf.size());
        if (rc <= 0) { error = "key: " + mbedtls_message(rc); return nullptr; }
        key_der.assign(reinterpret_cast<const char*>(buf.data() + buf.size() - rc), static_cast<size_t>(rc));
        std::vector<std::string> dns = {"kube32-apiserver", "localhost"};
        for (const auto& d : dns_names) if (!d.empty()) dns.push_back(d);
        std::vector<std::string> ips = {"127.0.0.1"};
        for (const auto& ip : ip_addresses) if (!ip.empty() && ip != "0.0.0.0") ips.push_back(ip);
        if (!make_certificate(impl, dns, ips, cert_der, error)) return nullptr;
        if ((rc = mbedtls_x509_crt_parse_der(&impl.cert, reinterpret_cast<const unsigned char*>(cert_der.data()), cert_der.size())) != 0) {
            error = "certificate: " + mbedtls_message(rc);
            return nullptr;
        }
        if (save) save(key_der, cert_der);
    }
    impl.pem = der_to_pem(cert_der);

    if ((rc = mbedtls_ssl_config_defaults(&impl.conf, MBEDTLS_SSL_IS_SERVER, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT)) != 0 ||
        (rc = mbedtls_ssl_conf_own_cert(&impl.conf, &impl.cert, &impl.key)) != 0) {
        error = "configuration: " + mbedtls_message(rc);
        return nullptr;
    }
#if MBEDTLS_VERSION_MAJOR < 4
    mbedtls_ssl_conf_rng(&impl.conf, locked_random, &impl);
#endif
    mbedtls_ssl_conf_authmode(&impl.conf, MBEDTLS_SSL_VERIFY_NONE);
    return server;
}

// ---------------------------------------------------------------------------
// Client
// ---------------------------------------------------------------------------
struct TlsClient::Impl {
    std::mutex handshake_mutex;
#if MBEDTLS_VERSION_MAJOR < 4
    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context drbg;
    std::mutex rng_mutex;
#endif
    mbedtls_x509_crt roots;   // extra roots; the bundle covers the public CAs
    mbedtls_ssl_config conf;
};

} // namespace kube32::osal

// esp_crt_bundle.c: matches the top of a chain against the bundle (what
// esp_crt_bundle_attach installs as the verify callback)
extern "C" int esp_crt_verify_callback(void* buf, mbedtls_x509_crt* crt, int depth, uint32_t* flags);

namespace kube32::osal {
namespace {

#if MBEDTLS_VERSION_MAJOR < 4
int client_random(void* p, unsigned char* out, size_t len) {
    auto* impl = static_cast<TlsClient::Impl*>(p);
    std::lock_guard<std::mutex> lock(impl->rng_mutex);
    return mbedtls_ctr_drbg_random(&impl->drbg, out, len);
}
#endif

bool time_before(const mbedtls_x509_time& a, const mbedtls_x509_time& b) {
    const int x[] = {a.year, a.mon, a.day, a.hour, a.min, a.sec};
    const int y[] = {b.year, b.mon, b.day, b.hour, b.min, b.sec};
    for (int i = 0; i < 6; ++i) {
        if (x[i] != y[i]) return x[i] < y[i];
    }
    return false;
}

// The board checks dates as soon as it knows UTC. Certificate chain and
// hostname checks run even before time synchronization.
int verify_dates(void*, mbedtls_x509_crt* crt, int, uint32_t* flags) {
    const uint64_t unix_ms = System::get_unix_time_ms();
    if (unix_ms == 0) return 0;
    const time_t secs = static_cast<time_t>(unix_ms / 1000);
    struct tm tm;
    gmtime_r(&secs, &tm);
    const mbedtls_x509_time now{tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec};
    if (time_before(crt->valid_to, now)) *flags |= MBEDTLS_X509_BADCERT_EXPIRED;
    if (time_before(now, crt->valid_from)) *flags |= MBEDTLS_X509_BADCERT_FUTURE;
    return 0;
}

// Only general egress uses the public bundle. Preserve NOT_TRUSTED when
// the bundle callback fails, so the caller gets a certificate error.
int verify_certificate(void* ctx, mbedtls_x509_crt* crt, int depth, uint32_t* flags) {
    const uint32_t found = *flags;
    if (esp_crt_verify_callback(ctx, crt, depth, flags) != 0) *flags = found | MBEDTLS_X509_BADCERT_NOT_TRUSTED;
    return verify_dates(ctx, crt, depth, flags);
}

} // namespace

TlsClient::TlsClient() : impl_(std::make_unique<Impl>()) {}

TlsClient::~TlsClient() {
    mbedtls_ssl_config_free(&impl_->conf);
    mbedtls_x509_crt_free(&impl_->roots);
#if MBEDTLS_VERSION_MAJOR < 4
    mbedtls_ctr_drbg_free(&impl_->drbg);
    mbedtls_entropy_free(&impl_->entropy);
#endif
}

std::unique_ptr<TlsClient> TlsClient::create(const std::string& extra_roots_pem, std::string& error, Roots roots) {
    if (roots == Roots::ProvidedOnly && extra_roots_pem.empty()) {
        error = "missing TLS trust anchor";
        return nullptr;
    }
    std::unique_ptr<TlsClient> client(new TlsClient());
    Impl& impl = *client->impl_;
    mbedtls_x509_crt_init(&impl.roots);
    mbedtls_ssl_config_init(&impl.conf);
#if MBEDTLS_VERSION_MAJOR >= 4
    int rc = 0;
    if (psa_crypto_init() != PSA_SUCCESS) { error = "random generator: PSA Crypto did not start"; return nullptr; }
#else
    mbedtls_entropy_init(&impl.entropy);
    mbedtls_ctr_drbg_init(&impl.drbg);
    static const char kPers[] = "kube32-egress";
    int rc = mbedtls_ctr_drbg_seed(&impl.drbg, mbedtls_entropy_func, &impl.entropy,
                                   reinterpret_cast<const unsigned char*>(kPers), sizeof(kPers) - 1);
    if (rc != 0) { error = "random generator: " + mbedtls_message(rc); return nullptr; }
#endif
    if ((rc = mbedtls_ssl_config_defaults(&impl.conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT)) != 0) {
        error = "configuration: " + mbedtls_message(rc);
        return nullptr;
    }
#if MBEDTLS_VERSION_MAJOR < 4
    mbedtls_ssl_conf_rng(&impl.conf, client_random, &impl);
#endif
    mbedtls_ssl_conf_authmode(&impl.conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    if (roots == Roots::SystemAndProvided && esp_crt_bundle_attach(&impl.conf) != ESP_OK) {
        error = "the certificate bundle cannot be read";
        return nullptr;
    }
    if (!extra_roots_pem.empty()) {
        rc = mbedtls_x509_crt_parse(&impl.roots, reinterpret_cast<const unsigned char*>(extra_roots_pem.c_str()), extra_roots_pem.size() + 1);
        if (rc != 0) { error = "extra roots: " + mbedtls_message(rc); return nullptr; }
        mbedtls_ssl_conf_ca_chain(&impl.conf, &impl.roots, nullptr);
    }
    mbedtls_ssl_conf_verify(&impl.conf, roots == Roots::ProvidedOnly ? verify_dates : verify_certificate, nullptr);
    return client;
}

namespace detail {

struct TlsSession {
    mbedtls_ssl_context ssl;
    int fd;
};

// Blocking descriptors with SO_RCVTIMEO/SO_SNDTIMEO: a timeout surfaces as
// WANT_READ/WANT_WRITE, which every caller treats as the end of the wait
static int bio_send(void* ctx, const unsigned char* buf, size_t len) {
    int fd = *static_cast<int*>(ctx);
    int n = ::send(fd, buf, len, 0);
    if (n >= 0) return n;
    return (errno == EAGAIN || errno == EWOULDBLOCK) ? MBEDTLS_ERR_SSL_WANT_WRITE : MBEDTLS_ERR_NET_SEND_FAILED;
}

static int bio_recv(void* ctx, unsigned char* buf, size_t len) {
    int fd = *static_cast<int*>(ctx);
    int n = ::recv(fd, buf, len, 0);
    if (n >= 0) return n;
    return (errno == EAGAIN || errno == EWOULDBLOCK) ? MBEDTLS_ERR_SSL_WANT_READ : MBEDTLS_ERR_NET_RECV_FAILED;
}

TlsSession* tls_handshake(TlsServer& server, int fd) {
    auto* s = new (std::nothrow) TlsSession();
    if (!s) return nullptr;
    s->fd = fd;
    mbedtls_ssl_init(&s->ssl);
    if (mbedtls_ssl_setup(&s->ssl, &server.impl().conf) != 0) {
        mbedtls_ssl_free(&s->ssl);
        delete s;
        return nullptr;
    }
    mbedtls_ssl_set_bio(&s->ssl, &s->fd, bio_send, bio_recv, nullptr);
    int rc = mbedtls_ssl_handshake(&s->ssl);
    if (rc != 0) {
        static std::atomic<unsigned> logged{0};
        if (logged.fetch_add(1) < 8) {
            char reason[96];
            mbedtls_strerror(rc, reason, sizeof(reason));
            printf("[TLS] handshake failed: %s\n", reason);
        }
        mbedtls_ssl_free(&s->ssl);
        delete s;
        return nullptr;
    }
    return s;
}

TlsSession* tls_connect(TlsClient& client, int fd, const char* host, uint64_t deadline_ms, mem::FunctionRef<bool()> stop,
                        TlsStatus& status, std::string* why) {
    // On a C3, a simultaneous lease renewal and Pod list after link
    // recovery can exhaust internal RAM in two key exchanges. Share the
    // handshake budget per peer, leaving established streams independent.
    std::unique_lock<std::mutex> handshake(client.impl().handshake_mutex, std::defer_lock);
    if (!System::get_total_psram_bytes()) {
        for (;;) {
            if (stop()) { status = TlsStatus::Cancelled; return nullptr; }
            if (System::get_uptime_ms() >= deadline_ms) { status = TlsStatus::Timeout; return nullptr; }
            if (handshake.try_lock()) break;
            Thread::sleep_ms(10);
        }
    }
    auto* s = new (std::nothrow) TlsSession();
    if (!s) {
        status = TlsStatus::Handshake;
        if (why) *why = "out of memory";
        return nullptr;
    }
    s->fd = fd;
    mbedtls_ssl_init(&s->ssl);
    status = TlsStatus::Ok;
    int rc = mbedtls_ssl_setup(&s->ssl, &client.impl().conf);
    if (rc == 0) rc = mbedtls_ssl_set_hostname(&s->ssl, host);
    if (rc == 0) {
        mbedtls_ssl_set_bio(&s->ssl, &s->fd, bio_send, bio_recv, nullptr);
        while ((rc = mbedtls_ssl_handshake(&s->ssl)) == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) {
            if (stop()) { status = TlsStatus::Cancelled; break; }
            if (System::get_uptime_ms() >= deadline_ms) { status = TlsStatus::Timeout; break; }
        }
    }
    if (rc == 0 && status == TlsStatus::Ok) return s;
    if (status == TlsStatus::Ok) {
        // BAD_CERTIFICATE: a key usage that does not allow a TLS server
        if (rc == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED || (rc == MBEDTLS_ERR_SSL_BAD_CERTIFICATE && mbedtls_ssl_get_verify_result(&s->ssl) != 0)) {
            status = TlsStatus::Certificate;
            if (why) {
                char info[160];
                info[0] = '\0';
                mbedtls_x509_crt_verify_info(info, sizeof(info), "", mbedtls_ssl_get_verify_result(&s->ssl));
                *why = info;
                *why = why->substr(0, why->find('\n'));   // the first reason
            }
        } else {
            status = TlsStatus::Handshake;
            if (why) *why = mbedtls_message(rc);
        }
    }
    mbedtls_ssl_free(&s->ssl);
    delete s;
    return nullptr;
}

ssize_t tls_send(TlsSession* s, const void* buf, size_t len) {
    int rc = mbedtls_ssl_write(&s->ssl, static_cast<const unsigned char*>(buf), len);
    if (rc >= 0) return rc;
    errno = (rc == MBEDTLS_ERR_SSL_WANT_WRITE) ? EAGAIN : ECONNRESET;
    return -1;
}

ssize_t tls_recv(TlsSession* s, void* buf, size_t len) {
    int rc = mbedtls_ssl_read(&s->ssl, static_cast<unsigned char*>(buf), len);
    if (rc > 0) return rc;
    if (rc == 0 || rc == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || rc == MBEDTLS_ERR_SSL_CONN_EOF) return 0;
    errno = (rc == MBEDTLS_ERR_SSL_WANT_READ) ? EAGAIN : ECONNRESET;
    return -1;
}

bool tls_pending(TlsSession* s) {
    return mbedtls_ssl_get_bytes_avail(&s->ssl) > 0 || mbedtls_ssl_check_pending(&s->ssl) != 0;
}

void tls_free(TlsSession* s) {
    if (!s) return;
    mbedtls_ssl_close_notify(&s->ssl);
    mbedtls_ssl_free(&s->ssl);
    delete s;
}

} // namespace detail
} // namespace kube32::osal

#elif !defined(KUBE32_HAS_OPENSSL) // host build without OpenSSL: no TLS (tls_openssl.cpp has the OpenSSL one)

namespace kube32::osal {

struct TlsServer::Impl {
    std::string pem;
};

TlsServer::TlsServer() : impl_(std::make_unique<Impl>()) {}
TlsServer::~TlsServer() = default;
const std::string& TlsServer::certificate_pem() const { return impl_->pem; }
bool TlsServer::random_bytes(unsigned char*, size_t) { return false; }
bool tls_available() { return false; }

std::unique_ptr<TlsServer> TlsServer::create(const std::vector<std::string>&, const std::vector<std::string>&,
                                             const Loader&, const Saver&, std::string& error) {
    error = "this build has no TLS";
    return nullptr;
}

struct TlsClient::Impl {};
TlsClient::TlsClient() : impl_(std::make_unique<Impl>()) {}
TlsClient::~TlsClient() = default;

std::unique_ptr<TlsClient> TlsClient::create(const std::string&, std::string& error, Roots) {
    error = "this build has no TLS";
    return nullptr;
}

namespace detail {
struct TlsSession {};
TlsSession* tls_handshake(TlsServer&, int) { return nullptr; }
TlsSession* tls_connect(TlsClient&, int, const char*, uint64_t, mem::FunctionRef<bool()>, TlsStatus& status, std::string* why) {
    status = TlsStatus::Handshake;
    if (why) *why = "this build has no TLS";
    return nullptr;
}
ssize_t tls_send(TlsSession*, const void*, size_t) { errno = ENOTSUP; return -1; }
ssize_t tls_recv(TlsSession*, void*, size_t) { errno = ENOTSUP; return -1; }
void tls_free(TlsSession*) {}
bool tls_pending(TlsSession*) { return false; }
} // namespace detail
} // namespace kube32::osal

#endif

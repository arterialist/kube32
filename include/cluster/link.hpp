#pragma once

#include "storage/store.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

namespace kube32::cluster {

struct Endpoint {
    enum class Kind : uint8_t { None = 0, Radio = 1, Udp = 2 };
    Kind kind{Kind::None};
    uint8_t mac[6]{};
    uint32_t ipv4{0};   // network byte order
    uint16_t port{0};   // network byte order

    bool valid() const { return kind != Kind::None; }
    bool operator==(const Endpoint& o) const {
        if (kind != o.kind) return false;
        if (kind == Kind::Radio) return std::memcmp(mac, o.mac, 6) == 0;
        if (kind == Kind::Udp) return ipv4 == o.ipv4 && port == o.port;
        return true;
    }
    bool operator!=(const Endpoint& o) const { return !(*this == o); }
    bool operator<(const Endpoint& o) const {
        if (kind != o.kind) return kind < o.kind;
        if (kind == Kind::Radio) return std::memcmp(mac, o.mac, 6) < 0;
        if (kind == Kind::Udp) return ipv4 != o.ipv4 ? ipv4 < o.ipv4 : port < o.port;
        return false;
    }
};

// The datagram boundary. Drivers copy bytes before returning and never block
// radio callbacks. `peer` is 1..voters when addressed by voter index, or 0
// when addressed directly via `endpoint` (dynamic workers and radio broadcast).
struct Datagram {
    static constexpr size_t kRadioMtu = 250;
    static constexpr size_t kUdpMtu = 1400;
    static constexpr size_t kMaxBytes = 1470;

    unsigned peer{0};
    Endpoint endpoint{};
    size_t size{0};
    uint8_t bytes[kMaxBytes]{};
};

struct Driver {
    virtual ~Driver() = default;
    virtual size_t mtu() const { return Datagram::kRadioMtu; }
    virtual bool send(const Datagram&) = 0;
    virtual bool receive(Datagram&) = 0;
    virtual void wait(uint32_t timeout_ms);
    virtual void wake() {}
};

struct Config {
    // Voter roster and transport:
    //   Voters:  "<id>,<voters>,udp,<ip1:port1>,..." or "<id>,<voters>,now:<ch>,<mac1>,..."
    //   Workers: "worker,now:<ch>" | "now:<ch>" | "worker,now:<ch>,<voter_mac1>,..."
    //            | "worker,udp,<voter_ip1:port1>,..."
    //            | legacy "<worker_id>,<voters>,<transport>,<voter_1>,...,<worker_ep>"
    std::string endpoints;
    std::string key;
    std::string voter_key;
    unsigned id{0};       // 1..voters for voters; 0 (or > voters) for dynamic workers
    unsigned voters{0};   // number of configured voters (0 when discovering over radio broadcast)
    uint16_t api{6443};
    uint16_t proxy{16443};
    bool dynamic_proxy_on_voter{false}; // host simulation: pick an ephemeral proxy port on voters
    std::string directory;
    size_t log_region_bytes{256 * 1024};
    std::function<void(const std::function<void()>&)> io_call{};

    // Parsed transport & voter endpoints (populated by parse()).
    int channel{0}; // 1..13 for ESP-NOW, 0 for UDP
    std::vector<Endpoint> voter_list; // index 0..voters-1
    Endpoint bind_endpoint{};         // local bind endpoint when explicitly listed

    bool is_voter() const { return id >= 1 && id <= voters && voters >= 1; }
    bool is_worker() const { return !is_voter(); }
    int radio_channel() const;
    // Canonical voter-only identity string ("udp,<v1>,..." or "now:<ch>,<v1>,...")
    // so adding or removing workers never invalidates voter quorum storage.
    std::string voter_roster() const;
    bool parse(const std::string& text);
};

bool start(Config config, Driver* custom = nullptr);
void stop();
bool active();
bool elected();
uint64_t leader_ballot();
uint16_t proxy_port();

// Registers this node's worker identity (for reverse kubelet streams from the
// leader and instant encrypted pod-sync wakeups).
void set_local_worker(const std::string& node_name, uint16_t kubelet_port, std::function<void()> on_sync = {});
void notify_worker_sync(const std::string& node_name);
bool reverse_endpoint(const std::string& node_name, std::string& ip, uint16_t& port);

// Encrypts/decrypts voter-only cluster secrets (such as shared API TLS keys)
// under VOTEKEY so standby control planes present the same API identity on failover.
bool has_voter_key();
bool seal_voter_secret(const std::string& plaintext, std::string& out_hex);
bool open_voter_secret(const std::string& hex_blob, std::string& out_plaintext);

void configure_store(storage::StoreOptions& options);
bool radio_receive(const uint8_t* mac, const uint8_t* bytes, size_t size);

} // namespace kube32::cluster

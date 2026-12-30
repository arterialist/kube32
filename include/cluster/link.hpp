#pragma once
#include "storage/store.hpp"
#include <cstdint>
#include <string>

namespace kube32::cluster {
// The datagram boundary. Peer numbers are local to the configured roster.
// Drivers must copy data before returning and must never block the radio callback.
struct Datagram {
    unsigned peer;
    size_t size;
    uint8_t bytes[250];
};
struct Driver {
    virtual ~Driver() = default;
    virtual bool send(const Datagram &) = 0;
    virtual bool receive(Datagram &) = 0;
};

struct Config {
    std::string endpoints; // udp,IP:port,... or now:channel,MAC,...
    std::string key, voter_key;
    unsigned id = 0, voters = 0; // one-based, voters listed first
    uint16_t api = 6443, proxy = 16443;
    std::string directory;
    bool parse(const std::string &text);
    int radio_channel() const;
};
bool start(Config config, Driver *custom = nullptr);
bool elected();
void configure_store(storage::StoreOptions &options);
bool radio_receive(const uint8_t *mac, const uint8_t *bytes, size_t size);
} // namespace kube32::cluster

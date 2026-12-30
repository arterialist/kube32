#pragma once
#include "cluster/link.hpp"
#include "storage/flash_log.hpp"
#include <atomic>
#include <map>
#include <mutex>
#include <set>
#include <vector>

namespace kube32::cluster {
// One Paxos instance per leadership ballot, with a monotonically extending
// sequence of complete images inside the ballot. Only one write in flight.
class Quorum {
  public:
    using Send = std::function<void(unsigned, const std::string &)>;
    Quorum(Config config, Send send, std::function<void()> fence);
    bool load();
    void tick(uint64_t now);
    void receive(unsigned from, const std::string &msg, uint64_t now);
    bool leader() const { return active_.load(); }
    void attach(storage::StoreOptions &);

  private:
    using Image = std::map<std::string, std::pair<uint64_t, std::string>>;
    struct Version {
        uint64_t ballot = 0, revision = 0;
        bool operator<(const Version &b) const {
            return ballot == b.ballot ? revision < b.revision : ballot < b.ballot;
        }
        bool operator==(const Version &b) const { return ballot == b.ballot && revision == b.revision; }
    };
    enum Phase { Passive, Prepare, Fetch, Propose, Serving };
    Config cfg_;
    Send send_;
    std::function<void()> fence_;
    Phase phase_ = Passive;
    std::atomic<bool> active_{false};
    std::mutex mutex_;
    uint64_t promise_ = 0, deadline_ = 0, next_ = 0, round_ = 0, now_ = 0;
    Version accepted_, best_;
    unsigned source_ = 0;
    std::set<unsigned> votes_;
    std::map<unsigned, size_t> offsets_;
    std::string image_, incoming_;
    Version receiving_;
    Image objects_;
    std::unique_ptr<storage::FlashRegion> region_;
    std::unique_ptr<storage::FlashLog> log_;
    uint64_t generation_ = 0;
    bool save();
    bool decode();
    void reset_timeout();
    void campaign();
    void propose();
    void confirm(unsigned peer);
    void transmit(unsigned peer);
    bool write(uint64_t rev, const std::string &key, const std::string *value);
};
} // namespace kube32::cluster

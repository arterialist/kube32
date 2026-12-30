#pragma once

#include "cluster/link.hpp"
#include "storage/flash_log.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace kube32::cluster {

// Pre-Vote Paxos leader election with incremental delta log replication,
// automatic snapshot fallback for lagging peers, PersistClass-aware flash
// durability, and non-destructive in-process step-down on partition.
class Quorum {
public:
    using Send = std::function<void(unsigned, const std::string&)>;
    using Demote = std::function<void()>;

    static constexpr size_t kMaxObjectBytes = 32 * 1024;
    static constexpr size_t kMaxDurableBytes = 64 * 1024;
    static constexpr size_t kMaxEphemeralBytes = 32 * 1024;
    static constexpr size_t kMaxDeltaHistory = 64;
    static constexpr size_t kMaxDeltaHistoryBytes = 64 * 1024;

    Quorum(Config config, Send send, Demote on_demote = {}, size_t max_msg_bytes = 210);
    ~Quorum();

    bool load();
    void tick(uint64_t now);
    void receive(unsigned from, const std::string& msg, uint64_t now);

    bool leader() const { return active_.load(std::memory_order_acquire); }
    uint64_t ballot() const { return active_ballot_.load(std::memory_order_acquire); }
    void attach(storage::StoreOptions& options);

private:
    struct Version {
        uint64_t ballot{0};
        uint64_t revision{0};
        bool operator<(const Version& b) const {
            return ballot == b.ballot ? revision < b.revision : ballot < b.ballot;
        }
        bool operator==(const Version& b) const {
            return ballot == b.ballot && revision == b.revision;
        }
        bool operator!=(const Version& b) const { return !(*this == b); }
        bool operator<=(const Version& b) const { return !(b < *this); }
    };

    struct ObjectEntry {
        uint64_t revision{0};
        std::string value;
        uint64_t durable_fp{0};
        uint64_t last_flash_ms{0};
        bool ephemeral{false};
    };

    struct DeltaRecord {
        uint64_t ballot{0};
        uint64_t prev_rev{0};
        uint64_t rev{0};
        bool erase{false};
        std::string key;
        std::string value;
        std::string payload; // serialized wire body + 16-byte SHA-256 tag
    };

    struct PeerSync {
        uint64_t acked_rev{0};
        size_t snapshot_offset{0};
        uint64_t delta_rev{0};
        size_t delta_offset{0};
        bool snapshot_mode{false};
        uint64_t last_send_ms{0};
    };

    enum class Phase : uint8_t { Passive, PreVote, Prepare, Fetch, Propose, Serving };

    Config cfg_;
    Send send_;
    Demote on_demote_;
    size_t chunk_bytes_{152};

    Phase phase_{Phase::Passive};
    std::atomic<bool> active_{false};
    std::atomic<uint64_t> active_ballot_{0};

    std::mutex mutex_;
    std::condition_variable commit_cv_;

    uint64_t now_{0};
    uint64_t promise_{0};
    uint64_t highest_seen_{0};
    uint64_t pre_ballot_{0};
    uint64_t deadline_{0};
    uint64_t leader_lease_until_{0};
    uint64_t next_tick_send_{0};
    uint64_t round_{0};

    // Durable vs live revision tracking
    Version accepted_{};           // current in-memory state {ballot, rev}
    uint64_t persisted_ballot_{0}; // ballot last written in kMetaKey
    uint64_t durable_rev_{0};      // revision of last durable object written to FlashLog
    uint64_t min_next_rev_{0};     // reserved revision floor so resourceVersion stays monotonic after reboot

    // Election & recovery tracking
    Version best_durable_{};
    Version best_live_{};
    uint64_t max_min_next_rev_{0};
    unsigned source_{0};
    std::set<unsigned> votes_;
    std::set<unsigned> lease_acks_;

    // Snapshot buffers (used only during election sync or lagging follower catch-up)
    std::string snapshot_cache_;
    Version snapshot_version_{};
    std::string incoming_snapshot_;
    Version receiving_snapshot_{};

    // Delta buffers
    std::deque<DeltaRecord> deltas_;
    size_t delta_bytes_{0};
    uint64_t commit_rev_{0};
    std::map<uint64_t, std::set<unsigned>> delta_acks_;
    std::map<unsigned, PeerSync> peers_;

    // Follower incoming delta reassembly
    uint64_t rx_delta_ballot_{0};
    uint64_t rx_delta_prev_{0};
    uint64_t rx_delta_rev_{0};
    bool rx_delta_erase_{false};
    uint32_t rx_delta_total_{0};
    std::string rx_delta_buf_;
    std::map<uint32_t, std::string> rx_delta_ooo_;
    uint64_t last_missing_rev_{~uint64_t(0)};
    uint64_t last_missing_ms_{0};

    // Live registry state
    std::map<std::string, ObjectEntry> objects_;
    size_t durable_bytes_{0};
    size_t ephemeral_bytes_{0};

    std::unique_ptr<storage::FlashRegion> region_;
    std::unique_ptr<storage::FlashLog> log_;
    bool storage_corrupt_{false};

    void run_io(const std::function<void()>& fn);
    std::string encode_meta() const;
    bool save_meta(bool sync_now);
    bool persist_full_snapshot_locked();
    std::string build_snapshot_locked() const;
    bool parse_and_apply_snapshot_locked(const std::string& raw, Version ver, bool persist);
    bool apply_mutation_locked(Version ver, const std::string& key, const std::string* value, bool persist);

    void reset_election_timeout();
    void step_down_locked();
    void start_prevote_locked();
    void start_prepare_locked();
    void start_propose_locked();
    void record_vote_locked(unsigned peer);
    void record_revision_ack_locked(unsigned peer, uint64_t rev);
    void send_sync_to_peer_locked(unsigned peer);
    void send_delta_chunks_locked(unsigned peer, const DeltaRecord& d, size_t from_offset, size_t max_packets);
    void send_snapshot_chunks_locked(unsigned peer, size_t from_offset, size_t max_packets);

    bool write(uint64_t rev, const std::string& key, const std::string* value);
};

} // namespace kube32::cluster

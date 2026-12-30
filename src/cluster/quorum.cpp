#include "cluster/quorum.hpp"
#include "osal/sha256.hpp"
#include "osal/thread.hpp"
#include "storage/persist_policy.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <sys/stat.h>
#include <unistd.h>

namespace kube32::cluster {
namespace {

const std::string kMetaKey("\x02meta", 5);
constexpr uint64_t kRevisionReserveStep = 2000;
constexpr uint64_t kDeferredFlashIntervalMs = 600000; // 10 minutes, matching StoreOptions
constexpr uint64_t kLeaderLeaseDurationMs = 2400;
constexpr uint64_t kFollowerLeaseHoldMs = 1500;
constexpr uint64_t kHeartbeatIntervalMs = 350;

std::string put64(uint64_t v) {
    std::string s(8, '\0');
    for (unsigned i = 0; i < 8; ++i) s[i] = static_cast<char>((v >> (i * 8)) & 0xFFu);
    return s;
}

std::string put32(uint32_t v) {
    std::string s(4, '\0');
    for (unsigned i = 0; i < 4; ++i) s[i] = static_cast<char>((v >> (i * 8)) & 0xFFu);
    return s;
}

std::string put16(uint16_t v) {
    std::string s(2, '\0');
    s[0] = static_cast<char>(v & 0xFFu);
    s[1] = static_cast<char>((v >> 8) & 0xFFu);
    return s;
}

uint64_t read64(const std::string& s, size_t p) {
    uint64_t v = 0;
    for (unsigned i = 0; i < 8; ++i) v |= static_cast<uint64_t>(static_cast<uint8_t>(s[p + i])) << (8 * i);
    return v;
}

uint32_t read32(const std::string& s, size_t p) {
    uint32_t v = 0;
    for (unsigned i = 0; i < 4; ++i) v |= static_cast<uint32_t>(static_cast<uint8_t>(s[p + i])) << (8 * i);
    return v;
}

uint16_t read16(const std::string& s, size_t p) {
    return static_cast<uint16_t>(static_cast<uint8_t>(s[p]) |
                                 (static_cast<uint16_t>(static_cast<uint8_t>(s[p + 1])) << 8));
}

std::string sha256_bytes(const void* data, size_t len) {
    auto d = osal::Sha256::of(data, len);
    return std::string(reinterpret_cast<const char*>(d.data()), d.size());
}

std::string sha256_str(const std::string& s) {
    return sha256_bytes(s.data(), s.size());
}

size_t entry_footprint(const std::string& key, const std::string& val) {
    return 24 + key.size() + val.size();
}

} // namespace

Quorum::Quorum(Config config, Send send, Demote on_demote, size_t max_msg_bytes)
    : cfg_(std::move(config)),
      send_(std::move(send)),
      on_demote_(std::move(on_demote)) {
    // Largest header among chunked messages ('A' is 41 bytes, 'E' is 34 bytes).
    const size_t safe_msg = std::max<size_t>(max_msg_bytes, 96);
    chunk_bytes_ = safe_msg - 48;
}

Quorum::~Quorum() = default;

void Quorum::run_io(const std::function<void()>& fn) {
    if (cfg_.io_call) cfg_.io_call(fn);
    else fn();
}

std::string Quorum::encode_meta() const {
    const std::string roster_id = sha256_str(cfg_.voter_roster() + "|" + cfg_.voter_key);
    std::string m;
    m.reserve(112);
    m += put64(cfg_.id);
    m += put64(cfg_.voters);
    m += roster_id; // 32 bytes
    m += put64(promise_);
    m += put64(persisted_ballot_);
    m += put64(durable_rev_);
    m += put64(min_next_rev_);
    m += sha256_str(m); // 32 bytes => total 112 bytes
    return m;
}

bool Quorum::save_meta(bool sync_now) {
    if (!log_ || storage_corrupt_) return false;
    const std::string meta = encode_meta();
    const uint64_t rev_tag = std::max(durable_rev_, min_next_rev_);
    bool ok = false;
    run_io([&]() {
        ok = log_->append_put(kMetaKey, meta, rev_tag, 0);
        if (ok && sync_now) ok = log_->sync();
    });
    if (!ok) storage_corrupt_ = true;
    return ok;
}

bool Quorum::load() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (cfg_.directory.empty() || !cfg_.is_voter()) return false;

    const std::string path = cfg_.directory + "/k32.vote";
    const size_t region_size = std::max<size_t>(cfg_.log_region_bytes, 192 * 1024);
    bool exists = false;
    bool bad_existing_size = false;
    std::string meta_raw;
    bool recovered_ok = false;

    objects_.clear();
    durable_bytes_ = 0;
    ephemeral_bytes_ = 0;

    run_io([&]() {
        struct stat st{};
        exists = (::stat(path.c_str(), &st) == 0);
        if (exists && static_cast<size_t>(st.st_size) != region_size) {
            bad_existing_size = true;
            return;
        }
        if (!exists && errno != ENOENT) {
            bad_existing_size = true;
            return;
        }
        region_ = storage::create_file_flash_region(path, region_size);
        if (!region_) return;
        log_ = std::make_unique<storage::FlashLog>(*region_, kMaxObjectBytes + 1024);
        uint64_t max_rev = 0;
        recovered_ok = log_->recover(
            [&](storage::FlashLog::RecordType type, const std::string& k, std::string& v, uint64_t rev) {
                if (k == kMetaKey) {
                    if (type == storage::FlashLog::RecordType::Put) meta_raw = std::move(v);
                    return;
                }
                if (type == storage::FlashLog::RecordType::Delete) {
                    auto it = objects_.find(k);
                    if (it != objects_.end()) {
                        const size_t fp = entry_footprint(k, it->second.value);
                        if (it->second.ephemeral) ephemeral_bytes_ -= std::min(ephemeral_bytes_, fp);
                        else durable_bytes_ -= std::min(durable_bytes_, fp);
                        objects_.erase(it);
                    }
                    return;
                }
                if (type == storage::FlashLog::RecordType::Put) {
                    auto old = objects_.find(k);
                    if (old != objects_.end()) {
                        const size_t fp = entry_footprint(k, old->second.value);
                        if (old->second.ephemeral) ephemeral_bytes_ -= std::min(ephemeral_bytes_, fp);
                        else durable_bytes_ -= std::min(durable_bytes_, fp);
                    }
                    const storage::PersistClass pc = storage::persist_class(k);
                    const bool ephem = (pc == storage::PersistClass::Ephemeral);
                    const size_t fp = entry_footprint(k, v);
                    if (ephem) ephemeral_bytes_ += fp;
                    else durable_bytes_ += fp;
                    ObjectEntry entry;
                    entry.revision = rev;
                    entry.durable_fp = (pc == storage::PersistClass::Deferred) ? storage::durable_fingerprint(k, v) : 0;
                    entry.value = std::move(v);
                    entry.ephemeral = ephem;
                    objects_[k] = std::move(entry);
                }
            },
            max_rev);
    });

    if (bad_existing_size || !region_ || !log_ || !recovered_ok) return false;

    if (!exists || meta_raw.empty()) {
        // Brand new quorum file (or interrupted before initial meta sync).
        if (exists && !objects_.empty()) return false;
        objects_.clear();
        durable_bytes_ = 0;
        ephemeral_bytes_ = 0;
        promise_ = 0;
        persisted_ballot_ = 0;
        durable_rev_ = 0;
        min_next_rev_ = 0;
        accepted_ = {0, 0};
        return save_meta(true);
    }

    if (meta_raw.size() != 112) return false;
    if (sha256_str(meta_raw.substr(0, 80)) != meta_raw.substr(80, 32)) return false;
    const std::string expected_roster = sha256_str(cfg_.voter_roster() + "|" + cfg_.voter_key);
    if (read64(meta_raw, 0) != cfg_.id || read64(meta_raw, 8) != cfg_.voters ||
        meta_raw.substr(16, 32) != expected_roster) {
        return false;
    }

    promise_ = read64(meta_raw, 48);
    persisted_ballot_ = read64(meta_raw, 56);
    durable_rev_ = read64(meta_raw, 64);
    min_next_rev_ = read64(meta_raw, 72);
    if (persisted_ballot_ > promise_ || durable_bytes_ > kMaxDurableBytes) return false;

    // Purge any trailing durable record written at a revision higher than the
    // committed durable_rev_ in kMetaKey (power cut before meta commit).
    for (auto it = objects_.begin(); it != objects_.end();) {
        if (it->second.revision > durable_rev_) {
            const size_t fp = entry_footprint(it->first, it->second.value);
            if (it->second.ephemeral) ephemeral_bytes_ -= std::min(ephemeral_bytes_, fp);
            else durable_bytes_ -= std::min(durable_bytes_, fp);
            it = objects_.erase(it);
        } else {
            ++it;
        }
    }

    highest_seen_ = promise_;
    accepted_ = {persisted_ballot_, durable_rev_};
    commit_rev_ = durable_rev_;
    return true;
}

bool Quorum::persist_full_snapshot_locked() {
    if (!log_ || storage_corrupt_) return false;
    bool ok = true;
    uint64_t max_dur_rev = durable_rev_;
    for (const auto& [k, e] : objects_) {
        if (!e.ephemeral && e.revision > max_dur_rev) max_dur_rev = e.revision;
    }
    if (accepted_.revision > max_dur_rev) max_dur_rev = accepted_.revision;

    // Ensure FlashLog reflects the exact durable object set in objects_.
    std::vector<std::string> stale_keys;
    run_io([&]() {
        uint64_t ignored = 0;
        std::map<std::string, bool> on_disk;
        if (!log_->recover(
                [&](storage::FlashLog::RecordType type, const std::string& k, std::string&, uint64_t) {
                    if (k != kMetaKey && type == storage::FlashLog::RecordType::Put) on_disk[k] = true;
                },
                ignored)) {
            ok = false;
            return;
        }
        for (const auto& [k, _] : on_disk) {
            auto it = objects_.find(k);
            if (it == objects_.end() || it->second.ephemeral) {
                if (!log_->append_delete(k, accepted_.revision)) {
                    ok = false;
                    return;
                }
            }
        }
        for (auto& [k, e] : objects_) {
            if (e.ephemeral) continue;
            const uint64_t fp = storage::value_fingerprint(e.value);
            if (!log_->has_value(k, fp)) {
                if (!log_->append_put(k, e.value, e.revision, fp)) {
                    ok = false;
                    return;
                }
            }
            e.last_flash_ms = now_;
        }
        durable_rev_ = max_dur_rev;
        persisted_ballot_ = accepted_.ballot;
        if (accepted_.revision > min_next_rev_) min_next_rev_ = accepted_.revision + kRevisionReserveStep;
        const std::string meta = encode_meta();
        if (!log_->append_put(kMetaKey, meta, std::max(durable_rev_, min_next_rev_), 0) || !log_->sync()) {
            ok = false;
        }
    });
    if (!ok) storage_corrupt_ = true;
    return ok;
}

std::string Quorum::build_snapshot_locked() const {
    std::string out;
    out.reserve(40 + durable_bytes_ + ephemeral_bytes_);
    out += put64(objects_.size());
    for (const auto& [k, e] : objects_) {
        out += put64(e.revision);
        out += put64(k.size());
        out += put64(e.value.size());
        out += k;
        out += e.value;
    }
    out += sha256_str(out);
    return out;
}

bool Quorum::parse_and_apply_snapshot_locked(const std::string& raw, Version ver, bool persist) {
    if (raw.size() < 40 || raw.size() > 40 + kMaxDurableBytes + kMaxEphemeralBytes) return false;
    const size_t body_len = raw.size() - 32;
    if (sha256_bytes(raw.data(), body_len) != raw.substr(body_len, 32)) return false;

    const uint64_t count = read64(raw, 0);
    size_t p = 8;
    std::map<std::string, ObjectEntry> parsed;
    size_t dur = 0, ephem = 0;

    for (uint64_t i = 0; i < count; ++i) {
        if (body_len - p < 24) return false;
        const uint64_t rev = read64(raw, p);
        const uint64_t klen = read64(raw, p + 8);
        const uint64_t vlen = read64(raw, p + 16);
        p += 24;
        if (klen == 0 || klen > 1024 || vlen > kMaxObjectBytes || klen > body_len - p ||
            vlen > body_len - p - klen || rev > ver.revision) {
            return false;
        }
        std::string key = raw.substr(p, static_cast<size_t>(klen));
        std::string val = raw.substr(p + static_cast<size_t>(klen), static_cast<size_t>(vlen));
        p += static_cast<size_t>(klen + vlen);

        const storage::PersistClass pc = storage::persist_class(key);
        const bool is_ephem = (pc == storage::PersistClass::Ephemeral);
        const size_t fp = entry_footprint(key, val);
        if (is_ephem) {
            ephem += fp;
            if (ephem > kMaxEphemeralBytes) return false;
        } else {
            dur += fp;
            if (dur > kMaxDurableBytes) return false;
        }

        ObjectEntry e;
        e.revision = rev;
        e.ephemeral = is_ephem;
        e.durable_fp = (pc == storage::PersistClass::Deferred) ? storage::durable_fingerprint(key, val) : 0;
        e.last_flash_ms = now_;
        e.value = std::move(val);
        if (!parsed.emplace(std::move(key), std::move(e)).second) return false;
    }
    if (p != body_len) return false;

    auto prev_objects = std::move(objects_);
    const size_t prev_dur = durable_bytes_;
    const size_t prev_ephem = ephemeral_bytes_;
    const Version prev_acc = accepted_;

    objects_ = std::move(parsed);
    durable_bytes_ = dur;
    ephemeral_bytes_ = ephem;
    accepted_ = ver;

    if (persist && !persist_full_snapshot_locked()) {
        objects_ = std::move(prev_objects);
        durable_bytes_ = prev_dur;
        ephemeral_bytes_ = prev_ephem;
        accepted_ = prev_acc;
        return false;
    }
    return true;
}

bool Quorum::apply_mutation_locked(Version ver, const std::string& key, const std::string* value, bool persist) {
    if (key.empty() || key.size() > 1024 || key == kMetaKey) return false;
    if (value && value->size() > kMaxObjectBytes) return false;

    const storage::PersistClass pc = storage::persist_class(key);
    const bool is_ephem = (pc == storage::PersistClass::Ephemeral);

    size_t next_dur = durable_bytes_;
    size_t next_ephem = ephemeral_bytes_;
    auto existing = objects_.find(key);
    if (existing != objects_.end()) {
        const size_t old_fp = entry_footprint(key, existing->second.value);
        if (existing->second.ephemeral) next_ephem -= std::min(next_ephem, old_fp);
        else next_dur -= std::min(next_dur, old_fp);
    }
    if (value) {
        const size_t new_fp = entry_footprint(key, *value);
        if (is_ephem) {
            if (next_ephem + new_fp > kMaxEphemeralBytes) {
                // Evict oldest ephemeral Event/Lease entries if ephemeral buffer is full
                // (never evicting the key being written).
                while (next_ephem + new_fp > kMaxEphemeralBytes) {
                    auto oldest = objects_.end();
                    for (auto it = objects_.begin(); it != objects_.end(); ++it) {
                        if (!it->second.ephemeral || it->first == key) continue;
                        if (oldest == objects_.end() || it->second.revision < oldest->second.revision) oldest = it;
                    }
                    if (oldest == objects_.end()) return false;
                    next_ephem -= std::min(next_ephem, entry_footprint(oldest->first, oldest->second.value));
                    objects_.erase(oldest);
                }
            }
            next_ephem += new_fp;
        } else {
            if (next_dur + new_fp > kMaxDurableBytes) return false;
            next_dur += new_fp;
        }
    }

    uint64_t new_dfp = 0;
    bool need_flash_obj = false;
    if (persist && !is_ephem) {
        if (!value) {
            need_flash_obj = (existing != objects_.end());
        } else if (pc == storage::PersistClass::Deferred) {
            new_dfp = storage::durable_fingerprint(key, *value);
            if (existing == objects_.end() || existing->second.durable_fp != new_dfp ||
                (now_ >= existing->second.last_flash_ms &&
                 now_ - existing->second.last_flash_ms >= kDeferredFlashIntervalMs)) {
                need_flash_obj = true;
            }
        } else {
            need_flash_obj = true;
        }
    }

    const bool need_reserve = persist && (ver.revision > min_next_rev_);
    const bool need_ballot = persist && (ver.ballot != persisted_ballot_);
    if (persist && (need_flash_obj || need_reserve || need_ballot)) {
        if (!log_ || storage_corrupt_) return false;
        const uint64_t prev_dur_rev = durable_rev_;
        const uint64_t prev_min_next = min_next_rev_;
        const uint64_t prev_pballot = persisted_ballot_;

        if (need_flash_obj) durable_rev_ = ver.revision;
        if (need_reserve) min_next_rev_ = ver.revision + kRevisionReserveStep;
        persisted_ballot_ = ver.ballot;
        const std::string meta = encode_meta();
        const uint64_t meta_rev = std::max(durable_rev_, min_next_rev_);

        bool ok = false;
        run_io([&]() {
            if (need_flash_obj) {
                if (value) {
                    ok = log_->append_put(key, *value, ver.revision, storage::value_fingerprint(*value));
                } else {
                    ok = log_->append_delete(key, ver.revision);
                }
                if (!ok) return;
            }
            ok = log_->append_put(kMetaKey, meta, meta_rev, 0) && log_->sync();
        });
        if (!ok) {
            durable_rev_ = prev_dur_rev;
            min_next_rev_ = prev_min_next;
            persisted_ballot_ = prev_pballot;
            storage_corrupt_ = true;
            return false;
        }
    }

    if (value) {
        ObjectEntry entry;
        entry.revision = ver.revision;
        entry.value = *value;
        entry.ephemeral = is_ephem;
        entry.durable_fp = (pc == storage::PersistClass::Deferred)
                               ? (new_dfp ? new_dfp : storage::durable_fingerprint(key, *value))
                               : 0;
        entry.last_flash_ms = need_flash_obj
                                  ? now_
                                  : (existing != objects_.end() ? existing->second.last_flash_ms : now_);
        objects_[key] = std::move(entry);
    } else if (existing != objects_.end()) {
        objects_.erase(existing);
    }

    durable_bytes_ = next_dur;
    ephemeral_bytes_ = next_ephem;
    accepted_ = ver;
    return true;
}

void Quorum::reset_election_timeout() {
    deadline_ = now_ + 2200 + ((cfg_.id * 431 + promise_ * 73 + (now_ % 197)) % 1200);
}

void Quorum::step_down_locked() {
    const bool was_active = active_.exchange(false, std::memory_order_acq_rel);
    active_ballot_.store(0, std::memory_order_release);
    phase_ = Phase::Passive;
    incoming_snapshot_.clear();
    receiving_snapshot_ = {};
    rx_delta_buf_.clear();
    rx_delta_ooo_.clear();
    rx_delta_total_ = 0;
    commit_cv_.notify_all();
    reset_election_timeout();
    if (was_active) {
        std::printf("[QUORUM] leader %u stepped down at ballot %llu\n", cfg_.id,
                    static_cast<unsigned long long>(promise_));
        std::fflush(stdout);
        if (on_demote_) on_demote_();
    }
}

void Quorum::start_prevote_locked() {
    if (storage_corrupt_) {
        step_down_locked();
        return;
    }
    if (cfg_.voters <= 1) {
        start_prepare_locked();
        return;
    }
    phase_ = Phase::PreVote;
    const uint64_t base = std::max(promise_, highest_seen_);
    pre_ballot_ = ((base >> 8) + 1) * 256 + cfg_.id;
    votes_ = {cfg_.id};
    next_tick_send_ = 0;
    reset_election_timeout();
}

void Quorum::start_prepare_locked() {
    phase_ = Phase::Prepare;
    const uint64_t base = std::max({promise_, highest_seen_, pre_ballot_ > 256 ? pre_ballot_ - 256 : 0});
    const uint64_t cand = (pre_ballot_ > promise_ && (pre_ballot_ & 255) == cfg_.id)
                              ? pre_ballot_
                              : (((base >> 8) + 1) * 256 + cfg_.id);
    promise_ = cand;
    highest_seen_ = std::max(highest_seen_, promise_);
    if (!save_meta(true)) {
        step_down_locked();
        return;
    }
    best_durable_ = {persisted_ballot_, durable_rev_};
    best_live_ = accepted_;
    max_min_next_rev_ = std::max({min_next_rev_, accepted_.revision, durable_rev_});
    source_ = cfg_.id;
    incoming_snapshot_.clear();
    votes_ = {cfg_.id};
    next_tick_send_ = 0;
    reset_election_timeout();
    if (cfg_.voters <= 1) {
        start_propose_locked();
    }
}

void Quorum::start_propose_locked() {
    phase_ = Phase::Propose;
    const uint64_t target_rev = std::max({accepted_.revision, durable_rev_, max_min_next_rev_});
    accepted_ = {promise_, target_rev};
    if (!persist_full_snapshot_locked()) {
        step_down_locked();
        return;
    }
    deltas_.clear();
    delta_bytes_ = 0;
    delta_acks_.clear();
    snapshot_cache_ = build_snapshot_locked();
    snapshot_version_ = accepted_;

    votes_ = {cfg_.id};
    peers_.clear();
    for (unsigned i = 1; i <= cfg_.voters; ++i) {
        if (i == cfg_.id) continue;
        PeerSync ps;
        ps.snapshot_mode = true;
        ps.snapshot_offset = 0;
        ps.acked_rev = 0;
        peers_[i] = ps;
    }
    next_tick_send_ = 0;
    deadline_ = now_ + 6000;
    if (cfg_.voters <= 1) {
        record_vote_locked(cfg_.id);
    }
}

void Quorum::record_vote_locked(unsigned peer) {
    votes_.insert(peer);
    if (votes_.size() <= cfg_.voters / 2) return;

    if (phase_ == Phase::PreVote) {
        start_prepare_locked();
    } else if (phase_ == Phase::Prepare) {
        if (source_ != cfg_.id) {
            phase_ = Phase::Fetch;
            incoming_snapshot_.clear();
            next_tick_send_ = 0;
            deadline_ = now_ + 6000;
        } else {
            start_propose_locked();
        }
    } else if (phase_ == Phase::Propose) {
        commit_rev_ = accepted_.revision;
        phase_ = Phase::Serving;
        active_ballot_.store(promise_, std::memory_order_release);
        active_.store(true, std::memory_order_release);
        lease_acks_ = {cfg_.id};
        deadline_ = now_ + kLeaderLeaseDurationMs;
        ++round_;
        next_tick_send_ = now_ + kHeartbeatIntervalMs;
        std::printf("[QUORUM] leader %u ballot %llu revision %llu\n", cfg_.id,
                    static_cast<unsigned long long>(promise_),
                    static_cast<unsigned long long>(accepted_.revision));
        std::fflush(stdout);
        commit_cv_.notify_all();
    }
}

void Quorum::record_revision_ack_locked(unsigned peer, uint64_t rev) {
    lease_acks_.insert(peer);
    if (lease_acks_.size() > cfg_.voters / 2) {
        deadline_ = now_ + kLeaderLeaseDurationMs;
        ++round_;
        lease_acks_ = {cfg_.id};
    }

    // Mark acknowledgement for every pending revision <= rev.
    bool advanced = false;
    for (auto it = delta_acks_.begin(); it != delta_acks_.end();) {
        if (it->first > rev) break;
        it->second.insert(peer);
        if (it->second.size() > cfg_.voters / 2) {
            if (it->first > commit_rev_) {
                commit_rev_ = it->first;
                advanced = true;
            }
            it = delta_acks_.erase(it);
        } else {
            ++it;
        }
    }
    if (advanced) commit_cv_.notify_all();
}

void Quorum::send_delta_chunks_locked(unsigned peer, const DeltaRecord& d, size_t from_offset, size_t max_packets) {
    size_t pos = from_offset <= d.payload.size() ? from_offset : 0;
    const uint8_t flags = d.erase ? 1u : 0u;
    for (size_t pkt = 0; pkt < max_packets; ++pkt) {
        const size_t n = std::min(chunk_bytes_, d.payload.size() - pos);
        std::string msg;
        msg.reserve(34 + n);
        msg.push_back('E');
        msg += put64(d.ballot);
        msg += put64(d.prev_rev);
        msg += put64(d.rev);
        msg.push_back(static_cast<char>(flags));
        msg += put32(static_cast<uint32_t>(d.payload.size()));
        msg += put32(static_cast<uint32_t>(pos));
        msg.append(d.payload, pos, n);
        send_(peer, msg);
        pos += n;
        if (pos >= d.payload.size()) break;
    }
}

void Quorum::send_snapshot_chunks_locked(unsigned peer, size_t from_offset, size_t max_packets) {
    if (snapshot_cache_.empty()) return;
    size_t pos = from_offset <= snapshot_cache_.size() ? from_offset : 0;
    for (size_t pkt = 0; pkt < max_packets; ++pkt) {
        const size_t n = std::min(chunk_bytes_, snapshot_cache_.size() - pos);
        std::string msg;
        msg.reserve(41 + n);
        msg.push_back('A');
        msg += put64(promise_);
        msg += put64(snapshot_version_.revision);
        msg += put64(round_);
        msg += put64(pos);
        msg += put64(snapshot_cache_.size());
        msg.append(snapshot_cache_, pos, n);
        send_(peer, msg);
        pos += n;
        if (pos >= snapshot_cache_.size()) break;
    }
}

void Quorum::send_sync_to_peer_locked(unsigned peer) {
    auto& ps = peers_[peer];
    ps.last_send_ms = now_;

    if (phase_ == Phase::Propose) {
        send_snapshot_chunks_locked(peer, ps.snapshot_offset, 4);
        return;
    }
    if (phase_ != Phase::Serving) return;

    if (ps.acked_rev >= accepted_.revision && !ps.snapshot_mode) {
        send_(peer, "H" + put64(promise_) + put64(accepted_.revision) + put64(round_));
        return;
    }

    // Can we serve the next revision from deltas_?
    if (!ps.snapshot_mode && !deltas_.empty() && ps.acked_rev >= deltas_.front().prev_rev) {
        for (const auto& d : deltas_) {
            if (d.prev_rev == ps.acked_rev) {
                const size_t off = (ps.delta_rev == d.rev) ? ps.delta_offset : 0;
                send_delta_chunks_locked(peer, d, off, 4);
                return;
            }
        }
    }

    // Fallback to full snapshot transfer. Keep snapshot_cache_ pinned while
    // any peer is mid-transfer so concurrent writes do not reset its offset.
    if (!ps.snapshot_mode) {
        bool other_transferring = false;
        for (const auto& [id, other] : peers_) {
            if (id != peer && other.snapshot_mode && other.snapshot_offset > 0 &&
                other.snapshot_offset < snapshot_cache_.size()) {
                other_transferring = true;
                break;
            }
        }
        if (!other_transferring || snapshot_cache_.empty()) {
            snapshot_cache_ = build_snapshot_locked();
            snapshot_version_ = accepted_;
        }
        ps.snapshot_mode = true;
        ps.snapshot_offset = 0;
    }
    send_snapshot_chunks_locked(peer, ps.snapshot_offset, 4);
}

void Quorum::tick(uint64_t now) {
    std::lock_guard<std::mutex> lock(mutex_);
    now_ = now;
    if (!deadline_) reset_election_timeout();

    if (now >= deadline_) {
        if (active_.load(std::memory_order_relaxed)) {
            step_down_locked();
            return;
        }
        start_prevote_locked();
    }

    if (phase_ == Phase::Passive || now < next_tick_send_) return;

    bool has_lagging_peer = (phase_ != Phase::Serving);
    if (phase_ == Phase::Serving) {
        for (unsigned i = 1; i <= cfg_.voters; ++i) {
            if (i != cfg_.id && (peers_[i].acked_rev < accepted_.revision || peers_[i].snapshot_mode)) {
                has_lagging_peer = true;
                break;
            }
        }
    }
    next_tick_send_ = now + (has_lagging_peer ? 75 : kHeartbeatIntervalMs);

    for (unsigned i = 1; i <= cfg_.voters; ++i) {
        if (i == cfg_.id) continue;
        if (phase_ == Phase::PreVote) {
            send_(i, "Q" + put64(pre_ballot_));
        } else if (phase_ == Phase::Prepare) {
            send_(i, "P" + put64(promise_));
        } else if (phase_ == Phase::Fetch) {
            if (i == source_) {
                send_(i, "F" + put64(promise_) + put64(best_live_.ballot) + put64(best_live_.revision) +
                             put64(incoming_snapshot_.size()));
            } else {
                send_(i, "P" + put64(promise_));
            }
        } else if (phase_ == Phase::Propose || phase_ == Phase::Serving) {
            send_sync_to_peer_locked(i);
        }
    }
}

void Quorum::receive(unsigned from, const std::string& s, uint64_t now) {
    if (!from || from > cfg_.voters || from == cfg_.id || s.size() < 9) return;
    std::lock_guard<std::mutex> lock(mutex_);
    now_ = now;
    if (storage_corrupt_) return;

    const char kind = s[0];
    const uint64_t ballot = read64(s, 1);
    highest_seen_ = std::max(highest_seen_, ballot);

    // Pre-Vote request ('Q') and reply ('R') never mutate promised ballots or depose leaders.
    if (kind == 'Q' && s.size() == 9) {
        if ((ballot & 255) != from) return;
        if (active_.load(std::memory_order_relaxed) || now < leader_lease_until_) return;
        if (ballot >= promise_) {
            send_(from, "R" + put64(ballot));
        } else {
            send_(from, "N" + put64(promise_));
        }
        return;
    }
    if (kind == 'R' && s.size() == 9) {
        if (phase_ == Phase::PreVote && ballot == pre_ballot_) {
            record_vote_locked(from);
        }
        return;
    }

    const bool leader_or_cand_req = (kind == 'P' || kind == 'F' || kind == 'A' || kind == 'E' || kind == 'H');
    if (leader_or_cand_req && (ballot & 255) != from) return;

    if (ballot < promise_) {
        if (leader_or_cand_req) send_(from, "N" + put64(promise_));
        return;
    }

    if (ballot > promise_) {
        if (!leader_or_cand_req && kind != 'N') return;
        if (active_.load(std::memory_order_relaxed)) {
            step_down_locked();
        } else {
            phase_ = Phase::Passive;
            incoming_snapshot_.clear();
            receiving_snapshot_ = {};
            rx_delta_buf_.clear();
            rx_delta_total_ = 0;
        }
        promise_ = ballot;
        if (!save_meta(true)) {
            step_down_locked();
            return;
        }
        reset_election_timeout();
    }

    // Active leader messages ('A', 'E', 'H') prove a live elected/proposing leader.
    if (kind == 'A' || kind == 'E' || kind == 'H') {
        leader_lease_until_ = now_ + kFollowerLeaseHoldMs;
        reset_election_timeout();
    }

    if (kind == 'P' && s.size() == 9) {
        reset_election_timeout();
        send_(from, "V" + put64(ballot) + put64(accepted_.ballot) + put64(accepted_.revision) +
                        put64(persisted_ballot_) + put64(durable_rev_) + put64(min_next_rev_));
    } else if (kind == 'V' && phase_ == Phase::Prepare && s.size() == 49) {
        const Version live_v{read64(s, 9), read64(s, 17)};
        const Version dur_v{read64(s, 25), read64(s, 33)};
        const uint64_t peer_min_next = read64(s, 41);
        max_min_next_rev_ = std::max({max_min_next_rev_, peer_min_next, live_v.revision, dur_v.revision});
        if (best_durable_ < dur_v || (best_durable_ == dur_v && best_live_ < live_v)) {
            best_durable_ = dur_v;
            best_live_ = live_v;
            source_ = from;
        }
        record_vote_locked(from);
    } else if (kind == 'F' && s.size() == 33) {
        reset_election_timeout();
        const Version wanted{read64(s, 9), read64(s, 17)};
        const uint64_t pos = read64(s, 25);
        if (accepted_ == wanted) {
            if (snapshot_version_ != accepted_ || snapshot_cache_.empty()) {
                snapshot_cache_ = build_snapshot_locked();
                snapshot_version_ = accepted_;
            }
            if (pos <= snapshot_cache_.size()) {
                size_t cur = static_cast<size_t>(pos);
                for (size_t pkt = 0; pkt < 4; ++pkt) {
                    const size_t n = std::min(chunk_bytes_, snapshot_cache_.size() - cur);
                    send_(from, "D" + put64(ballot) + put64(cur) + put64(snapshot_cache_.size()) +
                                    snapshot_cache_.substr(cur, n));
                    cur += n;
                    if (cur >= snapshot_cache_.size()) break;
                }
            }
        }
    } else if (kind == 'D' && phase_ == Phase::Fetch && from == source_ && s.size() >= 25) {
        const uint64_t pos = read64(s, 9);
        const uint64_t total = read64(s, 17);
        const size_t piece = s.size() - 25;
        if (total < 40 || total > 40 + kMaxDurableBytes + kMaxEphemeralBytes ||
            pos != incoming_snapshot_.size() || pos + piece > total) {
            return;
        }
        incoming_snapshot_.append(s, 25, piece);
        if (piece > 0) deadline_ = now_ + 6000;
        if (incoming_snapshot_.size() == total) {
            if (!parse_and_apply_snapshot_locked(incoming_snapshot_, best_live_, false)) {
                incoming_snapshot_.clear();
                step_down_locked();
                return;
            }
            incoming_snapshot_.clear();
            start_propose_locked();
        } else if (piece > 0 && (incoming_snapshot_.size() / std::max<size_t>(chunk_bytes_, 1)) % 4 == 0) {
            send_(from, "F" + put64(ballot) + put64(best_live_.ballot) + put64(best_live_.revision) +
                            put64(incoming_snapshot_.size()));
        }
    } else if (kind == 'A' && s.size() >= 41) {
        const Version v{ballot, read64(s, 9)};
        const uint64_t r = read64(s, 17);
        const uint64_t pos = read64(s, 25);
        const uint64_t total = read64(s, 33);
        const size_t piece = s.size() - 41;
        if (v < accepted_ || total < 40 || total > 40 + kMaxDurableBytes + kMaxEphemeralBytes ||
            pos > total || piece > total - pos) {
            return;
        }
        if (accepted_ < v) {
            if (receiving_snapshot_ != v) {
                receiving_snapshot_ = v;
                incoming_snapshot_.clear();
            }
            if (pos == incoming_snapshot_.size() && piece > 0) {
                incoming_snapshot_.append(s, 41, piece);
            }
            if (incoming_snapshot_.size() == total) {
                const std::string snap = std::move(incoming_snapshot_);
                incoming_snapshot_.clear();
                receiving_snapshot_ = {};
                if (!parse_and_apply_snapshot_locked(snap, v, true)) {
                    return;
                }
            }
        }
        const uint64_t ack_pos = (v <= accepted_) ? ~uint64_t(0) : incoming_snapshot_.size();
        send_(from, "Y" + put64(ballot) + put64(v.revision) + put64(r) + put64(ack_pos));
    } else if (kind == 'H' && s.size() == 25) {
        const uint64_t leader_rev = read64(s, 9);
        const uint64_t r = read64(s, 17);
        if (accepted_.ballot == ballot && accepted_.revision >= leader_rev) {
            send_(from, "Y" + put64(ballot) + put64(accepted_.revision) + put64(r) + put64(~uint64_t(0)));
        } else {
            const uint64_t have_rev = (accepted_.ballot == ballot) ? accepted_.revision : 0;
            send_(from, "m" + put64(ballot) + put64(have_rev) + put64(r));
        }
    } else if (kind == 'E' && s.size() >= 34) {
        const uint64_t prev_rev = read64(s, 9);
        const uint64_t rev = read64(s, 17);
        const uint8_t flags = static_cast<uint8_t>(s[25]);
        const uint32_t total = read32(s, 26);
        const uint32_t off = read32(s, 30);
        const size_t piece = s.size() - 34;

        if (total < 18 || total > 18 + 1024 + kMaxObjectBytes || off > total || piece > total - off) return;

        // Already applied this delta or a later one in the same ballot.
        if (accepted_.ballot == ballot && accepted_.revision >= rev) {
            send_(from, "e" + put64(ballot) + put64(accepted_.revision) + put32(total));
            return;
        }
        // Missing predecessor revision: ask leader for earlier delta or snapshot (rate-limited).
        if (accepted_.ballot != ballot || accepted_.revision != prev_rev) {
            const uint64_t have_rev = (accepted_.ballot == ballot) ? accepted_.revision : 0;
            if (have_rev != last_missing_rev_ || now_ - last_missing_ms_ >= 50) {
                last_missing_rev_ = have_rev;
                last_missing_ms_ = now_;
                send_(from, "m" + put64(ballot) + put64(have_rev) + put64(round_));
            }
            return;
        }

        if (rx_delta_ballot_ != ballot || rx_delta_rev_ != rev || rx_delta_prev_ != prev_rev ||
            rx_delta_total_ != total) {
            rx_delta_ballot_ = ballot;
            rx_delta_prev_ = prev_rev;
            rx_delta_rev_ = rev;
            rx_delta_erase_ = (flags & 1u) != 0;
            rx_delta_total_ = total;
            rx_delta_buf_.clear();
            rx_delta_ooo_.clear();
        }
        const bool was_in_order = (off == rx_delta_buf_.size());
        if (was_in_order && piece > 0) {
            rx_delta_buf_.append(s, 34, piece);
            while (rx_delta_buf_.size() < total) {
                auto oit = rx_delta_ooo_.find(static_cast<uint32_t>(rx_delta_buf_.size()));
                if (oit == rx_delta_ooo_.end()) break;
                if (rx_delta_buf_.size() + oit->second.size() <= total) {
                    rx_delta_buf_ += oit->second;
                }
                rx_delta_ooo_.erase(oit);
            }
        } else if (off > rx_delta_buf_.size() && piece > 0 && rx_delta_ooo_.size() < 8 && !rx_delta_ooo_.count(off)) {
            rx_delta_ooo_.emplace(off, s.substr(34, piece));
        }
        if (rx_delta_buf_.size() < total) {
            if ((was_in_order && (rx_delta_buf_.size() / std::max<size_t>(chunk_bytes_, 1)) % 4 == 0) ||
                (!was_in_order && rx_delta_ooo_.empty())) {
                send_(from, "p" + put64(ballot) + put64(rev) + put32(static_cast<uint32_t>(rx_delta_buf_.size())));
            }
            return;
        }
        rx_delta_ooo_.clear();

        // Complete delta buffer assembled: verify 16-byte SHA-256 tag before applying.
        const size_t body_end = total - 16;
        const uint16_t klen = read16(rx_delta_buf_, 0);
        if (2 + static_cast<size_t>(klen) > body_end) {
            rx_delta_buf_.clear();
            return;
        }
        const std::string key = rx_delta_buf_.substr(2, klen);
        const std::string val = rx_delta_buf_.substr(2 + klen, body_end - 2 - klen);
        std::string check_in = put64(prev_rev) + put64(rev) + std::string(1, static_cast<char>(flags & 1u)) + key + val;
        if (sha256_str(check_in).substr(0, 16) != rx_delta_buf_.substr(body_end, 16)) {
            rx_delta_buf_.clear();
            return;
        }
        rx_delta_buf_.clear();
        if (rx_delta_erase_ && !val.empty()) return;

        if (!apply_mutation_locked({ballot, rev}, key, rx_delta_erase_ ? nullptr : &val, true)) {
            return;
        }
        send_(from, "e" + put64(ballot) + put64(rev) + put32(total));
    } else if (kind == 'Y' && (phase_ == Phase::Propose || phase_ == Phase::Serving) && s.size() == 33) {
        const uint64_t rev = read64(s, 9);
        const uint64_t r = read64(s, 17);
        const uint64_t pos = read64(s, 25);
        auto& ps = peers_[from];

        if (pos == ~uint64_t(0) || (rev == snapshot_version_.revision && pos == snapshot_cache_.size())) {
            const bool progressed = ps.snapshot_mode || (rev > ps.acked_rev);
            ps.snapshot_mode = false;
            ps.snapshot_offset = 0;
            ps.acked_rev = std::max(ps.acked_rev, rev);
            if (phase_ == Phase::Propose && rev == accepted_.revision) {
                record_vote_locked(from);
            } else if (phase_ == Phase::Serving) {
                record_revision_ack_locked(from, ps.acked_rev);
                if (progressed && ps.acked_rev < accepted_.revision) send_sync_to_peer_locked(from);
            }
        } else if (rev == snapshot_version_.revision && pos <= snapshot_cache_.size()) {
            const bool progressed = !ps.snapshot_mode || (pos > ps.snapshot_offset);
            if (phase_ == Phase::Propose && pos > ps.snapshot_offset) deadline_ = now_ + 6000;
            if (phase_ == Phase::Serving && r == round_) {
                lease_acks_.insert(from);
                if (lease_acks_.size() > cfg_.voters / 2) {
                    deadline_ = now_ + kLeaderLeaseDurationMs;
                    ++round_;
                    lease_acks_ = {cfg_.id};
                }
            }
            ps.snapshot_mode = true;
            ps.snapshot_offset = static_cast<size_t>(pos);
            if (progressed) {
                ps.last_send_ms = now_;
                send_snapshot_chunks_locked(from, ps.snapshot_offset, 4);
            }
        }
    } else if (kind == 'e' && phase_ == Phase::Serving && s.size() == 21) {
        const uint64_t rev = read64(s, 9);
        if (rev > accepted_.revision) return;
        auto& ps = peers_[from];
        const bool progressed = (rev > ps.acked_rev);
        ps.snapshot_mode = false;
        ps.delta_rev = 0;
        ps.delta_offset = 0;
        ps.acked_rev = std::max(ps.acked_rev, rev);
        record_revision_ack_locked(from, ps.acked_rev);
        if (progressed && ps.acked_rev < accepted_.revision) send_sync_to_peer_locked(from);
    } else if (kind == 'p' && phase_ == Phase::Serving && s.size() == 21) {
        const uint64_t rev = read64(s, 9);
        const uint32_t off = read32(s, 17);
        auto& ps = peers_[from];
        if (ps.delta_rev == rev && off <= ps.delta_offset) return;
        ps.delta_rev = rev;
        ps.delta_offset = off;
        ps.last_send_ms = now_;
        for (const auto& d : deltas_) {
            if (d.rev == rev && off < d.payload.size()) {
                send_delta_chunks_locked(from, d, off, 4);
                break;
            }
        }
    } else if (kind == 'm' && phase_ == Phase::Serving && s.size() == 25) {
        const uint64_t have_rev = read64(s, 9);
        const uint64_t r = read64(s, 17);
        if (r == round_) {
            lease_acks_.insert(from);
            if (lease_acks_.size() > cfg_.voters / 2) {
                deadline_ = now_ + kLeaderLeaseDurationMs;
                ++round_;
                lease_acks_ = {cfg_.id};
            }
        }
        auto& ps = peers_[from];
        const uint64_t clamped = std::min(have_rev, accepted_.revision);
        if (ps.acked_rev == clamped && now_ - ps.last_send_ms < 40) return;
        ps.acked_rev = clamped;
        ps.snapshot_mode = false;
        ps.delta_rev = 0;
        ps.delta_offset = 0;
        send_sync_to_peer_locked(from);
    }
}

bool Quorum::write(uint64_t rev, const std::string& key, const std::string* value) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (!active_.load(std::memory_order_acquire) || phase_ != Phase::Serving ||
        rev != accepted_.revision + 1 || storage_corrupt_) {
        return false;
    }

    const uint64_t prev_rev = accepted_.revision;
    const uint64_t cur_ballot = promise_;
    if (!apply_mutation_locked({cur_ballot, rev}, key, value, true)) {
        return false;
    }

    if (cfg_.voters <= 1) {
        commit_rev_ = rev;
        return true;
    }

    // Build delta wire record with 16-byte SHA-256 integrity tag.
    DeltaRecord d;
    d.ballot = cur_ballot;
    d.prev_rev = prev_rev;
    d.rev = rev;
    d.erase = (value == nullptr);
    d.key = key;
    if (value) d.value = *value;

    const std::string tag_in =
        put64(d.prev_rev) + put64(d.rev) + std::string(1, static_cast<char>(d.erase ? 1 : 0)) + d.key + d.value;
    const std::string tag16 = sha256_str(tag_in).substr(0, 16);
    d.payload.reserve(2 + d.key.size() + d.value.size() + 16);
    d.payload += put16(static_cast<uint16_t>(d.key.size()));
    d.payload += d.key;
    d.payload += d.value;
    d.payload += tag16;

    delta_bytes_ += d.payload.size();
    deltas_.push_back(std::move(d));
    while (deltas_.size() > 1 &&
           (deltas_.size() > kMaxDeltaHistory || delta_bytes_ > kMaxDeltaHistoryBytes)) {
        delta_bytes_ -= std::min(delta_bytes_, deltas_.front().payload.size());
        deltas_.pop_front();
    }

    delta_acks_[rev] = {cfg_.id};
    for (unsigned i = 1; i <= cfg_.voters; ++i) {
        if (i != cfg_.id) send_sync_to_peer_locked(i);
    }

    const auto wait_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(6000);
    while (active_.load(std::memory_order_acquire) && phase_ == Phase::Serving &&
           promise_ == cur_ballot && commit_rev_ < rev) {
        if (commit_cv_.wait_until(lock, wait_deadline) == std::cv_status::timeout) {
            break;
        }
    }
    return active_.load(std::memory_order_acquire) && phase_ == Phase::Serving &&
           promise_ == cur_ballot && commit_rev_ >= rev;
}

void Quorum::attach(storage::StoreOptions& o) {
    std::lock_guard<std::mutex> lock(mutex_);
    o.enable_flash_persistence = false;
    o.initial_revision = accepted_.revision;
    o.restore = [this](const auto& add) {
        std::lock_guard<std::mutex> restore_lock(mutex_);
        for (const auto& [k, e] : objects_) {
            add(k, e.value, e.revision);
        }
    };
    o.replicate = [this](uint64_t rev, const std::string& key, const std::string* v) {
        return write(rev, key, v);
    };
}

} // namespace kube32::cluster

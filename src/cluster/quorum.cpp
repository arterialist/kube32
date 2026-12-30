#include "cluster/quorum.hpp"
#include "osal/sha256.hpp"
#include "osal/thread.hpp"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <cerrno>
namespace kube32::cluster {
namespace {
// The snapshot must fit alongside the previous version and the log's
// reclaim reserve. Keep the same bound on mixed host and board clusters.
constexpr size_t limit = 48 * 1024, chunk = 152;
std::string number(uint64_t v) {
    std::string s(8, 0);
    for (unsigned i = 0; i < 8; i++)
        s[i] = char(v >> (i * 8));
    return s;
}
uint64_t read64(const std::string &s, size_t p) {
    uint64_t v = 0;
    for (unsigned i = 0; i < 8; i++)
        v |= uint64_t(uint8_t(s[p + i])) << (8 * i);
    return v;
}
std::string digest(const std::string &s) {
    auto d = osal::Sha256::of(s.data(), s.size());
    return std::string(reinterpret_cast<const char *>(d.data()), d.size());
}
} // namespace
Quorum::Quorum(Config cfg, Send send, std::function<void()> fence)
    : cfg_(std::move(cfg)), send_(std::move(send)), fence_(std::move(fence)) {}
bool Quorum::save() {
    std::string data = number(cfg_.id) + number(cfg_.voters) + digest(cfg_.endpoints + cfg_.voter_key) +
                       number(promise_) + number(accepted_.ballot) + number(accepted_.revision) + image_;
    data += digest(data);
    return log_->append_put("vote", data, ++generation_, 0) && log_->sync();
}
bool Quorum::load() {
    // Use the existing torn-record recovery on FAT as well as POSIX. The
    // normal standalone journal stays separate and is never overwritten.
    auto path = cfg_.directory + "/k32.vote";
    struct stat st{};
    bool exists = stat(path.c_str(), &st) == 0;
    constexpr size_t size = 256 * 1024;
    if ((exists && st.st_size != size) || (!exists && errno != ENOENT))
        return false;
    region_ = storage::create_file_flash_region(path, size);
    if (!region_)
        return false;
    log_ = std::make_unique<storage::FlashLog>(*region_, limit + 256);
    std::string s;
    if (!log_->recover(
            [&](storage::FlashLog::RecordType type, const std::string &k, std::string &v, uint64_t) {
                if (type == storage::FlashLog::RecordType::Put && k == "vote")
                    s = std::move(v);
            },
            generation_))
        return false;
    if (!exists)
        return save();
    if (s.size() < 104 || s.size() > 104 + limit ||
        digest(s.substr(0, s.size() - 32)) != s.substr(s.size() - 32) || read64(s, 0) != cfg_.id ||
        read64(s, 8) != cfg_.voters || s.substr(16, 32) != digest(cfg_.endpoints + cfg_.voter_key))
        return false;
    promise_ = read64(s, 48);
    accepted_ = {read64(s, 56), read64(s, 64)};
    image_ = s.substr(72, s.size() - 104);
    return accepted_.ballot <= promise_ && decode();
}
bool Quorum::decode() {
    objects_.clear();
    size_t p = 0;
    while (p < image_.size()) {
        if (image_.size() - p < 24)
            return false;
        auto rev = read64(image_, p), k = read64(image_, p + 8), n = read64(image_, p + 16);
        p += 24;
        if (!k || k > image_.size() - p || n > image_.size() - p - k || rev > accepted_.revision)
            return false;
        if (!objects_.emplace(image_.substr(p, k), std::make_pair(rev, image_.substr(p + k, n))).second)
            return false;
        p += k + n;
    }
    return true;
}
void Quorum::reset_timeout() {
    deadline_ = now_ + 1800 + ((cfg_.id * 431 + promise_ * 73 + now_ % 197) % 1200);
}
void Quorum::campaign() {
    phase_ = Prepare;
    promise_ = ((promise_ >> 8) + 1) * 256 + cfg_.id;
    if (!save()) {
        fence_();
        return;
    }
    best_ = accepted_;
    source_ = cfg_.id;
    incoming_.clear();
    votes_ = {cfg_.id};
    next_ = 0;
    reset_timeout();
}
void Quorum::propose() {
    phase_ = Propose;
    accepted_.ballot = promise_;
    if (!save()) {
        fence_();
        return;
    }
    votes_ = {cfg_.id};
    offsets_.clear();
    next_ = 0;
    deadline_ = now_ + 5000;
}
void Quorum::confirm(unsigned peer) {
    votes_.insert(peer);
    if (votes_.size() <= cfg_.voters / 2)
        return;
    if (phase_ == Prepare) {
        if (source_ != cfg_.id) {
            phase_ = Fetch;
            incoming_.clear();
            next_ = 0;
        } else
            propose();
    } else if (phase_ == Propose || phase_ == Serving) {
        if (!active_) {
            if (!decode()) {
                fence_();
                return;
            }
            printf("[QUORUM] leader %u ballot %llu revision %llu\n", cfg_.id, (unsigned long long)promise_,
                   (unsigned long long)accepted_.revision);
            fflush(stdout);
            active_ = true;
        }
        phase_ = Serving;
        deadline_ = now_ + 1600;
        ++round_;
        votes_ = {cfg_.id};
        next_ = now_ + 300;
    }
}
void Quorum::transmit(unsigned peer) {
    auto pos = offsets_[peer];
    if (pos > image_.size())
        pos = 0;
    send_(peer, "A" + number(promise_) + number(accepted_.revision) + number(round_) + number(pos) +
                    number(image_.size()) + image_.substr(pos, chunk));
}
void Quorum::tick(uint64_t now) {
    std::lock_guard<std::mutex> lock(mutex_);
    now_ = now;
    if (!deadline_)
        reset_timeout();
    if (now >= deadline_) {
        if (active_) {
            active_ = false;
            fence_();
            return;
        }
        campaign();
    }
    if (now < next_)
        return;
    next_ = now + 100;
    for (unsigned i = 1; i <= cfg_.voters; i++) {
        if (i == cfg_.id || phase_ == Passive)
            continue;
        if (phase_ == Prepare)
            send_(i, "P" + number(promise_));
        else if (phase_ == Fetch) {
            if (i == source_)
                send_(i, "F" + number(promise_) + number(best_.ballot) + number(best_.revision) +
                             number(incoming_.size()));
            else
                send_(i, "P" + number(promise_));
        } else
            transmit(i);
    }
}
void Quorum::receive(unsigned from, const std::string &s, uint64_t now) {
    if (!from || from > cfg_.voters || from == cfg_.id || s.size() < 9)
        return;
    std::lock_guard<std::mutex> lock(mutex_);
    now_ = now;
    char kind = s[0];
    auto ballot = read64(s, 1);
    bool request = kind == 'P' || kind == 'F' || kind == 'A';
    if (request && (ballot & 255) != from)
        return;
    if (ballot < promise_) {
        if (request)
            send_(from, "N" + number(promise_));
        return;
    }
    if (ballot > promise_) {
        if (!request && kind != 'N')
            return;
        if (active_) {
            active_ = false;
            fence_();
            return;
        }
        promise_ = ballot;
        phase_ = Passive;
        incoming_.clear();
        receiving_ = {};
        if (!save()) {
            fence_();
            return;
        }
        reset_timeout();
    }
    if (kind == 'P') {
        reset_timeout();
        send_(from, "V" + number(ballot) + number(accepted_.ballot) + number(accepted_.revision));
    } else if (kind == 'V' && phase_ == Prepare && s.size() == 25) {
        Version v{read64(s, 9), read64(s, 17)};
        if (best_ < v) {
            best_ = v;
            source_ = from;
        }
        confirm(from);
    } else if (kind == 'F' && s.size() == 33) {
        reset_timeout();
        auto p = read64(s, 25);
        if (accepted_ == Version{read64(s, 9), read64(s, 17)} && p <= image_.size())
            send_(from, "D" + number(ballot) + number(p) + number(image_.size()) + image_.substr(p, chunk));
    } else if (kind == 'D' && phase_ == Fetch && from == source_ && s.size() >= 25) {
        auto p = read64(s, 9), n = read64(s, 17);
        if (n > limit || p != incoming_.size() || p + s.size() - 25 > n)
            return;
        incoming_.append(s, 25);
        reset_timeout();
        if (incoming_.size() == n) {
            image_ = std::move(incoming_);
            accepted_ = best_;
            propose();
        } else
            send_(from, "F" + number(ballot) + number(best_.ballot) + number(best_.revision) +
                            number(incoming_.size()));
    } else if (kind == 'A' && s.size() >= 41) {
        Version v{ballot, read64(s, 9)};
        auto r = read64(s, 17), p = read64(s, 25), n = read64(s, 33);
        if (v < accepted_ || n > limit || p > n || s.size() - 41 > n - p)
            return;
        reset_timeout();
        if (!(accepted_ == v)) {
            if (receiving_ < v) {
                receiving_ = v;
                incoming_.clear();
            }
            if (!(receiving_ == v))
                return;
            if (p == incoming_.size())
                incoming_.append(s, 41);
            if (incoming_.size() == n) {
                image_ = std::move(incoming_);
                incoming_.clear();
                accepted_ = v;
                if (!save()) {
                    fence_();
                    return;
                }
            }
        }
        send_(from, "Y" + number(ballot) + number(v.revision) + number(r) +
                        number(accepted_ == v ? n : incoming_.size()));
    } else if (kind == 'Y' && (phase_ == Propose || phase_ == Serving) && s.size() == 33 &&
               read64(s, 9) == accepted_.revision && read64(s, 17) == round_) {
        size_t pos = read64(s, 25);
        if (pos > image_.size())
            return;
        // A slow link may take several seconds to transfer a full image.
        // Only forward progress extends the deadline, never duplicate ACKs.
        if (phase_ == Propose && pos > offsets_[from])
            deadline_ = now_ + 5000;
        offsets_[from] = pos;
        if (pos == image_.size())
            confirm(from);
        else
            transmit(from);
    }
}
bool Quorum::write(uint64_t rev, const std::string &key, const std::string *value) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (!active_ || phase_ != Serving || rev != accepted_.revision + 1)
        return false;
    size_t bytes = image_.size();
    auto it = objects_.find(key);
    if (it != objects_.end())
        bytes -= 24 + key.size() + it->second.second.size();
    if (value)
        bytes += 24 + key.size() + value->size();
    if (bytes > limit)
        return false;
    std::string encoded;
    encoded.reserve(bytes);
    auto add = [&](uint64_t v, const std::string &k, const std::string &data) {
        encoded += number(v);
        encoded += number(k.size());
        encoded += number(data.size());
        encoded += k;
        encoded += data;
    };
    for (auto &item : objects_)
        if (item.first != key)
            add(item.second.first, item.first, item.second.second);
    if (value) {
        add(rev, key, *value);
        objects_[key] = {rev, *value};
    } else
        objects_.erase(key);
    image_ = std::move(encoded);
    accepted_.revision = rev;
    propose();
    while (active_ && phase_ == Propose) {
        lock.unlock();
        osal::Thread::sleep_ms(10);
        lock.lock();
    }
    return active_ && phase_ == Serving;
}
void Quorum::attach(storage::StoreOptions &o) {
    std::lock_guard<std::mutex> lock(mutex_);
    o.enable_flash_persistence = false;
    o.initial_revision = accepted_.revision;
    o.restore = [this](const auto &add) {
        for (auto &item : objects_)
            add(item.first, item.second.second, item.second.first);
    };
    o.replicate = [this](uint64_t rev, const std::string &key, const std::string *v) {
        return write(rev, key, v);
    };
}
} // namespace kube32::cluster

#include "runtime/pod_log.hpp"
#include "hal/node_storage.hpp"
#include "models/kube_models.hpp"
#include "osal/condition_variable.hpp"
#include "osal/system.hpp"
#include "osal/thread.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace kube32::runtime {

void PodLogRing::append(std::string_view text, uint64_t unix_ms, uint64_t uptime_ms, uint64_t seq) {
    size_t need = text.size() + kRecordOverhead;
    if (need > capacity_) {
        // Keep the tail of an oversized line; the ring must still hold it
        size_t keep = capacity_ > kRecordOverhead ? capacity_ - kRecordOverhead : 0;
        text = text.substr(text.size() - keep);
        need = text.size() + kRecordOverhead;
    }
    while (!records_.empty() && used_ + need > capacity_) {
        used_ -= records_.front().text.size() + kRecordOverhead;
        records_.pop_front();
        ++dropped_;
    }
    PodLogRecord rec;
    rec.seq = (seq != 0) ? seq : next_seq_;
    if (rec.seq >= next_seq_) next_seq_ = rec.seq + 1;
    rec.unix_ms = unix_ms;
    rec.uptime_ms = uptime_ms;
    rec.text.assign(text.data(), text.size());
    used_ += need;
    records_.push_back(std::move(rec));
}

void PodLogRing::read_after(uint64_t after_seq, std::vector<PodLogRecord>& out, size_t max_records) const {
    for (const auto& r : records_) {
        if (r.seq <= after_seq) continue;
        out.push_back(r);
        if (max_records != 0 && out.size() >= max_records) break;
    }
}

void PodLogRing::tail(size_t count, std::vector<PodLogRecord>& out) const {
    size_t start = (count == 0 || count >= records_.size()) ? 0 : records_.size() - count;
    for (size_t i = start; i < records_.size(); ++i) out.push_back(records_[i]);
}

std::string pod_log_storage_root() {
#if defined(KUBE32_TARGET_ESP32)
    // Streaming pod logs to internal SPI NOR flash triggers cache-off flash
    // erases that freeze both CPU cores for tens of milliseconds and wear out
    // on-chip flash. Persist logs automatically only when an SD card is
    // mounted; the in-memory rings still serve current and previous logs.
    if (hal::node_storage_medium() != hal::StorageMedium::SdCard) return std::string();
    return hal::node_storage_root();
#else
    return hal::node_storage_root();
#endif
}

// ---------------------------------------------------------------------------
// Disk writer: one thread does every file operation, in the order requested
// ---------------------------------------------------------------------------
class PodLogDisk {
public:
    PodLogDisk(std::function<std::string()> root, size_t limit, std::function<void()> collect)
        : root_(std::move(root)), limit_(limit < 1024 ? 1024 : limit), collect_(std::move(collect)) {}
    // The writer thread is detached and uses this object: finish the queued
    // operations and wait for it to exit before the members go away
    ~PodLogDisk() {
        osal::UniqueLock<osal::Mutex> lock(mutex_);
        stopping_ = true;
        cv_.notify_all();
        cv_.wait(lock, [this]() { return !running_; });
    }

    void append(const std::string& dir, const std::string& file, const std::string& uid, uint64_t epoch,
                uint32_t instance, std::string text) {
        push(Op{Op::Append, dir, file, std::move(text), nullptr, uid, epoch, instance});
    }
    void remove_dir(const std::string& dir, const std::string& uid) {
        push(Op{Op::RemoveDir, dir, {}, {}, nullptr, uid});
    }
    // Starts the writer when it is not running (it collects buffered lines)
    void kick() { push_locked_start(); }
    // The node has a storage root right now
    bool available() {
        try {
            return root_ && !root_().empty();
        } catch (const std::exception&) {
            osal::LockGuard guard(mutex_);
            ++stats_.errors;
            return false;
        }
    }

    PodLogDiskStats stats() {
        osal::LockGuard guard(mutex_);
        auto result = stats_;
        result.queued_operations = ops_.size();
        result.running = running_;
        return result;
    }

    // Reads `dir/file` on the writer thread. False when it does not exist.
    bool read(const std::string& dir, const std::string& file, const std::string& uid, size_t tail, std::string& out) {
        // The writer holds the slot too: a read that gives up returns while
        // the operation may still be queued or running
        auto slot = std::make_shared<ReadSlot>();
        slot->tail = tail;
        if (!push(Op{Op::Read, dir, file, {}, slot, uid})) return false;
        osal::UniqueLock<osal::Mutex> lock(mutex_);
        cv_.wait_for(lock, 5000, [&slot]() { return slot->done; });
        if (!slot->done) { slot->abandoned = true; ++stats_.errors; return false; }
        out = std::move(slot->data);
        return slot->ok;
    }

    // Waits until every queued operation is done
    void sync() {
        osal::UniqueLock<osal::Mutex> lock(mutex_);
        cv_.wait_for(lock, 10000, [this]() { return ops_.empty() && !busy_; });
    }

private:
    struct ReadSlot {
        bool done{false};
        bool ok{false};
        bool abandoned{false};
        size_t tail{0};
        std::string data;
    };
    struct Op {
        enum Kind { Append, RemoveDir, Read } kind;
        std::string dir;
        std::string file;
        std::string text;
        std::shared_ptr<ReadSlot> slot;
        std::string uid;
        uint64_t epoch{0};
        uint32_t instance{0};
    };

    // A slow card must not turn a stream of log lines into an unbounded
    // allocation. Keep the newest batches, preserve reads and removals in
    // order, and never evict data just to satisfy another log reader.
    static constexpr size_t kQueueBytes = 32 * 1024;
    static constexpr size_t kQueueOps = 24;

    static bool valid_component(const std::string& s) {
        return !s.empty() && s.size() <= 255 && s != "." && s != ".." &&
               s.find_first_of("/\\:\0", 0, 4) == std::string::npos;
    }

    bool push(Op op) {
        {
            osal::LockGuard guard(mutex_);
            const size_t bytes = op.text.size();
            if (!valid_component(op.dir) || (op.kind != Op::RemoveDir && !valid_component(op.file)) ||
                op.uid.size() > 128 || op.uid.find('\n') != std::string::npos) {
                stats_.dropped_bytes += bytes;
                ++stats_.errors;
                return false;
            }
            if (stopping_ || bytes > kQueueBytes) {
                stats_.dropped_bytes += bytes;
                return false;
            }
            while (ops_.size() >= kQueueOps || stats_.queued_bytes + bytes > kQueueBytes) {
                auto oldest = std::find_if(ops_.begin(), ops_.end(), [](const Op& next) { return next.kind == Op::Append; });
                if (op.kind == Op::Read || oldest == ops_.end()) {
                    stats_.dropped_bytes += bytes;
                    if (!bytes) ++stats_.errors;
                    return false;
                }
                stats_.dropped_bytes += oldest->text.size();
                stats_.queued_bytes -= oldest->text.size();
                ops_.erase(oldest);
            }
            try {
                ops_.push_back(std::move(op));
                stats_.queued_bytes += bytes;
            } catch (const std::bad_alloc&) {
                stats_.dropped_bytes += bytes;
                ++stats_.errors;
                return false;
            }
        }
        push_locked_start();
        cv_.notify_all();
        return true;
    }

    void push_locked_start() {
        bool start = false;
        {
            osal::LockGuard guard(mutex_);
            last_kick_ = osal::System::get_uptime_ms();
            if (!running_ && !stopping_) { running_ = true; start = true; }
        }
        if (!start) return;
        osal::Thread::Config cfg;
        cfg.name = "k32_logdisk";
#if defined(ESP_PLATFORM)
        cfg.stack_size = 6144;
        cfg.stack_in_psram = false;   // flash access disables the cache: internal RAM only
#else
        cfg.stack_size = 65536;
#endif
        cfg.priority = 3;
        if (!osal::Thread::create([](void* self) { static_cast<PodLogDisk*>(self)->run(); }, this, cfg)) {
            osal::LockGuard guard(mutex_);
            running_ = false;
            for (auto& op : ops_) if (op.slot) op.slot->done = true;
            ++stats_.errors;
            stats_.dropped_bytes += stats_.queued_bytes;
            stats_.queued_bytes = 0;
            ops_.clear();
            cv_.notify_all();
        }
    }

    void run() {
        uint64_t collected = osal::System::get_uptime_ms();
        for (;;) {
            Op op;
            {
                osal::UniqueLock<osal::Mutex> lock(mutex_);
                cv_.wait_for(lock, 2000, [this]() { return !ops_.empty() || stopping_; });
                if (!stopping_ && osal::System::get_uptime_ms() - collected >= 2000) {
                    collected = osal::System::get_uptime_ms();
                    lock.unlock();
                    // Lines of quiet pods reach the disk after 10 s
                    try {
                        collect_();
                    } catch (const std::exception&) {
                        // out of memory: the lines stay buffered for the next pass
                    }
                    lock.lock();
                }
                if (ops_.empty()) {
                    if (stopping_ || osal::System::get_uptime_ms() - last_kick_ > 30000) {
                        running_ = false;
                        cv_.notify_all();
                        return;
                    }
                    continue;
                }
                op = std::move(ops_.front());
                ops_.pop_front();
                stats_.queued_bytes -= op.text.size();
                if (op.kind == Op::Append) {
                    while (!ops_.empty() && ops_.front().kind == Op::Append &&
                           ops_.front().dir == op.dir && ops_.front().file == op.file &&
                           ops_.front().uid == op.uid && ops_.front().epoch == op.epoch && ops_.front().instance == op.instance &&
                           op.text.size() + ops_.front().text.size() <= limit_) {
                        try {
                            op.text += ops_.front().text;
                        } catch (const std::bad_alloc&) {
                            break;  // leave this batch for the next write
                        }
                        stats_.queued_bytes -= ops_.front().text.size();
                        ops_.pop_front();
                    }
                }
                busy_ = true;
            }
            Result result = Result::Error;
            hal::node_storage_call([&]() {
                try {
                    result = execute(op);
                } catch (const std::exception&) {
                    // Allocation or storage failure: finish any pending read.
                }
            });
            {
                osal::LockGuard guard(mutex_);
                if (result == Result::Error) {
                    ++stats_.errors;
                    stats_.dropped_bytes += op.text.size();
                }
                if (op.slot && !op.slot->abandoned) {
                    op.slot->ok = result == Result::Ok;
                    op.slot->done = true;
                }
                busy_ = false;
            }
            cv_.notify_all();
            osal::System::feed_watchdog();
        }
    }

    static bool make_dirs(const std::string& root, const std::string& dir) {
        std::string path = root + "/kube32";
        ::mkdir(path.c_str(), 0755);
        path += "/logs";
        ::mkdir(path.c_str(), 0755);
        path += "/" + dir;
        ::mkdir(path.c_str(), 0755);
        struct stat st;
        return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
    }

    enum class Result { Ok, Missing, Error };

    static bool write_all(int fd, std::string_view bytes) {
        bool ok = true;
        while (!bytes.empty()) {
            ssize_t n = ::write(fd, bytes.data(), bytes.size());
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { ok = false; break; }
            bytes.remove_prefix(static_cast<size_t>(n));
        }
        return ::close(fd) == 0 && ok;
    }

    static bool read_at(int fd, off_t offset, char* dest, size_t length) {
        if (::lseek(fd, offset, SEEK_SET) != offset) return false;
        while (length) {
            ssize_t n = ::read(fd, dest, length);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            dest += n;
            length -= static_cast<size_t>(n);
        }
        return true;
    }

    // Seek backwards in sectors for --tail. A one-line request on a full
    // card log should need only the last sector and one record in RAM.
    Result read_log(const std::string& path, ReadSlot& slot) const {
        struct stat st;
        if (::stat(path.c_str(), &st) != 0) return errno == ENOENT ? Result::Missing : Result::Error;
        if (st.st_size < 0 || !S_ISREG(st.st_mode)) return Result::Error;
        struct Reader {
            int fd;
            ~Reader() { if (fd >= 0) ::close(fd); }
        } reader{::open(path.c_str(), O_RDONLY)};
        if (reader.fd < 0) return Result::Error;
        // The last append might have been interrupted before trimming.
        auto length = static_cast<size_t>(std::min<uint64_t>(st.st_size, 2 * limit_));
        if (slot.tail && slot.tail < length) {
            char buf[512];
            size_t remaining = slot.tail;
            bool text = false;
            for (size_t scanned = 0; remaining && scanned < length;) {
                size_t n = std::min(length - scanned, sizeof(buf));
                if (!read_at(reader.fd, st.st_size - static_cast<off_t>(scanned + n), buf, n)) return Result::Error;
                for (size_t i = n; i > 0; --i) {
                    if (buf[i - 1] != '\n') text = true;
                    else {
                        if (text && !--remaining) {
                            length = scanned + n - i;
                            break;
                        }
                        text = false;
                    }
                }
                scanned += n;
            }
        }
        slot.data.resize(length);
        return read_at(reader.fd, st.st_size - static_cast<off_t>(length), slot.data.data(), length) ? Result::Ok : Result::Error;
    }

    static bool remove_file(const std::string& path) {
        return ::unlink(path.c_str()) == 0 || errno == ENOENT;
    }

    // Keep the newest half of a file over the limit, from a line start.
    bool trim(const std::string& path) {
        struct stat st;
        if (::stat(path.c_str(), &st) != 0 || st.st_size < 0) return false;
        if (static_cast<uint64_t>(st.st_size) <= limit_) return true;
        const size_t keep = limit_ / 2;
        std::string tail(keep + 1, '\0');
        int fd = ::open(path.c_str(), O_RDONLY);
        if (fd < 0) return false;
        bool ok = read_at(fd, st.st_size - static_cast<off_t>(tail.size()), tail.data(), tail.size());
        ::close(fd);
        if (!ok) return false;
        size_t nl = tail.find('\n');
        // For an oversized final line keep its suffix rather than an empty file.
        tail.erase(0, nl < tail.size() - 1 ? nl + 1 : 1);
        const std::string tmp = path + ".tmp";
        fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) return false;
        if (write_all(fd, tail)) {
            if (::rename(tmp.c_str(), path.c_str()) == 0) return true;
            // FAT does not always support replacing an existing file.
            if (errno == EEXIST && remove_file(path) && ::rename(tmp.c_str(), path.c_str()) == 0) return true;
        }
        ::unlink(tmp.c_str());
        return false;
    }

    static bool remove_directory(const std::string& dir) {
        std::unique_ptr<DIR, decltype(&::closedir)> d(::opendir(dir.c_str()), ::closedir);
        if (!d) return errno == ENOENT;
        while (struct dirent* de = ::readdir(d.get())) {
            std::string_view name = de->d_name;
            if (name != "." && name != ".." && !remove_file(dir + "/" + de->d_name)) return false;
        }
        d.reset();
        return ::rmdir(dir.c_str()) == 0 || errno == ENOENT;
    }

    // The ring is only a cache. The card might have been absent when the
    // resource was deleted or the API server might have just restarted.
    // Check the on-disk owner before reading, rotating or removing files.
    Result prepare(const Op& op, const std::string& root, const std::string& dir, const std::string& path) {
        const std::string marker = dir + "/pod.uid";
        char buf[176];
        std::string_view saved;
        struct stat st;
        if (::stat(marker.c_str(), &st) == 0) {
            if (st.st_size > 0 && static_cast<uint64_t>(st.st_size) <= sizeof(buf)) {
                int fd = ::open(marker.c_str(), O_RDONLY);
                if (fd < 0) return Result::Error;
                const auto size = static_cast<size_t>(st.st_size);
                bool ok = read_at(fd, 0, buf, size);
                ::close(fd);
                if (!ok) return Result::Error;
                saved = std::string_view(buf, size);
            }
        } else if (errno != ENOENT) return Result::Error;

        const size_t newline = saved.find('\n');
        const bool same = newline != std::string_view::npos && saved.substr(0, newline) == op.uid;
        if (op.kind != Op::Append)
            return same || op.uid.empty() ? Result::Ok : Result::Missing;

        const auto identity = op.uid + "\n" + std::to_string(op.epoch) + ":" + std::to_string(op.instance);
        if (saved == identity) return Result::Ok;
        // Late lines for the previous run cannot establish a new owner.
        if (op.file.size() >= 2 && op.file.compare(op.file.size() - 2, 2, ".1") == 0) return Result::Error;
        if (!same) {
            if (!remove_directory(dir) || !make_dirs(root, op.dir)) return Result::Error;
        } else {
            const std::string prev = path + ".1";
            if (!remove_file(prev)) return Result::Error;
            if (::rename(path.c_str(), prev.c_str()) != 0 && errno != ENOENT) return Result::Error;
        }
        int fd = ::open(marker.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        return fd >= 0 && write_all(fd, identity) ? Result::Ok : Result::Error;
    }

    Result execute(Op& op) {
        const std::string root = root_ ? root_() : std::string();
        if (root.empty()) return op.kind == Op::Read ? Result::Missing : Result::Error;
        const std::string dir = root + "/kube32/logs/" + op.dir;
        const std::string path = dir + "/" + op.file;
        if (auto result = prepare(op, root, dir, path); result != Result::Ok) return result;
        switch (op.kind) {
            case Op::Append: {
                int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
                if (fd < 0 || !write_all(fd, op.text)) return Result::Error;
                op.text.clear();  // a failed trim did not drop the append
                return trim(path) ? Result::Ok : Result::Error;
            }
            case Op::RemoveDir:
                return remove_directory(dir) ? Result::Ok : Result::Error;
            case Op::Read:
                return read_log(path, *op.slot);
        }
        return Result::Error;
    }

    std::function<std::string()> root_;
    size_t limit_;
    std::function<void()> collect_;
    osal::Mutex mutex_;
    osal::ConditionVariable cv_;
    std::deque<Op> ops_;
    PodLogDiskStats stats_;
    uint64_t last_kick_{0};
    bool running_{false};
    bool busy_{false};
    bool stopping_{false};
};

static std::string log_dir_name(const std::string& pod_key) {
    std::string d = pod_key;
    size_t slash = d.find('/');
    if (slash != std::string::npos) d[slash] = '_';
    return d;
}

static std::string log_file_name(const std::string& pod_key, const std::string& container) {
    if (!container.empty()) return container + ".log";
    size_t slash = pod_key.find('/');
    return (slash == std::string::npos ? pod_key : pod_key.substr(slash + 1)) + ".log";
}

PodLogStore::PodLogStore() = default;
PodLogStore::~PodLogStore() = default;

PodLogStore& PodLogStore::runtime() {
    static PodLogStore s;
    return s;
}

// The API server's mirror is what kubectl reads: it persists to the node's
// storage root when there is one.
PodLogStore& PodLogStore::apiserver() {
    static PodLogStore* s = []() {
        auto* store = new PodLogStore();
        store->enable_persistence(pod_log_storage_root);
        return store;
    }();
    return *s;
}

void PodLogStore::enable_persistence(std::function<std::string()> root, size_t file_limit_bytes) {
    auto next = std::make_shared<PodLogDisk>(std::move(root), file_limit_bytes, [this]() { collect_pending(10000); });
    {
        osal::LockGuard guard(mutex_);
        for (auto& kv : rings_) hand_to_disk_locked(kv.first, kv.second);
        disk_.swap(next);
    }
    // Destroyed unlocked: its writer may be collecting lines, which takes mutex_
}

bool PodLogStore::persistence_enabled() const {
    std::shared_ptr<PodLogDisk> disk;
    {
        osal::LockGuard guard(mutex_);
        disk = disk_;
    }
    return disk && disk->available();
}

PodLogDiskStats PodLogStore::persistence_stats() const {
    osal::LockGuard guard(mutex_);
    return disk_ ? disk_->stats() : PodLogDiskStats{};
}

void PodLogStore::hand_to_disk_locked(const std::string& pod_key, Entry& e) {
    if (!disk_ || e.disk_pending.empty()) return;
    disk_->append(log_dir_name(pod_key), log_file_name(pod_key, e.container), e.pod_uid, e.shipped_epoch,
                  e.instance, std::move(e.disk_pending));
    e.disk_pending.clear();
}

void PodLogStore::collect_pending(uint64_t min_age_ms) {
    osal::LockGuard guard(mutex_);
    const uint64_t now = osal::System::get_uptime_ms();
    for (auto& kv : rings_) {
        if (!kv.second.disk_pending.empty() && now - kv.second.disk_pending_since_ms >= min_age_ms) hand_to_disk_locked(kv.first, kv.second);
    }
}

void PodLogStore::flush_persisted() {
    std::shared_ptr<PodLogDisk> disk;
    {
        osal::LockGuard guard(mutex_);
        disk = disk_;
        for (auto& kv : rings_) hand_to_disk_locked(kv.first, kv.second);
    }
    if (disk) disk->sync();
}

void PodLogStore::remove_persisted(const std::string& pod_key, const std::string& pod_uid) {
    osal::LockGuard guard(mutex_);
    if (!disk_) return;
    auto it = rings_.find(pod_key);
    if (it != rings_.end() && (pod_uid.empty() || it->second.pod_uid == pod_uid)) it->second.disk_pending.clear();
    if (disk_->available()) disk_->remove_dir(log_dir_name(pod_key), pod_uid);
}

// Parse uptime with exactly three decimal places, as emitted below.
// A damaged line from a removable card is left as plain text.
static bool parse_uptime(std::string_view stamp, uint64_t& ms) {
    if (stamp.size() < 7 || stamp.front() != '+' || stamp.back() != 's' || stamp[stamp.size() - 5] != '.') return false;
    uint64_t n = 0;
    for (size_t i = 1; i < stamp.size() - 1; ++i) {
        if (i == stamp.size() - 5) continue;
        unsigned digit = static_cast<unsigned>(stamp[i] - '0');
        if (digit > 9 || n > (UINT64_MAX - digit) / 10) return false;
        n = n * 10 + digit;
    }
    ms = n;
    return true;
}

bool PodLogStore::read_persisted(const std::string& pod_key, const std::string& container, bool previous, size_t tail,
                                 std::vector<PodLogRecord>& out, const std::string& pod_uid) {
    std::shared_ptr<PodLogDisk> disk;
    {
        osal::LockGuard guard(mutex_);
        disk = disk_;
        auto it = rings_.find(pod_key);
        if (disk && it != rings_.end()) hand_to_disk_locked(pod_key, it->second);   // the file is complete when read
    }
    if (!disk || !disk->available()) return false;
    std::string data;
    if (!disk->read(log_dir_name(pod_key), log_file_name(pod_key, container) + (previous ? ".1" : ""), pod_uid, tail, data))
        return false;
    // Lines as format_log_line(rec, true) wrote them: "<RFC 3339 or +uptime> text"
    uint64_t seq = 0;
    size_t pos = 0;
    while (pos < data.size()) {
        size_t nl = data.find('\n', pos);
        if (nl == std::string::npos) nl = data.size();
        std::string_view line(data.data() + pos, nl - pos);
        pos = nl + 1;
        if (line.empty()) continue;
        PodLogRecord r;
        r.seq = ++seq;
        size_t sp = line.find(' ');
        std::string_view stamp = line.substr(0, sp == std::string_view::npos ? line.size() : sp);
        const bool stamped = parse_uptime(stamp, r.uptime_ms) || models::parse_rfc3339(stamp, r.unix_ms);
        r.text = std::string(stamped && sp != std::string_view::npos ? line.substr(sp + 1) : (stamped ? std::string_view() : line));
        out.push_back(std::move(r));
    }
    return true;
}

void PodLogStore::set_ring_capacity(size_t bytes) {
    osal::LockGuard guard(mutex_);
    ring_capacity_ = bytes < 256 ? 256 : bytes;
}

size_t PodLogStore::ring_capacity() const {
    osal::LockGuard guard(mutex_);
    return ring_capacity_;
}

void PodLogStore::set_max_pods(size_t n) {
    osal::LockGuard guard(mutex_);
    max_pods_ = n == 0 ? 1 : n;
}

PodLogStore::Entry& PodLogStore::entry_locked(const std::string& pod_key) {
    auto it = rings_.find(pod_key);
    if (it == rings_.end()) {
        if (rings_.size() >= max_pods_) {
            auto victim = rings_.begin();
            for (auto e = rings_.begin(); e != rings_.end(); ++e) {
                if (e->second.last_write_ms < victim->second.last_write_ms) victim = e;
            }
            hand_to_disk_locked(victim->first, victim->second);
            rings_.erase(victim);
        }
        it = rings_.emplace(pod_key, Entry(ring_capacity_)).first;
    }
    return it->second;
}

void PodLogStore::append(const std::string& pod_key, std::string_view text) {
    append(pod_key, text, osal::System::get_unix_time_ms(), osal::System::get_uptime_ms());
}

void PodLogStore::append(const std::string& pod_key, std::string_view text, uint64_t unix_ms, uint64_t uptime_ms) {
    osal::LockGuard guard(mutex_);
    Entry& e = entry_locked(pod_key);
    e.last_write_ms = osal::System::get_uptime_ms();
    e.ring.append(text, unix_ms, uptime_ms);
}

void PodLogStore::set_previous_capacity(size_t bytes) {
    osal::LockGuard guard(mutex_);
    previous_capacity_ = bytes < 256 ? 256 : bytes;
}

// The current log becomes the previous container's log (its newest lines up
// to the previous budget); the new current log continues the sequence so log
// followers see one gapless stream.
void PodLogStore::start_instance_locked(const std::string& pod_key, Entry& e, uint32_t instance) {
    hand_to_disk_locked(pod_key, e);  // rotate on the first write with the new instance
    auto prev = std::make_unique<PodLogRing>(previous_capacity_);
    std::vector<PodLogRecord> recs;
    e.ring.read_after(0, recs);
    for (const auto& r : recs) prev->append(r.text, r.unix_ms, r.uptime_ms, r.seq);
    e.previous = std::move(prev);
    e.previous_epoch = e.shipped_epoch;
    e.previous_instance = e.instance;
    e.ring = PodLogRing(e.ring.capacity(), e.ring.last_seq() + 1);
    e.instance = instance;
}

bool PodLogStore::accept_shipped(const std::string& pod_key, uint64_t epoch, const PodLogRecord& rec, uint32_t instance, std::string_view pod_uid,
                                 std::string_view container) {
    osal::LockGuard guard(mutex_);
    Entry& e = entry_locked(pod_key);
    if (!container.empty() && e.container.empty()) e.container.assign(container.data(), container.size());
    if (!pod_uid.empty() && e.pod_uid != pod_uid) {
        // A new pod object under this name: nothing kept so far is its log
        if (!e.pod_uid.empty()) {
            e.disk_pending.clear();
            e.ring = PodLogRing(e.ring.capacity(), e.ring.last_seq() + 1);
            e.previous.reset();
            e.container = std::string(container);
            e.shipped_epoch = 0;
            e.shipped_seq = 0;
            e.instance = 0;
        }
        e.pod_uid.assign(pod_uid.data(), pod_uid.size());
    }
    if (e.shipped_epoch == epoch && rec.seq <= e.shipped_seq) return false;
    if (e.shipped_epoch != epoch) {
        // A new kubelet lifetime restarted the container: what came before
        // is the previous container's log.
        if (e.shipped_epoch != 0) start_instance_locked(pod_key, e, instance);
        e.shipped_epoch = epoch;
        e.shipped_seq = 0;
        e.instance = instance;
    } else if (instance > e.instance) {
        start_instance_locked(pod_key, e, instance);
    }
    e.shipped_seq = rec.seq;
    e.last_write_ms = osal::System::get_uptime_ms();
    if (instance < e.instance) {
        // A late line of the container that ran before the restart
        if (e.previous && epoch == e.previous_epoch && instance == e.previous_instance)
            e.previous->append(rec.text, rec.unix_ms, rec.uptime_ms, e.previous->last_seq() + 1);
        if (disk_ && disk_->available() && instance + 1 == e.instance) {
            hand_to_disk_locked(pod_key, e);
            disk_->append(log_dir_name(pod_key), log_file_name(pod_key, e.container) + ".1", e.pod_uid,
                          e.shipped_epoch, e.instance, format_log_line(rec, true));
        }
        return true;
    }
    // The mirror assigns its own sequence so followers see a gapless stream
    e.ring.append(rec.text, rec.unix_ms, rec.uptime_ms);
    if (disk_ && disk_->available()) {
        if (e.disk_pending.empty()) e.disk_pending_since_ms = e.last_write_ms;
        e.disk_pending += format_log_line(rec, true);
        if (e.disk_pending.size() >= 4096) hand_to_disk_locked(pod_key, e);
        else disk_->kick();
    }
    return true;
}

bool PodLogStore::exists(const std::string& pod_key) const {
    osal::LockGuard guard(mutex_);
    return rings_.find(pod_key) != rings_.end();
}

bool PodLogStore::read_after(const std::string& pod_key, uint64_t after_seq, std::vector<PodLogRecord>& out, size_t max_records) const {
    osal::LockGuard guard(mutex_);
    auto it = rings_.find(pod_key);
    if (it == rings_.end()) return false;
    it->second.ring.read_after(after_seq, out, max_records);
    return true;
}

bool PodLogStore::tail(const std::string& pod_key, size_t count, std::vector<PodLogRecord>& out) const {
    osal::LockGuard guard(mutex_);
    auto it = rings_.find(pod_key);
    if (it == rings_.end()) return false;
    it->second.ring.tail(count, out);
    return true;
}

bool PodLogStore::tail_previous(const std::string& pod_key, size_t count, std::vector<PodLogRecord>& out,
                                std::string_view pod_uid) const {
    osal::LockGuard guard(mutex_);
    auto it = rings_.find(pod_key);
    if (it == rings_.end() || !it->second.previous || (!pod_uid.empty() && it->second.pod_uid != pod_uid)) return false;
    it->second.previous->tail(count, out);
    return true;
}

LogRead PodLogStore::snapshot(const std::string& key, PodLogCursor& cursor, size_t tail, std::vector<PodLogRecord>& out) const {
    osal::LockGuard guard(mutex_);
    auto it = rings_.find(key);
    if (it == rings_.end()) return LogRead::Missing;
    const auto& e = it->second;
    if (!cursor.pod_uid.empty() && cursor.pod_uid != e.pod_uid) return LogRead::Ended;
    cursor = {e.pod_uid, e.ring.last_seq(), e.shipped_epoch, e.instance, true};
    if (tail) e.ring.tail(tail, out);
    return LogRead::Current;
}

LogRead PodLogStore::follow(const std::string& key, PodLogCursor& cursor, size_t limit, std::vector<PodLogRecord>& out) const {
    osal::LockGuard guard(mutex_);
    auto it = rings_.find(key);
    if (it == rings_.end()) return LogRead::Missing;
    const auto& e = it->second;
    if (!cursor.pod_uid.empty() && cursor.pod_uid != e.pod_uid) return LogRead::Ended;
    if (!cursor.bound) cursor = {e.pod_uid, cursor.after_seq, e.shipped_epoch, e.instance, true};
    if (cursor.epoch != e.shipped_epoch || cursor.instance != e.instance) {
        // Include any last lines delivered just before the rotation.
        if (e.previous && cursor.epoch == e.previous_epoch && cursor.instance == e.previous_instance)
            e.previous->read_after(cursor.after_seq, out);
        return LogRead::Ended;
    }
    e.ring.read_after(cursor.after_seq, out, limit);
    if (!out.empty()) cursor.after_seq = out.back().seq;
    return LogRead::Current;
}

uint64_t PodLogStore::last_seq(const std::string& pod_key) const {
    osal::LockGuard guard(mutex_);
    auto it = rings_.find(pod_key);
    return it == rings_.end() ? 0 : it->second.ring.last_seq();
}

uint64_t PodLogStore::dropped(const std::string& pod_key) const {
    osal::LockGuard guard(mutex_);
    auto it = rings_.find(pod_key);
    return it == rings_.end() ? 0 : it->second.ring.dropped();
}

void PodLogStore::remove(const std::string& pod_key) {
    osal::LockGuard guard(mutex_);
    rings_.erase(pod_key);
}

std::vector<std::string> PodLogStore::pods() const {
    osal::LockGuard guard(mutex_);
    std::vector<std::string> out;
    out.reserve(rings_.size());
    for (const auto& kv : rings_) out.push_back(kv.first);
    return out;
}

void PodLogStore::clear() {
    osal::LockGuard guard(mutex_);
    rings_.clear();
}

std::string format_log_line(const PodLogRecord& rec, bool timestamps) {
    std::string line;
    line.reserve(rec.text.size() + 40);
    if (timestamps) {
        if (rec.unix_ms != 0) {
            // RFC 3339 with milliseconds, as the kubelet prints them
            std::string ts = models::format_rfc3339(rec.unix_ms);
            char frac[8];
            snprintf(frac, sizeof(frac), ".%03u", static_cast<unsigned>(rec.unix_ms % 1000ULL));
            ts.insert(ts.size() - 1, frac);
            line += ts;
        } else {
            char buf[32];
            snprintf(buf, sizeof(buf), "+%llu.%03us", static_cast<unsigned long long>(rec.uptime_ms / 1000ULL),
                     static_cast<unsigned>(rec.uptime_ms % 1000ULL));
            line += buf;
        }
        line += ' ';
    }
    line += rec.text;
    line += '\n';
    return line;
}

} // namespace kube32::runtime

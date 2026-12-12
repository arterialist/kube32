#include "api/timestamp_backfill.hpp"
#include "models/kube_models.hpp"
#include "osal/system.hpp"
#include "osal/mutex.hpp"

#include <algorithm>
#include <array>
#include <string>
#include <vector>

namespace kube32::api {

static const char* const kRegistry = "/registry/";
static const char* const kEvents = "/registry/events/";

static uint64_t key_hash(const std::string& key) {
    uint64_t h = 14695981039346656037ULL;   // FNV-1a
    for (unsigned char c : key) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

struct TimestampBackfill::State {
    struct Note {
        uint64_t hash;
        uint64_t birth;      // creation revision, distinguishes same-name replacements
        uint64_t created_ms;
        uint64_t secondary_ms; // last Event occurrence or first deletion request
    };

    size_t limit;
    Clock unix_ms;
    Clock uptime_ms;
    osal::Mutex mutex;
    std::vector<Note> notes;

    auto position(uint64_t hash) {
        return std::lower_bound(notes.begin(), notes.end(), hash, [](const Note& n, uint64_t h) { return n.hash < h; });
    }

    // A callback runs on the writer's thread, outside the store lock. An
    // earlier delete can arrive after the replacement has already been seen.
    void change(const storage::WatchEvent& ev) {
        const bool added = ev.type == storage::WatchEventType::Added;
        const bool synchronized = unix_ms() != 0;
        if (ev.type == storage::WatchEventType::Modified && synchronized) return;
        const bool event = ev.key.rfind(kEvents, 0) == 0;
        constexpr auto grace = "\"deletionGracePeriodSeconds\":";
        const bool stopping = !event && ev.type == storage::WatchEventType::Modified &&
                              ev.json.find(grace) != std::string::npos && ev.previous.find(grace) == std::string::npos;
        const uint64_t hash = key_hash(ev.key);
        const uint64_t now = uptime_ms();
        osal::LockGuard guard(mutex);
        auto it = position(hash);
        const bool found = it != notes.end() && it->hash == hash;
        if (found && ev.resource_version < it->birth) return;
        if (ev.type == storage::WatchEventType::Deleted || (added && synchronized && ev.json.find("\"creationTimestamp\"") != std::string::npos)) {
            if (found) notes.erase(it);
        } else if (added) {
            Note n{hash, ev.resource_version, now, event ? now : UINT64_MAX};
            if (found) *it = n;
            else if (notes.size() < limit) notes.insert(it, n);
        } else if (found && event) {
            it->secondary_ms = std::max(it->secondary_ms, now);
        } else if (stopping) {
            // A restored object can begin terminating during this boot.
            // Its creation time is unknown. A later status change must
            // not move the start of its grace period.
            if (found) it->secondary_ms = std::min(it->secondary_ms, now);
            else if (notes.size() < limit) notes.insert(it, {hash, ev.resource_version, UINT64_MAX, now});
        }
    }

    bool lookup(uint64_t hash, Note* out = nullptr) {
        osal::LockGuard guard(mutex);
        auto it = position(hash);
        if (it == notes.end() || it->hash != hash) return false;
        if (out) *out = *it;
        return true;
    }

    void forget(const Note& n) {
        osal::LockGuard guard(mutex);
        auto it = position(n.hash);
        if (it != notes.end() && it->hash == n.hash && it->birth == n.birth) notes.erase(it);
    }
};

TimestampBackfill::TimestampBackfill(storage::Store& store, size_t max_objects, Clock unix_ms, Clock uptime_ms)
    : store_(store), state_(std::make_shared<State>()) {
    state_->limit = max_objects;
    state_->unix_ms = unix_ms ? std::move(unix_ms) : Clock(osal::System::get_unix_time_ms);
    state_->uptime_ms = uptime_ms ? std::move(uptime_ms) : Clock(osal::System::get_uptime_ms);
    // unwatch() cannot cancel a notification already copied by a writer.
    watch_id_ = store_.watch(kRegistry, [weak = std::weak_ptr<State>(state_)](const storage::WatchEvent& ev) {
        if (auto state = weak.lock()) state->change(ev);
    });
}

TimestampBackfill::~TimestampBackfill() {
    store_.unwatch(watch_id_);
}

size_t TimestampBackfill::pending() const {
    osal::LockGuard guard(state_->mutex);
    return state_->notes.size();
}

size_t TimestampBackfill::run() {
    const uint64_t unix_now = state_->unix_ms();
    if (!unix_now || !pending()) return 0;
    const uint64_t up = state_->uptime_ms();
    auto wall = [&](uint64_t at) { return models::format_rfc3339(unix_now - std::min(unix_now, up > at ? up - at : 0)); };

    // A board may synchronize after it has already filled its journal.
    // Page the matching keys and keep at most one object's contents in RAM.
    size_t updated = 0;
    std::string cursor;
    std::array<std::string, 8> keys;
    for (;;) {
        size_t count = 0;
        auto scan = store_.visit(kRegistry, [&](const std::string& key, const std::string&) {
            if (key > cursor && state_->lookup(key_hash(key))) keys[count++] = key;
            return count < keys.size();
        });
        if (!scan.ok()) break;
        for (size_t i = 0; i < count; ++i) {
            const auto& key = keys[i];
            State::Note note;
            std::string json, err;
            uint64_t version = 0;
            if (!store_.get_extended(key, json, &version).ok() || !version || !state_->lookup(key_hash(key), &note) ||
                note.birth > version) continue;
            models::JsonValue doc;
            if (!models::parse_json(json, doc, err)) continue;
            auto* meta = doc.get_mut("metadata");
            if (!meta || !meta->is_object()) {
                state_->forget(note);
                continue;
            }
            bool changed = false;
            auto stamp = [&](models::JsonValue& obj, const char* field, uint64_t at) {
                if (!obj.get_string(field).empty()) return;
                obj.set(field, models::JsonValue{models::JsonType::String, false, 0, wall(at), {}, {}});
                changed = true;
            };
            if (note.created_ms != UINT64_MAX) stamp(*meta, "creationTimestamp", note.created_ms);
            const bool event = key.rfind(kEvents, 0) == 0;
            if (event) {
                stamp(doc, "firstTimestamp", note.created_ms);
                stamp(doc, "lastTimestamp", note.secondary_ms);
            } else if (note.secondary_ms != UINT64_MAX && models::deleting(meta)) {
                stamp(*meta, "deletionTimestamp", note.secondary_ms);
            }
            if (changed) {
                // A delete or newer update after the read must win. A write
                // conflict leaves this note pending for the next pass.
                if (!store_.put_extended(key, doc.to_string(), true, !event, version).ok()) continue;
                ++updated;
            }
            state_->forget(note);
        }
        if (count < keys.size()) break;
        cursor = std::move(keys.back());
    }
    return updated;
}

} // namespace kube32::api

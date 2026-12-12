#pragma once

// Until the board has UTC the API omits unknown timestamps. Remember
// the uptime at creation and at the last occurrence of an Event or the
// start of a deletion. After synchronization, subtract the elapsed uptime
// from wall time. For an object recovered from an earlier boot we can
// date a new deletion but its creation time remains unknown.

#include "storage/store.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>

namespace kube32::api {

class TimestampBackfill {
public:
    using Clock = std::function<uint64_t()>;

    // Watches the objects created in `store` from now on, at most
    // `max_objects` of them (a note takes 32 bytes; more objects stay
    // unstamped). The clocks default to the system's.
    explicit TimestampBackfill(storage::Store& store, size_t max_objects = 256, Clock unix_ms = nullptr, Clock uptime_ms = nullptr);
    ~TimestampBackfill();
    TimestampBackfill(const TimestampBackfill&) = delete;
    TimestampBackfill& operator=(const TimestampBackfill&) = delete;

    // Stamps the objects noted, once the clock is set. Returns the number of
    // objects updated; 0 while the clock is not set. An object that could
    // not be written stays noted for the next run.
    size_t run();
    // Objects noted and not stamped yet
    size_t pending() const;

private:
    struct State;
    storage::Store& store_;
    std::shared_ptr<State> state_;
    uint32_t watch_id_{0};
};

} // namespace kube32::api

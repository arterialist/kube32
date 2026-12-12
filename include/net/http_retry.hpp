#pragma once

#include <string_view>

namespace kube32::net {

// EOF before a response does not tell us whether the server acted on the
// request. Only repeat read-only operations automatically. The caller owns
// reconciliation of writes (even a repeated DELETE could hit a new object).
inline bool can_replay_http(std::string_view method) {
    return method == "GET" || method == "HEAD" || method == "OPTIONS";
}

} // namespace kube32::net

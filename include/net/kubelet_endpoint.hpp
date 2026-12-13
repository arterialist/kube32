#pragma once

#include "net/tls_peer.hpp"

#include <cstdint>
#include <optional>
#include <string>

namespace kube32::models { struct JsonValue; }

namespace kube32::net {

inline constexpr char kKubeletCa[] = "kube32.io/kubelet-ca";
inline constexpr char kWorkerCredential[] = "kube32.io/worker-credential";
inline constexpr char kKubeletServerName[] = "kube32-kubelet";

// The worker publishes its endpoint and the public half of its serving
// identity in one Node registration. Keep that pair together across a move
// or reboot, including when a checkpoint needs a second request to thaw.
struct KubeletEndpoint {
    std::string ip;
    uint16_t port{0};
    std::optional<std::string> certificate;
    std::optional<std::string> worker_binding;

    static KubeletEndpoint from_node(const models::JsonValue& node);
    bool valid() const { return port != 0 && !ip.empty(); }

    // A missing anchor is only permissible for a local connection or
    // when the caller has no token. An invalid anchor is never ignored.
    bool prepare(bool authenticated, TlsPeer::Ptr& peer) const;
};

} // namespace kube32::net

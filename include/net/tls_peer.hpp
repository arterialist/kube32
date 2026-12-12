#pragma once

#include "osal/socket.hpp"
#include "osal/tls.hpp"

#include <atomic>
#include <memory>
#include <string>
#include <utility>

namespace kube32::net {

// A worker can follow the control board to a new address. The certificate
// name and trust anchors must stay fixed when the destination IP changes.
class TlsPeer {
public:
    using Ptr = std::shared_ptr<const TlsPeer>;

    static Ptr create(const std::string& name, const std::string& pem, osal::TlsClient::Roots roots, std::string& error) {
        if (name.empty()) {
            error = "missing TLS server name";
            return {};
        }
        auto client = osal::TlsClient::create(pem, error, roots);
        if (!client) return {};
        return Ptr(new TlsPeer(name, std::move(client)));
    }

    static Ptr board(const std::string& pem, std::string& error) {
        return create("kube32-apiserver", pem, osal::TlsClient::Roots::ProvidedOnly, error);
    }

    osal::TlsStatus handshake(osal::Socket& socket, uint32_t timeout_ms, mem::FunctionRef<bool()> stop,
                              std::string* why = nullptr) const {
        if (!timeout_ms) return osal::TlsStatus::Timeout;
        return socket.tls_connect(*client_, name_, timeout_ms, stop, why);
    }

    // The kubelet, service resolver and a draining worker can use separate
    // HTTP clients. Report a change once for the common API identity.
    bool status_changed(osal::TlsStatus result) const { return last_status_.exchange(result) != result; }

private:
    TlsPeer(const std::string& name, std::unique_ptr<osal::TlsClient> client) : name_(name), client_(std::move(client)) {}
    std::string name_;
    std::unique_ptr<osal::TlsClient> client_;
    mutable std::atomic<osal::TlsStatus> last_status_{osal::TlsStatus::Ok};
};

} // namespace kube32::net

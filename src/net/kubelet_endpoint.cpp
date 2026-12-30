#include "net/kubelet_endpoint.hpp"
#include "cluster/link.hpp"
#include "models/kube_models.hpp"
#include "net/network_policy.hpp"

namespace kube32::net {

KubeletEndpoint KubeletEndpoint::from_node(const models::JsonValue& node) {
    KubeletEndpoint out;
    out.port = models::node_pod_port(node);
    const auto* meta = node.get("metadata");
    const std::string node_name = meta ? meta->get_string("name", "") : std::string();
    const auto* status = node.get("status");
    const auto* addresses = status ? status->get("addresses") : nullptr;
    if (addresses && addresses->is_array()) {
        for (const auto& address : addresses->items()) {
            if (address.get_string("type") != "InternalIP") continue;
            std::string ip = address.get_string("address");
            uint32_t ipv4;
            if (ip == "localhost") ip = "127.0.0.1";
            if (parse_ipv4(ip, ipv4) && ip != "0.0.0.0") {
                out.ip = std::move(ip);
                break;
            }
        }
    }
    // Prefer an active encrypted cluster-link reverse tunnel whenever the
    // worker is registered over the link (including radio-only 0.0.0.0 nodes).
    if (!node_name.empty()) {
        std::string tun_ip;
        uint16_t tun_port = 0;
        if (cluster::reverse_endpoint(node_name, tun_ip, tun_port)) {
            out.ip = std::move(tun_ip);
            out.port = tun_port;
        }
    }
    const auto* annotations = meta ? meta->get("annotations") : nullptr;
    if (const auto* id = annotations ? annotations->get(kWorkerCredential) : nullptr)
        out.worker_binding = id->string();
    if (const auto* ca = annotations ? annotations->get(kKubeletCa) : nullptr) {
        out.certificate.emplace();
        if (ca->is_string() && ca->string().size() < 4096 && ca->string().find('\0') == std::string::npos)
            *out.certificate = ca->string();
    }
    return out;
}

bool KubeletEndpoint::prepare(bool authenticated, TlsPeer::Ptr& peer) const {
    peer.reset();
    if (!valid()) return false;
    if (!certificate) return !authenticated || ip == "127.0.0.1";
    std::string error;
    peer = TlsPeer::create(kKubeletServerName, *certificate, osal::TlsClient::Roots::ProvidedOnly, error);
    return peer != nullptr;
}

} // namespace kube32::net

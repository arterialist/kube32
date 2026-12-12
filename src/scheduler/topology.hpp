#pragma once

#include "models/kube_models.hpp"

#include <map>
#include <string>
#include <vector>

namespace kube32::storage { class Store; }

namespace kube32::scheduler {

// Scoped to one placement. Count matching Pods while the scheduler accounts
// for memory, then fold the counts by the topology labels on each Node.
// No Pod documents, per-Pod labels or Node documents are retained.
class Topology {
public:
    Topology(const models::JsonValue& incoming, size_t nodes);
    bool load_namespaces(storage::Store& store);
    bool empty() const { return rules_.empty() && peers_.empty(); }

    void account(size_t board, const models::JsonValue& pod);
    void group(size_t board, const models::JsonValue& node, bool selected, bool tolerated);
    void finish();
    bool evaluate(size_t board, int64_t& score, std::string& reason) const;

private:
    struct Count {
        uint32_t local{0};
        const uint32_t* domain{nullptr};  // stable address in domains until this decision ends
    };
    struct Rule {
        const models::JsonValue* term{nullptr};  // borrowed from the incoming Pod
        std::string key;
        bool required{false};
        bool honor_selector{true};
        bool honor_taints{false};
        uint32_t min_domains{1};
        uint32_t max_skew{1};
        uint32_t self{0};
        uint32_t least{0};
        uint32_t most{0};
        std::vector<Count> boards;
        std::map<std::string, uint32_t> domains;
    };

    // All inter-Pod terms using the same topology key share the
    // per-board counters, including terms declared by existing Pods.
    struct Peers {
        int64_t score{0};
        bool matches{false};
        bool forbidden{false};
        bool excluded_by_peer{false};
    };
    struct PeerDomains {
        struct Board {
            Peers local;
            const Peers* domain{nullptr};
        };
        std::vector<Board> boards;
        std::map<std::string, Peers> domains;
        bool required{false};
    };
    struct Term {
        const models::JsonValue* rule;
        PeerDomains* topology;
        bool anti;
        int weight;
        std::vector<std::string> namespaces;  // namespaceSelector matches
    };

    PeerDomains& domains(const std::string& key);
    void account_peers(size_t board, const models::JsonValue& pod, const std::string& ns, const models::JsonValue* labels);
    bool selects(const Term& term, const std::string& ns, const models::JsonValue* labels) const;

    const size_t boards_;
    std::map<std::string, PeerDomains> peers_;
    std::vector<Term> terms_;
    models::JsonValue namespace_labels_;
    bool self_match_{false};
    bool have_match_{false};
    int64_t lowest_{0}, highest_{0};
    std::string ns_;
    const models::JsonValue* labels_{nullptr};
    std::vector<Rule> rules_;
};

} // namespace kube32::scheduler

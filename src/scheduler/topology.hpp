#pragma once

#include "models/kube_models.hpp"

#include <map>
#include <string>
#include <vector>

namespace kube32::scheduler {

// Scoped to one placement. Count matching Pods while the scheduler accounts
// for memory, then fold the counts by the topology labels on each Node.
// No Pod documents, per-Pod labels or Node documents are retained.
class Topology {
public:
    Topology(const models::JsonValue& incoming, size_t nodes);
    bool empty() const { return rules_.empty(); }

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

    std::string ns_;
    const models::JsonValue* labels_{nullptr};
    std::vector<Rule> rules_;
};

} // namespace kube32::scheduler

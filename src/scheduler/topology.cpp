#include "topology.hpp"
#include "models/label_selector.hpp"

#include <algorithm>

namespace kube32::scheduler {
namespace {

using models::JsonValue;

bool matches(const JsonValue& term, const JsonValue* source, const JsonValue* target) {
    if (!models::matches_labels(term.get("labelSelector"), target)) return false;
    if (const auto* keys = term.get("matchLabelKeys"); keys && source) {
        for (const auto& key : keys->arr_val) {
            const auto* want = source->get(key.str_val);
            if (!want || !want->is_string()) continue;
            const auto* got = target ? target->get(key.str_val) : nullptr;
            if (!got || !got->is_string() || got->str_val != want->str_val) return false;
        }
    }
    return true;
}

} // namespace

Topology::Topology(const JsonValue& pod, size_t nodes) {
    const auto* spec = pod.get("spec");
    const auto* spread = spec ? spec->get("topologySpreadConstraints") : nullptr;
    if (!spread || spread->arr_val.empty()) return;
    const auto* meta = pod.get("metadata");
    ns_ = meta ? meta->get_string("namespace", "default") : "default";
    labels_ = meta ? meta->get("labels") : nullptr;
    rules_.reserve(spread->arr_val.size());
    for (const auto& constraint : spread->arr_val) {
        auto& rule = rules_.emplace_back();
        rule.term = &constraint;
        rule.key = constraint.get_string("topologyKey");
        rule.required = constraint.get_string("whenUnsatisfiable") == "DoNotSchedule";
        rule.honor_selector = constraint.get_string("nodeAffinityPolicy") != "Ignore";
        rule.honor_taints = constraint.get_string("nodeTaintsPolicy") == "Honor";
        rule.min_domains = static_cast<uint32_t>(constraint.get_int("minDomains", 1));
        rule.max_skew = static_cast<uint32_t>(constraint.get_int("maxSkew", 1));
        rule.self = matches(constraint, labels_, labels_) ? 1 : 0;
        rule.boards.resize(nodes);
    }
}

void Topology::account(size_t board, const JsonValue& pod) {
    const auto* meta = pod.get("metadata");
    if (!meta || meta->get_string("namespace", "default") != ns_ || !meta->get_string("deletionTimestamp").empty()) return;
    const auto* labels = meta->get("labels");
    for (auto& rule : rules_) {
        if (matches(*rule.term, labels_, labels)) ++rule.boards[board].local;
    }
}

void Topology::group(size_t board, const JsonValue& node, bool selected, bool tolerated) {
    const auto* meta = node.get("metadata");
    const auto* labels = meta ? meta->get("labels") : nullptr;
    if (!labels) return;
    // Kubernetes computes the hard and soft distributions separately.
    // A board missing a key in one group contributes to none of that group.
    bool hard = true, soft = true;
    for (const auto& rule : rules_) {
        const auto* label = labels->get(rule.key);
        if (!label || !label->is_string()) (rule.required ? hard : soft) = false;
    }
    for (auto& rule : rules_) {
        if (!(rule.required ? hard : soft)) continue;
        if ((rule.honor_selector && !selected) || (rule.honor_taints && !tolerated)) continue;
        auto& count = rule.boards[board];
        auto& domain = rule.domains[labels->get(rule.key)->str_val];
        domain += count.local;
        count.domain = &domain;
    }
}

void Topology::finish() {
    for (auto& rule : rules_) {
        rule.least = rule.domains.size() < rule.min_domains ? 0 : UINT32_MAX;
        for (const auto& entry : rule.domains) {
            rule.least = std::min(rule.least, entry.second);
            rule.most = std::max(rule.most, entry.second);
        }
    }
}

bool Topology::evaluate(size_t board, int64_t& score, std::string& reason) const {
    for (const auto& rule : rules_) {
        const auto* count = rule.boards[board].domain;
        if (rule.required) {
            if (!count) {
                reason = "node(s) didn't match pod topology spread constraints (missing required label)";
                return false;
            }
            if (*count - rule.least + rule.self > rule.max_skew) {
                reason = "node(s) didn't match pod topology spread constraints";
                return false;
            }
        } else if (count) {
            // Up to one resource score per soft rule. A missing optional
            // label earns no preference but is never a hard rejection.
            score += rule.most == rule.least ? 100 : 100LL * (rule.most - *count) / (rule.most - rule.least);
        }
    }
    return true;
}

} // namespace kube32::scheduler

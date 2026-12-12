#include "topology.hpp"
#include "models/label_selector.hpp"
#include "storage/store.hpp"

#include <algorithm>

namespace kube32::scheduler {
namespace {

using models::JsonValue;

bool matches(const JsonValue& term, const JsonValue* source, const JsonValue* target) {
    if (!models::matches_labels(term.get("labelSelector"), target)) return false;
    for (bool same : {true, false}) {
        const auto* keys = term.get(same ? "matchLabelKeys" : "mismatchLabelKeys");
        if (!keys || !source) continue;
        for (const auto& key : keys->arr_val) {
            const auto* want = source->get(key.str_val);
            if (!want || !want->is_string()) continue;
            const auto* got = target ? target->get(key.str_val) : nullptr;
            const bool equal = got && got->is_string() && got->str_val == want->str_val;
            if (same != equal) return false;
        }
    }
    return true;
}

template<class Fn>
void each_peer_term(const JsonValue* affinity, Fn visit) {
    if (!affinity) return;
    for (bool anti : {false, true}) {
        const auto* group = affinity->get(anti ? "podAntiAffinity" : "podAffinity");
        if (!group) continue;
        if (const auto* hard = group->get("requiredDuringSchedulingIgnoredDuringExecution")) {
            for (const auto& rule : hard->arr_val) visit(rule, anti, 0);
        }
        if (const auto* soft = group->get("preferredDuringSchedulingIgnoredDuringExecution")) {
            for (const auto& entry : soft->arr_val) {
                const auto weight = entry.get_int("weight");
                const auto* rule = entry.get("podAffinityTerm");
                if (rule && weight >= 1 && weight <= 100) visit(*rule, anti, static_cast<int>(weight));
            }
        }
    }
}

// An explicit namespace list and namespaceSelector are a union. Only
// when both are absent does a term default to its own namespace.
bool in_namespace(const JsonValue& rule, const std::string& source, const std::string& target) {
    const auto* list = rule.get("namespaces");
    const auto* selector = rule.get("namespaceSelector");
    if (list) {
        for (const auto& ns : list->arr_val) if (ns.str_val == target) return true;
    }
    if (selector && selector->is_object()) return selector->obj_val.empty();
    return (!list || list->arr_val.empty()) && source == target;
}

} // namespace

Topology::PeerDomains& Topology::domains(const std::string& key) {
    auto& entry = peers_[key];
    if (entry.boards.empty()) entry.boards.resize(boards_);
    return entry;
}

Topology::Topology(const JsonValue& pod, size_t nodes) : boards_(nodes) {
    const auto* meta = pod.get("metadata");
    ns_ = meta ? meta->get_string("namespace", "default") : "default";
    labels_ = meta ? meta->get("labels") : nullptr;
    const auto* spec = pod.get("spec");
    if (!spec) return;
    each_peer_term(spec->get("affinity"), [&](const JsonValue& rule, bool anti, int weight) {
        auto& scope = domains(rule.get_string("topologyKey"));
        if (!weight && !anti) scope.required = true;
        terms_.push_back({&rule, &scope, anti, weight, {}});
    });
    const auto* spread = spec->get("topologySpreadConstraints");
    if (!spread || spread->arr_val.empty()) return;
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

bool Topology::load_namespaces(storage::Store& store) {
    // Incoming terms need only the names matching each namespaceSelector.
    // For existing Pods' terms, keep just the incoming namespace's labels.
    bool expand = false;
    for (const auto& term : terms_) {
        const auto* selector = term.rule->get("namespaceSelector");
        if (selector && !selector->obj_val.empty()) expand = true;
    }
    const std::string root = "/registry/namespaces/";
    const std::string own = root + ns_;
    auto observe = [&](const std::string& name, JsonValue labels) {
        if (!labels.is_object()) labels = JsonValue{};
        labels.type = models::JsonType::Object;
        JsonValue id;
        id.type = models::JsonType::String;
        id.str_val = name;
        labels.set("kubernetes.io/metadata.name", std::move(id));
        for (auto& term : terms_) {
            const auto* selector = term.rule->get("namespaceSelector");
            if (selector && !selector->obj_val.empty() && models::matches_labels(selector, &labels))
                term.namespaces.push_back(name);
        }
        if (name == ns_) namespace_labels_ = std::move(labels);
    };
    if (!store.visit(expand ? root : own, [&](const std::string& key, const std::string& json) {
            if (!expand && key != own) return true;
            JsonValue doc;
            std::string error;
            if (!models::parse_json(json, doc, error)) return true;
            auto* meta = doc.get_mut("metadata");
            auto* labels = meta ? meta->get_mut("labels") : nullptr;
            observe(key.substr(root.size()), labels ? std::move(*labels) : JsonValue{});
            return true;
        }).ok()) return false;
    if (namespace_labels_.is_null()) observe(ns_, {});
    // Bootstrap a group whose first Pod selects itself.
    self_match_ = true;
    for (const auto& term : terms_) {
        if (!term.weight && !term.anti && !selects(term, ns_, labels_)) self_match_ = false;
    }
    return true;
}

bool Topology::selects(const Term& term, const std::string& ns, const JsonValue* labels) const {
    return (in_namespace(*term.rule, ns_, ns) ||
            std::find(term.namespaces.begin(), term.namespaces.end(), ns) != term.namespaces.end()) &&
           matches(*term.rule, labels_, labels);
}

void Topology::account(size_t board, const JsonValue& pod) {
    const auto* meta = pod.get("metadata");
    if (!meta) return;
    const auto* labels = meta->get("labels");
    const auto ns = meta->get_string("namespace", "default");
    if (ns == ns_ && meta->get_string("deletionTimestamp").empty()) {
        for (auto& rule : rules_) {
            if (matches(*rule.term, labels_, labels)) ++rule.boards[board].local;
        }
    }
    account_peers(board, pod, ns, labels);
}

void Topology::account_peers(size_t board, const JsonValue& pod, const std::string& ns, const JsonValue* labels) {
    // Required affinity terms must match the same peer. Each hard
    // anti-affinity term can independently exclude a domain.
    bool all = true;
    for (const auto& term : terms_) {
        const bool match = selects(term, ns, labels);
        auto& local = term.topology->boards[board].local;
        if (term.weight) {
            if (match) local.score += term.anti ? -term.weight : term.weight;
        } else if (term.anti) {
            local.forbidden |= match;
        } else {
            all &= match;
        }
    }
    if (all) for (const auto& term : terms_) {
        if (!term.weight && !term.anti) term.topology->boards[board].local.matches = true;
    }

    const auto* spec = pod.get("spec");
    each_peer_term(spec ? spec->get("affinity") : nullptr, [&](const JsonValue& rule, bool anti, int weight) {
        if (!in_namespace(rule, ns, ns_) && !models::matches_labels(rule.get("namespaceSelector"), &namespace_labels_)) return;
        if (!matches(rule, labels, labels_)) return;
        auto& local = domains(rule.get_string("topologyKey")).boards[board].local;
        if (anti && !weight) local.excluded_by_peer = true;
        else local.score += anti ? -weight : (weight ? weight : 1);
    });
}

void Topology::group(size_t board, const JsonValue& node, bool selected, bool tolerated) {
    const auto* meta = node.get("metadata");
    const auto* labels = meta ? meta->get("labels") : nullptr;
    if (!labels) return;
    for (auto& [key, scope] : peers_) {
        const auto* value = labels->get(key);
        if (!value || !value->is_string()) continue;
        auto& entry = scope.boards[board];
        auto& total = scope.domains[value->str_val];
        total.matches |= entry.local.matches;
        total.forbidden |= entry.local.forbidden;
        total.excluded_by_peer |= entry.local.excluded_by_peer;
        total.score += entry.local.score;
        entry.domain = &total;
        have_match_ |= total.matches;
    }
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
    // Normalize the combined preferences to one 0..100 resource score.
    if (!peers_.empty()) {
        for (size_t i = 0; i < boards_; ++i) {
            int64_t score = 0;
            for (const auto& entry : peers_) {
                if (const auto* group = entry.second.boards[i].domain) score += group->score;
            }
            if (i == 0 || score < lowest_) lowest_ = score;
            if (i == 0 || score > highest_) highest_ = score;
        }
    }
    for (auto& rule : rules_) {
        rule.least = rule.domains.size() < rule.min_domains ? 0 : UINT32_MAX;
        for (const auto& entry : rule.domains) {
            rule.least = std::min(rule.least, entry.second);
            rule.most = std::max(rule.most, entry.second);
        }
    }
}

bool Topology::evaluate(size_t board, int64_t& score, std::string& reason) const {
    int64_t preference = 0;
    for (const auto& entry : peers_) {
        const auto& scope = entry.second;
        const auto* group = scope.boards[board].domain;
        if (scope.required && (!group || (!group->matches && (have_match_ || !self_match_)))) {
            reason = "node(s) didn't match pod affinity rules";
            return false;
        }
        if (!group) continue;
        if (group->forbidden) {
            reason = "node(s) didn't match pod anti-affinity rules";
            return false;
        }
        if (group->excluded_by_peer) {
            reason = "node(s) didn't satisfy existing pods' anti-affinity rules";
            return false;
        }
        preference += group->score;
    }
    if (highest_ != lowest_) score += 100LL * (preference - lowest_) / (highest_ - lowest_);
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

#include "models/cronjob.hpp"
#include "models/availability.hpp"
#include "models/job.hpp"
#include "models/label_selector.hpp"

#include <algorithm>
#include <iterator>

namespace kube32::models {
namespace {

#include "cron_zones.inc"

constexpr uint64_t minute_ms = 60000;
constexpr unsigned low[] = {0, 0, 1, 1, 0};
constexpr unsigned high[] = {59, 23, 31, 12, 6};
constexpr std::string_view spaces = " \t\r\n";

bool number(std::string_view s, unsigned& n) {
    if (s.empty()) return false;
    n = 0;
    for (char c : s) {
        if (c < '0' || c > '9' || n > 100000) return false;
        n = n * 10 + static_cast<unsigned>(c - '0');
    }
    return true;
}

bool value(std::string_view s, size_t field, unsigned& n) {
    if (s.size() != 3 || (field != 3 && field != 4) || (s.front() >= '0' && s.front() <= '9'))
        return number(s, n);
    const std::string_view names = field == 3 ? "JANFEBMARAPRMAYJUNJULAUGSEPOCTNOVDEC" : "SUNMONTUEWEDTHUFRISAT";
    char word[3];
    for (size_t i = 0; i < 3; ++i) word[i] = (s[i] >= 'a' && s[i] <= 'z') ? s[i] - 'a' + 'A' : s[i];
    for (size_t i = 0; i < names.size(); i += 3) {
        if (names.substr(i, 3) != std::string_view(word, 3)) continue;
        n = static_cast<unsigned>(i / 3) + low[field];
        return true;
    }
    return false;
}

bool field_mask(std::string_view input, size_t field, uint64_t& mask, bool& intersect) {
    mask = 0;
    for (;;) {
        const auto comma = input.find(',');
        auto term = input.substr(0, comma);
        const auto slash = term.find('/');
        unsigned step = 1;
        if (slash != term.npos) {
            if (!number(term.substr(slash + 1), step) || !step) return false;
            term = term.substr(0, slash);
        }
        unsigned first = low[field], last = high[field];
        if (term == "*" || term == "?") {
            if ((field == 2 || field == 4) && step == 1) intersect = true;
        } else {
            const auto dash = term.find('-');
            if (!value(term.substr(0, dash), field, first)) return false;
            if (dash != term.npos) {
                if (!value(term.substr(dash + 1), field, last)) return false;
            } else if (slash == term.npos) last = first;
        }
        if (first < low[field] || first > last || last > high[field]) return false;
        for (unsigned i = first; i <= last; i += step) mask |= 1ULL << i;
        if (comma == input.npos) return true;
        input.remove_prefix(comma + 1);
    }
}

uint64_t from_to(unsigned first, unsigned last) {
    return ((1ULL << (last + 1)) - 1) & (~0ULL << first);
}

JsonValue text(const std::string& s) { return {JsonType::String, false, 0, s, {}, {}}; }

} // namespace

std::string CronSchedule::parse(std::string_view input, std::string_view zone) {
    if (zone.empty() || zone.size() > 96) return "spec.timeZone must name an IANA time zone";
    const auto it = std::lower_bound(std::begin(kNameOffset), std::end(kNameOffset), zone,
        [](uint16_t start, std::string_view name) { return std::string_view(kZoneNames + start) < name; });
    if (it == std::end(kNameOffset) || zone != kZoneNames + *it) return "unknown spec.timeZone";
    rule_ = kRule[it - std::begin(kNameOffset)];
    if (input.empty() || input.size() > 256) return "spec.schedule must contain 1..256 characters";
    const auto start = input.find_first_not_of(spaces);
    if (start == input.npos) return "spec.schedule is required";
    input = input.substr(start, input.find_last_not_of(spaces) - start + 1);
    if (input == "@yearly" || input == "@annually") input = "0 0 1 1 *";
    else if (input == "@monthly") input = "0 0 1 * *";
    else if (input == "@weekly") input = "0 0 * * 0";
    else if (input == "@daily" || input == "@midnight") input = "0 0 * * *";
    else if (input == "@hourly") input = "0 * * * *";
    intersect_days_ = false;
    for (size_t i = 0; i < 5; ++i) {
        const auto space = input.find_first_of(spaces);
        if ((space == input.npos) != (i == 4)) return "spec.schedule requires five cron fields";
        if (!field_mask(input.substr(0, space), i, masks_[i], intersect_days_))
            return "invalid spec.schedule field " + std::to_string(i + 1);
        if (space != input.npos) input.remove_prefix(input.find_first_not_of(spaces, space));
    }
    if (intersect_days_) {
        // Rule out an impossible calendar date (e.g. February 31) without
        // rejecting leap days or a weekday alternative.
        constexpr unsigned days[] = {0, 31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
        for (unsigned month = 1; month <= 12; ++month)
            if ((masks_[3] & (1ULL << month)) && (masks_[2] & from_to(1, days[month]))) return {};
        return "spec.schedule has no possible calendar date";
    }
    return {};
}

bool CronSchedule::clock_supported(uint64_t unix_ms) {
    return unix_ms / minute_ms >= kFirstMinute && unix_ms / minute_ms < kEndMinute;
}

uint64_t CronSchedule::latest(uint64_t after_ms, uint64_t now_ms, bool& many) const {
    many = false;
    if (after_ms >= now_ms || !clock_supported(now_ms)) return 0;
    const auto first = std::max<int32_t>(kFirstMinute, static_cast<int32_t>(after_ms / minute_ms + 1));
    auto last = static_cast<int32_t>(now_ms / minute_ms);
    if (last < first) return 0;

    // Walk constant-offset intervals in reverse UTC order. A spring gap has
    // no instants; both occurrences of a repeated local minute are distinct.
    const auto begin = kRuleStart[rule_];
    size_t pos = begin;
    int32_t at = kFirstMinute;
    while (pos + 1 < kRuleStart[rule_ + 1]) {
        auto next = at + static_cast<int32_t>(kDelta[kSteps[pos + 1]]);
        if (next > last) break;
        at = next;
        ++pos;
    }
    uint64_t latest_ms = 0;
    unsigned matches = 0;
    while (last >= first) {
        const int offset = kOffset[kSteps[pos]];
        const auto lower = std::max(at, first) + offset, upper = last + offset;
        for (int day = upper / 1440; day >= lower / 1440; --day) {
            unsigned month, date;
            int year;
            civil_from_days(day, year, month, date);
            if (!(masks_[3] & (1ULL << month))) continue;
            const bool dom = masks_[2] & (1ULL << date);
            const bool dow = masks_[4] & (1ULL << ((day + 4) % 7));
            if (intersect_days_ ? !(dom && dow) : !(dom || dow)) continue;
            const unsigned lo = std::max<int32_t>(0, lower - day * 1440);
            const unsigned hi = std::min<int32_t>(1439, upper - day * 1440);
            uint64_t hours = masks_[1] & from_to(lo / 60, hi / 60);
            while (hours) {
                const unsigned hour = 63 - __builtin_clzll(hours);
                hours &= ~(1ULL << hour);
                const auto minutes = masks_[0] & from_to(hour == lo / 60 ? lo % 60 : 0, hour == hi / 60 ? hi % 60 : 59);
                if (!minutes) continue;
                if (!latest_ms) {
                    const auto minute = 63 - __builtin_clzll(minutes);
                    latest_ms = (day * 1440 - offset + hour * 60 + minute) * minute_ms;
                }
                matches += __builtin_popcountll(minutes);
                if (matches > 100) {
                    many = true;
                    return latest_ms;
                }
            }
        }
        if (pos == begin) break;
        last = at - 1;
        at -= static_cast<int32_t>(kDelta[kSteps[pos--]]);
    }
    return latest_ms;
}

std::string CronJobPolicy::parse(const JsonValue& doc) {
    const auto* spec = doc.get("spec");
    if (!spec || !spec->is_object()) return "spec is required";
    if (spec->get("timeZone") && !spec->get("timeZone")->is_string()) return "spec.timeZone must be a string";
    if (auto why = schedule.parse(spec->get_string("schedule"), spec->get_string("timeZone", "Etc/UTC")); !why.empty())
        return why;
    const auto policy = spec->get("concurrencyPolicy") ? spec->get_string("concurrencyPolicy") : "Allow";
    if (policy == "Allow") concurrency = Concurrency::Allow;
    else if (policy == "Forbid") concurrency = Concurrency::Forbid;
    else if (policy == "Replace") concurrency = Concurrency::Replace;
    else return "spec.concurrencyPolicy must be Allow, Forbid or Replace";
    if (const auto* v = spec->get("suspend"); v && !v->is_bool()) return "spec.suspend must be a boolean";
    suspended = spec->get_bool("suspend");
    deadline_ms = -1;
    if (const auto* v = spec->get("startingDeadlineSeconds")) {
        const auto seconds = spec->get_int("startingDeadlineSeconds", -1);
        if (seconds < 0 || seconds > 9007199254740991LL || static_cast<double>(seconds) != v->num_val)
            return "spec.startingDeadlineSeconds must be a non-negative integer";
        deadline_ms = seconds * 1000;
    }
    for (const auto* key : {"successfulJobsHistoryLimit", "failedJobsHistoryLimit"}) {
        if (const auto* v = spec->get(key); v && !valid_replica_count(*v))
            return std::string("spec.") + key + " must be a non-negative int32";
    }
    success_history = static_cast<uint32_t>(spec->get_int("successfulJobsHistoryLimit", 3));
    failure_history = static_cast<uint32_t>(spec->get_int("failedJobsHistoryLimit", 1));
    return {};
}

std::string prepare_cronjob(JsonValue& doc) {
    const auto* meta = doc.get("metadata");
    const auto name = meta ? meta->get_string("name") : "";
    if (!valid_namespace_name(name) || name.size() > 52)
        return "metadata.name must be a DNS label of at most 52 characters";
    CronJobPolicy policy;
    if (auto why = policy.parse(doc); !why.empty()) return why;
    auto* spec = doc.get_mut("spec");
    const auto* tmpl = spec->get("jobTemplate");
    if (!tmpl || !tmpl->is_object()) return "spec.jobTemplate is required";
    if (const auto* m = tmpl->get("metadata")) {
        if (!m->is_object()) return "spec.jobTemplate.metadata must be an object";
        for (const auto* field : {"labels", "annotations"}) {
            if (const auto* v = m->get(field); v && !v->is_object())
                return std::string("spec.jobTemplate.metadata.") + field + " must be an object";
        }
        if (m->get("finalizers") || m->get("ownerReferences"))
            return "spec.jobTemplate.metadata cannot set finalizers or ownerReferences";
    }
    JobPolicy job;
    if (auto why = job_policy(*tmpl, job); !why.empty()) return "spec.jobTemplate." + why;
    const auto* child = tmpl->get("spec");
    if (child->get("selector")) return "spec.jobTemplate.spec.selector is generated per Job";
    const auto* pod_meta = child->get("template")->get("metadata");
    if (pod_meta) {
        if (!pod_meta->is_object()) return "spec.jobTemplate.spec.template.metadata must be an object";
        if (const auto* labels = pod_meta->get("labels")) {
            if (!labels->is_object()) return "spec.jobTemplate.spec.template.metadata.labels must be an object";
            for (const auto* key : {"controller-uid", "job-name", "batch.kubernetes.io/controller-uid", "batch.kubernetes.io/job-name"})
                if (labels->get(key)) return std::string("spec.jobTemplate cannot set the generated Pod label ") + key;
        }
    }
    if (!spec->get("concurrencyPolicy")) spec->set("concurrencyPolicy", text("Allow"));
    if (!spec->get("suspend")) spec->set("suspend", JsonValue{JsonType::Boolean, false, 0, "", {}, {}});
    if (!spec->get("successfulJobsHistoryLimit"))
        spec->set("successfulJobsHistoryLimit", JsonValue{JsonType::Number, false, 3, "", {}, {}});
    if (!spec->get("failedJobsHistoryLimit"))
        spec->set("failedJobsHistoryLimit", JsonValue{JsonType::Number, false, 1, "", {}, {}});
    return {};
}

} // namespace kube32::models

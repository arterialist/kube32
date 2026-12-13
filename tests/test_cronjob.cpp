// Calendar boundaries and batch/v1 CronJob reconciliation with explicit clocks.
#include "api/route_handler.hpp"
#include "controller/workload_controller.hpp"
#include "mem/monotonic_arena.hpp"
#include "models/cronjob.hpp"
#include "storage/flash_log.hpp"

#include <cassert>
#include <cstdio>
#include <iostream>
#include <vector>

using namespace kube32;
using api::HttpMethod;
using models::JsonValue;

namespace {
uint64_t at(const char* time) {
    uint64_t result = 0;
    assert(models::parse_rfc3339(time, result));
    return result;
}

void calendar() {
    models::CronSchedule schedule;
    bool many = false;
    for (const char* bad : {"", " * *", "60 * * * *", "1 * * * 7", "0 24 1 2 *", "* * 0 * *", "* * * 13 *",
                            "* * 31 FEB *", "* * */0 * *", "0-6/1/2 * * * *", "0-1-2 * * * *", "6-1 * * * *",
                            "5,,8 * * * *", "0 * * * FRI,", "0 0 * * * *", "TZ=UTC * * * * *", "@weekly 0",
                            "* * * * 9223372036854775808", "* * * * /1", "0 * * jan-feb FRI-MON"})
        assert(!schedule.parse(bad).empty());
    assert(!schedule.parse("@hourly", "Not/A_Zone").empty());
    assert(!schedule.parse("@daily", "").empty());
    const auto base = at("2025-01-01T00:00:00Z");
    assert(schedule.parse(" *  *\t* * * ").empty());
    assert(schedule.latest(0, 0, many) == 0);
    assert(schedule.latest(base, base + 59999, many) == 0);
    assert(schedule.latest(base, base + 60000, many) == base + 60000 && !many);
    assert(schedule.latest(base, base + 100 * 60000, many) == base + 100 * 60000 && !many);
    assert(schedule.latest(base, base + 101 * 60000, many) == base + 101 * 60000 && many);
    assert(schedule.latest(base, base - 1, many) == 0 && !many);
    assert(schedule.parse("5,15-45/10 8-19 ? Jan,Jul mon-FRI", "Asia/Kuala_Lumpur").empty());
    assert(schedule.latest(base, at("2025-01-05T19:59:59Z"), many) == at("2025-01-03T11:45:00Z"));
    assert(schedule.parse("@yearly", "Asia/Kathmandu").empty());
    assert(schedule.latest(base, at("2026-01-01T01:00:01Z"), many) == at("2025-12-31T18:15:00Z"));
    assert(schedule.parse("0 0 29 feb *").empty());
    assert(schedule.latest(base, at("2028-03-01T00:00:00Z"), many) == at("2028-02-29T00:00:00Z"));
    assert(schedule.latest(at("2096-03-01T00:00:00Z"), at("2100-03-01T00:00:00Z"), many) == 0);
    assert(schedule.parse("0 0 15 * MON").empty());  // either restricted field matches
    assert(schedule.latest(base, at("2025-01-14T00:00:00Z"), many) == at("2025-01-13T00:00:00Z"));
    assert(schedule.latest(base, at("2025-01-15T00:00:00Z"), many) == at("2025-01-15T00:00:00Z"));
    assert(schedule.parse("30 2 * * *", "America/New_York").empty());
    assert(schedule.latest(at("2025-03-09T00:00:00Z"), at("2025-03-09T23:59:59Z"), many) == 0);
    assert(schedule.parse("30 1 * * *", "America/New_York").empty());
    const auto first = at("2025-11-02T05:30:00Z");
    assert(schedule.latest(first - 1, first, many) == first);
    assert(schedule.latest(first, first + 3600000, many) == first + 3600000);
    // Lord Howe's fold is thirty minutes.
    assert(schedule.parse("45 1 * * *", "Australia/Lord_Howe").empty());
    const auto fold = at("2025-04-05T14:45:00Z");
    assert(schedule.latest(fold - 1, fold, many) == fold);
    assert(schedule.latest(fold, fold + 1800000, many) == fold + 1800000);
    assert(schedule.parse("0 0 1 * *", "Pacific/Kiritimati").empty());
    assert(schedule.latest(0, at("2020-01-31T10:00:00Z"), many) == at("2020-01-31T10:00:00Z"));
    assert(!models::CronSchedule::clock_supported(at("2101-01-01T00:00:00Z")));
}
const auto base = at("2026-01-01T00:00:00Z");
const std::string batch = "/apis/batch/v1/namespaces/default/";
const std::string schedules = batch + "cronjobs", target = schedules + "/sample";
const std::string root = "/registry/cronjobs/default/sample";
const std::string jobs = "/registry/jobs/default/", pods = "/registry/pods/default/";
constexpr uint64_t minute = 60000;

JsonValue parse(const std::string& body) {
    JsonValue doc;
    std::string err;
    assert(models::parse_json(body, doc, err));
    return doc;
}

struct Flash : storage::RamFlashRegion {
    Flash() : RamFlashRegion(64 * 4096) {}
    Flash* cut{nullptr};
    int fail_after{-1};
    bool sync() override {
        if (fail_after == 0) return false;
        if (fail_after > 0) --fail_after;
        if (cut) {
            cut->bytes() = bytes();
            cut = nullptr;
        }
        return RamFlashRegion::sync();
    }
};

std::unique_ptr<storage::Store> open_store(Flash* region) {
    storage::StoreOptions opts;
    opts.enable_flash_persistence = region != nullptr;
    opts.flash_region = region;
    auto store = storage::create_radix_store(opts);
    assert(store->recover().ok());
    return store;
}

struct Cluster {
    std::unique_ptr<storage::Store> store;
    api::RouteHandler api;
    controller::WorkloadController controller;
    explicit Cluster(Flash* flash = nullptr) : store(open_store(flash)), api(*store), controller(*store) {}

    api::HttpResponse call(HttpMethod method, const std::string& url, const std::string& body = "") {
        mem::MonotonicArena arena;
        api::HttpRequest req;
        req.method = method;
        api::normalize_uri(url, req.path, req.query_string);
        req.content_type = "application/merge-patch+json";
        req.body = body;
        return api.handle_request(req, arena);
    }
    JsonValue get(const std::string& key = root) {
        std::string body;
        assert(store->get(key, body).ok());
        return parse(body);
    }
    JsonValue status() { return *get().get("status"); }
    std::vector<JsonValue> list(const std::string& prefix) {
        std::vector<JsonValue> out;
        assert(store->visit(prefix, [&](const std::string&, const std::string& body) {
            out.push_back(parse(body));
            return true;
        }).ok());
        return out;
    }
    bool event(const std::string& reason) {
        for (auto& e : list("/registry/events/default/")) if (e.get_string("reason") == reason) return true;
        return false;
    }
    static std::string spec() {
        return R"({"metadata":{"name":"sample","uid":"fake"},"status":{"active":[{}]},
            "spec":{"schedule":"* * * * *","jobTemplate":{"metadata":{"labels":{"app":"sample"},"annotations":{"a":"b"}},
            "spec":{"backoffLimit":0,"template":{"spec":{"restartPolicy":"Never",
            "containers":[{"name":"sensor","image":"wasm://embedded/echo:v1"}]}}}}}})";
    }
    std::string create(uint64_t start = base) {
        assert(call(HttpMethod::Post, schedules, spec()).status_code == 201);
        auto doc = get();
        assert(!doc.get("status"));
        auto* meta = doc.get_mut("metadata");
        assert(meta->get_string("uid") != "fake");
        if (start) meta->set("creationTimestamp", parse("\"" + models::format_rfc3339(start) + "\""));
        else meta->remove("creationTimestamp");
        assert(store->put(root, doc.to_string(), true).ok());
        return meta->get_string("uid");
    }
    int patch(const std::string& body) {
        return call(HttpMethod::Patch, target, R"({"spec":{)" + body + "}}").status_code;
    }
    void tick(uint64_t delta) { controller.reconcile_at(delta, base + delta); }
    void finish(const char* phase) {
        auto group = list(pods);
        unsigned count = 0;
        for (auto& p : group) {
            if (p.get("status")->get_string("phase") != "Pending") continue;
            p.set("status", parse(std::string(R"({"phase":")") + phase + R"("})"));
            assert(store->put(pods + p.get("metadata")->get_string("name"), p.to_string(), true).ok());
            ++count;
        }
        assert(count == 1);
    }
};

void admission() {
    Cluster c;
    assert(c.call(HttpMethod::Post, schedules + "?dryRun=All", c.spec()).status_code == 201);
    assert(c.call(HttpMethod::Get, target).status_code == 404);
    auto long_name = parse(c.spec());
    long_name.get_mut("metadata")->set("name", parse("\"" + std::string(53, 'a') + "\""));
    assert(c.call(HttpMethod::Post, schedules, long_name.to_string()).status_code == 422);
    c.create();
    const auto doc = c.get();
    assert(doc.get("spec")->get_string("concurrencyPolicy") == "Allow");
    assert(doc.get("spec")->get_int("successfulJobsHistoryLimit") == 3);
    assert(doc.get("spec")->get_int("failedJobsHistoryLimit") == 1);
    for (auto fields : {R"("schedule":"@never")", R"("schedule":4)", R"("timeZone":"Local")", R"("timeZone":123)",
                        R"("concurrencyPolicy":"Skip")", R"("suspend":0)", R"("startingDeadlineSeconds":-1)",
                        R"("startingDeadlineSeconds":1.5)", R"("startingDeadlineSeconds":1e25)",
                        R"("successfulJobsHistoryLimit":"0")", R"("failedJobsHistoryLimit":2147483648)",
                        R"("jobTemplate":null)", R"("jobTemplate":{"metadata":{"ownerReferences":[]}})",
                        R"("jobTemplate":{"spec":{"selector":{}}})", R"("jobTemplate":{"spec":{"completions":-1}})",
                        R"("jobTemplate":{"spec":{"template":{"spec":{"restartPolicy":"Always"}}}})",
                        R"("jobTemplate":{"spec":{"template":{"spec":{"containers":[]}}}})"}) {
        assert(c.patch(fields) == 422);
    }
    assert(c.call(HttpMethod::Patch, target + "/status", "{}").status_code == 405);
    assert(c.call(HttpMethod::Delete, target + "/status").status_code == 405);
    assert(c.call(HttpMethod::Patch, target, R"({"status":{"active":[{}]}})").status_code == 200);
    assert(!c.get().get("status"));
    c.tick(0);
    assert(c.call(HttpMethod::Get, target + "/status").status_code == 200);
    assert(parse(c.call(HttpMethod::Get, "/apis/batch/v1/cronjobs").body).get("items")->items().size() == 1);
}
void clock_and_catchup() {
    Cluster c;
    auto uid = c.create(0);
    c.controller.reconcile_at(0, 0);
    assert(c.event("WaitingForClock") && c.list(jobs).empty());
    c.tick(1000);
    assert(c.get().get("metadata")->get_string("creationTimestamp") == models::format_rfc3339(base + 1000));
    assert(c.list(jobs).empty());
    c.tick(minute);
    const auto children = c.list(jobs);
    assert(children.size() == 1 && c.list(pods).size() == 1);
    const auto& meta = *children[0].get("metadata");
    const auto& ref = meta.get("ownerReferences")->items().at(0);
    assert(ref.get_string("uid") == uid && ref.get_bool("controller") && ref.get_string("kind") == "CronJob");
    assert(meta.get("labels")->get_string("app") == "sample" && meta.get("annotations")->get_string("a") == "b");
    assert(meta.get("annotations")->get_string(models::kCronScheduled) == "2026-01-01T00:01:00Z");
    assert(c.status().get_string("lastScheduleTime") == "2026-01-01T00:01:00Z");
    assert(c.status().get("active")->items().at(0).get_string("uid") == meta.get_string("uid"));
    c.controller.reconcile_at(minute + 1, base - minute);
    c.tick(minute + 1000);
    assert(c.list(jobs).size() == 1);
    const auto rev = c.store->current_version();
    for (int i = 0; i < 20; ++i) c.tick(minute + 2000 + i);
    assert(c.store->current_version() == rev);
    assert(c.patch(R"("suspend":true)") == 200);
    c.tick(102 * minute);
    assert(c.list(jobs).size() == 1 && c.status().get("active")->items().size() == 1);
    assert(c.patch(R"("suspend":false,"jobTemplate":{"metadata":{"labels":{"app":"new"}}})") == 200);
    c.tick(102 * minute + 5000);
    assert(c.event("TooManyMissedTimes"));
    assert(c.list(jobs).size() == 2 && c.status().get("active")->items().size() == 2);
    assert(c.status().get_string("lastScheduleTime") == "2026-01-01T01:42:00Z");
    assert(c.list(jobs)[0].get("metadata")->get("labels")->get_string("app") == "sample");
    assert(c.list(jobs)[1].get("metadata")->get("labels")->get_string("app") == "new");

    Cluster deadline;
    deadline.create();
    assert(deadline.patch(R"("startingDeadlineSeconds":5)") == 200);
    deadline.tick(minute + 5001);
    assert(deadline.list(jobs).empty());
    deadline.tick(2 * minute + 5000);
    assert(deadline.list(jobs).size() == 1);
    assert(deadline.patch(R"("startingDeadlineSeconds":0)") == 200);
    deadline.tick(3 * minute + 1);
    assert(deadline.list(jobs).size() == 1);
    deadline.tick(4 * minute);
    assert(deadline.list(jobs).size() == 2);
}

void concurrency() {
    Cluster c;
    c.create();
    assert(c.patch(R"("concurrencyPolicy":"Forbid")") == 200);
    c.tick(minute);
    c.tick(2 * minute);
    assert(c.list(jobs).size() == 1 && c.list(pods).size() == 1);
    c.finish("Succeeded");
    c.tick(2 * minute + 1000);
    c.tick(2 * minute + 2000);
    assert(c.list(jobs).size() == 2);
    assert(c.status().get_string("lastSuccessfulTime") == "2026-01-01T00:02:01Z");
    assert(c.status().get_string("lastScheduleTime") == "2026-01-01T00:02:00Z");
    assert(c.status().get("active")->items().size() == 1);
    auto active = c.status().get("active")->items().at(0).get_string("name");
    assert(c.patch(R"("concurrencyPolicy":"Replace")") == 200);
    c.tick(3 * minute);
    assert(c.list(jobs).size() == 2 && c.list(pods).size() == 2);
    assert(c.status().get("active")->items().size() == 1);
    assert(c.call(HttpMethod::Get, batch + "jobs/" + active).status_code == 404);
    // A preexisting, unrelated Job with the next name must not be adopted,
    // overwritten, or cause cancellation of the currently active run.
    auto other = *c.get().get("spec")->get("jobTemplate");
    const std::string collision = "sample-" + std::to_string(base / minute + 4);
    other.get_mut("metadata")->set("name", parse("\"" + collision + "\""));
    assert(c.call(HttpMethod::Post, batch + "jobs", other.to_string()).status_code == 201);
    auto before = c.status();
    c.tick(4 * minute);
    assert(c.list(jobs).size() == 3 && c.event("FailedCreate"));
    assert(models::json_equal(before, c.status()));
    assert(c.call(HttpMethod::Delete, target).status_code == 200);
    c.create(base + 4 * minute);
    c.tick(4 * minute + 1);
    c.tick(4 * minute + 2);
    assert(c.list(jobs).size() == 1 && c.list(pods).size() == 1);
    assert(c.list(jobs)[0].get("metadata")->get_string("name") == collision);
    assert(c.status().get("active")->items().empty());
}
void retention() {
    Cluster c;
    c.create();
    assert(c.patch(R"("successfulJobsHistoryLimit":1,"failedJobsHistoryLimit":1)") == 200);
    for (int i = 1; i <= 4; ++i) {
        c.tick(i * minute);
        c.finish(i % 2 == 1 ? "Succeeded" : "Failed");
        c.tick(i * minute + 1000);
        c.tick(i * minute + 2000);
        assert(c.status().get("active")->items().empty());
        assert(c.list(jobs).size() == (i == 1 ? 1u : 2u));
    }
    auto history = c.list(jobs);
    assert(history[0].get("metadata")->get_string("creationTimestamp") == "2026-01-01T00:03:00Z");
    assert(history[1].get("metadata")->get_string("creationTimestamp") == "2026-01-01T00:04:00Z");
    assert(c.status().get_string("lastSuccessfulTime") == "2026-01-01T00:03:01Z");
    assert(c.patch(R"("successfulJobsHistoryLimit":0,"failedJobsHistoryLimit":0)") == 200);
    c.tick(4 * minute + 3000);
    assert(c.list(jobs).empty() && c.list(pods).empty());
    c.tick(4 * minute + 4000);
    assert(c.list(jobs).empty());
    assert(c.patch(R"("successfulJobsHistoryLimit":1,"jobTemplate":{"spec":{"ttlSecondsAfterFinished":0}})") == 200);
    c.tick(5 * minute);
    c.finish("Succeeded");
    c.tick(5 * minute + 1000);
    c.tick(5 * minute + 2000);
    assert(c.list(jobs).empty() && c.list(pods).empty());
    assert(c.status().get_string("lastSuccessfulTime") == "2026-01-01T00:05:01Z");
}

void durability() {
    Flash original, cut;
    std::string uid;
    {
        Cluster c(&original);
        c.create();
        c.tick(0);
        assert(c.store->commit().ok());
        // Copy the flash image immediately after the first sync. The
        // controller has created a Job but has not written parent status.
        original.cut = &cut;
        c.tick(minute);
        assert(!original.cut && c.list(jobs).size() == 1 && c.list(pods).size() == 1);
        uid = c.list(jobs)[0].get("metadata")->get_string("uid");
    }
    {
        Cluster c(&cut);
        assert(c.list(jobs).size() == 1 && c.list(pods).empty());
        assert(!c.status().get("lastScheduleTime"));
        c.tick(minute + 2000);
        assert(c.list(jobs).size() == 1 && c.list(pods).size() == 1);
        assert(c.status().get("active")->items().at(0).get_string("uid") == uid);
        assert(c.status().get_string("lastScheduleTime") == "2026-01-01T00:01:00Z");
        assert(c.patch(R"("successfulJobsHistoryLimit":0)") == 200);
        c.finish("Succeeded");
        c.tick(minute + 3000);
        c.tick(minute + 4000);
        assert(c.list(jobs).empty() && c.list(pods).empty());
        assert(c.store->commit().ok());
    }
    Cluster recovered(&cut);
    recovered.tick(minute + 5000);
    assert(recovered.list(jobs).empty() && recovered.list(pods).empty());
    assert(recovered.status().get_string("lastSuccessfulTime") == "2026-01-01T00:01:03Z");

    // Refuse the Job sync and the parent sync separately. Neither case
    // may start a Pod before the write has been retried successfully.
    for (int failed : {0, 1}) {
        Flash flash;
        Cluster c(&flash);
        c.create();
        c.tick(0);
        flash.fail_after = failed;
        c.tick(minute);
        c.tick(minute + 100);
        assert(c.list(jobs).size() == 1 && c.list(pods).empty());
        flash.fail_after = -1;
        c.tick(minute + 200);
        assert(c.list(jobs).size() == 1 && c.list(pods).size() == 1);
        assert(c.status().get_string("lastScheduleTime") == "2026-01-01T00:01:00Z");
    }
}
// Independent reference cases from Python's zoneinfo over the same TZif
// release. Check both forms of the day field and the exclusive lower bound.
void samples() {
    std::ios::sync_with_stdio(false);
    std::cin.tie(nullptr);
    std::string zone;
    uint64_t utc;
    int m, h, day, month, weekday;
    size_t count = 0;
    while (std::cin >> zone >> utc >> m >> h >> day >> month >> weekday) {
        for (bool use_weekday : {false, true}) {
            char expr[64];
            if (use_weekday) std::snprintf(expr, sizeof expr, "%d %d * %d %d", m, h, month, weekday);
            else std::snprintf(expr, sizeof expr, "%d %d %d %d *", m, h, day, month);
            bool many = false;
            const auto instant = utc * minute;
            models::CronSchedule schedule;
            if (!schedule.parse(expr, zone).empty() || schedule.latest(instant - 1, instant, many) != instant ||
                many || schedule.latest(instant, instant + minute, many)) {
                std::cerr << zone << " " << models::format_rfc3339(instant) << " " << expr << "\n";
                std::abort();
            }
        }
        ++count;
    }
    assert(std::cin.eof() && count);
    std::cout << count << " time zone cases passed\n";
}
} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--samples") {
        samples();
        return 0;
    }
    calendar();
    admission();
    clock_and_catchup();
    concurrency();
    retention();
    durability();
    std::cout << "CronJobs passed\n";
}

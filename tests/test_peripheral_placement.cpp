// Board placement contracts shared by the scheduler and the kubelet.
#include "api/route_handler.hpp"
#include "embedded/embedded_blobs.hpp"
#include "hal/capability_firewall.hpp"
#include "kubelet/node_status_reporter.hpp"
#include "mem/monotonic_arena.hpp"
#include "models/peripherals.hpp"
#include "scheduler/scheduler.hpp"

#include <atomic>
#include <cassert>
#include <iostream>
#include <thread>

using namespace kube32;

namespace {

using Inventory = models::PeripheralInventory;
const std::string pin = R"("esp32.io/gpio-2":"1")";
const std::string input = R"("esp.io/gpio-input-2":1)";
const std::string channel = R"("esp.io/adc1-channel-1":1)";
const std::string bus = R"("esp32.io/i2c-bus-0":"1")";
const std::string sensor = R"("kube32.io/i2c-device":"bus=0,addr=0x44")";

models::JsonValue parse(const std::string& text) {
    models::JsonValue doc;
    std::string why;
    if (!models::parse_json(text, doc, why)) {
        std::cerr << why << ": " << text << std::endl;
        assert(false);
    }
    return doc;
}

std::string pod(const std::string& name, const std::string& resources, const std::string& annotations = "") {
    return R"({"metadata":{"name":")" + name + R"(","namespace":"default","annotations":{)" + annotations +
           R"(}},"spec":{"containers":[{"name":"echo","image":"wasm://embedded/echo:v1","resources":{"requests":{)" +
           resources + "}}}]}}";
}

struct Cluster {
    std::unique_ptr<storage::Store> store = storage::create_radix_store(storage::StoreOptions{"", false});
    std::unique_ptr<scheduler::Scheduler> scheduler = scheduler::create_scheduler(*store);
    hal::CapabilityFirewall& board = hal::CapabilityFirewall::instance();
    Cluster() { board.reset(); }
    ~Cluster() { board.reset(); }

    std::string node(const std::string& name = "a") {
        kubelet::NodeStatusReporter reporter(name, "127.0.0.1");
        auto t = reporter.collect_telemetry();
        t.ready = true;
        t.memory_capacity_bytes = t.memory_allocatable_bytes = 1024 * 1024;
        auto json = reporter.build_registration_json(t);
        assert(store->put("/registry/nodes/" + name, json, true).ok());
        return json;
    }
    scheduler::ScheduleResult place(const std::string& resources, const std::string& annotations = "") {
        return scheduler->pick_node(pod("incoming", resources, annotations), "");
    }
    std::string bind(const std::string& name, const std::string& resources, const std::string& annotations = "") {
        auto manifest = pod(name, resources, annotations);
        assert(scheduler->create_pod("/registry/pods/default/" + name, manifest).ok());
        return parse(manifest).get("spec")->get_string("nodeName");
    }
};

void profile_and_pad_map() {
    Cluster c;
    hal::BoardProfile profile;
    profile.reserved_gpio_mask = 1ULL << 2;
    profile.input_only_gpio_mask = 1ULL << 5;
    profile.i2c_bus_mask = 2;
    profile.i2c_fixed_mask = 2;
    profile.uart_port_mask = 0;
    c.board.set_board_profile(profile);
    const auto node = parse(c.node());
    const auto text = node.get("metadata")->get("annotations")->get_string(models::kFreePeripherals);
    Inventory inventory;
    assert(inventory.decode(text));
    assert(!(inventory.gpio & 4) && !(inventory.adc & 2) && inventory.i2c == 2 && !inventory.uart);
    assert(inventory.pins[Inventory::kI2c + 2] == Inventory::kFixed);
    char buffer[Inventory::kEncodedBytes];
    assert(std::string(buffer, inventory.encode(buffer)) == text);
    assert(!inventory.decode(text.substr(1)) && !inventory.decode(text + "0") && !inventory.decode("1//"));
    assert(!c.place(pin).scheduled && !c.place(input).scheduled && !c.place(channel).scheduled);
    assert(!c.place(bus).scheduled && !c.place(R"("esp32.io/uart-1":"1")").scheduled);
    assert(c.place(R"("esp32.io/i2c-bus-1":"1")").scheduled);
    assert(!c.place(R"("esp32.io/i2c-bus-1":"1")", R"("kube32.io/i2c-bus-1":"sda=4,scl=7")").scheduled);
    assert(!c.place(R"("esp32.io/gpio-5":"1")").scheduled);
    assert(c.place(R"("esp32.io/gpio-input-5":"1")").scheduled);
    assert(c.place(R"("esp32.io/gpio-input-0":"1")").scheduled);
    assert(!c.place(R"("esp32.io/gpio-0":"1")").scheduled);

    // Another board has the same GPIO count but a different pin map.
    profile.reserved_gpio_mask = 1ULL << 3;
    c.board.set_board_profile(profile);
    c.node("b");
    assert(c.place(pin).target_node == "b");
    assert(c.place(channel).target_node == "b");
    assert(c.bind("first", input) == "b");
    assert(!c.place(pin).scheduled && !c.place(input).scheduled && !c.place(channel).scheduled);
}

void bound_and_reported() {
    Cluster c;
    c.node();
    assert(c.bind("owner", pin) == "a");
    assert(!c.place(channel).scheduled && !c.place(input).scheduled);
    // A label write advances the Node revision, even though its hardware
    // report predates this reservation. The named claim still counts.
    const auto key = "/registry/pods/default/owner";
    auto running = parse(pod("owner", pin));
    running.get_mut("spec")->set("nodeName", parse(R"("a")"));
    running.set("status", parse(R"({"phase":"Running","containerStatuses":[{"state":{"running":{}}}]})"));
    assert(c.store->put(key, running.to_string(), true).ok());
    c.node();
    assert(!c.place(pin).scheduled);
    running.get_mut("metadata")->set("deletionTimestamp", parse(R"("2026-01-01T00:00:00Z")"));
    assert(c.store->put(key, running.to_string(), true).ok());
    assert(!c.place(channel).scheduled);
    running.set("status", parse(R"({"phase":"Succeeded"})"));
    assert(c.store->put(key, running.to_string(), true).ok());
    assert(c.place(pin).scheduled);

    // Live grants outside the API (or a kubelet finishing a deletion)
    // are absent from the free mask even without a Pod in the store.
    std::string error;
    assert(c.board.register_pod("local", pod("local", channel), error));
    c.node();
    assert(c.place(pin).failure_reason.find("esp32.io/gpio-2") != std::string::npos);
    assert(!c.place(channel).scheduled);
    c.board.unregister_pod("local");
    c.node();
    assert(c.place(pin).scheduled);
}

void bus_routes_and_shared_devices() {
    Cluster c;
    c.node();
    assert(c.bind("sensor", "", sensor) == "a");
    assert(!c.place("", sensor).scheduled);
    assert(!c.place(bus).scheduled);
    assert(!c.place(R"("esp.io/gpio-8":"1")").scheduled);
    assert(c.place("", R"("kube32.io/i2c-device":"bus=0,addr=0x45")").scheduled);
    assert(c.bind("mux", "", R"("kube32.io/i2c-device":"bus=0,addr=0x44,mux=0x70:1")") == "a");
    assert(!c.place("", R"("kube32.io/i2c-device":"bus=0,addr=0x44,mux=0x70:1")").scheduled);
    assert(c.place("", R"("kube32.io/i2c-device":"bus=0,addr=0x44,mux=0x70:2")").scheduled);
    assert(c.bind("uart", R"("esp.io/uart-1":1)", R"("kube32.io/uart-1":"tx=2,rx=3")") == "a");
    assert(!c.place(pin).scheduled && !c.place(channel).scheduled && !c.place(R"("esp32.io/uart-1":1)").scheduled);
    assert(!c.place(R"("esp32.io/rmt-rx":1)", R"("kube32.io/rmt-rx":"pin=3")").scheduled);
    assert(c.bind("ir", R"("esp.io/rmt-tx":1)", R"("kube32.io/rmt-tx":"pin=4,carrier=38000")") == "a");
    assert(!c.place(R"("esp.io/gpio-input-4":1)").scheduled);
    c.node("b");
    assert(c.bind("scanner", bus, R"("kube32.io/i2c-bus-0":"sda=10,scl=11")") == "b");
    assert(!c.place("", sensor).scheduled);
    assert(c.place(R"("esp32.io/gpio-8":1)").target_node == "b");
    assert(c.place(R"("esp32.io/gpio-10":1)").target_node == "a");
}

void later_pod_write_does_not_reserve_twice() {
    Cluster c;
    hal::BoardProfile profile;
    profile.reserved_gpio_mask = ~((1ULL << 2) | (1ULL << 3));
    c.board.set_board_profile(profile);
    c.node();
    assert(c.bind("owner", pin) == "a");
    const auto key = "/registry/pods/default/owner";
    std::string saved, why;
    assert(c.store->get(key, saved).ok());
    assert(c.board.register_pod("owner", saved, why));
    c.node();
    // The kubelet has already reported GPIO 2 as allocated. Rewriting the
    // Pod must not then consume GPIO 3, the board's one remaining pin.
    assert(c.store->put(key, saved, true).ok());
    assert(c.place(R"("esp.io/gpio-3":1)").scheduled);
    assert(c.place(R"("esp.io/gpio":1)").scheduled);
    assert(!c.place(pin).scheduled && !c.place(R"("esp.io/gpio":2)").scheduled);
}

void mixed_versions_and_validation() {
    Cluster c;
    const auto old = R"({"metadata":{"name":"a"},"status":{"conditions":[{"type":"Ready","status":"True"}],
        "allocatable":{"memory":"512Ki","esp32.io/gpio":"3"}}})";
    assert(c.store->put("/registry/nodes/a", old, true).ok());
    assert(c.bind("first", pin) == "a");
    assert(!c.place(input).scheduled);
    assert(c.place(R"("esp.io/gpio-3":1)").scheduled);
    assert(c.place(R"("esp.io/gpio-2":0)").scheduled);

    auto bad_node = parse(c.node());
    bad_node.get_mut("metadata")->get_mut("annotations")->set(models::kFreePeripherals, parse(R"("1/not-valid")"));
    assert(c.store->put("/registry/nodes/a", bad_node.to_string(), true).ok());
    assert(!c.place(R"("esp.io/gpio-3":1)").scheduled);
    assert(c.place("").scheduled);
    api::RouteHandler api(*c.store, c.scheduler.get());
    for (const auto* key : {R"("esp.io/gpio-72":"1")", R"("esp32.io/gpio-1junk":1)", R"("esp.io/adc1-channel--1":"1")",
                            R"("esp32.io/uart-0":1)", R"("esp.io/i2c-bus-0":2)", R"("esp32.io/gpio":0.1)",
                            R"("esp32.io/gpio":"3m")", R"("esp32.io/gpio":1,"esp.io/gpio":1)", R"("esp.io/rmt-rx":-1)"}) {
        mem::MonotonicArena arena;
        api::HttpRequest req;
        req.method = api::HttpMethod::Post;
        req.path = "/api/v1/namespaces/default/pods";
        req.body = pod("bad", key);
        const auto response = api.handle_request(req, arena);
        assert(response.status_code == 422 && response.body.find("resources") != std::string::npos);
    }
}

void concurrent_claims() {
    Cluster c;
    c.node();
    c.node("b");
    std::atomic<int> a{0}, b{0}, pending{0};
    std::thread threads[8];
    for (int i = 0; i < 8; ++i) {
        threads[i] = std::thread([&, i] {
            auto name = c.bind("same-" + std::to_string(i), i % 2 ? channel : pin);
            if (name == "a") ++a;
            else if (name == "b") ++b;
            else { assert(name.empty()); ++pending; }
        });
    }
    for (auto& t : threads) t.join();
    assert(a == 1 && b == 1 && pending == 6);
}

} // namespace

int main() {
    size_t n = 0;
    const auto* images = embedded::images(n);
    runtime::ImageRegistry::instance().add_all(images, n);
    profile_and_pad_map();
    bound_and_reported();
    bus_routes_and_shared_devices();
    later_pod_write_does_not_reserve_twice();
    mixed_versions_and_validation();
    concurrent_claims();
    std::cout << "Peripheral placement tests passed" << std::endl;
}

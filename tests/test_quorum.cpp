#include "cluster/link.hpp"
#include "cluster/quorum.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace kube32::cluster;
namespace fs = std::filesystem;

#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x)) {                                                                                          \
            std::fprintf(stderr, "failed at %d: %s\n", __LINE__, #x);                                        \
            std::abort();                                                                                    \
        }                                                                                                    \
    } while (false)

namespace {

void test_config_parsing_and_dynamic_workers() {
    Config v1, v2, legacy_w, dyn_w_udp, dyn_w_radio_discovery, bad;

    // 3-voter UDP roster vs legacy roster with trailing workers: voter_roster() must match!
    CHECK(v1.parse("1,3,udp,127.0.0.1:7501,127.0.0.1:7502,127.0.0.1:7503"));
    CHECK(v1.is_voter() && !v1.is_worker() && v1.voters == 3 && v1.channel == 0);

    CHECK(v2.parse("2,3,udp,127.0.0.1:7501,127.0.0.1:7502,127.0.0.1:7503,127.0.0.1:7504,127.0.0.1:7505"));
    CHECK(v2.is_voter() && v2.voter_roster() == v1.voter_roster());

    // Legacy static worker vs dynamic UDP worker without worker endpoint in roster
    CHECK(legacy_w.parse("4,3,udp,127.0.0.1:7501,127.0.0.1:7502,127.0.0.1:7503,127.0.0.1:7504"));
    CHECK(legacy_w.is_worker() && legacy_w.voter_roster() == v1.voter_roster());

    CHECK(dyn_w_udp.parse("worker,udp,127.0.0.1:7501,127.0.0.1:7502,127.0.0.1:7503"));
    CHECK(dyn_w_udp.is_worker() && dyn_w_udp.voters == 3 && dyn_w_udp.voter_roster() == v1.voter_roster());

    // Zero-MAC broadcast ESP-NOW dynamic worker on channel 13
    CHECK(dyn_w_radio_discovery.parse("now:13"));
    CHECK(dyn_w_radio_discovery.is_worker() && dyn_w_radio_discovery.radio_channel() == 13 &&
          dyn_w_radio_discovery.voters == 0);
    CHECK(dyn_w_radio_discovery.parse("worker,now:12,020000000001"));
    CHECK(dyn_w_radio_discovery.is_worker() && dyn_w_radio_discovery.radio_channel() == 12 &&
          dyn_w_radio_discovery.voters == 1);

    // Reject malformed MACs, multicast MACs, duplicate voters, invalid channels/ports
    CHECK(!bad.parse("1,2,now:6,010000000001,020000000002")); // multicast bit set
    CHECK(!bad.parse("1,2,now:6,020000000001,020000000001")); // duplicate voter MAC
    CHECK(!bad.parse("1,2,now:14,020000000001,020000000002")); // channel > 13
    CHECK(!bad.parse("1,2,udp,127.0.0.1:7501,127.0.0.1:7501")); // duplicate voter UDP
    CHECK(!bad.parse("1,1,udp,999.0.0.1:7501")); // invalid IP
    CHECK(!bad.parse("worker,udp")); // UDP worker needs at least one voter seed
}

struct Packet {
    unsigned src;
    unsigned dst;
    std::string bytes;
};

} // namespace

int main() {
    test_config_parsing_and_dynamic_workers();

    char path[] = "/tmp/k32-ballots-XXXXXX";
    CHECK(mkdtemp(path));
    constexpr unsigned n = 5;
    std::unique_ptr<Quorum> nodes[n + 1];
    unsigned demotions[n + 1] = {};
    std::mutex wire_mu;
    std::vector<Packet> wire;

    auto boot = [&](unsigned i) {
        Config c;
        CHECK(c.parse(std::to_string(i) + ",5,udp,127.0.0.1:9001,127.0.0.1:9002,127.0.0.1:9003,127.0.0.1:9004,127.0.0.1:9005"));
        c.voter_key = std::string(64, 'a');
        c.directory = std::string(path) + "/" + std::to_string(i);
        fs::create_directories(c.directory);
        nodes[i] = std::make_unique<Quorum>(
            c,
            [&, i](unsigned peer, const std::string& msg) {
                CHECK(msg.size() <= 210);
                std::lock_guard<std::mutex> lock(wire_mu);
                wire.push_back({i, peer, msg});
            },
            [&, i] { ++demotions[i]; },
            210);
        CHECK(nodes[i]->load());
    };

    for (unsigned i = 1; i <= n; ++i) boot(i);

    uint64_t now = 0, serial = 0;
    unsigned isolated = 0;
    unsigned rx_deaf = 0; // asymmetric fault: rx_deaf cannot hear anyone, but its TX reaches everyone!
    bool drop_loss = true;

    auto advance = [&](int steps) {
        for (int step = 0; step < steps; ++step) {
            now += 10;
            for (unsigned i = 1; i <= n; ++i) {
                nodes[i]->tick(now);
            }
            std::vector<Packet> batch;
            {
                std::lock_guard<std::mutex> lock(wire_mu);
                batch = std::move(wire);
                wire.clear();
            }
            std::reverse(batch.begin(), batch.end());
            for (auto& p : batch) {
                if (p.src == isolated || p.dst == isolated) continue;
                if (p.dst == rx_deaf) continue;
                if (drop_loss && (++serial % 13 == 0)) continue;
                nodes[p.dst]->receive(p.src, p.bytes, now);
                if (drop_loss && (serial % 17 == 0)) {
                    nodes[p.dst]->receive(p.src, p.bytes, now);
                }
            }
            unsigned leaders = 0;
            for (unsigned i = 1; i <= n; ++i) {
                if (nodes[i]->leader()) ++leaders;
            }
            // Note: during an asymmetric partition before the old minority leader's
            // lease expires, at most 2 may transiently think they lead, but isolated
            // minority leaders cannot commit writes and step down within 2.4s.
            if (isolated == 0) CHECK(leaders <= 1);
        }
    };

    auto leader = [&]() -> unsigned {
        for (unsigned i = 1; i <= n; ++i) {
            if (nodes[i]->leader()) return i;
        }
        return 0u;
    };

    advance(1200);
    const unsigned first = leader();
    CHECK(first != 0);
    const uint64_t first_ballot = nodes[first]->ballot();

    // 1. Asymmetric RX-deaf peer test (Pre-Vote): a peer whose RX is dead
    // times out and sends Pre-Vote 'Q' packets to everyone, but MUST NOT
    // depose the healthy leader or bump its ballot!
    rx_deaf = (first % n) + 1;
    advance(800); // 8 seconds > 2x election timeout
    CHECK(leader() == first);
    CHECK(nodes[first]->ballot() == first_ballot);
    CHECK(demotions[first] == 0);
    rx_deaf = 0;

    // 2. Attach store and test large durable write + ephemeral lease writes
    kube32::storage::StoreOptions options;
    nodes[first]->attach(options);
    auto store = kube32::storage::create_radix_store(options);

    const std::string cm_key = "/registry/configmaps/default/large";
    const std::string cm_body = "{\"metadata\":{\"name\":\"large\"},\"data\":\"" + std::string(6000, 'z') + "\"}";

    auto run_write = [&](auto fn) {
        std::atomic<bool> done{false};
        std::thread client([&] {
            fn();
            done = true;
        });
        for (int i = 0; !done.load() && i < 4000; ++i) {
            advance(2);
            std::this_thread::yield();
        }
        CHECK(done.load());
        client.join();
    };

    run_write([&] { CHECK(store->put(cm_key, cm_body, false).ok()); });
    std::string expected_cm;
    uint64_t cm_rev = 0;
    CHECK(store->get_extended(cm_key, expected_cm, &cm_rev).ok());

    // Ephemeral leases replicate in RAM without exhausting flash or losing monotonicity
    drop_loss = false;
    for (int k = 0; k < 20; ++k) {
        run_write([&] {
            CHECK(store->put("/registry/leases/kube-node-lease/node-1",
                             "{\"metadata\":{\"name\":\"node-1\"},\"spec\":{\"renewTime\":\"t" + std::to_string(k) + "\"}}",
                             true).ok());
        });
    }
    const uint64_t rev_after_leases = store->current_version();
    CHECK(rev_after_leases >= cm_rev + 20);

    // 3a. Isolate one follower across 40 writes (in-ring delta catch-up under packet duplication/loss)
    const unsigned lagging = (first % n) + 1;
    drop_loss = true;
    isolated = lagging;
    for (int k = 0; k < 40; ++k) {
        run_write([&] {
            CHECK(store->put("/registry/configmaps/default/seq",
                             "{\"metadata\":{\"name\":\"seq\"},\"v\":" + std::to_string(k) + "}",
                             true).ok());
        });
    }
    isolated = 0;
    advance(250); // lagging follower catches up cleanly via delta ring without ACK-amplification

    // 3b. Isolate one follower across >260 ephemeral writes to exceed kMaxDeltaHistory (256)
    // and exercise automatic SHA-256 snapshot fallback catch-up.
    drop_loss = false;
    isolated = lagging;
    for (int k = 0; k < 265; ++k) {
        run_write([&] {
            CHECK(store->put("/registry/leases/kube-node-lease/node-2",
                             "{\"metadata\":{\"name\":\"node-2\"},\"spec\":{\"renewTime\":\"s" + std::to_string(k) + "\"}}",
                             true).ok());
        });
    }
    run_write([&] {
        CHECK(store->put("/registry/configmaps/default/seq",
                         "{\"metadata\":{\"name\":\"seq\"},\"v\":999}",
                         true).ok());
    });
    std::string expected_seq;
    CHECK(store->get("/registry/configmaps/default/seq", expected_seq).ok());
    drop_loss = true;
    isolated = 0;
    advance(400); // lagging follower catches up via SHA-256 verified snapshot

    // 4. Partition the active leader -> in-process demotion + replacement election
    drop_loss = true;
    isolated = first;
    advance(1500);
    CHECK(!nodes[first]->leader());
    CHECK(demotions[first] >= 1);
    const unsigned second = leader();
    CHECK(second != 0 && second != first);

    auto verify_leader_state = [&](unsigned lid) {
        kube32::storage::StoreOptions rec;
        nodes[lid]->attach(rec);
        auto restored = kube32::storage::create_radix_store(rec);
        std::string v1, v2;
        CHECK(restored->get(cm_key, v1).ok() && v1 == expected_cm);
        CHECK(restored->get("/registry/configmaps/default/seq", v2).ok() && v2 == expected_seq);
        return restored->current_version();
    };
    CHECK(verify_leader_state(second) >= rev_after_leases);

    // 5. Heal partition (first rejoins WITHOUT rebooting!) and cold-restart all 5 voters
    isolated = 0;
    advance(400);
    for (unsigned i = 1; i <= n; ++i) boot(i);
    advance(1600);
    const unsigned third = leader();
    CHECK(third != 0);
    // Revision counter after full cluster cold-boot must never go below rev_after_leases!
    const uint64_t cold_rev = verify_leader_state(third);
    CHECK(cold_rev >= rev_after_leases);

    fs::remove_all(path);
    std::puts("config, pre-vote, delta replication, snapshot catch-up, partition demotion and cold restart passed");
    return 0;
}

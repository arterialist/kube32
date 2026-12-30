#include "cluster/quorum.hpp"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <thread>
#include <unistd.h>
using namespace kube32::cluster;
namespace fs = std::filesystem;
#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x)) {                                                                                          \
            std::fprintf(stderr, "failed at %d: %s\n", __LINE__, #x);                                        \
            std::abort();                                                                                    \
        }                                                                                                    \
    } while (false)
struct Packet {
    unsigned src, dst;
    std::string bytes;
};
int main() {
    char path[] = "/tmp/k32-ballots-XXXXXX";
    CHECK(mkdtemp(path));
    constexpr unsigned n = 5;
    std::unique_ptr<Quorum> nodes[n + 1];
    bool fenced[n + 1] = {};
    std::vector<Packet> wire;
    auto boot = [&](unsigned i) {
        Config c;
        c.id = i;
        c.voters = n;
        c.directory = std::string(path) + "/" + std::to_string(i);
        fs::create_directories(c.directory);
        fenced[i] = false;
        nodes[i] = std::make_unique<Quorum>(
            c,
            [&, i](unsigned peer, const std::string &msg) {
                CHECK(msg.size() <= 216);
                wire.push_back({i, peer, msg});
            },
            [&, i] { fenced[i] = true; });
        CHECK(nodes[i]->load());
    };
    for (unsigned i = 1; i <= n; i++)
        boot(i);
    uint64_t now = 0, serial = 0;
    unsigned isolated = 0;
    auto advance = [&](int steps) {
        for (int step = 0; step < steps; step++) {
            now += 5;
            for (unsigned i = 1; i <= n; i++)
                if (!fenced[i])
                    nodes[i]->tick(now);
            auto batch = std::move(wire);
            wire.clear();
            std::reverse(batch.begin(), batch.end());
            for (auto &p : batch) {
                if (fenced[p.dst] || p.src == isolated || p.dst == isolated || ++serial % 13 == 0)
                    continue;
                nodes[p.dst]->receive(p.src, p.bytes, now);
                if (serial % 17 == 0 && !fenced[p.dst])
                    nodes[p.dst]->receive(p.src, p.bytes, now);
            }
            unsigned leaders = 0;
            for (unsigned i = 1; i <= n; i++)
                if (!fenced[i] && nodes[i]->leader())
                    ++leaders;
            CHECK(leaders <= 1);
        }
    };
    auto leader = [&] {
        for (unsigned i = 1; i <= n; i++)
            if (!fenced[i] && nodes[i]->leader())
                return i;
        return 0u;
    };
    advance(1600);
    unsigned first = leader();
    CHECK(first);
    kube32::storage::StoreOptions options;
    nodes[first]->attach(options);
    auto store = kube32::storage::create_radix_store(options);
    std::string key = "/registry/configmaps/default/large",
                body = "{\"data\":\"" + std::string(5000, 'z') + "\"}";
    std::atomic<bool> done{false};
    std::thread client([&] {
        CHECK(store->put(key, body, false).ok());
        done = true;
    });
    for (int i = 0; !done && i < 4000; i++) {
        advance(1);
        usleep(100);
    }
    CHECK(done);
    client.join();
    std::string original;
    CHECK(store->get(key, original).ok());
    isolated = first;
    advance(1800);
    CHECK(fenced[first] && leader() && leader() != first);
    auto check = [&] {
        kube32::storage::StoreOptions recovery;
        nodes[leader()]->attach(recovery);
        auto restored = kube32::storage::create_radix_store(recovery);
        std::string value;
        CHECK(restored->get(key, value).ok() && value == original);
    };
    check();
    isolated = 0;
    for (unsigned i = 1; i <= n; i++)
        boot(i);
    advance(2200);
    CHECK(leader());
    check();
    fs::remove_all(path);
    std::puts("loss, duplication, partition and full restart passed");
}

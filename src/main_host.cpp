#include "cluster/link.hpp"
#include "osal/socket.hpp"
#include "hal/sd_card.hpp"
#include "hal/i2c_discovery.hpp"
#include "hal/capability_firewall.hpp"
#include "hal/chip_temp.hpp"
#include "hal/linux_board.hpp"
#if defined(__APPLE__)
#include "hal/mac_audio.hpp"
#endif
#include "hal/mock_hal.hpp"
#include "hal/pod_buses.hpp"
#include "hal/node_storage.hpp"
#include "storage/flash_log.hpp"
#include "osal/thread.hpp"
#include "storage/store.hpp"
#include "scheduler/scheduler.hpp"
#include "controller/node_lifecycle_controller.hpp"
#include "controller/deployment_controller.hpp"
#include "controller/workload_controller.hpp"
#include "controller/namespace_controller.hpp"
#include "runtime/pod_memory_pool.h"
#include "api/http_server.hpp"
#include "runtime/wasm_runtime.hpp"
#include "runtime/app_pod.hpp"
#include "kubelet/kubelet.hpp"
#include "ipc/channel.hpp"
#include "net/mdns_discovery.hpp"
#include "app/ingress_controller.hpp"
#include "app/pod_server.hpp"
#include "app/service_client.hpp"
#include "app/egress_gateway.hpp"
#include "app/node_storage_api.hpp"
#include "app/node_blobs_api.hpp"
#include "storage/blob_store.hpp"
#include "app/pod_checkpoint_api.hpp"
#include "api/checkpoint_api.hpp"
#include "api/node_proxy.hpp"
#include "api/worker_access.hpp"
#include "api/firmware_api.hpp"
#include "api/version_info.hpp"
#include "controller/firmware_rollout_controller.hpp"
#include "controller/device_controller.hpp"
#include "controller/checkpoint_controller.hpp"
#include "models/device.hpp"
#include "models/migration.hpp"
#include "hal/firmware_slots.hpp"
#include "osal/sha256.hpp"
#include "kubelet/kube_api_client.hpp"
#include "net/api_follow.hpp"
#include "net/kubelet_endpoint.hpp"
#include "osal/system.hpp"
#include "runtime/image_registry.hpp"
#include "embedded/embedded_blobs.hpp"
#include "runtime/pod_log.hpp"
#include "models/kube_models.hpp"

#include "osal/tls.hpp"

#include <algorithm>
#include <memory>
#include <cstring>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <functional>
#include <thread>
#include <unistd.h>
#include <sys/stat.h>
#include <fstream>
#include <iterator>
#include <cstdlib>
#include <iostream>
#include <atomic>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

static std::atomic<bool> g_sim_running{true};
static std::atomic<int> g_signals{0};

// The first SIGINT or SIGTERM stops the process (a worker leaves the
// cluster first), a second one exits at once
static void signal_handler(int sig) {
    (void)sig;
    if (g_signals.fetch_add(1) >= 1) _exit(130);
    g_sim_running.store(false);
}

// The API server a worker dials. The kubelet's threads and the main loop read
// it; the follow thread replaces it with the home address or an address the
// control plane announces (net::ApiFollower).
class ApiEndpoint {
public:
    ApiEndpoint(std::string host, uint16_t port) : host_(std::move(host)), port_(port) {}
    std::string host() const {
        std::lock_guard<std::mutex> guard(mutex_);
        return host_;
    }
    uint16_t port() const {
        std::lock_guard<std::mutex> guard(mutex_);
        return port_;
    }
    void set_host(const std::string& host) {
        std::lock_guard<std::mutex> guard(mutex_);
        host_ = host;
    }

private:
    mutable std::mutex mutex_;
    std::string host_;
    uint16_t port_;
};

// An address no packet is ever sent to (documentation range): the system's
// choice of source address toward it is that of the default route
static constexpr const char* kRouteProbeHost = "192.0.2.1";

// The pods bound to `node` that a drain moves or evicts: all but DaemonSet pods
static std::vector<std::pair<std::string, std::string>> node_pods(kube32::kubelet::HttpKubeClient& api, const std::string& node, bool& ok) {
    std::vector<std::pair<std::string, std::string>> out;
    const int status = api.list_items("/api/v1/pods?fieldSelector=spec.nodeName%3D" + node, [&](std::string&& item) {
        kube32::models::JsonValue doc;
        std::string err;
        if (!kube32::models::parse_json(item, doc, err)) return;
        const kube32::models::JsonValue* meta = doc.get("metadata");
        if (!meta) return;
        if (const kube32::models::JsonValue* owners = meta->get("ownerReferences"); owners && owners->is_array()) {
            for (const auto& o : owners->items()) {
                if (o.get_string("kind", "") == "DaemonSet") return;
            }
        }
        out.emplace_back(meta->get_string("namespace", "default"), meta->get_string("name", ""));
    });
    ok = status == 200;
    return out;
}

// A worker leaving the cluster: it cordons its Node, asks the control plane
// to evict its pods (movable pods move with their state), and waits up to
// 20 s for them to go. True when every pod left: the worker then deletes its
// Node once its kubelet has stopped. A Node with pods still on it stays,
// cordoned and marked kube32.io/left, so the node lifecycle controller
// evicts them when it goes NotReady; the worker makes it schedulable again
// when it starts.
static bool leave_cluster(kube32::kubelet::HttpKubeClient& api, const std::string& node) {
    const int cordoned = api.request_status("PATCH", "/api/v1/nodes/" + node,
                                  "{\"spec\":{\"unschedulable\":true},\"metadata\":{\"annotations\":{\"kube32.io/left\":\"true\"}}}",
                                  "application/merge-patch+json");
    if (cordoned != 200) {
        std::cout << "[LEAVE] cannot cordon " << node << " (HTTP " << cordoned << "); leaving as it is" << std::endl;
        return false;
    }
    bool listed = false;
    const auto pods = node_pods(api, node, listed);
    std::cout << "[LEAVE] " << node << " cordoned; evicting " << pods.size() << " pod(s)" << std::endl;
    for (const auto& p : pods) {
        const std::string body = "{\"apiVersion\":\"policy/v1\",\"kind\":\"Eviction\",\"metadata\":{\"name\":\"" + p.second +
                                 "\",\"namespace\":\"" + p.first + "\"}}";
        const int st = api.request_status("POST", "/api/v1/namespaces/" + p.first + "/pods/" + p.second + "/eviction", body,
                                "application/json");
        if (st == 404 || st == 405) {
            std::cout << "[LEAVE] the control plane does not evict pods (HTTP " << st << "); leaving after the cordon" << std::endl;
            return false;
        }
        std::cout << "[LEAVE] eviction of " << p.first << "/" << p.second << ": HTTP " << st << std::endl;
    }
    const uint64_t deadline = kube32::osal::System::get_uptime_ms() + 20000;
    while (kube32::osal::System::get_uptime_ms() < deadline) {
        bool ok = false;
        const size_t left = node_pods(api, node, ok).size();
        if (ok && left == 0) {
            std::cout << "[LEAVE] every pod left " << node << std::endl;
            return true;
        }
        kube32::osal::Thread::sleep_ms(500);
    }
    std::cout << "[LEAVE] pods still on " << node << " after 20 s; leaving" << std::endl;
    return false;
}

// --sim-mic: k32_mic_read hears a recording, as the board's microphone hears
// the room: the file plays in real time from the first read and loops, the
// microphone keeps the last 64 ms between reads, and a read with no samples
// asked for, or the first after a second without reads, starts afresh.
static bool install_sim_mic(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        std::cerr << "kube32-sim: --sim-mic: cannot read " << path << std::endl;
        return false;
    }
    std::vector<char> raw((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    size_t begin = 0, end = raw.size();
    if (raw.size() >= 12 && std::string(raw.data(), 4) == "RIFF" && std::string(raw.data() + 8, 4) == "WAVE") {
        // the samples are the "data" chunk
        for (size_t at = 12; at + 8 <= raw.size();) {
            uint32_t n = 0;
            std::memcpy(&n, raw.data() + at + 4, 4);
            if (std::string(raw.data() + at, 4) == "data") {
                begin = at + 8;
                end = std::min(raw.size(), begin + n);
                break;
            }
            at += 8 + static_cast<size_t>(n) + (n & 1);
        }
    }
    auto pcm = std::make_shared<std::vector<int16_t>>((end - begin) / 2);
    if (pcm->empty()) {
        std::cerr << "kube32-sim: --sim-mic: no samples in " << path << std::endl;
        return false;
    }
    std::memcpy(pcm->data(), raw.data() + begin, pcm->size() * 2);
    std::cout << "[SIM] microphone: " << path << " (" << pcm->size() / 16 << " ms, looped)" << std::endl;

    struct State {
        std::mutex mu;
        bool started = false;
        std::chrono::steady_clock::time_point t0, last;
        uint64_t next = 0;   // the next sample a read gets
    };
    auto st = std::make_shared<State>();
    kube32::runtime::AppPlatformHooks hooks = kube32::runtime::app_platform_hooks();
    hooks.mic_read = [pcm, st](int16_t* out, uint32_t max, uint32_t timeout_ms) -> int32_t {
        constexpr uint64_t kBuffer = 1024;   // 64 ms
        using clock = std::chrono::steady_clock;
        const auto deadline = clock::now() + std::chrono::milliseconds(timeout_ms);
        std::unique_lock<std::mutex> lock(st->mu);
        auto heard = [&](clock::time_point t) {
            return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(t - st->t0).count()) * 16 / 1000;
        };
        const auto now = clock::now();
        if (!st->started) {
            st->started = true;
            st->t0 = now;
        }
        if (max == 0 || now - st->last > std::chrono::seconds(1)) st->next = heard(now);
        st->last = now;
        if (max == 0) return 0;
        for (;;) {
            const uint64_t at = heard(clock::now());
            if (at - st->next > kBuffer) st->next = at - kBuffer;
            const uint64_t ready = at - st->next;
            if (ready >= max || clock::now() >= deadline) {
                const uint32_t n = static_cast<uint32_t>(std::min<uint64_t>(ready, max));
                for (uint32_t i = 0; i < n; ++i) out[i] = (*pcm)[(st->next + i) % pcm->size()];
                st->next += n;
                st->last = clock::now();
                return static_cast<int32_t>(n);
            }
            lock.unlock();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            lock.lock();
        }
    };
    kube32::runtime::set_app_platform_hooks(hooks);
    return true;
}

struct SimOptions {
    std::string role{"standalone"}; // "control-plane", "worker", "standalone"
    std::string node_name{"esp32-master"};
    uint16_t node_id{0};
    uint16_t port{6443};
    std::string join_url{""};
    std::string data_dir{""};
    bool enable_flash{false};
    uint16_t ipc_port{0};
    uint32_t lease_interval_ms{5000};
    uint32_t not_ready_timeout_ms{15000};
    uint32_t eviction_timeout_ms{30000};
    uint32_t reconcile_interval_ms{1000};
    // Application traffic
    uint16_t ingress_port{0};      // control plane: Ingress controller on this port (0: off)
    uint16_t pod_port{7000};       // every node: pod HTTP server for request-handling pods
    std::vector<std::string> peers; // "name:id:ipc_port" static peers for UDP channels
    // Standalone: the control plane's own kubelet and the in-process workers
    std::string kubelet_name{"esp32-node-01"};
    std::vector<std::string> workers{"esp32-node-02"};
    bool workers_set{false};               // --workers given
    std::string board{"generic"};          // kube32.io/board of this process's kubelet (worker role)
    std::string worker_board{"cardputer"}; // kube32.io/board of the in-process workers
    std::string token;                     // API bearer token (also KUBE32_API_TOKEN)
    bool tls{false};                       // HTTPS on the API port next to plain HTTP
    std::string api_ca;                    // worker: trust only this PEM for the API endpoint
    std::string egress_ca;                 // PEM file of further roots pods' https calls trust
    std::string node_ip{"127.0.0.1"};      // address the nodes report (pod IPs): a LAN address lets boards reach their pods, "auto" follows the network
    bool node_ip_set{false};               // --node-ip given
    // --psram 0 models a board without PSRAM: the internal pod pool, the
    // shared interpreter stack and this much heap left for pods and the
    // system (a Cardputer has about 51 KiB at idle)
    size_t heap_budget{51 * 1024};
    size_t system_reserved{0};             // --system-reserved: memory the node keeps back for the system
    bool system_reserved_set{false};
    bool heap_budget_set{false};           // --heap-budget given: with --psram it models the board's PSRAM besides the block
    bool board_without_psram{false};       // --psram 0 given
    int pod_cores{-1};                     // --pod-cores: pod workers, -1: 2 (1 with --psram 0, as the boards)
    // Stand-in for PSRAM: a block of host memory reserved like the control
    // plane board's PSRAM pod pool. -1: the role's default (1284Ki, the
    // board's reservation, except for workers, which model the Cardputer).
    int64_t psram_bytes{-1};
    std::string sim_i2c;                   // simulated I2C parts on this process's bus 0 (MockHal::attach_parts)
    std::string sim_mic;                   // 16 kHz mono 16-bit PCM (raw or WAV) the microphone hears, looped
    std::string sim_devices;               // on-board devices the nodes offer, served by stand-ins (models::parse_devices)
    bool mac_audio{false};                 // --mac-audio: real macOS CoreAudio speaker output + hardware.kube32.io/speaker
    bool no_mac_audio{false};              // --no-mac-audio: disable automatic macOS CoreAudio speaker for --board macos
    // A Linux board's devices over the --board preset (Linux hosts); "none" leaves one out
    std::optional<std::string> fb, keyboard_dev, keymap, backlight, thermal, screen_owner, audio_card, ir_rx, ir_tx;
    std::vector<std::pair<uint8_t, std::string>> i2c_buses;   // --i2c-bus <n>=<device|none>
    // A file standing in for the board's flash blob region (<data-dir>/blobs.img):
    // the size of a board's app slot by default, 0 for none
    size_t blob_region_bytes{0x340000};
    size_t firmware_slot_bytes{0x340000};
};

static void print_sim_usage(std::ostream& out) {
    out << "Usage: kube32-sim [options]\n"
           "\n"
           "Runs kube32 nodes as host processes. With no options, one process runs the\n"
           "control plane, its kubelet and one in-process worker.\n"
           "\n"
           "Cluster:\n"
           "  --role <role>               standalone (default), control-plane or worker\n"
           "  --port <port>               API server port (default 6443, 0 selects a free port)\n"
           "  --join <url>                worker: API server to register with; the worker follows the control\n"
           "                              plane's announced API address when the server stays silent for 30 s\n"
           "  --token <token>             API bearer token (also KUBE32_API_TOKEN)\n"
           "  --token-file <path>         read one bearer token from a private file (overrides the environment)\n"
           "  --tls                       enable HTTPS on the API port, or require HTTPS as a worker\n"
           "  --api-ca <file>             worker: verify kube32-apiserver with this PEM over HTTPS\n"
           "  --egress-ca <file>          PEM roots that pods' https:// calls trust besides the system's\n"
           "  --data-dir <dir>            store and node storage root (default /tmp/kube32_<node>_data);\n"
           "                              each node's firmware slots are files below it (firmware*/)\n"
           "  --enable-flash              persist the object store in <data-dir>\n"
           "\n"
           "Nodes:\n"
           "  --node-name <name>          control-plane name (default esp32-master)\n"
           "  --kubelet-name <name>       name of this process's kubelet (default esp32-node-01)\n"
           "  --workers <a,b,...>         in-process worker nodes (default esp32-node-02, \"\" for none)\n"
           "  --board <board>             kube32.io/board label of this process's kubelet (default generic)\n"
           "  --worker-board <board>      kube32.io/board label of in-process workers (default cardputer)\n"
           "  --node-ip <ip|auto>         address nodes report for their pods (default 127.0.0.1; auto for a\n"
           "                              worker whose API server is on another host). auto: the local address\n"
           "                              toward the API server (for a control plane, of the default route),\n"
           "                              kept current when the network changes. A control plane with this set\n"
           "                              announces its address to workers over the IPC channel\n"
           "  --psram <size>              PSRAM to model, e.g. 8Mi; 0 models a board without PSRAM\n"
           "  --pod-cores <n>             pod workers ticking pods and delivering their events in parallel,\n"
           "                              1 or 2 (default 2; 1 with --psram 0, as a board without PSRAM)\n"
           "  --heap-budget <size>        heap left for pods and system with --psram 0 (default 51Ki); with\n"
           "                              --psram, the PSRAM besides the pool block (default: not modelled)\n"
           "  --system-reserved <size>    memory kept back for the system in the modelled heap budget\n"
           "                              (default 16Ki, 24Ki with --psram 0); a control plane board keeps 192Ki\n"
           "  --firmware-slot-size <size> OTA app slots for all nodes in this process: 3328Ki (default) or 5Mi\n"
           "  --blob-region <size>        flash blob region of this process's node, a file in <data-dir>\n"
           "                              (default 3328Ki, a board's app slot; 0 for none)\n"
           "  --sim-i2c <parts>           simulated I2C parts on bus 0 of this process's node, e.g.\n"
           "                              pahub,bme688@2,miniscale@3,rfid@4 (part[:0x<addr>][@<PaHub channel>];\n"
           "                              parts: pahub, bme688, miniscale, rfid)\n"
           "  --sim-mic <file>            what k32_mic_read hears: 16 kHz mono 16-bit PCM, raw or WAV, played\n"
           "                              in real time and looped\n"
           "  --sim-devices <list>        on-board devices this process's nodes offer pods, served by stand-ins,\n"
           "                              e.g. tft-display,keyboard (tft-display, keyboard, touch, speaker,\n"
           "                              microphone, led; default none)\n"
           "\n"
           "macOS host audio:\n"
           "  --mac-audio                 use the Mac's real CoreAudio speaker for k32_tone/k32_audio_play and\n"
           "                              advertise hardware.kube32.io/speaker (auto-enabled with --board macos)\n"
           "  --no-mac-audio              keep the speaker disabled even with --board macos\n"
           "\n"
           "Linux boards (the process's nodes use the board's own devices; a value of none leaves one out):\n"
           "  --board cardputer-zero      the M5Stack Cardputer Zero's screen, keyboard, I2C bus, temperature,\n"
           "                              speaker, microphone and IR receiver and LED\n"
           "  --fb <device>               framebuffer pods draw on, e.g. /dev/fb0 (16 or 32 bits a pixel)\n"
           "  --keyboard-dev <device>     evdev keyboard k32_key_read reads, e.g. /dev/input/event0\n"
           "  --keymap <us|cardputer-zero>  characters of the keyboard's keys (default us)\n"
           "  --i2c-bus <n>=<device>      pod I2C bus n (0 or 1) on an adapter, e.g. 0=/dev/i2c-1; repeatable\n"
           "  --thermal <dir>             thermal zone of esp32_chip_temp_read, e.g. /sys/class/thermal/thermal_zone0\n"
           "  --backlight <dir>           backlight turned on when it is off, e.g. /sys/class/backlight/<name>\n"
           "  --screen-owner <unit>       systemd user unit (a launcher) that has the screen and keyboard while no\n"
           "                              pod uses them; the node stops it while pods do (cardputer-zero: APPLaunch)\n"
           "  --audio-card <name>         ALSA card (its id in /proc/asound/cards) of the speaker and microphone\n"
           "  --ir-rx <device>            LIRC IR receiver of esp32_rmt_receive, e.g. /dev/lirc1, or the sysfs\n"
           "                              directory of its kernel device\n"
           "  --ir-tx <device>            LIRC IR transmitter of esp32_rmt_send, e.g. /dev/lirc0, or the sysfs\n"
           "                              directory of its kernel device\n"
           "\n"
           "Traffic:\n"
           "  --ingress-port <port>       Ingress controller port (default off)\n"
           "  --pod-port <port>           pod and kubelet port (default 7000, 0 selects a free port)\n"
           "  --node-id <id>              node id for IPC channels (default 0)\n"
           "  --ipc-port <port>           UDP port for IPC channels (default 7400 + node id)\n"
           "  --peer <name:id:port>       static IPC peer, repeatable\n"
           "\n"
           "Timing (milliseconds):\n"
           "  --lease-interval <ms>       node heartbeat interval (default 5000)\n"
           "  --not-ready-timeout <ms>    NotReady after this without a heartbeat (default 15000)\n"
           "  --eviction-timeout <ms>     taint a node NoExecute after this long without a heartbeat (default 30000)\n"
           "  --reconcile-interval <ms>   shortest time between controller passes (default 1000)\n"
           "\n"
           "  -h, --help                  show this help\n"
           "  --version                   print the kube32 version and exit\n";
}

static SimOptions parse_sim_args(int argc, char* argv[]) {
    SimOptions opts;
    bool has_role = false;
    bool token_set = false;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") { print_sim_usage(std::cout); std::exit(0); }
        else if (arg == "--version") { std::cout << kube32::api::firmware_version() << "\n"; std::exit(0); }
        else if (arg == "--role" && i + 1 < argc) { opts.role = argv[++i]; has_role = true; }
        else if (arg == "--node-name" && i + 1 < argc) opts.node_name = argv[++i];
        else if (arg == "--node-id" && i + 1 < argc) opts.node_id = static_cast<uint16_t>(std::stoi(argv[++i]));
        else if (arg == "--port" && i + 1 < argc) opts.port = static_cast<uint16_t>(std::stoi(argv[++i]));
        else if (arg == "--join" && i + 1 < argc) opts.join_url = argv[++i];
        else if (arg == "--data-dir" && i + 1 < argc) opts.data_dir = argv[++i];
        else if (arg == "--enable-flash") opts.enable_flash = true;
        else if (arg == "--ipc-port" && i + 1 < argc) opts.ipc_port = static_cast<uint16_t>(std::stoi(argv[++i]));
        else if (arg == "--lease-interval" && i + 1 < argc) opts.lease_interval_ms = std::stoul(argv[++i]);
        else if (arg == "--not-ready-timeout" && i + 1 < argc) opts.not_ready_timeout_ms = std::stoul(argv[++i]);
        else if (arg == "--eviction-timeout" && i + 1 < argc) opts.eviction_timeout_ms = std::stoul(argv[++i]);
        else if (arg == "--reconcile-interval" && i + 1 < argc) opts.reconcile_interval_ms = std::stoul(argv[++i]);
        else if (arg == "--ingress-port" && i + 1 < argc) opts.ingress_port = static_cast<uint16_t>(std::stoi(argv[++i]));
        else if (arg == "--pod-port" && i + 1 < argc) opts.pod_port = static_cast<uint16_t>(std::stoi(argv[++i]));
        else if (arg == "--peer" && i + 1 < argc) opts.peers.push_back(argv[++i]);
        else if (arg == "--kubelet-name" && i + 1 < argc) opts.kubelet_name = argv[++i];
        else if (arg == "--workers" && i + 1 < argc) {
            opts.workers.clear();
            opts.workers_set = true;
            std::string list = argv[++i];
            size_t start = 0;
            while (start <= list.size()) {
                size_t comma = list.find(',', start);
                if (comma == std::string::npos) comma = list.size();
                if (comma > start) opts.workers.push_back(list.substr(start, comma - start));
                start = comma + 1;
            }
        }
        else if (arg == "--board" && i + 1 < argc) opts.board = argv[++i];
        else if (arg == "--worker-board" && i + 1 < argc) opts.worker_board = argv[++i];
        else if ((arg == "--token" || arg == "--token-file") && i + 1 < argc) {
            if (token_set) {
                std::cerr << "kube32-sim: specify only one of --token or --token-file, once\n";
                std::exit(2);
            }
            token_set = true;
            const char* value = argv[++i];
            if (arg == "--token") {
                opts.token = value;
            } else {
                // Allow the board's 128 printable bytes and one optional
                // LF/CRLF. A failed or empty read must never disable auth.
                std::ifstream in(value, std::ios::binary);
                char buf[131];
                in.read(buf, sizeof buf);
                opts.token.assign(buf, static_cast<size_t>(in.gcount()));
                if (!opts.token.empty() && opts.token.back() == '\n') {
                    opts.token.pop_back();
                    if (!opts.token.empty() && opts.token.back() == '\r') opts.token.pop_back();
                }
                if (in.bad() || !in.eof() || opts.token.size() < 16 || opts.token.size() > 128 ||
                    !std::all_of(opts.token.begin(), opts.token.end(), [](unsigned char c) { return c > 32 && c < 127; })) {
                    std::cerr << "kube32-sim: --token-file needs one token of 16 to 128 printable ASCII characters without spaces\n";
                    std::exit(2);
                }
            }
        }
        else if (arg == "--tls") opts.tls = true;
        else if (arg == "--api-ca" && i + 1 < argc) {
            opts.api_ca = argv[++i];
            if (opts.api_ca.empty()) {
                std::cerr << "kube32-sim: --api-ca needs a PEM file\n";
                std::exit(2);
            }
        }
        else if (arg == "--egress-ca" && i + 1 < argc) opts.egress_ca = argv[++i];
        else if (arg == "--node-ip" && i + 1 < argc) { opts.node_ip = argv[++i]; opts.node_ip_set = true; }
        else if (arg == "--heap-budget" && i + 1 < argc) {
            opts.heap_budget = static_cast<size_t>(kube32::models::parse_quantity(argv[++i]));
            opts.heap_budget_set = true;
        }
        else if (arg == "--system-reserved" && i + 1 < argc) {
            opts.system_reserved = static_cast<size_t>(kube32::models::parse_quantity(argv[++i]));
            opts.system_reserved_set = true;
        }
        else if (arg == "--sim-i2c" && i + 1 < argc) opts.sim_i2c = argv[++i];
        else if (arg == "--sim-mic" && i + 1 < argc) opts.sim_mic = argv[++i];
        else if (arg == "--sim-devices" && i + 1 < argc) opts.sim_devices = argv[++i];
        else if (arg == "--mac-audio") { opts.mac_audio = true; opts.no_mac_audio = false; }
        else if (arg == "--no-mac-audio") { opts.no_mac_audio = true; opts.mac_audio = false; }
        else if (arg == "--fb" && i + 1 < argc) opts.fb = argv[++i];
        else if (arg == "--keyboard-dev" && i + 1 < argc) opts.keyboard_dev = argv[++i];
        else if (arg == "--backlight" && i + 1 < argc) opts.backlight = argv[++i];
        else if (arg == "--thermal" && i + 1 < argc) opts.thermal = argv[++i];
        else if (arg == "--screen-owner" && i + 1 < argc) opts.screen_owner = argv[++i];
        else if (arg == "--audio-card" && i + 1 < argc) opts.audio_card = argv[++i];
        else if (arg == "--ir-rx" && i + 1 < argc) opts.ir_rx = argv[++i];
        else if (arg == "--ir-tx" && i + 1 < argc) opts.ir_tx = argv[++i];
        else if (arg == "--keymap" && i + 1 < argc) {
            kube32::hal::LinuxKeymap keymap;
            opts.keymap = argv[++i];
            if (!kube32::hal::parse_linux_keymap(*opts.keymap, keymap)) {
                std::cerr << "kube32-sim: --keymap takes us or cardputer-zero\n";
                std::exit(2);
            }
        }
        else if (arg == "--i2c-bus" && i + 1 < argc) {
            const std::string v = argv[++i];
            if (v.size() < 3 || (v[0] != '0' && v[0] != '1') || v[1] != '=') {
                std::cerr << "kube32-sim: --i2c-bus takes <0|1>=<device> or <0|1>=none, e.g. 0=/dev/i2c-1\n";
                std::exit(2);
            }
            opts.i2c_buses.emplace_back(static_cast<uint8_t>(v[0] - '0'), v.substr(2));
        }
        else if (arg == "--firmware-slot-size" && i + 1 < argc) {
            const std::string size = argv[++i];
            if (size == "5Mi") opts.firmware_slot_bytes = 0x500000;  // partitions-kit.csv and ESP32-S31/P4
            else if (size == "3328Ki") opts.firmware_slot_bytes = 0x340000;  // partitions.csv
            else {
                std::cerr << "kube32-sim: --firmware-slot-size takes 3328Ki or 5Mi\n";
                std::exit(2);
            }
        }
        else if (arg == "--blob-region" && i + 1 < argc) opts.blob_region_bytes = static_cast<size_t>(kube32::models::parse_quantity(argv[++i]));
        else if (arg == "--pod-cores" && i + 1 < argc) {
            opts.pod_cores = std::atoi(argv[++i]);
            if (opts.pod_cores < 1 || opts.pod_cores > 2) {
                std::cerr << "kube32-sim: --pod-cores takes 1 or 2\n";
                std::exit(2);
            }
        }
        else if (arg == "--psram" && i + 1 < argc) {
            opts.psram_bytes = static_cast<int64_t>(kube32::models::parse_quantity(argv[++i]));
            opts.board_without_psram = (opts.psram_bytes == 0);
        }
        else {
            std::cerr << "kube32-sim: unknown option or missing value: " << arg << "\n\n";
            print_sim_usage(std::cerr);
            std::exit(2);
        }
    }

    if (!has_role) {
        opts.role = "standalone";
    }
    if (opts.data_dir.empty()) {
        opts.data_dir = "/tmp/kube32_" + opts.node_name + "_data";
    }
    if (opts.ipc_port == 0) {
        opts.ipc_port = 7400 + opts.node_id;
    }
    if (opts.psram_bytes < 0) {
        opts.psram_bytes = (opts.role == "worker") ? 0 : 20 * 64 * 1024 + 4096;
    }
    if (opts.token.empty()) {
        const char* t = std::getenv("KUBE32_API_TOKEN");
        if (t) opts.token = t;
    }
    return opts;
}

// Worker discovery supports IPv4 and DNS names. A join address has no
// userinfo, path or query. Never silently strip an explicit TLS scheme.
static bool parse_join(std::string_view url, std::string& host, uint16_t& port, bool& tls) {
    if (url.substr(0, 8) == "https://") {
        tls = true;
        port = 443;
        url.remove_prefix(8);
    } else if (url.substr(0, 7) == "http://") {
        if (tls) return false;
        port = 80;
        url.remove_prefix(7);
    }
    if (!url.empty() && url.back() == '/') url.remove_suffix(1);
    const auto colon = url.find(':');
    if (colon != std::string_view::npos) {
        const auto digits = url.substr(colon + 1);
        if (digits.empty() || digits.size() > 5) return false;
        unsigned value = 0;
        for (char c : digits) {
            if (c < '0' || c > '9') return false;
            value = value * 10 + (c - '0');
        }
        if (!value || value > 65535) return false;
        port = static_cast<uint16_t>(value);
        url = url.substr(0, colon);
    }
    if (url.empty() || url.size() > 253 ||
        url.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789.-_") != std::string_view::npos)
        return false;
    host.assign(url);
    return true;
}

// The firmware a simulated node runs before any rollout: this build's
// version and the SHA-256 of the simulator executable
static kube32::hal::FirmwareInfo sim_firmware(const char* argv0) {
    kube32::hal::FirmwareInfo fw;
    fw.version = kube32::api::firmware_version();
    std::ifstream in(argv0, std::ios::binary);
    kube32::osal::Sha256 sha;
    char buf[8192];
    while (in.read(buf, sizeof(buf)) || in.gcount() > 0) sha.update(buf, static_cast<size_t>(in.gcount()));
    fw.sha256 = kube32::osal::Sha256::hex(sha.finish());
    return fw;
}

// A node's firmware slots: files under the data directory. When the node
// switched slots it "reboots": an in-process worker restarts its kubelet,
// the process's own node ends the process (started again, it boots the new
// slot).
static std::shared_ptr<kube32::hal::FileFirmwareSlots> sim_slots(
    const std::string& dir, const kube32::hal::FirmwareInfo& builtin, size_t slot_bytes) {
    return std::make_shared<kube32::hal::FileFirmwareSlots>(dir, builtin, slot_bytes);
}

// A Linux board's own devices for this process's nodes (hal/linux_board.hpp):
// the preset of --board with the device flags over it. The pods' display,
// keyboard, I2C and chip temperature calls reach the board, and the nodes
// offer what opened and nothing else. nullptr when the process simulates
// its peripherals. It lives to the process's end: the threads of pods still
// running call into it while the process stops.
static kube32::hal::LinuxBoard* s_linux_board = nullptr;

static kube32::hal::LinuxBoard* install_linux_board(const SimOptions& opts) {
    kube32::hal::LinuxBoardConfig cfg;
    const bool preset = kube32::hal::linux_board_preset(opts.board, cfg);
    const bool flags =
        opts.fb || opts.keyboard_dev || opts.keymap || opts.backlight || opts.thermal || opts.screen_owner || opts.audio_card || opts.ir_rx ||
        opts.ir_tx || !opts.i2c_buses.empty();
    if (!preset && !flags) return nullptr;
#if !defined(__linux__)
    if (flags) {
        std::cerr << "kube32-sim: --fb, --keyboard-dev, --keymap, --i2c-bus, --thermal, --backlight, --screen-owner, --audio-card, --ir-rx and"
                     " --ir-tx need a Linux host"
                  << std::endl;
        std::exit(2);
    }
    std::cout << "[BOARD] " << opts.board << " has Linux devices; on this host its peripherals are simulated" << std::endl;
    return nullptr;
#else
    if (opts.role == "control-plane") {
        // No node of this process runs pods; a worker process on the board may
        std::cout << "[BOARD] " << opts.board << ": the control-plane role runs no kubelet and leaves the board's devices alone"
                  << " (standalone runs the control plane with a node on them)" << std::endl;
        return nullptr;
    }
    cfg.name = opts.board;
    auto set = [](const std::optional<std::string>& flag, std::string& device) {
        if (flag) device = *flag == "none" ? std::string() : *flag;
    };
    set(opts.fb, cfg.framebuffer);
    set(opts.keyboard_dev, cfg.keyboard);
    set(opts.backlight, cfg.backlight);
    set(opts.thermal, cfg.thermal);
    set(opts.screen_owner, cfg.screen_owner);
    set(opts.ir_rx, cfg.ir_rx);
    set(opts.ir_tx, cfg.ir_tx);
    if (opts.audio_card) {
        // A card the preset does not describe gets the defaults of hal/linux_audio.hpp
        if (*opts.audio_card == "none") cfg.audio.reset();
        else if (!cfg.audio || cfg.audio->card_name != *opts.audio_card) {
            cfg.audio = kube32::hal::LinuxAudioConfig{};
            cfg.audio->card_name = *opts.audio_card;
        }
    }
    if (opts.keymap) kube32::hal::parse_linux_keymap(*opts.keymap, cfg.keymap);
    for (const auto& bus : opts.i2c_buses) {
        if (bus.second == "none") cfg.i2c.erase(bus.first);
        else cfg.i2c[bus.first] = bus.second;
    }
    s_linux_board = new kube32::hal::LinuxBoard(cfg);
    kube32::hal::LinuxBoard* board = s_linux_board;
    board->init();

    kube32::runtime::AppPlatformHooks hooks = kube32::runtime::app_platform_hooks();
    kube32::runtime::set_board_hooks(hooks, *board);
    kube32::runtime::set_app_platform_hooks(hooks);
    kube32::hal::BoardProfile profile;
    board->describe(profile);
    kube32::hal::CapabilityFirewall::instance().set_board_profile(profile);
    for (uint8_t bus = 0; bus < 2; ++bus) kube32::hal::set_host_i2c_adapter(bus, board->i2c_adapter(bus));
    kube32::hal::set_host_ir(board->ir_transmitter(), board->ir_receiver());
    if (board->has_chip_temp()) {
        kube32::hal::set_host_chip_temp([board](int32_t& milli_c) { return board->chip_temp_read(milli_c); });
    }
    std::cout << "[BOARD] " << cfg.name << " [" << kube32::hal::hardware_maturity_str(cfg.maturity) << "]: "
              << (board->has_display() ? "display, " : "") << (board->has_keyboard() ? "keyboard, " : "")
              << __builtin_popcount(profile.i2c_bus_mask) << " I2C bus(es)" << (board->has_chip_temp() ? ", chip temperature" : "") << (board->has_speaker() ? ", speaker" : "")
              << (board->has_microphone() ? ", microphone" : "") << (board->ir_receiver() ? ", IR receiver" : "")
              << (board->ir_transmitter() ? ", IR transmitter" : "")
              << (board->ir_receiver() || board->ir_transmitter() ? "; no GPIO, ADC or UART" : "; no GPIO, ADC, UART or RMT") << std::endl;
    if (cfg.maturity != kube32::hal::HardwareMaturity::Verified) {
        std::cout << "[BOOT] " << cfg.name << " [EXPERIMENTAL: "
                  << kube32::hal::hardware_maturity_str(cfg.maturity)
                  << ", unverified on physical hardware]" << std::endl;
    }
    return board;
#endif
}

// Once the kubelets have stopped: a screen owner gets the panel back for
// good, whatever the pods still running draw meanwhile
static void release_linux_board() {
    if (s_linux_board) s_linux_board->close();
}

#if defined(__APPLE__)
static kube32::hal::MacAudio* s_mac_audio = nullptr;

static bool install_mac_audio(const SimOptions& opts) {
    const bool want = opts.mac_audio || (opts.board == "macos" && !opts.no_mac_audio);
    if (!want) return false;
    if (opts.role == "control-plane") {
        std::cout << "[AUDIO] macOS speaker: control-plane role runs no kubelet (use --role standalone or --role worker)" << std::endl;
        return false;
    }
    auto* audio = new kube32::hal::MacAudio();
    std::string why;
    if (!audio->open(why)) {
        std::cerr << "[AUDIO] macOS CoreAudio speaker unavailable: " << why << std::endl;
        delete audio;
        return false;
    }
    s_mac_audio = audio;

    kube32::runtime::AppPlatformHooks hooks = kube32::runtime::app_platform_hooks();
    hooks.tone = [audio](uint32_t freq, uint32_t ms, uint32_t vol) -> int32_t {
        return audio->tone(freq, ms, vol);
    };
    hooks.audio_play = [audio](const int16_t* samples, uint32_t count, uint32_t rate, uint32_t vol) -> int32_t {
        return audio->play(samples, count, rate, vol);
    };
    kube32::runtime::set_app_platform_hooks(hooks);

    kube32::hal::BoardProfile profile = kube32::hal::CapabilityFirewall::instance().board_profile();
    profile.onboard_devices |= kube32::hal::KUBE32_CAP_SPEAKER;
    kube32::hal::CapabilityFirewall::instance().set_board_profile(profile);

    std::cout << "[AUDIO] macOS CoreAudio speaker active (48 kHz polyphonic AudioQueue; hardware.kube32.io/speaker advertised)" << std::endl;
    return true;
}

static void release_mac_audio() {
    if (s_mac_audio) {
        s_mac_audio->close();
        delete s_mac_audio;
        s_mac_audio = nullptr;
    }
}
#else
static bool install_mac_audio(const SimOptions& opts) {
    if (opts.mac_audio) {
        std::cerr << "kube32-sim: --mac-audio needs a macOS host" << std::endl;
        std::exit(2);
    }
    if (opts.board == "macos") {
        std::cout << "[AUDIO] --board macos has macOS CoreAudio speaker; on this host its speaker is not enabled" << std::endl;
    }
    return false;
}
static void release_mac_audio() {}
#endif

int main(int argc, char* argv[]) {
    // Make each worker log line visible even when the console is piped.
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);
#if defined(SIGPIPE)
    std::signal(SIGPIPE, SIG_IGN);
#endif

    SimOptions opts = parse_sim_args(argc, argv);
    const bool scoped = opts.token.rfind(kube32::api::kWorkerTokenPrefix, 0) == 0;
    if (scoped && (opts.role != "worker" || opts.node_name.empty() || kube32::api::worker_token_name(opts.token) != opts.node_name)) {
        std::cerr << "kube32-sim: worker credential requires its own --node-name and --role worker\n";
        return 2;
    }
    if (!opts.api_ca.empty() && opts.role != "worker") {
        std::cerr << "kube32-sim: --api-ca applies to --role worker\n";
        return 2;
    }

    // Host has memory to spare: 16 KiB per pod log ring (the device keeps 2 KiB)
    kube32::runtime::PodLogStore::runtime().set_ring_capacity(16 * 1024);
    kube32::runtime::PodLogStore::apiserver().set_ring_capacity(16 * 1024);
    // The kubelets of this process (in-process workers too) share one store:
    // a log ring for every pod each of them admits
    kube32::runtime::PodLogStore::runtime().set_max_pods(kube32::kubelet::KubeletConfig{}.max_pods * (1 + opts.workers.size()));

    std::cout << "==================================================================" << std::endl;
    std::cout << "  Kube32 Embedded Cluster Host Simulation Daemon (kube32-sim)     " << std::endl;
    std::cout << "  Role: " << opts.role << " | Node: " << opts.node_name << " (ID: " << opts.node_id << ")" << std::endl;
    std::cout << "  Port: " << opts.port << " | IPC Port: " << opts.ipc_port << std::endl;
    std::cout << "==================================================================" << std::endl;

    if (!kube32::osal::Socket::init_networking()) {
        std::cerr << "[FATAL] Failed to initialize host networking." << std::endl;
        return 1;
    }

    // Initialize Channel IPC
    kube32::ipc::ChannelManager::instance().init(opts.node_id, opts.ipc_port - opts.node_id);
    kube32::ipc::ChannelManager::instance().set_local_identity(opts.node_id, opts.node_name);
    for (const auto& p : opts.peers) {
        // name:id:port
        size_t c1 = p.find(':');
        size_t c2 = (c1 == std::string::npos) ? std::string::npos : p.find(':', c1 + 1);
        if (c1 == std::string::npos || c2 == std::string::npos) continue;
        kube32::ipc::PeerInfo info;
        info.node_name = p.substr(0, c1);
        info.node_id = static_cast<uint32_t>(std::stoul(p.substr(c1 + 1, c2 - c1 - 1)));
        info.endpoint.is_espnow = false;
        info.endpoint.ip_address = "127.0.0.1";
        info.endpoint.udp_port = static_cast<uint16_t>(std::stoul(p.substr(c2 + 1)));
        info.endpoint.node_id = info.node_id;
        kube32::ipc::ChannelManager::instance().add_peer(info);
    }
    kube32::ipc::ChannelManager::instance().start_background(2000);
    // Pods may emit events and print to the stand-in display from their first call
    kube32::app::install_default_platform_hooks();
    {
        // The stand-in display's size and the mock touch panel (MockHal)
        kube32::runtime::AppPlatformHooks hooks = kube32::runtime::app_platform_hooks();
        hooks.display_info = [](kube32::hal::DisplayInfo& info) -> int32_t {
            info = {240, 135, kube32::hal::KUBE32_DISPLAY_RGB565};
            return kube32::hal::HAL_OK;
        };
        hooks.touch_read = [](kube32::hal::TouchPoint* out, uint32_t max) -> int32_t {
            return kube32::hal::MockHal::instance().touch_read(out, max);
        };
        kube32::runtime::set_app_platform_hooks(hooks);
    }
    kube32::hal::LinuxBoard* linux_board = install_linux_board(opts);
    if (linux_board && opts.role == "standalone") {
        // The board's devices are one node's: in-process workers would
        // advertise them too and draw on the same panel
        if (!opts.workers_set) opts.workers.clear();
        else if (!opts.workers.empty())
            std::cout << "[BOARD] the in-process workers share the board's devices with " << opts.kubelet_name << std::endl;
    }
    if (!opts.sim_mic.empty() && !install_sim_mic(opts.sim_mic)) return 2;
    if (!opts.sim_devices.empty()) {
        // The devices the nodes offer: the display, keyboard and speaker
        // stand-ins print what pods do, the keyboard has no keys
        uint32_t devices = 0;
        if (linux_board || !kube32::models::parse_devices(opts.sim_devices, devices)) {
            std::cerr << "kube32-sim: --sim-devices: "
                      << (linux_board ? "the board's own devices serve this process"
                                      : "a list of tft-display, keyboard, touch, speaker, microphone, led, camera, interact, imu, motor, qr-scanner")
                      << std::endl;
            return 2;
        }
        kube32::hal::BoardProfile profile = kube32::hal::CapabilityFirewall::instance().board_profile();
        profile.onboard_devices = devices & ~kube32::hal::KUBE32_CAP_CHIP_TEMP;   // the chip's temperature is offered anyway
        kube32::hal::CapabilityFirewall::instance().set_board_profile(profile);
        if (devices & kube32::hal::KUBE32_CAP_LED) {
            kube32::runtime::AppPlatformHooks hooks = kube32::runtime::app_platform_hooks();
            hooks.led_set = [](uint32_t index, uint32_t rgb) -> int32_t {
                if (index != 0) return kube32::hal::HAL_ERR_INVAL;
                std::printf("[LED] #%06x\n", static_cast<unsigned>(rgb));
                std::fflush(stdout);   // as the other stand-ins print: whole lines, at once
                return kube32::hal::HAL_OK;
            };
            kube32::runtime::set_app_platform_hooks(hooks);
        }
        if (devices & kube32::hal::KUBE32_CAP_QR_SCANNER) {
            kube32::runtime::AppPlatformHooks hooks = kube32::runtime::app_platform_hooks();
            hooks.qr_scan = [](char*, uint32_t, uint32_t) -> int32_t {
                return kube32::hal::HAL_ERR_AGAIN;
            };
            kube32::runtime::set_app_platform_hooks(hooks);
        }
        if (devices & kube32::hal::KUBE32_CAP_SPEAKER) {
            kube32::runtime::AppPlatformHooks hooks = kube32::runtime::app_platform_hooks();
            if (!hooks.audio_play) {
                hooks.audio_play = [](const int16_t*, uint32_t count, uint32_t rate, uint32_t vol) -> int32_t {
                    if (rate < 8000 || rate > 48000) return kube32::hal::HAL_ERR_INVAL;
                    if (count > rate) count = rate;
                    std::printf("[AUDIO] %u samples @ %u Hz (%u%%)\n", static_cast<unsigned>(count),
                                static_cast<unsigned>(rate), static_cast<unsigned>(vol));
                    std::fflush(stdout);
                    return static_cast<int32_t>(count);
                };
                kube32::runtime::set_app_platform_hooks(hooks);
            }
        }
        std::cout << "[SIM] devices offered: " << kube32::models::devices_text(profile.onboard_devices) << std::endl;
    }
    const bool mac_audio_active = install_mac_audio(opts);
    if (mac_audio_active && opts.role == "standalone") {
        if (!opts.workers_set) opts.workers.clear();
        else if (!opts.workers.empty())
            std::cout << "[AUDIO] in-process workers share the Mac speaker with " << opts.kubelet_name << std::endl;
    }

    // Local image registry from the embedded table
    {
        size_t n = 0;
        const auto* imgs = kube32::embedded::images(n);
        kube32::runtime::ImageRegistry::instance().add_all(imgs, n);
        std::cout << "[INIT] Image registry: " << n << " embedded image(s)" << std::endl;
    }

    // The host has no PSRAM. The simulator reserves a block of host memory as
    // its stand-in, the way the control plane board reserves its PSRAM pod
    // pool; nodes report it as esp32.io/psram.
    if (opts.system_reserved_set) {
        kube32_pool_set_psram_reserve(opts.system_reserved);
        std::cout << "[SIM] system reserve: " << (opts.system_reserved / 1024) << " KiB (--system-reserved)" << std::endl;
    }
    if (opts.psram_bytes > 0) {
        kube32_pool_reserve_external(static_cast<size_t>(opts.psram_bytes));
        std::cout << "[SIM] PSRAM stand-in: " << (kube32_pool_block_size() / 1024) << " KiB of host memory (--psram)" << std::endl;
        // The board's PSRAM besides the block, which pods' code, structures
        // and smaller memories come from
        if (opts.heap_budget_set) {
            kube32_pool_set_heap_budget(opts.heap_budget);
            std::cout << "[SIM] PSRAM besides the block: " << (opts.heap_budget / 1024) << " KiB (--heap-budget)" << std::endl;
        }
    } else if (opts.board_without_psram) {
        // A board without PSRAM, as main_esp32.cpp sets it up: the 80 KiB pod
        // pool, the 28 KiB interpreter stack, and pods limited to the heap the
        // board has (--heap-budget) less the system's 24 KiB
        kube32_pool_reserve(80 * 1024);
        kube32_pool_reserve_stack(28672);
        const size_t interp = kube32_pool_stack_size();
        kube32_interp_stack_set(kube32_pool_stack_alloc(interp), interp);
        kube32_pool_set_heap_budget(opts.heap_budget);
        std::cout << "[SIM] board without PSRAM: " << (kube32_pool_block_size() / 1024) << " KiB pod pool, " << (interp / 1024)
                  << " KiB interpreter stack, " << (opts.heap_budget / 1024) << " KiB heap (--heap-budget)" << std::endl;
    }

    // Pod workers as on a board with PSRAM: two threads, "cores" 1 and 0,
    // each ticking its pods and delivering their events. One core models a
    // board without PSRAM: the tick loop below and the event thread.
    const int pod_cores = opts.pod_cores > 0 ? opts.pod_cores : (opts.board_without_psram ? 1 : 2);
    // A failed join or startup can return before either role's shutdown
    // path. Never let static teardown dismantle a live worker's wait queue.
    struct PodThreads {
        bool stopped{false};
        void stop() {
            if (!stopped) kube32::runtime::AppPodHost::instance().stop_workers();
            stopped = true;
        }
        ~PodThreads() { stop(); }
    } pod_threads;
    if (pod_cores > 1) {
        std::vector<kube32::runtime::PodWorkerOptions> workers(2);
        workers[0].core = 1;
        workers[1].core = 0;
        kube32::runtime::AppPodHost::instance().start_workers(workers);
    }
    const bool pod_workers = kube32::runtime::AppPodHost::instance().worker_count() > 0;

    // Simulated I2C parts on the node's bus: found by discovery, read by drivers
    if (!opts.sim_i2c.empty()) {
        std::string why;
        if (!kube32::hal::MockHal::instance().attach_parts(opts.sim_i2c, why)) {
            std::cerr << "kube32-sim: --sim-i2c: " << why << std::endl;
            return 2;
        }
        std::cout << "[SIM] simulated I2C parts on bus 0: " << opts.sim_i2c << std::endl;
    }

    // Node storage: the simulated microSD card (the KUBE32_SD_ROOT directory)
    // when set, otherwise --data-dir standing in for internal flash
    if (kube32::hal::node_storage_mount(true, opts.data_dir)) {
        kube32::hal::NodeStorageInfo si = kube32::hal::node_storage_info();
        std::cout << "[STORAGE] " << kube32::hal::storage_medium_name(si.medium) << " at " << si.root << ": "
                  << (si.total_bytes / (1024 * 1024)) << " MB total, " << (si.free_bytes / (1024 * 1024)) << " MB free" << std::endl;
    } else {
        std::cout << "[STORAGE] none: " << kube32::hal::node_storage_info().error << std::endl;
    }
    // Blobs (storage/blob_store.hpp): a file in --data-dir standing in for
    // the board's flash region, and kube32/blobs on the simulated card
    static std::unique_ptr<kube32::storage::FlashBlobStore> flash_blobs;
    static kube32::storage::CardBlobStore card_blobs;
    if (opts.blob_region_bytes > 0) {
        ::mkdir(opts.data_dir.c_str(), 0755);
        const std::string path = opts.data_dir + "/blobs.img";
        const size_t bytes = opts.blob_region_bytes / kube32::storage::kBlobPage * kube32::storage::kBlobPage;
        if (auto region = kube32::storage::create_file_blob_region(path, bytes)) {
            flash_blobs = std::make_unique<kube32::storage::FlashBlobStore>(std::move(region), false);
            std::cout << "[BLOBS] flash region " << path << ": " << flash_blobs->capacity_bytes() << " bytes, "
                      << flash_blobs->list().size() << " blob(s)" << std::endl;
        } else {
            std::cout << "[BLOBS] cannot create the flash region " << path << " (" << bytes << " bytes)" << std::endl;
        }
    }
    kube32::storage::set_node_blob_stores(flash_blobs.get(), &card_blobs);

    // The interpreter's speed on this host (Node annotation kube32.io/interp-mops)
    char interp_mops[16];
    snprintf(interp_mops, sizeof(interp_mops), "%.2f", kube32::runtime::measure_interp_mops());
    std::cout << "[SIM] interpreter: " << interp_mops << " million wasm3 operations/s" << std::endl;
    // and whether it computes 64-bit integer values right (kube32.io/interp-check)
    const std::string interp_i64 = kube32::runtime::check_interp_i64();
    const std::string interp_check = interp_i64.empty() ? "ok" : "failed: " + interp_i64;
    std::cout << "[SIM] interpreter check: " << interp_check << std::endl;

    kube32::cluster::Config link;
    const char* roster = std::getenv("K32_LINK");
    if (roster) {
        if (const char* key = std::getenv("K32_LINK_KEY")) link.key = key;
        if (const char* key = std::getenv("K32_VOTE_KEY")) link.voter_key = key;
        link.directory = opts.data_dir;
        link.api = opts.port;
        link.dynamic_proxy_on_voter = true;
        if (const char* port = std::getenv("K32_PROXY_PORT")) {
            char* end = nullptr;
            long value = std::strtol(port, &end, 10);
            if (*end || value < 1 || value > 65535) return 2;
            link.proxy = static_cast<uint16_t>(value);
        }
        if (!link.parse(roster) || (opts.role != "worker" && !link.api) || !link.proxy ||
            link.is_worker() != (opts.role == "worker") ||
            (link.voters > 1 && opts.enable_flash) || !kube32::cluster::start(link)) {
            std::cerr << "[FATAL] invalid cluster link, voter state or socket binding" << std::endl;
            return 2;
        }
    }
    if (opts.role == "worker") {
        // WORKER ROLE
        std::string master_host = "127.0.0.1";
        uint16_t master_port = 6443;
        bool secure_api = scoped || !opts.api_ca.empty() || opts.tls;

        if (roster) {
            master_port = kube32::cluster::proxy_port();
        } else if (!opts.join_url.empty() && opts.join_url != "auto") {
            if (!parse_join(opts.join_url, master_host, master_port, secure_api)) {
                std::cerr << "[FATAL] Invalid --join endpoint. Use https://host:port with --api-ca or --tls.\n";
                return 2;
            }
        } else {
            // Auto-discovery via mDNS
            if (secure_api && opts.api_ca.empty()) {
                std::cerr << "[FATAL] HTTPS discovery needs --api-ca or an explicit --join server name.\n";
                return 2;
            }
            std::cout << "[M4-NET] Discovering Kube32 Control Plane via ZeroConf mDNS..." << std::endl;
            auto mdns = kube32::net::create_mdns_discovery();
            kube32::net::ServiceEndpoint ep;
            if (mdns->discover_service("_kube32-api._tcp", 3000, ep)) {
                master_host = ep.host_ip;
                master_port = ep.port;
                std::cout << "[M4-NET] Discovered Control Plane at " << master_host << ":" << master_port << std::endl;
            } else {
                std::cout << "[M4-NET] mDNS discovery timed out, falling back to 127.0.0.1:6443" << std::endl;
            }
        }

        // The API server is read through `api` from here on: the worker
        // dials another address when the control plane announces one
        ApiEndpoint api(master_host, master_port);
        kube32::net::TlsPeer::Ptr api_tls;
        if (secure_api) {
            std::string why;
            if (!opts.api_ca.empty()) {
                std::ifstream in(opts.api_ca, std::ios::binary);
                std::string pem(65536, '\0');
                in.read(pem.data(), static_cast<std::streamsize>(pem.size()));
                if (!in.eof() || in.gcount() <= 0 || in.bad()) {
                    std::cerr << "[FATAL] Cannot read --api-ca. Expected a PEM file under 64 KiB.\n";
                    return 2;
                }
                pem.resize(static_cast<size_t>(in.gcount()));
                api_tls = kube32::net::TlsPeer::board(pem, why);
            } else {
                api_tls = kube32::net::TlsPeer::create(master_host, "", kube32::osal::TlsClient::Roots::SystemAndProvided, why);
            }
            if (!api_tls) {
                std::cerr << "[FATAL] Cannot configure API TLS: " << why << std::endl;
                return 2;
            }
        } else if (!opts.token.empty() && !kube32::net::is_loopback_host(master_host)) {
            std::cerr << "[WORKER] WARNING: HTTP sends the API token in clear text. Use --api-ca with HTTPS.\n";
        }

        // The address the node reports follows the network: with --node-ip
        // auto, and without --node-ip when the API server is not on this
        // host, it is the local address the system uses toward the API
        // server, read again before every registration and heartbeat. A
        // failed read (no route) leaves the address as it was.
        const bool node_ip_auto = opts.node_ip == "auto" || (!opts.node_ip_set && !kube32::net::is_loopback_host(master_host));
        std::string node_ip = opts.node_ip == "auto" ? "127.0.0.1" : opts.node_ip;
        std::function<std::string()> node_ip_now;
        if (node_ip_auto) {
            node_ip_now = [&api] { return kube32::osal::Socket::local_address_toward(api.host().c_str(), api.port()); };
            const std::string found = node_ip_now();
            node_ip = found.empty() ? "127.0.0.1" : found;
            std::cout << "[NET] node address " << node_ip << " (follows the route to " << master_host << ")" << std::endl;
        }
        // A control plane sends HELLO to the peers it knows and to the
        // addresses of its Nodes, which are out of date after a move. The
        // broadcast reaches it where it is now: it adds this worker as a
        // peer and its next HELLO, with its API address, comes back.
        if (!kube32::net::is_loopback_host(master_host)) kube32::ipc::ChannelManager::instance().add_seed_peer("255.255.255.255", 7400);

        auto wasm_runtime = kube32::runtime::create_wasm_runtime();
        kube32::kubelet::KubeletConfig kubelet_cfg;
        kubelet_cfg.node_name = opts.node_name;
        kubelet_cfg.api_server_host = master_host;
        kubelet_cfg.api_server_port = master_port;
        kubelet_cfg.api_tls = api_tls;
        kubelet_cfg.node_ip = node_ip;
        kubelet_cfg.node_ip_provider = node_ip_now;
        kubelet_cfg.heartbeat_interval_ms = opts.lease_interval_ms;
        kubelet_cfg.api_token = opts.token;
        kubelet_cfg.node_labels["kube32.io/board"] = opts.board;
        kubelet_cfg.node_labels["kube32.io/maturity"] = kube32::hal::hardware_maturity_str(
            linux_board ? linux_board->maturity() : kube32::hal::KUBE32_CHIP_MATURITY);
        // A Linux board's buses and devices are the board's own
        if (!linux_board) kubelet_cfg.node_labels[kube32::models::kLabelSimulator] = "true";
        static kube32::hal::I2cDiscovery discovery;
        kubelet_cfg.node_label_source = [] {
            discovery.scan();
            return discovery.labels();
        };
        kubelet_cfg.node_annotation_source = [] {
            return std::map<std::string, std::string>{{kube32::models::kAnnotationI2cDevices, discovery.annotation()}};
        };
        kubelet_cfg.node_label_prefix = "i2c.kube32.io/";
        kubelet_cfg.node_annotations["kube32.io/interp-mops"] = interp_mops;
        kubelet_cfg.node_annotations["kube32.io/interp-check"] = interp_check;
        // As a board without PSRAM starts its pods: one per sync pass
        if (opts.board_without_psram) kubelet_cfg.max_starts_per_sync = 1;
        auto worker_slots = sim_slots(opts.data_dir + "/firmware", sim_firmware(argv[0]), opts.firmware_slot_bytes);
        kubelet_cfg.firmware_slots = worker_slots;

        // k32_http_call: Services resolved through the API server; the
        // kubelet keeps the NetworkPolicies of this node's namespaces;
        // https:// calls go to the control plane's egress gateway
        auto api_client = std::make_shared<kube32::kubelet::HttpKubeClient>(master_host, master_port, api_tls);
        api_client->set_bearer_token(opts.token);
        auto api_get = [api_client](const std::string& path, std::string& body) { return api_client->get(path, body); };
        kubelet_cfg.network_policies = std::make_shared<kube32::net::NodeNetworkPolicies>();
        kube32::app::ServiceClientOptions sc_opts;
        sc_opts.gateway_host = master_host;
        sc_opts.gateway_port = master_port;
        sc_opts.gateway_token = opts.token;
        sc_opts.gateway_tls = api_tls;
        // A use of an OnDemand Device: the activate subresource; the answer's body is not kept
        sc_opts.activate_device = [api_client](const std::string& ns, const std::string& name, std::string_view caller) {
            auto head = [](int, std::string_view) { return true; };
            auto skip = [](const char*, size_t) { return true; };
            return api_client->request("POST", "/apis/kube32.io/v1/namespaces/" + ns + "/devices/" + name + "/activate?pod=" + std::string(caller), "{}", head, skip) == 200;
        };
        sc_opts.node_name = opts.node_name;
        kube32::app::ServiceClient service_client(kube32::app::make_api_service_resolver(api_get), sc_opts,
                                                  kube32::app::make_node_egress_source(kubelet_cfg.network_policies, api_get));
        kube32::app::install_service_client(&service_client);

        // Bind before registration. The public certificate and actual port
        // must describe a listening endpoint, including with --pod-port 0.
        kube32::app::PodServerOptions po;
        po.port = opts.pod_port;
        po.workers = 2;
        po.worker_stack = 262144;
        po.token = opts.token;
        if (api_tls) {
            std::string error;
            po.kubelet_tls = kube32::osal::TlsServer::create({kube32::net::kKubeletServerName}, {}, {}, {}, error);
            if (!po.kubelet_tls) {
                std::cerr << "[FATAL] Cannot configure kubelet TLS: " << error << std::endl;
                return 1;
            }
            kubelet_cfg.kubelet_tls = po.kubelet_tls;
            if (!kube32::api::worker_serving_token(opts.token, po.kubelet_tls->certificate_pem(), po.token)) {
                std::cerr << "[FATAL] Cannot configure the kubelet serving credential\n";
                return 1;
            }
        }
        kube32::app::PodServer pod_server(po);
        if (!pod_server.start()) return 1;
        kubelet_cfg.kubelet_port = pod_server.server()->local_port();

        auto kubelet = std::make_unique<kube32::kubelet::Kubelet>(kubelet_cfg, *wasm_runtime);
        if (!kubelet->start()) {
            std::cerr << "[FATAL] Failed to start Kubelet worker agent." << std::endl;
            return 1;
        }
        if (roster) {
            kube32::cluster::set_local_worker(opts.node_name, kubelet_cfg.kubelet_port,
                                              [k = kubelet.get()]() { if (k) k->request_sync(); });
        }
        // Back after a graceful leave: schedulable again, once the Node is
        // seen without kube32.io/left (the control plane may still write
        // back the Node it last saw while the node was away)
        uint64_t next_left_check = 0;
        bool left_checked = scoped;  // Only an operator can remove a cordon.
        auto rejoin = [&] {
            const uint64_t now = kube32::osal::System::get_uptime_ms();
            if (left_checked || now < next_left_check) return;
            next_left_check = now + 2000;
            std::string left;
            const int st = api_client->get_node_annotation(opts.node_name, "kube32.io/left", left);
            if (st == 200 && left.empty()) {
                left_checked = true;
            } else if (st == 200 && api_client->request_status("PATCH", "/api/v1/nodes/" + opts.node_name,
                                             "{\"spec\":{\"unschedulable\":null},\"metadata\":{\"annotations\":{\"kube32.io/left\":null}}}",
                                             "application/merge-patch+json") == 200) {
                std::cout << "[SIM] " << opts.node_name << " is schedulable again" << std::endl;
            }
        };

        std::cout << "[READY] Kubelet worker agent running for " << opts.node_name
                  << " -> " << (api_tls ? "https://" : "http://") << master_host << ":" << master_port << std::endl;
        if (linux_board) linux_board->show_ready(node_ip, "http://" + master_host + "/");

        // As on the boards (net::ApiFollower): after kApiSilenceBeforeFollowMs
        // without an answer the worker dials its --join address again, or the
        // address its control plane announces, once a kube32 API server
        // answers there, at the same port. Pods keep running, and are ticked
        // while the probes wait on a thread of their own.
        std::atomic<bool> following{true};
        std::thread follow_thread([&] {
            kube32::net::ApiFollower follower(master_host, master_host);
            uint64_t quiet_since = kube32::osal::System::get_uptime_ms();
            while (following.load()) {
                kube32::osal::Thread::sleep_ms(1000);
                const uint64_t now = kube32::osal::System::get_uptime_ms();
                const std::string from = follower.current();
                const uint16_t port = api.port();
                const std::string next = follower.poll(now, kubelet->last_sync_ok_ms(), quiet_since,
                    kube32::ipc::ChannelManager::instance().api_announcements(),
                    [port, &api_tls](const std::string& host) {
                        return kube32::net::api_server_answers(host, port, kube32::net::kApiProbeTimeoutMs, api_tls.get());
                    });
                if (next.empty()) continue;
                std::cout << "[NET] no answer from " << from << "; " << (next == follower.home() ? "the home address " : "the announced address ")
                          << next << " answers, switching" << std::endl;
                api.set_host(next);
                api_client->set_server(next, port);
                kubelet->set_api_server(next, port);
                service_client.set_gateway(next, port);
                quiet_since = now;
            }
        });

        // As on the boards: a pod is ticked once per kube32.io/tick-interval;
        // one whose k32_tick returns >0 has work left and is ticked again
        // after 10 ms.
        auto tick = [pod_workers] {
            const uint32_t wait = pod_workers ? 250 : kube32::runtime::AppPodHost::instance().tick_due(kube32::osal::System::get_uptime_ms(), 250);
            kube32::osal::Thread::sleep_ms(std::max<uint32_t>(wait, 10));
        };
        bool rebooting = false;
        while (g_sim_running.load()) {
            tick();
            if (!roster) rejoin();
            if (worker_slots->reboot_requested()) {
                std::cout << "[SIM] " << opts.node_name << " switched firmware slots: start kube32-sim again to boot it" << std::endl;
                rebooting = true;
                break;
            }
        }
        following.store(false);
        follow_thread.join();
        // A signal: the worker leaves the cluster while its kubelet and pod
        // server still serve the moves
        bool emptied = false;
        if (!rebooting && !scoped) {
            std::atomic<bool> left{false};
            std::thread leave([&] {
                emptied = leave_cluster(*api_client, opts.node_name);
                left.store(true);
            });
            while (!left.load()) tick();
            leave.join();
        }

        std::cout << "\n[SHUTDOWN] Stopping Kubelet worker agent..." << std::endl;
        pod_server.stop();
        kubelet->stop();
        pod_threads.stop();
        kube32::app::install_service_client(nullptr);
        // After the kubelet stops, so no heartbeat registers the Node again
        if (scoped && !rebooting) {
            // Keep the Node and its operator-owned labels and taints.
            // Lease expiry still covers a crash or a disconnected worker.
            const int st = api_client->request_status("PATCH", "/api/v1/nodes/" + opts.node_name,
                R"({"status":{"conditions":[{"type":"Ready","status":"False","reason":"KubeletStopped"}]}})",
                "application/strategic-merge-patch+json");
            std::cout << "[LEAVE] updated readiness for " << opts.node_name << ": HTTP " << st << std::endl;
        } else if (emptied) {
            const int node_st = api_client->request_status("DELETE", "/api/v1/nodes/" + opts.node_name, "",
                                         "application/json");
            api_client->request_status("DELETE",
                     "/apis/coordination.k8s.io/v1/namespaces/kube-node-lease/leases/" + opts.node_name, "", "application/json");
            std::cout << "[LEAVE] deleted Node " << opts.node_name << ": HTTP " << node_st << std::endl;
        }
        release_linux_board();
        release_mac_audio();
        kube32::cluster::stop();
        kube32::ipc::ChannelManager::instance().shutdown();
        kube32::osal::Socket::cleanup_networking();
        return 0;
    }

    // CONTROL PLANE / STANDALONE ROLE
    const bool replicated_cp = roster && link.voters > 1;
    const kube32::hal::FirmwareInfo builtin_firmware = sim_firmware(argv[0]);
    auto cp_slots = sim_slots(opts.data_dir + "/firmware", builtin_firmware, opts.firmware_slot_bytes);
    const std::string local_node = (opts.role == "standalone") ? opts.kubelet_name : opts.node_name;

    const bool node_ip_auto = opts.node_ip == "auto";
    auto route_address = [] { return kube32::osal::Socket::local_address_toward(kRouteProbeHost, 9); };
    std::function<std::string()> node_ip_now;
    std::string node_ip = opts.node_ip;
    if (node_ip_auto) {
        node_ip_now = route_address;
        node_ip = route_address();
        if (node_ip.empty()) node_ip = "127.0.0.1";
        std::cout << "[NET] node address " << node_ip << " (follows the default route)" << std::endl;
    }
    auto announce_api = [&] {
        kube32::ipc::ChannelManager::instance().set_announced_api(
            node_ip_auto ? route_address() : (opts.node_ip_set ? opts.node_ip : std::string()));
    };

    std::unique_ptr<kube32::storage::FlashRegion> journal;
    if (opts.enable_flash) {
        const std::string dir = kube32::hal::node_storage_path("store");
        if (!dir.empty() && kube32::hal::node_storage_make_dirs(dir)) {
            journal = kube32::storage::create_file_flash_region(dir + "/journal.img", 4 * 1024 * 1024);
        }
        if (!journal) {
            std::cerr << "[FATAL] --enable-flash requires a writable journal in the data directory" << std::endl;
            return 1;
        }
    }

    std::unique_ptr<kube32::kubelet::Kubelet> local_kubelet;
    std::vector<std::unique_ptr<kube32::kubelet::Kubelet>> worker_kubelets;
    std::vector<kube32::kubelet::KubeletConfig> worker_configs;
    std::unique_ptr<kube32::runtime::Runtime> wasm_runtime;
    std::unique_ptr<kube32::app::PodServer> pod_server;
    std::shared_ptr<kube32::kubelet::HttpKubeClient> standby_svc_api;
    std::unique_ptr<kube32::app::ServiceClient> standby_service_client;

    if (opts.role == "standalone") {
        kube32::app::PodServerOptions po;
        po.port = opts.pod_port;
        po.worker_stack = 262144;
        po.token = opts.token;
        pod_server = std::make_unique<kube32::app::PodServer>(po);
        if (!pod_server->start()) pod_server.reset();
        wasm_runtime = kube32::runtime::create_wasm_runtime();
        if (replicated_cp && kube32::cluster::proxy_port() != 0) {
            standby_svc_api = std::make_shared<kube32::kubelet::HttpKubeClient>("127.0.0.1", kube32::cluster::proxy_port());
            standby_svc_api->set_bearer_token(opts.token);
            auto api_get = [api = standby_svc_api](const std::string& path, std::string& body) { return api->get(path, body); };
            auto net_pol = std::make_shared<kube32::net::NodeNetworkPolicies>();
            kube32::app::ServiceClientOptions sc_opts;
            sc_opts.gateway_host = "127.0.0.1";
            sc_opts.gateway_port = kube32::cluster::proxy_port();
            sc_opts.gateway_token = opts.token;
            sc_opts.node_name = local_node;
            standby_service_client = std::make_unique<kube32::app::ServiceClient>(
                kube32::app::make_api_service_resolver(api_get), sc_opts,
                kube32::app::make_node_egress_source(net_pol, api_get));
            kube32::app::install_service_client(standby_service_client.get());
        }
    }

    auto start_local_kubelets = [&](uint16_t target_api_port) {
        if (opts.role != "standalone" || local_kubelet) return;
        kube32::kubelet::KubeletConfig kubelet_cfg;
        kubelet_cfg.node_name = opts.kubelet_name;
        kubelet_cfg.control_plane = true;
        kubelet_cfg.api_server_host = "127.0.0.1";
        kubelet_cfg.api_server_port = target_api_port;
        kubelet_cfg.node_ip = node_ip;
        kubelet_cfg.node_ip_provider = node_ip_now;
        kubelet_cfg.heartbeat_interval_ms = opts.lease_interval_ms;
        kubelet_cfg.api_token = opts.token;
        kubelet_cfg.node_labels["kube32.io/board"] = opts.board;
        kubelet_cfg.node_labels["kube32.io/maturity"] = kube32::hal::hardware_maturity_str(
            linux_board ? linux_board->maturity() : kube32::hal::KUBE32_CHIP_MATURITY);
        if (!linux_board) kubelet_cfg.node_labels[kube32::models::kLabelSimulator] = "true";
        static kube32::hal::I2cDiscovery discovery;
        kubelet_cfg.node_label_source = [] {
            discovery.scan();
            return discovery.labels();
        };
        kubelet_cfg.node_annotation_source = [] {
            return std::map<std::string, std::string>{{kube32::models::kAnnotationI2cDevices, discovery.annotation()}};
        };
        kubelet_cfg.node_label_prefix = "i2c.kube32.io/";
        kubelet_cfg.node_annotations["kube32.io/interp-mops"] = interp_mops;
        kubelet_cfg.node_annotations["kube32.io/interp-check"] = interp_check;
        kubelet_cfg.kubelet_port = pod_server ? pod_server->server()->local_port() : 0;
        kubelet_cfg.firmware_slots = cp_slots;
        kubelet_cfg.firmware.local_staging = true;
        local_kubelet = std::make_unique<kube32::kubelet::Kubelet>(kubelet_cfg, *wasm_runtime);
        if (!local_kubelet->start()) std::cerr << "[KUBELET] failed to start " << opts.kubelet_name << std::endl;
        if (roster) {
            kube32::cluster::set_local_worker(opts.kubelet_name, kubelet_cfg.kubelet_port,
                                              [k = local_kubelet.get()]() { if (k) k->request_sync(); });
        }

        for (const auto& worker : opts.workers) {
            kube32::kubelet::KubeletConfig wcfg = kubelet_cfg;
            wcfg.node_name = worker;
            wcfg.control_plane = false;
            wcfg.node_labels["kube32.io/board"] = opts.worker_board;
            wcfg.node_labels[kube32::models::kLabelSimulator] = "true";
            wcfg.node_label_source = nullptr;
            wcfg.node_annotation_source = nullptr;
            wcfg.node_label_prefix.clear();
            wcfg.firmware_slots = sim_slots(opts.data_dir + "/firmware-" + worker, builtin_firmware, opts.firmware_slot_bytes);
            wcfg.firmware.local_staging = false;
            worker_configs.push_back(wcfg);
            worker_kubelets.push_back(std::make_unique<kube32::kubelet::Kubelet>(wcfg, *wasm_runtime));
            if (!worker_kubelets.back()->start()) std::cerr << "[KUBELET] failed to start " << worker << std::endl;
        }
        if (linux_board) {
            const uint16_t app_port = opts.ingress_port > 0 ? opts.ingress_port : opts.port;
            linux_board->show_ready(node_ip, "http://" + node_ip + (app_port == 80 ? "" : ":" + std::to_string(app_port)) + "/");
        }
    };

    if (replicated_cp && opts.role == "standalone" && kube32::cluster::proxy_port() != 0) {
        start_local_kubelets(kube32::cluster::proxy_port());
    }

    struct ControlPlaneServices {
        std::unique_ptr<kube32::storage::Store> store;
        std::unique_ptr<kube32::controller::NodeLifecycleController> node_lifecycle;
        std::unique_ptr<kube32::scheduler::Scheduler> scheduler;
        std::unique_ptr<kube32::controller::DeploymentController> deployments;
        std::unique_ptr<kube32::controller::WorkloadController> workloads;
        std::unique_ptr<kube32::osal::TlsServer> tls;
        std::unique_ptr<kube32::api::HttpServer> server;
        std::unique_ptr<kube32::api::NodeProxyHandler> node_proxy;
        std::unique_ptr<kube32::api::CheckpointApi> checkpoint_api;
        std::unique_ptr<kube32::api::FirmwareApi> firmware_api;
        std::unique_ptr<kube32::controller::FirmwareRolloutController> firmware_rollouts;
        std::unique_ptr<kube32::controller::DeviceController> devices;
        std::unique_ptr<kube32::osal::TlsClient> tls_client;
        std::unique_ptr<kube32::app::ServiceClient> service_client;
        std::unique_ptr<kube32::app::EgressGateway> egress_gateway;
        std::unique_ptr<kube32::controller::CheckpointController> checkpoints;
        std::unique_ptr<kube32::net::MdnsDiscovery> mdns;
        std::unique_ptr<kube32::app::IngressController> ingress;
        uint64_t ballot{0};
        bool running{false};
    } cp;

    auto stop_cp = [&]() {
        if (!cp.running) return;
        using kube32::api::ReadyCheck;
        if (cp.server) cp.server->route_handler().diagnostics().check(ReadyCheck::Startup, false);
        if (cp.ingress) { cp.ingress->stop(); cp.ingress.reset(); }
        if (cp.mdns) { cp.mdns->stop_service_announcement(); cp.mdns.reset(); }
        kube32::app::install_service_client(standby_service_client.get());
        if (cp.server) { cp.server->stop(); cp.server.reset(); }
        cp.egress_gateway.reset();
        cp.service_client.reset();
        cp.tls_client.reset();
        if (cp.checkpoints) { cp.checkpoints->stop(); cp.checkpoints.reset(); }
        if (cp.devices) { cp.devices->stop(); cp.devices.reset(); }
        cp.firmware_rollouts.reset();
        cp.firmware_api.reset();
        cp.checkpoint_api.reset();
        cp.node_proxy.reset();
        cp.tls.reset();
        if (cp.workloads) { cp.workloads->stop(); cp.workloads.reset(); }
        if (cp.deployments) { cp.deployments->stop(); cp.deployments.reset(); }
        if (cp.scheduler) { cp.scheduler->stop(); cp.scheduler.reset(); }
        if (cp.node_lifecycle) { cp.node_lifecycle->stop(); cp.node_lifecycle.reset(); }
        if (cp.store) { cp.store->flush(true); cp.store.reset(); }
        cp.running = false;
        cp.ballot = 0;
    };

    auto start_cp = [&]() -> bool {
        stop_cp();
        kube32::storage::StoreOptions store_opts;
        store_opts.base_path = opts.data_dir;
        store_opts.enable_flash_persistence = false;
        if (journal) {
            store_opts.enable_flash_persistence = true;
            store_opts.flash_region = journal.get();
        }
        kube32::cluster::configure_store(store_opts);
        cp.store = kube32::storage::create_radix_store(store_opts);

        if (journal) {
            kube32::storage::Status rs = cp.store->recover();
            std::vector<std::string> keys;
            cp.store->list("/registry/", keys);
            std::cout << "[STORE] journal " << kube32::hal::node_storage_path("store/journal.img") << ": " << keys.size()
                      << " object(s) recovered" << (rs.ok() ? "" : " (" + rs.message + ")") << std::endl;
        }

        if (auto result = kube32::controller::initialize_namespaces(*cp.store); !result.ok())
            std::cerr << "[NAMESPACE] initialization failed: " << result.message << std::endl;

        if (roster) {
            cp.store->watch("/registry/pods/", [local_node](const kube32::storage::WatchEvent& ev) {
                if (ev.type == kube32::storage::WatchEventType::Deleted) return;
                static constexpr std::string_view kKey = "\"nodeName\":\"";
                const size_t at = ev.json.find(kKey);
                if (at == std::string::npos) return;
                const size_t from = at + kKey.size();
                const size_t to = ev.json.find('"', from);
                if (to != std::string::npos && to > from && to - from <= 63) {
                    kube32::cluster::notify_worker_sync(ev.json.substr(from, to - from));
                }
            });
        }

        kube32::controller::NodeLifecycleConfig nl_cfg;
        nl_cfg.check_interval_ms = 500;
        nl_cfg.not_ready_threshold_ms = opts.not_ready_timeout_ms;
        nl_cfg.eviction_threshold_ms = opts.eviction_timeout_ms;
        cp.node_lifecycle = std::make_unique<kube32::controller::NodeLifecycleController>(*cp.store, nl_cfg);
        if (!cp.node_lifecycle->start()) {
            std::cerr << "[FATAL] Failed to start Node Lifecycle Controller." << std::endl;
            stop_cp();
            return false;
        }
        std::cout << "[INIT] Node Lifecycle Controller active (NotReady: " << opts.not_ready_timeout_ms
                  << "ms, NoExecute: " << opts.eviction_timeout_ms << "ms)." << std::endl;

        kube32::scheduler::SchedulerConfig sched_config;
        sched_config.strategy = kube32::scheduler::ScoringStrategy::LeastAllocated;
        sched_config.reconcile_interval_ms = opts.reconcile_interval_ms;
        sched_config.node_heartbeat_timeout_ms = opts.eviction_timeout_ms;
        cp.scheduler = kube32::scheduler::create_scheduler(*cp.store, sched_config);
        if (!cp.scheduler->start()) {
            std::cerr << "[FATAL] Failed to start autonomous scheduler." << std::endl;
            stop_cp();
            return false;
        }
        std::cout << "[INIT] Autonomous scheduler started with LeastAllocated scoring." << std::endl;

        kube32::controller::DeploymentControllerConfig dc_cfg;
        dc_cfg.reconcile_interval_ms = opts.reconcile_interval_ms;
        cp.deployments = std::make_unique<kube32::controller::DeploymentController>(*cp.store, cp.scheduler.get(), dc_cfg);
        if (!cp.deployments->start()) {
            std::cerr << "[FATAL] Failed to start Deployment controller." << std::endl;
            stop_cp();
            return false;
        }
        std::cout << "[INIT] Deployment controller active." << std::endl;

        kube32::controller::WorkloadControllerConfig wc_cfg;
        wc_cfg.metrics = std::make_shared<kube32::api::MetricsRegistry>();
        wc_cfg.reconcile_interval_ms = opts.reconcile_interval_ms;
        cp.workloads = std::make_unique<kube32::controller::WorkloadController>(*cp.store, cp.scheduler.get(), wc_cfg);
        if (!cp.workloads->start()) {
            std::cerr << "[FATAL] Failed to start DaemonSet/Job controller." << std::endl;
            stop_cp();
            return false;
        }
        std::cout << "[INIT] DaemonSet and Job controller active." << std::endl;

        kube32::api::HttpServerOptions http_opts;
        http_opts.kubelet_metrics = wc_cfg.metrics;
        http_opts.host = "0.0.0.0";
        http_opts.port = opts.port;
        http_opts.backlog = 20;
        http_opts.rx_buffer_size = 16384;
        http_opts.watch_streams = 16;
        http_opts.watch_stack_bytes = 65536;
        if (opts.tls) {
            const std::string dir = kube32::hal::node_storage_path("tls");
            auto read_file = [](const std::string& path, std::string& out) {
                std::ifstream f(path, std::ios::binary);
                if (!f) return false;
                out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
                return !out.empty();
            };
            std::string err;
            auto* st_ptr = cp.store.get();
            cp.tls = kube32::osal::TlsServer::create({opts.node_name}, {},
                [&, st_ptr](std::string& key, std::string& cert) {
                    if (replicated_cp && kube32::cluster::has_voter_key()) {
                        std::string sk, sc;
                        if (st_ptr->get("/_cluster/tls_key", sk).ok() && st_ptr->get("/_cluster/tls_crt", sc).ok() &&
                            kube32::cluster::open_voter_secret(sk, key) && kube32::cluster::open_voter_secret(sc, cert)) {
                            return true;
                        }
                    }
                    if (!dir.empty() && read_file(dir + "/key.der", key) && read_file(dir + "/cert.der", cert)) {
                        if (replicated_cp && kube32::cluster::has_voter_key()) {
                            std::string sk, sc;
                            if (kube32::cluster::seal_voter_secret(key, sk) && kube32::cluster::seal_voter_secret(cert, sc)) {
                                st_ptr->put("/_cluster/tls_key", sk, true);
                                st_ptr->put("/_cluster/tls_crt", sc, true);
                            }
                        }
                        return true;
                    }
                    return false;
                },
                [&, st_ptr](const std::string& key, const std::string& cert) {
                    if (!dir.empty() && kube32::hal::node_storage_make_dirs(dir)) {
                        std::ofstream(dir + "/key.der", std::ios::binary) << key;
                        std::ofstream(dir + "/cert.der", std::ios::binary) << cert;
                    }
                    if (replicated_cp && kube32::cluster::has_voter_key()) {
                        std::string sk, sc;
                        if (kube32::cluster::seal_voter_secret(key, sk) && kube32::cluster::seal_voter_secret(cert, sc)) {
                            st_ptr->put("/_cluster/tls_key", sk, true);
                            st_ptr->put("/_cluster/tls_crt", sc, true);
                        }
                    }
                }, err);
            if (cp.tls) {
                http_opts.tls = cp.tls.get();
            } else {
                std::cerr << "[TLS] off: " << err << std::endl;
            }
        }
        cp.server = std::make_unique<kube32::api::HttpServer>(http_opts, *cp.store, cp.scheduler.get());

        using kube32::api::ReadyCheck;
        auto& diagnostics = cp.server->route_handler().diagnostics();
        diagnostics.check(ReadyCheck::Startup, false);
        diagnostics.check(ReadyCheck::NodeLifecycle, cp.node_lifecycle->is_running());
        diagnostics.check(ReadyCheck::Scheduler, cp.scheduler->is_running());
        diagnostics.check(ReadyCheck::Deployments, cp.deployments->is_running());
        diagnostics.check(ReadyCheck::Workloads, cp.workloads->is_running());

        cp.server->route_handler().set_bearer_token(opts.token);

        cp.node_proxy = std::make_unique<kube32::api::NodeProxyHandler>(*cp.store, cp.server->route_handler(), local_node,
            [](kube32::api::HttpConnection& conn, std::string_view path) {
                if (kube32::app::is_pod_checkpoint_path(path)) return kube32::app::serve_pod_checkpoint(conn, path, std::string());
                if (kube32::app::is_node_blobs_path(path)) return kube32::app::serve_node_blobs(conn, path, std::string());
                if (!kube32::app::is_node_storage_path(path)) return false;
                return kube32::app::serve_node_storage(conn, path, std::string(), 64u * 1024 * 1024);
            });
        cp.node_proxy->set_node_token(opts.token);

        cp.checkpoint_api = std::make_unique<kube32::api::CheckpointApi>(*cp.store, cp.server->route_handler(), 16u * 1024 * 1024, cp.node_proxy.get());
        cp.firmware_api = std::make_unique<kube32::api::FirmwareApi>(*cp_slots, *cp.store, cp.server->route_handler(), cp.checkpoint_api.get());
        auto* fw_api_ptr = cp.firmware_api.get();
        cp.firmware_rollouts = std::make_unique<kube32::controller::FirmwareRolloutController>(*cp.store, [fw_api_ptr] { return fw_api_ptr->staged(); });

        kube32::controller::DeviceControllerConfig dev_cfg;
        dev_cfg.reconcile_interval_ms = opts.reconcile_interval_ms;
        dev_cfg.stack_bytes = 65536;
        cp.devices = std::make_unique<kube32::controller::DeviceController>(*cp.store, cp.scheduler.get(), dev_cfg);
        diagnostics.check(ReadyCheck::Devices, cp.devices->start());
        auto* dev_ptr = cp.devices.get();
        kube32::app::DeviceDemand::Activate activate_device = [dev_ptr](const std::string& ns, const std::string& name, std::string_view) {
            dev_ptr->activate(ns, name);
            return true;
        };
        cp.server->route_handler().set_device_activator([dev_ptr](const std::string& ns, const std::string& name) { dev_ptr->activate(ns, name); });

        if (kube32::osal::tls_available()) {
            std::string roots, err;
            if (!opts.egress_ca.empty()) {
                std::ifstream f(opts.egress_ca, std::ios::binary);
                roots.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
                if (roots.empty()) std::cerr << "[EGRESS] cannot read " << opts.egress_ca << std::endl;
            }
            cp.tls_client = kube32::osal::TlsClient::create(roots, err);
            if (!cp.tls_client) std::cerr << "[EGRESS] no https:// calls: " << err << std::endl;
        }
        kube32::app::ServiceClientOptions sc_opts;
        sc_opts.response_head_bytes = 8192;
        sc_opts.tls = cp.tls_client.get();
        sc_opts.tls_stack_bytes = 262144;
        sc_opts.activate_device = activate_device;
        sc_opts.node_name = local_node;
        cp.service_client = std::make_unique<kube32::app::ServiceClient>(kube32::app::make_store_service_resolver(*cp.store), sc_opts,
                                                                         kube32::app::make_store_egress_source(*cp.store));
        kube32::app::install_service_client(cp.service_client.get());
        cp.egress_gateway = std::make_unique<kube32::app::EgressGateway>(*cp.service_client, *cp.store, cp.server->route_handler(), cp.firmware_api.get());
        cp.server->set_handler(cp.egress_gateway.get());

        if (!cp.server->start()) {
            std::cerr << "[FATAL] Failed to bind HTTP API server to port " << opts.port << std::endl;
            stop_cp();
            return false;
        }

        if (!opts.port) opts.port = cp.server->local_port();
        kube32::controller::CheckpointControllerConfig ck_cfg;
        ck_cfg.reconcile_interval_ms = opts.reconcile_interval_ms;
        ck_cfg.stack_bytes = 65536;
        ck_cfg.api_port = opts.port;
        ck_cfg.local_node = local_node;
        ck_cfg.token = opts.token;
        cp.checkpoints = std::make_unique<kube32::controller::CheckpointController>(*cp.store, cp.scheduler.get(), ck_cfg);
        diagnostics.check(ReadyCheck::Checkpoints, cp.checkpoints->start());
        if (cp.tls) std::cout << "[TLS] https://127.0.0.1:" << opts.port << " (tls-server-name kube32-apiserver)" << std::endl;
        std::cout << "[READY] Kube32 API Server listening on http://0.0.0.0:" << opts.port << std::endl;

        cp.mdns = kube32::net::create_mdns_discovery();
        std::map<std::string, std::string> txt_records = {
            {"version", "v1.33.0-kube32"},
            {"cluster_id", "kube32-cluster"},
            {"node_name", opts.node_name}
        };
        if (cp.mdns->start_service_announcement("_kube32-api._tcp", opts.port, txt_records)) {
            std::cout << "[M4-NET] Local discovery advertising _kube32-api._tcp on port " << opts.port << std::endl;
        } else {
            std::cerr << "[M4-NET] Local discovery unavailable. Point workers at --join http://127.0.0.1:" << opts.port << std::endl;
        }
        announce_api();

        if (opts.role == "standalone") {
            diagnostics.check(ReadyCheck::PodServer, pod_server != nullptr);
            start_local_kubelets(replicated_cp && kube32::cluster::proxy_port() != 0 ? kube32::cluster::proxy_port() : opts.port);
        }

        if (opts.ingress_port > 0) {
            kube32::app::IngressControllerOptions io;
            io.store = cp.store.get();
            io.local_node_name = local_node;
            io.address = [node_ip, node_ip_now]() {
                const std::string found = node_ip_now ? node_ip_now() : std::string();
                return found.empty() ? node_ip : found;
            };
            io.port = opts.ingress_port;
            io.workers = 4;
            io.worker_stack = 262144;
            io.activate_device = activate_device;
            cp.ingress = std::make_unique<kube32::app::IngressController>(io);
            diagnostics.check(ReadyCheck::Ingress, cp.ingress->start());
        }

        if (local_kubelet) {
            bool running = local_kubelet->is_running();
            for (const auto& worker : worker_kubelets) running = running && worker->is_running();
            diagnostics.check(ReadyCheck::Kubelet, running);
        }
        diagnostics.tick(kube32::osal::System::get_uptime_ms(), cp.deployments->passes(), cp.workloads->passes(),
                         cp.devices->passes(), cp.checkpoints->passes());
        diagnostics.check(ReadyCheck::Startup, true);
        std::cout << "[INIT] Startup complete. Check /readyz?verbose for the status of each service." << std::endl;
        cp.running = true;
        cp.ballot = kube32::cluster::leader_ballot();
        return true;
    };

    if (kube32::cluster::elected()) {
        if (!start_cp()) return 1;
    } else {
        std::cout << "[QUORUM] standby voter ready; waiting for quorum leadership" << std::endl;
    }

    // Pod ticks as on the boards (10 ms while a pod reports work left, else
    // 1 Hz); ingress, store housekeeping, and quorum promotion/demotion.
    uint64_t last_tick = 0;
    while (g_sim_running.load()) {
        if (replicated_cp) {
            const bool want_cp = kube32::cluster::elected();
            const uint64_t cur_ballot = kube32::cluster::leader_ballot();
            if (!want_cp && cp.running) {
                stop_cp();
            } else if (want_cp && (!cp.running || cur_ballot != cp.ballot)) {
                if (!start_cp()) return 1;
            }
        }
        const uint32_t wait = pod_workers ? 50 : kube32::runtime::AppPodHost::instance().tick_due(kube32::osal::System::get_uptime_ms(), 50);
        kube32::osal::Thread::sleep_ms(std::max<uint32_t>(wait, 10));
        uint64_t now = kube32::osal::System::get_uptime_ms();
        const bool second = now - last_tick >= 1000;
        if (second) {
            last_tick = now;
            if (cp.running) {
                if (cp.ingress) cp.ingress->tick();
                cp.store->flush(false);
                auto& diagnostics = cp.server->route_handler().diagnostics();
                if (local_kubelet) {
                    bool running = local_kubelet->is_running();
                    for (const auto& worker : worker_kubelets) running = running && worker->is_running();
                    diagnostics.check(kube32::api::ReadyCheck::Kubelet, running);
                }
                diagnostics.tick(now, cp.deployments->passes(), cp.workloads->passes(), cp.devices->passes(), cp.checkpoints->passes());
            }
            static uint32_t seconds = 0;
            if (++seconds % 3 == 0 && cp.running && cp.firmware_rollouts) cp.firmware_rollouts->reconcile();
            if (seconds % 5 == 0 && cp.running) announce_api();
            for (size_t i = 0; i < worker_kubelets.size(); ++i) {
                auto* slots = static_cast<kube32::hal::FileFirmwareSlots*>(worker_configs[i].firmware_slots.get());
                if (!slots->reboot_requested()) continue;
                worker_kubelets[i]->stop();
                worker_kubelets[i].reset();
                worker_configs[i].firmware_slots = sim_slots(opts.data_dir + "/firmware-" + worker_configs[i].node_name, builtin_firmware, opts.firmware_slot_bytes);
                worker_kubelets[i] = std::make_unique<kube32::kubelet::Kubelet>(worker_configs[i], *wasm_runtime);
                worker_kubelets[i]->start();
                std::cout << "[SIM] " << worker_configs[i].node_name << " rebooted" << std::endl;
            }
            if (cp_slots->reboot_requested()) {
                std::cout << "[SIM] " << local_node << " switched firmware slots: start kube32-sim again to boot it" << std::endl;
                break;
            }
        }
    }

    std::cout << "\n[SHUTDOWN] Intercepted termination signal. Stopping services..." << std::endl;
    stop_cp();
    if (pod_server) pod_server->stop();
    if (local_kubelet) local_kubelet->stop();
    for (auto& k : worker_kubelets) k->stop();
    pod_threads.stop();
    kube32::app::install_service_client(nullptr);
    release_linux_board();
    release_mac_audio();
    kube32::cluster::stop();
    kube32::ipc::ChannelManager::instance().shutdown();
    kube32::osal::Socket::cleanup_networking();
    std::cout << "[SHUTDOWN] Kube32 Simulation Daemon cleanly terminated." << std::endl;

    return 0;
}

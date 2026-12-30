#include "net/network_manager.hpp"
#include "net/esp_emac_network_manager.hpp"
#include <atomic>

#if defined(KUBE32_TARGET_ESP32)
#include "soc/soc_caps.h"
#endif

#if defined(KUBE32_TARGET_ESP32) && SOC_WIFI_SUPPORTED
#define KUBE32_HAVE_ESP_WIFI 1
#include "esp_wifi.h"
#include "esp_heap_caps.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_netif_net_stack.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/esp_netif_net_stack.h"
#include "esp_wifi_default.h"
#include "esp_netif_defaults.h"
#include "esp_mac.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <algorithm>
#include <cstring>

static const char* TAG = "Kube32Net";
static constexpr uint16_t k_small_heap_mtu = 576;
// Below this signal the station looks for a stronger AP of the same network,
// and moves when one is at least k_roam_margin_db better; a scan that finds
// none waits k_roam_retry_us before the next one.
static constexpr int8_t k_roam_rssi = -70;
static constexpr int8_t k_roam_margin_db = 10;
static constexpr uint64_t k_roam_retry_us = 60ULL * 1000 * 1000;
// lwIP's NAPT table: IP_NAPT_MAX (512) entries of 32 bytes
static constexpr size_t k_napt_table_bytes = 512 * 32;
#endif

namespace kube32::net {

namespace {
std::atomic<bool> s_rejoin_held{false};

#if KUBE32_HAVE_ESP_WIFI
// Without PSRAM, a received frame reaches lwIP in a buffer of its own size,
// and the radio's receive buffer goes back to the driver at once. The driver
// passes up the 1.7 KB buffer a frame arrives in: a 250 byte datagram
// waiting for its socket would hold 1.7 KB, and frames waiting for slow
// sockets would take the driver's whole buffer count, leaving none for the
// access point's frames (a key handshake then times out and the station
// drops off the network).
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
using station_input_ret_t = esp_err_t;
#define KUBE32_NETIF_RET(code) (code)
#else
using station_input_ret_t = esp_netif_recv_ret_t;
#define KUBE32_NETIF_RET(code) ESP_NETIF_OPTIONAL_RETURN_CODE(code)
#endif
station_input_ret_t station_input_copy(void* h, void* buffer, size_t len, void* l2_buff) {
    struct netif* netif = static_cast<struct netif*>(h);
    void* esp_netif = netif->state;
    if (!buffer || !netif_is_up(netif)) {
        if (l2_buff) esp_netif_free_rx_buffer(esp_netif, l2_buff);
        return KUBE32_NETIF_RET(ESP_FAIL);
    }
    struct pbuf* p = pbuf_alloc(PBUF_RAW, static_cast<u16_t>(len), PBUF_RAM);
    if (p) std::memcpy(p->payload, buffer, len);
    esp_netif_free_rx_buffer(esp_netif, l2_buff);
    if (!p) return KUBE32_NETIF_RET(ESP_ERR_NO_MEM);
    if (netif->input(p, netif) != ERR_OK) {
        pbuf_free(p);
        return KUBE32_NETIF_RET(ESP_FAIL);
    }
    return KUBE32_NETIF_RET(ESP_OK);
}

esp_netif_t* create_station_netif() {
    if (heap_caps_get_total_size(MALLOC_CAP_SPIRAM) > 0) return esp_netif_create_default_wifi_sta();
    static esp_netif_netstack_config_t stack;
    stack.lwip = ESP_NETIF_NETSTACK_DEFAULT_WIFI_STA->lwip;
    stack.lwip.input_fn = station_input_copy;
    esp_netif_config_t cfg = ESP_NETIF_DEFAULT_WIFI_STA();
    cfg.stack = &stack;
    esp_netif_t* netif = esp_netif_new(&cfg);
    if (!netif) return nullptr;
    if (esp_netif_attach_wifi_station(netif) != ESP_OK || esp_wifi_set_default_wifi_sta_handlers() != ESP_OK) {
        esp_netif_destroy(netif);
        return nullptr;
    }
    return netif;
}
#endif
}

#if KUBE32_HAVE_ESP_WIFI

class EspNetworkManager : public NetworkManager {
public:
    EspNetworkManager() = default;
    ~EspNetworkManager() override {
        if (reconnect_timer_) {
            esp_timer_stop(reconnect_timer_);
            esp_timer_delete(reconnect_timer_);
            reconnect_timer_ = nullptr;
        }
        if (roam_timer_) {
            esp_timer_stop(roam_timer_);
            esp_timer_delete(roam_timer_);
            roam_timer_ = nullptr;
        }
        disconnect();
    }

    bool init(const WifiConfig& config) override {
        config_ = config;
        esp_netif_init();
        esp_event_loop_create_default();
        sta_netif_ = create_station_netif();

        wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
        if (heap_caps_get_total_size(MALLOC_CAP_SPIRAM) == 0) {
            // Frames to send wait in TX buffers until the radio sends them.
            // Without PSRAM the station runs a 576 byte MTU (see ip_event),
            // so each holds at most ~650 bytes; the driver must never find
            // the heap empty, or it stops sending. A TCP send buffer of 5760
            // bytes is 11 segments of 536: fewer TX buffers make a burst
            // overflow, and the connection waits 250 ms to send again.
            // Received frames are copied out of their RX buffer as they
            // arrive (station_input_copy), so an RX buffer is held only
            // while the driver hands its frame over.
            cfg.dynamic_tx_buf_num = 12;
            cfg.dynamic_rx_buf_num = 12;
        }
        if (esp_wifi_init(&cfg) != ESP_OK) {
            ESP_LOGE(TAG, "esp_wifi_init failed");
            return false;
        }

        esp_wifi_set_storage(WIFI_STORAGE_RAM);
        esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &EspNetworkManager::wifi_event, this);
        esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &EspNetworkManager::ip_event, this);
        esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP, &EspNetworkManager::ip_lost_event, this);
        return true;
    }

    // Stations keep trying to rejoin the cluster AP forever; the AP may boot
    // after us or reboot while we run.
    static void wifi_event(void* arg, esp_event_base_t base, int32_t id, void* data) {
        (void)base;
        auto* self = static_cast<EspNetworkManager*>(arg);
        if (self->mode_ == NetworkMode::RadioOnly) return;
        if (id == WIFI_EVENT_STA_DISCONNECTED && self->mode_ != NetworkMode::SoftAP) {
            // The reason, once per change: 201 no AP with that name in range,
            // 15 or 204 a wrong password, 2 or 4 the AP dropped this station
            const auto* ev = static_cast<const wifi_event_sta_disconnected_t*>(data);
            if (ev && ev->reason != self->last_disconnect_reason_) {
                self->last_disconnect_reason_ = ev->reason;
                printf("[NET] station not connected: reason %u, rssi %d\n", (unsigned)ev->reason, (int)ev->rssi);
            }
            self->sta_has_ip_ = false;
            self->uplink_down();
            // In AP+STA mode the SoftAP shares the single 2.4 GHz radio. Back off
            // exponentially when an upstream SSID is missing so all-channel scans
            // do not starve SoftAP beacons and associated worker handshakes.
            const bool sharing_ap = (self->mode_ == NetworkMode::StationAndSoftAP);
            uint32_t delay_ms = 1000;
            if (sharing_ap) {
                const uint32_t shift = std::min<uint32_t>(self->sta_disconnect_streak_, 6);
                delay_ms = std::min<uint32_t>(1000u << shift, self->ap_clients_ > 0 ? 60000u : 30000u);
            } else if (self->sta_disconnect_streak_ > 0) {
                const uint32_t shift = std::min<uint32_t>(self->sta_disconnect_streak_, 4);
                delay_ms = std::min<uint32_t>(1000u << shift, 10000u);
            }
            if (self->sta_disconnect_streak_ < 16) ++self->sta_disconnect_streak_;
            self->schedule_station_connect(delay_ms);
        } else if (id == WIFI_EVENT_STA_START && self->mode_ != NetworkMode::SoftAP) {
            self->sta_disconnect_streak_ = 0;
            if (!s_rejoin_held.load()) esp_wifi_connect();
        } else if (id == WIFI_EVENT_STA_CONNECTED) {
            self->sta_disconnect_streak_ = 0;
            if (self->reconnect_timer_) esp_timer_stop(self->reconnect_timer_);
            esp_wifi_set_rssi_threshold(k_roam_rssi);
        } else if (id == WIFI_EVENT_STA_BSS_RSSI_LOW) {
            self->start_roam_scan();
        } else if (id == WIFI_EVENT_SCAN_DONE && self->roam_scan_) {
            self->roam_scan_ = false;
            self->finish_roam_scan();
        } else if (id == WIFI_EVENT_AP_STACONNECTED || id == WIFI_EVENT_AP_STADISCONNECTED) {
            if (id == WIFI_EVENT_AP_STACONNECTED) {
                ++self->ap_clients_;
            } else if (self->ap_clients_ > 0) {
                --self->ap_clients_;
            }
            // A client joining the cluster AP must not steal the default route
            if (self->mode_ == NetworkMode::StationAndSoftAP && self->sta_netif_ && self->sta_has_ip_) {
                esp_netif_set_default_netif(self->sta_netif_);
            }
        }
    }
    static void ip_event(void* arg, esp_event_base_t base, int32_t id, void* data) {
        (void)base; (void)id;
        auto* self = static_cast<EspNetworkManager*>(arg);
        auto* ev = static_cast<ip_event_got_ip_t*>(data);
        self->sta_has_ip_ = true;
        self->sta_disconnect_streak_ = 0;
        self->last_disconnect_reason_ = 0;
        if (heap_caps_get_total_size(MALLOC_CAP_SPIRAM) == 0 && self->sta_netif_) {
            // Without PSRAM the heap soon holds no 1.6 KB block, and a full
            // size Wi-Fi frame can then be neither sent nor received: TCP
            // stalls with its queued segments still holding memory. A 576
            // byte MTU keeps every segment, ours and the MSS peers are told
            // to use, under 600 bytes.
            esp_netif_tcpip_exec([](void* ctx) -> esp_err_t {
                auto* nif = static_cast<struct netif*>(esp_netif_get_netif_impl(static_cast<esp_netif_t*>(ctx)));
                if (nif) nif->mtu = k_small_heap_mtu;
                return ESP_OK;
            }, self->sta_netif_);
        }
        // With both an AP and a station interface, lwIP must route everything
        // that is not on the AP subnet through the uplink, whatever joined last.
        if (self->sta_netif_) esp_netif_set_default_netif(self->sta_netif_);
        ESP_LOGI(TAG, "station got ip " IPSTR " (default route)", IP2STR(&ev->ip_info.ip));
        if (self->mode_ == NetworkMode::StationAndSoftAP) self->uplink_up();
    }
    static void ip_lost_event(void* arg, esp_event_base_t, int32_t, void*) {
        auto* self = static_cast<EspNetworkManager*>(arg);
        self->sta_has_ip_ = false;
        self->uplink_down();
    }

    // Stations of the cluster AP reach hosts outside the cluster through
    // this node: while the uplink holds an address the AP's traffic is
    // forwarded to it with NAT (lwIP NAPT, a 16 KiB table taken on first use,
    // from PSRAM where the board has it), and the AP's DHCP server offers the
    // uplink's name server.
    void uplink_up() {
        if (!ap_netif_ || !sta_netif_) return;
        esp_netif_dns_info_t dns = {};
        if (esp_netif_get_dns_info(sta_netif_, ESP_NETIF_DNS_MAIN, &dns) == ESP_OK && dns.ip.u_addr.ip4.addr != 0) {
            esp_netif_set_dns_info(ap_netif_, ESP_NETIF_DNS_MAIN, &dns);
        }
        if (napt_on_) return;
        // The table must fit: lwIP asserts when it cannot allocate it
        if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < k_napt_table_bytes + 4096) {
            ESP_LOGW(TAG, "uplink up, but no %u byte block for the NAT table: cluster AP stations stay without a route out",
                     (unsigned)k_napt_table_bytes);
            return;
        }
        const size_t internal0 = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        const size_t psram0 = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
        if (esp_netif_napt_enable(ap_netif_) != ESP_OK) {
            ESP_LOGW(TAG, "NAT for the cluster AP could not be enabled");
            return;
        }
        napt_on_ = true;
        printf("[NET] uplink up: NAT from the cluster AP on, DNS " IPSTR " offered (internal RAM %d bytes, PSRAM %d bytes)\n",
               IP2STR(&dns.ip.u_addr.ip4), (int)((long)internal0 - (long)heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
               (int)((long)psram0 - (long)heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
    }
    void uplink_down() {
        if (!napt_on_ || !ap_netif_) return;
        esp_netif_napt_disable(ap_netif_);
        napt_on_ = false;
        printf("[NET] uplink down: NAT from the cluster AP off\n");
    }

    // Before the AP starts: its DHCP server offers a name server (the uplink's
    // once there is one; none until then) and two-minute leases, so a station
    // that joined before the uplink came up learns the name server when it
    // renews, within a minute
    void prepare_ap_dhcp() {
        uint8_t offer_dns = 1;
        esp_netif_dhcps_option(ap_netif_, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER, &offer_dns, sizeof(offer_dns));
        uint32_t lease_minutes = 2;
        esp_netif_dhcps_option(ap_netif_, ESP_NETIF_OP_SET, ESP_NETIF_IP_ADDRESS_LEASE_TIME, &lease_minutes, sizeof(lease_minutes));
    }

    // Networks with several APs under one name: the station joins the
    // strongest, not the first one a scan finds
    void fill_station_config(wifi_config_t& cfg) const {
        // At most the field's size: the driver reads SSID and password by length, not as C strings
        std::memcpy(cfg.sta.ssid, config_.ssid.data(), std::min(config_.ssid.size(), sizeof(cfg.sta.ssid)));
        std::memcpy(cfg.sta.password, config_.password.data(), std::min(config_.password.size(), sizeof(cfg.sta.password)));
        cfg.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
        cfg.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
        // Keep internal driver retries low when sharing the radio with SoftAP so
        // each failed attempt yields the channel promptly back to the AP.
        cfg.sta.failure_retry_cnt = (mode_ == NetworkMode::StationAndSoftAP) ? 0 : 2;
    }

    void schedule_station_connect(uint32_t delay_ms) {
        if (!reconnect_timer_) {
            esp_timer_create_args_t args = {};
            args.callback = [](void*) {
                if (!s_rejoin_held.load()) esp_wifi_connect();
            };
            args.name = "k32_sta_rejoin";
            if (esp_timer_create(&args, &reconnect_timer_) != ESP_OK) {
                vTaskDelay(pdMS_TO_TICKS(std::min<uint32_t>(delay_ms, 5000u)));
                if (!s_rejoin_held.load()) esp_wifi_connect();
                return;
            }
        }
        esp_timer_stop(reconnect_timer_);
        esp_timer_start_once(reconnect_timer_, static_cast<uint64_t>(delay_ms) * 1000ULL);
    }

    void start_roam_scan() {
        wifi_scan_config_t sc = {};
        sc.ssid = reinterpret_cast<uint8_t*>(const_cast<char*>(config_.ssid.c_str()));
        roam_scan_ = true;
        if (esp_wifi_scan_start(&sc, false) != ESP_OK) {
            roam_scan_ = false;
            rearm_roam_later();
        }
    }

    // Leaving the AP makes the station rejoin the strongest one
    void finish_roam_scan() {
        wifi_ap_record_t current = {};
        if (esp_wifi_sta_get_ap_info(&current) != ESP_OK) {
            esp_wifi_clear_ap_list();
            return;
        }
        wifi_ap_record_t rec = {};
        wifi_ap_record_t best = {};
        bool found = false;
        while (esp_wifi_scan_get_ap_record(&rec) == ESP_OK) {
            if (std::memcmp(rec.bssid, current.bssid, sizeof(rec.bssid)) == 0) continue;
            if (!found || rec.rssi > best.rssi) { best = rec; found = true; }
        }
        esp_wifi_clear_ap_list();
        if (found && best.rssi >= current.rssi + k_roam_margin_db) {
            ESP_LOGI(TAG, "roaming: AP on channel %u at %d dBm, this one on channel %u at %d dBm",
                     best.primary, best.rssi, current.primary, current.rssi);
            esp_wifi_disconnect();
            return;
        }
        rearm_roam_later();
    }

    void rearm_roam_later() {
        if (!roam_timer_) {
            esp_timer_create_args_t args = {};
            args.callback = [](void*) { esp_wifi_set_rssi_threshold(k_roam_rssi); };
            args.name = "k32_roam";
            if (esp_timer_create(&args, &roam_timer_) != ESP_OK) return;
        }
        esp_timer_stop(roam_timer_);
        esp_timer_start_once(roam_timer_, k_roam_retry_us);
    }

    bool start_radio(unsigned channel) override {
        mode_ = NetworkMode::RadioOnly;
        return esp_wifi_set_mode(WIFI_MODE_STA) == ESP_OK && esp_wifi_start() == ESP_OK &&
               esp_wifi_set_ps(WIFI_PS_NONE) == ESP_OK &&
               esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE) == ESP_OK;
    }

    bool start_station() override {
        if (!sta_netif_) return false;

        wifi_config_t wifi_cfg = {};
        fill_station_config(wifi_cfg);

        esp_wifi_set_mode(WIFI_MODE_STA);
        esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg);
        if (esp_wifi_start() != ESP_OK) {
            return start_softap(); // Fallback
        }
        // Modem sleep adds hundreds of ms of latency per packet; a cluster node
        // is mains powered and serves requests, so keep the radio awake.
        esp_wifi_set_ps(WIFI_PS_NONE);

        // WIFI_EVENT_STA_START already issued the join; a second connect while
        // the first is pending returns ESP_ERR_WIFI_CONN and is not a failure.
        esp_err_t err = esp_wifi_connect();
        if (err != ESP_OK && err != ESP_ERR_WIFI_CONN) {
            return start_softap();
        }

        mode_ = NetworkMode::Station;
        connected_ = true;
        // Wait for DHCP so callers get a usable address; keep retrying the join
        uint32_t waited = 0;
        while (waited < config_.connect_timeout_ms && !sta_has_ip_) {
            vTaskDelay(pdMS_TO_TICKS(250));
            waited += 250;
        }
        return true;
    }

    bool start_softap() override {
        if (!ap_netif_) {
            ap_netif_ = esp_netif_create_default_wifi_ap();
        }

        wifi_config_t ap_cfg = {};
        std::memcpy(ap_cfg.ap.ssid, config_.ap_ssid.data(), std::min(config_.ap_ssid.size(), sizeof(ap_cfg.ap.ssid)));
        std::memcpy(ap_cfg.ap.password, config_.ap_password.data(), std::min(config_.ap_password.size(), sizeof(ap_cfg.ap.password)));
        ap_cfg.ap.ssid_len = config_.ap_ssid.length();
        ap_cfg.ap.max_connection = 3;
        ap_cfg.ap.authmode = WIFI_AUTH_WPA2_PSK;

        esp_wifi_set_mode(WIFI_MODE_AP);
        esp_wifi_set_config(WIFI_IF_AP, &ap_cfg);
        esp_wifi_start();
        esp_wifi_set_ps(WIFI_PS_NONE);

        mode_ = NetworkMode::SoftAP;
        connected_ = true;
        return true;
    }

    bool start_station_and_softap() override {
        if (!ap_netif_) {
            ap_netif_ = esp_netif_create_default_wifi_ap();
            prepare_ap_dhcp();
        }
        wifi_config_t ap_cfg = {};
        std::memcpy(ap_cfg.ap.ssid, config_.ap_ssid.data(), std::min(config_.ap_ssid.size(), sizeof(ap_cfg.ap.ssid)));
        std::memcpy(ap_cfg.ap.password, config_.ap_password.data(), std::min(config_.ap_password.size(), sizeof(ap_cfg.ap.password)));
        ap_cfg.ap.ssid_len = config_.ap_ssid.length();
        ap_cfg.ap.max_connection = 4;
        ap_cfg.ap.authmode = WIFI_AUTH_WPA2_PSK;
        wifi_config_t sta_cfg = {};
        mode_ = NetworkMode::StationAndSoftAP;
        fill_station_config(sta_cfg);
        esp_wifi_set_mode(WIFI_MODE_APSTA);
        esp_wifi_set_config(WIFI_IF_AP, &ap_cfg);
        esp_wifi_set_config(WIFI_IF_STA, &sta_cfg);
        esp_wifi_start();
        esp_wifi_set_ps(WIFI_PS_NONE);
        esp_wifi_connect();
        connected_ = true;
        return true;
    }

    bool disconnect() override {
        if (reconnect_timer_) esp_timer_stop(reconnect_timer_);
        esp_wifi_disconnect();
        esp_wifi_stop();
        connected_ = false;
        sta_has_ip_ = false;
        ap_clients_ = 0;
        sta_disconnect_streak_ = 0;
        mode_ = NetworkMode::Disconnected;
        return true;
    }

    bool rejoin() override {
        if (mode_ != NetworkMode::Station && mode_ != NetworkMode::StationAndSoftAP) return false;
        sta_disconnect_streak_ = 0;
        if (reconnect_timer_) esp_timer_stop(reconnect_timer_);
        return esp_wifi_disconnect() == ESP_OK;
    }

    bool restart_radio() override {
        if (mode_ != NetworkMode::Station && mode_ != NetworkMode::StationAndSoftAP) return false;
        sta_has_ip_ = false;
        sta_disconnect_streak_ = 0;
        if (reconnect_timer_) esp_timer_stop(reconnect_timer_);
        return esp_wifi_stop() == ESP_OK && esp_wifi_start() == ESP_OK;   // WIFI_EVENT_STA_START joins
    }

    bool is_connected() const override { return connected_; }
    bool station_has_ip() const override { return sta_has_ip_; }
    NetworkMode current_mode() const override { return mode_; }

    std::string get_ip_address() const override {
        if (!connected_) return "0.0.0.0";
        esp_netif_ip_info_t ip_info;
        // With both interfaces, the uplink's address once it has one: the
        // address hosts on that network and its workers reach
        esp_netif_t* netif = mode_ == NetworkMode::SoftAP ? ap_netif_
                           : mode_ == NetworkMode::StationAndSoftAP ? (sta_has_ip_ ? sta_netif_ : ap_netif_)
                           : sta_netif_;
        if (netif && esp_netif_get_ip_info(netif, &ip_info) == ESP_OK) {
            char buf[32];
            snprintf(buf, sizeof(buf), IPSTR, IP2STR(&ip_info.ip));
            return std::string(buf);
        }
        return "0.0.0.0";
    }

    std::string get_mac_address() const override {
        uint8_t mac[6] = {0};
        esp_wifi_get_mac((mode_ == NetworkMode::SoftAP) ? WIFI_IF_AP : WIFI_IF_STA, mac);
        char buf[20];
        snprintf(buf, sizeof(buf), "%02x:%02x:%02x:%02x:%02x:%02x",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        return std::string(buf);
    }

private:
    WifiConfig config_;
    esp_netif_t* sta_netif_{nullptr};
    esp_netif_t* ap_netif_{nullptr};
    NetworkMode mode_{NetworkMode::Disconnected};
    uint8_t last_disconnect_reason_{0};
    uint32_t sta_disconnect_streak_{0};
    uint32_t ap_clients_{0};
    bool connected_{false};
    volatile bool sta_has_ip_{false};
    volatile bool roam_scan_{false};
    bool napt_on_{false};   // read and written on the event loop task only
    esp_timer_handle_t roam_timer_{nullptr};
    esp_timer_handle_t reconnect_timer_{nullptr};
};

#elif !defined(KUBE32_TARGET_ESP32) // Host Simulation (POSIX)

class PosixNetworkManager : public NetworkManager {
public:
    PosixNetworkManager() = default;
    ~PosixNetworkManager() override = default;

    bool init(const WifiConfig& config) override {
        config_ = config;
        return true;
    }

    bool start_station() override {
        mode_ = NetworkMode::Station;
        connected_ = true;
        return true;
    }

    bool start_softap() override {
        mode_ = NetworkMode::SoftAP;
        connected_ = true;
        return true;
    }

    bool disconnect() override {
        connected_ = false;
        mode_ = NetworkMode::Disconnected;
        return true;
    }

    bool is_connected() const override { return connected_; }
    NetworkMode current_mode() const override { return mode_; }

    std::string get_ip_address() const override {
        return connected_ ? "127.0.0.1" : "0.0.0.0";
    }

    std::string get_mac_address() const override {
        return "02:42:c0:a8:01:01";
    }

private:
    WifiConfig config_;
    NetworkMode mode_{NetworkMode::Station};
    bool connected_{true};
};

#endif

void hold_station_rejoin(bool hold) { s_rejoin_held.store(hold); }

#if CONFIG_ETH_USE_OPENETH
std::unique_ptr<NetworkManager> create_openeth_network_manager();
#endif

std::unique_ptr<NetworkManager> create_network_manager() {
#if CONFIG_ETH_USE_OPENETH
    return create_openeth_network_manager();
#elif KUBE32_HAVE_ESP_WIFI
    return std::make_unique<EspNetworkManager>();
#elif defined(KUBE32_TARGET_ESP32) && defined(CONFIG_ETH_USE_ESP32_EMAC) && CONFIG_ETH_USE_ESP32_EMAC
    return create_esp_emac_network_manager(hal::BoardProfile::EthConfig{hal::BoardProfile::EthPhyType::Ip101});
#elif defined(KUBE32_TARGET_ESP32)
    return create_null_network_manager();
#else
    return std::make_unique<PosixNetworkManager>();
#endif
}

} // namespace kube32::net

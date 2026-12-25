// Internal RMII Ethernet MAC backend (CONFIG_ETH_USE_ESP32_EMAC) for classic
// ESP32 Ethernet boards (WT32-ETH01, Olimex ESP32-POE) and ESP32-P4 boards
// (ESP32-P4-Function-EV-Board / esp-emu DW GMAC).

#include "net/esp_emac_network_manager.hpp"

#if defined(KUBE32_TARGET_ESP32)
#include "sdkconfig.h"
#include "esp_event.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include <cstdio>
#endif

namespace kube32::net {
namespace {

class NullNetworkManager final : public NetworkManager {
public:
    bool init(const WifiConfig&) override {
#if defined(KUBE32_TARGET_ESP32)
        // Ensure lwIP / tcpip_thread and the default event loop exist even on
        // chips with neither Wi-Fi nor EMAC (e.g. ESP32-H2), because loopback
        // HTTP, IPC sockets, and the serial relay all use lwIP sockets.
        esp_netif_init();
        esp_event_loop_create_default();
#endif
        return true;
    }
    bool start_station() override { return false; }
    bool start_softap() override { return false; }
    bool start_station_and_softap() override { return false; }
    bool disconnect() override { return true; }
    bool is_connected() const override { return false; }
    bool station_has_ip() const override { return false; }
    NetworkMode current_mode() const override { return NetworkMode::Disconnected; }
    std::string get_ip_address() const override { return "0.0.0.0"; }
    std::string get_mac_address() const override {
#if defined(KUBE32_TARGET_ESP32)
        uint8_t mac[6] = {};
        if (esp_read_mac(mac, ESP_MAC_ETH) != ESP_OK) esp_read_mac(mac, ESP_MAC_BASE);
        char buf[18];
        std::snprintf(buf, sizeof(buf), "%02x:%02x:%02x:%02x:%02x:%02x",
                      mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        return buf;
#else
        return "00:00:00:00:00:00";
#endif
    }
};

}  // namespace

std::unique_ptr<NetworkManager> create_null_network_manager() {
    return std::make_unique<NullNetworkManager>();
}

}  // namespace kube32::net

#if defined(KUBE32_TARGET_ESP32) && defined(CONFIG_ETH_USE_ESP32_EMAC) && CONFIG_ETH_USE_ESP32_EMAC

#include "driver/gpio.h"
#include "esp_eth.h"
#include "esp_eth_mac_esp.h"
#include "esp_eth_phy.h"
#include "esp_event.h"
#include "esp_idf_version.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "lwip/ip4_addr.h"

namespace kube32::net {
namespace {

const char* const TAG = "Kube32Emac";
constexpr int kGotIp = BIT0;

class EspEmacNetworkManager final : public NetworkManager {
public:
    explicit EspEmacNetworkManager(const hal::BoardProfile::EthConfig& cfg) : cfg_(cfg) {}

    bool init(const WifiConfig&) override {
        esp_netif_init();
        esp_event_loop_create_default();
        events_ = xEventGroupCreate();
        if (!events_) return false;

        if (cfg_.phy_power_gpio >= 0) {
            gpio_reset_pin(static_cast<gpio_num_t>(cfg_.phy_power_gpio));
            gpio_set_direction(static_cast<gpio_num_t>(cfg_.phy_power_gpio), GPIO_MODE_OUTPUT);
            gpio_set_level(static_cast<gpio_num_t>(cfg_.phy_power_gpio), 1);
            vTaskDelay(pdMS_TO_TICKS(50));
        }

        esp_netif_config_t netif_cfg = ESP_NETIF_DEFAULT_ETH();
        netif_ = esp_netif_new(&netif_cfg);
        if (!netif_) return false;

        eth_mac_config_t mac_cfg = ETH_MAC_DEFAULT_CONFIG();
        eth_esp32_emac_config_t emac_cfg = ETH_ESP32_EMAC_DEFAULT_CONFIG();
        if (cfg_.mdc_gpio >= 0) emac_cfg.smi_gpio.mdc_num = cfg_.mdc_gpio;
        if (cfg_.mdio_gpio >= 0) emac_cfg.smi_gpio.mdio_num = cfg_.mdio_gpio;
        if (cfg_.rmii_clk_gpio >= 0) {
            emac_cfg.clock_config.rmii.clock_mode = cfg_.rmii_clk_out ? EMAC_CLK_OUT : EMAC_CLK_EXT_IN;
            emac_cfg.clock_config.rmii.clock_gpio =
                static_cast<decltype(emac_cfg.clock_config.rmii.clock_gpio)>(cfg_.rmii_clk_gpio);
        }
#if SOC_EMAC_USE_MULTI_IO_MUX
        if (cfg_.tx_en_gpio >= 0) emac_cfg.emac_dataif_gpio.rmii.tx_en_num = cfg_.tx_en_gpio;
        if (cfg_.txd0_gpio >= 0) emac_cfg.emac_dataif_gpio.rmii.txd0_num = cfg_.txd0_gpio;
        if (cfg_.txd1_gpio >= 0) emac_cfg.emac_dataif_gpio.rmii.txd1_num = cfg_.txd1_gpio;
        if (cfg_.crs_dv_gpio >= 0) emac_cfg.emac_dataif_gpio.rmii.crs_dv_num = cfg_.crs_dv_gpio;
        if (cfg_.rxd0_gpio >= 0) emac_cfg.emac_dataif_gpio.rmii.rxd0_num = cfg_.rxd0_gpio;
        if (cfg_.rxd1_gpio >= 0) emac_cfg.emac_dataif_gpio.rmii.rxd1_num = cfg_.rxd1_gpio;
#endif

        eth_phy_config_t phy_cfg = ETH_PHY_DEFAULT_CONFIG();
        phy_cfg.phy_addr = cfg_.phy_addr;
        phy_cfg.reset_gpio_num = cfg_.phy_rst_gpio;

        esp_eth_mac_t* mac = esp_eth_mac_new_esp32(&emac_cfg, &mac_cfg);
        esp_eth_phy_t* phy = create_phy(cfg_.phy, &phy_cfg);
        if (!mac || !phy) {
            ESP_LOGE(TAG, "failed to create ESP32 EMAC or PHY driver");
            return false;
        }

        esp_eth_config_t eth_cfg = ETH_DEFAULT_CONFIG(mac, phy);
        if (esp_eth_driver_install(&eth_cfg, &eth_) != ESP_OK) {
            ESP_LOGE(TAG, "esp_eth_driver_install failed");
            return false;
        }
        esp_netif_attach(netif_, esp_eth_new_netif_glue(eth_));
        esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, &on_got_ip, this);
        esp_event_handler_register(ETH_EVENT, ETHERNET_EVENT_DISCONNECTED, &on_lost_ip, this);
        esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_LOST_IP, &on_lost_ip, this);
        return true;
    }

    bool start_station() override {
        if (!eth_ || esp_eth_start(eth_) != ESP_OK) return false;
        xEventGroupWaitBits(events_, kGotIp, pdFALSE, pdTRUE, pdMS_TO_TICKS(20000));
        return station_has_ip();
    }
    bool start_softap() override { return start_station(); }
    bool start_station_and_softap() override { return start_station(); }
    bool disconnect() override { return eth_ ? (esp_eth_stop(eth_) == ESP_OK) : true; }

    bool is_connected() const override { return station_has_ip(); }
    bool station_has_ip() const override { return events_ && (xEventGroupGetBits(events_) & kGotIp) != 0; }
    NetworkMode current_mode() const override { return NetworkMode::Station; }

    std::string get_ip_address() const override {
        esp_netif_ip_info_t info = {};
        if (!netif_ || esp_netif_get_ip_info(netif_, &info) != ESP_OK) return "0.0.0.0";
        char buf[16];
        esp_ip4addr_ntoa(&info.ip, buf, sizeof(buf));
        return buf;
    }

    std::string get_mac_address() const override {
        uint8_t mac[6] = {};
        if (esp_read_mac(mac, ESP_MAC_ETH) != ESP_OK) esp_read_mac(mac, ESP_MAC_BASE);
        char buf[18];
        std::snprintf(buf, sizeof(buf), "%02x:%02x:%02x:%02x:%02x:%02x",
                      mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        return buf;
    }

private:
    static esp_eth_phy_t* create_phy(hal::BoardProfile::EthPhyType type, const eth_phy_config_t* cfg) {
#if ESP_IDF_VERSION < ESP_IDF_VERSION_VAL(6, 0, 0)
        using Type = hal::BoardProfile::EthPhyType;
        switch (type) {
            case Type::Ip101: return esp_eth_phy_new_ip101(cfg);
            case Type::Lan87xx: return esp_eth_phy_new_lan87xx(cfg);
            case Type::Rtl8201: return esp_eth_phy_new_rtl8201(cfg);
            case Type::Dp83848: return esp_eth_phy_new_dp83848(cfg);
            case Type::Ksz80xx: return esp_eth_phy_new_ksz80xx(cfg);
            case Type::None: return esp_eth_phy_new_generic(cfg);
        }
#else
        (void)type;
#endif
        return esp_eth_phy_new_generic(cfg);
    }

    static void on_got_ip(void* arg, esp_event_base_t, int32_t, void*) {
        xEventGroupSetBits(static_cast<EspEmacNetworkManager*>(arg)->events_, kGotIp);
    }
    static void on_lost_ip(void* arg, esp_event_base_t, int32_t, void*) {
        xEventGroupClearBits(static_cast<EspEmacNetworkManager*>(arg)->events_, kGotIp);
    }

    hal::BoardProfile::EthConfig cfg_;
    esp_netif_t* netif_{nullptr};
    esp_eth_handle_t eth_{nullptr};
    EventGroupHandle_t events_{nullptr};
};

}  // namespace

std::unique_ptr<NetworkManager> create_esp_emac_network_manager(const hal::BoardProfile::EthConfig& cfg) {
    return std::make_unique<EspEmacNetworkManager>(cfg);
}

}  // namespace kube32::net

#else

namespace kube32::net {

std::unique_ptr<NetworkManager> create_esp_emac_network_manager(const hal::BoardProfile::EthConfig&) {
    return create_null_network_manager();
}

}  // namespace kube32::net

#endif

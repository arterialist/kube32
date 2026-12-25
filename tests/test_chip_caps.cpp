// Unit tests for chip capabilities, HardwareMaturity precedence, BoardProfile
// defaults/EthConfig, parameterized SpiSt7789Display/SdPins, NullNetworkManager,
// /version maturity JSON, and worker label allowlist.

#include "api/version_info.hpp"
#include "api/worker_access.hpp"
#include "hal/board.hpp"
#include "hal/capability_firewall.hpp"
#include "hal/chip_caps.hpp"
#include "hal/linux_board.hpp"
#include "hal/sd_card.hpp"
#include "hal/spi_st7789.hpp"
#include "kubelet/node_status_reporter.hpp"
#include "models/json_view.hpp"
#include "net/esp_emac_network_manager.hpp"

#include <cassert>
#include <iostream>
#include <string>

using namespace kube32;
using namespace kube32::hal;

namespace {

void test_maturity_precedence() {
    assert(std::string(hardware_maturity_str(HardwareMaturity::Verified)) == "verified");
    assert(std::string(hardware_maturity_str(HardwareMaturity::Emulated)) == "emulated");
    assert(std::string(hardware_maturity_str(HardwareMaturity::Experimental)) == "experimental");

    assert(effective_maturity(HardwareMaturity::Verified, HardwareMaturity::Verified) == HardwareMaturity::Verified);
    assert(effective_maturity(HardwareMaturity::Verified, HardwareMaturity::Emulated) == HardwareMaturity::Emulated);
    assert(effective_maturity(HardwareMaturity::Emulated, HardwareMaturity::Verified) == HardwareMaturity::Emulated);
    assert(effective_maturity(HardwareMaturity::Verified, HardwareMaturity::Experimental) == HardwareMaturity::Experimental);
    assert(effective_maturity(HardwareMaturity::Emulated, HardwareMaturity::Experimental) == HardwareMaturity::Experimental);
    assert(effective_maturity(HardwareMaturity::Experimental, HardwareMaturity::Emulated) == HardwareMaturity::Experimental);
    assert(effective_maturity(HardwareMaturity::Experimental, HardwareMaturity::Verified) == HardwareMaturity::Experimental);

    // Host simulator models ESP32-S3 (Verified)
    assert(KUBE32_CHIP_MATURITY == HardwareMaturity::Verified);
}

void test_chip_caps_and_defaults() {
    // Host models ESP32-S3
    assert(KUBE32_SAFE_GPIO_MASK == (KUBE32_CHIP_GPIO_MASK & ~KUBE32_RESERVED_GPIO_MASK));
    assert((KUBE32_SAFE_GPIO_MASK & KUBE32_RESERVED_GPIO_MASK) == 0);
    assert(KUBE32_CHIP_RMT_TX_CHANNELS == 4);
    assert(KUBE32_CHIP_RMT_RX_CHANNELS == 4);
    assert(KUBE32_CHIP_HAS_TEMP_SENSOR);
    assert(KUBE32_ADC1_CHANNELS == 10);

    // Default I2C0 and UART1 pins must lie within safe GPIOs
    assert(KUBE32_DEFAULT_I2C0_SDA >= 0 && (KUBE32_SAFE_GPIO_MASK & (1ULL << KUBE32_DEFAULT_I2C0_SDA)) != 0);
    assert(KUBE32_DEFAULT_I2C0_SCL >= 0 && (KUBE32_SAFE_GPIO_MASK & (1ULL << KUBE32_DEFAULT_I2C0_SCL)) != 0);
    assert(KUBE32_DEFAULT_UART1_TX >= 0 && (KUBE32_SAFE_GPIO_MASK & (1ULL << KUBE32_DEFAULT_UART1_TX)) != 0);
    assert(KUBE32_DEFAULT_UART1_RX >= 0 && (KUBE32_SAFE_GPIO_MASK & (1ULL << KUBE32_DEFAULT_UART1_RX)) != 0);

    BoardProfile def;
    assert(def.i2c_pins[0].a == KUBE32_DEFAULT_I2C0_SDA);
    assert(def.i2c_pins[0].b == KUBE32_DEFAULT_I2C0_SCL);
    assert(def.uart_pins[1].a == KUBE32_DEFAULT_UART1_TX);
    assert(def.uart_pins[1].b == KUBE32_DEFAULT_UART1_RX);
    assert(def.chip_temp == KUBE32_CHIP_HAS_TEMP_SENSOR);
    assert(def.maturity == KUBE32_CHIP_MATURITY);
    assert(!def.eth.enabled());

    // BoardProfile EthConfig enabling
    def.eth.phy = BoardProfile::EthPhyType::Lan87xx;
    assert(def.eth.enabled());
}

void test_rmt_board_channel_accounting() {
    auto& fw = CapabilityFirewall::instance();
    fw.reset();
    BoardProfile p;
    assert(fw.claimable_rmt_tx_count() == KUBE32_CHIP_RMT_TX_CHANNELS);
    assert(fw.claimable_rmt_rx_count() == KUBE32_CHIP_RMT_RX_CHANNELS);

    p.rmt_tx_board_channels = 1;
    fw.set_board_profile(p);
    assert(fw.claimable_rmt_tx_count() == KUBE32_CHIP_RMT_TX_CHANNELS - 1);
    assert(fw.claimable_rmt_rx_count() == KUBE32_CHIP_RMT_RX_CHANNELS);

    // Clamping when board claims >= chip channels
    p.rmt_tx_board_channels = 8;
    fw.set_board_profile(p);
    assert(fw.claimable_rmt_tx_count() == 0);
    fw.reset();
}

void test_spi_display_and_sd_pins() {
    SpiSt7789Config cfg;
    cfg.width = 172;
    cfg.height = 320;
    cfg.mosi = 6;
    cfg.miso = 5;
    cfg.sclk = 7;
    cfg.cs = 14;
    cfg.dc = 15;
    cfg.rst = 21;
    cfg.backlight = 22;
    cfg.power_enable = -1;
    SpiSt7789Display disp(cfg);
    const uint64_t expected_mask = (1ULL << 6) | (1ULL << 5) | (1ULL << 7) | (1ULL << 14) |
                                   (1ULL << 15) | (1ULL << 21) | (1ULL << 22);
    assert(disp.gpio_mask() == expected_mask);
    assert(disp.info().width == 172 && disp.info().height == 320);
    assert(!disp.init());
    assert(disp.rect(0, 0, 10, 10, 0) == HAL_ERR_NODEV);

    // sd_set_pins works cleanly on host
    sd_set_pins({6, 5, 7, 4, 1});
    sd_set_pins({14, 39, 40, 12, 2});
}

void test_null_and_emac_network_manager_stub() {
    auto nm = net::create_null_network_manager();
    assert(nm);
    net::WifiConfig cfg;
    assert(nm->init(cfg));
    assert(!nm->start_station());
    assert(!nm->is_connected());
    assert(nm->current_mode() == net::NetworkMode::Disconnected);
    assert(nm->get_ip_address() == "0.0.0.0");

    BoardProfile::EthConfig eth;
    eth.phy = BoardProfile::EthPhyType::Ip101;
    auto emac = net::create_esp_emac_network_manager(eth);
    assert(emac);
    assert(!emac->is_connected());
}

void test_version_json_and_node_labels() {
    const std::string vj = api::version_json();
    models::JsonValue doc;
    std::string err;
    assert(models::parse_json(vj, doc, err));
    assert(doc.get_string("maturity", "") == "verified");

    // NodeStatusReporter emits kube32.io/maturity label when configured
    kubelet::NodeStatusReporter reporter("esp32-c6-node", "10.0.0.5", false);
    reporter.set_labels({{"kube32.io/board", "esp32c6-devkitc"},
                         {"kube32.io/chip", "esp32c6"},
                         {"kube32.io/maturity", "experimental"}});
    const std::string reg = reporter.build_registration_json(reporter.collect_telemetry());
    assert(reg.find("\"kube32.io/maturity\":\"experimental\"") != std::string::npos);

    // boards_for_target on host returns at least "generic"
    const auto boards = boards_for_target();
    assert(!boards.empty() && boards[0] == "generic");
}

void test_linux_sbc_presets() {
    LinuxBoardConfig cfg;

    assert(linux_board_preset("cardputer-zero", cfg));
    assert(cfg.maturity == HardwareMaturity::Verified);
    assert(cfg.name == "cardputer-zero");

    assert(linux_board_preset("raspberry-pi", cfg));
    assert(cfg.maturity == HardwareMaturity::Experimental);
    assert(cfg.i2c.at(0) == "/dev/i2c-1");
    assert(cfg.thermal == "/sys/class/thermal/thermal_zone0");
    assert(cfg.framebuffer.empty());

    assert(linux_board_preset("orange-pi", cfg));
    assert(cfg.maturity == HardwareMaturity::Experimental);
    assert(cfg.i2c.at(0) == "/dev/i2c-0");
    assert(cfg.i2c.at(1) == "/dev/i2c-1");
    assert(cfg.thermal == "/sys/class/thermal/thermal_zone0");

    assert(linux_board_preset("luckfox-pico", cfg));
    assert(cfg.maturity == HardwareMaturity::Experimental);
    assert(cfg.i2c.at(0) == "/dev/i2c-3");
    assert(cfg.thermal == "/sys/class/thermal/thermal_zone0");

    assert(linux_board_preset("linux-generic", cfg));
    assert(cfg.maturity == HardwareMaturity::Experimental);
    assert(cfg.i2c.at(0) == "/dev/i2c-1");
    assert(cfg.thermal == "/sys/class/thermal/thermal_zone0");

    assert(!linux_board_preset("nonexistent-sbc", cfg));

    // LinuxBoard exposes configured maturity on both board and BoardProfile
    LinuxBoard rpi(cfg);
    assert(rpi.maturity() == HardwareMaturity::Experimental);
    BoardProfile bp;
    rpi.describe(bp);
    assert(bp.maturity == HardwareMaturity::Experimental);
}

}  // namespace

int main() {
    test_maturity_precedence();
    test_chip_caps_and_defaults();
    test_rmt_board_channel_accounting();
    test_spi_display_and_sd_pins();
    test_null_and_emac_network_manager_stub();
    test_version_json_and_node_labels();
    test_linux_sbc_presets();
    std::cout << "test_chip_caps: all passed" << std::endl;
    return 0;
}

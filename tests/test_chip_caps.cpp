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

void test_adc1_board_masks() {
    auto& fw = CapabilityFirewall::instance();
    fw.reset();

    // Host simulator maps ADC1 channel ch -> GPIO (ch + 1): ch0=GPIO1, ch1=GPIO2, ch2=GPIO3.
    BoardProfile p;
    p.reserved_gpio_mask = (1ULL << 1);     // board reserves GPIO 1 (ADC1 ch 0)
    p.input_only_gpio_mask = (1ULL << 2);   // board button on GPIO 2 (ADC1 ch 1)
    fw.set_board_profile(p);

    // Neither ch 0 (reserved) nor ch 1 (board input-only button) may be advertised as claimable ADC1
    const uint16_t mask = fw.claimable_adc1_mask();
    assert((mask & (1U << 0)) == 0);
    assert((mask & (1U << 1)) == 0);
    assert((mask & (1U << 2)) != 0);

    const PeripheralSnapshot snap = fw.peripheral_snapshot();
    assert((snap.adc & (1U << 0)) == 0);
    assert((snap.adc & (1U << 1)) == 0);
    assert((snap.adc & (1U << 2)) != 0);

    // Explicitly requesting ADC1 ch 0 or ch 1 must fail admission cleanly
    std::string err;
    assert(!fw.register_pod("default/adc-res",
                            R"({"spec":{"containers":[{"name":"c","resources":{"requests":{"esp32.io/adc1-channel-0":"1"}}}]}})",
                            err));
    assert(!fw.register_pod("default/adc-btn",
                            R"({"spec":{"containers":[{"name":"c","resources":{"requests":{"esp32.io/adc1-channel-1":"1"}}}]}})",
                            err));
    // Claiming unreserved ch 2 succeeds
    assert(fw.register_pod("default/adc-ok",
                           R"({"spec":{"containers":[{"name":"c","resources":{"requests":{"esp32.io/adc1-channel-2":"1"}}}]}})",
                           err));
    fw.unregister_pod("default/adc-ok");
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

    // Clipping bounds safety for rect (including negative x/y and non-positive w/h)
    {
        int x = -10, y = -5, w = 20, h = 15;
        assert(SpiSt7789Display::clip_rect(240, 135, x, y, w, h));
        assert(x == 0 && y == 0 && w == 10 && h == 10);

        x = 0; y = 0; w = 0; h = 10;
        assert(!SpiSt7789Display::clip_rect(240, 135, x, y, w, h));
        x = 0; y = 0; w = -5; h = 10;
        assert(!SpiSt7789Display::clip_rect(240, 135, x, y, w, h));
        x = -20; y = 0; w = 10; h = 10;
        assert(!SpiSt7789Display::clip_rect(240, 135, x, y, w, h));
    }

    // Clipping bounds safety for text spans (negative x/y, overflow width, off-screen)
    {
        int ox = 0, ow = 0, skip_px = 0, oy = 0, orows = 0, skip_row = 0;
        // Negative x: must clamp out_x to 0, out_w <= width, skip_px == -x
        assert(SpiSt7789Display::clip_text_span(240, 135, -10, 0, 100, ox, ow, skip_px, oy, orows, skip_row));
        assert(ox == 0 && ow == 240 && skip_px == 10 && oy == 0 && orows == 8 && skip_row == 0);

        // Partially visible from negative x ("ABCD" = 24px at x=-18 -> 6px visible at x=0)
        assert(SpiSt7789Display::clip_text_span(240, 135, -18, -3, 4, ox, ow, skip_px, oy, orows, skip_row));
        assert(ox == 0 && ow == 6 && skip_px == 18 && oy == 0 && orows == 5 && skip_row == 3);

        // Completely off-screen left / right / top / bottom
        assert(!SpiSt7789Display::clip_text_span(240, 135, -24, 0, 4, ox, ow, skip_px, oy, orows, skip_row));
        assert(!SpiSt7789Display::clip_text_span(240, 135, 240, 0, 4, ox, ow, skip_px, oy, orows, skip_row));
        assert(!SpiSt7789Display::clip_text_span(240, 135, 0, -8, 4, ox, ow, skip_px, oy, orows, skip_row));
        assert(!SpiSt7789Display::clip_text_span(240, 135, 0, 135, 4, ox, ow, skip_px, oy, orows, skip_row));
    }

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
    auto& fw = CapabilityFirewall::instance();
    fw.reset();

    {
        const std::string vj = api::version_json();
        models::JsonValue doc;
        std::string err;
        assert(models::parse_json(vj, doc, err));
        assert(doc.get_string("maturity", "") == "verified");
    }

    // /version reflects effective board+chip maturity when an experimental board profile is active
    {
        BoardProfile exp_profile;
        exp_profile.name = "raspberry-pi";
        exp_profile.maturity = HardwareMaturity::Experimental;
        fw.set_board_profile(exp_profile);
        const std::string vj = api::version_json();
        models::JsonValue doc;
        std::string err;
        assert(models::parse_json(vj, doc, err));
        assert(doc.get_string("maturity", "") == "experimental");
        fw.reset();
    }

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
    test_adc1_board_masks();
    test_spi_display_and_sd_pins();
    test_null_and_emac_network_manager_stub();
    test_version_json_and_node_labels();
    test_linux_sbc_presets();
    std::cout << "test_chip_caps: all passed" << std::endl;
    return 0;
}

#pragma once

#include "hal/chip_caps.hpp"
#include "hal/hal_types.hpp"
#include "hal/node_storage.hpp"
#include "hal/pod_buses.hpp"
#include "hal/pod_rmt.hpp"
#include "models/peripherals.hpp"
#include "osal/mutex.hpp"

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <map>
#include <array>
#include <bitset>
#include <vector>

namespace kube32::models {
struct JsonValue;
}

namespace kube32::hal {

// Pins a bus runs on: SDA/SCL for I2C, TX/RX for UART; -1 when unset.
struct BusPins {
    int8_t a{-1};
    int8_t b{-1};
};

// What the board around the chip takes for itself and which buses it offers.
// Set once at boot from the board profile (main_esp32.cpp, and main_host.cpp
// on a Linux board); the defaults describe a bare devkit.
struct BoardProfile {
    std::string name{"generic"};
    uint64_t reserved_gpio_mask{0};                    // pins wired to on-board peripherals
    uint64_t input_only_gpio_mask{0};                  // board pins claimable only via esp32.io/gpio-input-N (e.g., active-low buttons)
    uint8_t i2c_bus_mask{KUBE32_CHIP_I2C_MASK};        // I2C controllers pods may claim
    uint8_t uart_port_mask{KUBE32_CHIP_UART_MASK};     // UART ports pods may claim
    // Pins a claimed bus uses when the pod names none (target-conditional
    // defaults from hal/chip_caps.hpp). A bus without defaults needs pins in
    // the pod's annotations.
    BusPins i2c_pins[2]{{KUBE32_DEFAULT_I2C0_SDA, KUBE32_DEFAULT_I2C0_SCL}, {}};
    BusPins uart_pins[3]{{}, {KUBE32_DEFAULT_UART1_TX, KUBE32_DEFAULT_UART1_RX}, {}};
    // I2C buses whose pins and speed the board sets (a Linux I2C adapter):
    // a claim or device grant of one takes no pins, and no annotation sets them
    uint8_t i2c_fixed_mask{0};
    // Addresses on each bus that the board's own drivers hold: pods' transfers
    // to them are denied, no device grant names them and discovery skips them
    std::bitset<128> i2c_reserved[2];
    // The board reads its chip's temperature: the Node advertises
    // hardware.kube32.io/chip-temp
    bool chip_temp{KUBE32_CHIP_HAS_TEMP_SENSOR};
    // RMT (IR) channels run on claimable pins and, for TX, also on the pins
    // of rmt_tx_pin_mask: an IR LED on a pad the chip mask reserves (a
    // console UART pin the board leaves unused). The default pins serve a
    // claim without a pin in its annotation; -1 means the claim must name one.
    uint64_t rmt_tx_pin_mask{0};
    int8_t rmt_tx_default_pin{-1};
    int8_t rmt_rx_default_pin{-1};
    // RMT directions (rmt_dir_bit) whose one channel the board runs on its
    // own device (a Linux board's infrared transmitter and receiver): the
    // direction offers that channel, a claim takes no pin and its annotation
    // names none
    uint8_t rmt_fixed_mask{0};
    // RMT TX channels the board's own devices keep (an addressable LED):
    // pods may claim the chip's other channels
    uint8_t rmt_tx_board_channels{0};
    // On-board devices the board has (KUBE32_CAP_DISPLAY, KUBE32_CAP_KEYBOARD,
    // KUBE32_CAP_SPEAKER, KUBE32_CAP_LED): the Node advertises their
    // hardware.kube32.io/* grants
    uint32_t onboard_devices{0};
    // Optional internal RMII Ethernet PHY configuration (for ESP32 / ESP32-P4 boards)
    enum class EthPhyType : uint8_t { None = 0, Ip101, Lan87xx, Rtl8201, Dp83848, Ksz80xx };
    struct EthConfig {
        EthPhyType phy{EthPhyType::None};
        int8_t mdc_gpio{-1};
        int8_t mdio_gpio{-1};
        int8_t phy_rst_gpio{-1};
        int8_t phy_power_gpio{-1};  // pulled HIGH before init when >= 0 (e.g. WT32-ETH01 GPIO 16, Olimex GPIO 12)
        int8_t phy_addr{1};
        // RMII clock: true = MAC outputs 50 MHz clock on rmii_clk_gpio, false = external clock input on rmii_clk_gpio
        bool rmii_clk_out{false};
        int8_t rmii_clk_gpio{-1};
        // Explicit RMII data pins when SOC_EMAC_USE_MULTI_IO_MUX (ESP32-P4); -1 uses IDF default
        int8_t tx_en_gpio{-1};
        int8_t txd0_gpio{-1};
        int8_t txd1_gpio{-1};
        int8_t crs_dv_gpio{-1};
        int8_t rxd0_gpio{-1};
        int8_t rxd1_gpio{-1};
        bool enabled() const { return phy != EthPhyType::None; }
    };
    EthConfig eth;
    // Verification maturity of this board profile
    HardwareMaturity maturity{KUBE32_CHIP_MATURITY};
};

struct PeripheralSnapshot {
    uint64_t gpio{0};
    uint16_t adc{0};
    uint8_t i2c{0};
    uint8_t uart{0};
    models::PeripheralInventory available;
};

enum class BusyResource : uint8_t { None, Bus, Volume };

struct VolumeGrant {
    std::string claim;
    std::string uid; // empty for an inline directory
    uint64_t capacity{0};
    StorageMedium required{StorageMedium::None};
    bool exclusive{false};
    bool read_only{false};
};

struct PodSecurityRecord {
    std::string pod_id;
    DeviceGrant grant;
    SecurityAction action{SecurityAction::LogAndDeny};
    std::atomic<uint32_t> violation_count{0};
    VolumeGrant volume;
    std::vector<BusAssignment> buses;   // I2C/UART controllers with their pins (drivers installed)
    std::vector<RmtAssignment> rmt;     // RMT channels with their pins and settings (channels created)
    // Device grant (kube32.io/i2c-device): the one address the pod may use
    // on a shared I2C bus, with the multiplexer channel it sits behind
    bool has_i2c_device{false};
    models::I2cLocation i2c_device;
    // On-board devices (models::kFollowedDevices) the pod's spec lists; the
    // grant of a hardware-following pod holds those the node has
    uint32_t listed_devices{0};
    bool follows_hardware{false};
};

// What a pod's transfer to an I2C address may use
enum class I2cAccess : uint8_t {
    Denied,
    Bus,      // the pod claims the bus whole (esp32.io/i2c-bus-N): hal::i2c_bus_*
    Device,   // the pod's device grant: hal::i2c_device_* with the grant's location
    Absent    // an address of the board's own drivers on a bus the pod claims
              // whole: the bus it was given has no device there (HAL_ERR_NODEV)
};

class CapabilityFirewall {
public:
    static CapabilityFirewall& instance();

    // Pod Deployment Lifecycle
    // Compiles resources.requests from pod JSON manifest into a DeviceGrant.
    // Detects hardware collisions and updates the global hardware allocation registry.
    //
    // I2C and UART claims (esp32.io/i2c-bus-N, esp32.io/i2c, esp32.io/uart-N,
    // esp32.io/uart) take their pins from the pod's annotations
    //   kube32.io/i2c-bus-N: "sda=<pin>,scl=<pin>[,hz=<SCL Hz>]"
    //   kube32.io/uart-N:    "tx=<pin>,rx=<pin>[,baud=<rate>]"
    // or from the board profile's defaults. The pins are claimed like GPIO
    // claims (refused when the chip or the board reserves them or another pod
    // holds them) and the bus driver is installed on them; unregister_pod
    // removes it.
    //
    // An input pin (esp32.io/gpio-input-N: "1") is read and configured as an
    // input with or without a pull, never driven; GPIO 0 may be claimed so.
    //
    // RMT claims (esp32.io/rmt-tx, esp32.io/rmt-rx: "1", one channel of each
    // per pod) take their pin and settings from
    //   kube32.io/rmt-tx: "pin=<n>[,carrier=<Hz>][,duty=<percent>]"
    //   kube32.io/rmt-rx: "pin=<n>[,active=low|high][,idle_us=<n>]"
    // or the board profile's default pin, and are claimed and installed the
    // same way. A direction the board runs on its own device
    // (BoardProfile::rmt_fixed_mask) takes the settings without a pin.
    //
    // A device grant (annotation kube32.io/i2c-device:
    // "bus=<n>,addr=0x<hh>[,mux=0x<hh>:<channel>]") gives the pod one address
    // on I2C bus n, shared with the grants of other pods: the first grant
    // claims the board's default pins of the bus and installs it, the last
    // one to go releases it. A multiplexer in the grant is switched to the
    // pod's channel before each of its transfers, and its own address stays
    // out of the pod's reach. A bus is either claimed whole by one pod or
    // shared by grants: whichever is admitted first keeps it, and the other
    // is refused with `out_busy` set (the kubelet keeps such a pod Pending and
    // admits it again later).
    bool register_pod(const std::string& pod_id, const std::string& pod_manifest_json, std::string& out_error, bool* out_busy = nullptr);
    bool register_pod(const std::string& pod_id, const std::string& pod_manifest_json, std::string& out_error, BusyResource& busy);
    bool register_pod(const std::string& pod_id, const models::JsonValue& pod_manifest, std::string& out_error, BusyResource& busy);

    // Direct registration with pre-compiled grant
    bool grant_capabilities(const std::string& pod_id, const DeviceGrant& grant, std::string& out_error);

    // Release all claimed peripherals upon pod termination
    void unregister_pod(const std::string& pod_id);

    // Cached per-runtime handle for lock-free hot-path permission checks.
    struct FastPodHandle {
        std::shared_ptr<PodSecurityRecord> record;
        uint64_t generation{0};
    };

    // Gatekeeper Enforcement Check (O(1) fast path)
    bool check_permission(std::string_view pod_id, PeripheralType type, uint32_t pin_or_port, AccessMode mode);
    bool check_permission_fast(std::string_view pod_id, FastPodHandle& handle, PeripheralType type, uint32_t pin_or_port, AccessMode mode);
    // A transfer of the pod to `addr` on I2C bus `bus`: the whole bus, its
    // device grant (`out_device` set to the granted location), an address
    // the board keeps on a bus the pod claims whole, or denied and logged as
    // a violation
    I2cAccess check_i2c(std::string_view pod_id, uint32_t bus, uint32_t addr, AccessMode mode, models::I2cLocation& out_device);
    I2cAccess check_i2c_fast(std::string_view pod_id, FastPodHandle& handle, uint32_t bus, uint32_t addr, AccessMode mode, models::I2cLocation& out_device);

    // Context Pointer Lookup for Wasm3 Userdata Binding
    const PodSecurityRecord* get_pod_security_record(std::string_view pod_id) const;

    // Volume claim of a pod (persistentVolumeClaim, kube32.io/sd); empty otherwise.
    std::string sd_claim(const std::string& pod_id) const;
    VolumeGrant volume_grant(const std::string& pod_id) const;
    // True when the pod's volume must be on a microSD card.
    bool volume_needs_card(const std::string& pod_id) const;
    // A claim is a directory name: 1..32 characters of [a-z0-9-], no leading '-'.
    static bool valid_sd_claim(const std::string& claim);

    // Global Telemetry & Status
    uint64_t get_allocated_gpio_mask() const;
    uint16_t get_allocated_adc1_mask() const;
    uint8_t  get_allocated_i2c_mask() const;
    uint8_t  get_allocated_uart_mask() const;

    // Board profile; pins and buses outside it cannot be claimed.
    void set_board_profile(const BoardProfile& profile);
    BoardProfile board_profile() const;
    PeripheralSnapshot peripheral_snapshot() const;
    // What pods can claim on this board, whether claimed or not: the node's
    // capacity for esp32.io/gpio, esp32.io/adc and esp32.io/i2c.
    uint64_t claimable_gpio_mask() const;
    uint16_t claimable_adc1_mask() const;
    uint8_t  claimable_i2c_mask() const;
    uint8_t  claimable_uart_mask() const;
    // RMT channels pods can claim on this board (esp32.io/rmt-tx and
    // esp32.io/rmt-rx capacity): one per pin a channel can use, at most the
    // chip's four of each direction less the TX channels the board keeps;
    // one for a direction the board runs on its own device
    uint32_t claimable_rmt_tx_count() const;
    uint32_t claimable_rmt_rx_count() const;
    // BoardProfile::onboard_devices
    uint32_t onboard_devices() const;
    // The devices the node offers pods: the on-board ones and, when the
    // board reads it, the chip's temperature (KUBE32_CAP_CHIP_TEMP)
    uint32_t node_devices() const;
    // The on-board devices a registered pod's spec lists (`listed`), those
    // its grant holds (`held`) and whether it follows its hardware
    // (kube32.io/placement: hardware): such a pod holds the listed devices
    // the node has. False for a pod not registered.
    bool pod_devices(const std::string& pod_id, uint32_t& listed, uint32_t& held, bool& follows) const;
    // A pod's grant holds one of `capabilities` (KUBE32_CAP_*)
    bool capability_held(uint32_t capabilities) const;
    uint32_t get_allocated_rmt_tx_count() const;
    uint32_t get_allocated_rmt_rx_count() const;
    // Buses (with pins) the pod was admitted with
    std::vector<BusAssignment> pod_buses(const std::string& pod_id) const;
    // RMT channels the pod was admitted with
    std::vector<RmtAssignment> pod_rmt(const std::string& pod_id) const;

    // Lends I2C controller `bus` on the board's default pins to the node
    // itself (device discovery, hal/i2c_discovery.hpp) when the board offers
    // the bus and no pod holds the controller or the pins. Pod admission
    // waits until the bus is returned; a lend is refused while an admission
    // is in progress. A bus shared by device grants is lent as it is when
    // `out_shared` is given: it is set, the bus stays installed until it is
    // returned, and the node transfers through hal::i2c_device_* beside the
    // pods. A bus a pod claims whole is never lent.
    bool lend_i2c_bus(uint8_t bus, BusPins& out_pins, bool* out_shared = nullptr);
    void return_i2c_bus(uint8_t bus);
    // Pods holding a device grant on `bus`
    uint32_t i2c_sharers(uint8_t bus) const;
    // A pod's device grant holds the address at `loc`
    bool i2c_device_granted(const models::I2cLocation& loc) const;
    // The board's own drivers hold `addr` on `bus` (BoardProfile::i2c_reserved)
    bool i2c_address_reserved(uint8_t bus, uint8_t addr) const;

    // Reset all allocations and the board profile (used in test teardown)
    void reset();

    // Security violation audit hook
    // (`address`: the I2C address of a denied transfer, -1 for none)
    void log_violation(std::string_view pod_id, PeripheralType type, uint32_t target, AccessMode mode, int32_t address = -1);

private:
    CapabilityFirewall();
    ~CapabilityFirewall() = default;

    CapabilityFirewall(const CapabilityFirewall&) = delete;
    CapabilityFirewall& operator=(const CapabilityFirewall&) = delete;

    bool allocate_generic_gpios(uint32_t count, DeviceGrant& grant, const std::string& pod_id, std::vector<uint32_t>& out_claimed, std::string& out_error);
    bool allocate_generic_i2c(uint32_t count, DeviceGrant& grant, const std::string& pod_id, std::vector<uint32_t>& out_claimed, std::string& out_error);
    bool reserve_adc_pad(uint32_t ch, const std::string& pod_id, std::vector<uint32_t>& pins, std::string& error);
    bool allocate_generic_adc(uint32_t count, DeviceGrant& grant, const std::string& pod_id,
                              std::vector<uint32_t>& channels, std::vector<uint32_t>& pins, std::string& out_error);
    bool allocate_generic_uart(uint32_t count, DeviceGrant& grant, const std::string& pod_id, std::vector<uint32_t>& out_claimed, std::string& out_error);
    // Claims `pin` for the pod as part of `what` ("I2C0 sda", "RMT TX"):
    // refused when the chip or the board reserves it (unless `also_allowed`
    // offers it) or when another pod, or this one already, holds it.
    bool claim_pin(const std::string& pod_id, uint32_t pin, const std::string& what, uint64_t also_allowed, std::vector<uint32_t>& out_claimed_pins,
                   std::string& out_error);
    // Pins of every bus in `grant`: from `annotations` (kube32.io/i2c-bus-N,
    // kube32.io/uart-N) or the board defaults, claimed for the pod.
    bool claim_bus_pins(const std::string& pod_id, const DeviceGrant& grant, const std::map<std::string, std::string>& annotations,
                        std::vector<BusAssignment>& out_buses, std::vector<uint32_t>& out_claimed_pins, std::string& out_error);
    // The RMT channels of `grant` with their pins and settings: from
    // `annotations` (kube32.io/rmt-tx, kube32.io/rmt-rx) or the board
    // defaults, pins claimed for the pod.
    bool claim_rmt_pins(const std::string& pod_id, const DeviceGrant& grant, const std::map<std::string, std::string>& annotations,
                        std::vector<RmtAssignment>& out_rmt, std::vector<uint32_t>& out_claimed_pins, std::string& out_error);
    bool register_pod_locked(const std::string& pod_id, const models::JsonValue& doc, std::vector<BusAssignment>& out_buses,
                             std::vector<RmtAssignment>& out_rmt, std::string& out_error, BusyResource& out_busy);
    void refresh_handle(std::string_view pod_id, FastPodHandle& handle) const;
    void sync_i2c_reserved_bits_locked();
    bool is_i2c_reserved_fast(uint32_t bus, uint32_t addr) const;
    static bool is_permitted(const PodSecurityRecord& rec, PeripheralType type, uint32_t pin_or_port, AccessMode mode);
    // The device grant of a pod being admitted: the bus offered, not claimed
    // whole by anyone, the part not granted to another pod, the bus's pins
    // claimed for it when it is the first grant
    bool claim_i2c_device(const std::string& pod_id, const std::string& annotation, const DeviceGrant& grant, models::I2cLocation& out_loc,
                          std::string& out_error, BusyResource& out_busy);
    // A shared bus lost its last user: its pins are free again
    void release_shared_i2c_locked(uint8_t bus);
    bool grant_capabilities_locked(const std::string& pod_id, const DeviceGrant& grant, std::vector<BusAssignment>& out_buses,
                                   std::vector<RmtAssignment>& out_rmt, std::string& out_error);
    // Installs the bus drivers and RMT channels of a registered pod, and
    // joins the shared bus of its device grant (`shared`, when it has one);
    // unregisters it on failure.
    bool install_drivers(const std::string& pod_id, const std::vector<BusAssignment>& buses, const std::vector<RmtAssignment>& rmt,
                         const BusAssignment* shared, std::string& out_error);
    uint64_t claimable_gpio_mask_locked() const;
    uint16_t claimable_adc1_mask_locked() const;
    // Marks a pod admission in progress and waits for buses lent to the node
    void begin_admission();
    void end_admission();
    uint32_t claimable_rmt_count_locked(RmtDir dir) const;
    uint32_t allocated_rmt_count_locked(RmtDir dir) const;

    mutable osal::Mutex mutex_;
    std::map<std::string, std::shared_ptr<PodSecurityRecord>, std::less<>> pod_records_;
    std::atomic<uint64_t> generation_{1};
    std::array<std::atomic<uint64_t>, 4> i2c_reserved_bits_{};
    uint64_t allocated_gpio_mask_{0};
    uint16_t allocated_adc1_mask_{0};
    uint8_t  allocated_i2c_mask_{0};
    uint8_t  allocated_uart_mask_{0};
    uint8_t  lent_i2c_mask_{0};    // I2C controllers lent to the node
    uint32_t admissions_{0};       // pod admissions in progress
    uint8_t  i2c_sharers_[2]{};    // pods with a device grant on each bus
    uint8_t  i2c_shared_scans_[2]{};   // discovery scans of a shared bus in progress
    BoardProfile profile_;

    // Global Hardware Ownership Registry (for collision detection)
    std::array<std::string, 64> gpio_owners_;
    std::array<std::string, 16> adc1_owners_;
    std::array<std::string, 8>  i2c_owners_;
    std::array<std::string, 8>  uart_owners_;
};

} // namespace kube32::hal

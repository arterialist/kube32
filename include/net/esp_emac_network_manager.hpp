#pragma once

// Internal RMII Ethernet MAC backend for ESP32 (classic) and ESP32-P4 boards
// (CONFIG_ETH_USE_ESP32_EMAC). Uses BoardProfile::EthConfig to configure the
// SMI pins, RMII clock/data pins, optional PHY power pin, and standard PHY
// driver (IP101, LAN87XX, RTL8201, DP83848, KSZ80XX).

#include "hal/capability_firewall.hpp"
#include "net/network_manager.hpp"

#include <memory>

namespace kube32::net {

std::unique_ptr<NetworkManager> create_esp_emac_network_manager(const hal::BoardProfile::EthConfig& cfg);

// Clean headless/serial-only NetworkManager fallback for targets compiled
// without Wi-Fi or Ethernet (e.g. ESP32-H2 or non-EMAC P4 builds).
std::unique_ptr<NetworkManager> create_null_network_manager();

}  // namespace kube32::net

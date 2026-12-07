#pragma once

#include <ESPmDNS.h>
#include <EspUsbHost.h>
#include <SNMP_Agent.h>
#include <WiFiUdp.h>
#include <atomic>

namespace PrinterDiscovery {

constexpr char name[] = "Pantum M6518 Wi-Fi";
static std::atomic<uint8_t> pantumAddress{0};
static std::atomic<bool> refreshDeviceId{false};
static std::string deviceId;
static WiFiUDP udp;

inline SNMPAgent& agent() {
  static SNMPAgent instance("public", "");
  return instance;
}

inline void connected(uint8_t address) {
  pantumAddress.store(address);
  refreshDeviceId.store(true);
}

inline void disconnected(uint8_t address) {
  pantumAddress.compare_exchange_strong(address, 0);
}

inline void advertise(uint16_t rawPort) {
  MDNS.setInstanceName(name);
  if (MDNS.addService("pdl-datastream", "tcp", rawPort)) {
    MDNS.addServiceTxt("pdl-datastream", "tcp", "txtvers", "1");
    MDNS.addServiceTxt("pdl-datastream", "tcp", "ty", "Pantum M6500 Series");
    MDNS.addServiceTxt("pdl-datastream", "tcp", "product", "(Pantum M6500 series)");
    MDNS.addServiceTxt("pdl-datastream", "tcp", "usb_MFG", "Pantum");
    MDNS.addServiceTxt("pdl-datastream", "tcp", "usb_MDL", "M6500 series");
    MDNS.addServiceTxt("pdl-datastream", "tcp", "qtotal", "1");
  }
}

inline void begin(uint16_t rawPort) {
  static bool configured = false;
  SNMPAgent& snmp = agent();
  if (configured) {
    snmp.restartUDP();
    return;
  }
  // Standard system and Host Resources MIB entries, with one printer at index 1.
  snmp.addReadOnlyStaticStringHandler(".1.3.6.1.2.1.1.1.0", name);
  snmp.addOIDHandler(".1.3.6.1.2.1.1.2.0", ".0.0");
  snmp.addDynamicReadOnlyTimestampHandler(".1.3.6.1.2.1.1.3.0", []() -> uint32_t { return millis() / 10; });
  snmp.addReadOnlyStaticStringHandler(".1.3.6.1.2.1.1.5.0", name);
  snmp.addReadOnlyIntegerHandler(".1.3.6.1.2.1.25.3.2.1.1.1", 1);
  snmp.addOIDHandler(".1.3.6.1.2.1.25.3.2.1.2.1", ".1.3.6.1.2.1.25.3.1.5");
  snmp.addReadOnlyStaticStringHandler(".1.3.6.1.2.1.25.3.2.1.3.1", "Pantum M6500 Series");
  snmp.addDynamicIntegerHandler(".1.3.6.1.2.1.25.3.2.1.5.1", [] { return pantumAddress.load() ? 2 : 5; });
  // The bridge can report USB presence, but cannot read the Pantum engine state.
  snmp.addReadOnlyIntegerHandler(".1.3.6.1.2.1.25.3.5.1.1.1", 2);
  snmp.addDynamicReadOnlyStringHandler(".1.3.6.1.2.1.25.3.5.1.2.1", []() -> const std::string {
    return std::string(1, pantumAddress.load() ? '\0' : '\x02'); // offline bit
  });
  snmp.addReadOnlyStaticStringHandler(".1.3.6.1.2.1.43.5.1.1.16.1", name);

  // PWG 5107.1 Printer Port Monitor MIB. Port 1 is the existing RAW service.
  static uint32_t count = 1;
  snmp.addReadOnlyStaticStringHandler(".1.3.6.1.4.1.2699.1.2.1.1.1.0", "en");
  snmp.addGaugeHandler(".1.3.6.1.4.1.2699.1.2.1.1.2.0", &count);
  snmp.addGaugeHandler(".1.3.6.1.4.1.2699.1.2.1.1.3.0", &count);
  snmp.addReadOnlyStaticStringHandler(".1.3.6.1.4.1.2699.1.2.1.2.1.1.2.1", name);
  snmp.addDynamicReadOnlyStringHandler(".1.3.6.1.4.1.2699.1.2.1.2.1.1.3.1", []() -> const std::string {
    return pantumAddress.load() ? deviceId : std::string();
  });
  snmp.addGaugeHandler(".1.3.6.1.4.1.2699.1.2.1.2.1.1.4.1", &count);
  snmp.addReadOnlyIntegerHandler(".1.3.6.1.4.1.2699.1.2.1.2.1.1.5.1", 1);
  snmp.addReadOnlyIntegerHandler(".1.3.6.1.4.1.2699.1.2.1.2.1.1.6.1", 1);
  snmp.addReadOnlyStaticStringHandler(".1.3.6.1.4.1.2699.1.2.1.2.1.1.7.1", "public");
  snmp.addReadOnlyIntegerHandler(".1.3.6.1.4.1.2699.1.2.1.2.1.1.8.1", 1);
  snmp.addReadOnlyIntegerHandler(".1.3.6.1.4.1.2699.1.2.1.3.1.1.2.1.1", 1);
  snmp.addReadOnlyStaticStringHandler(".1.3.6.1.4.1.2699.1.2.1.3.1.1.3.1.1", "RAW");
  snmp.addReadOnlyStaticStringHandler(".1.3.6.1.4.1.2699.1.2.1.3.1.1.4.1.1", "");
  snmp.addReadOnlyIntegerHandler(".1.3.6.1.4.1.2699.1.2.1.3.1.1.5.1.1", 11);
  snmp.addReadOnlyIntegerHandler(".1.3.6.1.4.1.2699.1.2.1.3.1.1.6.1.1", rawPort);
  snmp.addReadOnlyIntegerHandler(".1.3.6.1.4.1.2699.1.2.1.3.1.1.7.1.1", 2);
  snmp.addReadOnlyIntegerHandler(".1.3.6.1.4.1.2699.1.2.1.3.1.1.8.1.1", 0);
  snmp.addReadOnlyIntegerHandler(".1.3.6.1.4.1.2699.1.2.1.3.1.1.9.1.1", 2);
  snmp.sortHandlers();
  snmp.setUDP(&udp);
  configured = true;
}

inline void poll(EspUsbHost& host, uint8_t interfaceNumber) {
  if (refreshDeviceId.exchange(false)) {
    deviceId.clear();
    const uint8_t address = pantumAddress.load();
    uint8_t data[256];
    size_t received = 0;
    // USB Printer Class GET_DEVICE_ID. The first two bytes include their own length.
    // Control transfers must run outside the USB callback.
    if (address && host.vendorControlTransfer(0xa1, 0, 0, interfaceNumber, data,
                                               sizeof(data), &received, address, 1000) && received >= 2) {
      size_t length = (size_t(data[0]) << 8) | data[1];
      if (length > 2 && length <= received) {
        size_t textLength = strnlen(reinterpret_cast<const char*>(data + 2), length - 2);
        deviceId.assign(reinterpret_cast<const char*>(data + 2), textLength);
      }
    }
  }
  if (agent().loop() == SNMP_REQUEST_TOO_LARGE) udp.clear();
}

} // namespace PrinterDiscovery

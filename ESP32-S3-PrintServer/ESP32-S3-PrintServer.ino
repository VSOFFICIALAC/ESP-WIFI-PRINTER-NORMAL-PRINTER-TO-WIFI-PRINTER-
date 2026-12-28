/*
  ESP32-S3 USB print server

  Bridges Wi-Fi print jobs to a USB Printer Class (0x07) interface.
  RAW/JetDirect uses TCP port 9100. LPR/LPD (RFC 1179) uses port 515.

  Arduino libraries
    EspUsbHost, SNMP_Agent 2.1.0, Adafruit NeoPixel, Adafruit GFX Library, and Adafruit SSD1306.

  Startup
    The board first tries the Wi-Fi network saved in NVS. If it cannot
    connect before WIFI_CONNECT_TIMEOUT_MS, join the setup access point
    and open http://192.168.4.1. Saving new settings restarts the board.
    Hold the active-low BOOT button for RESET_HOLD_MS to clear settings.

  RGB status
    Alternating green/red: connecting to Wi-Fi. Blinking blue: setup portal.
    Solid red: printer absent. Solid green: ready. Fast green: printing.
    Blinking red: reset button held. Blinking yellow: printer status issue.
    Confirm the onboard RGB pin before changing RGB_LED_PIN.

  Arduino IDE settings for ESP32-S3 N16R8
    ESP32S3 Dev Module, USB CDC On Boot Disabled, USB-OTG (TinyUSB),
    UART0 / Hardware CDC upload, 16 MB flash, OPI PSRAM, and
    16M Flash (3MB APP/9.9MB FATFS).

  USB diagnostics
    Enable SCAN_ONLY_MODE to list the printer interfaces in Serial Monitor.
    Set PRINTER_INTERFACE_NUMBER to the interface with class 0x07, then
    disable SCAN_ONLY_MODE again to resume printing.
*/

#include <WiFi.h>
#include <WiFiUdp.h>
#include <ESPmDNS.h>
#include "MobilePrint.h"
#include "DashboardHtml.h"
#include "PantumUsbScan.h"
#include <Preferences.h>
#include <WebServer.h>
#include <Update.h>
#include <esp_app_desc.h>
#include <esp_app_format.h>
#include <esp_ota_ops.h>
#include <Adafruit_NeoPixel.h>
#include "esp_eap_client.h" // Use the WPA2-Enterprise API in ESP-IDF 5.1 and later.
                            // The SDK removed the older esp_wpa2.h header.

// ==================== OPTIONAL OLED DISPLAY ====================
// Set this to 0 to build without the OLED and its Adafruit libraries.
#define ENABLE_OLED_DISPLAY 1

#if ENABLE_OLED_DISPLAY
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
// Set this to 1 for the bold Adafruit GFX font, or 0 for regular weight.
#define OLED_FONT_BOLD 0

#if OLED_FONT_BOLD
#include <Fonts/FreeSansBold9pt7b.h>
#define OLED_FONT FreeSansBold9pt7b
#else
#include <Fonts/FreeSans9pt7b.h>
#define OLED_FONT FreeSans9pt7b
#endif
#endif

#include "EspUsbHost.h"
#include "LedTypes.h"
#include "PrinterDiscovery.h"

// ==================== CONFIGURATION ====================

const char *MDNS_HOSTNAME = "ESP32-PrintServer"; // The web portal is available at ESP32-PrintServer.local.

constexpr bool ENABLE_PJL_STATUS = false; // Pantum jobs use the Windows driver without PJL status polling.
constexpr bool ENABLE_MOBILE_IPP = false; // Upstream IPP generates HP PCL, which this build does not use.

const uint16_t RAW_PORT   = 9100;         // JetDirect/AppSocket
constexpr uint32_t RAW_IDLE_TIMEOUT_MS = 120000; // Two minutes without incoming data.
const uint16_t LPR_PORT   = 515;          // LPD (RFC 1179)

// Select the USB printer-class (0x07) interface, usually 0. Use SCAN_ONLY_MODE and
// Serial Monitor to confirm it.
const uint8_t PRINTER_INTERFACE_NUMBER = 0;
const bool SCAN_ONLY_MODE = false;

const size_t CHUNK_SIZE = 4096;
const uint32_t IO_TIMEOUT_MS = 10000;

// Wi-Fi fallback and setup access point
const uint32_t WIFI_CONNECT_TIMEOUT_MS = 30000; // Allow 30 seconds for Wi-Fi to connect.
const char *AP_SSID     = "ESP32-PrintServer";
const char *AP_PASSWORD = "12345678";
const IPAddress AP_IP(192, 168, 4, 1);

// Configuration reset button. Pressing it pulls the input to ground. GPIO0 is often the
// ESP32-S3 BOOT button. Check your board pinout.
const int RESET_BUTTON_PIN = 0;
const uint32_t RESET_HOLD_MS = 10000; // Hold for 10 seconds to reset.

// SSDP/UPnP network discovery and always-on web portal
const uint16_t SSDP_PORT = 1900;
const IPAddress SSDP_MULTICAST_IP(239, 255, 255, 250);
const uint16_t HTTP_PORT = 80;
const char *UPNP_DESCRIPTION_PATH = "/upnp/description.xml";
const uint32_t SSDP_REANNOUNCE_INTERVAL_MS = 5UL * 60UL * 1000UL; // Repeat announcements every five minutes.

const int RGB_LED_PIN   = 48;
const int RGB_LED_COUNT = 1;
// Use the board core's RGB_BRIGHTNESS setting from pins_arduino.h. Defining it again
// can break builds for boards with an onboard addressable LED.

#if ENABLE_OLED_DISPLAY
// 128x64 SSD1306 I2C OLED. GPIO8 and GPIO9 are separate from BOOT (GPIO0), the RGB LED
// (GPIO48), and native USB (GPIO19/20).
const int OLED_SDA_PIN = 8;
const int OLED_SCL_PIN = 9;
const int OLED_SCREEN_WIDTH = 128;
const int OLED_SCREEN_HEIGHT = 64;
const int OLED_RESET_PIN = -1;      // Four-pin modules have no separate reset pin.
const uint8_t OLED_I2C_ADDRESSES[] = {0x3C, 0x3D}; // Try the two standard SSD1306 I2C addresses.
#endif

// ==================== GLOBAL OBJECTS ====================

// One IPP engine; platform callbacks keep USB ownership in the main loop.
bool mobileWrite(const uint8_t *data, size_t len);
bool mobileReady();
bool mobileFlush();
void mobileActivity(bool active);
// Explicit declarations also work around Arduino's prototype scanner on the
// large raw HTML/JavaScript strings below.
void handleUpnpDescription();
void checkPrinterStatusPeriodic();
void servePrintClients();
mobileprint::Server mobileIpp(mobileWrite, mobileReady, mobileFlush, mobileActivity);

EspUsbHost usb;
WiFiServer rawServer(RAW_PORT);
WiFiServer lprServer(LPR_PORT);
WebServer configServer(80); // Serves setup and status pages.
Preferences prefs;
Adafruit_NeoPixel pixel(RGB_LED_COUNT, RGB_LED_PIN, NEO_GRB + NEO_KHZ800);

#if ENABLE_OLED_DISPLAY
Adafruit_SSD1306 oled(OLED_SCREEN_WIDTH, OLED_SCREEN_HEIGHT, &Wire, OLED_RESET_PIN);
bool oledReady = false;

// Blank the idle display to protect it from burn-in.
const unsigned long OLED_BURN_IN_PROTECT_MS = 30UL * 60UL * 1000UL; // 30 minutes.
const unsigned long OLED_PRINT_RESULT_MS = 6000;
unsigned long oledOnSinceMs = 0;
bool oledBurnInProtected = false;
bool oledPrintActive = false;
bool oledPrintResult = false;
bool oledProgressShown = false;
unsigned long oledLastProgressMs = 0;
String oledLastIp;
#endif

// ---- SSDP / UPnP ----
WiFiUDP ssdpUdp;
String deviceUuid;              // Stable UUID stored in NVS and used as the UPnP UDN.
uint32_t lastSsdpAnnounceMs = 0;
char ssdpRecvBuf[600];
bool portalStarted = false;     // Register HTTP routes only once, even across Wi-Fi reconnects.

volatile bool printerReady = false;
volatile uint8_t printerAddress = 0;
volatile bool pantumScannerDetected = false;
PantumUsbScan pantumScan;
bool printerHasIssue = false;       // Set by PJL polling, including when the status is unknown.
bool printerIsBusyPrinting = false; // PJL DISPLAY text indicates that the printer is printing.
uint32_t lastKnownWriteErrors = 0;  // Baseline USB write error count. See sendToPrinter().
String lastPrinterStatusRaw = "";   // Raw response to @PJL INFO STATUS.
long lastLoggedPjlCode = -999;      // Sentinel that ensures the first poll after connection is logged.
int pjlIdProbesLeft = 0;            // Remaining @PJL INFO ID attempts when the USB product string is empty.

// Read the manufacturer, product, and serial strings during USB enumeration, as in
// EspUsbHostDeviceInfo.ino. These do not require a PJL query.
String printerManufacturer = "";
String printerProduct = "";
String printerSerial = "";

uint8_t chunkBuffer[CHUNK_SIZE];

String savedSsid;
String savedPassword;
bool savedIsEnterprise = false; // True for WPA2-Enterprise (PEAP/TTLS and MSCHAPv2). Otherwise use WPA2-Personal.
String savedEapIdentity;        // Outer EAP identity, which can differ from the username.
String savedEapUsername;        // Inner MSCHAPv2 username.

uint32_t resetButtonPressStart = 0;
uint32_t resetButtonLastReport = 0;
bool resetButtonWasDown = false;
bool resetHeldOverrideLed = false; // Blink red while the reset button is held, overriding other states.

// ==================== RGB STATUS LED ====================

volatile LedState currentLedState = LED_STATE_OFF;

// Keep int in the signature because Arduino may insert its generated prototype before
// it sees the LedState declaration. The function body can use LedState normally.
void setLedState(int s) {
  currentLedState = (LedState)s;
}

// Call from every loop, including blocking Wi-Fi, portal, and print loops, to keep the
// LED animation smooth.
void updateLed() {
  LedState effective = resetHeldOverrideLed ? LED_STATE_RESET_HELD : currentLedState;

  uint32_t color = 0;
  uint32_t altColor = 0; // A nonzero alternate color replaces the off phase.
  bool blink = false;
  uint32_t periodMs = 300;

  switch (effective) {
    case LED_STATE_WIFI_CONNECTING:
      color = pixel.Color(0, 255, 0);     // Green.
      altColor = pixel.Color(255, 0, 0);  // Alternates with red.
      blink = true; periodMs = 300;
      break;
    case LED_STATE_AP_CONFIG:
      color = pixel.Color(0, 80, 255);    // Blue.
      blink = true; periodMs = 400;
      break;
    case LED_STATE_WAITING_PRINTER:
      color = pixel.Color(255, 0, 0);     // Solid red when the printer is off or disconnected.
      blink = false;
      break;
    case LED_STATE_IDLE_READY:
      color = pixel.Color(0, 255, 0);     // Green.
      blink = false;
      break;
    case LED_STATE_PRINTING:
      color = pixel.Color(0, 255, 0);     // Green.
      blink = true; periodMs = 150;       // Blink faster during print activity.
      break;
    case LED_STATE_RESET_HELD:
      color = pixel.Color(255, 0, 0);     // Red.
      blink = true; periodMs = 200;
      break;
    case LED_STATE_PRINTER_ERROR:
      color = pixel.Color(255, 200, 0);   // Yellow indicates a printer error or unknown status.
      blink = true; periodMs = 350;
      break;
    case LED_STATE_OFF:
    default:
      color = 0;
      blink = false;
      break;
  }

  bool on = true;
  if (blink) {
    on = (millis() % (periodMs * 2)) < periodMs;
  }

  uint32_t finalColor;
  if (blink && altColor != 0) {
    finalColor = on ? color : altColor; // Alternate between two colors without turning the LED off.
  } else {
    finalColor = on ? color : 0;
  }

  pixel.setPixelColor(0, finalColor);
  pixel.show();
}

#if ENABLE_OLED_DISPLAY
// Initialize the OLED once. Leave it disabled if neither supported address responds.
void initOled() {
  if (!Wire.begin(OLED_SDA_PIN, OLED_SCL_PIN)) {
    Serial.println("[OLED] Failed to start I2C.");
    return;
  }

  for (const uint8_t address : OLED_I2C_ADDRESSES) {
    Wire.beginTransmission(address);
    if (Wire.endTransmission() != 0) continue;
    oledReady = oled.begin(SSD1306_SWITCHCAPVCC, address, false, false);
    if (oledReady) break;
  }
  if (!oledReady) {
    Serial.println("[OLED] No display initialized at I2C address 0x3C or 0x3D.");
    return;
  }
  // Set the text color explicitly so the monochrome OLED draws lit pixels.
  oled.setTextColor(SSD1306_WHITE);
  // Restore the normal contrast selected by the library at initialization.
  oled.dim(false);
  // Use a proportional font so long IP addresses can fit at a readable size.
  oled.setFont(&OLED_FONT);
  oled.clearDisplay();
  oled.display();
  Serial.println("[OLED] 128x64 display ready.");
  oledOnSinceMs = millis();
  showOledSplash();
}

// Show the splash while Wi-Fi connects or the setup access point starts.
void showOledSplash() {
  if (!oledReady) return;
  oled.clearDisplay();
  drawOledIpLineAutoSize("PrintServer");
  oled.display();
}

// Draw a single centered line using the selected font and size.
void drawOledIpLine(const String &text, int size, int y) {
  oled.setTextSize(size);
  oled.setTextWrap(false); // Keep measurements and drawing on one line.
  int16_t x1, y1;
  uint16_t w, h;
  oled.getTextBounds(text.c_str(), 0, 0, &x1, &y1, &w, &h);
  int x = (OLED_SCREEN_WIDTH - (int)w) / 2 - x1;
  if (x < 0) x = 0;
  oled.setCursor(x, y);
  oled.print(text);
}

// Choose the largest text size that fits both display dimensions. Measure the active
// font with getTextBounds(). The caller clears and sends the buffer.
void drawOledIpLineAutoSize(const String &text) {
  const int marginPx = 0; // The visible panel already has some margin.
  const int maxWidthPx = OLED_SCREEN_WIDTH - marginPx;
  const int maxHeightPx = OLED_SCREEN_HEIGHT - marginPx;

  oled.setTextWrap(false); // Measure the full, unwrapped line.
  int16_t x1, y1;
  uint16_t w, h;

  int sizeByWidth = 1;
  for (int s = 2; s <= 10; s++) {
    oled.setTextSize(s);
    oled.getTextBounds(text.c_str(), 0, 0, &x1, &y1, &w, &h);
    if ((int)w > maxWidthPx) break;
    sizeByWidth = s;
  }
  int sizeByHeight = 1;
  for (int s = 2; s <= 10; s++) {
    oled.setTextSize(s);
    oled.getTextBounds(text.c_str(), 0, 0, &x1, &y1, &w, &h);
    if ((int)h > maxHeightPx) break;
    sizeByHeight = s;
  }
  int size = min(sizeByWidth, sizeByHeight);
  if (size < 1) size = 1;

  oled.setTextSize(size);
  oled.getTextBounds(text.c_str(), 0, 0, &x1, &y1, &w, &h);
  int y = (OLED_SCREEN_HEIGHT - (int)h) / 2 - y1;
  drawOledIpLine(text, size, y);
}

void updateOledIp(const String &ip) {
  if (!oledReady) return;
  if (oledBurnInProtected || oledPrintActive) return;

  if (oledPrintResult) {
    if (millis() - oledOnSinceMs < OLED_PRINT_RESULT_MS) return;
    oledPrintResult = false;
  }

  if (millis() - oledOnSinceMs >= OLED_BURN_IN_PROTECT_MS) {
    oledBurnInProtected = true;
    oled.clearDisplay();
    oled.display();
    Serial.println("[OLED] Display blanked after 30 minutes without print activity.");
    return;
  }

  // Only redraw when the IP changes to avoid unnecessary I2C traffic.
  if (ip == oledLastIp) return;
  oledLastIp = ip;

  oled.clearDisplay();
  drawOledIpLineAutoSize(ip);
  oled.display();
}

void drawOledPrintStatus(const char *title, const char *detail) {
  oled.clearDisplay();
  oled.setFont(nullptr);
  drawOledIpLine(title, 2, 15);
  drawOledIpLine(detail, 1, 42);
  oled.setFont(&OLED_FONT);
  oled.display();
}

void beginOledPrint() {
  if (!oledReady) return;
  oledBurnInProtected = false;
  oledPrintActive = true;
  oledPrintResult = false;
  oledProgressShown = false;
  oledLastIp = "";
  drawOledPrintStatus("Connected", "Waiting for data");
}

void updateOledPrintProgress(uint32_t bytes) {
  if (!oledReady || !oledPrintActive) return;
  const unsigned long now = millis();
  if (oledProgressShown && now - oledLastProgressMs < 500) return;
  oledProgressShown = true;
  oledLastProgressMs = now;
  char detail[22];
  if (bytes < 1024) snprintf(detail, sizeof(detail), "%lu bytes queued", (unsigned long)bytes);
  else snprintf(detail, sizeof(detail), "%lu KiB queued", (unsigned long)(bytes / 1024));
  drawOledPrintStatus("Sending", detail);
}

void endOledPrint(const char *title, const char *detail) {
  if (!oledReady) return;
  oledBurnInProtected = false;
  oledPrintActive = false;
  oledPrintResult = true;
  oledOnSinceMs = millis();
  oledLastIp = "";
  drawOledPrintStatus(title, detail);
}
#else
void beginOledPrint() {}
void updateOledPrintProgress(uint32_t) {}
void endOledPrint(const char *, const char *) {}
#endif

// Recalculate the idle LED state when Wi-Fi or printer availability changes, or after a
// print job. Temporary states take priority.
void recomputeIdleLedState() {
  if (WiFi.status() == WL_CONNECTED) {
    if (!printerReady) {
      setLedState(LED_STATE_WAITING_PRINTER);
    } else if (printerHasIssue) {
      setLedState(LED_STATE_PRINTER_ERROR);
    } else {
      setLedState(LED_STATE_IDLE_READY);
    }
  } else {
    setLedState(LED_STATE_WIFI_CONNECTING);
  }
}

// ==================== NVS: WI-FI SETTINGS ====================

bool loadWifiCredentials() {
  prefs.begin("wifi", true); // read-only
  savedSsid = prefs.getString("ssid", "");
  savedPassword = prefs.getString("pass", "");
  savedIsEnterprise = prefs.getBool("ent", false);
  savedEapIdentity = prefs.getString("eapId", "");
  savedEapUsername = prefs.getString("eapUser", "");
  prefs.end();
  return savedSsid.length() > 0;
}

// For WPA2-Enterprise, use the outer identity (defaulting to the username), the
// MSCHAPv2 username, and its password. WPA2-Personal needs only the network password.
void saveWifiCredentials(const String &ssid, const String &pass, bool enterprise,
                          const String &identity, const String &username) {
  prefs.begin("wifi", false);
  prefs.putString("ssid", ssid);
  prefs.putString("pass", pass);
  prefs.putBool("ent", enterprise);
  prefs.putString("eapId", identity);
  prefs.putString("eapUser", username);
  prefs.end();
  savedIsEnterprise = enterprise;
  savedEapIdentity = identity;
  savedEapUsername = username;
  Serial.printf("[NVS] Saved Wi-Fi settings for SSID=\"%s\"%s\n",
                ssid.c_str(), enterprise ? " (WPA2-Enterprise)" : "");
}

void clearWifiCredentials() {
  prefs.begin("wifi", false);
  prefs.clear();
  prefs.end();
  Serial.println("[NVS] Cleared saved Wi-Fi settings.");

  // Clear the portal password when resetting Wi-Fi so the setup page is accessible even
  // if the old password was forgotten.
  savePortalPassword("");
}

// ==================== NVS: PORTAL PASSWORD ====================
// HTTP Basic Auth uses the fixed username admin. Leave the password empty to allow
// access without authentication, as on older firmware.

const char *PORTAL_AUTH_USER = "admin";
String portalPassword = ""; // An empty password disables authentication.
bool portalSetupArmed = false;
uint32_t portalSetupUntil = 0;

bool portalSetupOpen() {
  return portalSetupArmed && int32_t(portalSetupUntil - millis()) > 0;
}

bool sameOriginPortalRequest() {
  return configServer.header("Origin").equalsIgnoreCase("http://" + configServer.hostHeader());
}

void loadPortalPassword() {
  prefs.begin("portal", true); // read-only
  portalPassword = prefs.getString("pass", "");
  prefs.end();
}

bool savePortalPassword(const String &pass) {
  if (portalPassword.isEmpty() && !pass.isEmpty() && !portalSetupOpen()) return false;
  portalPassword = pass;
  portalSetupArmed = false;
  prefs.begin("portal", false);
  prefs.putString("pass", pass);
  prefs.end();
  Serial.println(pass.length() > 0 ? "[NVS] Portal password set."
                                    : "[NVS] Portal password removed.");
  return true;
}

// Call first in each protected HTTP handler. On authentication failure, this sends HTTP
// 401 with WWW-Authenticate. Return immediately when it returns false.
bool requirePortalAuth() {
  if (portalPassword.length() == 0) return true;
  if (configServer.authenticate(PORTAL_AUTH_USER, portalPassword.c_str())) return true;
  configServer.requestAuthentication();
  return false;
}

// The OTA upload is streamed into the inactive app slot. Commit only after the
// request body is complete and the image has passed the ESP32 update checks.
size_t otaImageSize = 0;
bool otaUploadComplete = false;
bool otaRestartPending = false;
uint32_t otaRestartAt = 0;
const char *otaUploadError = "No firmware file was received.";
constexpr size_t OTA_APP_DESCRIPTOR_OFFSET =
    sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t);
constexpr size_t OTA_MIN_HEADER = OTA_APP_DESCRIPTOR_OFFSET + sizeof(uint32_t);

int otaRequestError() {
  if (WiFi.status() != WL_CONNECTED || portalPassword.isEmpty()) return 403;
  if (!configServer.authenticate(PORTAL_AUTH_USER, portalPassword.c_str())) return 401;
  if (configServer.header("X-ESP32-OTA") != "1" ||
      configServer.header("Content-Type") != "application/octet-stream") return 415;
  return 0;
}

void handleOtaBody() {
  // WebServer also calls its upload callback for multipart. This route accepts
  // only a raw application image, and raw() is valid only for a raw upload.
  if (configServer.header("Content-Type") != "application/octet-stream") return;
  HTTPRaw &body = configServer.raw();
  if (body.status == RAW_START) {
    if (Update.isRunning()) Update.abort();
    otaUploadComplete = false;
    otaImageSize = 0;
    otaUploadError = "No firmware file was received.";
    if (otaRequestError() || otaRestartPending) return;
    const esp_partition_t *target = esp_ota_get_next_update_partition(nullptr);
    if (!target) {
      otaUploadError = "The flash layout has no second OTA app slot.";
      return;
    }
    const String length = configServer.header("Content-Length");
    char *end = nullptr;
    const unsigned long bytes = strtoul(length.c_str(), &end, 10);
    if (length.isEmpty() || *end || bytes < OTA_MIN_HEADER || bytes > target->size) {
      otaUploadError = "The firmware image size is invalid for this OTA slot.";
      return;
    }
    otaImageSize = bytes;
    otaUploadError = nullptr;
  } else if (body.status == RAW_WRITE && otaImageSize && !otaUploadError) {
    if (!Update.isRunning()) {
      uint32_t appMagic = 0;
      if (body.currentSize >= OTA_MIN_HEADER) {
        memcpy(&appMagic, body.buf + OTA_APP_DESCRIPTOR_OFFSET, sizeof(appMagic));
      }
      if (body.buf[0] != ESP_IMAGE_HEADER_MAGIC || appMagic != ESP_APP_DESC_MAGIC_WORD) {
        otaUploadError = "Select the application .ino.bin from Arduino IDE.";
        return;
      }
      if (!Update.begin(otaImageSize, U_FLASH)) {
        otaUploadError = "Could not open the inactive OTA app slot.";
        return;
      }
    }
    if (body.totalSize > otaImageSize || Update.write(body.buf, body.currentSize) != body.currentSize) {
      otaUploadError = "The firmware upload could not be written.";
      Update.abort();
    }
  } else if (body.status == RAW_END && !otaUploadError) {
    otaUploadComplete = body.totalSize == otaImageSize && Update.isRunning();
  } else if (body.status == RAW_ABORTED) {
    if (Update.isRunning()) Update.abort();
    otaUploadComplete = false;
    otaUploadError = "The firmware transfer was interrupted.";
  }
}

void handleOtaComplete() {
  const int error = otaRequestError();
  if (error == 401) {
    configServer.requestAuthentication();
    return;
  }
  if (error == 403) {
    configServer.send(403, "text/plain", "Set a portal password and connect the ESP32 to your Wi-Fi to use OTA.");
    return;
  }
  if (error) {
    configServer.send(error, "text/plain", "Send an application .bin through the firmware update form.");
    return;
  }
  if (!otaUploadComplete || otaUploadError) {
    if (Update.isRunning()) Update.abort();
    configServer.send(400, "text/plain", otaUploadError ? otaUploadError : "The firmware upload is incomplete.");
    return;
  }
  otaUploadComplete = false;
  if (!Update.end()) {
    Serial.printf("[OTA] Image rejected: %s\n", Update.errorString());
    configServer.send(400, "text/plain", "The ESP32 rejected the firmware image.");
    return;
  }
  Serial.printf("[OTA] App image accepted (%u bytes). Restarting.\n", (unsigned)otaImageSize);
  configServer.send(200, "text/plain", "Firmware verified. The ESP32 is restarting.");
  otaRestartAt = millis() + 1200;
  otaRestartPending = true;
}

// ==================== RESET BUTTON ====================

void setupResetButton() {
  pinMode(RESET_BUTTON_PIN, INPUT_PULLUP);
}

// Poll from normal and blocking loops. Holding for RESET_HOLD_MS clears the settings
// and restarts the board. Blink red while held.
void checkResetButton() {
  bool down = (digitalRead(RESET_BUTTON_PIN) == LOW);

  if (down) {
    if (!resetButtonWasDown) {
      resetButtonWasDown = true;
      resetButtonPressStart = millis();
      resetButtonLastReport = resetButtonPressStart; // Measure elapsed time from when the button was pressed.
      resetHeldOverrideLed = true;
      Serial.printf("[RESET] Hold the button for %lu seconds to reset Wi-Fi settings.\n",
                    (unsigned long)RESET_HOLD_MS / 1000);
    } else {
      uint32_t held = millis() - resetButtonPressStart;
      if (millis() - resetButtonLastReport > 5000) {
        resetButtonLastReport = millis();
        Serial.printf("[RESET] Held for %lu of %lu seconds.\n",
                      (unsigned long)held / 1000, (unsigned long)RESET_HOLD_MS / 1000);
      }
      if (held >= RESET_HOLD_MS) {
        Serial.printf("[RESET] Held for %lu seconds. Resetting Wi-Fi settings and restarting.\n",
                      (unsigned long)RESET_HOLD_MS / 1000);
        clearWifiCredentials();
        delay(200);
        ESP.restart();
      }
    }
  } else {
    if (resetButtonWasDown) {
      Serial.println("[RESET] Button released. Reset canceled.");
      const uint32_t held = millis() - resetButtonPressStart;
      if (portalPassword.isEmpty() && held >= 75 && held <= 2000) {
        portalSetupArmed = true;
        portalSetupUntil = millis() + 120000;
        Serial.println("[Portal] Initial password setup is open for two minutes.");
      }
    }
    resetButtonWasDown = false;
    resetHeldOverrideLed = false;
  }

  updateLed();
}

// ==================== WI-FI SETUP PORTAL ====================

// Build the Wi-Fi setup page shown in access point mode.
String buildWifiSetupHtml() {
  const String title = "WiFi Setup";
  const String heading = "WiFi setup for the print server";
  const String scanBtn = "Scan networks";
  const String scanning = "Scanning...";
  const String chooseNet = "Choose a network";
  const String chooseHint = "Press \u201cScan networks\u201d to see what's available.";
  const String manualLabel = "Or enter manually (SSID)";
  const String manualHint = "Fill in if the network is hidden or wasn't found by the scan.";
  const String netTypeLabel = "Network type";
  const String personalOpt = "Regular (password or open)";
  const String enterpriseOpt = "WPA2-Enterprise (802.1X)";
  const String passLabel = "Network password";
  const String passHint = "Leave blank to keep the currently saved password. For an open network with no "
                          "password, check the box below.";
  const String openLabel = "This is an open network (no password)";
  const String saveBtn = "Save and connect";
  const String macLabel = "MAC address";
  const String identityLabel = "Identity";
  const String identityHint = "Usually matches your username. Format depends on your organization (e.g. "
                              "user@domain or DOMAIN\\user). Blank = keep the current value.";
  const String usernameLabel = "Username";
  const String entPassLabel = "Password";
  const String entPassHint = "Blank = keep the currently saved password. PEAP/MSCHAPv2 without a CA "
                             "certificate is supported; if the network requires EAP-TLS or server "
                             "certificate validation, this won't work.";
  const String portalPassLabel = "Portal password (optional)";
  const String portalPassHint2 = "Protects this web interface with a login prompt (login: admin). Leave "
                                 "blank to leave the portal unprotected — you can always set this later "
                                 "from the dashboard.";

  String html;
  html += "<!DOCTYPE html><html lang=\"en\"><head><meta charset=\"utf-8\">"
          "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">"
          "<title>" + title + "</title><style>"
          "*{margin:0;padding:0;box-sizing:border-box}"
          "body{font-family:-apple-system,BlinkMacSystemFont,\"Segoe UI\",sans-serif;"
          "background:#0f172a;color:#e2e8f0;min-height:100vh}"
          ".wrap{max-width:460px;margin:0 auto;padding:20px}"
          ".topbar{display:flex;justify-content:space-between;align-items:flex-start;gap:10px;margin-bottom:18px}"
          "h1{font-size:1.15rem;font-weight:600;line-height:1.4}"
          ".card{background:#1e293b;border:1px solid #334155;border-radius:12px;padding:20px;margin-bottom:14px}"
          "label{display:block;margin-top:14px;font-size:.85rem;color:#94a3b8}"
          "input[type=text],input[type=password]{width:100%;padding:10px;font-size:1rem;box-sizing:border-box;"
          "margin-top:6px;background:#0f172a;border:1px solid #475569;border-radius:8px;color:#e2e8f0}"
          "input:focus{outline:none;border-color:#3b82f6}"
          ".hint{font-size:.78rem;color:#64748b;margin-top:6px}"
          "button{margin-top:20px;width:100%;padding:12px;font-size:1rem;font-weight:600;"
          "background:#3b82f6;color:#fff;border:none;border-radius:8px;cursor:pointer}"
          "button:hover{background:#2563eb}"
          "button:disabled{opacity:.6;cursor:default}"
          ".mac-row{display:flex;justify-content:space-between;font-size:.82rem;color:#94a3b8;margin-bottom:10px}"
          ".mac-row b{color:#e2e8f0}"
          ".chk-row{display:flex;align-items:center;gap:8px;margin-top:16px}"
          ".chk-row input[type=checkbox]{width:auto;margin:0}"
          ".chk-row label{margin:0;font-size:.85rem;color:#94a3b8}"
          ".radio-row{margin-top:8px;display:flex;align-items:center;gap:8px}"
          ".radio-row input[type=radio]{width:auto;margin:0}"
          ".radio-row label{margin:0;font-size:.9rem;color:#e2e8f0}"
          "#netList{margin-top:10px}"
          ".net-row{display:flex;justify-content:space-between;align-items:center;padding:8px 0;"
          "border-bottom:1px solid #293548;cursor:pointer;font-size:.9rem}"
          ".net-row:last-child{border-bottom:none}"
          ".net-rssi{color:#64748b;font-size:.78rem;white-space:nowrap;margin-left:10px}"
          "#entFields{display:none}"
          "</style></head><body><div class=\"wrap\">"
          "<div class=\"topbar\"><h1>&#x1F5A8; " + heading + "</h1>"
          "</div>"

          "<div class=\"mac-row\"><span>" + macLabel + "</span><b>" + WiFi.softAPmacAddress() + "</b></div>"

          "<form action=\"/save\" method=\"POST\">"

          "<div class=\"card\">"
          "<button type=\"button\" onclick=\"scanNets(this)\">" + scanBtn + "</button>"
          "<div style=\"margin-top:16px\">"
          "<label style=\"margin-top:0\">" + chooseNet + "</label>"
          "<div class=\"hint\" id=\"scanHint\">" + chooseHint + "</div>"
          "<div id=\"netList\"></div>"
          "</div>"
          "<label>" + manualLabel + "</label>"
          "<input type=\"text\" name=\"ssid\" id=\"ssidField\">"
          "<div class=\"hint\">" + manualHint + "</div>"
          "</div>"

          "<div class=\"card\">"
          "<label style=\"margin-top:0\">" + netTypeLabel + "</label>"
          "<div class=\"radio-row\">"
          "<input type=\"radio\" id=\"typePersonal\" name=\"nettype\" value=\"personal\" checked "
          "onchange=\"toggleNetType()\">"
          "<label for=\"typePersonal\">" + personalOpt + "</label>"
          "</div>"
          "<div class=\"radio-row\">"
          "<input type=\"radio\" id=\"typeEnterprise\" name=\"nettype\" value=\"enterprise\" "
          "onchange=\"toggleNetType()\">"
          "<label for=\"typeEnterprise\">" + enterpriseOpt + "</label>"
          "</div>"

          "<div id=\"personalFields\">"
          "<label>" + passLabel + "</label>"
          "<input type=\"password\" name=\"pass\" id=\"passFld\">"
          "<div class=\"hint\">" + passHint + "</div>"
          "<div class=\"chk-row\">"
          "<input type=\"checkbox\" id=\"openChk\" name=\"open\" value=\"1\" "
          "onchange=\"document.getElementById('passFld').disabled=this.checked;\">"
          "<label for=\"openChk\">" + openLabel + "</label>"
          "</div>"
          "</div>"

          "<div id=\"entFields\">"
          "<input type=\"hidden\" id=\"entHidden\" name=\"enterprise\" value=\"\">"
          "<label>" + identityLabel + "</label>"
          "<input type=\"text\" name=\"identity\">"
          "<div class=\"hint\">" + identityHint + "</div>"
          "<label>" + usernameLabel + "</label>"
          "<input type=\"text\" name=\"eapuser\">"
          "<label>" + entPassLabel + "</label>"
          "<input type=\"password\" name=\"eappass\">"
          "<div class=\"hint\">" + entPassHint + "</div>"
          "</div>"
          "</div>"

          "<div class=\"card\">"
          "<label style=\"margin-top:0\">" + portalPassLabel + "</label>"
          "<input type=\"password\" name=\"portalpass\">"
          "<div class=\"hint\">" + portalPassHint2 + "</div>"
          "</div>"

          "<div class=\"card\">"
          "<button type=\"submit\">" + saveBtn + "</button>"
          "</div>"
          "</form>"

          "<script>"
          "function toggleNetType(){"
          "var ent = document.getElementById('typeEnterprise').checked;"
          "document.getElementById('entFields').style.display = ent ? 'block' : 'none';"
          "document.getElementById('personalFields').style.display = ent ? 'none' : 'block';"
          "document.getElementById('entHidden').value = ent ? '1' : '';"
          "}"
          "function pickNet(ssid){"
          "document.getElementById('ssidField').value = ssid;"
          "}"
          "function scanNets(btn){"
          "btn.disabled = true; var oldTxt = btn.textContent; btn.textContent = " + jsStrLit(scanning) + ";"
          "fetch('/api/wifi-scan').then(function(r){return r.json()}).then(function(nets){"
          "nets.sort(function(a,b){return b.rssi-a.rssi});"
          "var box = document.getElementById('netList');"
          "box.innerHTML = '';"
          "nets.forEach(function(n){"
          "var row = document.createElement('div');"
          "row.className = 'net-row';"
          "row.onclick = function(){ pickNet(n.ssid); };"
          "var left = document.createElement('span');"
          "left.textContent = n.ssid + (n.secure ? ' \\uD83D\\uDD12' : '');"
          "var right = document.createElement('span');"
          "right.className = 'net-rssi';"
          "right.textContent = n.rssi + ' dBm';"
          "row.appendChild(left); row.appendChild(right);"
          "box.appendChild(row);"
          "});"
          "document.getElementById('scanHint').style.display = 'none';"
          "btn.disabled = false; btn.textContent = oldTxt;"
          "}).catch(function(){ btn.disabled = false; btn.textContent = oldTxt; });"
          "}"
          "</script>"
          "</div></body></html>";
  return html;
}

// Escape translated text before inserting it into an inline JavaScript string.
String jsStrLit(const String &s) {
  String out = "'";
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '\'' || c == '\\') out += '\\';
    out += c;
  }
  out += "'";
  return out;
}

// The dashboard is available after Wi-Fi connects. Its script polls JSON for live data.
// Escape quotes, line breaks, and backslashes so raw PJL replies cannot break JSON
// parsing.
String jsonEscape(const String &s) {
  String out;
  out.reserve(s.length() + 8);
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '"' || c == '\\') { out += '\\'; out += c; }
    else if (c == '\n') out += "\\n";
    else if (c == '\r') out += "\\r";
    else if (c == '\t') out += "\\t";
    else if ((uint8_t)c < 0x20) { /* Skip other control characters. */ }
    else out += c;
  }
  return out;
}

void handleApiStatus() {
  if (!requirePortalAuth()) return;
  String printerState;
  if (!printerReady) printerState = "disconnected";
  else if (printerHasIssue) printerState = "issue";
  else if (printerIsBusyPrinting) printerState = "printing";
  else printerState = "ready";

  String j = "{";
  j += "\"printer\":{";
  j += "\"state\":\"" + printerState + "\",";
  j += "\"manufacturer\":\"" + jsonEscape(printerManufacturer) + "\",";
  j += "\"product\":\"" + jsonEscape(printerProduct) + "\",";
  j += "\"serial\":\"" + jsonEscape(printerSerial) + "\",";
  j += "\"pjlRaw\":\"" + jsonEscape(lastPrinterStatusRaw) + "\"";
  j += "},";
  j += "\"usb\":{";
  j += "\"attached\":" + String(printerReady ? "true" : "false") + ",";
  j += "\"address\":" + String((int)printerAddress) + ",";
  j += "\"scanSupported\":" + String(pantumScannerDetected && printerReady ? "true" : "false") + ",";
  j += "\"epOut\":\"0x" + String(usb.vendorOutEndpoint(printerAddress), HEX) + "\",";
  j += "\"epIn\":\"0x" + String(usb.vendorInEndpoint(printerAddress), HEX) + "\",";
  j += "\"mps\":" + String(usb.vendorOutPacketSize(printerAddress));
  // Report the descriptors seen by this host at its negotiated USB speed.
  EspUsbHostInterfaceInfo interfaces[ESP_USB_HOST_MAX_INTERFACES];
  EspUsbHostEndpointInfo endpoints[ESP_USB_HOST_MAX_ENDPOINTS];
  const uint8_t address = printerAddress;
  const size_t interfaceCount = printerReady ? usb.getInterfaces(address, interfaces, ESP_USB_HOST_MAX_INTERFACES) : 0;
  const size_t endpointCount = printerReady ? usb.getEndpoints(address, endpoints, ESP_USB_HOST_MAX_ENDPOINTS) : 0;
  j += ",\"interfaces\":[";
  for (size_t i = 0; i < interfaceCount; ++i) {
    if (i != 0) j += ",";
    const auto &interfaceInfo = interfaces[i];
    j += "{\"number\":" + String(interfaceInfo.number);
    j += ",\"alternate\":" + String(interfaceInfo.alternate);
    j += ",\"class\":\"0x" + String(interfaceInfo.interfaceClass, HEX) + "\"}";
  }
  j += "],\"endpoints\":[";
  for (size_t i = 0; i < endpointCount; ++i) {
    if (i != 0) j += ",";
    const auto &endpoint = endpoints[i];
    j += "{\"interface\":" + String(endpoint.interfaceNumber);
    j += ",\"address\":\"0x" + String(endpoint.address, HEX) + "\"";
    j += ",\"attributes\":" + String(endpoint.attributes);
    j += ",\"maxPacketSize\":" + String(endpoint.maxPacketSize) + "}";
  }
  j += "]";
  j += "},";
  j += "\"wifi\":{";
  j += "\"ssid\":\"" + jsonEscape(savedSsid) + "\",";
  j += "\"ip\":\"" + WiFi.localIP().toString() + "\",";
  j += "\"mac\":\"" + WiFi.macAddress() + "\",";
  j += "\"rssi\":" + String(WiFi.RSSI());
  j += "},";
  j += "\"system\":{";
  j += "\"uptime\":" + String(millis() / 1000) + ",";
  j += "\"freeHeap\":" + String(ESP.getFreeHeap()) + ",";
  const esp_partition_t *runningApp = esp_ota_get_running_partition();
  const esp_partition_t *otaTarget = esp_ota_get_next_update_partition(nullptr);
  j += "\"appSlot\":\"" + String(runningApp ? runningApp->label : "") + "\",";
  j += "\"otaMaxBytes\":" + String(otaTarget ? otaTarget->size : 0) + ",";
  j += "\"portalSetupOpen\":" + String(portalSetupOpen() ? "true" : "false") + ",";
  j += "\"otaEnabled\":" + String(otaTarget && !portalPassword.isEmpty() ? "true" : "false");
  j += "}";
  j += "}";

  configServer.send(200, "application/json; charset=utf-8", j);
}

// Render static dashboard markup and refresh /api/status every two seconds. USB polling
// and the physical status LED run independently.
String buildDashboardHtml() {
  String html = DASHBOARD_HTML;

  html.replace("__IPP_HIDDEN__", ENABLE_MOBILE_IPP ? "" : "hidden");
  return html;
}

void handleConfigRoot() {
  if (!requirePortalAuth()) return;
  if (WiFi.status() == WL_CONNECTED) {
    configServer.send(200, "text/html; charset=utf-8", buildDashboardHtml());
    return;
  }
  configServer.send(200, "text/html; charset=utf-8", buildWifiSetupHtml());
}

bool printerCanAcceptJob();

void handlePantumScan() {
  if (!requirePortalAuth()) return;
  if (configServer.header("X-ESP32-Scan") != "1") {
    configServer.send(400, "text/plain", "Use the dashboard Scan button.");
    return;
  }
  if (!pantumScannerDetected || !printerCanAcceptJob()) {
    configServer.send(409, "text/plain", "The Pantum scanner is unavailable or the printer is busy.");
    return;
  }
  PantumScanPdf pdf(configServer);
  if (!pdf.prepare()) {
    configServer.send(503, "text/plain", "The PDF could not be prepared.");
    return;
  }
  uint8_t *row = static_cast<uint8_t *>(malloc(PantumUsbScan::UsbRowBytes));
  if (!row) {
    configServer.send(503, "text/plain", "The scan buffer could not be allocated.");
    return;
  }
  const bool opened = pantumScan.open(printerAddress);
  if (!opened || !pantumScan.start()) {
    const bool finished = pantumScan.finish();
    const bool disconnected = pantumScan.disconnected() || !printerReady;
    const bool released = pantumScan.close();
    free(row);
    if (disconnected) {
      configServer.send(503, "text/plain", "The Pantum disconnected from USB while starting the scan.");
    } else {
      String message = String("Scan stopped while ") +
          (opened ? pantumScan.stage() : "opening the USB scanner") + ".";
      if (opened && pantumScan.notices()) {
        message += " Pantum sent " + String(pantumScan.notices()) + " status messages (ASP 4).";
      }
      if (!finished || !released) message += " The scanner session did not close cleanly.";
      message += " Check the printer display before retrying.";
      configServer.send(502, "text/plain", message);
    }
    return;
  }
  configServer.sendHeader("Content-Disposition", "attachment; filename=pantum-scan.pdf");
  configServer.sendHeader("Cache-Control", "no-store");
  configServer.chunkResponseBegin("application/pdf");
  configServer.chunkWrite(pdf.prefix.c_str(), pdf.prefix.length());
  const bool imageSent = pantumScan.stream(row, PantumScanPdf::writeRow, &pdf);
  const bool finished = pantumScan.finish();
  const bool scanComplete = imageSent && finished;
  if (!scanComplete) pantumScan.close();
  const bool sent = scanComplete && pdf.finish();
  free(row);
  if (!sent) configServer.client().stop();
  configServer.chunkResponseEnd();
  Serial.printf("[Scan] Result: PDF=%s, PDF image stream=%lu bytes, scanner close=%s\n",
                sent ? "done" : "incomplete", (unsigned long)pdf.compressedBytes,
                finished ? "done" : "failed");
}

// Scan Wi-Fi only when the user requests it on the setup page. This synchronous call
// can block for a few seconds.
void handleWifiScanApi() {
  if (!requirePortalAuth()) return;
  int n = WiFi.scanNetworks();
  String j = "[";
  for (int i = 0; i < n; i++) {
    if (i > 0) j += ",";
    j += "{\"ssid\":\"" + jsonEscape(WiFi.SSID(i)) + "\",";
    j += "\"rssi\":" + String(WiFi.RSSI(i)) + ",";
    j += "\"secure\":" + String(WiFi.encryptionType(i) != WIFI_AUTH_OPEN ? "true" : "false") + "}";
  }
  j += "]";
  WiFi.scanDelete();
  configServer.send(200, "application/json; charset=utf-8", j);
}

void handleConfigSave() {
  if (!requirePortalAuth()) return;
  String ssid = configServer.arg("ssid");
  String pass = configServer.arg("pass");
  // The enterprise field is a hidden input managed by JavaScript. It is always
  // submitted, so use its value to distinguish WPA2-Personal and WPA2-Enterprise.
  bool enterprise = (configServer.arg("enterprise") == "1");
  String identity = configServer.arg("identity");
  String eapUser = configServer.arg("eapuser");
  String eapPass = configServer.arg("eappass");
  // The open-network checkbox is only submitted when checked, so hasArg() works here.
  bool openNetwork = configServer.hasArg("open");
  String portalPass = configServer.arg("portalpass");

  if (ssid.length() == 0) {
    configServer.send(400, "text/plain; charset=utf-8", "SSID cannot be empty");
    return;
  }

  // Set the optional portal password if entered during setup. An empty field keeps the
  // existing setting.
  if (portalPass.length() > 0) {
    if (!sameOriginPortalRequest()) {
      configServer.send(403, "text/plain", "Save the password from the ESP32 setup page.");
      return;
    }
    if (!savePortalPassword(portalPass)) {
      configServer.send(403, "text/plain", "Tap BOOT on the ESP32 before setting the first portal password.");
      return;
    }
  }

  // Empty credential fields preserve saved values. To explicitly clear the Wi-Fi
  // password, select the open-network checkbox.
  if (enterprise) {
    String finalIdentity = identity.length() > 0 ? identity : savedEapIdentity;
    String finalUser = eapUser.length() > 0 ? eapUser : savedEapUsername;
    String finalPass = eapPass.length() > 0 ? eapPass : savedPassword;

    if (finalUser.length() == 0) {
      configServer.send(400, "text/plain; charset=utf-8",
        "Username is required for a WPA2-Enterprise network");
      return;
    }
    saveWifiCredentials(ssid, finalPass, true, finalIdentity, finalUser);
  } else {
    String finalPass = openNetwork ? "" : (pass.length() > 0 ? pass : savedPassword);
    saveWifiCredentials(ssid, finalPass, false, "", "");
  }

  const String msg = "<h3>Saved. Rebooting...</h3><p>If the network is available, "
                    "the board will connect to it. The access point will shut down.</p>";

  configServer.send(200, "text/html; charset=utf-8",
    "<!DOCTYPE html><html lang=\"en\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">"
    "<style>body{font-family:-apple-system,BlinkMacSystemFont,\"Segoe UI\",sans-serif;"
    "background:#0f172a;color:#e2e8f0;min-height:100vh;display:flex;align-items:center;"
    "justify-content:center;text-align:center;padding:20px}"
    "div{max-width:360px}h3{margin-bottom:10px}p{color:#94a3b8;font-size:.9rem}</style>"
    "</head><body><div>" + msg + "</div></body></html>");

  delay(1000);
  ESP.restart();
}

// Reset saved Wi-Fi settings from the dashboard.
void handleResetWifiRequest() {
  if (!requirePortalAuth()) return;
  const String msg = "<h3>WiFi settings reset. Rebooting...</h3>";
  configServer.send(200, "text/html; charset=utf-8",
    "<!DOCTYPE html><html lang=\"en\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">"
    "<style>body{font-family:-apple-system,BlinkMacSystemFont,\"Segoe UI\",sans-serif;"
    "background:#0f172a;color:#e2e8f0;min-height:100vh;display:flex;align-items:center;"
    "justify-content:center;text-align:center;padding:20px}</style>"
    "</head><body>" + msg + "</body></html>");
  delay(500);
  clearWifiCredentials();
  delay(500);
  ESP.restart();
}

void handleConfigNotFound() {
  handleConfigRoot();
}

// Changing or clearing an existing portal password requires authentication with that
// password. Setting the first one is allowed without authentication.
void handlePortalPasswordSave() {
  if (!requirePortalAuth()) return;
  if (!sameOriginPortalRequest()) {
    configServer.send(403, "text/plain", "Save the password from the ESP32 dashboard.");
    return;
  }
  String newPass = configServer.arg("portalpass");
  if (!savePortalPassword(newPass)) {
    configServer.send(403, "text/plain", "Tap BOOT on the ESP32 before setting the first portal password.");
    return;
  }
  configServer.sendHeader("Location", "/");
  configServer.send(303);
}

// Start the portal and register its routes once, whether the board joins a Wi-Fi
// network or starts its setup access point.
void ensurePortalRunning() {
  if (portalStarted) return;

  configServer.on("/", HTTP_GET, handleConfigRoot);
  configServer.on("/save", HTTP_POST, handleConfigSave);
  configServer.on("/reset-wifi", HTTP_POST, handleResetWifiRequest);
  configServer.on("/set-portal-pass", HTTP_POST, handlePortalPasswordSave);
  configServer.on("/api/wifi-scan", HTTP_GET, handleWifiScanApi);
  configServer.on("/api/status", HTTP_GET, handleApiStatus);
  const char *requestHeaders[] = {"X-ESP32-Scan", "X-ESP32-OTA", "Content-Type", "Content-Length", "Origin"};
  configServer.collectHeaders(requestHeaders, sizeof(requestHeaders) / sizeof(requestHeaders[0]));
  configServer.on("/api/scan", HTTP_POST, handlePantumScan);
  configServer.on("/api/firmware", HTTP_POST, handleOtaComplete, handleOtaBody);
  configServer.on(UPNP_DESCRIPTION_PATH, HTTP_GET, handleUpnpDescription);
  configServer.onNotFound(handleConfigNotFound);
  configServer.begin();

  portalStarted = true;
  Serial.println("[Portal] Web portal ready.");
}

// Run the setup access point until the user saves Wi-Fi settings and the board
// restarts.
void startConfigPortal() {
  Serial.println("========================================");
  Serial.println("[AP] Starting the Wi-Fi setup access point.");
  Serial.printf("[AP] SSID: %s\n", AP_SSID);

  WiFi.mode(WIFI_AP);
  WiFi.softAPConfig(AP_IP, AP_IP, IPAddress(255, 255, 255, 0));
  WiFi.softAP(AP_SSID, AP_PASSWORD);
  if (ENABLE_MOBILE_IPP) mobileIpp.begin();
  MDNS.end();
  if (MDNS.begin(MDNS_HOSTNAME)) {
    PrinterDiscovery::advertise(RAW_PORT);
    if (ENABLE_MOBILE_IPP) mobileIpp.advertise(MDNS_HOSTNAME);
  }
  PrinterDiscovery::begin(RAW_PORT);

  Serial.printf("[AP] Wi-Fi MAC address: %s\n", WiFi.softAPmacAddress().c_str());
  Serial.printf("[AP] Join \"%s\" and open http://%s in your browser.\n",
                AP_SSID, AP_IP.toString().c_str());

  ensurePortalRunning();

  setLedState(LED_STATE_AP_CONFIG);

  while (true) {
    pantumScan.poll();
    configServer.handleClient();
    PrinterDiscovery::poll(usb, PRINTER_INTERFACE_NUMBER);
    checkResetButton(); // Update the reset button and its LED state on every iteration.
    checkPrinterStatusPeriodic(); // Poll printer status even in access point mode when enabled.
    if (ENABLE_MOBILE_IPP) mobileIpp.poll();
    servePrintClients();          // Printing also works through the setup access point at 192.168.4.1.
#if ENABLE_OLED_DISPLAY
    updateOledIp(WiFi.softAPIP().toString());
#endif
    delay(2);
  }
}

// ==================== UPNP DEVICE UUID ====================

String loadOrCreateDeviceUuid() {
  prefs.begin("device", false);
  String uuid = prefs.getString("uuid", "");
  if (uuid.length() == 0) {
    // Derive a stable identifier from the chip MAC address for the UPnP UDN.
    uint64_t mac = ESP.getEfuseMac();
    char buf[40];
    snprintf(buf, sizeof(buf), "%08x-%04x-%04x-%04x-%012llx",
             (uint32_t)(mac >> 32), (uint16_t)(mac >> 16), (uint16_t)(mac),
             (uint16_t)(mac >> 8), (unsigned long long)mac);
    uuid = String(buf);
    prefs.putString("uuid", uuid);
    Serial.printf("[UPnP] Generated a new device UUID: %s\n", uuid.c_str());
  }
  prefs.end();
  return uuid;
}

// ==================== UPNP DEVICE DESCRIPTION ====================
//
// The XML description's presentationURL points Windows Explorer to the portal at /.
String buildUpnpDescriptionXml() {
  String ip = WiFi.localIP().toString();
  return
    "<?xml version=\"1.0\"?>"
    "<root xmlns=\"urn:schemas-upnp-org:device-1-0\">"
    "<specVersion><major>1</major><minor>0</minor></specVersion>"
    "<URLBase>http://" + ip + "/</URLBase>"
    "<device>"
    "<deviceType>urn:schemas-upnp-org:device:Basic:1</deviceType>"
    "<friendlyName>ESP32 Print Server</friendlyName>"
    "<manufacturer>ESP32 DIY</manufacturer>"
    "<manufacturerURL>http://" + ip + "/</manufacturerURL>"
    "<modelDescription>WiFi -&gt; USB print bridge</modelDescription>"
    "<modelName>ESP32 Print Server</modelName>"
    "<modelNumber>1</modelNumber>"
    "<UDN>uuid:" + deviceUuid + "</UDN>"
    "<presentationURL>/</presentationURL>"
    "</device>"
    "</root>";
}

void handleUpnpDescription() {
  configServer.send(200, "text/xml", buildUpnpDescriptionXml());
}

// ==================== SSDP ADVERTISEMENTS AND SEARCH ====================

void sendSsdpNotifyAlive() {
  if (WiFi.status() != WL_CONNECTED) return;

  String location = "http://" + WiFi.localIP().toString() + String(UPNP_DESCRIPTION_PATH);
  String uuidUsn = "uuid:" + deviceUuid;

  // Announce both upnp:rootdevice, which Windows Explorer uses, and the standalone UDN.
  const char *ntList[2]    = {"upnp:rootdevice", uuidUsn.c_str()};
  String usnList[2] = {uuidUsn + "::upnp:rootdevice", uuidUsn};

  for (int i = 0; i < 2; i++) {
    String msg =
      "NOTIFY * HTTP/1.1\r\n"
      "HOST: 239.255.255.250:1900\r\n"
      "CACHE-CONTROL: max-age=1800\r\n"
      "LOCATION: " + location + "\r\n"
      "NT: " + String(ntList[i]) + "\r\n"
      "NTS: ssdp:alive\r\n"
      "SERVER: ESP32/1.0 UPnP/1.0 ESP32-Print-Server/1.0\r\n"
      "USN: " + usnList[i] + "\r\n"
      "\r\n";
    ssdpUdp.beginPacket(SSDP_MULTICAST_IP, SSDP_PORT);
    ssdpUdp.write((const uint8_t *)msg.c_str(), msg.length());
    ssdpUdp.endPacket();
  }

  Serial.println("[SSDP] Sent an ssdp:alive notification.");
}

void setupSsdp() {
  if (!ssdpUdp.beginMulticast(SSDP_MULTICAST_IP, SSDP_PORT)) {
    Serial.println("[SSDP] Could not start the multicast listener.");
  } else {
    Serial.printf("[SSDP] Listening on multicast %s:%u, UUID=%s\n",
                  SSDP_MULTICAST_IP.toString().c_str(), SSDP_PORT, deviceUuid.c_str());
  }
  sendSsdpNotifyAlive();
  lastSsdpAnnounceMs = millis();
}

// Poll for M-SEARCH without blocking. Repeat ssdp:alive before clients' cached
// announcements expire.
void loopSsdp() {
  if (WiFi.status() != WL_CONNECTED) return;

  if (millis() - lastSsdpAnnounceMs > SSDP_REANNOUNCE_INTERVAL_MS) {
    sendSsdpNotifyAlive();
    lastSsdpAnnounceMs = millis();
  }

  int packetSize = ssdpUdp.parsePacket();
  if (packetSize <= 0) return;

  IPAddress remoteIp = ssdpUdp.remoteIP();
  uint16_t remotePort = ssdpUdp.remotePort();

  int len = ssdpUdp.read(ssdpRecvBuf, sizeof(ssdpRecvBuf) - 1);
  if (len <= 0) return;
  ssdpRecvBuf[len] = '\0';

  if (strncmp(ssdpRecvBuf, "M-SEARCH", 8) != 0) return; // Ignore messages other than search requests.

  // Parse the ST (Search Target) header line by line.
  String st = "";
  char *stLine = strstr(ssdpRecvBuf, "ST:");
  if (!stLine) stLine = strstr(ssdpRecvBuf, "st:");
  if (stLine) {
    stLine += 3;
    while (*stLine == ' ') stLine++;
    char *lineEnd = strstr(stLine, "\r\n");
    st = lineEnd ? String(stLine).substring(0, lineEnd - stLine) : String(stLine);
    st.trim();
  }

  String myUuidSt = "uuid:" + deviceUuid;
  bool interested = st == "ssdp:all" || st == "upnp:rootdevice" ||
                    st.indexOf("device:Basic") >= 0 || st == myUuidSt;
  if (!interested) return;

  Serial.printf("[SSDP] Responding to M-SEARCH from %s:%u, ST=\"%s\"\n",
                remoteIp.toString().c_str(), remotePort, st.c_str());

  String location = "http://" + WiFi.localIP().toString() + String(UPNP_DESCRIPTION_PATH);
  String usn = (st == myUuidSt) ? myUuidSt : (myUuidSt + "::" + st);

  String response =
    "HTTP/1.1 200 OK\r\n"
    "CACHE-CONTROL: max-age=1800\r\n"
    "EXT:\r\n"
    "LOCATION: " + location + "\r\n"
    "SERVER: ESP32/1.0 UPnP/1.0 ESP32-Print-Server/1.0\r\n"
    "ST: " + st + "\r\n"
    "USN: " + usn + "\r\n"
    "\r\n";

  ssdpUdp.beginPacket(remoteIp, remotePort);
  ssdpUdp.write((const uint8_t *)response.c_str(), response.length());
  ssdpUdp.endPacket();
}


// ==================== USB CALLBACKS ====================

void onUsbDeviceConnected(const EspUsbHostDeviceInfo &device) {
  Serial.println("========================================");
  Serial.println("[USB] Detected a device:");
  espUsbHostPrint(device);

  if (!device.supported) {
    Serial.println("[USB] The library does not recognize this device class automatically.");
  }

  if (SCAN_ONLY_MODE) {
    Serial.println("[USB] SCAN_ONLY_MODE is enabled. USB interface details follow:");
    usb.printAllDeviceInfo(Serial);
    Serial.println("[USB] Find the interface with bInterfaceClass = 0x07 (Printer).");
    Serial.println("      Set PRINTER_INTERFACE_NUMBER to that interface number.");
    return;
  }

  bool ok = usb.vendorOpen(device.address, PRINTER_INTERFACE_NUMBER,
                            ESP_USB_HOST_VENDOR_READ_ON_DEMAND);

  if (ok) {
    printerAddress = device.address;
    pantumScannerDetected = device.vid == 0x232b && device.pid == 0x0e20;
    printerReady = true;
    if (device.vid == 0x232b && device.pid == 0x0e20) PrinterDiscovery::connected(device.address);
    printerHasIssue = false; // Reset the error state until the first PJL status poll.
    lastPrinterStatusRaw = "";
    lastLoggedPjlCode = -999; // Log the first PJL status poll after connection.

    // Use the original USB string descriptors printed during enumeration, which provide
    // the manufacturer's readable name without a PJL query.
    printerManufacturer = String(device.manufacturer);
    printerProduct = String(device.product);
    printerSerial = String(device.serial);

    // Enable automatic zero-length packets for transfers that end on a USB packet
    // boundary. A 4096-byte chunk is a multiple of the usual 64-byte packet size.
    usb.vendorSetAutoZlp(true);

    // Use the asynchronous USB write queue and a configurable slot timeout. The
    // one-second timeout of vendorWrite() can expire while a printer processes a large
    // job.
    if (!usb.vendorWriteQueueBegin(4, CHUNK_SIZE, device.address)) {
      Serial.println("[USB] Could not create the write queue. "
                      "Slow printer responses may interrupt printing.");
    }
    lastKnownWriteErrors = 0;
    pjlIdProbesLeft = 3; // Try @PJL INFO ID if the USB product string is empty.

    uint8_t inEp = usb.vendorInEndpoint(device.address);
    Serial.printf("[USB] Printer ready. address=%u interface=%u OUT EP=0x%02X (MPS=%u) "
                  "IN EP=0x%02X (MPS=%u)\n",
                  device.address, PRINTER_INTERFACE_NUMBER,
                  usb.vendorOutEndpoint(device.address),
                  usb.vendorOutPacketSize(device.address),
                  inEp, usb.vendorInPacketSize(device.address));
    if (inEp == 0) {
      Serial.println("[USB] No bulk IN endpoint. "
                      "Print data can be sent, but PJL status reads are unavailable.");
    }
  } else {
    Serial.println("[USB] Could not open the printer interface.");
    Serial.println("      Check PRINTER_INTERFACE_NUMBER using SCAN_ONLY_MODE.");
  }

  recomputeIdleLedState();
}

void onUsbDeviceDisconnected(const EspUsbHostDeviceInfo &device) {
  PrinterDiscovery::disconnected(device.address);
  Serial.println("[USB] Device disconnected.");
  if (device.address == printerAddress) {
    usb.vendorWriteQueueEnd(printerAddress);
    printerReady = false;
    printerAddress = 0;
    pantumScannerDetected = false;
    printerHasIssue = false;
    printerIsBusyPrinting = false;
    printerManufacturer = "";
    printerProduct = "";
    printerSerial = "";
    recomputeIdleLedState();
  }
}

bool sendToPrinter(const uint8_t *data, size_t len) {
  // Report failure when the printer is disconnected. RAW and LPR handlers can abort
  // instead of silently dropping data and reporting success.
  if (!printerReady) return false;
  if (len == 0) return true;

  // Queue each chunk exactly once in its own USB transfer buffer. A synchronous timeout
  // does not tell us how many bytes reached the printer, so replaying a chunk could
  // corrupt the job. The queue allows a configurable wait for a free slot.
  const uint32_t ACQUIRE_TIMEOUT_MS = 10000;

  size_t offset = 0;
  while (offset < len) {
    size_t capacity = 0;
    uint8_t *buf = usb.vendorWriteAcquire(&capacity, ACQUIRE_TIMEOUT_MS, printerAddress);
    if (!buf) {
      Serial.println("[USB] Timed out waiting for a write queue slot. Aborting the job.");
      return false;
    }

    size_t n = (len - offset) < capacity ? (len - offset) : capacity;
    memcpy(buf, data + offset, n);

    if (!usb.vendorWriteSubmit(buf, n, printerAddress)) {
      Serial.println("[USB] Could not queue a USB transfer. Aborting the job.");
      usb.vendorWriteRelease(buf, printerAddress);
      return false;
    }
    offset += n;

    // Transfers complete asynchronously. Compare the current USB error count with the
    // baseline to detect transfer failures.
    EspUsbHostVendorWriteStats stats = usb.vendorWriteStats(printerAddress);
    if (stats.errors > lastKnownWriteErrors) {
      Serial.printf("[USB] Bus error detected (errors=%u). Aborting the job.\n",
                    (unsigned)stats.errors);
      lastKnownWriteErrors = stats.errors;
      return false;
    }
  }
  return true;
}

// At the end of every job, wait for queued USB transfers and check the final error
// count before reporting success.
bool flushPrinterQueue(uint32_t timeoutMs) {
  if (!printerReady) return false;
  bool flushed = usb.vendorWriteFlush(timeoutMs, printerAddress);
  EspUsbHostVendorWriteStats stats = usb.vendorWriteStats(printerAddress);
  bool hadNewErrors = stats.errors > lastKnownWriteErrors;
  lastKnownWriteErrors = stats.errors;
  if (!flushed) {
    Serial.println("[USB] Timed out waiting for queued transfers at the end of the job.");
  }
  if (hadNewErrors) {
    Serial.printf("[USB] The write queue reported errors at the end of the job (errors=%u).\n",
                  (unsigned)stats.errors);
  }
  return flushed && !hadNewErrors;
}

// Accept a job when the printer is connected, idle, and has no known error.
bool printerCanAcceptJob() {
  return printerReady && !printerHasIssue && !printerIsBusyPrinting && !mobileIpp.busy();
}

// ==================== PJL PRINTER STATUS ====================
//
// Judge readiness from the numeric PJL status code. Both 0 and 10001 are ready states
// on tested HP printers. Other codes indicate a printer condition.
const uint32_t PRINTER_STATUS_INTERVAL_MS = 2000; // Poll about every two seconds.
uint32_t lastPrinterStatusCheckMs = 0;

// If the USB product string is missing, try @PJL INFO ID for the model. Return true
// when the reply supplies a name.
bool queryPrinterModelViaPjl() {
  if (!printerReady || printerProduct.length() > 0) return false;
  if (usb.vendorInEndpoint(printerAddress) == 0) return false;

  const char pjlQuery[] = "\x1b%-12345X@PJL INFO ID\r\n\x1b%-12345X";
  if (!usb.vendorWrite((const uint8_t *)pjlQuery, strlen(pjlQuery), printerAddress)) return false;

  uint8_t resp[256];
  size_t len = 0;
  // Allow time for slower printers such as the HP CP2025. An unread reply can otherwise
  // be mistaken for the next STATUS response.
  if (!usb.vendorReadSync(resp, sizeof(resp), &len, 3000, printerAddress) || len == 0) return false;

  // Extract the model name from the first quoted field in the INFO ID reply.
  String response((const char *)resp, len);
  int q1 = response.indexOf('"');
  if (q1 < 0) return false;
  int q2 = response.indexOf('"', q1 + 1);
  if (q2 <= q1) return false;
  String clean;
  for (int i = q1 + 1; i < q2; i++) {
    const char c = response[i];
    clean += (c >= 32 && c < 127) ? c : '?';
  }
  clean.trim();
  if (clean.length() == 0) return false;
  printerProduct = clean;
  return true;
}

bool queryPrinterStatus(String &statusOut) {
  if (!printerReady) return false;

  if (usb.vendorInEndpoint(printerAddress) == 0) {
    Serial.println("[PJL] Skipping the status query because the printer has no bulk IN endpoint.");
    return false;
  }

  const char pjlQuery[] = "\x1b%-12345X@PJL INFO STATUS\r\n\x1b%-12345X";
  bool wrote = usb.vendorWrite((const uint8_t *)pjlQuery, strlen(pjlQuery), printerAddress);
  if (!wrote) {
    Serial.println("[PJL] vendorWrite failed while sending the status query.");
    return false;
  }

  uint8_t resp[512];
  size_t len = 0;
  bool ok = usb.vendorReadSync(resp, sizeof(resp), &len, 1000, printerAddress);
  if (!ok || len == 0) return false;

  statusOut = String((const char *)resp, len);
  return true;
}

// Treat 0 and 10001 as ready. Knowingly handle the HP CP2025's ready code and treat
// other values, including -1, as an issue.
bool pjlStatusIsReady(long code) {
  return code == 0 || code == 10001;
}

// Extract the numeric CODE from a PJL STATUS reply. Return -1 when the field is absent.
long extractPjlStatusCode(const String &status) {
  int idx = status.indexOf("CODE=");
  if (idx < 0) return -1;
  idx += strlen("CODE=");
  int end = idx;
  while (end < (int)status.length() && isDigit(status[end])) end++;
  if (end == idx) return -1;
  return status.substring(idx, end).toInt();
}

// Search for PRINTING in the DISPLAY text, since some printers run words together. It
// distinguishes activity from an error in the status display.
bool statusTextIndicatesBusy(const String &status) {
  String s = status;
  s.toUpperCase();
  return s.indexOf("PRINTING") >= 0;
}

// Call from each loop. Poll only after the interval has elapsed, and log status codes
// only when they change.
void checkPrinterStatusPeriodic() {
  if (!ENABLE_PJL_STATUS || !printerReady || mobileIpp.busy()) return;

  // Probe for a model name when the USB product string is missing and attempts remain.
  if (printerProduct.length() == 0 && pjlIdProbesLeft > 0 &&
      usb.vendorInEndpoint(printerAddress) != 0) {
    pjlIdProbesLeft--;
    if (queryPrinterModelViaPjl()) {
      Serial.printf("[PJL] Model from @PJL INFO ID: \"%s\"\n", printerProduct.c_str());
    }
    return;
  }

  if (millis() - lastPrinterStatusCheckMs < PRINTER_STATUS_INTERVAL_MS) return;
  lastPrinterStatusCheckMs = millis();

  String status;
  bool ok = queryPrinterStatus(status);

  if (!ok) {
    // Use -2 for a timeout and -1 for a received response with no numeric CODE.
    if (lastLoggedPjlCode != -2) {
      Serial.println("[PJL] No reply to @PJL INFO STATUS. Printer status is unknown.");
      lastLoggedPjlCode = -2;
    }
    if (!printerHasIssue) {
      printerHasIssue = true;
      recomputeIdleLedState();
    }
    return;
  }

  lastPrinterStatusRaw = status;
  long code = extractPjlStatusCode(status);
  if (code == -1) {
    // Ignore responses without a status code, such as a leftover INFO ID reply.
    return;
  }
  bool issue = !pjlStatusIsReady(code); // Only 0 and 10001 mean ready.
  bool busy = statusTextIndicatesBusy(status);

  if (code != lastLoggedPjlCode) {
    Serial.printf("[PJL] CODE=%ld -> %s%s | Raw reply (%u bytes): %s\n",
                  code, issue ? "ISSUE" : "ready",
                  busy ? " (printing)" : "", status.length(), status.c_str());
    lastLoggedPjlCode = code;
  }

  printerIsBusyPrinting = busy;

  if (issue != printerHasIssue) {
    printerHasIssue = issue;
    recomputeIdleLedState();
  }
}

// ==================== WI-FI STATION CONNECTION ====================

// Connect with saved settings and return true on success.
bool connectWiFi() {
  if (savedSsid.length() == 0) {
    Serial.println("[WiFi] No saved Wi-Fi settings.");
    return false;
  }

  Serial.printf("[WiFi] Connecting to \"%s\"...\n", savedSsid.c_str());
  setLedState(LED_STATE_WIFI_CONNECTING);
  WiFi.disconnect(true); // Clear the preceding connection and any EAP state.
  WiFi.mode(WIFI_STA);
  delay(100); // Wait for the radio before reading its MAC address.
  Serial.printf("[WiFi] Board MAC address: %s\n", WiFi.macAddress().c_str());

  if (savedIsEnterprise) {
    // For WPA2-Enterprise, configure the separate EAP client and pass only the SSID to
    // WiFi.begin().
    String identity = savedEapIdentity.length() > 0 ? savedEapIdentity : savedEapUsername;
    esp_eap_client_set_identity((const uint8_t *)identity.c_str(), identity.length());
    esp_eap_client_set_username((const uint8_t *)savedEapUsername.c_str(), savedEapUsername.length());
    esp_eap_client_set_password((const uint8_t *)savedPassword.c_str(), savedPassword.length());
    esp_err_t entErr = esp_wifi_sta_enterprise_enable();
    if (entErr != ESP_OK) {
      Serial.printf("[WiFi] esp_wifi_sta_enterprise_enable() failed: %s\n", esp_err_to_name(entErr));
    }
    WiFi.begin(savedSsid.c_str());
  } else {
    // Disable the EAP client before starting an ordinary WPA2-Personal connection.
    esp_wifi_sta_enterprise_disable();
    WiFi.begin(savedSsid.c_str(), savedPassword.c_str());
  }

  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED) {
    delay(300);
    Serial.print(".");
    checkResetButton(); // Update the reset button and status LED.
    if (millis() - start > WIFI_CONNECT_TIMEOUT_MS) {
      Serial.println("\n[WiFi] Connection timed out.");
      return false;
    }
  }

  Serial.println();
  Serial.printf("[WiFi] Connected. IP: %s\n", WiFi.localIP().toString().c_str());

  MDNS.end();
  if (MDNS.begin(MDNS_HOSTNAME)) {
    PrinterDiscovery::advertise(RAW_PORT);
    MDNS.addService("jetdirect", "tcp", RAW_PORT);
    MDNS.addService("printer", "tcp", LPR_PORT);
    if (ENABLE_MOBILE_IPP) mobileIpp.advertise(MDNS_HOSTNAME);
    Serial.printf("[mDNS] Available at %s.local\n", MDNS_HOSTNAME);
  } else {
    Serial.println("[mDNS] Could not start local hostname discovery. Printing can continue.");
  }

  ensurePortalRunning();
  setupSsdp();
  PrinterDiscovery::begin(RAW_PORT);

  recomputeIdleLedState();
  return true;
}

// ==================== RAW AND LPR READ HELPERS ====================

bool readExact(WiFiClient &client, uint8_t *buf, size_t len, uint32_t timeoutMs) {
  size_t got = 0;
  uint32_t start = millis();
  while (got < len) {
    if (!client.connected() && client.available() == 0) return false;
    int avail = client.available();
    if (avail > 0) {
      int toRead = (size_t)avail > (len - got) ? (int)(len - got) : avail;
      int n = client.read(buf + got, toRead);
      if (n > 0) {
        got += n;
        start = millis();
        continue;
      }
    }
    if (millis() - start > timeoutMs) return false;
    delay(1);
  }
  return true;
}

int readLine(WiFiClient &client, char *buf, size_t maxLen, uint32_t timeoutMs) {
  size_t pos = 0;
  uint32_t start = millis();
  while (true) {
    if (!client.connected() && client.available() == 0) return -1;
    int avail = client.available();
    if (avail > 0) {
      int c = client.read();
      if (c < 0) continue;
      if (c == '\n') {
        buf[pos] = '\0';
        return (int)pos;
      }
      if (pos < maxLen - 1) {
        buf[pos++] = (char)c;
      }
      start = millis();
    } else {
      if (millis() - start > timeoutMs) return -1;
      delay(1);
    }
  }
}

void sendAck(WiFiClient &client) {
  uint8_t zero = 0x00;
  client.write(&zero, 1);
}

bool mobileWrite(const uint8_t *data, size_t len) { return sendToPrinter(data, len); }
bool mobileReady() { return printerReady && !printerHasIssue && !printerIsBusyPrinting; }
bool mobileFlush() { return flushPrinterQueue(10000); }
void mobileActivity(bool active) {
  if (active) setLedState(LED_STATE_PRINTING);
  else recomputeIdleLedState();
}

// ==================== RAW/JETDIRECT ON PORT 9100 ====================

void handleRawClient(WiFiClient &client) {
  Serial.printf("[RAW] Client connected: %s\n", client.remoteIP().toString().c_str());
  setLedState(LED_STATE_PRINTING);
  beginOledPrint();

  uint32_t jobBytes = 0;
  uint32_t lastDataMs = millis();
  bool writeOk = true;
  bool idleTimeout = false;

  while (client.connected()) {
    int avail = client.available();
    if (avail > 0) {
      int toRead = avail > (int)CHUNK_SIZE ? (int)CHUNK_SIZE : avail;
      int n = client.read(chunkBuffer, toRead);
      if (n > 0) {
        lastDataMs = millis();
        jobBytes += n;
        if (!sendToPrinter(chunkBuffer, n)) {
          Serial.println("[USB] Printer write failed. Aborting the job.");
          writeOk = false;
          break;
        }
        updateOledPrintProgress(jobBytes);
      }
    } else {
      if (millis() - lastDataMs >= RAW_IDLE_TIMEOUT_MS) {
        Serial.println("[RAW] Connection idle timeout. Closing the connection.");
        idleTimeout = true;
        break;
      }
      delay(2);
    }
    updateLed();
  }

  client.stop();

  // Wait for all queued USB transfers and check their result. jobBytes alone only
  // measures the TCP input.
  bool flushOk = flushPrinterQueue(10000);
  if (!writeOk || !flushOk) endOledPrint("USB error", "Check the printer");
  else if (jobBytes == 0) endOledPrint("No data", "Connection closed");
  else if (idleTimeout) endOledPrint("Idle", "No more data");
  else endOledPrint("Sent", "USB transfer done");
  Serial.printf("[RAW] Client disconnected. Job: %u bytes. %s\n", jobBytes,
                flushOk ? "The USB queue confirmed all transfers." :
                          "The USB queue reported an error or timeout at the end of the job.");
  recomputeIdleLedState();
}

// ==================== LPR/LPD (RFC 1179) ON PORT 515 ====================

void lprHandleReceiveJob(WiFiClient &client) {
  char lineBuf[256];

  int qlen = readLine(client, lineBuf, sizeof(lineBuf), IO_TIMEOUT_MS);
  if (qlen < 0) {
    Serial.println("[LPR] Timed out reading the queue name.");
    return;
  }
  Serial.printf("[LPR] Queue: \"%s\"\n", lineBuf);
  sendAck(client);

  uint32_t jobBytes = 0;

  while (client.connected() || client.available() > 0) {
    uint8_t subcmd = 0;
    if (!readExact(client, &subcmd, 1, IO_TIMEOUT_MS)) {
      break;
    }

    if (subcmd == 0x01) {
      Serial.println("[LPR] Received an abort-job command.");
      sendAck(client);
      break;

    } else if (subcmd == 0x02) {
      int hlen = readLine(client, lineBuf, sizeof(lineBuf), IO_TIMEOUT_MS);
      if (hlen < 0) { Serial.println("[LPR] Timed out reading the control file header."); break; }

      long size = atol(lineBuf);
      Serial.printf("[LPR] Control file, size=%ld: %s\n", size, lineBuf);
      sendAck(client);

      long remaining = size;
      while (remaining > 0) {
        size_t toRead = remaining > (long)CHUNK_SIZE ? CHUNK_SIZE : (size_t)remaining;
        if (!readExact(client, chunkBuffer, toRead, IO_TIMEOUT_MS)) {
          Serial.println("[LPR] Connection closed while reading the control file.");
          client.stop();
          return;
        }
        remaining -= toRead;
        updateLed();
      }

      uint8_t term;
      readExact(client, &term, 1, IO_TIMEOUT_MS);
      sendAck(client);

    } else if (subcmd == 0x03) {
      int hlen = readLine(client, lineBuf, sizeof(lineBuf), IO_TIMEOUT_MS);
      if (hlen < 0) { Serial.println("[LPR] Timed out reading the data file header."); break; }

      long size = atol(lineBuf);
      Serial.printf("[LPR] Print data file, size=%ld: %s\n", size, lineBuf);
      sendAck(client);
      setLedState(LED_STATE_PRINTING);

      // Some Windows LPR clients provide an implausible size. If the size is outside
      // the supported range, stream until the connection closes or the idle timeout
      // expires.
      const long LPR_SANE_SIZE_LIMIT = 200L * 1024 * 1024; // 200 MiB.
      bool sizeIsSane = (size > 0 && size <= LPR_SANE_SIZE_LIMIT);

      if (!sizeIsSane) {
        Serial.println("[LPR] The reported job size is implausible, as can happen with the "
                        "Windows LPR client. Switching to streaming mode.");
      }

      uint32_t fileBytes = 0;
      bool ok = true;

      if (sizeIsSane) {
        long remaining = size;
        while (remaining > 0 && ok) {
          int avail = client.available();
          if (avail > 0) {
            size_t toRead = (size_t)avail > (size_t)remaining ? (size_t)remaining : (size_t)avail;
            if (toRead > CHUNK_SIZE) toRead = CHUNK_SIZE;
            int n = client.read(chunkBuffer, toRead);
            if (n > 0) {
              if (!sendToPrinter(chunkBuffer, n)) {
                Serial.println("[USB] Printer write failed. Aborting the job.");
                ok = false;
                break;
              }
              remaining -= n;
              fileBytes += n;
              updateOledPrintProgress(jobBytes + fileBytes);
            }
          } else {
            if (!client.connected()) {
              Serial.println("[LPR] The connection closed before the declared job size. "
                              "Printing the data received so far.");
              break;
            }
            delay(1);
          }
          updateLed();
        }
        // Wait briefly for the 0x00 terminator. A closed connection here is acceptable.
        uint8_t term;
        readExact(client, &term, 1, 1000);
        sendAck(client);
      } else {
        // Stream until the client disconnects or IO_TIMEOUT_MS elapses without input.
        uint32_t lastDataMs = millis();
        while (client.connected() || client.available() > 0) {
          int avail = client.available();
          if (avail > 0) {
            int toRead = avail > (int)CHUNK_SIZE ? (int)CHUNK_SIZE : avail;
            int n = client.read(chunkBuffer, toRead);
            if (n > 0) {
              lastDataMs = millis();
              fileBytes += n;
              if (!sendToPrinter(chunkBuffer, n)) {
                Serial.println("[USB] Printer write failed. Aborting the job.");
                ok = false;
                break;
              }
              updateOledPrintProgress(jobBytes + fileBytes);
            }
          } else {
            if (millis() - lastDataMs > IO_TIMEOUT_MS) {
              Serial.println("[LPR] Streaming idle timeout. Ending the job.");
              break;
            }
            delay(2);
          }
          updateLed();
        }
        // Streaming clients may close without a terminator or acknowledgement.
      }

      jobBytes += fileBytes;
      Serial.printf("[LPR] Received %u bytes of print data.\n", fileBytes);

      if (!ok) break;

    } else {
      Serial.printf("[LPR] Unknown subcommand 0x%02X. Closing the connection.\n", subcmd);
      break;
    }
  }

  Serial.printf("[LPR] Job finished. Print data: %u bytes.\n", jobBytes);

  // Wait for queued USB transfers before reporting success. jobBytes measures bytes
  // read from the network.
  if (jobBytes > 0) {
    bool flushOk = flushPrinterQueue(10000);
    Serial.println(flushOk ? "[LPR] The USB queue confirmed all transfers." :
                              "[LPR] The USB queue reported an error or timeout at the end of the job.");
  }
}

void handleLprClient(WiFiClient &client) {
  Serial.printf("[LPR] Client connected: %s\n", client.remoteIP().toString().c_str());

  uint8_t cmd = 0;
  if (!readExact(client, &cmd, 1, IO_TIMEOUT_MS)) {
    Serial.println("[LPR] Timed out reading the command.");
    client.stop();
    return;
  }

  if (cmd == 0x02) {
    beginOledPrint();
    lprHandleReceiveJob(client);
    endOledPrint("LPR ended", "Check printer output");
  } else {
    Serial.printf("[LPR] Command 0x%02X is unsupported. Closing the connection.\n", cmd);
  }

  client.stop();
  Serial.println("[LPR] Connection closed.");
  recomputeIdleLedState();
}

// ==================== SETUP / LOOP ====================

void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println("\n\n=== ESP32 Print Server (WiFi -> USB) ===");

  pixel.begin();
  pixel.setBrightness(RGB_BRIGHTNESS);
  pixel.show(); // Start with the LED off.

#if ENABLE_OLED_DISPLAY
  initOled();
#endif

  setupResetButton();

  usb.onDeviceConnected(onUsbDeviceConnected);
  usb.onDeviceDisconnected(onUsbDeviceDisconnected);

  if (!usb.begin()) {
    Serial.printf("[USB] usb.begin() failed: %s\n", usb.lastErrorName());
  } else {
    Serial.println("[USB] USB host started. Waiting for the printer.");
  }

  loadWifiCredentials();
  loadPortalPassword(); // Load the saved portal password, empty by default.
  deviceUuid = loadOrCreateDeviceUuid(); // Load the stable device UUID for the UPnP UDN.

  // Initialize the Wi-Fi and TCP/IP stack before starting either print server. Start
  // with AP and station enabled, then switch modes as needed.
  WiFi.mode(WIFI_AP_STA);

  // Start print servers before attempting Wi-Fi so the setup access point can still
  // accept print jobs.
  rawServer.begin();
  rawServer.setNoDelay(true);
  Serial.printf("[TCP] RAW print server listening on port %u\n", RAW_PORT);

  lprServer.begin();
  lprServer.setNoDelay(true);
  Serial.printf("[TCP] LPR/LPD print server listening on port %u\n", LPR_PORT);

  if (ENABLE_MOBILE_IPP) mobileIpp.begin();
  bool connected = connectWiFi();
  if (!connected) {
    // Run the setup portal until settings are saved and the board restarts. The portal
    // loop also accepts print clients.
    startConfigPortal();
  }
}

// Serve RAW and LPR clients in both station and setup-access-point modes.
void servePrintClients() {
  WiFiClient rawClient = rawServer.available();
  if (rawClient) {
    if (printerCanAcceptJob()) {
      handleRawClient(rawClient);
    } else {
      Serial.println("[RAW] Printer is disconnected, busy, or in an error state. Rejecting the connection.");
      endOledPrint("Not ready", "Check the printer");
      rawClient.stop();
    }
  }

  WiFiClient lprClient = lprServer.available();
  if (lprClient) {
    if (printerCanAcceptJob()) {
      handleLprClient(lprClient);
    } else {
      Serial.println("[LPR] Printer is disconnected, busy, or in an error state. Rejecting the connection.");
      lprClient.stop();
    }
  }
}

void loop() {
  if (otaRestartPending) {
    if (int32_t(millis() - otaRestartAt) >= 0) ESP.restart();
    delay(5);
    return;
  }
  checkResetButton(); // Update the reset button and LED on each iteration.

  if (WiFi.status() != WL_CONNECTED) {
    if (ENABLE_MOBILE_IPP) mobileIpp.abort();
    Serial.println("[WiFi] Connection lost. Reconnecting...");
    if (!connectWiFi()) {
      startConfigPortal(); // Run the setup portal until the board restarts.
    }
  }

  pantumScan.poll();
  configServer.handleClient(); // Serve the portal while connected to Wi-Fi.
  loopSsdp();                  // Answer discovery requests and renew SSDP announcements.
  PrinterDiscovery::poll(usb, PRINTER_INTERFACE_NUMBER);

  checkPrinterStatusPeriodic(); // Poll PJL status at the configured interval when enabled.

  if (ENABLE_MOBILE_IPP) mobileIpp.poll();
  servePrintClients();

#if ENABLE_OLED_DISPLAY
  updateOledIp(WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString() : WiFi.softAPIP().toString());
#endif

  delay(5);
}

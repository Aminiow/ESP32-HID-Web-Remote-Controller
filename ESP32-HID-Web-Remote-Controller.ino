// v12.2.5
// - BLE now supports MULTIPLE simultaneous client connections (NimBLE MAX_CONNECTIONS=3):
//   advertising is kept running below the connection ceiling, HID is only force-released when the
//   LAST peer disconnects, and bleNotify() gates on the live connected-client count.
// v12.2.4
// - Onboard RGB is now forced DARK with a single one-time boot call neopixelWrite(48,0,0,0).
//   The firmware still never uses the RGB for status/effects; this only kills the floating/
//   bootloader-latched color. No other change from 12.2.1.
// v12.2.0
// - NEW: factory reset to firmware defaults. HTTP GET /reset_settings or BLE command
//   "resetsettings" clears the 'settings' NVS namespace (all tunables + transport mode) and reboots,
//   returning the board to compiled firmware defaults.
// v12.1.0
// - NEW: BLE GATT transport (phone <-> board) using the Nordic UART Service. Commands sent to the
//   RX characteristic drive the SAME USB-HID output as the HTTP/WebSocket endpoints (full feature
//   parity: key/keydown/keyup/mod/resetmod/click/double/mdown/mup/move/wheel/consumer/type/status/
//   getsettings/sens/repeat/setmode). Acks + status are pushed on the TX characteristic. BLE and
//   Wi-Fi are MUTUALLY EXCLUSIVE (a persisted boot flag; default Wi-Fi) because this ESP32-S3 core
//   build cannot run the BLE controller and the Wi-Fi AP simultaneously. In BLE-only mode the board
//   still drives the target via USB HID. BLE TX power is set to a low/normal level.
// v12.0.0
// - Android app parity: keyNameToCode() now accepts "SCRLLK" (the Android app's Scroll Lock token)
//   as an alias of "SCRLK"; handleConsumer() now maps the "OK" token to CONSUMER_OK.
// - NO RGB / status LED: this firmware drives no board LED. There is intentionally no
//   pinMode()/digitalWrite()/analogWrite()/ledc/NeoPixel/WS2812/RMT code anywhere in this file.
//   (Verified by static audit in docs/APP_PARITY.md.)
// Default SSID: ESP32-HID
// Default Password: 12345678
// Default Setting:
// - USB Mode: USB-OTG (TinyUSB)
// - Upload Mode: UART0 / Hardware CDC
// - USB CDC On Boot: Disabled
// - USB Firmware MSC On Boot: Enabled (ESP32-S2/3 Only)
// - Erase All Before Sketch Upload: Enabled (Optinal)
// - Partition Scheme:
//  - 8M with spiffs (3MB APP/1.5MB SPIFFS) [Recommended] [Frimware Default]
//  - Default 4MB with spiffs (1.2MB APP/1.5MB SPIFFS)
//  - Huge APP (3MB No OTA/1MB SPIFFS)
// - Flash Size: (8 MB/64 Mb) [Recommended] [Frimware Default]
// Get Firmware Hash:
// - Windows:
//   - certutil -hashfile ESP32-HID-Web-Remote-Controller.ino.bin SHA256
// - Linux:
//   - shasum -a 256 ESP32-HID-Web-Remote-Controller.ino.bin
// - Python:
//   - python -c "import hashlib; print(hashlib.sha256(open('ESP32-HID-Web-Remote-Controller.ino.bin','rb').read()).hexdigest())"
#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <WebSocketsServer.h>
#include <USB.h>
#include <USBHIDMouse.h>
#include <USBHIDKeyboard.h>
#include <USBHIDConsumerControl.h>
#include <Preferences.h>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <HTTPClient.h>
#include <Update.h>
#include <WiFiClientSecure.h>
#include <mbedtls/sha256.h>
#include <ESPmDNS.h>
#include <esp_wifi.h>
#include <esp_sleep.h>
#include <esp_partition.h>
#include <esp_ota_ops.h>
#include <time.h>
// V12.1: BLE transport (phone <-> board). NimBLE-backed BLE library shipped with core 3.3.7.
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLE2902.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

// ---- V12.1 BLE transport globals (Nordic UART Service UUIDs) ----
#define BLE_DEV_NAME   "ESP32-HID"
#define BLE_SVC_UUID   "6e400001-b5a3-f393-e0a9-e50e24dcca9e"
#define BLE_RX_UUID    "6e400002-b5a3-f393-e0a9-e50e24dcca9e"  // phone -> board (write)
#define BLE_TX_UUID    "6e400003-b5a3-f393-e0a9-e50e24dcca9e"  // board -> phone (notify)
#define BLE_CMD_MAXLEN 160
#define BLE_CMD_QUEUE_LEN 32
#define BLE_NOTIFY_CHUNK 160  // safe chunk for MTU>=185; Android requests MTU 247

BLEServer* gBleServer = nullptr;
BLECharacteristic* gBleTxChar = nullptr;
volatile bool gBleConnected = false;
// Advertising must be (re)started from the main loop, NOT inside the NimBLE callback thread,
// otherwise it frequently fails and the board becomes unreachable after a disconnect.
// NOTE: no BLEAdvertising* global is stored — initBLE() is kept byte-identical to the known-good
// 12.2.2 so the boot-time BLE controller bring-up is unchanged. The loop calls getAdvertising().
volatile bool gBleAdvertisePending = false;
volatile unsigned long gBleAdvertiseAtMs = 0;
bool bleOnlyMode = false;  // persisted: true = BLE transport only (no Wi-Fi); false = Wi-Fi only
QueueHandle_t gBleCmdQueue = nullptr;
struct BleCmdMsg { char s[BLE_CMD_MAXLEN]; };

// Forward declarations (implemented in the V12.1 BLE section).
void initBLE();
void bleNotify(const String& line);
void processBleCommand(String line);
String buildHidStatusJson();
String buildSettingsJson();
#define CONSUMER_VOLUME_INCREMENT 0xE9
#define CONSUMER_VOLUME_DECREMENT 0xEA
#define CONSUMER_MUTE 0xE2
#define CONSUMER_CHANNEL_INCREMENT 0x9C
#define CONSUMER_CHANNEL_DECREMENT 0x9D
#define CONSUMER_POWER 0x30
#define CONSUMER_INPUT_MENU 0x40
#define CONSUMER_INPUT_SELECT 0x8A
#define CONSUMER_AV_LIST 0x183
#define CONSUMER_AC_BACK 0x224
#define CONSUMER_AC_EXIT 0x204
#define CONSUMER_HOME 0x223
#define CONSUMER_PLAY 0xB0
#define CONSUMER_PAUSE 0xB1
#define CONSUMER_STOP 0xB7
#define CONSUMER_FAST_FORWARD 0xB3
#define CONSUMER_REWIND 0xB4
#define CONSUMER_NEXT_TRACK 0xB5
#define CONSUMER_PREV_TRACK 0xB6
#define CONSUMER_RECORD 0xB2
#define CONSUMER_EJECT 0xB8
#define CONSUMER_MEDIA_SELECT 0x183
#define CONSUMER_AC_SEARCH 0x221
#define CONSUMER_AC_HOME 0x223
#define CONSUMER_AC_FORWARD 0x225
#define CONSUMER_AC_REFRESH 0x227
#define CONSUMER_AC_BOOKMARKS 0x22A
#define CONSUMER_AC_PROPERTIES 0x229
#define CONSUMER_RED 0x232
#define CONSUMER_GREEN 0x233
#define CONSUMER_YELLOW 0x234
#define CONSUMER_BLUE 0x235
#define CONSUMER_UP 0x9F
#define CONSUMER_DOWN 0x9E
#define CONSUMER_LEFT 0x9D
#define CONSUMER_RIGHT 0x9C
#define CONSUMER_OK 0x221
#define LOG_MSG_SIZE 512
#define LOG_LEVEL_SIZE 8
#define REQ_LIMIT_WINDOW 1000
#define MAX_REQS_PER_WINDOW 50
USBHIDMouse Mouse;
USBHIDKeyboard Keyboard;
USBHIDConsumerControl ConsumerControl;
void checkUpdateTask(void* parameter);
void otaSecureTask(void* parameter);
void startSecureOta(bool allowInsecure);
// V11 command-reliability + HID-state helpers (defined later, declared here)
void sendSSE(const String& event, const String& data);
uint32_t nextCmdId();
void recordAck(const String& cmd, const String& status, uint32_t id);
void noteActivity();
void autoReleaseCheck();
bool usbHidReady();
void refreshUsbState();
void handleHidStatus();
void handleCmdStatus();
WebServer server(80);
DNSServer dnsServer;
WebSocketsServer webSocket(81);
Preferences preferences;
static const size_t MAX_WS_FRAME = 256;
static const unsigned long WS_RATE_WINDOW = 100;
static const uint16_t MAX_WS_FRAMES_PER_WINDOW = 20;
struct {
  unsigned long lastFrame[256];
  uint16_t frameCount[256];
} wsRateLimit;
const unsigned long RETRY_BACKOFF[] = { 5000UL, 10000UL, 20000UL, 30000UL };
const char* ap_ssid = "ESP32-HID";
const char* ap_password = "12345678";
float sensitivity = 2.0f;
int repeatInterval = 100;
bool legacyMode = false;
bool bootProtocolMode = false;
bool gyroEnabled = false;
bool ctrlSticky = false, altSticky = false, shiftSticky = false, winSticky = false;
uint8_t ctrlHeld = 0, altHeld = 0, shiftHeld = 0, winHeld = 0;
String sta_ssid, sta_ip, sta_status = "Disconnected", sta_error;
bool scanInProgress = false;
int sta_retry_count = 0;
volatile bool staSaveChannel = false;
const int MAX_RETRIES = 3;
const unsigned long CONNECT_TIMEOUT = 15000UL;
const unsigned long RETRY_INTERVAL = 5000UL;
unsigned long connectStartTime = 0, lastRetryTime = 0;
bool connecting = false, retryPending = false, staStarted = false;
String ntpServer1 = "pool.ntp.org";
String ntpServer2 = "time.google.com";
String ntpServer3 = "time.cloudflare.com";
String mdnsHostname = "esp32-hid";
String mdnsDomain = "local";
const char* DEFAULT_VER_URL = "https://github.com/Aminiow/ESP32-HID-Web-Remote-Controller/raw/refs/heads/main/version.txt";
const char* DEFAULT_BIN_URL = "https://github.com/Aminiow/ESP32-HID-Web-Remote-Controller/raw/refs/heads/main/firmware.bin";
#define FW_VERSION_STR "12.2.5"
String updateVersionUrl, updateBinUrl;
bool updateInProgress = false, updateAvailable = false;
String newVersion, newHash;
static const char* rootCACertificate =
  "-----BEGIN CERTIFICATE-----\n"
  "MIICOjCCAcGgAwIBAgIQQvLM2htpN0RfFf51KBC49DAKBggqhkjOPQQDAzBfMQsw\n"
  "CQYDVQQGEwJHQjEYMBYGA1UEChMPU2VjdGlnbyBMaW1pdGVkMTYwNAYDVQQDEy1T\n"
  "ZWN0aWdvIFB1YmxpYyBTZXJ2ZXIgQXV0aGVudGljYXRpb24gUm9vdCBFNDYwHhcN\n"
  "MjEwMzIyMDAwMDAwWhcNNDYwMzIxMjM1OTU5WjBfMQswCQYDVQQGEwJHQjEYMBYG\n"
  "A1UEChMPU2VjdGlnbyBMaW1pdGVkMTYwNAYDVQQDEy1TZWN0aWdvIFB1YmxpYyBT\n"
  "ZXJ2ZXIgQXV0aGVudGljYXRpb24gUm9vdCBFNDYwdjAQBgcqhkjOPQIBBgUrgQQA\n"
  "IgNiAAR2+pmpbiDt+dd34wc7qNs9Xzjoq1WmVk/WSOrsfy2qw7LFeeyZYX8QeccC\n"
  "WvkEN/U0NSt3zn8gj1KjAIns1aeibVvjS5KToID1AZTc8GgHHs3u/iVStSBDHBv+\n"
  "6xnOQ6OjQjBAMB0GA1UdDgQWBBTRItpMWfFLXyY4qp3W7usNw/upYTAOBgNVHQ8B\n"
  "Af8EBAMCAYYwDwYDVR0TAQH/BAUwAwEB/zAKBggqhkjOPQQDAwNnADBkAjAn7qRa\n"
  "qCG76UeXlImldCBteU/IvZNeWBj7LRoAasm4PdCkT0RHlAFWovgzJQxC36oCMB3q\n"
  "4S6ILuH5px0CMk7yn2xVdOOurvulGu7t0vzCAxHrRVxgED1cf5kDW21USAGKcw==\n"
  "-----END CERTIFICATE-----\n";
#define GITHUB_LEAF_FP "71f1077db377fd7b8d68380da66fa68238a303b2911bcb770b3b2a426693cf84"
#define ROOT_CA_FP "c90f26f0fb1b4018b22227519b5ca2b53e2ca5b3be5cf18efe1bef47380c5383"
bool otaRunning = false;
WiFiClient* sseClient = NULL;
String otaLog;
unsigned long otaStartTime = 0;
size_t otaWritten = 0;
size_t otaTotal = 0;
enum OtaMode { OTA_CA,
               OTA_FP,
               OTA_INSECURE };
int8_t txPower = 20;
bool powerSaveEnabled = true;
bool idleSleepActive = false;
unsigned long lastClientActivity = 0;
static bool uploadOk = false;
static String uploadMsg = "";
// ---- V11: command-reliability + HID-state + safe-release machinery ----
uint32_t cmdSeq = 0;                 // monotonic command id counter
uint32_t lastExecutedId = 0;         // highest id actually run
unsigned long lastHidActivityMs = 0; // for idle auto-release
// Track what the web layer is holding so we can force-release on loss.
bool heldMouseL = false, heldMouseR = false, heldMouseM = false;
uint8_t heldKeyCount = 0;            // count of key_down without matching key_up
unsigned long heldSinceMs = 0;       // when the current hold began
// Ring of recent command acknowledgements (for SSE push + polling fallback).
#define ACK_RING 16
struct CmdAck {
  uint32_t id;
  char cmd[12];
  char status[10];  // executed | rejected | rate_limited
  unsigned long t;
};
CmdAck ackRing[ACK_RING];
int ackHead = 0;
uint32_t ackVersion = 0;             // bumps on each new ack (cheap change detector)
// USB HID state snapshot (refreshed periodically; never claims target-side facts).
unsigned long hidPollMs = 0;
bool usbEnabledCache = false, usbConfiguredCache = false;
bool usbStartedFlag = false;         // set true once USB.begin() runs
const unsigned long HOLD_WATCHDOG_MS = 15000; // auto-release a stuck hold after 15s idle
const unsigned long HID_POLL_MS = 1000;       // refresh USB state at most 1/s
// ---- end V11 additions ----
#define MAX_LOG_ENTRIES 200
struct LogEntry {
  unsigned long timestamp;
  char level[8];
  char message[LOG_MSG_SIZE];
};
struct {
  unsigned long lastRequest[256] = { 0 };
  uint16_t requestCount[256] = { 0 };
} rateLimit;
LogEntry logBuffer[MAX_LOG_ENTRIES];
int logHead = 0, logCount = 0;
void addLog(const char* level, const char* format, ...) {
  char msg[LOG_MSG_SIZE];
  va_list args;
  va_start(args, format);
  int written = vsnprintf(msg, sizeof(msg), format, args);
  va_end(args);
  if (written < 0 || written >= (int)sizeof(msg)) {
    Serial.printf("[%lu] [WARN] addLog truncated: needed %d bytes, buffer %zu\n",
                  millis(), written, sizeof(msg));
  }
  LogEntry* entry = &logBuffer[logHead];
  entry->timestamp = millis();
  strncpy(entry->level, level, sizeof(entry->level) - 1);
  entry->level[sizeof(entry->level) - 1] = '\0';
  strncpy(entry->message, msg, sizeof(entry->message) - 1);
  entry->message[sizeof(entry->message) - 1] = '\0';
  logHead = (logHead + 1) % MAX_LOG_ENTRIES;
  if (logCount < MAX_LOG_ENTRIES) logCount++;
  Serial.printf("[%lu] [%s] %s\n", millis(), level, msg);
}
#define LOG_INFO(...) addLog("INFO", __VA_ARGS__)
#define LOG_WARN(...) addLog("WARN", __VA_ARGS__)
#define LOG_ERROR(...) addLog("ERROR", __VA_ARGS__)
#define LOG_SUCCESS(...) addLog("SUCCESS", __VA_ARGS__)
int16_t clamp(int16_t v, int16_t minv, int16_t maxv) {
  if (v < minv) return minv;
  if (v > maxv) return maxv;
  return v;
}
String clientFingerprintHex(WiFiClientSecure& client) {
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  uint8_t sha[32];
  if (!client.getFingerprintSHA256(sha)) return "";
  char hex[65];
  for (int i = 0; i < 32; i++) sprintf(hex + i * 2, "%02x", sha[i]);
  hex[64] = '\0';
  return String(hex);
#else
  return client.getFingerprintSHA256();
#endif
}
inline uint16_t getClientRemotePort(WiFiClient& client) {
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  return client.remotePort();
#else
  return client.getRemotePort();
#endif
}
bool isRtcSynced() {
  time_t now = time(nullptr);
  const time_t MIN_VALID_TIME = 1577836800;
  if (now < MIN_VALID_TIME) {
    LOG_WARN("RTC not synced: time=%ld (should be > %ld)", (long)now, (long)MIN_VALID_TIME);
    return false;
  }
  const time_t MAX_VALID_TIME = 4102444800LL;
  if ((long long)now > (long long)MAX_VALID_TIME) {
    LOG_ERROR("RTC time unreasonable: %ld", (long)now);
    return false;
  }
  return true;
}
String jsonEscape(const String& input) {
  String out;
  out.reserve(input.length() * 6 + 16);
  for (size_t i = 0; i < input.length(); ++i) {
    char c = input.charAt(i);
    switch (c) {
      case '\\': out += "\\\\"; break;
      case '"': out += "\\\""; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      default:
        if ((uint8_t)c < 0x20) {
          char buf[7];
          snprintf(buf, sizeof(buf), "\\u%04x", (unsigned char)c);
          out += buf;
        } else {
          out += c;
        }
        break;
    }
  }
  return out;
}
inline bool effectiveCtrl() {
  return ctrlSticky || ctrlHeld > 0;
}
inline bool effectiveAlt() {
  return altSticky || altHeld > 0;
}
inline bool effectiveShift() {
  return shiftSticky || shiftHeld > 0;
}
inline bool effectiveWin() {
  return winSticky || winHeld > 0;
}
void applyModifiers() {
  if (effectiveCtrl()) Keyboard.press(KEY_LEFT_CTRL);
  else Keyboard.release(KEY_LEFT_CTRL);
  if (effectiveAlt()) Keyboard.press(KEY_LEFT_ALT);
  else Keyboard.release(KEY_LEFT_ALT);
  if (effectiveShift()) Keyboard.press(KEY_LEFT_SHIFT);
  else Keyboard.release(KEY_LEFT_SHIFT);
  if (effectiveWin()) Keyboard.press(KEY_LEFT_GUI);
  else Keyboard.release(KEY_LEFT_GUI);
}
void releaseMouseButtons() {
  Mouse.release(MOUSE_LEFT);
  Mouse.release(MOUSE_RIGHT);
  Mouse.release(MOUSE_MIDDLE);
  LOG_INFO("All mouse buttons released");
}
void releaseHeldKeys() {
  Keyboard.releaseAll();
  LOG_INFO("All held keyboard keys released");
}
void releaseAllModifiers() {
  ctrlSticky = altSticky = shiftSticky = winSticky = false;
  ctrlHeld = altHeld = shiftHeld = winHeld = 0;
  Keyboard.release(KEY_LEFT_CTRL);
  Keyboard.release(KEY_LEFT_ALT);
  Keyboard.release(KEY_LEFT_SHIFT);
  Keyboard.release(KEY_LEFT_GUI);
  LOG_INFO("All modifiers released");
}
inline bool isModifierCode(uint8_t code) {
  return code == KEY_LEFT_CTRL || code == KEY_LEFT_ALT || code == KEY_LEFT_SHIFT || code == KEY_LEFT_GUI;
}
void modifierHeldDown(uint8_t code) {
  if (code == KEY_LEFT_CTRL) {
    if (ctrlHeld < 255) ctrlHeld++;
  } else if (code == KEY_LEFT_ALT) {
    if (altHeld < 255) altHeld++;
  } else if (code == KEY_LEFT_SHIFT) {
    if (shiftHeld < 255) shiftHeld++;
  } else if (code == KEY_LEFT_GUI) {
    if (winHeld < 255) winHeld++;
  }
  applyModifiers();
}
void modifierHeldUp(uint8_t code) {
  if (code == KEY_LEFT_CTRL) {
    if (ctrlHeld > 0) ctrlHeld--;
  } else if (code == KEY_LEFT_ALT) {
    if (altHeld > 0) altHeld--;
  } else if (code == KEY_LEFT_SHIFT) {
    if (shiftHeld > 0) shiftHeld--;
  } else if (code == KEY_LEFT_GUI) {
    if (winHeld > 0) winHeld--;
  }
  applyModifiers();
}
bool toggleModifier(const String& mod) {
  if (mod == "CTRL") ctrlSticky = !ctrlSticky;
  else if (mod == "ALT") altSticky = !altSticky;
  else if (mod == "SHIFT") shiftSticky = !shiftSticky;
  else if (mod == "WIN") winSticky = !winSticky;
  else {
    LOG_WARN("Invalid modifier: %s", mod.c_str());
    return false;
  }
  applyModifiers();
  bool state = false;
  if (mod == "CTRL") state = ctrlSticky;
  else if (mod == "ALT") state = altSticky;
  else if (mod == "SHIFT") state = shiftSticky;
  else if (mod == "WIN") state = winSticky;
  LOG_INFO("Sticky modifier %s -> %d", mod.c_str(), state);
  return true;
}
void loadSettings() {
  preferences.begin("settings", true);
  sensitivity = preferences.getFloat("sens", 2.0f);
  repeatInterval = preferences.getInt("repeat", 100);
  legacyMode = preferences.getBool("legacy", false);
  bootProtocolMode = preferences.getBool("bootproto", false);
  gyroEnabled = preferences.getBool("gyro", false);
  txPower = preferences.getInt("txpwr", 20);
  powerSaveEnabled = preferences.getBool("psave", true);
  ntpServer1 = preferences.getString("ntp1", "pool.ntp.org");
  ntpServer2 = preferences.getString("ntp2", "time.google.com");
  ntpServer3 = preferences.getString("ntp3", "time.cloudflare.com");
  mdnsHostname = preferences.getString("mdnsName", "esp32-hid");
  mdnsDomain = preferences.getString("mdnsDom", "local");
  bleOnlyMode = preferences.getBool("bleonly", false);  // safe default = Wi-Fi (never bricks)
  preferences.end();
  sensitivity = constrain(sensitivity, 0.1f, 10.0f);
  repeatInterval = constrain(repeatInterval, 20, 1000);
  txPower = constrain(txPower, 0, 20);
  LOG_INFO("Settings loaded: sens=%.1f, repeat=%d, legacy=%d, bootproto=%d, gyro=%d, txpwr=%d, psave=%d",
           sensitivity, repeatInterval, legacyMode, bootProtocolMode, gyroEnabled, txPower, powerSaveEnabled);
}
void saveSettings() {
  preferences.begin("settings", false);
  preferences.putFloat("sens", sensitivity);
  preferences.putInt("repeat", repeatInterval);
  preferences.putBool("legacy", legacyMode);
  preferences.putBool("bootproto", bootProtocolMode);
  preferences.putBool("gyro", gyroEnabled);
  preferences.putInt("txpwr", txPower);
  preferences.putBool("psave", powerSaveEnabled);
  preferences.putString("ntp1", ntpServer1);
  preferences.putString("ntp2", ntpServer2);
  preferences.putString("ntp3", ntpServer3);
  preferences.putString("mdnsName", mdnsHostname);
  preferences.putString("mdnsDom", mdnsDomain);
  preferences.putBool("bleonly", bleOnlyMode);
  preferences.end();
  LOG_INFO("Settings saved");
}
void applyTxPower() {
  int8_t val = txPower * 4;
  if (val > 84) val = 84;
  if (val < 0) val = 0;
  esp_wifi_set_max_tx_power(val);
  LOG_INFO("TX power set to %d dBm", txPower);
}
void applyPowerSave() {
  esp_wifi_set_ps(powerSaveEnabled ? WIFI_PS_MIN_MODEM : WIFI_PS_NONE);
  LOG_INFO("Wiâ€‘Fi power save %s", powerSaveEnabled ? "enabled" : "disabled");
}
void loadUpdateUrls() {
  preferences.begin("updates", true);
  updateVersionUrl = preferences.getString("verUrl", DEFAULT_VER_URL);
  updateBinUrl = preferences.getString("binUrl", DEFAULT_BIN_URL);
  preferences.end();
}
void saveUpdateUrls(const String& verUrl, const String& binUrl) {
  preferences.begin("updates", false);
  preferences.putString("verUrl", verUrl);
  preferences.putString("binUrl", binUrl);
  preferences.end();
  updateVersionUrl = verUrl;
  updateBinUrl = binUrl;
  LOG_INFO("Update URLs saved");
}
bool fetchVersionInfo(const String& url, String& version, String& hash) {
  if (!isRtcSynced()) {
    LOG_WARN("TLS validation skipped: RTC not synced");
    return false;
  }
  const char* fps[] = { ROOT_CA_FP, GITHUB_LEAF_FP };
  const char* names[] = { "root CA", "github" };
  {
    WiFiClientSecure client;
    client.setCACert(rootCACertificate);
    client.setTimeout(5000);
    HTTPClient http;
    client.setHandshakeTimeout(30);
    client.setTimeout(15000);
    http.begin(client, url);
    http.setFollowRedirects(HTTPC_FORCE_FOLLOW_REDIRECTS);
    http.setTimeout(5000);
    int code = http.GET();
    if (code == HTTP_CODE_OK) {
      String payload = http.getString();
      http.end();
      int nl = payload.indexOf('\n');
      if (nl == -1) {
        version = payload;
        hash = "";
      } else {
        version = payload.substring(0, nl);
        hash = payload.substring(nl + 1);
      }
      version.trim();
      hash.trim();
      LOG_INFO("Version check: Root CA OK");
      return true;
    }
    LOG_WARN("Version check: Root CA failed (code %d)", code);
    http.end();
  }
  for (int i = 0; i < 2; i++) {
    WiFiClientSecure client;
    client.setInsecure();
    client.setTimeout(5000);
    HTTPClient http;
    client.setHandshakeTimeout(30);
    client.setTimeout(15000);
    http.begin(client, url);
    http.setFollowRedirects(HTTPC_FORCE_FOLLOW_REDIRECTS);
    http.setTimeout(5000);
    int code = http.GET();
    if (code == HTTP_CODE_OK) {
      String peerFp = clientFingerprintHex(client);
      peerFp.replace(":", "");
      peerFp.toLowerCase();
      peerFp.trim();
      peerFp.toLowerCase();
      if (!peerFp.equalsIgnoreCase(fps[i])) {
        LOG_WARN("Version check: fingerprint mismatch for %s (got %s)", names[i], peerFp.c_str());
        http.end();
        continue;
      }
      String payload = http.getString();
      http.end();
      if (payload.isEmpty()) {
        LOG_WARN("Empty payload");
        return false;
      }
      int nl = payload.indexOf('\n');
      if (nl == -1) {
        version = payload;
        hash = "";
      } else {
        version = payload.substring(0, nl);
        hash = payload.substring(nl + 1);
      }
      version.trim();
      hash.trim();
      LOG_INFO("Version check: fingerprint match (%s)", names[i]);
      return true;
    }
    LOG_WARN("Version check: fingerprint (%s) failed (code %d)", names[i], code);
    http.end();
  }
  LOG_ERROR("Version check: all methods failed");
  return false;
}
void checkAndUpdate() {
  if (updateInProgress || WiFi.status() != WL_CONNECTED) return;
  loadUpdateUrls();
  String remoteVersion, remoteHash;
  if (!fetchVersionInfo(updateVersionUrl, remoteVersion, remoteHash)) {
    LOG_WARN("Could not fetch version info");
    return;
  }
  if (remoteVersion == FW_VERSION_STR) {
    LOG_INFO("Firmware up to date (%s)", FW_VERSION_STR);
    updateAvailable = false;
    return;
  }
  updateAvailable = true;
  newVersion = remoteVersion;
  newHash = remoteHash;
  LOG_INFO("New version %s available", remoteVersion.c_str());
}
void handleSetNtp() {
  if (server.hasArg("s1")) ntpServer1 = server.arg("s1");
  if (server.hasArg("s2")) ntpServer2 = server.arg("s2");
  if (server.hasArg("s3")) ntpServer3 = server.arg("s3");
  saveSettings();
  configTime(0, 0, ntpServer1.c_str(), ntpServer2.c_str(), ntpServer3.c_str());
  server.send(200, "text/plain", "OK");
}
void handleSetMdns() {
  String name = server.arg("name");
  String dom = server.arg("domain");
  name.trim();
  dom.trim();
  if (name.isEmpty()) {
    server.send(400, "text/plain", "name required");
    return;
  }
  if (dom.isEmpty()) dom = "local";
  mdnsHostname = name;
  mdnsDomain = dom;
  saveSettings();
  MDNS.end();
  if (MDNS.begin(mdnsHostname.c_str())) {
    MDNS.addService("http", "tcp", 80);
  }
  server.send(200, "text/plain", "OK");
}
void handleGetSettings() {
  String j = "{";
  j += "\"sens\":" + String(sensitivity, 2);
  j += ",\"repeat\":" + String(repeatInterval);
  j += ",\"legacy\":" + String(legacyMode ? 1 : 0);
  j += ",\"bootproto\":" + String(bootProtocolMode ? 1 : 0);
  j += ",\"gyro\":" + String(gyroEnabled ? 1 : 0);
  j += ",\"txpwr\":" + String(txPower);
  j += ",\"psave\":" + String(powerSaveEnabled ? 1 : 0);
  j += ",\"ntp1\":\"" + jsonEscape(ntpServer1) + "\"";
  j += ",\"ntp2\":\"" + jsonEscape(ntpServer2) + "\"";
  j += ",\"ntp3\":\"" + jsonEscape(ntpServer3) + "\"";
  j += ",\"mdnsName\":\"" + jsonEscape(mdnsHostname) + "\"";
  j += ",\"mdnsDom\":\"" + jsonEscape(mdnsDomain) + "\"";
  j += "}";
  server.send(200, "application/json", j);
}
void handleSetUpdateUrls() {
  String ver = server.arg("ver"), bin = server.arg("bin");
  if (ver.isEmpty() || bin.isEmpty()) {
    server.send(400, "text/plain", "Missing parameters");
    return;
  }
  saveUpdateUrls(ver, bin);
  server.send(200, "text/plain", "OK");
}
static bool checkRunning = false;
void handleCheckUpdate() {
  if (checkRunning) {
    server.send(429, "text/plain", "Check already running");
    return;
  }
  checkRunning = true;
  server.send(200, "text/plain", "Check started");
  xTaskCreatePinnedToCore(checkUpdateTask, "urlCheck", 8192, NULL, 1, NULL,
                          CONFIG_ARDUINO_RUNNING_CORE);
}
void checkUpdateTask(void* parameter) {
  checkAndUpdate();
  checkRunning = false;
  vTaskDelete(NULL);
}
void handleUpdateStatus() {
  String json = "{";
  json += "\"available\":";
  json += updateAvailable ? "true" : "false";
  json += ",\"current\":\"";
  json += FW_VERSION_STR;
  json += "\"";
  json += ",\"new\":\"";
  json += newVersion;
  json += "\"";
  json += ",\"hash\":\"";
  json += newHash;
  json += "\"";
  json += ",\"inProgress\":";
  json += updateInProgress ? "true" : "false";
  json += ",\"otaRunning\":";
  json += otaRunning ? "true" : "false";
  json += "}";
  server.send(200, "application/json", json);
}
void handleTriggerUpdate() {
  if (!updateAvailable) {
    server.send(400, "text/plain", "No update available");
    return;
  }
  if (otaRunning || updateInProgress) {
    server.send(409, "text/plain", "Update already in progress");
    return;
  }
  server.send(200, "text/plain", "Update started (secure)");
  startSecureOta(false);
}
void handleUpload() {
  static size_t total = 0;
  static mbedtls_sha256_context sha256_ctx;
  static bool hashInitialized = false;
  static String expectedHash = "";
  HTTPUpload& upload = server.upload();
  if (upload.status == UPLOAD_FILE_START) {
    total = 0;
    hashInitialized = false;
    expectedHash = "";
    uploadOk = false;
    uploadMsg = "in progress";
    String provided = server.arg("hash");
    provided.trim();
    provided.toLowerCase();
    if (provided.length() == 64) {
      bool allHex = true;
      for (size_t i = 0; i < provided.length(); i++) {
        char c = provided.charAt(i);
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
          allHex = false;
          break;
        }
      }
      if (allHex) expectedHash = provided;
    }
    if (expectedHash.isEmpty()) {
      LOG_WARN("Manual upload: no valid hash provided â€” integrity NOT verified");
    }
    if (!Update.begin(UPDATE_SIZE_UNKNOWN)) {
      uploadMsg = String("Update.begin failed: ") + Update.errorString();
      LOG_ERROR("%s", uploadMsg.c_str());
      return;
    }
    mbedtls_sha256_init(&sha256_ctx);
    mbedtls_sha256_starts(&sha256_ctx, 0);
    hashInitialized = true;
  } else if (upload.status == UPLOAD_FILE_WRITE) {
    if (Update.write(upload.buf, upload.currentSize) != upload.currentSize) {
      LOG_ERROR("Update.write failed");
    }
    if (hashInitialized) {
      mbedtls_sha256_update(&sha256_ctx, upload.buf, upload.currentSize);
    }
    total += upload.currentSize;
  } else if (upload.status == UPLOAD_FILE_END) {
    if (hashInitialized) {
      uint8_t hash[32];
      char hex[65];
      mbedtls_sha256_finish(&sha256_ctx, hash);
      mbedtls_sha256_free(&sha256_ctx);
      for (int i = 0; i < 32; i++) {
        sprintf(hex + i * 2, "%02x", hash[i]);
      }
      String computedHash = String(hex);
      if (!expectedHash.isEmpty()) {
        if (computedHash != expectedHash) {
          Update.abort();
          uploadMsg = "âŒ HASH MISMATCH - firmware rejected for security!";
          LOG_ERROR("Hash mismatch: got %s, expected %s",
                    computedHash.c_str(), expectedHash.c_str());
          return;
        }
        LOG_SUCCESS("âœ… Hash verified: %s", computedHash.c_str());
      } else {
        LOG_WARN("âš ï¸ No hash supplied â€” computed SHA-256: %s", computedHash.c_str());
      }
    }
    if (Update.end()) {
      uploadOk = true;
      uploadMsg = String("Update success (") + total + " bytes). Rebooting...";
      LOG_SUCCESS("Firmware update successful!");
    } else {
      uploadMsg = String("Update.end failed: ") + Update.errorString();
      LOG_ERROR("%s", uploadMsg.c_str());
    }
  }
}
bool checkRateLimit(uint8_t clientId) {
  unsigned long now = millis();
  if (now - rateLimit.lastRequest[clientId] > REQ_LIMIT_WINDOW) {
    rateLimit.requestCount[clientId] = 0;
  }
  rateLimit.lastRequest[clientId] = now;
  return ++rateLimit.requestCount[clientId] <= MAX_REQS_PER_WINDOW;
}
void handleMove() {
  uint32_t id = server.arg("id").length() ? (uint32_t)strtoul(server.arg("id").c_str(), nullptr, 10) : 0;
  if (!checkRateLimit(getClientRemotePort(server.client()))) {
    recordAck("move", "rate_limited", id);
    server.send(429, "text/plain", "Rate limited");
    return;
  }
  int dx = clamp(server.arg("dx").toInt(), -127, 127);
  int dy = clamp(server.arg("dy").toInt(), -127, 127);
  Mouse.move(dx, dy, 0);
  noteActivity();
  recordAck("move", "executed", id);
  server.send(200, "text/plain", "OK");
}
void handleClick() {
  uint32_t id = server.arg("id").length() ? (uint32_t)strtoul(server.arg("id").c_str(), nullptr, 10) : 0;
  String btn = server.arg("btn");
  if (btn == "right") {
    Mouse.click(MOUSE_RIGHT);
    LOG_INFO("Mouse click right");
  } else if (btn == "middle") {
    Mouse.click(MOUSE_MIDDLE);
    LOG_INFO("Mouse click middle");
  } else {
    Mouse.click(MOUSE_LEFT);
    LOG_INFO("Mouse click left");
  }
  noteActivity();
  recordAck("click", "executed", id);
  server.send(200, "text/plain", "OK");
}
void handleDoubleClick() {
  String btn = server.arg("btn");
  if (btn == "right") {
    Mouse.click(MOUSE_RIGHT);
    delay(50);
    Mouse.click(MOUSE_RIGHT);
    LOG_INFO("Mouse double click right");
  } else {
    Mouse.click(MOUSE_LEFT);
    delay(50);
    Mouse.click(MOUSE_LEFT);
    LOG_INFO("Mouse double click left");
  }
  server.send(200, "text/plain", "OK");
}
void handleDown() {
  uint32_t id = server.arg("id").length() ? (uint32_t)strtoul(server.arg("id").c_str(), nullptr, 10) : 0;
  String btn = server.arg("btn");
  if (btn == "right") {
    Mouse.press(MOUSE_RIGHT);
    heldMouseR = true;
    LOG_INFO("Mouse press right");
  } else if (btn == "middle") {
    Mouse.press(MOUSE_MIDDLE);
    heldMouseM = true;
    LOG_INFO("Mouse press middle");
  } else {
    Mouse.press(MOUSE_LEFT);
    heldMouseL = true;
    LOG_INFO("Mouse press left");
  }
  heldSinceMs = millis();
  noteActivity();
  recordAck("down", "executed", id);
  server.send(200, "text/plain", "OK");
}
void handleUp() {
  uint32_t id = server.arg("id").length() ? (uint32_t)strtoul(server.arg("id").c_str(), nullptr, 10) : 0;
  String btn = server.arg("btn");
  if (btn == "right") {
    Mouse.release(MOUSE_RIGHT);
    heldMouseR = false;
    LOG_INFO("Mouse release right");
  } else if (btn == "middle") {
    Mouse.release(MOUSE_MIDDLE);
    heldMouseM = false;
    LOG_INFO("Mouse release middle");
  } else {
    Mouse.release(MOUSE_LEFT);
    heldMouseL = false;
    LOG_INFO("Mouse release left");
  }
  noteActivity();
  recordAck("up", "executed", id);
  server.send(200, "text/plain", "OK");
}
void handleWheel() {
  uint32_t id = server.arg("id").length() ? (uint32_t)strtoul(server.arg("id").c_str(), nullptr, 10) : 0;
  int delta = clamp(server.arg("delta").toInt(), -127, 127);
  Mouse.move(0, 0, delta);
  LOG_INFO("Mouse wheel delta=%d", delta);
  noteActivity();
  recordAck("wheel", "executed", id);
  server.send(200, "text/plain", "OK");
}
void handleSetSensitivity() {
  float val = server.arg("value").toFloat();
  sensitivity = constrain(val, 0.1f, 10.0f);
  saveSettings();
  LOG_INFO("Sensitivity set to %.1f", sensitivity);
  server.send(200, "text/plain", "OK");
}
void handleSetRepeatInterval() {
  int val = server.arg("value").toInt();
  repeatInterval = constrain(val, 20, 1000);
  saveSettings();
  LOG_INFO("Repeat interval set to %d ms", repeatInterval);
  server.send(200, "text/plain", "OK");
}
void handleSetLegacyMode() {
  legacyMode = server.arg("value").toInt() == 1;
  saveSettings();
  LOG_INFO("Legacy mode set to %d", legacyMode);
  server.send(200, "text/plain", "OK");
}
void handleSetBootProtocol() {
  bootProtocolMode = server.arg("value").toInt() == 1;
  saveSettings();
  LOG_INFO("Boot protocol mode set to %d", bootProtocolMode);
  server.send(200, "text/plain", "OK");
}
void handleSetGyro() {
  gyroEnabled = server.arg("value").toInt() == 1;
  saveSettings();
  LOG_INFO("Gyro mouse control set to %d", gyroEnabled);
  server.send(200, "text/plain", "OK");
}
void handleSetBleMode() {
  bool want = server.arg("value").toInt() == 1;
  bleOnlyMode = want;
  saveSettings();
  LOG_INFO("BLE-only mode set to %d -> rebooting into %s", want, want ? "BLE" : "Wi-Fi");
  server.send(200, "text/plain", "OK");
  delay(300);
  ESP.restart();
}
void handleResetSettings() {
  // Restore firmware default settings: wipe the 'settings' NVS namespace and reboot. This returns
  // every tunable (sensitivity, repeat, legacy, bootproto, gyro, txpwr, psave, ntp, mdns) AND the
  // transport mode (bleonly) to the compiled firmware defaults.
  LOG_INFO("Factory reset: clearing settings NVS -> firmware defaults");
  preferences.begin("settings", false);
  bool keepBle = preferences.getBool("bleonly", false);
  preferences.clear();
  preferences.putBool("bleonly", keepBle);
  preferences.end();
  server.send(200, "text/plain", "OK");
  delay(300);
  ESP.restart();
}
void handleSetTxPower() {
  int val = server.arg("value").toInt();
  txPower = constrain(val, 0, 20);
  saveSettings();
  applyTxPower();
  LOG_INFO("TX power set to %d dBm", txPower);
  server.send(200, "text/plain", "OK");
}
void handleSetPowerSave() {
  powerSaveEnabled = server.arg("value").toInt() == 1;
  saveSettings();
  applyPowerSave();
  LOG_INFO("Power save set to %d", powerSaveEnabled);
  server.send(200, "text/plain", "OK");
}
// Shared consumer-control name -> usage lookup (used by HTTP /consumer and the BLE transport).
bool lookupConsumerUsage(const String& key, uint16_t& usage) {
  if (key == "VOLUME_UP") usage = CONSUMER_VOLUME_INCREMENT;
  else if (key == "VOLUME_DOWN") usage = CONSUMER_VOLUME_DECREMENT;
  else if (key == "MUTE") usage = CONSUMER_MUTE;
  else if (key == "CHANNEL_UP") usage = CONSUMER_CHANNEL_INCREMENT;
  else if (key == "CHANNEL_DOWN") usage = CONSUMER_CHANNEL_DECREMENT;
  else if (key == "POWER") usage = CONSUMER_POWER;
  else if (key == "INPUT_MENU") usage = CONSUMER_INPUT_MENU;
  else if (key == "INPUT_SELECT") usage = CONSUMER_INPUT_SELECT;
  else if (key == "AV_LIST") usage = CONSUMER_AV_LIST;
  else if (key == "BACK") usage = CONSUMER_AC_BACK;
  else if (key == "EXIT") usage = CONSUMER_AC_EXIT;
  else if (key == "HOME") usage = CONSUMER_HOME;
  else if (key == "PLAY") usage = CONSUMER_PLAY;
  else if (key == "PAUSE") usage = CONSUMER_PAUSE;
  else if (key == "STOP") usage = CONSUMER_STOP;
  else if (key == "FAST_FORWARD") usage = CONSUMER_FAST_FORWARD;
  else if (key == "REWIND") usage = CONSUMER_REWIND;
  else if (key == "NEXT") usage = CONSUMER_NEXT_TRACK;
  else if (key == "PREV") usage = CONSUMER_PREV_TRACK;
  else if (key == "RECORD") usage = CONSUMER_RECORD;
  else if (key == "EJECT") usage = CONSUMER_EJECT;
  else if (key == "SEARCH") usage = CONSUMER_AC_SEARCH;
  else if (key == "INFO") usage = CONSUMER_AC_PROPERTIES;
  else if (key == "FAVORITES") usage = CONSUMER_AC_BOOKMARKS;
  else if (key == "RED") usage = CONSUMER_RED;
  else if (key == "GREEN") usage = CONSUMER_GREEN;
  else if (key == "YELLOW") usage = CONSUMER_YELLOW;
  else if (key == "BLUE") usage = CONSUMER_BLUE;
  else if (key == "UP") usage = CONSUMER_UP;
  else if (key == "DOWN") usage = CONSUMER_DOWN;
  else if (key == "LEFT") usage = CONSUMER_LEFT;
  else if (key == "RIGHT") usage = CONSUMER_RIGHT;
  else if (key == "OK") usage = CONSUMER_OK;
  else return false;
  return true;
}
void handleConsumer() {
  uint32_t id = server.arg("id").length() ? (uint32_t)strtoul(server.arg("id").c_str(), nullptr, 10) : 0;
  String key = server.arg("key");
  uint16_t usage = 0;
  if (!lookupConsumerUsage(key, usage)) {
    LOG_WARN("Unknown consumer key: %s", key.c_str());
    recordAck("consumer", "rejected", id);
    server.send(400, "text/plain", "Invalid key");
    return;
  }
  ConsumerControl.press(usage);
  delay(20);
  ConsumerControl.release();
  LOG_INFO("Consumer: %s", key.c_str());
  noteActivity();
  recordAck("consumer", "executed", id);
  server.send(200, "text/plain", "OK");
}
void handleType() {
  uint32_t id = server.arg("id").length() ? (uint32_t)strtoul(server.arg("id").c_str(), nullptr, 10) : 0;
  String text = server.arg("text");
  String asciiText;
  asciiText.reserve(text.length());
  for (size_t i = 0; i < text.length(); i++) {
    char c = text.charAt(i);
    if (c >= 32 && c <= 126) asciiText += c;
  }
  LOG_INFO("Typing text: %s", asciiText.c_str());
  applyModifiers();
  for (size_t i = 0; i < asciiText.length(); i++) {
    char c = asciiText.charAt(i);
    Keyboard.press((uint8_t)c);
    delay(legacyMode ? 10 : 5);
    Keyboard.release((uint8_t)c);
    if (bootProtocolMode) {
      Keyboard.releaseAll();
      delay(5);
    }
    if (!legacyMode) delay(5);
  }
  noteActivity();
  recordAck("type", "executed", id);
  server.send(200, "text/plain", "OK");
}
void handleKeyTap() {
  uint32_t id = server.arg("id").length() ? (uint32_t)strtoul(server.arg("id").c_str(), nullptr, 10) : 0;
  String key = server.arg("key");
  uint8_t code = keyNameToCode(key);
  if (code != 0) {
    sendKeyTap(code);
    LOG_INFO("Key tap request: %s (0x%02X)", key.c_str(), code);
    noteActivity();
    recordAck("key", "executed", id);
    server.send(200, "text/plain", "OK");
  } else {
    LOG_WARN("Unknown key: %s", key.c_str());
    recordAck("key", "rejected", id);
    server.send(400, "application/json", "{\"error\":\"unknown key\"}");
  }
}
void handleKeyDown() {
  uint32_t id = server.arg("id").length() ? (uint32_t)strtoul(server.arg("id").c_str(), nullptr, 10) : 0;
  String key = server.arg("key");
  uint8_t code = keyNameToCode(key);
  if (code == 0) {
    LOG_WARN("Unknown key down: %s", key.c_str());
    recordAck("key_down", "rejected", id);
    server.send(400, "application/json", "{\"error\":\"unknown key\"}");
    return;
  }
  if (isModifierCode(code)) modifierHeldDown(code);
  else {
    applyModifiers();
    Keyboard.press(code);
    if (heldKeyCount < 255) heldKeyCount++;
  }
  heldSinceMs = millis();
  LOG_INFO("Key down: %s (0x%02X)", key.c_str(), code);
  noteActivity();
  recordAck("key_down", "executed", id);
  server.send(200, "text/plain", "OK");
}
void handleKeyUp() {
  uint32_t id = server.arg("id").length() ? (uint32_t)strtoul(server.arg("id").c_str(), nullptr, 10) : 0;
  String key = server.arg("key");
  uint8_t code = keyNameToCode(key);
  if (code == 0) {
    LOG_WARN("Unknown key up: %s", key.c_str());
    recordAck("key_up", "rejected", id);
    server.send(400, "application/json", "{\"error\":\"unknown key\"}");
    return;
  }
  if (isModifierCode(code)) modifierHeldUp(code);
  else {
    Keyboard.release(code);
    applyModifiers();
    if (heldKeyCount > 0) heldKeyCount--;
  }
  LOG_INFO("Key up: %s (0x%02X)", key.c_str(), code);
  noteActivity();
  recordAck("key_up", "executed", id);
  server.send(200, "text/plain", "OK");
}
void handleToggleModifier() {
  uint32_t id = server.arg("id").length() ? (uint32_t)strtoul(server.arg("id").c_str(), nullptr, 10) : 0;
  String mod = server.arg("mod");
  if (!toggleModifier(mod)) {
    recordAck("toggle_modifier", "rejected", id);
    server.send(400, "text/plain", "Invalid modifier");
    return;
  }
  noteActivity();
  recordAck("toggle_modifier", "executed", id);
  server.send(200, "text/plain", "OK");
}
void handleResetModifiers() {
  uint32_t id = server.arg("id").length() ? (uint32_t)strtoul(server.arg("id").c_str(), nullptr, 10) : 0;
  releaseAllModifiers();
  heldKeyCount = 0;
  heldMouseL = heldMouseR = heldMouseM = false;
  noteActivity();
  recordAck("reset_modifiers", "executed", id);
  server.send(200, "text/plain", "OK");
}
void setSTAErrorFromStatus() {
  wl_status_t status = WiFi.status();
  switch (status) {
    case WL_NO_SSID_AVAIL: sta_error = "SSID not found"; break;
    case WL_CONNECT_FAILED: sta_error = "Connection failed"; break;
#ifdef WL_WRONG_PASSWORD
    case WL_WRONG_PASSWORD: sta_error = "Wrong password"; break;
#endif
    case WL_IDLE_STATUS: sta_error = "Idle"; break;
    case WL_DISCONNECTED: sta_error = "Disconnected"; break;
#ifdef WL_CONNECTION_LOST
    case WL_CONNECTION_LOST: sta_error = "Connection lost"; break;
#endif
    default: sta_error = "Unknown error"; break;
  }
}
void updateSTAStatus(bool logStatus = false) {
  if (WiFi.status() == WL_CONNECTED) {
    String currentIP = WiFi.localIP().toString();
    String currentSSID = WiFi.SSID();
    bool changed = sta_status != "Connected" || sta_ip != currentIP || sta_ssid != currentSSID;
    sta_status = "Connected";
    sta_ip = currentIP;
    sta_ssid = currentSSID;
    sta_error = "";
    connecting = false;
    retryPending = false;
    sta_retry_count = 0;
    if (logStatus || changed) LOG_SUCCESS("STA connected to %s, IP %s", sta_ssid.c_str(), sta_ip.c_str());
    return;
  }
  sta_ip = "";
  sta_ssid = "";
  if (connecting) {
    sta_status = "Connecting...";
    setSTAErrorFromStatus();
    if (millis() - connectStartTime > CONNECT_TIMEOUT) sta_error = "Connection timeout";
  } else if (retryPending) {
    sta_status = "Retrying...";
    sta_error = "Retry scheduled";
  } else {
    sta_status = "Disconnected";
    setSTAErrorFromStatus();
  }
  if (logStatus) LOG_WARN("STA status: %s, error: %s", sta_status.c_str(), sta_error.c_str());
}
void WiFiEvent(WiFiEvent_t event) {
  switch (event) {
    case ARDUINO_EVENT_WIFI_STA_CONNECTED:
      if (connecting) {
        sta_status = "Connecting...";
        sta_error = "Connected, waiting for IP...";
      }
      LOG_INFO("STA connected to AP, waiting for IP");
      break;
    case ARDUINO_EVENT_WIFI_STA_GOT_IP:
      {
        staSaveChannel = true;
        preferences.begin("wifi", false);
        preferences.putInt("lastChan", WiFi.channel());
        preferences.end();
        updateSTAStatus(true);
        break;
      }
    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
      if (!retryPending) {
        if (connecting) sta_status = "Connecting...";
        else sta_status = "Disconnected";
        setSTAErrorFromStatus();
      }
      LOG_WARN("STA disconnected: %s", sta_error.c_str());
      break;
    default: break;
  }
}
bool parseBSSID(const String& text, uint8_t out[6]) {
  if (text.length() != 17) return false;
  unsigned int b[6];
  if (sscanf(text.c_str(), "%2x:%2x:%2x:%2x:%2x:%2x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6) return false;
  for (int i = 0; i < 6; i++) {
    if (b[i] > 255) return false;
    out[i] = (uint8_t)b[i];
  }
  return true;
}
void connectSTA(String ssid, String password, bool hidden, String bssid_str, bool resetRetries) {
  if (ssid.isEmpty()) {
    LOG_ERROR("connectSTA: empty SSID");
    return;
  }
  if (WiFi.status() == WL_CONNECTED || connecting) return;
  if (resetRetries) {
    sta_retry_count = 0;
    retryPending = false;
  }
  if (WiFi.scanComplete() == WIFI_SCAN_RUNNING) {
    unsigned long t0 = millis();
    while (WiFi.scanComplete() == WIFI_SCAN_RUNNING && millis() - t0 < 6000) delay(50);
  }
  WiFi.scanDelete();
  scanInProgress = false;
  int targetChannel = 0;
  if (hidden && !bssid_str.isEmpty()) {
    uint8_t bssid[6];
    if (parseBSSID(bssid_str, bssid)) {
      int n = WiFi.scanNetworks(false, true);
      for (int i = 0; i < n; i++) {
        if (WiFi.BSSIDstr(i).equalsIgnoreCase(bssid_str)) {
          targetChannel = WiFi.channel(i);
          break;
        }
      }
      WiFi.scanDelete();
      LOG_INFO("Hidden net scan: channel=%d for BSSID=%s", targetChannel, bssid_str.c_str());
    }
  }
  WiFi.disconnect();
  delay(50);
  WiFi.mode(WIFI_AP_STA);
  WiFi.setAutoReconnect(false);
  preferences.begin("wifi", false);
  preferences.putString("ssid", ssid);
  preferences.putString("pass", password);
  preferences.putBool("hidden", hidden);
  preferences.putString("bssid", hidden ? bssid_str : "");
  preferences.putInt("chan", targetChannel);
  preferences.end();
  connecting = true;
  retryPending = false;
  connectStartTime = millis();
  lastRetryTime = millis();
  sta_error = "Connecting...";
  sta_status = "Connecting...";
  sta_ip = "";
  sta_ssid = "";
  LOG_INFO("Connecting STA: %s ch=%d hidden=%d bssid=%s attempt=%d",
           ssid.c_str(), targetChannel, hidden, bssid_str.c_str(), sta_retry_count + 1);
  if (targetChannel == 0 && hidden && !bssid_str.isEmpty()) {
    preferences.begin("wifi", true);
    int savedChan = preferences.getInt("lastChan", 0);
    preferences.end();
    targetChannel = savedChan > 0 ? savedChan : 6;
    LOG_WARN("Hidden net scan missed; trying ch=%d", targetChannel);
  }
  if (targetChannel > 0 && !bssid_str.isEmpty()) {
    uint8_t bssid[6];
    parseBSSID(bssid_str, bssid);
    LOG_INFO("connectSTA: using ch=%d hidden=%d bssid=%s", targetChannel, hidden, bssid_str.c_str());
    WiFi.begin(ssid.c_str(), password.c_str(), targetChannel, bssid, true);
  } else {
    LOG_INFO("connectSTA: using ch=%d hidden=%d bssid=%s", targetChannel, hidden, bssid_str.c_str());
    WiFi.begin(ssid.c_str(), password.c_str());
  }
}
void loadSTAConfig() {
  preferences.begin("wifi", true);
  String ssid = preferences.getString("ssid", "");
  String pass = preferences.getString("pass", "");
  bool hidden = preferences.getBool("hidden", false);
  String bssid = preferences.getString("bssid", "");
  preferences.end();
  if (!ssid.isEmpty()) {
    LOG_INFO("Loading saved STA config: %s", ssid.c_str());
    connectSTA(ssid, pass, hidden, bssid, true);
  } else LOG_INFO("No saved STA config found");
}
void disconnectSTA() {
  releaseAllModifiers();
  releaseMouseButtons();
  releaseHeldKeys();
  retryPending = false;
  connecting = false;
  sta_retry_count = 0;
  scanInProgress = false;
  if (WiFi.scanComplete() >= 0) WiFi.scanDelete();
  WiFi.disconnect();
  WiFi.mode(WIFI_AP);
  sta_status = "Disconnected";
  sta_ip = "";
  sta_ssid = "";
  sta_error = "Disconnected";
  LOG_INFO("STA disconnected manually");
}
void forgetSTA() {
  preferences.begin("wifi", false);
  preferences.clear();
  preferences.end();
  disconnectSTA();
  LOG_INFO("STA credentials forgotten");
}
void handleSTAStatus() {
  updateSTAStatus(false);
  String json = "{";
  json += "\"connected\":";
  json += (WiFi.status() == WL_CONNECTED ? "true" : "false");
  json += ",\"ssid\":\"";
  json += jsonEscape(sta_ssid);
  json += "\"";
  json += ",\"ip\":\"";
  json += jsonEscape(sta_ip);
  json += "\"";
  json += ",\"status\":\"";
  json += jsonEscape(sta_status);
  json += "\"";
  json += ",\"error\":\"";
  json += jsonEscape(sta_error);
  json += "\"";
  json += "}";
  server.send(200, "application/json", json);
}
void handleSTAScan() {
  if (connecting) {
    server.send(409, "application/json", "{\"error\":\"Cannot scan while connecting\"}");
    return;
  }
  int n = WiFi.scanComplete();
  if (n == WIFI_SCAN_RUNNING) {
    scanInProgress = true;
    server.send(200, "application/json", "{\"scanning\":true}");
    return;
  }
  if (n == WIFI_SCAN_FAILED) {
    if (scanInProgress) {
      scanInProgress = false;
      LOG_ERROR("WiFi scan failed");
      server.send(503, "application/json", "{\"error\":\"WiFi scan failed\"}");
      return;
    }
    WiFi.mode(WIFI_AP_STA);
    LOG_INFO("Starting WiFi scan...");
    scanInProgress = true;
    if (WiFi.scanNetworks(true, true) == WIFI_SCAN_FAILED) {
      scanInProgress = false;
      LOG_ERROR("Failed to start WiFi scan");
      server.send(503, "application/json", "{\"error\":\"WiFi scan failed to start\"}");
      return;
    }
    server.send(200, "application/json", "{\"scanning\":true}");
    return;
  }
  if (n >= 0) {
    String json = "[";
    json.reserve((size_t)n * 130 + 4);
    for (int i = 0; i < n; i++) {
      if (i > 0) json += ",";
      String ssid = WiFi.SSID(i);
      String bssid = WiFi.BSSIDstr(i);
      int rssi = WiFi.RSSI(i);
      wifi_auth_mode_t encryption = WiFi.encryptionType(i);
      String encType;
      switch (encryption) {
        case WIFI_AUTH_OPEN: encType = "Open"; break;
        case WIFI_AUTH_WEP: encType = "WEP"; break;
        case WIFI_AUTH_WPA_PSK: encType = "WPA"; break;
        case WIFI_AUTH_WPA2_PSK: encType = "WPA2"; break;
        case WIFI_AUTH_WPA_WPA2_PSK: encType = "WPA/WPA2"; break;
        case WIFI_AUTH_WPA2_ENTERPRISE: encType = "WPA2-Enterprise"; break;
#ifdef WIFI_AUTH_WPA3_PSK
        case WIFI_AUTH_WPA3_PSK: encType = "WPA3"; break;
#endif
#ifdef WIFI_AUTH_WPA2_WPA3_PSK
        case WIFI_AUTH_WPA2_WPA3_PSK: encType = "WPA2/WPA3"; break;
#endif
        default: encType = "Unknown"; break;
      }
      json += "{\"ssid\":\"";
      json += jsonEscape(ssid);
      json += "\",\"rssi\":";
      json += String(rssi);
      json += ",\"encryption\":";
      json += String((int)encryption);
      json += ",\"bssid\":\"";
      json += jsonEscape(bssid);
      json += "\",\"encryption_str\":\"";
      json += jsonEscape(encType);
      json += "\"}";
    }
    json += "]";
    LOG_INFO("WiFi scan completed, %d networks found", n);
    scanInProgress = false;
    WiFi.scanDelete();
    server.send(200, "application/json", json);
    return;
  }
  scanInProgress = false;
  LOG_ERROR("Unexpected WiFi scan state: %d", n);
  server.send(500, "application/json", "{\"error\":\"Unexpected scan state\"}");
}
void handleSTAConnect() {
  String ssid = server.arg("ssid");
  String password = server.arg("pass");
  bool hidden = server.arg("hidden") == "1" || server.arg("hidden") == "true";
  String bssid = server.arg("bssid");
  ssid.trim();
  bssid.trim();
  if (ssid.isEmpty()) {
    LOG_ERROR("STA connect called with empty SSID");
    server.send(400, "text/plain", "SSID required");
    return;
  }
  if (connecting || WiFi.status() == WL_CONNECTED) {
    server.send(409, "text/plain", "STA already connected or connecting");
    return;
  }
  if (hidden && !bssid.isEmpty()) {
    uint8_t temp[6];
    if (!parseBSSID(bssid, temp)) {
      server.send(400, "text/plain", "Invalid BSSID");
      return;
    }
  }
  LOG_INFO("STA connect request: ssid=%s, hidden=%d, bssid=%s", ssid.c_str(), hidden, bssid.c_str());
  connectSTA(ssid, password, hidden, bssid, true);
  server.send(200, "text/plain", "OK");
}
void handleSTADisconnect() {
  LOG_INFO("STA disconnect request");
  disconnectSTA();
  server.send(200, "text/plain", "OK");
}
void handleSTAForget() {
  LOG_INFO("STA forget request");
  forgetSTA();
  server.send(200, "text/plain", "OK");
}
void handleLogs() {
  String json = "[";
  int start = (logHead - logCount + MAX_LOG_ENTRIES) % MAX_LOG_ENTRIES;
  for (int i = 0; i < logCount; i++) {
    int idx = (start + i) % MAX_LOG_ENTRIES;
    if (i) json += ",";
    json += "{";
    json += "\"timestamp\":";
    json += String(logBuffer[idx].timestamp);
    json += ",\"level\":\"";
    json += jsonEscape(String(logBuffer[idx].level));
    json += "\"";
    json += ",\"message\":\"";
    json += jsonEscape(String(logBuffer[idx].message));
    json += "\"";
    json += "}";
  }
  json += "]";
  server.send(200, "application/json", json);
}
const uint8_t HID_KP_NUMLOCK = 0x53;
const uint8_t HID_KP_SLASH = 0x54;
const uint8_t HID_KP_STAR = 0x55;
const uint8_t HID_KP_MINUS = 0x56;
const uint8_t HID_KP_PLUS = 0x57;
const uint8_t HID_KP_ENTER = 0x58;
const uint8_t HID_KP_1 = 0x59;
const uint8_t HID_KP_2 = 0x5A;
const uint8_t HID_KP_3 = 0x5B;
const uint8_t HID_KP_4 = 0x5C;
const uint8_t HID_KP_5 = 0x5D;
const uint8_t HID_KP_6 = 0x5E;
const uint8_t HID_KP_7 = 0x5F;
const uint8_t HID_KP_8 = 0x60;
const uint8_t HID_KP_9 = 0x61;
const uint8_t HID_KP_0 = 0x62;
const uint8_t HID_KP_DOT = 0x63;
uint8_t keyNameToCode(const String& key) {
  String k = key;
  k.trim();
  String orig = k;   // v12.2.1: preserve original case for single-character keys
  k.toUpperCase();
  if (k == "ENTER") return KEY_RETURN;
  if (k == "BACKSPACE") return KEY_BACKSPACE;
  if (k == "TAB") return KEY_TAB;
  if (k == "SPACE") return ' ';
  if (k == "ESC") return KEY_ESC;
  if (k == "DELETE") return KEY_DELETE;
  if (k == "CAPSLOCK") return KEY_CAPS_LOCK;
  if (k == "UP") return KEY_UP_ARROW;
  if (k == "DOWN") return KEY_DOWN_ARROW;
  if (k == "LEFT") return KEY_LEFT_ARROW;
  if (k == "RIGHT") return KEY_RIGHT_ARROW;
  if (k == "HOME") return KEY_HOME;
  if (k == "END") return KEY_END;
  if (k == "PAGEUP") return KEY_PAGE_UP;
  if (k == "PAGEDOWN") return KEY_PAGE_DOWN;
  if (k == "INSERT") return KEY_INSERT;
  if (k == "F1") return KEY_F1;
  if (k == "F2") return KEY_F2;
  if (k == "F3") return KEY_F3;
  if (k == "F4") return KEY_F4;
  if (k == "F5") return KEY_F5;
  if (k == "F6") return KEY_F6;
  if (k == "F7") return KEY_F7;
  if (k == "F8") return KEY_F8;
  if (k == "F9") return KEY_F9;
  if (k == "F10") return KEY_F10;
  if (k == "F11") return KEY_F11;
  if (k == "F12") return KEY_F12;
  if (k == "PRTSC") return KEY_PRINT_SCREEN;
  if (k == "PSCREEN" || k == "PRINTSCREEN") return KEY_PRINT_SCREEN;
  if (k == "SCRLK" || k == "SCRLLK" || k == "SCROLLLOCK" || k == "SCROLL_LOCK") return KEY_SCROLL_LOCK;
  if (k == "PAUSE") return KEY_PAUSE;
  if (k == "NUMLOCK") return HID_KP_NUMLOCK;
  if (k == "MENU") return KEY_MENU;
  if (k == "WINDOWS") return KEY_LEFT_GUI;
  if (k == "CTRL") return KEY_LEFT_CTRL;
  if (k == "ALT") return KEY_LEFT_ALT;
  if (k == "SHIFT") return KEY_LEFT_SHIFT;
  if (k == "KP_SLASH") return HID_KP_SLASH;
  if (k == "KP_ASTERISK") return HID_KP_STAR;
  if (k == "KP_MINUS") return HID_KP_MINUS;
  if (k == "KP_PLUS") return HID_KP_PLUS;
  if (k == "KP_ENTER") return HID_KP_ENTER;
  if (k == "KP_0") return HID_KP_0;
  if (k == "KP_1") return HID_KP_1;
  if (k == "KP_2") return HID_KP_2;
  if (k == "KP_3") return HID_KP_3;
  if (k == "KP_4") return HID_KP_4;
  if (k == "KP_5") return HID_KP_5;
  if (k == "KP_6") return HID_KP_6;
  if (k == "KP_7") return HID_KP_7;
  if (k == "KP_8") return HID_KP_8;
  if (k == "KP_9") return HID_KP_9;
  if (k == "KP_DOT") return HID_KP_DOT;
  // v12: tolerant aliases so alternate client spellings (Android app, web UI, third-party) resolve.
  if (k == "RETURN") return KEY_RETURN;
  if (k == "BS" || k == "BKSP" || k == "BACKSPACE") return KEY_BACKSPACE;
  if (k == "ESCAPE") return KEY_ESC;
  if (k == "DEL") return KEY_DELETE;
  if (k == "PGUP") return KEY_PAGE_UP;
  if (k == "PGDN") return KEY_PAGE_DOWN;
  if (k == "GUI" || k == "COMMAND" || k == "SUPER" || k == "META") return KEY_LEFT_GUI;
  if (k == "OPTION") return KEY_LEFT_ALT;
  if (k == "ARROWUP") return KEY_UP_ARROW;
  if (k == "ARROWDOWN") return KEY_DOWN_ARROW;
  if (k == "ARROWLEFT") return KEY_LEFT_ARROW;
  if (k == "ARROWRIGHT") return KEY_RIGHT_ARROW;
  if (k.length() == 1) return (uint8_t)orig.charAt(0);
  return 0;
}
void sendKeyTap(uint8_t keycode) {
  if (isModifierCode(keycode)) {
    modifierHeldDown(keycode);
    delay(legacyMode ? 40 : 20);
    modifierHeldUp(keycode);
  } else {
    applyModifiers();
    Keyboard.press(keycode);
    delay(legacyMode ? 40 : 20);
    Keyboard.release(keycode);
    if (bootProtocolMode) {
      Keyboard.releaseAll();
      delay(5);
    }
  }
  LOG_INFO("Key tap: 0x%02X", keycode);
}
void webSocketEvent(uint8_t num, WStype_t type, uint8_t* payload, size_t length) {
  if (type == WStype_TEXT) {
    if (length == 0 || length > MAX_WS_FRAME) {
      LOG_WARN("WebSocket frame invalid size: %zu bytes (limit %zu)", length, MAX_WS_FRAME);
      return;
    }
    unsigned long now = millis();
    if (now - wsRateLimit.lastFrame[num] > WS_RATE_WINDOW) {
      wsRateLimit.frameCount[num] = 0;
    }
    wsRateLimit.lastFrame[num] = now;
    if (++wsRateLimit.frameCount[num] > MAX_WS_FRAMES_PER_WINDOW) {
      LOG_WARN("WebSocket rate limit exceeded for client %u", num);
      return;
    }
    String msg;
    msg.reserve(length + 1);
    for (size_t i = 0; i < length; i++) {
      if (payload[i] >= 32 && payload[i] < 127) {
        msg += (char)payload[i];
      } else {
        LOG_WARN("WebSocket frame contains non-ASCII byte: 0x%02X", payload[i]);
        return;
      }
    }
    msg.trim();
    int dx = 0, dy = 0;
    if (sscanf(msg.c_str(), "{\"dx\":%d,\"dy\":%d}", &dx, &dy) == 2) {
      dx = clamp(dx, -127, 127);
      dy = clamp(dy, -127, 127);
      Mouse.move(dx, dy, 0);
      noteActivity();
      return;
    }
    int g = 0, gdx = 0, gdy = 0;
    if (sscanf(msg.c_str(), "{\"gyro\":%d,\"dx\":%d,\"dy\":%d}", &g, &gdx, &gdy) == 3) {
      gdx = clamp(gdx, -127, 127);
      gdy = clamp(gdy, -127, 127);
      Mouse.move(gdx, gdy, 0);
      noteActivity();
      return;
    }
    LOG_WARN("WebSocket unknown message format: %s", msg.c_str());
  } else if (type == WStype_CONNECTED) {
    LOG_INFO("WebSocket client connected, id=%u", num);
    wsRateLimit.lastFrame[num] = millis();
    wsRateLimit.frameCount[num] = 0;
  } else if (type == WStype_DISCONNECTED) {
    LOG_INFO("WebSocket client disconnected, id=%u", num);
    wsRateLimit.frameCount[num] = 0;
    // V11: a client that vanishes mid-interaction must not leave HID stuck.
    // Release any held mouse buttons / keys / modifiers for safety.
    if (heldMouseL || heldMouseR || heldMouseM || heldKeyCount > 0) {
      LOG_WARN("WebSocket disconnect with active holds -> forcing release");
      releaseMouseButtons();
      releaseHeldKeys();
      releaseAllModifiers();
      heldMouseL = heldMouseR = heldMouseM = false;
      heldKeyCount = 0;
    }
  }
}
int selectBestChannel() {
  WiFi.scanNetworks(true);
  int attempts = 0;
  while (WiFi.scanComplete() == WIFI_SCAN_RUNNING && attempts++ < 30) delay(100);
  int n = WiFi.scanComplete();
  if (n <= 0) {
    WiFi.scanDelete();
    return 1;
  }
  int channelCount[12] = { 0 };
  for (int i = 0; i < n; i++) {
    int ch = WiFi.channel(i);
    if (ch >= 1 && ch <= 11) channelCount[ch]++;
  }
  WiFi.scanDelete();
  int best = 1, minCount = channelCount[1];
  for (int ch = 2; ch <= 11; ch++) {
    if (channelCount[ch] < minCount) {
      minCount = channelCount[ch];
      best = ch;
    }
  }
  return best;
}
void checkIdleSleep() {
  if (otaRunning || updateInProgress) {
    if (idleSleepActive) {
      setCpuFrequencyMhz(240);
      applyPowerSave();
      idleSleepActive = false;
      LOG_INFO("Exited idle sleep (OTA/update active)");
    }
    return;
  }
  int apClients = WiFi.softAPgetStationNum();
  bool staActive = (WiFi.status() == WL_CONNECTED);
  bool clientActivity = (millis() - lastClientActivity < 60000);
  if (staActive) {
    if (idleSleepActive) {
      setCpuFrequencyMhz(240);
      applyPowerSave();
      idleSleepActive = false;
      LOG_INFO("Exited idle sleep (STA active)");
    }
    lastClientActivity = millis();
    return;
  }
  if (apClients > 0 || clientActivity) {
    if (idleSleepActive) {
      setCpuFrequencyMhz(240);
      applyPowerSave();
      idleSleepActive = false;
      LOG_INFO("Exited idle sleep (client active)");
    }
    if (apClients > 0) {
      lastClientActivity = millis();
    }
    return;
  }
  if (!idleSleepActive) {
    setCpuFrequencyMhz(80);
    esp_wifi_set_ps(WIFI_PS_MAX_MODEM);
    idleSleepActive = true;
    LOG_INFO("Entered idle sleep (no activity)");
  }
}
bool checkHardwareRequirements() {
  size_t flashSize = ESP.getFlashChipSize();
  LOG_INFO("Flash total: %u bytes (%.2f MB)", flashSize, flashSize / (1024.0 * 1024.0));
  if (flashSize < 4 * 1024 * 1024) {
    LOG_WARN("Total flash < 4 MB; OTA may fail");
    return false;
  }
  const esp_partition_t* otaPartition = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
  if (otaPartition == NULL) otaPartition = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_1, NULL);
  if (otaPartition == NULL) {
    LOG_ERROR("No OTA partition found");
    return false;
  }
  size_t otaSize = otaPartition->size;
  const size_t MIN_OTA_SIZE = (size_t)(1.5 * 1024 * 1024);
  if (otaSize < MIN_OTA_SIZE) {
    LOG_WARN("OTA partition only %.2f MB", otaSize / (1024.0 * 1024.0));
    return false;
  }
  LOG_INFO("Hardware check passed: OTA partition %.2f MB", otaSize / (1024.0 * 1024.0));
  return true;
}
void printCurrentAppPartition() {
  const esp_partition_t* running = esp_ota_get_running_partition();
  if (!running) return;
  LOG_INFO("Running partition: %s, size=%u bytes, addr=0x%08X",
           running->label, running->size, running->address);
}
void sendSSE(const String& event, const String& data) {
  if (sseClient && sseClient->connected()) {
    sseClient->print("event: " + event + "\ndata: " + data + "\n\n");
    sseClient->flush();
  }
}
// ---- V11 implementations ----
uint32_t nextCmdId() {
  if (cmdSeq == 0) cmdSeq = 1;  // id 0 reserved for "no id"
  return ++cmdSeq;
}
void recordAck(const String& cmd, const String& status, uint32_t id) {
  CmdAck& e = ackRing[ackHead];
  e.id = id;
  strncpy(e.cmd, cmd.c_str(), sizeof(e.cmd) - 1);
  e.cmd[sizeof(e.cmd) - 1] = '\0';
  strncpy(e.status, status.c_str(), sizeof(e.status) - 1);
  e.status[sizeof(e.status) - 1] = '\0';
  e.t = millis();
  ackHead = (ackHead + 1) % ACK_RING;
  ackVersion++;
  if (id > lastExecutedId) lastExecutedId = id;
  // Push acknowledgement to any SSE listener (modern UI). Legacy UI polls /cmd_status.
  sendSSE("ack", "{\"id\":" + String(id) + ",\"cmd\":\"" + jsonEscape(cmd) + "\",\"status\":\"" + jsonEscape(status) + "\"}");
  // Push acknowledgement to a connected BLE transport (V12.1). No-op when no BLE client.
  bleNotify("ack {\"id\":" + String(id) + ",\"cmd\":\"" + jsonEscape(cmd) + "\",\"status\":\"" + jsonEscape(status) + "\"}");
}
void noteActivity() {
  lastHidActivityMs = millis();
  lastClientActivity = millis();
}
bool usbHidReady() {
  // Truthful, board-side only: the TinyUSB device is "configured" once the host
  // (TV/PC) has enumerated it and set a configuration. This does NOT prove the
  // target acted on a keypress â€” only that HID reports can be delivered.
  refreshUsbState();
  return usbEnabledCache && usbConfiguredCache;
}
void refreshUsbState() {
  unsigned long now = millis();
  if (hidPollMs && (now - hidPollMs) < HID_POLL_MS) return;  // rate-limited
  hidPollMs = now;
#if SOC_USB_OTG_SUPPORTED
  // ESPUSB::operator bool() == (USB task started && TinyUSB device mounted by the host).
  // "mounted" is set in tud_mounted_cb (device configured) and cleared in tud_unmount_cb.
  usbConfiguredCache = (bool)USB;     // host has enumerated the HID composite
  usbEnabledCache = usbStartedFlag;   // USB.begin() was called at boot
#else
  usbEnabledCache = false;
  usbConfiguredCache = false;
#endif
}
void autoReleaseCheck() {
  // If the web layer is holding a key/button (e.g. client vanished mid-press)
  // and nothing new arrived, force a safe release so nothing stays stuck.
  bool holding = heldMouseL || heldMouseR || heldMouseM || heldKeyCount > 0;
  if (!holding) return;
  unsigned long now = millis();
  if (now - heldSinceMs > HOLD_WATCHDOG_MS && now - lastHidActivityMs > HOLD_WATCHDOG_MS) {
    LOG_WARN("Auto-release watchdog fired (stuck hold > %lu ms)", HOLD_WATCHDOG_MS);
    releaseMouseButtons();
    releaseHeldKeys();
    releaseAllModifiers();
    heldMouseL = heldMouseR = heldMouseM = false;
    heldKeyCount = 0;
  }
}
String buildHidStatusJson() {
  refreshUsbState();
  String j = "{";
  j += "\"firmware\":\"" + String(FW_VERSION_STR) + "\",";
  j += "\"usbEnabled\":" + String(usbEnabledCache ? 1 : 0) + ",";
  j += "\"usbConfigured\":" + String(usbConfiguredCache ? 1 : 0) + ",";
  j += "\"hidReady\":" + String((usbEnabledCache && usbConfiguredCache) ? 1 : 0) + ",";
  j += "\"heldKeys\":" + String((int)heldKeyCount) + ",";
  j += "\"heldMouse\":" + String((heldMouseL || heldMouseR || heldMouseM) ? 1 : 0) + ",";
  j += "\"lastCmdId\":" + String(lastExecutedId) + ",";
  j += "\"freeHeap\":" + String((unsigned long)ESP.getFreeHeap()) + ",";
  j += "\"uptimeMs\":" + String((unsigned long)millis());
  j += "}";
  return j;
}
void handleHidStatus() {
  server.send(200, "application/json", buildHidStatusJson());
}
void handleCmdStatus() {
  // Polling-friendly: return acks newer than ?since=<ackVersion>.
  uint32_t since = server.arg("since").length() ? (uint32_t)strtoul(server.arg("since").c_str(), nullptr, 10) : 0;
  String arr = "[";
  bool first = true;
  // Walk the ring oldest->newest.
  for (int i = 0; i < ACK_RING; i++) {
    int idx = (ackHead + i) % ACK_RING;
    const CmdAck& e = ackRing[idx];
    if (e.id == 0) continue;
    arr += (first ? "" : ",");
    first = false;
    arr += "{\"id\":" + String(e.id) + ",\"cmd\":\"" + String(e.cmd) + "\",\"status\":\"" + String(e.status) + "\"}";
  }
  arr += "]";
  String j = "{\"version\":" + String(ackVersion) + ",\"since\":" + String(since) + ",\"acks\":" + arr + "}";
  server.send(200, "application/json", j);
}
// ---- end V11 implementations ----

// ================= V12.1 BLE transport implementation =================
String buildSettingsJson() {
  String j = "{";
  j += "\"sens\":" + String(sensitivity, 2);
  j += ",\"repeat\":" + String(repeatInterval);
  j += ",\"legacy\":" + String(legacyMode ? 1 : 0);
  j += ",\"bootproto\":" + String(bootProtocolMode ? 1 : 0);
  j += ",\"gyro\":" + String(gyroEnabled ? 1 : 0);
  j += ",\"txpwr\":" + String(txPower);
  j += ",\"psave\":" + String(powerSaveEnabled ? 1 : 0);
  j += "}";
  return j;
}

void bleNotify(const String& line) {
  if (!gBleTxChar || gBleServer == nullptr || gBleServer->getConnectedCount() <= 0) return;
  String payload = line;
  payload += "\n";
  const char* p = payload.c_str();
  int total = payload.length();
  int off = 0;
  while (off < total) {
    int n = total - off;
    if (n > BLE_NOTIFY_CHUNK) n = BLE_NOTIFY_CHUNK;
    gBleTxChar->setValue((uint8_t*)(p + off), (uint16_t)n);
    gBleTxChar->notify();
    off += n;
    if (off < total) delay(3);
  }
}

class BleServerCb : public BLEServerCallbacks {
  void onConnect(BLEServer* s) override {
    gBleConnected = true;
    LOG_INFO("BLE client connected");
    noteActivity();
    // Multi-client: keep advertising while below the NimBLE connection ceiling so additional
    // centrals can join. Do NOT stop advertising on connect.
    if (s != nullptr && s->getConnectedCount() < 3) {
      BLEDevice::getAdvertising()->start();
    }
  }
  void onDisconnect(BLEServer* s) override {
    // getConnectedCount() is read AFTER this client has left, so it is the number of remaining peers.
    int remaining = (s != nullptr) ? s->getConnectedCount() : 0;
    LOG_INFO("BLE client disconnected -> remaining=%d", remaining);
    if (remaining == 0) {
      // Last peer gone: same safe-release behaviour as a WebSocket drop, then resume advertising.
      gBleConnected = false;
      releaseAllModifiers();
      heldKeyCount = 0;
      heldMouseL = heldMouseR = heldMouseM = false;
      // Do NOT call startAdvertising() here (NimBLE callback thread). Defer to loop() after the
      // controller has released the connection, so the board reliably becomes discoverable again.
      gBleAdvertisePending = true;
      gBleAdvertiseAtMs = millis() + 400;
    } else {
      // Other clients still connected: keep HID state and gBleConnected intact; just make sure a
      // replacement client can still join.
      if (remaining < 3) {
        BLEDevice::getAdvertising()->start();
      }
    }
  }
};

class BleRxCb : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic* c) override {
    if (!gBleCmdQueue) return;
    String v = c->getValue();
    if (v.length() == 0) return;
    if (v.length() > BLE_CMD_MAXLEN - 1) v = v.substring(0, BLE_CMD_MAXLEN - 1);
    BleCmdMsg m;
    memset(&m, 0, sizeof(m));
    memcpy(m.s, v.c_str(), v.length());
    m.s[BLE_CMD_MAXLEN - 1] = '\0';
    xQueueSend(gBleCmdQueue, &m, 0);
  }
};

void initBLE() {
  gBleCmdQueue = xQueueCreate(BLE_CMD_QUEUE_LEN, sizeof(BleCmdMsg));
  BLEDevice::init(BLE_DEV_NAME);
  // Low/normal transmit power (not the max P9/P12) per request.
  BLEDevice::setPower(ESP_PWR_LVL_N0);
  BLEDevice::setMTU(247);
  gBleServer = BLEDevice::createServer();
  gBleServer->setCallbacks(new BleServerCb());
  BLEService* svc = gBleServer->createService(BLE_SVC_UUID);
  BLECharacteristic* rx = svc->createCharacteristic(
      BLE_RX_UUID, BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_WRITE_NR);
  rx->setCallbacks(new BleRxCb());
  gBleTxChar = svc->createCharacteristic(BLE_TX_UUID, BLECharacteristic::PROPERTY_NOTIFY);
  gBleTxChar->addDescriptor(new BLE2902());
  svc->start();
  BLEAdvertising* adv = BLEDevice::getAdvertising();
  adv->addServiceUUID(BLE_SVC_UUID);
  adv->setScanResponse(true);
  adv->setMinPreferred(0x06);
  BLEDevice::startAdvertising();
  LOG_INFO("BLE GATT server started (name=%s, NUS service)", BLE_DEV_NAME);
}

// Parse a BLE command line and drive the same USB-HID primitives as the HTTP handlers.
void processBleCommand(String line) {
  line.trim();
  if (line.length() == 0) return;
  int sp = line.indexOf(' ');
  String cmd = (sp < 0) ? line : line.substring(0, sp);
  String rest = (sp < 0) ? String("") : line.substring(sp + 1);
  cmd.trim();

  // Tokenize args, extracting an optional id=NN token (not for `type`).
  uint32_t id = 0;
  String tokens[8];
  int ntok = 0;
  if (cmd != "type") {
    String tmp = rest;
    tmp.trim();
    while (tmp.length() && ntok < 8) {
      int s2 = tmp.indexOf(' ');
      String t = (s2 < 0) ? tmp : tmp.substring(0, s2);
      tmp = (s2 < 0) ? String("") : tmp.substring(s2 + 1);
      tmp.trim();
      if (t.startsWith("id=")) id = (uint32_t)strtoul(t.c_str() + 3, nullptr, 10);
      else tokens[ntok++] = t;
    }
  }

  if (cmd == "key") {
    if (ntok >= 1) {
      uint8_t c = keyNameToCode(tokens[0]);
      if (c) { sendKeyTap(c); noteActivity(); recordAck("key", "executed", id); }
      else recordAck("key", "rejected", id);
    }
  } else if (cmd == "keydown") {
    if (ntok >= 1) {
      uint8_t c = keyNameToCode(tokens[0]);
      if (c == 0) recordAck("key_down", "rejected", id);
      else {
        if (isModifierCode(c)) modifierHeldDown(c);
        else { applyModifiers(); Keyboard.press(c); if (heldKeyCount < 255) heldKeyCount++; }
        heldSinceMs = millis(); noteActivity(); recordAck("key_down", "executed", id);
      }
    }
  } else if (cmd == "keyup") {
    if (ntok >= 1) {
      uint8_t c = keyNameToCode(tokens[0]);
      if (c == 0) recordAck("key_up", "rejected", id);
      else {
        if (isModifierCode(c)) modifierHeldUp(c);
        else { Keyboard.release(c); applyModifiers(); if (heldKeyCount > 0) heldKeyCount--; }
        noteActivity(); recordAck("key_up", "executed", id);
      }
    }
  } else if (cmd == "mod") {
    if (ntok >= 1 && toggleModifier(tokens[0])) { noteActivity(); recordAck("toggle_modifier", "executed", id); }
    else recordAck("toggle_modifier", "rejected", id);
  } else if (cmd == "resetmod") {
    releaseAllModifiers(); heldKeyCount = 0; heldMouseL = heldMouseR = heldMouseM = false;
    noteActivity(); recordAck("reset_modifiers", "executed", id);
  } else if (cmd == "click") {
    String btn = ntok >= 1 ? tokens[0] : "left";
    if (btn == "right") Mouse.click(MOUSE_RIGHT);
    else if (btn == "middle") Mouse.click(MOUSE_MIDDLE);
    else Mouse.click(MOUSE_LEFT);
    noteActivity(); recordAck("click", "executed", id);
  } else if (cmd == "double") {
    String btn = ntok >= 1 ? tokens[0] : "left";
    if (btn == "right") { Mouse.click(MOUSE_RIGHT); delay(50); Mouse.click(MOUSE_RIGHT); }
    else { Mouse.click(MOUSE_LEFT); delay(50); Mouse.click(MOUSE_LEFT); }
    noteActivity(); recordAck("double", "executed", id);
  } else if (cmd == "mdown") {
    String btn = ntok >= 1 ? tokens[0] : "left";
    if (btn == "right") { Mouse.press(MOUSE_RIGHT); heldMouseR = true; }
    else if (btn == "middle") { Mouse.press(MOUSE_MIDDLE); heldMouseM = true; }
    else { Mouse.press(MOUSE_LEFT); heldMouseL = true; }
    heldSinceMs = millis(); noteActivity(); recordAck("down", "executed", id);
  } else if (cmd == "mup") {
    String btn = ntok >= 1 ? tokens[0] : "left";
    if (btn == "right") { Mouse.release(MOUSE_RIGHT); heldMouseR = false; }
    else if (btn == "middle") { Mouse.release(MOUSE_MIDDLE); heldMouseM = false; }
    else { Mouse.release(MOUSE_LEFT); heldMouseL = false; }
    noteActivity(); recordAck("up", "executed", id);
  } else if (cmd == "move") {
    if (ntok >= 2) {
      int dx = clamp(atoi(tokens[0].c_str()), -127, 127);
      int dy = clamp(atoi(tokens[1].c_str()), -127, 127);
      Mouse.move(dx, dy, 0); noteActivity(); recordAck("move", "executed", id);
    }
  } else if (cmd == "wheel") {
    if (ntok >= 1) { int d = clamp(atoi(tokens[0].c_str()), -127, 127); Mouse.move(0, 0, d); noteActivity(); recordAck("wheel", "executed", id); }
  } else if (cmd == "consumer") {
    uint16_t u = 0;
    if (ntok >= 1 && lookupConsumerUsage(tokens[0], u)) {
      ConsumerControl.press(u); delay(20); ConsumerControl.release();
      noteActivity(); recordAck("consumer", "executed", id);
    } else recordAck("consumer", "rejected", id);
  } else if (cmd == "type") {
    applyModifiers();
    for (size_t i = 0; i < rest.length(); i++) {
      char ch = rest.charAt(i);
      if (ch >= 32 && ch <= 126) { Keyboard.press((uint8_t)ch); delay(5); Keyboard.release((uint8_t)ch); }
    }
    noteActivity(); recordAck("type", "executed", 0);
  } else if (cmd == "status") {
    bleNotify("stat " + buildHidStatusJson());
  } else if (cmd == "getsettings") {
    bleNotify("set " + buildSettingsJson());
  } else if (cmd == "sens") {
    if (ntok >= 1) { sensitivity = constrain(atof(tokens[0].c_str()), 0.1f, 10.0f); saveSettings(); recordAck("set_sensitivity", "executed", id); }
  } else if (cmd == "repeat") {
    if (ntok >= 1) { repeatInterval = constrain(atoi(tokens[0].c_str()), 20, 1000); saveSettings(); recordAck("set_repeat", "executed", id); }
  } else if (cmd == "setmode") {
    if (ntok >= 1) {
      bool want = (tokens[0] == "ble" || tokens[0] == "1");
      bleOnlyMode = want;
      saveSettings();
      recordAck("set_mode", "executed", id);
      bleNotify("mode " + String(want ? "ble" : "wifi"));
      delay(300);
      ESP.restart();
    }
  } else if (cmd == "resetsettings") {
    preferences.begin("settings", false);
    bool keepBle = preferences.getBool("bleonly", false);
    preferences.clear();
    preferences.putBool("bleonly", keepBle);
    preferences.end();
    recordAck("reset_settings", "executed", id);
    bleNotify("reset ok");
    delay(300);
    ESP.restart();
  } else {
    recordAck("unknown", "rejected", id);
  }
}
// ================= end V12.1 BLE transport =================
void sendOtaLog(const String& msg) {
  otaLog += msg + "\n";
  if (otaLog.length() > 4096) {
    int cut = otaLog.indexOf('\n', otaLog.length() - 4096);
    otaLog.remove(0, cut < 0 ? otaLog.length() - 4096 : cut + 1);
  }
  sendSSE("log", msg);
  LOG_INFO("%s", msg.c_str());
}
void sendOtaProgress() {
  if (otaTotal == 0) return;
  int pct = (int)((otaWritten * 100ULL) / otaTotal);
  String json = "{\"written\":" + String((unsigned long)otaWritten) + ",\"total\":" + String((unsigned long)otaTotal) + ",\"pct\":" + String(pct) + "}";
  sendSSE("progress", json);
}
bool doOtaFromHttp(HTTPClient& http) {
  int contentLength = http.getSize();
  if (contentLength <= 0 || contentLength > 4 * 1024 * 1024) {
    sendOtaLog("Invalid Content-Length: " + String(contentLength));
    return false;
  }
  String url = http.getLocation();
  if (!url.startsWith("https://github.com/") && !url.startsWith("https://raw.githubusercontent.com/")) {
    sendOtaLog("Redirect to untrusted domain: " + url);
    return false;
  }
  otaTotal = (size_t)contentLength;
  otaWritten = 0;
  sendOtaLog("Firmware size: " + String(contentLength) + " bytes (" + String(contentLength / (1024.0 * 1024.0), 2) + " MB)");
  const esp_partition_t* otaPartition = esp_ota_get_next_update_partition(NULL);
  if (!otaPartition) {
    sendOtaLog("No OTA partition found.");
    return false;
  }
  if ((size_t)contentLength > otaPartition->size) {
    sendOtaLog("Firmware larger than OTA partition.");
    return false;
  }
  if (!Update.begin(contentLength)) {
    sendOtaLog(String("Update.begin failed: ") + Update.errorString());
    return false;
  }
  sendOtaLog("Downloading and flashing...");
  sendOtaProgress();
  WiFiClient* stream = http.getStreamPtr();
  uint8_t buf[1024];
  size_t written = 0;
  unsigned long lastPing = millis();
  bool writeOk = true;
  while (written < (size_t)contentLength) {
    if (!http.connected() && !stream->available()) {
      writeOk = false;
      break;
    }
    size_t avail = stream->available();
    if (avail > 0) {
      size_t toRead = avail > sizeof(buf) ? sizeof(buf) : avail;
      int n = stream->readBytes(buf, toRead);
      if (n <= 0) {
        delay(5);
        continue;
      }
      if (Update.write(buf, n) != (size_t)n) {
        writeOk = false;
        break;
      }
      written += n;
      otaWritten = written;
      if (millis() - lastPing > 500) {
        sendOtaProgress();
        lastPing = millis();
      }
    } else {
      delay(5);
    }
    yield();
  }
  sendOtaProgress();
  if (!writeOk || written != (size_t)contentLength) {
    sendOtaLog("Write mismatch: " + String((unsigned long)written) + " / " + String(contentLength));
    Update.abort();
    return false;
  }
  if (!Update.end()) {
    sendOtaLog(String("Update.end failed: ") + Update.errorString());
    Update.abort();
    return false;
  }
  sendOtaLog("OTA successful. Rebooting in 2 s...");
  return true;
}
bool tryDownloadWithFingerprint() {
  if (!isRtcSynced()) {
    LOG_WARN("TLS validation skipped: RTC not synced");
    return false;
  }
  const char* fps[] = { ROOT_CA_FP, GITHUB_LEAF_FP };
  const char* names[] = { "root CA", "github" };
  for (int i = 0; i < 2; i++) {
    sendOtaLog("Trying fingerprint (" + String(names[i]) + ")...");
    WiFiClientSecure client;
    client.setInsecure();
    client.setTimeout(15000);
    HTTPClient http;
    client.setHandshakeTimeout(30);
    client.setTimeout(15000);
    http.begin(client, updateBinUrl);
    http.setFollowRedirects(HTTPC_FORCE_FOLLOW_REDIRECTS);
    http.setTimeout(30000);
    int code = http.GET();
    if (code != HTTP_CODE_OK) {
      sendOtaLog("Fingerprint " + String(names[i]) + " failed (code " + String(code) + ").");
      http.end();
      continue;
    }
    String peerFp = clientFingerprintHex(client);
    peerFp.replace(":", "");
    peerFp.toLowerCase();
    peerFp.trim();
    peerFp.toLowerCase();
    if (!peerFp.equalsIgnoreCase(fps[i])) {
      sendOtaLog("Fingerprint mismatch (" + String(names[i]) + "): got " + peerFp);
      http.end();
      continue;
    }
    sendOtaLog("Fingerprint match (" + String(names[i]) + ").");
    bool ok = doOtaFromHttp(http);
    http.end();
    return ok;
  }
  return false;
}
void otaSecureTask(void* parameter) {
  OtaMode mode = *(OtaMode*)parameter;
  delete (OtaMode*)parameter;
  otaRunning = true;
  otaStartTime = millis();
  otaLog = "";
  sendOtaLog("=== OTA started (mode=" + String(mode == OTA_CA ? "CA" : mode == OTA_FP ? "FP"
                                                                                      : "INSECURE")
             + ") ===");
  bool success = false;
  if (mode == OTA_INSECURE) {
    sendOtaLog("Connecting insecurely (user-confirmed)...");
    WiFiClientSecure client;
    client.setInsecure();
    client.setTimeout(15000);
    HTTPClient http;
    client.setHandshakeTimeout(30);
    client.setTimeout(15000);
    http.begin(client, updateBinUrl);
    http.setFollowRedirects(HTTPC_FORCE_FOLLOW_REDIRECTS);
    http.setTimeout(30000);
    int code = http.GET();
    if (code == HTTP_CODE_OK) {
      sendOtaLog("Insecure connection established.");
      success = doOtaFromHttp(http);
    } else {
      sendOtaLog("Insecure connection failed (code " + String(code) + ").");
    }
    http.end();
  } else {
    sendOtaLog("Step 1/2: secure connect with Root CA...");
    {
      WiFiClientSecure client;
      client.setCACert(rootCACertificate);
      client.setTimeout(15000);
      HTTPClient http;
      client.setHandshakeTimeout(30);
      client.setTimeout(15000);
      http.begin(client, updateBinUrl);
      http.setFollowRedirects(HTTPC_FORCE_FOLLOW_REDIRECTS);
      http.setTimeout(30000);
      int code = http.GET();
      if (code == HTTP_CODE_OK) {
        sendOtaLog("Root CA verification OK.");
        success = doOtaFromHttp(http);
      } else {
        sendOtaLog("Root CA verification failed (code " + String(code) + ").");
      }
      http.end();
    }
    if (!success) {
      sendOtaLog("Step 2/2: falling back to fingerprint verification...");
      success = tryDownloadWithFingerprint();
    }
  }
  if (success) {
    sendSSE("ota_state", "rebooting");
    delay(2000);
    ESP.restart();
  } else {
    if (mode == OTA_INSECURE) {
      sendOtaLog("Insecure OTA failed. Giving up.");
      sendSSE("ota_state", "failed");
    } else {
      sendOtaLog("Secure methods failed. Awaiting user confirmation to retry insecurely.");
      sendSSE("ota_state", "insecure_offer");
    }
  }
  otaRunning = false;
  vTaskDelete(NULL);
}
bool isValidUpdateUrl(const String& url) {
  return url.startsWith("https://github.com/Aminiow/ESP32-HID") || url.startsWith("https://raw.githubusercontent.com/Aminiow/");
}
void startSecureOta(bool allowInsecure) {
  if (!isValidUpdateUrl(updateBinUrl)) {
    sendOtaLog("âš ï¸ Invalid firmware URL - update aborted");
    return;
  }
  if (otaRunning) return;
  if (WiFi.status() != WL_CONNECTED) {
    otaRunning = true;
    sendOtaLog("STA not connected - aborting OTA.");
    sendSSE("ota_state", "failed");
    otaRunning = false;
    return;
  }
  OtaMode* m = new OtaMode(allowInsecure ? OTA_INSECURE : OTA_CA);
  xTaskCreatePinnedToCore(otaSecureTask, "otaSecure", 8192, (void*)m, 1, NULL,
                          CONFIG_ARDUINO_RUNNING_CORE);
}
void handleEvents() {
  if (sseClient) {
    try {
      if (sseClient->connected()) {
        sseClient->stop();
      }
    } catch (...) {
      LOG_WARN("Exception while stopping SSE client");
    }
    delete sseClient;
    sseClient = NULL;
  }
  WiFiClient* newClient = new (std::nothrow) WiFiClient(server.client());
  if (!newClient) {
    LOG_ERROR("Failed to allocate SSE client (out of memory)");
    server.send(503, "text/plain", "Out of memory");
    return;
  }
  sseClient = newClient;
  sseClient->setNoDelay(true);
  sseClient->println("HTTP/1.1 200 OK");
  sseClient->println("Content-Type: text/event-stream");
  sseClient->println("Cache-Control: no-cache");
  sseClient->println("Connection: keep-alive");
  sseClient->println("Access-Control-Allow-Origin: *");
  sseClient->println();
  sseClient->flush();
  if (!otaLog.isEmpty()) {
    int start = 0;
    while (start < (int)otaLog.length()) {
      int nl = otaLog.indexOf('\n', start);
      if (nl < 0) {
        sendSSE("log", otaLog.substring(start));
        break;
      }
      sendSSE("log", otaLog.substring(start, nl));
      start = nl + 1;
    }
  }
  sendSSE("ota_state", otaRunning ? "running" : "idle");
}
void handleStartOtaSecure() {
  if (WiFi.status() != WL_CONNECTED) {
    server.send(503, "text/plain", "STA not connected");
    return;
  }
  if (otaRunning) {
    server.send(409, "text/plain", "OTA already running");
    return;
  }
  server.send(200, "text/plain", "OTA started (secure)");
  startSecureOta(false);
}
void handleStartOtaInsecure() {
  if (WiFi.status() != WL_CONNECTED) {
    server.send(503, "text/plain", "STA not connected");
    return;
  }
  if (otaRunning) {
    server.send(409, "text/plain", "OTA already running");
    return;
  }
  server.send(200, "text/plain", "OTA started (insecure)");
  startSecureOta(true);
}
void sendTimeUpdate() {
  unsigned long uptimeSec = millis() / 1000;
  char up[32];
  snprintf(up, sizeof(up), "%02lu:%02lu:%02lu", uptimeSec / 3600, (uptimeSec % 3600) / 60, uptimeSec % 60);
  time_t now = time(nullptr);
  bool synced = isRtcSynced();
  char utcStr[32] = "not synced";
  if (synced) {
    struct tm ti;
    gmtime_r(&now, &ti);
    strftime(utcStr, sizeof(utcStr), "%Y-%m-%d %H:%M:%S", &ti);
  }
  String json = "{\"uptime\":\"" + String(up) + "\",\"utc\":\"" + String(utcStr) + "\",\"utcTimestamp\":" + String((long)now) + ",\"synced\":" + (synced ? "true" : "false") + "}";
  sendSSE("time", json);
}
const char legacy_html[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>ESP32 HID - Simple Remote</title>
<style>
html,body{margin:0;padding:0;background:#000;color:#fff;font-family:Arial,Helvetica,sans-serif;font-size:18px}
h1{font-size:26px;text-align:center;margin:10px 0}
h2{font-size:20px;margin:4px 0;color:#7ab7ff}
a{color:#7ab7ff}
.wrap{max-width:1000px;margin:0 auto;padding:12px}
.bar{background:#111;border:1px solid #333;padding:12px;margin:12px 0}
.row{margin:8px 0}
.btn{display:inline-block;background:#222;color:#fff;border:2px solid #555;border-radius:8px;padding:14px 18px;margin:5px;font-size:18px;min-width:64px;text-align:center;cursor:pointer}
.btn:active{background:#3a7bbd}
.btn.wide{min-width:120px}
.btn.med{background:#2d4a3e;border-color:#3b6b5a}
.btn.mod{background:#2c3e50}
label{display:inline-block;margin:4px 10px 4px 0}
input[type=text],input[type=password]{width:100%;box-sizing:border-box;padding:14px;font-size:18px;background:#111;color:#fff;border:2px solid #555}
input[type=number]{width:90px;padding:8px;font-size:18px;background:#111;color:#fff;border:2px solid #555}
input[type=checkbox]{width:24px;height:24px;vertical-align:middle}
#status{font-size:18px;color:#ccc}
.ok{color:#2ecc71}.bad{color:#e74c3c}.warn{color:#f39c12}
.center{text-align:center}
.kb{width:100%;border-collapse:collapse}
.kb td{padding:3px;text-align:center}
.pad{width:100%;height:180px;background:#181818;border:2px solid #555;margin:8px 0;text-align:center;line-height:180px;color:#777}
#logPanel{background:#000;border:1px solid #333;padding:8px;height:140px;overflow:auto;font-family:monospace;font-size:13px;white-space:pre-wrap}
:focus{outline:3px solid #ffd24a}
</style></head>
<body>
<div class="wrap">
<h1>ESP32 HID Remote</h1>
<div class="center">
<a href="/modern">Switch to Modern view</a> &nbsp;|&nbsp;
<a href="/sta">Wi-Fi settings</a> &nbsp;|&nbsp;
<a href="/update">Update</a> &nbsp;|&nbsp;
<a href="#" onclick="if(confirm('Switch the board to BLE-only mode? Wi-Fi will turn OFF and this page will become unreachable. To go back to Wi-Fi, use the Android app (Settings > Transport > Wi-Fi).')){location.href='/set_ble_mode?value=1';}return false;">Switch to BLE</a>
</div>
<div class="bar"><div id="status">Connecting...</div></div>

<div class="bar">
<h2>Mouse</h2>
<div class="pad" id="pad">Mouse area (use buttons below)</div>
<div class="center">
<div class="btn" onclick="mv(0,-14)">Up</div>
</div>
<div class="center">
<div class="btn" onclick="mv(-14,0)">Left</div>
<div class="btn" onclick="clk('left')">Click</div>
<div class="btn" onclick="mv(14,0)">Right</div>
</div>
<div class="center">
<div class="btn" onclick="mv(0,14)">Down</div>
</div>
<div class="center">
<div class="btn" onclick="clk('left')">Left</div>
<div class="btn" onclick="clk('right')">Right</div>
<div class="btn" onclick="clk('middle')">Middle</div>
<div class="btn" onclick="dbl('left')">Double</div>
</div>
<div class="center">
<div class="btn" onclick="down('left')">L Down</div>
<div class="btn" onclick="up('left')">L Up</div>
<div class="btn" onclick="down('right')">R Down</div>
<div class="btn" onclick="up('right')">R Up</div>
<div class="btn" onclick="wheel(-1)">Wheel Up</div>
<div class="btn" onclick="wheel(1)">Wheel Down</div>
</div>
</div>

<div class="bar">
<h2>Keyboard</h2>
<div class="row"><input type="text" id="txt" placeholder="Type text then Send"></div>
<div class="center">
<div class="btn wide" onclick="sendText()">Send text</div>
<div class="btn" onclick="mod('CTRL')">Ctrl</div>
<div class="btn" onclick="mod('ALT')">Alt</div>
<div class="btn" onclick="mod('SHIFT')">Shift</div>
<div class="btn" onclick="mod('WIN')">Win</div>
<div class="btn" onclick="cmd('/reset_modifiers')">Release all</div>
</div>
<table class="kb"><tbody>
<tr><td><div class="btn" onclick="tap('ESC')">Esc</div></td><td><div class="btn" onclick="tap('TAB')">Tab</div></td><td><div class="btn" onclick="tap('CAPSLOCK')">Caps</div></td><td><div class="btn" onclick="tap('BACKSPACE')">Bksp</div></td><td><div class="btn" onclick="tap('ENTER')">Enter</div></td><td><div class="btn" onclick="tap('SPACE')">Space</div></td></tr>
<tr><td><div class="btn" onclick="type1('1')">1</div></td><td><div class="btn" onclick="type1('2')">2</div></td><td><div class="btn" onclick="type1('3')">3</div></td><td><div class="btn" onclick="type1('4')">4</div></td><td><div class="btn" onclick="type1('5')">5</div></td><td><div class="btn" onclick="type1('6')">6</div></td></tr>
<tr><td><div class="btn" onclick="type1('7')">7</div></td><td><div class="btn" onclick="type1('8')">8</div></td><td><div class="btn" onclick="type1('9')">9</div></td><td><div class="btn" onclick="type1('0')">0</div></td><td><div class="btn" onclick="type1('-')">-</div></td><td><div class="btn" onclick="type1('=')">=</div></td></tr>
<tr><td><div class="btn" onclick="type1('q')">q</div></td><td><div class="btn" onclick="type1('w')">w</div></td><td><div class="btn" onclick="type1('e')">e</div></td><td><div class="btn" onclick="type1('r')">r</div></td><td><div class="btn" onclick="type1('t')">t</div></td><td><div class="btn" onclick="type1('y')">y</div></td></tr>
<tr><td><div class="btn" onclick="type1('u')">u</div></td><td><div class="btn" onclick="type1('i')">i</div></td><td><div class="btn" onclick="type1('o')">o</div></td><td><div class="btn" onclick="type1('p')">p</div></td><td><div class="btn" onclick="type1('[')">[</div></td><td><div class="btn" onclick="type1(']')">]</div></td></tr>
<tr><td><div class="btn" onclick="type1('a')">a</div></td><td><div class="btn" onclick="type1('s')">s</div></td><td><div class="btn" onclick="type1('d')">d</div></td><td><div class="btn" onclick="type1('f')">f</div></td><td><div class="btn" onclick="type1('g')">g</div></td><td><div class="btn" onclick="type1('h')">h</div></td></tr>
<tr><td><div class="btn" onclick="type1('j')">j</div></td><td><div class="btn" onclick="type1('k')">k</div></td><td><div class="btn" onclick="type1('l')">l</div></td><td><div class="btn" onclick="type1(';')">;</div></td><td><div class="btn" onclick="tap('UP')">Up</div></td><td><div class="btn" onclick="tap('DELETE')">Del</div></td></tr>
<tr><td><div class="btn" onclick="type1('z')">z</div></td><td><div class="btn" onclick="type1('x')">x</div></td><td><div class="btn" onclick="type1('c')">c</div></td><td><div class="btn" onclick="type1('v')">v</div></td><td><div class="btn" onclick="type1('b')">b</div></td><td><div class="btn" onclick="type1('n')">n</div></td></tr>
<tr><td><div class="btn" onclick="type1('m')">m</div></td><td><div class="btn" onclick="type1(',')">,</div></td><td><div class="btn" onclick="type1('.')">.</div></td><td><div class="btn" onclick="type1('/')">/</div></td><td><div class="btn" onclick="tap('LEFT')">Left</div></td><td><div class="btn" onclick="tap('DOWN')">Down</div></td></tr>
<tr><td><div class="btn" onclick="tap('HOME')">Home</div></td><td><div class="btn" onclick="tap('END')">End</div></td><td><div class="btn" onclick="tap('PAGEUP')">PgUp</div></td><td><div class="btn" onclick="tap('PAGEDOWN')">PgDn</div></td><td><div class="btn" onclick="tap('INSERT')">Ins</div></td><td><div class="btn" onclick="tap('RIGHT')">Right</div></td></tr>
</tbody></table>
<div class="row"><b>Numpad</b></div>
<table class="kb"><tbody>
<tr><td><div class="btn" onclick="tap('KP_7')">7</div></td><td><div class="btn" onclick="tap('KP_8')">8</div></td><td><div class="btn" onclick="tap('KP_9')">9</div></td><td><div class="btn" onclick="tap('KP_SLASH')">/</div></td></tr>
<tr><td><div class="btn" onclick="tap('KP_4')">4</div></td><td><div class="btn" onclick="tap('KP_5')">5</div></td><td><div class="btn" onclick="tap('KP_6')">6</div></td><td><div class="btn" onclick="tap('KP_ASTERISK')">*</div></td></tr>
<tr><td><div class="btn" onclick="tap('KP_1')">1</div></td><td><div class="btn" onclick="tap('KP_2')">2</div></td><td><div class="btn" onclick="tap('KP_3')">3</div></td><td><div class="btn" onclick="tap('KP_MINUS')">-</div></td></tr>
<tr><td><div class="btn" onclick="tap('KP_0')">0</div></td><td><div class="btn" onclick="tap('KP_DOT')">.</div></td><td><div class="btn" onclick="tap('KP_ENTER')">OK</div></td><td><div class="btn" onclick="tap('KP_PLUS')">+</div></td></tr>
</tbody></table>
</div>

<div class="bar">
<h2>TV Remote</h2>
<div class="center">
<div class="btn med" onclick="con('UP')">Up</div>
</div>
<div class="center">
<div class="btn med" onclick="con('LEFT')">Left</div>
<div class="btn med" onclick="con('OK')">OK</div>
<div class="btn med" onclick="con('RIGHT')">Right</div>
</div>
<div class="center">
<div class="btn med" onclick="con('DOWN')">Down</div>
</div>
<div class="center">
<div class="btn med" onclick="con('BACK')">Back</div>
<div class="btn med" onclick="con('HOME')">Home</div>
<div class="btn med" onclick="con('INPUT_MENU')">Menu</div>
<div class="btn med" onclick="con('EXIT')">Exit</div>
</div>
<div class="center">
<div class="btn med" onclick="con('POWER')">Power</div>
<div class="btn med" onclick="con('MUTE')">Mute</div>
<div class="btn med" onclick="con('VOLUME_UP')">Vol+</div>
<div class="btn med" onclick="con('VOLUME_DOWN')">Vol-</div>
<div class="btn med" onclick="con('CHANNEL_UP')">CH+</div>
<div class="btn med" onclick="con('CHANNEL_DOWN')">CH-</div>
</div>
<div class="center">
<div class="btn med" onclick="con('PLAY')">Play</div>
<div class="btn med" onclick="con('PAUSE')">Pause</div>
<div class="btn med" onclick="con('STOP')">Stop</div>
<div class="btn med" onclick="con('REWIND')">Rew</div>
<div class="btn med" onclick="con('FAST_FORWARD')">FF</div>
</div>
<div class="center">
<div class="btn" onclick="type1('1')">1</div><div class="btn" onclick="type1('2')">2</div><div class="btn" onclick="type1('3')">3</div><div class="btn" onclick="type1('4')">4</div><div class="btn" onclick="type1('5')">5</div><div class="btn" onclick="type1('6')">6</div><div class="btn" onclick="type1('7')">7</div><div class="btn" onclick="type1('8')">8</div><div class="btn" onclick="type1('9')">9</div><div class="btn" onclick="type1('0')">0</div>
</div>
</div>

<div class="bar">
<h2>Settings</h2>
<div class="row">
<label>Sensitivity <input type="number" id="sens" min="0.5" max="10" step="0.1" value="2"></label>
<label>Repeat (ms) <input type="number" id="repeat" min="20" max="1000" step="10" value="100"></label>
<label>TX power <input type="number" id="txp" min="0" max="20" step="1" value="20"></label>
</div>
<div class="row">
<label><input type="checkbox" id="legacyCheck"> Legacy mode</label>
<label><input type="checkbox" id="bootprotoCheck"> BootProto</label>
<label><input type="checkbox" id="psaveCheck"> Power save</label>
<label><input type="checkbox" id="gyroCheck"> Gyro mouse</label>
</div>
<div class="center">
<div class="btn wide" onclick="saveSettings()">Save settings</div>
<div class="btn" onclick="testAll()">Test all</div>
<div class="btn" onclick="toggleLogs()">Logs</div>
<div class="btn" onclick="clearLogs()">Clear</div>
<a class="btn" href="/logs">Raw logs</a>
</div>
<div id="logPanel" style="display:none"></div>
</div>

<div class="bar"><div class="row">Last command: <span id="lastcmd">-</span></div></div>
</div>

<script>
var cid = 0;
var hasXHR = (typeof XMLHttpRequest !== "undefined");
var logs = [];
function cmd(path){
  cid = cid + 1;
  var url = path + (path.indexOf("?") >= 0 ? "&" : "?") + "id=" + cid;
  document.getElementById("lastcmd").innerHTML = path + " #" + cid;
  addLog("cmd " + path);
  if (hasXHR){
    try { var x = new XMLHttpRequest(); x.open("GET", url, true); x.send(); } catch(e){}
  } else {
    try { var img = new Image(); img.src = url; } catch(e){}
  }
}
function mv(dx,dy){ cmd("/move?dx=" + dx + "&dy=" + dy); }
function clk(b){ cmd("/click?btn=" + b); }
function dbl(b){ cmd("/double?btn=" + b); }
function down(b){ cmd("/down?btn=" + b); }
function up(b){ cmd("/up?btn=" + b); }
function wheel(d){ cmd("/wheel?delta=" + d); }
function tap(k){ cmd("/key?key=" + encodeURIComponent(k)); }
function type1(c){ cmd("/type?text=" + encodeURIComponent(c)); }
function con(k){ cmd("/consumer?key=" + encodeURIComponent(k)); }
function mod(m){ cmd("/toggle_modifier?mod=" + encodeURIComponent(m)); }
function sendText(){ var t = document.getElementById("txt").value; if (t.length > 0){ cmd("/type?text=" + encodeURIComponent(t)); } }
function saveSettings(){
  cmd("/set_sensitivity?value=" + encodeURIComponent(document.getElementById("sens").value));
  cmd("/set_repeat?value=" + encodeURIComponent(document.getElementById("repeat").value));
  cmd("/set_txpower?value=" + encodeURIComponent(document.getElementById("txp").value));
  cmd("/set_legacy?value=" + (document.getElementById("legacyCheck").checked ? 1 : 0));
  cmd("/set_bootproto?value=" + (document.getElementById("bootprotoCheck").checked ? 1 : 0));
  cmd("/set_psave?value=" + (document.getElementById("psaveCheck").checked ? 1 : 0));
  cmd("/set_gyro?value=" + (document.getElementById("gyroCheck").checked ? 1 : 0));
}
function getJSON(path, cb){
  if (!hasXHR) return;
  try {
    var x = new XMLHttpRequest();
    x.open("GET", path, true);
    x.onreadystatechange = function(){ if (x.readyState === 4 && x.status === 200){ try { cb(JSON.parse(x.responseText)); } catch(e){} } };
    x.send();
  } catch(e){}
}
function addLog(m){ logs.push(m); if (logs.length > 60) logs.shift(); renderLogs(); }
function renderLogs(){ var p = document.getElementById("logPanel"); if (p.style.display === "none") return; p.innerText = logs.join("\n"); p.scrollTop = p.scrollHeight; }
function toggleLogs(){ var p = document.getElementById("logPanel"); p.style.display = (p.style.display === "none") ? "block" : "none"; renderLogs(); }
function clearLogs(){ logs = []; renderLogs(); }
function testAll(){ tap('ENTER'); clk('left'); mv(20,0); wheel(1); addLog("test sequence sent"); }
function pollStatus(){
  var s = document.getElementById("status");
  getJSON("/hid_status", function(h){
    var hid = h.hidReady ? "<span class='ok'>HID ready</span>" : "<span class='bad'>HID not enumerated</span>";
    var heap = (h.freeHeap/1024).toFixed(0);
    s.innerHTML = "Firmware v" + h.firmware + " | " + hid + " | heap " + heap + " KB";
  });
  getJSON("/sta/status", function(st){
    if (st.connected){ s.innerHTML += " | Wi-Fi <span class='ok'>" + st.ssid + " (" + st.ip + ")</span>"; }
    else { s.innerHTML += " | Wi-Fi <span class='warn'>" + (st.error || "not connected") + "</span>"; }
  });
}
pollStatus();
setInterval(pollStatus, 3000);
</script>
</body></html>
)rawliteral";
const char index_html[] PROGMEM = R"rawliteral(
<!DOCTYPE html><html><head><meta charset="UTF-8"><meta name="viewport" content="width=device-width,initial-scale=1,user-scalable=no"><title>ESP32 HID Controller</title><style>
*{box-sizing:border-box;margin:0;padding:0}body{font-family:'Segoe UI',Roboto,sans-serif;background:#0b0b0b;color:#eee;padding:12px;min-height:100vh}.container{max-width:1200px;margin:0 auto;display:grid;grid-template-columns:1fr;gap:16px}@media(min-width:780px){.container{grid-template-columns:1fr 1fr}.full-width{grid-column:1/-1}}.card{background:#1e1e1e;border-radius:16px;padding:18px;border:1px solid #333;box-shadow:0 8px 20px rgba(0,0,0,.5)}h2{font-size:1.6rem;color:#5b9aff;text-align:center;margin-bottom:10px;font-weight:300;letter-spacing:1px}h3{font-size:1.2rem;color:#aaa;text-align:center;margin-bottom:14px;font-weight:400}.slider-group{display:flex;flex-wrap:wrap;align-items:center;justify-content:center;gap:10px 20px;margin:8px 0}.slider-group label{font-size:14px;color:#ccc}input[type=range]{flex:1;min-width:120px;height:4px;appearance:none;background:#444;border-radius:2px;outline:none}input[type=range]::-webkit-slider-thumb{appearance:none;width:16px;height:16px;border-radius:50%;background:#5b9aff;cursor:pointer}.slider-value{min-width:40px;text-align:center;color:#5b9aff;font-weight:600}.btn-group{display:flex;flex-wrap:wrap;gap:8px;justify-content:center;margin:8px 0}button{padding:8px 16px;background:#2a2a2a;color:#eee;border:1px solid #444;border-radius:8px;cursor:pointer;font-size:14px;transition:.15s;font-weight:500;box-shadow:0 2px 4px rgba(0,0,0,.3);user-select:none;-webkit-user-select:none}button:hover{background:#3a3a3a;transform:translateY(-1px)}button:active{transform:translateY(0);background:#444}button.accent{background:#2c5f8a;border-color:#3a7bbd}button.accent:hover{background:#3a7bbd}button.mod-active{background:#f39c12;color:#000;border-color:#f1c40f}button.pressed{background:#f39c12;color:#000;border-color:#f1c40f}button.media{background:#2d4a3e;border-color:#3b6b5a}button.media:hover{background:#3b6b5a}#pad{width:100%;height:200px;background:#181818;border-radius:12px;border:2px solid #333;touch-action:none;cursor:crosshair;margin:10px 0}#pad:active{border-color:#5b9aff}.arrow-row{display:flex;justify-content:center;gap:6px;margin:4px 0}.arrow-row button{min-width:48px;height:44px;font-size:18px}.kb-grid{display:flex;flex-direction:column;gap:5px;width:100%;max-width:900px;margin:12px auto 0;overflow-x:auto}.kb-row{display:flex;gap:5px;width:max-content;min-width:100%}.kb-key{flex:0 0 44px;height:42px;background:#2a2a2a;border:1px solid #444;border-radius:6px;color:#eee;display:flex;align-items:center;justify-content:center;font-size:13px;cursor:pointer;user-select:none;-webkit-user-select:none;touch-action:none;transition:.1s}.kb-key:hover{background:#3a3a3a}.kb-key:active{background:#444}.kb-key.special{background:#2c3e50}.kb-key.special:hover{background:#3e5a6f}.kb-key.mod-down{background:#5b9aff;color:#000}.kb-key.last-clicked{background:#5b9aff;color:#000;border-color:#7ab7ff}.numpad{display:grid;grid-template-columns:repeat(4,48px);grid-template-rows:repeat(5,42px);gap:5px;width:max-content;margin:12px auto 0}.numpad .kb-key{width:48px;height:42px;min-height:42px;flex:none}.row-label{font-size:12px;color:#666;text-align:center;margin:6px 0 2px}.text-input-area{display:flex;gap:10px;flex-wrap:wrap;justify-content:center;margin:10px 0}input[type=text],input[type=password]{background:#222;border:1px solid #444;border-radius:8px;padding:8px 14px;color:#eee;font-size:16px;flex:1;min-width:160px;max-width:380px;outline:none}input[type=text]:focus,input[type=password]:focus{border-color:#5b9aff}.small{font-size:12px;color:#777;text-align:center;margin-top:6px}.log-panel{background:#121212;border:1px solid #333;border-radius:8px;padding:10px;max-height:180px;overflow-y:auto;margin-top:10px;display:none;font-family:monospace;font-size:12px}.log-panel.visible{display:block}.log-entry{padding:2px 0;border-bottom:1px solid #1a1a1a}.log-info{color:#aaa}.log-warn{color:#f39c12}.log-error{color:#e74c3c}.log-success{color:#2ecc71}.sta-status{background:#1a1a1a;border-radius:8px;padding:8px 16px;margin-bottom:10px;display:flex;flex-wrap:wrap;align-items:center;justify-content:space-between;border-left:4px solid #555}.sta-status .label{font-weight:500;color:#aaa}.sta-status .status-text{color:#eee}.sta-status .connected{color:#2ecc71}.sta-status .disconnected{color:#e74c3c}.sta-status .ip{color:#5b9aff}.kb-key.w75{flex-basis:75px}.kb-key.w95{flex-basis:95px}.kb-key.w110{flex-basis:110px}.kb-key.w125{flex-basis:125px}.kb-key.space{flex-basis:220px}@media(max-width:600px){.kb-grid{width:100%;overflow-x:hidden}.kb-key{flex-basis:34px;height:38px;font-size:10px}.kb-key.w75{flex-basis:48px}.kb-key.w95{flex-basis:60px}.kb-key.w110{flex-basis:70px}.kb-key.w125{flex-basis:82px}.kb-key.space{flex-basis:150px}}.remote-shell{width:180px;margin:0 auto;background:linear-gradient(180deg,#2a2a2a,#1a1a1a);border-radius:20px;padding:16px 12px;border:2px solid #444;box-shadow:0 8px 16px rgba(0,0,0,.6),inset 0 1px 0 rgba(255,255,255,.1)}.remote-section{display:flex;justify-content:center}.dpad{display:flex;flex-direction:column;align-items:center;gap:2px}.dpad-up,.dpad-down{width:48px;height:32px;background:#333;border:1px solid #555;border-radius:4px;color:#eee;font-size:16px;cursor:pointer}.dpad-up:hover,.dpad-down:hover{background:#444}.dpad-middle{display:flex;gap:2px;align-items:center}.dpad-left,.dpad-right{width:32px;height:48px;background:#333;border:1px solid #555;border-radius:4px;color:#eee;cursor:pointer}.dpad-left:hover,.dpad-right:hover{background:#444}.dpad-center{width:48px;height:48px;background:#2c5f8a;border:1px solid #3a7bbd;border-radius:50%;color:#fff;font-weight:bold;cursor:pointer;display:flex;align-items:center;justify-content:center}.dpad-center:hover{background:#3a7bbd}.remote-color{width:36px;height:36px;border:1px solid #333;border-radius:50%;cursor:pointer;font-weight:bold;color:#fff}.remote-color:hover{filter:brightness(1.2)}.remote-full{width:100%;padding:8px;background:#333;border:1px solid #555;border-radius:6px;color:#eee;cursor:pointer}.remote-full:hover{background:#444}.remote-half{flex:1;padding:6px;background:#333;border:1px solid #555;border-radius:6px;color:#eee;cursor:pointer;font-size:12px}.remote-half:hover{background:#444}.remote-small{padding:6px 4px;background:#333;border:1px solid #555;border-radius:4px;color:#eee;cursor:pointer;font-size:11px}.remote-small:hover{background:#444}.remote-tiny{padding:4px 2px;background:#333;border:1px solid #555;border-radius:4px;color:#eee;cursor:pointer;font-size:10px}.remote-tiny:hover{background:#444}
</style></head><body><div class="container"><div class="card full-width"><div style="display:flex;justify-content:space-between;align-items:center;"><h2 id="mainHeading" style="margin:0;"> ESP32 HID Controller</h2><div style="display:flex;gap:8px;"><button onclick="window.location.href='/'" style="background:#7a5a2c;border-color:#bd9a3a;padding:6px 12px;">Legacy view</button><button onclick="window.location.href='/sta'" style="background:#2c5f8a;border-color:#3a7bbd;padding:6px 12px;"> WiFi</button><button onclick="window.location.href='/update'" style="background:#2c5f8a;border-color:#3a7bbd;padding:6px 12px;"> Update</button><button onclick="if(confirm('Switch the board to BLE-only mode? Wi-Fi will turn OFF and this page will become unreachable. To go back to Wi-Fi, use the Android app (Settings > Transport > Wi-Fi).')){window.location.href='/set_ble_mode?value=1';}" style="background:#5a2c8a;border-color:#7b3abd;padding:6px 12px;"> BLE</button></div></div><div class="sta-status" id="staStatus"><span class="label">Wi-Fi:</span><span class="status-text" id="staStatusText">Loading...</span><span style="margin-left:auto"><button onclick="window.location.href='/sta'" style="background:#333;padding:4px 12px;font-size:12px;">Settings</button></span></div><div class="slider-group"><label>Sensitivity</label><input type="range" id="sens" min="0.5" max="5" step="0.1" value="2.0"><span class="slider-value" id="sensVal">2.0</span><label>Repeat (ms)</label><input type="range" id="repeatRate" min="20" max="500" step="10" value="100"><span class="slider-value" id="repeatVal">100</span><label>Legacy</label><input type="checkbox" id="legacyCheck"><label>BootProto</label><input type="checkbox" id="bootprotoCheck"></div><div class="slider-group"><label>TX Power (dBm)</label><input type="range" id="txPower" min="0" max="20" step="1" value="20"><span class="slider-value" id="txPowerVal">20</span><label>Power Save</label><input type="checkbox" id="psaveCheck"><label>Gyro Mouse</label><input type="checkbox" id="gyroCheck"></div><div class="btn-group"><button onclick="testAll()"> Test All</button><button onclick="toggleLogs()"> Logs</button><button onclick="clearLogs()">- Clear</button><button onclick="window.location.href='/logs'" style="background:#333;"> Raw Logs</button></div><div id="logPanel" class="log-panel"></div></div><div class="card"><h3>- Mouse</h3><div id="pad"></div><div class="arrow-row"><button data-dx="0" data-dy="-12">-</button></div><div class="arrow-row"><button data-dx="-12" data-dy="0">-</button><button data-dx="0" data-dy="12">-</button><button data-dx="12" data-dy="0">-</button></div><div class="btn-group"><button class="accent" onclick="sendHTTP('/click?btn=left')">Left</button><button class="accent" onclick="sendHTTP('/click?btn=right')">Right</button><button class="accent" onclick="sendHTTP('/click?btn=middle')">Middle</button><button class="accent" onclick="sendHTTP('/double?btn=left')">Double</button></div><div class="btn-group"><button id="mouseLeftDown" data-btn="left">L</button><button id="mouseLeftUp" data-btn="left" onclick="mouseUp('left')">L</button><button id="mouseRightDown" data-btn="right">R</button><button id="mouseRightUp" data-btn="right" onclick="mouseUp('right')">R</button><button onclick="sendHTTP('/wheel?delta=-1')">Wheel Up</button><button onclick="sendHTTP('/wheel?delta=1')">Wheel Down</button></div><div class="small">Drag on pad to move. Tap for left click. Arrows hold-to-repeat.</div></div><div class="card"><h3> Keyboard</h3><div class="btn-group" id="modButtons"><button data-mod="CTRL">Ctrl</button><button data-mod="ALT">Alt</button><button data-mod="SHIFT">Shift</button><button data-mod="WIN">Win</button></div><div class="text-input-area"><input type="text" id="textInput" placeholder="Type text to send..."><button class="accent" onclick="sendText()">Send</button></div><div class="text-input-area"><input type="text" id="realtimeInput" placeholder="Real-time typing" autocomplete="off"></div><div id="keyboard" class="kb-grid"></div><div class="row-label">Numpad</div><div id="numpad" class="numpad"></div><div class="small">Sticky modifiers toggled via buttons above. Keyboard keys press/release on hold.</div></div><div class="card"><h3> Remote Control</h3><div style="display:flex;justify-content:center;margin:20px 0"><div class="remote-shell"><div class="remote-section"><div class="dpad"><button class="dpad-up"  onclick="consumer('UP')">Up</button><div class="dpad-middle"><button class="dpad-left"  onclick="consumer('LEFT')">Left</button><button class="dpad-center" onclick="consumer('OK')">OK</button><button class="dpad-right"  onclick="consumer('RIGHT')">Right</button></div><button class="dpad-down"  onclick="consumer('DOWN')">Down</button></div></div><div class="remote-section" style="margin-top:16px"><div style="display:grid;grid-template-columns:repeat(4,1fr);gap:6px;width:160px;margin:0 auto"><button class="remote-color" style="background:#c0392b" onclick="consumer('RED')">R</button><button class="remote-color" style="background:#27ae60" onclick="consumer('GREEN')">G</button><button class="remote-color" style="background:#f1c40f;color:#000" onclick="consumer('YELLOW')">Y</button><button class="remote-color" style="background:#2980b9" onclick="consumer('BLUE')">B</button></div></div><div class="remote-section" style="margin-top:16px"><div style="display:flex;flex-direction:column;gap:8px;width:160px;margin:0 auto"><button class="remote-full" onclick="consumer('POWER')"> Power</button><div style="display:flex;gap:4px"><button class="remote-half"  onclick="consumer('VOLUME_UP')">Vol+</button><button class="remote-half"  onclick="consumer('VOLUME_DOWN')">Vol-</button></div><div style="display:flex;gap:4px"><button class="remote-half" onclick="consumer('CHANNEL_UP')">CH+</button><button class="remote-half" onclick="consumer('CHANNEL_DOWN')">CH</button></div><button class="remote-full" onclick="consumer('MUTE')"> Mute</button></div></div><div class="remote-section" style="margin-top:16px"><div style="display:grid;grid-template-columns:repeat(2,1fr);gap:6px;width:160px;margin:0 auto"><button class="remote-small" onclick="consumer('HOME')">Home</button><button class="remote-small" onclick="consumer('BACK')">Back</button><button class="remote-small" onclick="consumer('INPUT_MENU')">Menu</button><button class="remote-small" onclick="consumer('EXIT')">Exit</button></div></div><div class="remote-section" style="margin-top:16px"><div style="display:grid;grid-template-columns:repeat(5,1fr);gap:4px;width:160px;margin:0 auto"><button class="remote-tiny"  onclick="consumer('REWIND')">Rew</button><button class="remote-tiny"  onclick="consumer('PLAY')">Play</button><button class="remote-tiny"  onclick="consumer('PAUSE')">Pause</button><button class="remote-tiny"  onclick="consumer('STOP')">Stop</button><button class="remote-tiny"  onclick="consumer('FAST_FORWARD')">FF</button></div></div></div></div></div><div class="card"><h3> Media / TV</h3><div class="btn-group"><button class="media" onclick="consumer('PLAY')">- Play</button><button class="media" onclick="consumer('PAUSE')"> Pause</button><button class="media" onclick="consumer('STOP')"> Stop</button><button class="media" onclick="consumer('REWIND')"> Rew</button><button class="media" onclick="consumer('FAST_FORWARD')"> FF</button></div><div class="btn-group"><button class="media" onclick="consumer('PREV')"> Prev</button><button class="media" onclick="consumer('NEXT')"> Next</button><button class="media" onclick="consumer('RECORD')"> Rec</button><button class="media" onclick="consumer('EJECT')"> Eject</button></div><div class="btn-group"><button class="media"  onclick="consumer('VOLUME_UP')">Vol+</button><button class="media"  onclick="consumer('VOLUME_DOWN')">Vol-</button><button class="media" onclick="consumer('MUTE')"> Mute</button><button class="media" onclick="consumer('CHANNEL_UP')"> CH+</button><button class="media" onclick="consumer('CHANNEL_DOWN')"> CH</button></div><div class="btn-group"><button class="media" onclick="consumer('POWER')"> Power</button><button class="media" onclick="consumer('HOME')"> Home</button><button class="media" onclick="consumer('AV_LIST')"> AV List</button><button class="media" onclick="consumer('SEARCH')"> Search</button><button class="media" onclick="consumer('FAVORITES')"> Favorites</button></div><div class="btn-group"><button class="media" onclick="consumer('INPUT_MENU')"> Menu</button><button class="media" onclick="consumer('INPUT_SELECT')"> Source</button><button class="media" onclick="consumer('BACK')"> Back</button><button class="media" onclick="consumer('EXIT')">- Exit</button><button class="media" onclick="consumer('INFO')"> Info</button></div><div class="btn-group"><button style="background:#c0392b;border-color:#e74c3c" onclick="consumer('RED')">- R</button><button style="background:#27ae60;border-color:#2ecc71" onclick="consumer('GREEN')">- G</button><button style="background:#f1c40f;color:#000;border-color:#f39c12" onclick="consumer('YELLOW')">- Y</button><button style="background:#2980b9;border-color:#3498db" onclick="consumer('BLUE')">- B</button></div><div class="btn-group" id="tvNumberRow"><button class="media" onclick="sendHTTP('/type?text=1')">1</button><button class="media" onclick="sendHTTP('/type?text=2')">2</button><button class="media" onclick="sendHTTP('/type?text=3')">3</button><button class="media" onclick="sendHTTP('/type?text=4')">4</button><button class="media" onclick="sendHTTP('/type?text=5')">5</button><button class="media" onclick="sendHTTP('/type?text=6')">6</button><button class="media" onclick="sendHTTP('/type?text=7')">7</button><button class="media" onclick="sendHTTP('/type?text=8')">8</button><button class="media" onclick="sendHTTP('/type?text=9')">9</button><button class="media" onclick="sendHTTP('/type?text=0')">0</button><button class="media" onclick="sendHTTP('/key?key=ENTER')">OK</button></div><div class="small">Number row sends digit keystrokes  useful for direct channel entry on TV apps.</div></div></div><script><!--
let wsReconnectTimer=null,sensSaveTimer=null,repeatSaveTimer=null,realtimeChangeTimer=null,logs=[];const LOG_KEY="esp32_logs";function loadLogs(){try{const s=sessionStorage.getItem(LOG_KEY);if(s)logs=JSON.parse(s)}catch(e){logs=[]}}function saveLogs(){try{sessionStorage.setItem(LOG_KEY,JSON.stringify(logs))}catch(e){}}function addLog(level,msg){logs.push({ts:new Date().toISOString(),level:level,msg:msg});if(logs.length>200)logs.shift();saveLogs();renderLogs()}function logInfo(m){addLog("info",m)}function logWarn(m){addLog("warn",m)}function logError(m){addLog("error",m)}function logSuccess(m){addLog("success",m)}function renderLogs(){const p=document.getElementById("logPanel");if(!p)return;p.innerHTML="";logs.forEach(e=>{const d=document.createElement("div");d.className="log-entry log-"+e.level;d.textContent="["+e.ts+"] "+e.level.toUpperCase()+": "+e.msg;p.appendChild(d)});p.scrollTop=p.scrollHeight}function toggleLogs(){const p=document.getElementById("logPanel");p.classList.toggle("visible");if(p.classList.contains("visible"))renderLogs()}function clearLogs(){logs=[];saveLogs();renderLogs();logInfo("Logs cleared")}loadLogs();renderLogs();logInfo("Page loaded");let socket=null,wsRetries=0;const MAX_WS_RETRIES=30;function connectWS(){if(wsRetries>=MAX_WS_RETRIES){logError(" WebSocket reconnection limit ("+MAX_WS_RETRIES+") reached.");logError("   Please refresh the page or check the connection.");return}try{socket=new WebSocket("ws://"+location.hostname+":81/");socket.onopen=()=>{wsRetries=0;logSuccess("WebSocket connected")};socket.onclose=()=>{wsRetries++;const b=Math.min(2000*Math.pow(1.5,wsRetries),30000);logWarn("WebSocket closed ("+wsRetries+"/"+MAX_WS_RETRIES+"), reconnecting in "+(b/1000).toFixed(1)+"s...");if(wsReconnectTimer)clearTimeout(wsReconnectTimer);wsReconnectTimer=setTimeout(connectWS,b)};socket.onerror=()=>{logError("WebSocket error");try{if(socket)socket.close()}catch(e){}}}catch(e){logError("WebSocket creation failed: "+e.message);wsRetries++;const b=Math.min(2000*Math.pow(1.5,wsRetries),30000);if(wsReconnectTimer)clearTimeout(wsReconnectTimer);wsReconnectTimer=setTimeout(connectWS,b)}}connectWS();function sendHTTP(url,timeout=10000){return new Promise((resolve,reject)=>{const t=setTimeout(()=>reject(new Error("HTTP request timeout after "+timeout+"ms")),timeout);fetch(url,{cache:"no-store"}).then(res=>{clearTimeout(t);if(!res.ok){const e="HTTP "+res.status+" "+res.statusText+" for "+url;logWarn(e);reject(new Error(e))}else{logInfo("HTTP OK: "+url);resolve(res)}}).catch(err=>{clearTimeout(t);logError("Fetch failed for "+url+": "+err.message);reject(err)})})}function sendMove(dx,dy){const rx=Math.max(-127,Math.min(127,Math.round(dx*sens))),ry=Math.max(-127,Math.min(127,Math.round(dy*sens)));if(socket&&socket.readyState===WebSocket.OPEN)socket.send('{"dx":'+rx+',"dy":'+ry+'}');else sendHTTP("/move?dx="+encodeURIComponent(rx)+"&dy="+encodeURIComponent(ry))}let sens=2.0,repeatInterval=100,legacyMode=false,bootProto=false,gyroEnabled=false;const SETTINGS_SAVE_DEBOUNCE_MS=800;document.getElementById("sens").addEventListener("input",function(){sens=parseFloat(this.value);document.getElementById("sensVal").textContent=sens.toFixed(1);clearTimeout(sensSaveTimer);sensSaveTimer=setTimeout(()=>{sendHTTP("/set_sensitivity?value="+encodeURIComponent(sens)).catch(err=>logWarn("Failed to save sensitivity: "+err.message))},SETTINGS_SAVE_DEBOUNCE_MS);logInfo("Sensitivity = "+sens)});document.getElementById("repeatRate").addEventListener("input",function(){repeatInterval=parseInt(this.value);document.getElementById("repeatVal").textContent=repeatInterval;clearTimeout(repeatSaveTimer);repeatSaveTimer=setTimeout(()=>{sendHTTP("/set_repeat?value="+encodeURIComponent(repeatInterval)).catch(err=>logWarn("Failed to save repeat rate: "+err.message))},SETTINGS_SAVE_DEBOUNCE_MS);logInfo("Repeat interval = "+repeatInterval)});document.getElementById("legacyCheck").addEventListener("change",function(){legacyMode=this.checked;sendHTTP("/set_legacy?value="+(legacyMode?1:0)).catch(()=>{});logInfo("Legacy mode = "+legacyMode)});document.getElementById("bootprotoCheck").addEventListener("change",function(){bootProto=this.checked;sendHTTP("/set_bootproto?value="+(bootProto?1:0)).catch(()=>{});logInfo("Boot protocol mode = "+bootProto)});document.getElementById("gyroCheck").addEventListener("change",function(){const cb=this,want=this.checked;if(!want){gyroEnabled=false;window.removeEventListener("deviceorientation",handleOrientation);sendHTTP("/set_gyro?value=0").catch(()=>{});logInfo("Gyro disabled");return}if(typeof DeviceOrientationEvent!=="undefined"&&typeof DeviceOrientationEvent.requestPermission==="function"){DeviceOrientationEvent.requestPermission().then(state=>{if(state==="granted"){gyroEnabled=true;window.addEventListener("deviceorientation",handleOrientation);sendHTTP("/set_gyro?value=1").catch(()=>{});logSuccess("Gyro permission granted and enabled")}else{gyroEnabled=false;cb.checked=false;logWarn("Gyro permission denied by user")}}).catch(err=>{gyroEnabled=false;cb.checked=false;logError("Gyro permission error: "+err.message)})}else{gyroEnabled=true;window.addEventListener("deviceorientation",handleOrientation);sendHTTP("/set_gyro?value=1").catch(()=>{});logInfo("Gyro enabled (no permission required on this device)")}});function handleOrientation(e){if(!gyroEnabled)return;const dx=Math.round((e.gamma||0)*.5),dy=Math.round((e.beta||0)*.5);if(dx!==0||dy!==0){if(socket&&socket.readyState===WebSocket.OPEN)socket.send('{"gyro":1,"dx":'+clamp(dx,-127,127)+',"dy":'+clamp(dy,-127,127)+'}');else sendHTTP("/move?dx="+encodeURIComponent(clamp(dx,-127,127))+"&dy="+encodeURIComponent(clamp(dy,-127,127)))}}function clamp(v,min,max){return Math.max(min,Math.min(max,v))}document.getElementById("txPower").addEventListener("input",function(){const v=parseInt(this.value);document.getElementById("txPowerVal").textContent=v;sendHTTP("/set_txpower?value="+v).catch(()=>{})});document.getElementById("psaveCheck").addEventListener("change",function(){sendHTTP("/set_psave?value="+(this.checked?1:0)).catch(()=>{})});function updateSTAStatus(){fetch("/sta/status",{cache:"no-store"}).then(res=>res.json()).then(data=>{const st=document.getElementById("staStatusText");st.textContent="";if(data.connected){const c=document.createElement("span");c.className="connected";c.textContent="Connected";st.appendChild(c);st.appendChild(document.createTextNode(" to "));const s=document.createElement("strong");s.textContent=data.ssid||"";st.appendChild(s);st.appendChild(document.createTextNode(" (IP: "));const ip=document.createElement("span");ip.className="ip";ip.textContent=data.ip||"";st.appendChild(ip);st.appendChild(document.createTextNode(")"))}else{const d=document.createElement("span");d.className="disconnected";d.textContent="Disconnected";st.appendChild(d);st.appendChild(document.createTextNode(" - "+(data.error||"Not connected")))}}).catch(()=>{})}setInterval(updateSTAStatus,3000);updateSTAStatus();const pad=document.getElementById("pad");let padDown=false,startX=0,startY=0,lastX=0,lastY=0,moved=false,startTime=0;const MOUSE_PAD_DEADZONE=10;pad.addEventListener("pointerdown",e=>{pad.setPointerCapture(e.pointerId);padDown=true;startX=e.clientX;startY=e.clientY;lastX=e.clientX;lastY=e.clientY;moved=false;startTime=Date.now();pad.style.borderColor="#5b9aff";e.preventDefault()});pad.addEventListener("pointermove",e=>{if(!padDown)return;const dx=e.clientX-lastX,dy=e.clientY-lastY;lastX=e.clientX;lastY=e.clientY;if(!moved&&(Math.abs(e.clientX-startX)>MOUSE_PAD_DEADZONE||Math.abs(e.clientY-startY)>MOUSE_PAD_DEADZONE))moved=true;if(moved)sendMove(dx,dy);e.preventDefault()});pad.addEventListener("pointerup",e=>{if(!padDown)return;padDown=false;pad.style.borderColor="#333";if(!moved&&Date.now()-startTime<300)sendHTTP("/click?btn=left").catch(()=>{});e.preventDefault()});pad.addEventListener("pointercancel",()=>{padDown=false;pad.style.borderColor="#333"});pad.addEventListener("lostpointercapture",()=>{padDown=false;pad.style.borderColor="#333"});let repeatTimer=null;function stopArrowRepeat(){if(repeatTimer!==null){clearInterval(repeatTimer);repeatTimer=null}}document.querySelectorAll(".arrow-row button[data-dx]").forEach(btn=>{const dx=parseInt(btn.dataset.dx),dy=parseInt(btn.dataset.dy);btn.addEventListener("pointerdown",e=>{e.preventDefault();try{btn.setPointerCapture(e.pointerId)}catch(_){}stopArrowRepeat();sendMove(dx,dy);repeatTimer=setInterval(()=>{sendMove(dx,dy)},repeatInterval)});btn.addEventListener("pointerup",stopArrowRepeat);btn.addEventListener("pointercancel",stopArrowRepeat);btn.addEventListener("lostpointercapture",stopArrowRepeat)});const mouseState={left:false,right:false};function updateMouseUI(){document.getElementById("mouseLeftDown").classList.toggle("pressed",mouseState.left);document.getElementById("mouseRightDown").classList.toggle("pressed",mouseState.right)}function mouseDown(btn){if(btn==="left"&&!mouseState.left){mouseState.left=true;sendHTTP("/down?btn=left").catch(()=>{})}else if(btn==="right"&&!mouseState.right){mouseState.right=true;sendHTTP("/down?btn=right").catch(()=>{})}updateMouseUI()}function mouseUp(btn){if(btn==="left"&&mouseState.left){mouseState.left=false;sendHTTP("/up?btn=left").catch(()=>{})}else if(btn==="right"&&mouseState.right){mouseState.right=false;sendHTTP("/up?btn=right").catch(()=>{})}updateMouseUI()}function releaseMouseButtons(){if(mouseState.left)sendHTTP("/up?btn=left").catch(()=>{});if(mouseState.right)sendHTTP("/up?btn=right").catch(()=>{});mouseState.left=false;mouseState.right=false;updateMouseUI()}function setupMouseHold(id,btn){const el=document.getElementById(id);el.addEventListener("pointerdown",e=>{e.preventDefault();try{el.setPointerCapture(e.pointerId)}catch(_){}mouseDown(btn)});el.addEventListener("pointerup",e=>{e.preventDefault();mouseUp(btn)});el.addEventListener("pointercancel",()=>{mouseUp(btn)});el.addEventListener("lostpointercapture",()=>{mouseUp(btn)})}setupMouseHold("mouseLeftDown","left");setupMouseHold("mouseRightDown","right");const modState={CTRL:false,ALT:false,SHIFT:false,WIN:false};document.querySelectorAll("#modButtons button").forEach(btn=>{btn.addEventListener("click",()=>{const mod=btn.dataset.mod;modState[mod]=!modState[mod];btn.classList.toggle("mod-active",modState[mod]);sendHTTP("/toggle_modifier?mod="+encodeURIComponent(mod)).catch(()=>{});logInfo("Sticky "+mod+" = "+modState[mod])})});const heldKeyCounts=new Map();function holdKey(code){const c=heldKeyCounts.get(code)||0;heldKeyCounts.set(code,c+1)}function releaseKey(code){const c=heldKeyCounts.get(code)||0;if(c<=1)heldKeyCounts.delete(code);else heldKeyCounts.set(code,c-1)}function releaseHeldKeys(){heldKeyCounts.forEach((c,code)=>{if(c>0)sendHTTP("/key_up?key="+encodeURIComponent(code)).catch(()=>{})});heldKeyCounts.clear();document.querySelectorAll(".mod-down").forEach(el=>el.classList.remove("mod-down"));sendHTTP("/reset_modifiers").catch(()=>{});Object.keys(modState).forEach(k=>{modState[k]=false});document.querySelectorAll("#modButtons button").forEach(btn=>btn.classList.remove("mod-active"));logInfo("All held keys/modifiers released")}async function cleanupAllHeldKeys(){stopArrowRepeat();releaseMouseButtons();try{await sendHTTP("/reset_modifiers").catch(()=>{});logInfo("Cleaned up all held keys")}catch(err){logWarn("Cleanup failed: "+err.message)}}window.addEventListener("blur",()=>{logInfo("Window blur - releasing all held keys");cleanupAllHeldKeys()});document.addEventListener("visibilitychange",()=>{if(document.hidden){logInfo("Page hidden - releasing all held keys");cleanupAllHeldKeys()}});const keyMap={Esc:"ESC",Backspace:"BACKSPACE",Tab:"TAB",CapsLock:"CAPSLOCK",Enter:"ENTER",Shift:"SHIFT",Ctrl:"CTRL",Alt:"ALT",Win:"WINDOWS",Space:"SPACE",Insert:"INSERT",Home:"HOME",PageUp:"PAGEUP",Delete:"DELETE",End:"END",PageDown:"PAGEDOWN",Up:"UP",Down:"DOWN",Left:"LEFT",Right:"RIGHT",PrtSc:"PRTSC",ScrLk:"SCRLK",Pause:"PAUSE",NumLock:"NUMLOCK",Menu:"MENU","Num /":"KP_SLASH","Num *":"KP_ASTERISK","Num -":"KP_MINUS","Num +":"KP_PLUS","Num Enter":"KP_ENTER",0:"KP_0",1:"KP_1",2:"KP_2",3:"KP_3",4:"KP_4",5:"KP_5",6:"KP_6",7:"KP_7",8:"KP_8",9:"KP_9",".":"KP_DOT"};for(let i=1;i<=12;i++)keyMap["F"+i]="F"+i;let lastClickedKey=null;function highlightKey(el){if(lastClickedKey&&lastClickedKey!==el)lastClickedKey.classList.remove("last-clicked");if(el){el.classList.add("last-clicked");lastClickedKey=el}else lastClickedKey=null}function buildKeyboard(){const grid=document.getElementById("keyboard");grid.innerHTML="";const rows=[[["Esc","w75"],["F1",""],["F2",""],["F3",""],["F4",""],["F5",""],["F6",""],["F7",""],["F8",""],["F9",""],["F10",""],["F11",""],["F12",""],["PrtSc","w75"],["ScrLk","w75"],["Pause","w75"]],[["`",""],["1",""],["2",""],["3",""],["4",""],["5",""],["6",""],["7",""],["8",""],["9",""],["0",""],["-",""],["=",""],["Backspace","w110"]],[["Tab","w75"],["q",""],["w",""],["e",""],["r",""],["t",""],["y",""],["u",""],["i",""],["o",""],["p",""],["[",""],["]",""],["\\","w75"]],[["CapsLock","w95"],["a",""],["s",""],["d",""],["f",""],["g",""],["h",""],["j",""],["k",""],["l",""],[";",""],["'",""],["Enter","w95"]],[["Shift","w125"],["z",""],["x",""],["c",""],["v",""],["b",""],["n",""],["m",""],[" ",""],["."],["/",""],["Shift","w125"]],[["Ctrl","w75"],["Win","w75"],["Alt","w75"],["Space","space"],["Alt","w75"],["Win","w75"],["Menu","w75"],["Ctrl","w75"]]];rows.forEach(row=>{const r=document.createElement("div");r.className="kb-row";row.forEach(([label,size])=>{const el=document.createElement("div");el.className="kb-key";if(size)el.classList.add(size);el.textContent=label;if(["Esc","F1","F2","F3","F4","F5","F6","F7","F8","F9","F10","F11","F12","PrtSc","ScrLk","Pause"].includes(label))el.classList.add("special");const isMod=["Shift","Ctrl","Alt","Win"].includes(label);if(isMod){el.addEventListener("pointerdown",e=>{e.preventDefault();try{el.setPointerCapture(e.pointerId)}catch(_){}const code=keyMap[label];if(!code)return;sendHTTP("/key_down?key="+encodeURIComponent(code)).catch(()=>{});holdKey(code);el.classList.add("mod-down")});el.addEventListener("pointerup",e=>{e.preventDefault();const code=keyMap[label];if(!code)return;sendHTTP("/key_up?key="+encodeURIComponent(code)).catch(()=>{});releaseKey(code);el.classList.remove("mod-down")});el.addEventListener("pointercancel",()=>{const code=keyMap[label];if(!code)return;sendHTTP("/key_up?key="+encodeURIComponent(code)).catch(()=>{});releaseKey(code);el.classList.remove("mod-down")})}else{el.addEventListener("click",()=>{const code=keyMap[label];if(code)sendHTTP("/key?key="+encodeURIComponent(code)).catch(()=>{});else if(label.length===1)sendHTTP("/type?text="+encodeURIComponent(label)).catch(()=>{});else sendHTTP("/key?key="+encodeURIComponent(label)).catch(()=>{});highlightKey(el)})}r.appendChild(el)});grid.appendChild(r)})}function buildNumpad(){const c=document.getElementById("numpad");c.innerHTML="";const keys=[["NumLock",1],["Num /",1],["Num *",1],["Num -",1],["KP_7",1],["KP_8",1],["KP_9",1],["KP_4",1],["KP_5",1],["KP_6",1],["KP_1",1],["KP_2",1],["KP_3",1],["KP_0",2],["KP_DOT",1]];keys.forEach(([label,cs])=>{const el=document.createElement("div");el.className="kb-key";if(cs===2)el.style.gridColumn="span 2";const dn={KP_0:"0",KP_1:"1",KP_2:"2",KP_3:"3",KP_4:"4",KP_5:"5",KP_6:"6",KP_7:"7",KP_8:"8",KP_9:"9",KP_DOT:"."}[label]||label;el.textContent=dn;if(label==="NumLock"){el.addEventListener("click",()=>{const code=keyMap[label];if(!code)return;sendHTTP("/key?key="+encodeURIComponent(code)).catch(()=>{});highlightKey(el)})}else{el.addEventListener("click",()=>{const code=keyMap[label];if(code)sendHTTP("/key?key="+encodeURIComponent(code)).catch(()=>{});highlightKey(el)})}c.appendChild(el)});const plus=document.createElement("div");plus.className="kb-key";plus.textContent="+";plus.style.gridColumn="4";plus.style.gridRow="2 / span 2";plus.addEventListener("click",()=>{sendHTTP("/key?key=KP_PLUS").catch(()=>{});highlightKey(plus)});c.appendChild(plus);const enter=document.createElement("div");enter.className="kb-key";enter.textContent="Enter";enter.style.gridColumn="4";enter.style.gridRow="4 / span 2";enter.addEventListener("click",()=>{sendHTTP("/key?key=KP_ENTER").catch(()=>{});highlightKey(enter)});c.appendChild(enter)}buildKeyboard();buildNumpad();function sendText(){const i=document.getElementById("textInput"),v=i.value;if(!v)return;sendHTTP("/type?text="+encodeURIComponent(v)).catch(()=>{});i.value=""}let realtimeOld="";const realInput=document.getElementById("realtimeInput");async function replaceSelectedText(nv){try{await sendHTTP("/key_down?key=CTRL").catch(()=>{});await new Promise(r=>setTimeout(r,50));await sendHTTP("/key?key=A").catch(()=>{});await new Promise(r=>setTimeout(r,50));await sendHTTP("/key_up?key=CTRL").catch(()=>{});await new Promise(r=>setTimeout(r,100));await sendHTTP("/type?text="+encodeURIComponent(nv)).catch(()=>{})}catch(err){logError("Replace text failed: "+err.message)}}realInput.addEventListener("focus",()=>{realtimeOld=realInput.value});realInput.addEventListener("input",function(){const nv=this.value;if(realtimeChangeTimer)clearTimeout(realtimeChangeTimer);realtimeChangeTimer=setTimeout(async()=>{if(nv.startsWith(realtimeOld)&&nv.length>realtimeOld.length){const ins=nv.substring(realtimeOld.length);try{await sendHTTP("/type?text="+encodeURIComponent(ins));realtimeOld=nv}catch(err){logError("Type failed: "+err.message)}return}if(realtimeOld.startsWith(nv)&&nv.length<realtimeOld.length){const dc=realtimeOld.length-nv.length;try{for(let i=0;i<dc;i++)await sendHTTP("/key?key=BACKSPACE");realtimeOld=nv}catch(err){logError("Backspace failed: "+err.message)}return}if(nv!==realtimeOld){await replaceSelectedText(nv);realtimeOld=nv}},100)});function sleep(ms){return new Promise(r=>setTimeout(r,ms))}async function testAll(){await cleanupAllHeldKeys();logInfo("=== Starting test ===");const tests=[{endpoint:"/click?btn=left",delay:200,name:"Left click"},{endpoint:"/click?btn=right",delay:200,name:"Right click"},{endpoint:"/move?dx=30&dy=0",delay:200,name:"Move right"},{endpoint:"/move?dx=0&dy=30",delay:200,name:"Move down"},{endpoint:"/wheel?delta=1",delay:200,name:"Wheel"},{endpoint:"/type?text=Hello",delay:300,name:"Type"},{endpoint:"/key?key=ENTER",delay:200,name:"Enter key"},{endpoint:"/key?key=BACKSPACE",delay:200,name:"Backspace"},{endpoint:"/toggle_modifier?mod=SHIFT",delay:200,name:"Shift toggle"},{endpoint:"/type?text=a",delay:200,name:"Type a"},{endpoint:"/toggle_modifier?mod=SHIFT",delay:200,name:"Shift untoggle"}];let p=0,f=0;for(const t of tests){try{await sendHTTP(t.endpoint);logSuccess(" "+t.name);p++;await sleep(t.delay)}catch(err){logError("- "+t.name+": "+err.message);f++}}logInfo("Test complete: "+p+" passed, "+f+" failed")}sendHTTP("/reset_modifiers").catch(()=>{});logInfo("Modifiers reset");const VALID_CONSUMER_KEYS=["VOLUME_UP","VOLUME_DOWN","MUTE","CHANNEL_UP","CHANNEL_DOWN","POWER","INPUT_MENU","INPUT_SELECT","AV_LIST","BACK","EXIT","HOME","PLAY","PAUSE","STOP","FAST_FORWARD","REWIND","NEXT","PREV","RECORD","EJECT","SEARCH","INFO","FAVORITES","RED","GREEN","YELLOW","BLUE","UP","DOWN","LEFT","RIGHT","OK"];function consumer(key){if(!VALID_CONSUMER_KEYS.includes(key)){logError("Invalid consumer key: "+key);return}sendHTTP("/consumer?key="+encodeURIComponent(key)).then(()=>logSuccess("Consumer key sent: "+key)).catch(err=>logError("Consumer key failed: "+err.message))}function updateVersionDisplay(){fetch("/update_status",{cache:"no-store"}).then(res=>res.json()).then(data=>{const v=data.current||"?";document.title="ESP32 HID Controller v"+v;const h=document.getElementById("mainHeading");if(h)h.textContent=" ESP32 HID Controller v"+v}).catch(()=>{})}fetch("/get_settings",{cache:"no-store"}).then(r=>r.json()).then(s=>{const ck=(id,v)=>{const e=document.getElementById(id);if(e)e.checked=!!v};const rg=(id,v,out)=>{const e=document.getElementById(id);if(e){e.value=v;const o=document.getElementById(out);if(o)o.textContent=v}};rg("sens",s.sens,"sensVal");rg("repeatRate",s.repeat,"repeatVal");rg("txPower",s.txpwr,"txPowerVal");ck("legacyCheck",s.legacy);ck("bootprotoCheck",s.bootproto);ck("gyroCheck",s.gyro);ck("psaveCheck",s.psave);sens=parseFloat(s.sens);repeatInterval=parseInt(s.repeat);legacyMode=!!s.legacy;bootProto=!!s.bootproto;gyroEnabled=!!s.gyro}).catch(()=>{});updateVersionDisplay();window.addEventListener("beforeunload",()=>{if(typeof wsReconnectTimer!=="undefined"&&wsReconnectTimer)clearTimeout(wsReconnectTimer);if(typeof sensSaveTimer!=="undefined"&&sensSaveTimer)clearTimeout(sensSaveTimer);if(typeof repeatSaveTimer!=="undefined"&&repeatSaveTimer)clearTimeout(repeatSaveTimer);if(typeof realtimeChangeTimer!=="undefined"&&realtimeChangeTimer)clearTimeout(realtimeChangeTimer);try{if(socket&&socket.readyState===WebSocket.OPEN)socket.close()}catch(e){}try{fetch("/reset_modifiers",{keepalive:true,cache:"no-store"})}catch(e){}logInfo("Page unloading - cleanup requested")});//--></script></body></html>
)rawliteral";
const char sta_html[] PROGMEM = R"rawliteral(
<!DOCTYPE html><html><head><meta charset="UTF-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>WiFi Settings</title><style>
body{font-family:'Segoe UI',Roboto,sans-serif;background:#0b0b0b;color:#eee;padding:20px}.container{max-width:500px;margin:0 auto;background:#1e1e1e;border-radius:16px;padding:24px;border:1px solid #333}h2{color:#5b9aff;text-align:center}label{display:block;margin:12px 0 4px;color:#aaa}input[type=text],input[type=password]{width:100%;padding:8px;background:#222;border:1px solid #444;border-radius:6px;color:#eee}input[type=checkbox]{margin-right:8px}button{padding:10px 20px;background:#5b9aff;border:none;border-radius:8px;color:#fff;font-weight:bold;cursor:pointer;margin-top:12px}button:hover{background:#3a7bbd}button.secondary{background:#444}.status-box{background:#111;padding:10px;border-radius:8px;margin:12px 0}.connected{color:#2ecc71}.disconnected{color:#e74c3c}.info{color:#aaa;font-size:14px}.network-list{max-height:200px;overflow-y:auto;background:#111;border-radius:6px;padding:4px;margin-top:6px}.network-item{padding:6px 8px;cursor:pointer;border-bottom:1px solid #222;display:flex;justify-content:space-between;align-items:center;gap:10px}.network-item:hover{background:#2a2a2a}.network-item .bssid{color:#888;font-size:12px}.network-item .rssi{color:#666;font-size:12px}.network-item .enc{color:#5b9aff;font-size:12px}.hidden-note{background:#2a2a2a;padding:8px;border-radius:6px;margin:8px 0;font-size:14px;border-left:3px solid #f39c12}.scanning-msg{text-align:center;color:#aaa;padding:10px}.error-msg{color:#e74c3c}
</style></head><body><div class="container"><h2>ðŸ”§ WiFi Settings</h2><div id="statusBox" class="status-box">Loading...</div><div class="hidden-note">âš ï¸ <strong>Hidden networks</strong> are included in scans. If your network does not broadcast its SSID, you can also manually enter the SSID and BSSID.</div><label>SSID</label><input type="text" id="ssid" placeholder="Network name"><div id="networkList" class="network-list"><div class="scanning-msg">Scanning for networks...</div></div><label>Password</label><input type="password" id="pass" placeholder="Password"><label>BSSID (MAC) <span class="info">(optional)</span></label><input type="text" id="bssid" placeholder="xx:xx:xx:xx:xx:xx"><label><input type="checkbox" id="hiddenCheck"> Hidden network</label><button onclick="connect()">Connect</button><button onclick="disconnect()" class="secondary">Disconnect</button><button onclick="forget()" class="secondary" style="background:#722">Forget</button><br><button onclick="window.location.href='/'" style="background:#333">â† Back to HID</button></div><script><!--
function sendHTTP(url,timeout=10000){return new Promise((resolve,reject)=>{const t=setTimeout(()=>reject(new Error("HTTP timeout after "+timeout+"ms")),timeout);fetch(url,{cache:"no-store"}).then(res=>{clearTimeout(t);res.ok?resolve(res):reject(new Error("HTTP "+res.status+" for "+url))}).catch(err=>{clearTimeout(t);reject(err)})})}function updateStatus(){sendHTTP("/sta/status").then(r=>r.json()).then(data=>{const box=document.getElementById("statusBox");box.textContent="";if(data.connected){const s=document.createElement("span");s.className="connected";s.textContent="Connected";box.appendChild(s);box.appendChild(document.createTextNode(" to "));const ss=document.createElement("strong");ss.textContent=data.ssid||"";box.appendChild(ss);box.appendChild(document.createElement("br"));box.appendChild(document.createTextNode("IP: "+(data.ip||"")))}else{const s=document.createElement("span");s.className="disconnected";s.textContent="Disconnected";box.appendChild(s);box.appendChild(document.createTextNode(" - "+(data.error||"Idle")))}}).catch(()=>{})}setInterval(updateStatus,2000);updateStatus();let scanAttempts=0;const MAX_SCAN_ATTEMPTS=10;function scanNetworks(){const listDiv=document.getElementById("networkList");listDiv.innerHTML='<div class="scanning-msg">Scanning...</div>';sendHTTP("/sta/scan",15000).then(r=>r.json()).then(data=>{if(data&&data.scanning){listDiv.innerHTML='<div class="scanning-msg">Scanning, please wait...</div>';scanAttempts++;if(scanAttempts<MAX_SCAN_ATTEMPTS)setTimeout(scanNetworks,2000);else{listDiv.innerHTML='<div class="scanning-msg error-msg">Scan timed out.</div>';scanAttempts=0}return}if(!Array.isArray(data))throw new Error(data.error||"Invalid scan response");if(data.length===0){listDiv.innerHTML='<div class="scanning-msg">No networks found.</div>';scanAttempts=0;return}listDiv.innerHTML="";data.forEach(net=>{const item=document.createElement("div");item.className="network-item";const left=document.createElement("span");const name=document.createElement("strong");name.textContent=net.ssid||"(hidden)";left.appendChild(name);const bssid=document.createElement("span");bssid.className="bssid";bssid.textContent=" ("+(net.bssid||"")+")";left.appendChild(bssid);const right=document.createElement("span");const enc=document.createElement("span");enc.className="enc";enc.textContent=net.encryption_str||"Unknown";right.appendChild(enc);const rssi=document.createElement("span");rssi.className="rssi";rssi.textContent=" RSSI: "+net.rssi;right.appendChild(rssi);item.appendChild(left);item.appendChild(right);item.addEventListener("click",()=>{selectNetwork(net.ssid||"",net.bssid||"")});listDiv.appendChild(item)});scanAttempts=0}).catch(err=>{listDiv.innerHTML='<div class="scanning-msg error-msg">Error scanning. Refresh to retry.</div>';scanAttempts=0;console.error(err)})}function selectNetwork(ssid,bssid){document.getElementById("ssid").value=ssid;document.getElementById("bssid").value=bssid;document.getElementById("hiddenCheck").checked=!ssid}function connect(){const ssid=document.getElementById("ssid").value.trim(),pass=document.getElementById("pass").value,bssid=document.getElementById("bssid").value.trim(),hidden=document.getElementById("hiddenCheck").checked;if(!ssid){alert("SSID required");return}const p=new URLSearchParams();p.append("ssid",ssid);p.append("pass",pass);p.append("hidden",hidden?"1":"0");if(bssid)p.append("bssid",bssid);sendHTTP("/sta/connect?"+p.toString()).then(res=>{alert("Connecting... check status.");setTimeout(updateStatus,500)}).catch(err=>alert("Failed: "+err.message))}function disconnect(){sendHTTP("/sta/disconnect").then(()=>updateStatus()).catch(()=>{})}function forget(){if(!confirm("Forget saved WiFi credentials?"))return;sendHTTP("/sta/forget").then(()=>updateStatus()).catch(()=>{})}window.onload=function(){setTimeout(scanNetworks,500)};//--></script></body></html>
)rawliteral";
const char update_html_tpl[] PROGMEM = R"rawliteral(
<!DOCTYPE html><html><head><meta charset="UTF-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>ESP32 HID - FW Update</title><style>
*{box-sizing:border-box;margin:0;padding:0}body{font-family:'Segoe UI',Roboto,sans-serif;background:#0b0b0b;color:#eee;padding:20px;min-height:100vh}.container{max-width:720px;margin:0 auto;display:flex;flex-direction:column;gap:16px}.card{background:#1e1e1e;border-radius:16px;padding:18px;border:1px solid #333;box-shadow:0 8px 20px rgba(0,0,0,.5)}h2{font-size:1.5rem;color:#5b9aff;text-align:center;margin-bottom:10px;font-weight:300;letter-spacing:1px}h3{font-size:1.1rem;color:#aaa;text-align:center;margin:18px 0 10px;font-weight:400}button{padding:8px 16px;background:#2a2a2a;color:#eee;border:1px solid #444;border-radius:8px;cursor:pointer;font-size:14px;font-weight:500;transition:.15s;user-select:none;-webkit-user-select:none}button:hover{background:#3a3a3a}button:active{background:#444}button:disabled{opacity:.5;cursor:not-allowed}button.accent{background:#2c5f8a;border-color:#3a7bbd}button.accent:hover{background:#3a7bbd}button.back{background:#333}button.warn{background:#7a4a3a;border-color:#a05a4a}input[type=text]{background:#222;border:1px solid #444;border-radius:8px;padding:8px 14px;color:#eee;font-size:14px;flex:1;min-width:180px;outline:none}input[type=text]:focus{border-color:#5b9aff}input[type=file]{background:#222;border:1px solid #444;border-radius:8px;padding:6px;color:#eee;font-size:14px;max-width:100%}.small{font-size:12px;color:#777;text-align:center;margin-top:6px}.url-row{display:flex;flex-wrap:wrap;gap:10px;justify-content:center;align-items:center;margin:6px 0}.btn-group{display:flex;flex-wrap:wrap;gap:8px;justify-content:center;margin:8px 0}.status{text-align:center;padding:10px;color:#aaa;background:#141414;border-radius:8px;margin:10px 0;border-left:3px solid #555}.status.up-to-date{border-left-color:#2ecc71;color:#2ecc71}.status.available{border-left-color:#f39c12;color:#f39c12}.status.progress{border-left-color:#5b9aff;color:#5b9aff}.status.error{border-left-color:#e74c3c;color:#e74c3c}.time-row{display:flex;flex-wrap:wrap;gap:10px;justify-content:space-between;align-items:center;background:#1a1a1a;padding:10px 14px;border-radius:8px;margin:10px 0;font-size:13px;color:#aaa;border-left:3px solid #444}.time-row select{background:#222;color:#eee;border:1px solid #444;border-radius:6px;padding:4px 8px;font-size:13px}.log-panel{background:#121212;border:1px solid #333;border-radius:8px;padding:10px;max-height:220px;overflow-y:auto;margin-top:10px;font-family:monospace;font-size:12px;white-space:pre-wrap;word-wrap:break-word;color:#b0c4de}.progress-wrap{width:100%;background:#181818;border:1px solid #333;border-radius:8px;height:16px;margin:10px 0;overflow:hidden}.progress-fill{height:100%;background:linear-gradient(90deg,#2c5f8a,#5b9aff);width:0%;transition:width .25s ease}.progress-text{text-align:center;font-size:12px;color:#aaa;margin-bottom:6px}
</style></head><body><div class="container"><div class="card"><h2>âš™ï¸ Firmware Update</h2><div id="updateStatus" class="status">Loading status...</div><div class="time-row"><span id="uptime">â± Uptime: --</span><span id="utcTime">ðŸŒ UTC: --</span><span id="localTime">ðŸ  Local: --</span><span><label>Timezone: </label><select id="tzSelect"><option value="0">UTC</option><option value="3.5" selected>UTC+3:30 (Iran)</option><option value="1">UTC+1</option><option value="2">UTC+2</option><option value="3">UTC+3</option><option value="4">UTC+4</option><option value="5.5">UTC+5:30</option><option value="8">UTC+8</option><option value="-5">UTC-5</option><option value="-8">UTC-8</option></select><input type="text" id="tzCustom" placeholder="or Â±HH:MM" style="background:#222;border:1px solid #444;border-radius:6px;padding:4px 8px;color:#eee;font-size:13px;max-width:140px"></span></div><h3>Secure OTA (Root CA + Insecure fallback)</h3><div class="btn-group"><button class="accent" id="otaSecureBtn">ðŸ”’ Start Secure OTA</button><button class="warn" id="otaInsecureBtn" style="display:none">âš ï¸ Retry Insecurely</button></div><h3>Network</h3><div class="url-row"><input type="text" id="ntp1" placeholder="NTP 1"><input type="text" id="ntp2" placeholder="NTP 2"><input type="text" id="ntp3" placeholder="NTP 3"><button onclick="saveNtp()">Save NTP</button></div><div class="url-row"><input type="text" id="mdnsName" placeholder="mDNS name (esp32-mouse)"><input type="text" id="mdnsDom" placeholder="domain (local)"><button onclick="saveMdns()">Save mDNS</button></div><div class="progress-text" id="otaProgressText">Idle</div><div class="progress-wrap"><div class="progress-fill" id="otaProgressFill"></div></div><div id="otaLog" class="log-panel">Waiting for OTA...</div><div class="small">Downloads firmware.bin from the configured Firmware URL, validates the TLS chain, and flashes on the fly.</div><h3>Auto Update (from URL)</h3><div class="url-row"><input type="text" id="verUrl" placeholder="Version URL"><input type="text" id="binUrl" placeholder="Firmware URL"><button onclick="saveUrls()">Save URLs</button></div><div class="btn-group"><button class="accent" onclick="checkUpdate()">Check for Update</button></div><div class="small" id="versionDisplay">Current version: loading...</div><h3>Manual Upload</h3><form id="uploadForm" enctype="multipart/form-data" method="POST" action="/upload" style="display:flex;flex-wrap:wrap;gap:10px;justify-content:center;align-items:center"><input type="file" name="firmware" accept=".bin"><input type="text" name="hash" placeholder="SHA-256 (optional, 64 hex chars)" style="flex:1;min-width:280px" maxlength="64" pattern="[0-9a-fA-F]{64}"><button class="accent" type="submit">Upload &amp; Update</button></form><div class="small">Paste the SHA-256 from <code>version.txt</code> to verify integrity. Leave empty to skip verification.</div><div class="small">Upload a local .bin to flash directly. Device reboots on success.</div></div><div class="card"><div class="btn-group"><button class="back" onclick="window.location.href='/'">â† Back to HID</button><button class="back" onclick="window.location.href='/sta'">ðŸ“¶ WiFi Settings</button><button class="back" onclick="window.location.href='/logs'">ðŸ“„ Raw Logs</button></div></div></div><script><!--
const DEFAULT_VER_URL="__VER_URL__",DEFAULT_BIN_URL="__BIN_URL__";let latestNewVersion="",lastUtcTimestamp=null;function sendHTTP(url,timeout=15000){return new Promise((resolve,reject)=>{const t=setTimeout(()=>reject(new Error("HTTP timeout after "+timeout+"ms")),timeout);fetch(url,{cache:"no-store"}).then(res=>{clearTimeout(t);res.ok?resolve(res):reject(new Error("HTTP "+res.status+" for "+url))}).catch(err=>{clearTimeout(t);reject(err)})})}function loadCurrentUrls(){fetch("/get_urls",{cache:"no-store"}).then(res=>res.json()).then(data=>{document.getElementById("verUrl").value=data.verUrl||DEFAULT_VER_URL;document.getElementById("binUrl").value=data.binUrl||DEFAULT_BIN_URL}).catch(()=>{document.getElementById("verUrl").value=DEFAULT_VER_URL;document.getElementById("binUrl").value=DEFAULT_BIN_URL})}function saveUrls(){const ver=document.getElementById("verUrl").value.trim(),bin=document.getElementById("binUrl").value.trim();if(!ver||!bin){alert("Both URLs required");return}sendHTTP("/set_urls?ver="+encodeURIComponent(ver)+"&bin="+encodeURIComponent(bin)).then(()=>alert("URLs saved")).catch(err=>alert("Failed to save URLs: "+err.message))}function checkUpdate(){sendHTTP("/check_update").then(()=>{alert("Update check started.");setTimeout(checkUpdateStatus,1000)}).catch(err=>alert("Failed to start update check: "+err.message))}function checkUpdateStatus(){fetch("/update_status",{cache:"no-store"}).then(res=>res.json()).then(data=>{const s=document.getElementById("updateStatus");s.classList.remove("up-to-date","available","progress","error");if(data.inProgress||data.otaRunning){s.classList.add("progress");s.textContent="â³ Update in progress...";return}if(data.available){latestNewVersion=data.new||"";s.classList.add("available");s.textContent="";const sp=document.createElement("span");sp.textContent="âš ï¸ New version "+(data.new||"?")+" available!  ";s.appendChild(sp);const b=document.createElement("button");b.className="accent";b.textContent="Trigger URL Update";b.addEventListener("click",triggerUpdate);s.appendChild(b)}else{s.classList.add("up-to-date");s.textContent="âœ… Up to date ("+(data.current||"?")+")"}}).catch(()=>{})}function triggerUpdate(){if(!confirm("Update to version "+latestNewVersion+"? The device will reboot."))return;sendHTTP("/trigger_update").then(()=>alert("Update started. Device will reboot shortly.")).catch(err=>alert("Update trigger failed: "+err.message))}function updateVersionDisplay(){fetch("/update_status",{cache:"no-store"}).then(res=>res.json()).then(data=>{const v=data.current||"?";document.getElementById("versionDisplay").textContent="Current version: "+v;document.title="ESP32 HID Controller v"+v+" - Update"}).catch(()=>{})}const otaLogDiv=document.getElementById("otaLog"),otaSecureBtn=document.getElementById("otaSecureBtn"),otaInsecureBtn=document.getElementById("otaInsecureBtn");let evtSource=null;function appendOtaLog(m){otaLogDiv.textContent+=m+"\n";otaLogDiv.scrollTop=otaLogDiv.scrollHeight}function startOta(mode){const ep=mode==="insecure"?"/start_ota_insecure":"/start_ota_secure";otaSecureBtn.disabled=true;otaInsecureBtn.style.display="none";otaLogDiv.textContent="";document.getElementById("otaProgressFill").style.width="0%";document.getElementById("otaProgressText").textContent="Starting...";sendHTTP(ep).then(()=>appendOtaLog("OTA request sent ("+mode+").")).catch(err=>{appendOtaLog("Failed: "+err.message);otaSecureBtn.disabled=false})}otaSecureBtn.addEventListener("click",()=>startOta("secure"));otaInsecureBtn.addEventListener("click",()=>startOta("insecure"));function connectSSE(){if(evtSource)evtSource.close();evtSource=new EventSource("/events");evtSource.addEventListener("log",e=>appendOtaLog(e.data));evtSource.addEventListener("ota_state",e=>{if(e.data==="running"){otaSecureBtn.disabled=true;otaInsecureBtn.style.display="none";appendOtaLog("OTA running...")}else if(e.data==="insecure_offer"){otaSecureBtn.disabled=false;otaInsecureBtn.style.display="inline-block";appendOtaLog("Secure method failed. You may retry insecurely.")}else if(e.data==="failed"){otaSecureBtn.disabled=false;appendOtaLog("OTA failed.")}else if(e.data==="rebooting"){appendOtaLog("Rebooting...")}});evtSource.addEventListener("progress",e=>{try{const d=JSON.parse(e.data);document.getElementById("otaProgressFill").style.width=d.pct+"%";document.getElementById("otaProgressText").textContent=d.pct+"% ("+(d.written/1024).toFixed(0)+" / "+(d.total/1024).toFixed(0)+" KB)"}catch(_){}});evtSource.addEventListener("time",e=>{try{const d=JSON.parse(e.data);document.getElementById("uptime").textContent="â± Uptime: "+d.uptime;document.getElementById("utcTime").textContent="ðŸŒ UTC: "+d.utc;if(d.utcTimestamp>0){lastUtcTimestamp=d.utcTimestamp;renderLocalTime()}}catch(_){}});evtSource.onerror=()=>setTimeout(connectSSE,3000)}function parseCustomOffset(s){const m=s.trim().match(/^([+-]?)(\d{1,2})(?::(\d{2}))?$/);if(!m)return null;const sign=m[1]==="-"?-1:1,h=parseInt(m[2],10),mn=m[3]?parseInt(m[3],10):0;return sign*(h+mn/60)}function currentOffset(){const c=parseCustomOffset(document.getElementById("tzCustom").value);return c!==null?c:parseFloat(document.getElementById("tzSelect").value)}function renderLocalTime(){if(lastUtcTimestamp===null)return;const d=new Date(lastUtcTimestamp*1000),offset=currentOffset(),local=new Date(d.getTime()+offset*3600000),iso=local.toISOString().replace("T"," ").slice(0,19),hh=Math.floor(Math.abs(offset)),mm=Math.round((Math.abs(offset)-hh)*60);document.getElementById("localTime").textContent="ðŸ  Local: "+iso+" (UTC"+(offset>=0?"+":"-")+String(hh).padStart(2,"0")+":"+String(mm).padStart(2,"0")+")"}document.getElementById("tzSelect").addEventListener("change",()=>{document.getElementById("tzCustom").value="";renderLocalTime()});document.getElementById("tzCustom").addEventListener("input",renderLocalTime);loadCurrentUrls();function autoFillHash(){const f=document.querySelector('input[name="hash"]');if(!f||f.value)return;fetch("/update_status",{cache:"no-store"}).then(r=>r.json()).then(d=>{if(d.hash&&d.hash.length===64){f.value=d.hash;f.title="Auto-filled from version server"}}).catch(()=>{})}window.addEventListener("load",()=>setTimeout(autoFillHash,500));updateVersionDisplay();checkUpdateStatus();setInterval(checkUpdateStatus,15000);let staOnline=false;function checkOnline(){fetch("/sta/status",{cache:"no-store"}).then(r=>r.json()).then(d=>{staOnline=!!d.connected;document.querySelectorAll("#otaSecureBtn,#otaInsecureBtn,#uploadForm button").forEach(b=>b.disabled=!staOnline);if(!staOnline){document.getElementById("updateStatus").textContent="ðŸ”Œ STA not connected - connect to Wi-Fi first.";document.getElementById("updateStatus").className="status error"}}).catch(()=>{})}window.onload=function(){checkOnline();setInterval(checkOnline,4000);connectSSE();loadNetCfg();updateVersionDisplay();checkUpdateStatus();setInterval(checkUpdateStatus,15000)};document.getElementById("uploadForm").addEventListener("submit",e=>{if(!staOnline){e.preventDefault();alert("STA not connected.")}});function loadNetCfg(){fetch("/get_settings",{cache:"no-store"}).then(r=>r.json()).then(s=>{document.getElementById("ntp1").value=s.ntp1||"";document.getElementById("ntp2").value=s.ntp2||"";document.getElementById("ntp3").value=s.ntp3||"";document.getElementById("mdnsName").value=s.mdnsName||"";document.getElementById("mdnsDom").value=s.mdnsDom||""})}function saveNtp(){const p=new URLSearchParams();p.append("s1",document.getElementById("ntp1").value.trim());p.append("s2",document.getElementById("ntp2").value.trim());p.append("s3",document.getElementById("ntp3").value.trim());fetch("/set_ntp?"+p).then(()=>alert("NTP saved")).catch(e=>alert("err "+e))}function saveMdns(){const p=new URLSearchParams();p.append("name",document.getElementById("mdnsName").value.trim());p.append("domain",document.getElementById("mdnsDom").value.trim());fetch("/set_mdns?"+p).then(()=>alert("mDNS saved (device reconnect may be needed)")).catch(e=>alert("err "+e))}window.addEventListener("beforeunload",()=>{try{if(evtSource)evtSource.close()}catch(e){}});//--></script></body></html>
)rawliteral";
String buildUpdateHtml() {
  String html = FPSTR(update_html_tpl);
  html.replace("__VER_URL__", DEFAULT_VER_URL);
  html.replace("__BIN_URL__", DEFAULT_BIN_URL);
  return html;
}
void handleUpdatePage() {
  server.send(200, "text/html", buildUpdateHtml());
}
void handleRoot() {
  // V11: default experience is the LEGACY interface (works on old TV browsers).
  // send_P streams from flash in chunks (no 37KB RAM String) => reliable, never blank.
  server.send_P(200, PSTR("text/html"), legacy_html);
}
void handleModern() {
  // Modern, polished interface for phones/tablets/PCs/modern TVs. Same backend.
  server.send_P(200, PSTR("text/html"), index_html);
}
void handleSTA() {
  server.send_P(200, PSTR("text/html"), sta_html);
}
void handleGetUpdateUrls() {
  String json = "{";
  json += "\"verUrl\":\"" + jsonEscape(updateVersionUrl) + "\",";
  json += "\"binUrl\":\"" + jsonEscape(updateBinUrl) + "\"";
  json += "}";
  server.send(200, "application/json", json);
}
// Onboard RGB: the firmware NEVER uses the RGB for status/effects. The DevKitC-1 WS2812
// data pin floats when undriven and latches a random / ROM-bootloader color, so we drive it
// to BLACK exactly ONCE at boot to keep it reliably DARK. This is the only RGB interaction.
#ifndef BOARD_RGB_LED_PIN
#define BOARD_RGB_LED_PIN 48  // ESP32-S3 DevKitC-1 onboard WS2812 data pin
#endif

void setup() {
  Serial.begin(115200);
  delay(100);
  // One-time forced-off of the floating onboard WS2812 (GPIO48). Runs once; no RGB use after.
  neopixelWrite(BOARD_RGB_LED_PIN, 0, 0, 0);
  LOG_INFO("ESP32 HID Controller v%s starting...", FW_VERSION_STR);
  // NOTE: v10.0.0 overrode the USB descriptor strings (manufacturerName/productName/
  // serialNumber) before USB.begin(). Many TV / limited USB hosts reject the device as
  // "bad USB / not synced" when those strings differ from the TinyUSB defaults, and the
  // removed settling delay worsened enumeration timing. Reverted to the v9 init sequence
  // that enumerates reliably. Do NOT add custom USB.* string setters before USB.begin().
  USB.begin();
  Keyboard.begin();
  Mouse.begin();
  ConsumerControl.begin();
  usbStartedFlag = true;
  LOG_INFO("USB HID initialised (Keyboard, Mouse, ConsumerControl)");
  checkHardwareRequirements();
  printCurrentAppPartition();
  loadSettings();
  loadUpdateUrls();

  if (bleOnlyMode) {
    // Exclusive BLE transport: USB HID + BLE GATT only. Wi-Fi / AP / WebServer / WebSocket are
    // intentionally NOT started, which is what avoids the BLE+Wi-Fi coexistence crash on this core.
    initBLE();
    LOG_INFO("BLE-only mode active: USB HID + BLE GATT ready, Wi-Fi disabled.");
    staStarted = true;  // suppress delayed STA logic in loop()
    return;
  }

  WiFi.mode(WIFI_AP);
  int bestChannel = selectBestChannel();
  LOG_INFO("Selected Wiâ€‘Fi channel: %d", bestChannel);
  WiFi.softAP(ap_ssid, ap_password, bestChannel, true);
  IPAddress apIP = WiFi.softAPIP();
  LOG_INFO("AP mode started, IP: %s", apIP.toString().c_str());
  if (MDNS.begin(mdnsHostname.c_str())) {
    MDNS.addService("http", "tcp", 80);
    LOG_INFO("mDNS started: esp32-hid.local");
  } else LOG_WARN("mDNS failed");
  configTime(0, 0, ntpServer1.c_str(), ntpServer2.c_str(), ntpServer3.c_str());
  LOG_INFO("NTP configured (attempting sync in background)");
  applyTxPower();
  applyPowerSave();
  dnsServer.start(53, "*", apIP);
  WiFi.onEvent(WiFiEvent);
  server.on("/", handleRoot);
  server.on("/modern", handleModern);
  server.on("/hid_status", handleHidStatus);
  server.on("/cmd_status", handleCmdStatus);
  server.on("/move", handleMove);
  server.on("/click", handleClick);
  server.on("/double", handleDoubleClick);
  server.on("/down", handleDown);
  server.on("/up", handleUp);
  server.on("/wheel", handleWheel);
  server.on("/set_sensitivity", handleSetSensitivity);
  server.on("/set_repeat", handleSetRepeatInterval);
  server.on("/set_legacy", handleSetLegacyMode);
  server.on("/set_bootproto", handleSetBootProtocol);
  server.on("/set_gyro", handleSetGyro);
  server.on("/set_txpower", handleSetTxPower);
  server.on("/set_psave", handleSetPowerSave);
  server.on("/consumer", handleConsumer);
  server.on("/type", handleType);
  server.on("/key", handleKeyTap);
  server.on("/key_down", handleKeyDown);
  server.on("/key_up", handleKeyUp);
  server.on("/toggle_modifier", handleToggleModifier);
  server.on("/reset_modifiers", handleResetModifiers);
  server.on("/sta", handleSTA);
  server.on("/sta/status", handleSTAStatus);
  server.on("/sta/scan", handleSTAScan);
  server.on("/sta/connect", handleSTAConnect);
  server.on("/sta/disconnect", handleSTADisconnect);
  server.on("/sta/forget", handleSTAForget);
  server.on("/logs", handleLogs);
  server.on("/set_urls", handleSetUpdateUrls);
  server.on("/check_update", handleCheckUpdate);
  server.on("/update_status", handleUpdateStatus);
  server.on("/trigger_update", handleTriggerUpdate);
  server.on(
    "/upload", HTTP_POST, []() {
      server.send(uploadOk ? 200 : 500, "text/plain", uploadMsg);
      if (uploadOk) {
        delay(1000);
        ESP.restart();
      }
    },
    handleUpload);
  server.on("/get_urls", handleGetUpdateUrls);
  server.on("/update", handleUpdatePage);
  server.on("/events", handleEvents);
  server.on("/start_ota_secure", handleStartOtaSecure);
  server.on("/start_ota_insecure", handleStartOtaInsecure);
  server.on("/get_settings", handleGetSettings);
  server.on("/set_ntp", handleSetNtp);
  server.on("/set_mdns", handleSetMdns);
  server.on("/set_ble_mode", handleSetBleMode);
  server.on("/reset_settings", handleResetSettings);
  server.begin();
  server.onNotFound([apIP]() {
    // Captive-portal style redirect only makes sense in AP mode. When STA is up,
    // redirecting to the AP IP (192.168.4.1) sends the user to a dead address
    // (a common cause of "blank page"); instead bounce to the site root.
    if (WiFi.status() == WL_CONNECTED) {
      server.sendHeader("Location", "/", true);
    } else {
      server.sendHeader("Location", "http://" + apIP.toString() + "/", true);
    }
    server.send(302, "text/plain", "");
  });
  server.begin();
  webSocket.begin();
  webSocket.onEvent(webSocketEvent);
  LOG_INFO("Setup complete.");
  staStarted = true;
  loadSTAConfig();
  if (WiFi.status() == WL_CONNECTED) checkAndUpdate();
}
void loop() {
  if (bleOnlyMode) {
    // BLE-only: no Wi-Fi/HTTP/WebSocket handling; just service BLE + HID safety.
    // Resume advertising after a disconnect (deferred out of the NimBLE callback thread).
    if (gBleAdvertisePending && millis() >= gBleAdvertiseAtMs) {
      gBleAdvertisePending = false;
      if (!gBleConnected) { BLEDevice::getAdvertising()->start(); LOG_INFO("BLE advertising resumed"); }
    }
    if (gBleCmdQueue) {
      BleCmdMsg bm;
      int bleBudget = 16;
      while (bleBudget-- > 0 && xQueueReceive(gBleCmdQueue, &bm, 0) == pdTRUE) {
        bm.s[BLE_CMD_MAXLEN - 1] = '\0';
        processBleCommand(String(bm.s));
      }
    }
    autoReleaseCheck();
    delay(2);
    return;
  }
  dnsServer.processNextRequest();
  server.handleClient();
  webSocket.loop();
  // Drain BLE command queue (executed on the main task to avoid USB/HID races).
  if (gBleCmdQueue) {
    BleCmdMsg bm;
    int bleBudget = 12;
    while (bleBudget-- > 0 && xQueueReceive(gBleCmdQueue, &bm, 0) == pdTRUE) {
      bm.s[BLE_CMD_MAXLEN - 1] = '\0';
      processBleCommand(String(bm.s));
    }
  }
  autoReleaseCheck();
  if (!staStarted && millis() > 5000UL) {
    staStarted = true;
    LOG_INFO("Delayed STA connection starting...");
    loadSTAConfig();
  }
  if (connecting && WiFi.status() != WL_CONNECTED) {
    if (millis() - connectStartTime >= CONNECT_TIMEOUT) {
      connecting = false;
      if (sta_retry_count < MAX_RETRIES) {
        sta_retry_count++;
        retryPending = true;
        lastRetryTime = millis();
        sta_status = "Retrying...";
        sta_error = "Retry " + String(sta_retry_count) + "/" + String(MAX_RETRIES) + " in " + String(RETRY_INTERVAL / 1000) + "s";
        WiFi.disconnect();
        LOG_WARN("STA timeout; retry %d/%d scheduled in %lu ms", sta_retry_count, MAX_RETRIES, RETRY_INTERVAL);
      } else {
        retryPending = false;
        sta_status = "Disconnected";
        sta_error = "Max retries exceeded";
        WiFi.disconnect();
        LOG_ERROR("STA max retries exceeded");
      }
    }
  }
  if (retryPending && !connecting && WiFi.status() != WL_CONNECTED) {
    unsigned long backoffDelay = RETRY_BACKOFF[min(sta_retry_count, (int)MAX_RETRIES - 1)];
    if (millis() - lastRetryTime >= backoffDelay) {
      retryPending = false;
      preferences.begin("wifi", true);
      String ssid = preferences.getString("ssid", "");
      String pass = preferences.getString("pass", "");
      bool hidden = preferences.getBool("hidden", false);
      String bssid = preferences.getString("bssid", "");
      preferences.end();
      if (!ssid.isEmpty()) {
        retryPending = false;
        connectSTA(ssid, pass, hidden, bssid, false);
      } else {
        retryPending = false;
        connecting = false;
        sta_status = "Disconnected";
        sta_error = "No saved credentials";
        LOG_ERROR("No saved credentials for retry");
      }
    }
  }
  static unsigned long lastUpdateCheck = 0;
  if (WiFi.status() == WL_CONNECTED && millis() - lastUpdateCheck > 86400000UL) {
    lastUpdateCheck = millis();
    xTaskCreatePinnedToCore(checkUpdateTask, "dailyCheck", 8192, NULL, 1, NULL,
                            CONFIG_ARDUINO_RUNNING_CORE);
  }
  if (sseClient && !sseClient->connected()) {
    sseClient->stop();
    delete sseClient;
    sseClient = NULL;
  }
  static unsigned long lastTimePush = 0;
  if (sseClient && sseClient->connected() && millis() - lastTimePush > 1000) {
    lastTimePush = millis();
    sendTimeUpdate();
  }
  checkIdleSleep();
  if (staSaveChannel && WiFi.status() == WL_CONNECTED) {
    staSaveChannel = false;
    uint8_t ch = 0;
    wifi_second_chan_t second;
    esp_wifi_get_channel(&ch, &second);
    if (ch > 0) {
      preferences.begin("wifi", false);
      preferences.putInt("lastChan", (int)ch);
      preferences.end();
      LOG_INFO("Saved STA channel: %d", ch);
    }
  }
  delay(1);
}

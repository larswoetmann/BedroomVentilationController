// Diagnostic sketch: prints /secrets.cfg from the SD card to Serial Monitor,
// then tries to join Wi-Fi with its wifi_ssid / wifi_password and reports the
// result. Parsing matches the controller firmware: lines starting with '#'
// are comments, the value is everything after the first '=', and surrounding
// whitespace (including Windows '\r') is trimmed.
//
// Requires Tools -> USB CDC On Boot -> Enabled. Open Serial Monitor at 115200.
// WARNING: this prints your passwords in plain text.

#include <Arduino.h>
#include <SPI.h>
#include <SD.h>
#include <WiFi.h>

constexpr char kSecretsPath[] = "/secrets.cfg";
constexpr unsigned long kWifiTimeoutMs = 20000;

const char* wifiStatusName(wl_status_t status) {
  switch (status) {
    case WL_IDLE_STATUS: return "WL_IDLE_STATUS (still trying)";
    case WL_NO_SSID_AVAIL: return "WL_NO_SSID_AVAIL (network name not found)";
    case WL_SCAN_COMPLETED: return "WL_SCAN_COMPLETED";
    case WL_CONNECTED: return "WL_CONNECTED";
    case WL_CONNECT_FAILED: return "WL_CONNECT_FAILED (often a wrong password)";
    case WL_CONNECTION_LOST: return "WL_CONNECTION_LOST";
    case WL_DISCONNECTED: return "WL_DISCONNECTED";
    default: return "unknown";
  }
}

// Prints a value between brackets with its length, so stray spaces or
// invisible characters are easy to spot.
void printValue(const char* label, const String& value) {
  Serial.printf("  %-14s [%s] (%u characters)\n", label, value.c_str(),
                static_cast<unsigned>(value.length()));
}

void listVisibleNetworks() {
  Serial.println("Scanning for visible networks...");
  const int count = WiFi.scanNetworks();
  if (count <= 0) {
    Serial.println("  No networks found.");
    return;
  }
  for (int i = 0; i < count; ++i) {
    Serial.printf("  [%s] RSSI %d dBm, channel %d\n", WiFi.SSID(i).c_str(),
                  WiFi.RSSI(i), WiFi.channel(i));
  }
  Serial.println("Note: the ESP32-S3 only supports 2.4 GHz networks.");
}

void setup() {
  Serial.begin(115200);
  while (!Serial) { delay(10); }
  delay(500);
  Serial.println();
  Serial.println("=== secrets.cfg check ===");

  SPI.begin(39, 21, 42, 45);  // SCK, MISO, MOSI, CS (Metro ESP32-S3 SD slot)
  if (!SD.begin(45, SPI, 4000000)) {
    Serial.println("ERROR: Cannot mount SD card. Insert a FAT32-formatted card and reset.");
    return;
  }

  File file = SD.open(kSecretsPath, FILE_READ);
  if (!file) {
    Serial.printf("ERROR: %s not found on the SD card.\n", kSecretsPath);
    return;
  }

  Serial.printf("--- Raw contents of %s (%u bytes) ---\n", kSecretsPath,
                static_cast<unsigned>(file.size()));
  String ssid;
  String password;
  bool foundSsid = false;
  bool foundPassword = false;
  int lineNumber = 0;
  while (file.available()) {
    String line = file.readStringUntil('\n');
    ++lineNumber;
    Serial.printf("%3d: %s\n", lineNumber, line.c_str());

    line.trim();
    if (line.isEmpty() || line[0] == '#') {
      continue;
    }
    const int separator = line.indexOf('=');
    if (separator <= 0) {
      Serial.printf("     ^ WARNING: no '=' here; the controller rejects this file.\n");
      continue;
    }
    String key = line.substring(0, separator);
    String value = line.substring(separator + 1);
    key.trim();
    value.trim();
    if (key == "wifi_ssid") {
      ssid = value;
      foundSsid = true;
    } else if (key == "wifi_password") {
      password = value;
      foundPassword = true;
    }
  }
  file.close();
  SD.end();
  Serial.println("--- End of file ---");

  Serial.println("Parsed Wi-Fi values:");
  printValue("wifi_ssid", ssid);
  printValue("wifi_password", password);
  if (!foundSsid || ssid.isEmpty()) {
    Serial.println("ERROR: wifi_ssid is missing or empty.");
    return;
  }
  if (!foundPassword) {
    Serial.println("ERROR: wifi_password is missing (use an empty value for an open network).");
    return;
  }

  Serial.printf("Connecting to [%s] (timeout %lu s)...\n", ssid.c_str(),
                kWifiTimeoutMs / 1000);
  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid.c_str(), password.c_str());
  const unsigned long startedAt = millis();
  while (WiFi.status() != WL_CONNECTED &&
         millis() - startedAt < kWifiTimeoutMs) {
    delay(250);
  }

  const wl_status_t status = WiFi.status();
  if (status == WL_CONNECTED) {
    Serial.println("SUCCESS: Connected to Wi-Fi.");
    Serial.printf("  IP address: %s\n", WiFi.localIP().toString().c_str());
    Serial.printf("  Gateway:    %s\n", WiFi.gatewayIP().toString().c_str());
    Serial.printf("  Signal:     %d dBm\n", WiFi.RSSI());
  } else {
    Serial.printf("FAILED: Could not connect. Status: %s\n", wifiStatusName(status));
    WiFi.disconnect();
    listVisibleNetworks();
  }
}

void loop() { delay(1000); }

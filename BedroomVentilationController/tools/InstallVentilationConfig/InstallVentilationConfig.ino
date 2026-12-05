#include <Arduino.h>
#include <SPI.h>
#include <SD.h>
#include "config_contents.h"
#if __has_include("secrets_contents.h")
#include "secrets_contents.h"
#define HAS_SECRETS 1
#else
#define HAS_SECRETS 0
#endif

// Writes contents to a temporary file, verifies every byte, then replaces
// path. Returns false (leaving any existing file unchanged) on failure.
bool installFile(const char* path, const char* temp, const char* contents,
                 size_t expected) {
  if (SD.exists(temp) && !SD.remove(temp)) {
    Serial.printf("ERROR: Cannot remove previous temporary file %s.\n", temp);
    return false;
  }
  File file = SD.open(temp, FILE_WRITE);
  if (!file) {
    Serial.printf("ERROR: Cannot create temporary file %s.\n", temp);
    return false;
  }
  size_t written = file.write(reinterpret_cast<const uint8_t*>(contents), expected);
  file.close();
  if (written != expected) {
    Serial.printf("ERROR: Incomplete write of %s. Reset to retry.\n", path);
    return false;
  }
  file = SD.open(temp, FILE_READ);
  bool verified = file && file.size() == expected;
  for (size_t i = 0; verified && i < expected; ++i) {
    if (file.read() != static_cast<uint8_t>(contents[i])) verified = false;
  }
  file.close();
  if (!verified) {
    Serial.printf("ERROR: Verification of %s failed. Existing file left unchanged.\n", path);
    return false;
  }
  if (SD.exists(path) && !SD.remove(path)) {
    Serial.printf("ERROR: Cannot replace existing %s. Reset to retry.\n", path);
    return false;
  }
  if (!SD.rename(temp, path)) {
    Serial.printf("ERROR: Rename failed. Verified contents remain in %s. Reset to retry.\n", temp);
    return false;
  }
  Serial.printf("SUCCESS: %s written and verified.\n", path);
  return true;
}

void setup() {
  Serial.begin(115200);
  while (!Serial) { delay(10); }
  Serial.println("Metro SD configuration installer");
  SPI.begin(39, 21, 42, 45); // SCK, MISO, MOSI, CS
  if (!SD.begin(45, SPI, 4000000)) {
    Serial.println("ERROR: Cannot mount SD card. Insert a FAT32-formatted card and reset.");
    return;
  }
  bool ok = installFile("/ventilation.cfg", "/ventilation-install.tmp",
                        kConfig, sizeof(kConfig) - 1);
#if HAS_SECRETS
  ok = ok && installFile("/secrets.cfg", "/secrets-install.tmp",
                         kSecrets, sizeof(kSecrets) - 1);
#else
  Serial.println("NOTE: secrets_contents.h not found; /secrets.cfg was not written.");
#endif
  if (ok) {
    Serial.println("Done. Upload the controller sketch now.");
  }
  SD.end();
}

void loop() { delay(1000); }

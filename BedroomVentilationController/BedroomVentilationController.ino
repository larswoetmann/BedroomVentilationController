#include <WiFi.h>
#include <USBHost.h>
#include <USBHostSerial.h>
#include <FS.h>
#include <SD.h>
#include <WebServer.h>
#include <math.h>
#include <stdlib.h>
#include <sys/time.h>
#include <time.h>
#include <EMailSender.h>
#include <HTTPClient.h>
#include <Update.h>
#include <esp_ota_ops.h>
#include <ctype.h>
#include <errno.h>
#include <math.h>

// Firmware bin and version url
const char* firmwareUrl = "https://raw.githubusercontent.com/larswoetmann/BedroomVentilationController/refs/heads/main/BedroomVentilationController/latest-release/BedroomVentilationController.ino.bin";
const char* versionUrl = "https://raw.githubusercontent.com/larswoetmann/BedroomVentilationController/refs/heads/main/BedroomVentilationController/latest-release/version.txt";
// Current firmware version
const char* currentFirmwareVersion = "1.3"; //Remember to update this, and remember to update the version number in version.txt


// Danish wall-clock time: CET in winter, CEST in summer.
constexpr char DENMARK_TIME_ZONE[] = "CET-1CEST,M3.5.0/2,M10.5.0/3";

bool getDanishLocalTime(tm& result) {
  // Reassert the timezone in case another library changed the process-wide TZ.
  setenv("TZ", DENMARK_TIME_ZONE, 1);
  tzset();
  const time_t now = time(nullptr);
  return localtime_r(&now, &result) != nullptr && result.tm_year > (2016 - 1900);
}

constexpr unsigned long WIFI_TIMEOUT_MS = 15000;
constexpr unsigned long USB_TIMEOUT_MS = 10000;
constexpr unsigned long USB_SETTLE_MS = 2000;
constexpr unsigned long REPLY_TIMEOUT_MS = 3000;
constexpr unsigned long COMMAND_QUIET_MS = 100;
constexpr unsigned long DELAY_MS = 1UL * 60UL * 1000UL;
constexpr unsigned long NIGHT_TEMPERATURE_CHECK_MS = 15UL * 60UL * 1000UL;
constexpr float NILAN_TEMPERATURE_DIVISOR = 10.0f;
constexpr char CONFIG_FILE_PATH[] = "/ventilation.cfg";
constexpr char CONFIG_TEMP_FILE_PATH[] = "/ventilation.tmp";
constexpr char CONFIG_BACKUP_FILE_PATH[] = "/ventilation.bak";
// Wi-Fi and email credentials. Kept on the SD card, never compiled into the
// firmware, because release binaries are published publicly for OTA updates.
constexpr char SECRETS_FILE_PATH[] = "/secrets.cfg";

USBHostSerialClass nilan;
bool usbHostStarted = false;
WebServer webServer(80);
bool webServerStarted = false;
unsigned long lastControlCycleAt = 0;
unsigned long lastNightTemperatureCheckAt = 0;
// -1 means unknown: no Night Mode settings written since startup.
constexpr int UNKNOWN_NIGHT_VENTILATION_REDUCTION = -1;
int activeNightVentilationReduction = UNKNOWN_NIGHT_VENTILATION_REDUCTION;
String lastCts400Result;
String lastCts400FailureCode;
String usbEnumerationLog;

constexpr size_t MODE_SETTING_COUNT = 9;
constexpr size_t FAN_MODE_SETTING_COUNT = 8;
constexpr size_t ROOM_TEMPERATURE_MODE_SETTING_INDEX = 8;
constexpr size_t IMMEDIATE_SETTING_COUNT = 12;
constexpr size_t CTS400_SETTINGS_LIST_COUNT =
    MODE_SETTING_COUNT + IMMEDIATE_SETTING_COUNT;

static_assert(FAN_MODE_SETTING_COUNT + 1 == MODE_SETTING_COUNT,
              "Mode settings must contain eight fan levels and RTS.");

// The CTS400 protocol carries a sign and five digits ("%+06d").
constexpr int CTS400_VALUE_MINIMUM = -99999;
constexpr int CTS400_VALUE_MAXIMUM = 99999;

struct Cts400SettingDefinition {
  const char* code;
  const char* key;
  const char* name;
};
const Cts400SettingDefinition& cts400ListSetting(size_t index);

const Cts400SettingDefinition MODE_SETTING_DEFINITIONS[] = {
    {"F1I", "f1i", "Supply fan level 1 (%)"},
    {"F2I", "f2i", "Supply fan level 2 (%)"},
    {"F3I", "f3i", "Supply fan level 3 (%)"},
    {"F4I", "f4i", "Supply fan level 4 (%)"},
    {"F1O", "f1o", "Extract fan level 1 (%)"},
    {"F2O", "f2o", "Extract fan level 2 (%)"},
    {"F3O", "f3o", "Extract fan level 3 (%)"},
    {"F4O", "f4o", "Extract fan level 4 (%)"},
    {"RTS", "rts", "Wanted room temperature"},
};

// Not mode-specific: these live only in the Nilan CTS400 Unit (ADR 0002).
// Order follows Nilan's own settings configuration.
const Cts400SettingDefinition IMMEDIATE_SETTING_DEFINITIONS[] = {
    {"SWT", "swt", "Summer/winter threshold"},
    {"SWD", "swd", "Summer/winter setting"},
    {"DST", "dst", "De-icing start setting"},
    {"DTI", "dti", "De-icing interval"},
    {"DSP", "dsp", "De-icing stop setting"},
    {"DMT", "dmt", "Maximum de-icing time"},
    {"DDT", "ddt", "De-icing duration setting"},
    {"FCP", "fcp", "Filter-change period"},
    {"DBS", "dbs", "Regulation dead band"},
    {"LOT", "lot", "Low outdoor-temperature setting"},
    {"LHL", "lhl", "Low-humidity fan level"},
    {"HHL", "hhl", "High-humidity fan level"},
};

static_assert(sizeof(IMMEDIATE_SETTING_DEFINITIONS) /
                      sizeof(IMMEDIATE_SETTING_DEFINITIONS[0]) ==
                  IMMEDIATE_SETTING_COUNT,
              "IMMEDIATE_SETTING_COUNT must match the definitions.");

// Keys that older ventilation.cfg files contain for settings that are no
// longer stored on the SD card. They are accepted and ignored.
const char* const LEGACY_CONFIG_KEYS[] = {"swt", "dst", "dsp", "dmt",
                                          "fcp", "dbs", "lhl", "hhl"};

// CTS400 Settings List order: mode-owned settings first, then unit settings.
bool isModeOwnedListSetting(size_t index) {
  return index < MODE_SETTING_COUNT;
}

const Cts400SettingDefinition& cts400ListSetting(size_t index) {
  return isModeOwnedListSetting(index)
             ? MODE_SETTING_DEFINITIONS[index]
             : IMMEDIATE_SETTING_DEFINITIONS[index - MODE_SETTING_COUNT];
}

enum class ControllerStatus {
  NotSet,
  Day,
  Night,
  ErrorConfiguration,
  ErrorNetwork,
  ErrorNilan,
  ErrorEmail
};

ControllerStatus status = ControllerStatus::NotSet;
// The mode last written to the CTS400 (or adopted at startup without writing).
// NotSet until the first control cycle with a valid clock. Errors recover to
// this mode, so mode settings are only written when Day or Night begins.
ControllerStatus activeMode = ControllerStatus::NotSet;
tm currentTime;

struct ControllerConfiguration {
  int nightStartMinute;
  int nightEndMinute;
  int winterStartDate;
  int winterEndDate;
  int dayModeSettings[MODE_SETTING_COUNT];
  int nightModeSettings[MODE_SETTING_COUNT];
  bool useStaticIp;
  IPAddress staticIp;
  IPAddress staticGateway;
  IPAddress staticSubnet;
  IPAddress staticDns;
  bool useNightTemperatureReduction;
  float nightTemperatureThresholdC;
  float nightVentilationReductionPerDegree;
};

ControllerConfiguration configuration;

struct ControllerSecrets {
  String wifiSsid;
  String wifiPassword;
  String emailSenderAddress;
  String emailSmtpPassword;
  String emailSenderName;
  String emailSmtpHost;
  uint16_t emailSmtpPort;
  String emailRecipientAddress;
};

ControllerSecrets secrets;

// Configured from /secrets.cfg by loadSecrets().
EMailSender emailSender("", "");

void blinkError(int count);
void handleHomepage();
void handleSettingsUpdate();
void handleCts400SettingsUpdate();
String statusName(ControllerStatus controllerStatus);
bool parseCts400Setting(const String& text, int& value);
bool parseNilanInteger(const String& raw, int& value);
bool getNilanParameter(const char* parameter, String& value);
bool setNilanParameter(const char* parameter, int value);
bool connectToNilan();
bool connectNetwork();
bool setTime();
bool parseFormConfiguration(ControllerConfiguration& updated);
bool saveConfiguration(const ControllerConfiguration& updated);
void appendCts400Input(String& page, const String& fieldName,
                       const Cts400SettingDefinition& definition, int value);

void recordUsbEnumerationLog(const char* message) {
  if (message == nullptr || usbEnumerationLog.length() >= 900) {
    return;
  }

  if (!usbEnumerationLog.isEmpty()) {
    usbEnumerationLog += '\n';
  }
  usbEnumerationLog += message;
}

String formatTime(int minuteOfDay) {
  char formatted[6];
  snprintf(formatted, sizeof(formatted), "%02d:%02d", minuteOfDay / 60,
           minuteOfDay % 60);
  return String(formatted);
}

String formatDate(int date) {
  char formatted[6];
  snprintf(formatted, sizeof(formatted), "%02d-%02d", date / 32, date % 32);
  return String(formatted);
}

String statusName(ControllerStatus controllerStatus) {
  switch (controllerStatus) {
    case ControllerStatus::NotSet: return "Waiting to configure";
    case ControllerStatus::Day: return "Day";
    case ControllerStatus::Night: return "Night";
    case ControllerStatus::ErrorConfiguration: return "Configuration error";
    case ControllerStatus::ErrorNetwork: return "Network error";
    case ControllerStatus::ErrorNilan:
      if (lastCts400FailureCode.isEmpty()) {
        return "Nilan communication error";
      }
      return String("Nilan communication error at ") + lastCts400FailureCode;
    case ControllerStatus::ErrorEmail: return "Email error";
  }
  return "Unknown";
}

String escapeHtml(const String& text) {
  String escaped;
  escaped.reserve(text.length());
  for (size_t i = 0; i < text.length(); ++i) {
    switch (text[i]) {
      case '&': escaped += "&amp;"; break;
      case '<': escaped += "&lt;"; break;
      case '>': escaped += "&gt;"; break;
      case '"': escaped += "&quot;"; break;
      case '\'': escaped += "&#39;"; break;
      default: escaped += text[i]; break;
    }
  }
  return escaped;
}

bool parseInteger(const String& text, int minimum, int maximum, int& value) {
  if (text.isEmpty()) {
    return false;
  }

  char* end;
  const long parsed = strtol(text.c_str(), &end, 10);
  if (*end != '\0' || parsed < minimum || parsed > maximum) {
    return false;
  }

  value = static_cast<int>(parsed);
  return true;
}

bool parseTime(const String& text, int& minuteOfDay) {
  if (text.length() != 5 || text[2] != ':' ||
      !isDigit(text[0]) || !isDigit(text[1]) ||
      !isDigit(text[3]) || !isDigit(text[4])) {
    return false;
  }

  const int hour = (text[0] - '0') * 10 + (text[1] - '0');
  const int minute = (text[3] - '0') * 10 + (text[4] - '0');
  if (hour > 23 || minute > 59) {
    return false;
  }

  minuteOfDay = hour * 60 + minute;
  return true;
}

bool parseDate(const String& text, int& date) {
  if (text.length() != 5 || text[2] != '-' ||
      !isDigit(text[0]) || !isDigit(text[1]) ||
      !isDigit(text[3]) || !isDigit(text[4])) {
    return false;
  }

  const int month = (text[0] - '0') * 10 + (text[1] - '0');
  const int day = (text[3] - '0') * 10 + (text[4] - '0');
  const int daysPerMonth[] = {0, 31, 29, 31, 30, 31, 30,
                              31, 31, 30, 31, 30, 31};
  if (month < 1 || month > 12 || day < 1 || day > daysPerMonth[month]) {
    return false;
  }

  date = month * 32 + day;
  return true;
}

// No per-setting limits: only a whole number the protocol can carry. The
// Nilan CTS400 Unit's own OK/rejection reply is the real check (ADR 0002).
bool parseCts400Setting(const String& text, int& value) {
  String trimmed = text;
  trimmed.trim();
  return parseInteger(trimmed, CTS400_VALUE_MINIMUM, CTS400_VALUE_MAXIMUM,
                      value);
}

// Converts a CTS400 reply such as "+00020" or "-00003" to a plain integer.
bool parseNilanInteger(const String& raw, int& value) {
  return parseCts400Setting(raw, value);
}

bool parseIpAddress(const String& text, IPAddress& address) {
  return address.fromString(text.c_str());
}

bool parseDecimal(const String& text, float minimum, float maximum,
                  float& value) {
  if (text.isEmpty()) {
    return false;
  }
  char* end;
  const float parsed = strtof(text.c_str(), &end);
  if (*end != '\0' || !isfinite(parsed) || parsed < minimum ||
      parsed > maximum) {
    return false;
  }
  value = parsed;
  return true;
}

bool loadConfiguration() {
  if (!SD.begin()) {
    return false;
  }

  File file = SD.open(CONFIG_FILE_PATH, FILE_READ);
  if (!file) {
    return false;
  }

  ControllerConfiguration loaded = {};
  bool foundNightStart = false;
  bool foundNightEnd = false;
  bool foundWinterStart = false;
  bool foundWinterEnd = false;
  bool foundDayMode[MODE_SETTING_COUNT] = {};
  bool foundNightMode[MODE_SETTING_COUNT] = {};
  bool foundStaticIp = false;
  bool foundStaticGateway = false;
  bool foundStaticSubnet = false;
  bool foundStaticDns = false;
  bool foundNightTemperatureThreshold = false;
  bool foundNightReductionPerDegree = false;

  while (file.available()) {
    String line = file.readStringUntil('\n');
    const int commentStart = line.indexOf('#');
    if (commentStart >= 0) {
      line.remove(commentStart);
    }
    line.trim();
    if (line.isEmpty()) {
      continue;
    }

    const int separator = line.indexOf('=');
    if (separator <= 0 || line.indexOf('=', separator + 1) != -1) {
      file.close();
      return false;
    }

    String key = line.substring(0, separator);
    String value = line.substring(separator + 1);
    key.trim();
    value.trim();

    bool parsed = false;
    if (key == "night_start_time" && !foundNightStart) {
      parsed = parseTime(value, loaded.nightStartMinute);
      foundNightStart = parsed;
    } else if (key == "night_end_time" && !foundNightEnd) {
      parsed = parseTime(value, loaded.nightEndMinute);
      foundNightEnd = parsed;
    } else if (key == "winter_start_date" && !foundWinterStart) {
      parsed = parseDate(value, loaded.winterStartDate);
      foundWinterStart = parsed;
    } else if (key == "winter_end_date" && !foundWinterEnd) {
      parsed = parseDate(value, loaded.winterEndDate);
      foundWinterEnd = parsed;
    } else if (key == "static_ip" && !foundStaticIp) {
      parsed = parseIpAddress(value, loaded.staticIp);
      foundStaticIp = parsed;
    } else if (key == "static_gateway" && !foundStaticGateway) {
      parsed = parseIpAddress(value, loaded.staticGateway);
      foundStaticGateway = parsed;
    } else if (key == "static_subnet" && !foundStaticSubnet) {
      parsed = parseIpAddress(value, loaded.staticSubnet);
      foundStaticSubnet = parsed;
    } else if (key == "static_dns" && !foundStaticDns) {
      parsed = parseIpAddress(value, loaded.staticDns);
      foundStaticDns = parsed;
    } else if (key == "night_temperature_threshold_c" &&
               !foundNightTemperatureThreshold) {
      parsed = parseDecimal(value, -40.0f, 50.0f,
                            loaded.nightTemperatureThresholdC);
      foundNightTemperatureThreshold = parsed;
    } else if (key == "night_ventilation_reduction_per_degree" &&
               !foundNightReductionPerDegree) {
      parsed = parseDecimal(value, 0.0f, 100.0f,
                            loaded.nightVentilationReductionPerDegree);
      foundNightReductionPerDegree = parsed;
    }

    if (!parsed) {
      for (size_t i = 0; i < MODE_SETTING_COUNT && !parsed; ++i) {
        const String dayKey = String("day_") + MODE_SETTING_DEFINITIONS[i].key;
        const String nightKey = String("night_") + MODE_SETTING_DEFINITIONS[i].key;
        if (key == dayKey && !foundDayMode[i]) {
          parsed = parseCts400Setting(value, loaded.dayModeSettings[i]);
          foundDayMode[i] = parsed;
        } else if (key == nightKey && !foundNightMode[i]) {
          parsed = parseCts400Setting(value, loaded.nightModeSettings[i]);
          foundNightMode[i] = parsed;
        }
      }
    }
    if (!parsed) {
      for (const char* legacyKey : LEGACY_CONFIG_KEYS) {
        if (key == legacyKey) {
          parsed = true;
          break;
        }
      }
    }

    if (!parsed) {
      file.close();
      return false;
    }
  }
  file.close();

  for (size_t i = 0; i < MODE_SETTING_COUNT; ++i) {
    if (!foundDayMode[i] || !foundNightMode[i]) {
      return false;
    }
  }

  if (!foundNightStart || !foundNightEnd || !foundWinterStart ||
      !foundWinterEnd ||
      loaded.nightStartMinute == loaded.nightEndMinute ||
      loaded.winterStartDate == loaded.winterEndDate ||
      (foundStaticIp || foundStaticGateway || foundStaticSubnet || foundStaticDns) &&
          !(foundStaticIp && foundStaticGateway && foundStaticSubnet && foundStaticDns) ||
      (foundNightTemperatureThreshold || foundNightReductionPerDegree) &&
          !(foundNightTemperatureThreshold && foundNightReductionPerDegree)) {
    return false;
  }

  loaded.useStaticIp = foundStaticIp;
  loaded.useNightTemperatureReduction = foundNightTemperatureThreshold;
  configuration = loaded;
  return true;
}

// Reads /secrets.cfg. Lines are "key = value"; only lines starting with '#'
// are comments, and the value is everything after the first '=', so
// passwords may contain '#' and '='. Unknown keys are rejected to catch typos.
bool loadSecrets() {
  File file = SD.open(SECRETS_FILE_PATH, FILE_READ);
  if (!file) {
    return false;
  }

  ControllerSecrets loaded;
  loaded.emailSenderName = "Bedroom Ventilation Controller";
  loaded.emailSmtpPort = 465;
  bool foundSsid = false;
  bool foundWifiPassword = false;
  bool foundSenderAddress = false;
  bool foundSmtpPassword = false;
  bool foundSmtpHost = false;
  bool foundRecipient = false;

  while (file.available()) {
    String line = file.readStringUntil('\n');
    line.trim();
    if (line.isEmpty() || line[0] == '#') {
      continue;
    }
    const int separator = line.indexOf('=');
    if (separator <= 0) {
      file.close();
      return false;
    }
    String key = line.substring(0, separator);
    String value = line.substring(separator + 1);
    key.trim();
    value.trim();

    if (key == "wifi_ssid") {
      loaded.wifiSsid = value;
      foundSsid = !value.isEmpty();
    } else if (key == "wifi_password") {
      loaded.wifiPassword = value;  // May be empty for an open network.
      foundWifiPassword = true;
    } else if (key == "email_sender_address") {
      loaded.emailSenderAddress = value;
      foundSenderAddress = !value.isEmpty();
    } else if (key == "email_smtp_password") {
      loaded.emailSmtpPassword = value;
      foundSmtpPassword = !value.isEmpty();
    } else if (key == "email_sender_name") {
      loaded.emailSenderName = value;
    } else if (key == "email_smtp_host") {
      loaded.emailSmtpHost = value;
      foundSmtpHost = !value.isEmpty();
    } else if (key == "email_smtp_port") {
      int port;
      if (!parseInteger(value, 1, 65535, port)) {
        file.close();
        return false;
      }
      loaded.emailSmtpPort = static_cast<uint16_t>(port);
    } else if (key == "email_recipient_address") {
      loaded.emailRecipientAddress = value;
      foundRecipient = !value.isEmpty();
    } else {
      file.close();
      return false;
    }
  }
  file.close();

  if (!foundSsid || !foundWifiPassword || !foundSenderAddress ||
      !foundSmtpPassword || !foundSmtpHost || !foundRecipient) {
    return false;
  }

  secrets = loaded;
  emailSender.setEMailLogin(secrets.emailSenderAddress.c_str());
  emailSender.setEMailFrom(secrets.emailSenderAddress.c_str());
  emailSender.setEMailPassword(secrets.emailSmtpPassword.c_str());
  emailSender.setNameFrom(secrets.emailSenderName.c_str());
  emailSender.setSMTPServer(secrets.emailSmtpHost.c_str());
  emailSender.setSMTPPort(secrets.emailSmtpPort);
  return true;
}

bool parseFormConfiguration(ControllerConfiguration& updated) {
  const char* requiredFields[] = {
      "night_start_time", "night_end_time", "winter_start_date",
      "winter_end_date"};
  for (const char* field : requiredFields) {
    if (!webServer.hasArg(field)) {
      return false;
    }
  }

  if (!parseTime(webServer.arg("night_start_time"), updated.nightStartMinute) ||
      !parseTime(webServer.arg("night_end_time"), updated.nightEndMinute) ||
      !parseDate(webServer.arg("winter_start_date"), updated.winterStartDate) ||
      !parseDate(webServer.arg("winter_end_date"), updated.winterEndDate) ||
      updated.nightStartMinute == updated.nightEndMinute ||
      updated.winterStartDate == updated.winterEndDate) {
    return false;
  }

  for (size_t i = 0; i < MODE_SETTING_COUNT; ++i) {
    const String dayField = String("day_") + MODE_SETTING_DEFINITIONS[i].key;
    const String nightField = String("night_") + MODE_SETTING_DEFINITIONS[i].key;
    if (!webServer.hasArg(dayField) || !webServer.hasArg(nightField) ||
        !parseCts400Setting(webServer.arg(dayField), updated.dayModeSettings[i]) ||
        !parseCts400Setting(webServer.arg(nightField), updated.nightModeSettings[i])) {
      return false;
    }
  }

  updated.useStaticIp = webServer.hasArg("use_static_ip");
  if (updated.useStaticIp &&
      (!webServer.hasArg("static_ip") || !webServer.hasArg("static_gateway") ||
       !webServer.hasArg("static_subnet") || !webServer.hasArg("static_dns") ||
       !parseIpAddress(webServer.arg("static_ip"), updated.staticIp) ||
       !parseIpAddress(webServer.arg("static_gateway"), updated.staticGateway) ||
       !parseIpAddress(webServer.arg("static_subnet"), updated.staticSubnet) ||
       !parseIpAddress(webServer.arg("static_dns"), updated.staticDns))) {
    return false;
  }

  updated.useNightTemperatureReduction =
      webServer.hasArg("use_night_temperature_reduction");
  if (updated.useNightTemperatureReduction &&
      (!webServer.hasArg("night_temperature_threshold_c") ||
       !webServer.hasArg("night_ventilation_reduction_per_degree") ||
       !parseDecimal(webServer.arg("night_temperature_threshold_c"), -40.0f,
                     50.0f, updated.nightTemperatureThresholdC) ||
       !parseDecimal(webServer.arg("night_ventilation_reduction_per_degree"),
                     0.0f, 100.0f,
                     updated.nightVentilationReductionPerDegree))) {
    return false;
  }
  return true;
}

bool saveConfiguration(const ControllerConfiguration& updated) {
  SD.remove(CONFIG_TEMP_FILE_PATH);
  File file = SD.open(CONFIG_TEMP_FILE_PATH, FILE_WRITE);
  if (!file) {
    return false;
  }

  const String nightStart = formatTime(updated.nightStartMinute);
  const String nightEnd = formatTime(updated.nightEndMinute);
  const String winterStart = formatDate(updated.winterStartDate);
  const String winterEnd = formatDate(updated.winterEndDate);
  bool wroteAll =
      file.printf("night_start_time = %s\n", nightStart.c_str()) > 0 &&
      file.printf("night_end_time = %s\n", nightEnd.c_str()) > 0 &&
      file.printf("winter_start_date = %s\n", winterStart.c_str()) > 0 &&
      file.printf("winter_end_date = %s\n", winterEnd.c_str()) > 0;
  for (size_t i = 0; i < MODE_SETTING_COUNT && wroteAll; ++i) {
    wroteAll =
        file.printf("day_%s = %d\n", MODE_SETTING_DEFINITIONS[i].key,
                    updated.dayModeSettings[i]) > 0 &&
        file.printf("night_%s = %d\n", MODE_SETTING_DEFINITIONS[i].key,
                    updated.nightModeSettings[i]) > 0;
  }
  wroteAll = wroteAll &&
      (!updated.useStaticIp ||
       (file.printf("static_ip = %s\n", updated.staticIp.toString().c_str()) > 0 &&
        file.printf("static_gateway = %s\n", updated.staticGateway.toString().c_str()) > 0 &&
        file.printf("static_subnet = %s\n", updated.staticSubnet.toString().c_str()) > 0 &&
        file.printf("static_dns = %s\n", updated.staticDns.toString().c_str()) > 0)) &&
      (!updated.useNightTemperatureReduction ||
       (file.printf("night_temperature_threshold_c = %.2f\n",
                    updated.nightTemperatureThresholdC) > 0 &&
        file.printf("night_ventilation_reduction_per_degree = %.2f\n",
                    updated.nightVentilationReductionPerDegree) > 0));
  file.close();
  if (!wroteAll) {
    SD.remove(CONFIG_TEMP_FILE_PATH);
    return false;
  }

  SD.remove(CONFIG_BACKUP_FILE_PATH);
  if (SD.exists(CONFIG_FILE_PATH) &&
      !SD.rename(CONFIG_FILE_PATH, CONFIG_BACKUP_FILE_PATH)) {
    SD.remove(CONFIG_TEMP_FILE_PATH);
    return false;
  }
  if (!SD.rename(CONFIG_TEMP_FILE_PATH, CONFIG_FILE_PATH)) {
    if (SD.exists(CONFIG_BACKUP_FILE_PATH)) {
      SD.rename(CONFIG_BACKUP_FILE_PATH, CONFIG_FILE_PATH);
    }
    return false;
  }
  SD.remove(CONFIG_BACKUP_FILE_PATH);
  return true;
}

void clearNilanInput() {
  while (nilan.available()) {
    nilan.read();
  }
}

bool readNilanLine(String& line) {
  line = "";
  unsigned long startedAt = millis();

  while (millis() - startedAt < REPLY_TIMEOUT_MS) {
    while (nilan.available()) {
      char c = static_cast<char>(nilan.read());
      if (c == '\r' || c == '\n') {
        if (!line.isEmpty()) {
          return true;
        }
      } else if (line.length() < 32) {
        line += c;
      }
    }
    delay(1);
  }

  return false;
}

bool sendNilanCommand(const String& command, String& reply) {
  clearNilanInput();
  if (nilan.write(reinterpret_cast<const uint8_t*>(command.c_str()),
                  command.length()) != command.length()) {
    blinkError(4);
    return false;
  }
  nilan.flush();
  if (!readNilanLine(reply)) {
    blinkError(5);
    return false;
  }
  delay(COMMAND_QUIET_MS);
  return true;
}

bool startUsbHost() {
#if ARDUINO_USB_CDC_ON_BOOT
  blinkError(1);
  return false;
#else
  if (!usbHostStarted) {
    usbEnumerationLog = "Starting USB host";
    usbHostStarted = USBHost.begin();
    if (!usbHostStarted) {
      recordUsbEnumerationLog("USB host task could not be started");
      blinkError(2);
      return false;
    }
    nilan.begin(9600);
    recordUsbEnumerationLog("USB host started; waiting for CDC serial device");
  }
  return usbHostStarted;
#endif
}

bool connectToNilan() {
  if (!startUsbHost()) {
    return false;
  }

  bool newlyConnected = !nilan.mounted();
  unsigned long startedAt = millis();
  while (!nilan.mounted()) {
    USBHost.task();
    if (millis() - startedAt >= USB_TIMEOUT_MS) {
      recordUsbEnumerationLog("No USB CDC serial device mounted after 10 seconds");
      blinkError(3);
      return false;
    }
    delay(10);
  }
  if (newlyConnected) {
    delay(USB_SETTLE_MS);
  }

  String reply;
  if (!sendNilanCommand("S SVC +00000\r", reply)) {
    recordUsbEnumerationLog("Nilan handshake produced no reply");
    return false;
  }
  if (reply != "OK") {
    recordUsbEnumerationLog((String("Unexpected Nilan handshake reply: ") + reply).c_str());
    return false;
  }
  return true;
}

bool setNilanParameter(const char* parameter, int value) {
  char formattedValue[7];
  snprintf(formattedValue, sizeof(formattedValue), "%+06d", value);

  String command = "S ";
  command += parameter;
  command += ' ';
  command += formattedValue;
  command += '\r';

  String reply;
  return sendNilanCommand(command, reply) && reply == "OK";
}

bool getNilanParameter(const char* parameter, String& value) {
  String command = "G ";
  command += parameter;
  command += '\r';
  return sendNilanCommand(command, value);
}

struct NilanReportField {
  const char* code;
  const char* name;
};

const NilanReportField NILAN_REPORT_FIELDS[] = {
    {"ALR", "Alarm status"},
    {"MBV", "Mainboard software version"},
    {"FL0", "Selected fan level"},
    {"GFI", "Current supply fan level"},
    {"GFO", "Current extract fan level"},
    {"GT3", "T3 extract-air temperature"},
    {"GT4", "T4 outlet-air temperature"},
    {"GT8", "T8 outdoor-air temperature"},
    {"GBS", "Bypass damper status"},
    {"GRH", "Current relative humidity"},
};

String buildNilanReport() {
  String report;
  report.reserve(3500);
  report += "<h2>CTS400 readings</h2>";
  report += "<table border=\"1\" cellpadding=\"4\" cellspacing=\"0\">";
  report += "<tr><th>Value</th><th>Code</th><th>Raw reading</th></tr>";

  for (const NilanReportField& field : NILAN_REPORT_FIELDS) {
    String value;
    const bool readOk = getNilanParameter(field.code, value);
    report += "<tr><td>";
    report += field.name;
    report += "</td><td>";
    report += field.code;
    report += "</td><td>";
    report += readOk ? escapeHtml(value) : "unavailable";
    report += "</td></tr>";
  }

  report += "</table>";
  return report;
}

// Reads every CTS400 Settings List value from the unit. A value that cannot
// be read or parsed is marked unreadable.
void readCts400SettingsList(int values[], bool readable[]) {
  for (size_t i = 0; i < CTS400_SETTINGS_LIST_COUNT; ++i) {
    String raw;
    readable[i] = getNilanParameter(cts400ListSetting(i).code, raw) &&
                  parseNilanInteger(raw, values[i]);
  }
}

const char* cts400ListGroupHeading(size_t index) {
  if (index == 0) {
    return "Mode-owned (temporary)";
  }
  if (index == MODE_SETTING_COUNT) {
    return "Unit settings";
  }
  return nullptr;
}

// Read-only table of current setting values, used in notification emails.
String buildCts400SettingsTable() {
  int values[CTS400_SETTINGS_LIST_COUNT];
  bool readable[CTS400_SETTINGS_LIST_COUNT];
  readCts400SettingsList(values, readable);

  String table;
  table.reserve(2500);
  table += "<h2>CTS400 settings</h2>";
  table += "<table border=\"1\" cellpadding=\"4\" cellspacing=\"0\">";
  table += "<tr><th>Setting</th><th>Code</th><th>Value</th></tr>";
  for (size_t i = 0; i < CTS400_SETTINGS_LIST_COUNT; ++i) {
    const char* heading = cts400ListGroupHeading(i);
    if (heading != nullptr) {
      table += "<tr><th colspan=\"3\">";
      table += heading;
      table += "</th></tr>";
    }
    table += "<tr><td>";
    table += cts400ListSetting(i).name;
    table += "</td><td>";
    table += cts400ListSetting(i).code;
    table += "</td><td>";
    table += readable[i] ? String(values[i]) : String("unavailable");
    table += "</td></tr>";
  }
  table += "</table>";
  return table;
}

// The editable CTS400 Settings List. Each readable row submits its edited
// value ("v_<code>") together with the value read at page load ("o_<code>"),
// so only changed values are sent. Unreadable rows submit nothing.
void appendCts400SettingsList(String& page) {
  int values[CTS400_SETTINGS_LIST_COUNT];
  bool readable[CTS400_SETTINGS_LIST_COUNT];
  readCts400SettingsList(values, readable);

  page += "<h2>CTS400 settings</h2>";
  page += "<p>Values are read live from the Nilan CTS400 Unit. Only changed values are sent when you press Update.</p>";
  page += "<form method=\"post\" action=\"/cts400\"><table>";
  page += "<tr><th>Code</th><th>Setting</th><th>Value</th><th></th></tr>";
  for (size_t i = 0; i < CTS400_SETTINGS_LIST_COUNT; ++i) {
    const Cts400SettingDefinition& definition = cts400ListSetting(i);
    const char* heading = cts400ListGroupHeading(i);
    if (heading != nullptr) {
      page += "<tr><th colspan=\"4\">";
      page += heading;
      page += "</th></tr>";
    }
    page += "<tr><td><code>";
    page += definition.code;
    page += "</code></td><td>";
    page += definition.name;
    page += "</td><td>";
    if (readable[i]) {
      page += "<input type=\"number\" step=\"1\" required name=\"v_";
      page += definition.code;
      page += "\" value=\"";
      page += String(values[i]);
      page += "\"><input type=\"hidden\" name=\"o_";
      page += definition.code;
      page += "\" value=\"";
      page += String(values[i]);
      page += "\">";
    } else {
      page += "<input type=\"number\" disabled placeholder=\"unavailable\">";
    }
    page += "</td><td>";
    if (isModeOwnedListSetting(i)) {
      page += "<small>temporary – reset at next mode change</small>";
    }
    page += "</td></tr>";
  }
  page += "</table><button type=\"submit\">Update</button></form>";
}

void appendSettingsRow(String& page, const char* name, const String& value) {
  page += "<tr><th>";
  page += name;
  page += "</th><td>";
  page += value;
  page += "</td></tr>";
}

void appendCts400Input(String& page, const String& fieldName,
                       const Cts400SettingDefinition& definition, int value) {
  page += "<label>";
  page += definition.name;
  page += " <input type=\"number\" step=\"1\" name=\"";
  page += fieldName;
  page += "\" required value=\"";
  page += String(value);
  page += "\"> <code>";
  page += definition.code;
  page += "</code></label>";
}

void appendTextInput(String& page, const char* fieldName, const char* label,
                     const String& value) {
  page += "<label>";
  page += label;
  page += " <input name=\"";
  page += fieldName;
  page += "\" value=\"";
  page += value;
  page += "\"></label>";
}

void appendSettings(String& page) {
  page += "<h2>Controller settings</h2>";
  page += "<p>Loaded from <code>/ventilation.cfg</code> on the SD card.</p>";
  page += "<p>Schedule times use Danish local time (Europe/Copenhagen), with automatic summer/winter time.</p>";
  page += "<table><tr><th>Setting</th><th>Value</th></tr>";
  tm localNow = {};
  if (getDanishLocalTime(localNow)) {
    char localClock[48];
    strftime(localClock, sizeof(localClock), "%Y-%m-%d %H:%M:%S %Z", &localNow);
    appendSettingsRow(page, "Controller time (Denmark)", String(localClock));
  } else {
    appendSettingsRow(page, "Controller time (Denmark)", "Not synchronized");
  }
  appendSettingsRow(page, "Night start", formatTime(configuration.nightStartMinute));
  appendSettingsRow(page, "Night end", formatTime(configuration.nightEndMinute));
  appendSettingsRow(page, "Winter start", formatDate(configuration.winterStartDate));
  appendSettingsRow(page, "Winter end (exclusive)",
                    formatDate(configuration.winterEndDate));
  appendSettingsRow(page, "Network address mode",
                    configuration.useStaticIp ? "Static" : "DHCP");
  if (configuration.useStaticIp) {
    appendSettingsRow(page, "Static IP", configuration.staticIp.toString());
    appendSettingsRow(page, "Gateway", configuration.staticGateway.toString());
    appendSettingsRow(page, "Subnet mask", configuration.staticSubnet.toString());
    appendSettingsRow(page, "DNS server", configuration.staticDns.toString());
  }
  appendSettingsRow(page, "Night temperature reduction",
                    configuration.useNightTemperatureReduction ? "Enabled" : "Disabled");
  if (configuration.useNightTemperatureReduction) {
    appendSettingsRow(page, "Reduction threshold",
                      String(configuration.nightTemperatureThresholdC, 2) + " °C");
    appendSettingsRow(page, "Reduction per degree below threshold",
                      String(configuration.nightVentilationReductionPerDegree, 2) + " percentage points");
  }
  page += "</table>";

  page += "<h2>Update controller and mode settings</h2><form method=\"post\" action=\"/settings\">";
  page += "<fieldset><legend>Schedule</legend>";
  page += "<label>Night start <input type=\"time\" name=\"night_start_time\" required value=\"";
  page += formatTime(configuration.nightStartMinute);
  page += "\"></label><label>Night end <input type=\"time\" name=\"night_end_time\" required value=\"";
  page += formatTime(configuration.nightEndMinute);
  page += "\"></label><label>Winter start (MM-DD) <input name=\"winter_start_date\" pattern=\"[0-9]{2}-[0-9]{2}\" required value=\"";
  page += formatDate(configuration.winterStartDate);
  page += "\"></label><label>Winter end (MM-DD) <input name=\"winter_end_date\" pattern=\"[0-9]{2}-[0-9]{2}\" required value=\"";
  page += formatDate(configuration.winterEndDate);
  page += "\"></label></fieldset>";

  page += "<fieldset><legend>Day Mode CTS400 settings</legend>";
  for (size_t i = 0; i < MODE_SETTING_COUNT; ++i) {
    appendCts400Input(page, String("day_") + MODE_SETTING_DEFINITIONS[i].key,
                      MODE_SETTING_DEFINITIONS[i], configuration.dayModeSettings[i]);
  }
  page += "</fieldset><fieldset><legend>Night Mode CTS400 settings</legend>";
  for (size_t i = 0; i < MODE_SETTING_COUNT; ++i) {
    appendCts400Input(page, String("night_") + MODE_SETTING_DEFINITIONS[i].key,
                      MODE_SETTING_DEFINITIONS[i], configuration.nightModeSettings[i]);
  }
  page += "</fieldset><p>Mode settings are saved now and written to the CTS400 when that mode begins (not at startup).</p>";
  page += "<fieldset><legend>Night outdoor-temperature reduction</legend>";
  page += "<label><input type=\"checkbox\" name=\"use_night_temperature_reduction\"";
  if (configuration.useNightTemperatureReduction) {
    page += " checked";
  }
  page += "> Reduce night fan levels when outdoor air is colder</label>";
  page += "<label>Maximum outdoor temperature (°C) <input type=\"number\" name=\"night_temperature_threshold_c\" min=\"-40\" max=\"50\" step=\"0.1\" value=\"";
  page += configuration.useNightTemperatureReduction ?
              String(configuration.nightTemperatureThresholdC, 2) : "";
  page += "\"></label><label>Reduction per degree (percentage points) <input type=\"number\" name=\"night_ventilation_reduction_per_degree\" min=\"0\" max=\"100\" step=\"0.1\" value=\"";
  page += configuration.useNightTemperatureReduction ?
              String(configuration.nightVentilationReductionPerDegree, 2) : "";
  page += "\"></label><p>For example, 10 °C and 2.5 reduces each night fan level by 5 percentage points at 8 °C.</p></fieldset>";
  page += "<fieldset><legend>Network</legend>";
  page += "<label><input type=\"checkbox\" name=\"use_static_ip\"";
  if (configuration.useStaticIp) {
    page += " checked";
  }
  page += "> Use a static IP address</label>";
  appendTextInput(page, "static_ip", "IP address",
                  configuration.useStaticIp ? configuration.staticIp.toString() : "");
  appendTextInput(page, "static_gateway", "Gateway",
                  configuration.useStaticIp ? configuration.staticGateway.toString() : "");
  appendTextInput(page, "static_subnet", "Subnet mask",
                  configuration.useStaticIp ? configuration.staticSubnet.toString() : "");
  appendTextInput(page, "static_dns", "DNS server",
                  configuration.useStaticIp ? configuration.staticDns.toString() : "");
  page += "<p>Restart the controller after changing network settings.</p></fieldset>";
  page += "<button type=\"submit\">Save settings</button></form>";
}

void handleHomepage() {
  String page;
  page.reserve(12000);
  page += "<!doctype html><html lang=\"en\"><head>";
  page += "<meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">";
  // No auto-refresh: it would discard values being edited in the settings list.
  page += "<title>Bedroom ventilation</title>";
  page += "<style>body{font-family:system-ui,sans-serif;max-width:900px;margin:2rem auto;padding:0 1rem;color:#17211b}"
          "table{border-collapse:collapse;width:100%;margin:1rem 0 2rem}th,td{border:1px solid #ccd5cf;padding:.55rem;text-align:left}"
          "th{background:#edf4ef}h1{margin-bottom:.2rem}.status{font-weight:700;color:#0a6b32}code{background:#eef1ef;padding:.1rem .25rem}</style>";
  page += "</head><body><h1>Bedroom ventilation</h1><p class=\"status\">Controller status: ";
  page += statusName(status);
  page += "</p>";
  if (!lastCts400Result.isEmpty()) {
    String result = escapeHtml(lastCts400Result);
    result.replace("\n", "<br>");
    page += "<p>";
    page += result;
    page += "</p>";
  }

  appendSettings(page);
  page += "<h2>Nilan CTS400 Unit</h2>";
  page += "<p>This page reads the CTS400 settings and readings when opened. It can take a few seconds.</p>";
  if (connectToNilan()) {
    appendCts400SettingsList(page);
    page += buildNilanReport();
  } else {
    page += "<p>Unable to connect to the Nilan unit.</p>";
  }
  page += "</body></html>";
  webServer.send(200, "text/html; charset=utf-8", page);
}

void handleSettingsUpdate() {
  ControllerConfiguration updated = {};
  if (!parseFormConfiguration(updated)) {
    webServer.send(400, "text/plain",
                   "Invalid settings. Check the time, date, and fan-level values.");
    return;
  }
  if (!saveConfiguration(updated)) {
    webServer.send(500, "text/plain",
                   "Could not save ventilation.cfg to the SD card.");
    return;
  }

  configuration = updated;
  lastCts400Result = "Mode settings saved; they will apply when the relevant mode begins.";
  webServer.sendHeader("Location", "/");
  webServer.send(303);
}

bool sendCts400UpdateEmail(const String& changesHtml) {
  if (!connectNetwork()) {
    return false;
  }
  EMailSender::EMailMessage message;
  message.subject = "Bedroom ventilation CTS400 settings updated";
  message.message = "<p>CTS400 settings were updated from the Local Control Page.</p>";
  message.message += changesHtml;
  return emailSender.send(secrets.emailRecipientAddress.c_str(), message).status;
}

// Sends every changed CTS400 Settings List value to the unit, continuing
// past failures. The redirect reloads the page, which re-reads every value
// from the unit. Failures deliberately do not set ErrorNilan: that would make
// the control loop re-apply the mode and wipe successful Temporary CTS400 Edits.
void handleCts400SettingsUpdate() {
  int newValues[CTS400_SETTINGS_LIST_COUNT];
  int oldValues[CTS400_SETTINGS_LIST_COUNT];
  bool changed[CTS400_SETTINGS_LIST_COUNT] = {};
  size_t changedCount = 0;

  for (size_t i = 0; i < CTS400_SETTINGS_LIST_COUNT; ++i) {
    const char* code = cts400ListSetting(i).code;
    const String newField = String("v_") + code;
    const String oldField = String("o_") + code;
    if (!webServer.hasArg(newField) || !webServer.hasArg(oldField)) {
      continue;  // Unreadable at page load: never sent.
    }
    if (!parseCts400Setting(webServer.arg(newField), newValues[i]) ||
        !parseCts400Setting(webServer.arg(oldField), oldValues[i])) {
      webServer.send(400, "text/plain",
                     String("Invalid value for ") + code +
                         ". Use a whole number.");
      return;
    }
    changed[i] = newValues[i] != oldValues[i];
    if (changed[i]) {
      ++changedCount;
    }
  }

  if (changedCount == 0) {
    lastCts400Result = "No CTS400 settings changed.";
    webServer.sendHeader("Location", "/");
    webServer.send(303);
    return;
  }

  const bool connected = connectToNilan();
  String result = "CTS400 update:";
  String emailRows;
  size_t failedCount = 0;
  for (size_t i = 0; i < CTS400_SETTINGS_LIST_COUNT; ++i) {
    if (!changed[i]) {
      continue;
    }
    const Cts400SettingDefinition& definition = cts400ListSetting(i);
    const bool ok = connected && setNilanParameter(definition.code, newValues[i]);
    if (!ok) {
      ++failedCount;
    }
    const String change = String(oldValues[i]) + " → " + String(newValues[i]);
    result += String("\n") + definition.code + " " + change +
              (ok ? ": updated" : ": FAILED");
    emailRows += String("<tr><td>") + definition.name + "</td><td>" +
                 definition.code + "</td><td>" + change + "</td><td>" +
                 (ok ? "Updated" : "Failed") + "</td></tr>";
  }

  lastCts400FailureCode = "";
  if (!connected) {
    result += "\nCould not connect to the Nilan CTS400 Unit.";
  }

  String emailHtml =
      "<table border=\"1\" cellpadding=\"4\" cellspacing=\"0\">"
      "<tr><th>Setting</th><th>Code</th><th>Change</th><th>Result</th></tr>";
  emailHtml += emailRows;
  emailHtml += "</table>";
  emailHtml += String("<p>") + String(changedCount - failedCount) + " of " +
               String(changedCount) + " changes succeeded.</p>";
  if (!sendCts400UpdateEmail(emailHtml)) {
    result += "\nThe email notification could not be sent.";
  }

  lastCts400Result = result;
  webServer.sendHeader("Location", "/");
  webServer.send(303);
}

bool applyModeSettings(const int settings[], bool includeRoomTemperature) {
  lastCts400FailureCode = "";
  for (size_t i = 0; i < MODE_SETTING_COUNT; ++i) {
    if (!includeRoomTemperature && i == ROOM_TEMPERATURE_MODE_SETTING_INDEX) {
      continue;
    }
    if (!setNilanParameter(MODE_SETTING_DEFINITIONS[i].code, settings[i])) {
      lastCts400FailureCode = MODE_SETTING_DEFINITIONS[i].code;
      return false;
    }
  }
  return true;
}

bool getOutdoorTemperature(float& temperatureC) {
  String rawTemperature;
  if (!getNilanParameter("GT8", rawTemperature)) {
    return false;
  }

  char* end;
  const float rawValue = strtof(rawTemperature.c_str(), &end);
  if (*end != '\0' || !isfinite(rawValue)) {
    return false;
  }
  temperatureC = rawValue / NILAN_TEMPERATURE_DIVISOR;
  return true;
}

bool calculateNightVentilationReduction(int& reduction) {
  reduction = 0;

  if (configuration.useNightTemperatureReduction) {
    float outdoorTemperatureC;
    if (!getOutdoorTemperature(outdoorTemperatureC)) {
      return false;
    }
    const float degreesBelowThreshold =
        configuration.nightTemperatureThresholdC - outdoorTemperatureC;
    if (degreesBelowThreshold > 0.0f) {
      reduction = static_cast<int>(roundf(
          degreesBelowThreshold * configuration.nightVentilationReductionPerDegree));
    }
  }

  return true;
}

bool applyNightVentilationForTemperature() {
  int reduction;
  if (!calculateNightVentilationReduction(reduction)) {
    return false;
  }

  if (activeNightVentilationReduction == UNKNOWN_NIGHT_VENTILATION_REDUCTION) {
    // Started during Night Mode without writing: record the current step and
    // only write when it changes.
    activeNightVentilationReduction = reduction;
    return true;
  }
  if (reduction == activeNightVentilationReduction) {
    return true;
  }
  for (size_t i = 0; i < FAN_MODE_SETTING_COUNT; ++i) {
    const int value = max(0, configuration.nightModeSettings[i] - reduction);
    if (!setNilanParameter(MODE_SETTING_DEFINITIONS[i].code, value)) {
      lastCts400FailureCode = MODE_SETTING_DEFINITIONS[i].code;
      return false;
    }
  }
  activeNightVentilationReduction = reduction;
  return true;
}

bool applyNightModeSettings() {
  int settings[MODE_SETTING_COUNT];
  memcpy(settings, configuration.nightModeSettings, sizeof(settings));

  int reduction;
  if (!calculateNightVentilationReduction(reduction)) {
    return false;
  }
  for (size_t i = 0; i < FAN_MODE_SETTING_COUNT; ++i) {
    settings[i] = max(0, settings[i] - reduction);
  }
  if (!applyModeSettings(settings, true)) {
    return false;
  }
  activeNightVentilationReduction = reduction;
  return true;
}

bool isWinterMode(const tm& currentTime) {
  const int currentDate = (currentTime.tm_mon + 1) * 32 + currentTime.tm_mday;
  if (configuration.winterStartDate < configuration.winterEndDate) {
    return currentDate >= configuration.winterStartDate &&
           currentDate < configuration.winterEndDate;
  }
  return currentDate >= configuration.winterStartDate ||
         currentDate < configuration.winterEndDate;
}

bool isNightTime(const tm& currentTime) {
  int minuteOfDay = currentTime.tm_hour * 60 + currentTime.tm_min;
  if (configuration.nightStartMinute < configuration.nightEndMinute) {
    return minuteOfDay >= configuration.nightStartMinute &&
           minuteOfDay < configuration.nightEndMinute;
  }
  return minuteOfDay >= configuration.nightStartMinute ||
         minuteOfDay < configuration.nightEndMinute;
}

void startNight() {
  lastCts400FailureCode = "";
  if (!connectToNilan() || !applyNightModeSettings()) {
    lastCts400Result = "Could not apply Night Mode settings.";
    if (!lastCts400FailureCode.isEmpty()) {
      lastCts400Result += String(" Failed at ") + lastCts400FailureCode + ".";
    }
    status = ControllerStatus::ErrorNilan;
    return;
  }

  status = ControllerStatus::Night;
  activeMode = ControllerStatus::Night;
  lastNightTemperatureCheckAt = millis();
  return;
}

void stopNight(const tm& currentTime) {
  lastCts400FailureCode = "";
  if (!connectToNilan() ||
      !applyModeSettings(configuration.dayModeSettings, isWinterMode(currentTime))) {
    lastCts400Result = "Could not apply Day Mode settings.";
    if (!lastCts400FailureCode.isEmpty()) {
      lastCts400Result += String(" Failed at ") + lastCts400FailureCode + ".";
    }
    status = ControllerStatus::ErrorNilan;
    return;
  }

  status = ControllerStatus::Day;
  activeMode = ControllerStatus::Day;
  lastNightTemperatureCheckAt = 0;
  return;
}

bool connectNetwork() {
  if (WiFi.status() == WL_CONNECTED) {
    return true;
  }

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  if (configuration.useStaticIp &&
      !WiFi.config(configuration.staticIp, configuration.staticGateway,
                   configuration.staticSubnet, configuration.staticDns)) {
    return false;
  }
  WiFi.begin(secrets.wifiSsid.c_str(), secrets.wifiPassword.c_str());

  unsigned long startedAt = millis();
  while (WiFi.status() != WL_CONNECTED) {
    if (millis() - startedAt >= WIFI_TIMEOUT_MS) {
      return false;
    }
    delay(250);
  }
  return true;
}

bool setTime() {
  // Clear the previously synchronized time so getLocalTime() must wait for a
  // fresh NTP result rather than accepting an old, drifting timestamp.
  timeval invalidTime = {};
  settimeofday(&invalidTime, nullptr);

  configTzTime(DENMARK_TIME_ZONE, "pool.ntp.org", "time.cloudflare.com");
  tm synchronizedTime;
  return getLocalTime(&synchronizedTime, WIFI_TIMEOUT_MS);
}

bool connectNetworkAndSetTime() {
  if (!connectNetwork()) {
    return false;
  }

  return setTime();
}

void startWebServer() {
  if (webServerStarted) {
    return;
  }

  webServer.on("/", HTTP_GET, handleHomepage);
  webServer.on("/settings", HTTP_POST, handleSettingsUpdate);
  webServer.on("/cts400", HTTP_POST, handleCts400SettingsUpdate);
  webServer.onNotFound([]() {
    webServer.send(404, "text/plain", "Not found");
  });
  webServer.begin();
  webServerStarted = true;
}

void sendEmailNotification() {
  EMailSender::EMailMessage message;
  const bool configurationSucceeded =
      status == ControllerStatus::Day || status == ControllerStatus::Night;

  if (configurationSucceeded) {
    message.subject = "Bedroom ventilation controller success";
    message.message = "<p>The controller configured the Nilan unit.</p>";
    message.message += buildNilanReport();
    message.message += buildCts400SettingsTable();
  } else {
    message.subject = "Bedroom ventilation controller error";
    message.message =
        "The controller could not communicate with or configure the Nilan unit.";
    if (!usbEnumerationLog.isEmpty()) {
      message.message += "<p><strong>USB enumeration log</strong><br>";
      message.message += escapeHtml(usbEnumerationLog);
      message.message.replace("\n", "<br>");
      message.message += "</p>";
    }
  }

  if (connectNetwork()) {
    const EMailSender::Response response = emailSender.send(secrets.emailRecipientAddress.c_str(), message);
    if (!response.status) {
      status = ControllerStatus::ErrorEmail;
    }

    if(!setTime()) { //to make sure it does not drift
      status = ControllerStatus::ErrorNetwork;
    }

  } else {
    status = ControllerStatus::ErrorNetwork;
  }
}

void blinkError(int count) {
  for (int i = 0; i < count; ++i) {
    digitalWrite(LED_BUILTIN, HIGH);
    delay(400);
    digitalWrite(LED_BUILTIN, LOW);
    delay(400);
  }
}

void blinkLong() {
  digitalWrite(LED_BUILTIN, HIGH);
  delay(4000);
  digitalWrite(LED_BUILTIN, LOW);
  delay(400);
}

void setup() {
  pinMode(LED_BUILTIN, OUTPUT);
  digitalWrite(LED_BUILTIN, LOW);
  if (!loadConfiguration() || !loadSecrets()) {
    status = ControllerStatus::ErrorConfiguration;
    return;
  }
  if (!connectNetworkAndSetTime()) {
    status = ControllerStatus::ErrorNetwork;
  } else {
    checkForFirmwareUpdate();
    startWebServer();
  }
}

void loop() {
  if (usbHostStarted) {
    USBHost.task();
  }

  if (webServerStarted) {
    webServer.handleClient();
  }

  if (lastControlCycleAt != 0 &&
      millis() - lastControlCycleAt < DELAY_MS) {
    delay(10);
    return;
  }
  lastControlCycleAt = millis();

  if (status == ControllerStatus::ErrorConfiguration) {
    blinkError(1);
    if (loadConfiguration() && loadSecrets()) {
      status = ControllerStatus::NotSet;
    }
    return;
  }

  if (!getDanishLocalTime(currentTime)) {
    status = ControllerStatus::ErrorNetwork;
    if (connectNetworkAndSetTime()) {
      startWebServer();
      status = activeMode;
    }
    return;
  }
  const bool nightTime = isNightTime(currentTime);

  if (activeMode == ControllerStatus::NotSet) {
    // Startup: adopt the scheduled mode without writing to the CTS400.
    // Mode settings are written only when Night or Day begins.
    activeMode = nightTime ? ControllerStatus::Night : ControllerStatus::Day;
    status = activeMode;
    if (nightTime) {
      lastNightTemperatureCheckAt = millis();
    }
    lastCts400Result = String("Started in ") + statusName(activeMode) +
        " Mode. CTS400 settings were not written; they are written when the next mode begins.";
    return;
  }

  bool statusChanged = false;
  if (status == ControllerStatus::Day && nightTime) {
    startNight();
    statusChanged = true;
  } else if (status == ControllerStatus::Night && !nightTime) {
    stopNight(currentTime);
    statusChanged = true;
  }

  if (!statusChanged && status == ControllerStatus::Night &&
      configuration.useNightTemperatureReduction &&
      millis() - lastNightTemperatureCheckAt >= NIGHT_TEMPERATURE_CHECK_MS) {
    lastNightTemperatureCheckAt = millis();
    lastCts400FailureCode = "";
    if (!connectToNilan() || !applyNightVentilationForTemperature()) {
      lastCts400Result = "Could not apply Night Mode temperature adjustment.";
      if (!lastCts400FailureCode.isEmpty()) {
        lastCts400Result += String(" Failed at ") + lastCts400FailureCode + ".";
      }
      status = ControllerStatus::ErrorNilan;
    }
  }

  if(statusChanged) {
    sendEmailNotification();
  }

  blinkLong();

  if (status == ControllerStatus::ErrorNetwork) {
    blinkError(2);
    if (connectNetworkAndSetTime()) {
      startWebServer();
      status = activeMode;
    }
  } else if (status == ControllerStatus::ErrorNilan) {
    // A failed mode change leaves activeMode on the old mode, so the change is
    // retried next cycle. A failed temperature adjustment is retried at the
    // next 15-minute check without rewriting the mode.
    blinkError(3);
    status = activeMode;
  } else if (status == ControllerStatus::ErrorEmail) {
    blinkError(4);
    status = activeMode;
  }

}

#pragma region update
void checkForFirmwareUpdate() {
  if (WiFi.status() != WL_CONNECTED) {
    return;
  }

  // Step 1: Fetch the latest version from GitHub
  String latestVersion = fetchLatestVersion();
  if (latestVersion == "") {
    blinkError(2);
    return;
  }

  // Step 2: Compare versions
  if (latestVersion != currentFirmwareVersion) {
    downloadAndApplyFirmware();
  } 
}

String fetchLatestVersion() {
  HTTPClient http;
  http.begin(versionUrl);

  int httpCode = http.GET();
  if (httpCode == HTTP_CODE_OK) {
    String latestVersion = http.getString();
    latestVersion.trim();  // Remove any extra whitespace
    http.end();
    return latestVersion;
  } else {
    blinkError(2);
    http.end();
    return "";
  }
}

void downloadAndApplyFirmware() {
  HTTPClient http;
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.begin(firmwareUrl);

  int httpCode = http.GET();

  if (httpCode == HTTP_CODE_OK) {
    int contentLength = http.getSize();

    if (contentLength > 0) {
      WiFiClient* stream = http.getStreamPtr();
      if (startOTAUpdate(stream, contentLength)) {
        delay(2000);
        ESP.restart();
      } else {
        blinkError(2);
      }
    } else {
      blinkError(2);
    }
  } else {
    blinkError(2);
  }
  http.end();
}

bool startOTAUpdate(WiFiClient* client, int contentLength) {
  if (!Update.begin(contentLength)) {
    return false;
  }

  size_t written = 0;
  int progress = 0;
  int lastProgress = 0;

  // Timeout variables
  const unsigned long timeoutDuration = 120*1000;  // 120 seconds timeout
  unsigned long lastDataTime = millis();

  while (written < contentLength) {
    if (client->available()) {
      uint8_t buffer[128];
      size_t len = client->read(buffer, sizeof(buffer));
      if (len > 0) {
        Update.write(buffer, len);
        written += len;
        lastDataTime = millis();

        // Calculate and print progress
        progress = (written * 100) / contentLength;
        if (progress != lastProgress) {
          lastProgress = progress;
        }
      }
    }
    // Check for timeout
    if (millis() - lastDataTime > timeoutDuration) {
      Update.abort();
      return false;
    }

    yield();
  }

  if (written != contentLength) {
    Update.abort();
    return false;
  }

  if (!Update.end()) {
    return false;
  }

  sendUpdateEmailNotification();
  return true;
}

void sendUpdateEmailNotification() {
  EMailSender::EMailMessage message;
  message.subject = "Bedroom ventilation controller updated";
  message.message = "<p>The controller software updated.</p>";
  const EMailSender::Response response = emailSender.send(secrets.emailRecipientAddress.c_str(), message);
}
#pragma endregion

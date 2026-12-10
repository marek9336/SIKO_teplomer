#include "secrets.h"

// ============================================================================
//  Deska se pozná automaticky podle zvoleného čipu v Arduino IDE:
//   - ESP32-C3 (kancelář)      -> Wi-Fi, výchozí čidlo DS18B20/NTC
//   - ESP32-P4 (Waveshare ETH) -> Ethernet (IP101), výchozí čidlo DHT11
//  Piny a názvy jdou přepsat v secrets.h (viz secrets.h.template).
// ============================================================================
#if CONFIG_IDF_TARGET_ESP32P4
#define BOARD_HAS_ETH 1
#define BOARD_NAME "ESP32-P4-ETH"
#else
#define BOARD_HAS_ETH 0
#define BOARD_NAME "ESP32-C3"
#endif

// DS18B20 (OneWire) – na P4 standardně vypnuto (knihovna OneWire P4 nemusí podporovat)
#ifndef ENABLE_DS18B20
#if BOARD_HAS_ETH
#define ENABLE_DS18B20 0
#else
#define ENABLE_DS18B20 1
#endif
#endif

#include <WebServer.h>
#include <EEPROM.h>
#if ENABLE_DS18B20
#include <OneWire.h>
#include <DallasTemperature.h>
#endif
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <driver/gpio.h>
#include <time.h>
#include <esp_chip_info.h>
#include <SHA2Builder.h>  // knihovna Hash z jádra esp32 (3.3+ i 4.x)
#define USE_SHA2BUILDER 1
#if BOARD_HAS_ETH
#include <ETH.h>
#include <NetworkClientSecure.h>
typedef NetworkClientSecure SecureClient;
typedef NetworkClient PlainClient;
// Na ESP32-P4-ETH vede USB-C přes převodník CH343 na UART0. Kdyby bylo v IDE zapnuté
// „USB CDC On Boot“ (výchozí v jádře 4.x), šel by Serial do nezapojeného USB-JTAG -> vynutit UART0.
#if ARDUINO_USB_CDC_ON_BOOT
#undef Serial
#define Serial Serial0
#endif
#else
#include <WiFi.h>
#include <DNSServer.h>
#include <esp_wifi.h>
#include <WiFiClientSecure.h>
typedef WiFiClientSecure SecureClient;
typedef WiFiClient PlainClient;
#endif
#include <Update.h>
#include <math.h>
#include <esp_ota_ops.h>
#include <esp_err.h>
#include <Preferences.h>

#define FW_VERSION "1.2.3"
#if BOARD_HAS_ETH
#define FW_BUILD_TARGET "esp32:esp32:esp32p4"
#else
#define FW_BUILD_TARGET "esp32:esp32:esp32c3"
#endif

// chip_id v hlavičce firmware (.bin, bajty 12-13) – OTA odmítne binárku pro jiný čip
#if defined(CONFIG_IDF_FIRMWARE_CHIP_ID)
#define FW_CHIP_ID CONFIG_IDF_FIRMWARE_CHIP_ID
#elif CONFIG_IDF_TARGET_ESP32P4
#define FW_CHIP_ID 0x12
#elif CONFIG_IDF_TARGET_ESP32C3
#define FW_CHIP_ID 0x05
#endif

#ifndef DEVICE_HOSTNAME
#if BOARD_HAS_ETH
#define DEVICE_HOSTNAME "ESP32-Temp-P4"
#else
#define DEVICE_HOSTNAME "ESP32_Temp_IT"
#endif
#endif

// Ethernet ESP32-P4-ETH (Waveshare): PHY IP101, MDC 31, MDIO 52, reset 51, RMII clock in na GPIO50
#ifndef ETH_PHY_ADDR_CFG
#define ETH_PHY_ADDR_CFG 1
#endif

#ifndef WEB_ADMIN_USER
#define WEB_ADMIN_USER "admin"
#endif
#ifndef WEB_ADMIN_PASS
#define WEB_ADMIN_PASS "change-me"
#endif

#ifndef THERMISTOR_PIN
#if BOARD_HAS_ETH
#define THERMISTOR_PIN 16  // na P4 je ADC jen na GPIO16-23 a 49-54
#else
#define THERMISTOR_PIN 2
#endif
#endif
#ifndef DHT_PIN
#if BOARD_HAS_ETH
#define DHT_PIN 20
#else
#define DHT_PIN 5
#endif
#endif
#define DEFAULT_NTC_SERIES_RESISTOR 10000.0f
#define DEFAULT_NTC_NOMINAL_RESISTANCE 10000.0f
#define DEFAULT_NTC_NOMINAL_TEMPERATURE 25.0f
#define DEFAULT_NTC_B_COEFFICIENT 3950.0f
#define DEFAULT_NTC_VREF 3.3f
#define DEFAULT_NTC_ADC_MAX 4095

float ntcSeriesResistor = DEFAULT_NTC_SERIES_RESISTOR;
float ntcNominalResistance = DEFAULT_NTC_NOMINAL_RESISTANCE;
float ntcNominalTemperature = DEFAULT_NTC_NOMINAL_TEMPERATURE;
float ntcBCoefficient = DEFAULT_NTC_B_COEFFICIENT;
float ntcVRef = DEFAULT_NTC_VREF;
int ntcAdcMax = DEFAULT_NTC_ADC_MAX;
String ntcWiring = "pullup"; // pullup: Rfix->VCC, NTC->GND ; pulldown: NTC->VCC, Rfix->GND
// Typ čidla (uloženo v EEPROM, bajt EEPROM_SENSOR_TYPE). Hodnoty 0/1 jsou shodné s verzí 1.0.x.
#define SENSOR_DS18B20 0
#define SENSOR_NTC 1
#define SENSOR_DHT11 2
#ifndef DEFAULT_SENSOR_TYPE
#if BOARD_HAS_ETH
#define DEFAULT_SENSOR_TYPE SENSOR_DHT11
#else
#define DEFAULT_SENSOR_TYPE SENSOR_DS18B20
#endif
#endif
uint8_t sensorType = DEFAULT_SENSOR_TYPE;
#define useNTC (sensorType == SENSOR_NTC)

const char* sensorTypeName() {
  if (sensorType == SENSOR_NTC) return "ntc";
  if (sensorType == SENSOR_DHT11) return "dht11";
  return "ds18b20";
}

uint8_t sensorTypeFromName(const String& name) {
  if (name == "ntc") return SENSOR_NTC;
  if (name == "dht11") return SENSOR_DHT11;
#if ENABLE_DS18B20
  return SENSOR_DS18B20;
#else
  return DEFAULT_SENSOR_TYPE;  // DS18B20 není v tomto sestavení
#endif
}

// --- DHT11 (teplota + vlhkost), vlastní čtení bez knihovny ---
float dhtHumidity = NAN;
float dhtTemperature = NAN;
unsigned long lastDhtReadAt = 0;
int dhtLastError = 0;  // 0 = OK, jinak číslo kroku, kde čtení selhalo
uint32_t dhtErrorCount = 0;
static portMUX_TYPE dhtMux = portMUX_INITIALIZER_UNLOCKED;

void dhtInit() {
  gpio_reset_pin((gpio_num_t)DHT_PIN);
  gpio_set_direction((gpio_num_t)DHT_PIN, GPIO_MODE_INPUT_OUTPUT_OD);
  gpio_set_pull_mode((gpio_num_t)DHT_PIN, GPIO_PULLUP_ONLY);
  gpio_set_level((gpio_num_t)DHT_PIN, 1);
}

// Čeká, dokud je linka v úrovni `level`; vrací dobu v µs, nebo -1 při timeoutu.
static int dhtWhileLevel(int level, uint32_t timeoutUs) {
  uint32_t start = micros();
  while (gpio_get_level((gpio_num_t)DHT_PIN) == level) {
    if ((uint32_t)(micros() - start) > timeoutUs) return -1;
  }
  return (int)(micros() - start);
}

bool readDHT11(float& tOut, float& hOut) {
  uint8_t data[5] = { 0, 0, 0, 0, 0 };
  int err = 0;
  gpio_set_level((gpio_num_t)DHT_PIN, 0);  // start: min. 18 ms v nule
  delay(20);
  portENTER_CRITICAL(&dhtMux);
  gpio_set_level((gpio_num_t)DHT_PIN, 1);  // uvolnit, čidlo odpoví
  if (dhtWhileLevel(1, 120) < 0) err = 1;
  else if (dhtWhileLevel(0, 120) < 0) err = 2;
  else if (dhtWhileLevel(1, 120) < 0) err = 3;
  else {
    for (int i = 0; i < 40; i++) {
      if (dhtWhileLevel(0, 100) < 0) { err = 4; break; }
      int high = dhtWhileLevel(1, 120);
      if (high < 0) { err = 5; break; }
      data[i / 8] <<= 1;
      if (high > 40) data[i / 8] |= 1;  // 0 ~ 26 µs, 1 ~ 70 µs
    }
  }
  portEXIT_CRITICAL(&dhtMux);
  gpio_set_level((gpio_num_t)DHT_PIN, 1);
  if (err == 0 && (uint8_t)(data[0] + data[1] + data[2] + data[3]) != data[4]) err = 6;
  dhtLastError = err;
  if (err != 0) {
    dhtErrorCount++;
    return false;
  }
  hOut = data[0] + data[1] * 0.1f;
  float t = data[2] + (data[3] & 0x7F) * 0.1f;
  if (data[3] & 0x80) t = -t;
  tOut = t;
  return true;
}

// --- 1min průměr pro zobrazení/API ---
float minuteSum = 0.0;
int minuteSamples = 0;
unsigned long lastMinuteCommit = 0;
float minuteAvgTemp = NAN;  // tohle se bude posílat přes API a zobrazovat

// --- 1h delta z minutových průměrů ---
#define MIN_HISTORY_MINUTES 180  // držíme 3 hodiny do zásoby
float minuteHistory[MIN_HISTORY_MINUTES];
int minuteHistoryIdx = 0;
int minuteHistoryCount = 0;
// --- Meme obrázky z GitHubu ---
// Fork: stačí v secrets.h nastavit GITHUB_REPO "uzivatel/repo" – citace, odpočty i obrázky
// se pak berou z vašeho repa (větev main). Jednotlivé URL jde přepsat i zvlášť.
#ifndef GITHUB_REPO
#define GITHUB_REPO "marek9336/SIKO_teplomer"
#endif
#define GITHUB_RAW_BASE "https://raw.githubusercontent.com/" GITHUB_REPO "/refs/heads/main/"
#ifndef GITHUB_BASE_URL
#define GITHUB_BASE_URL GITHUB_RAW_BASE "Pictures/"
#endif
// Nové zařízení dostane vzory (citace.example.txt, státní svátky ČR v odpocty.example.json).
// Zařízení, které už běželo se starší verzí (1.0.x), si ponechá původní soubory – viz loadURLConfig().
#ifndef DEFAULT_CITACE_URL
#define DEFAULT_CITACE_URL GITHUB_RAW_BASE "citace.example.txt"
#endif
#ifndef DEFAULT_ODP_URL
#define DEFAULT_ODP_URL GITHUB_RAW_BASE "odpocty.example.json"
#endif
#define LEGACY_CITACE_URL "https://raw.githubusercontent.com/marek9336/SIKO_teplomer/refs/heads/main/citace.txt"
#define LEGACY_ODP_URL "https://raw.githubusercontent.com/marek9336/SIKO_teplomer/refs/heads/main/odpocty.json"
bool deviceWasConfigured = false;  // EEPROM už obsahovala nastavení ze starší verze

// --- Nové: URL pro ceny a citace ---
const char* COINGECKO_URL = "https://api.coingecko.com/api/v3/simple/price?ids=bitcoin&vs_currencies=usd,czk";
String memeBaseURL = String(GITHUB_BASE_URL);
String citaceURL = String(DEFAULT_CITACE_URL);
// --- Odpočty (JSON z GitHubu) ---
String odpoctyURL = String(DEFAULT_ODP_URL);
unsigned long lastOdpoctyFetch = 0;
String odpoctyCache;
// --- NTC teploměr ---
float readNTCTemperature() {
  int analogValue = analogRead(THERMISTOR_PIN);
  if (analogValue <= 0 || analogValue >= ntcAdcMax) {
    Serial.println("[NTC] Varování, ADC mimo rozsah");
    return -999.0;
  }
  float voltage = ((float)analogValue / (float)ntcAdcMax) * ntcVRef;
  float resistance;
  if (ntcWiring == "pulldown") {
    // NTC -> VCC, fixed resistor -> GND, měření ve středu děliče
    resistance = ntcSeriesResistor * ((ntcVRef / voltage) - 1.0f);
  } else {
    // fixed resistor -> VCC, NTC -> GND (původní zapojení)
    resistance = (voltage * ntcSeriesResistor) / (ntcVRef - voltage);
  }
  if (resistance <= 0) {
    Serial.println("[NTC] Varování, chyba odporu");
    return -999.0;
  }
  float steinhart;
  steinhart = resistance / ntcNominalResistance;
  steinhart = log(steinhart);
  steinhart /= ntcBCoefficient;
  steinhart += 1.0 / (ntcNominalTemperature + 273.15);
  steinhart = 1.0 / steinhart;
  float celsius = steinhart - 273.15;
  Serial.print("[NTC] Raw analog: ");
  Serial.println(analogValue);
  Serial.print("[NTC] Vypočítáno °C: ");
  Serial.println(celsius);
  return celsius;
}

#if ENABLE_DS18B20
#define ONE_WIRE_BUS 4
OneWire oneWire(ONE_WIRE_BUS);
DallasTemperature sensors(&oneWire);
#endif
WebServer server(80);
bool netConnected = false;
bool uiBtc = true, uiCitace = true, uiOdpocty = true;  // vzhled: zdroje, které ESP stahuje
String updState = "idle";                              // idle, checking, uptodate, available, installing, error
String updLatest = "";
bool apActive = false;                                 // Wi-Fi nastavovací síť (jen C3)

float lastValidTemperature = 0.0;
float lastRawTemperature = NAN;
float temperature = 0.0;
float calibration = 0.0;
float comfortMin = 21.0;
float comfortMax = 24.0;
float stepCold = 1.0, stepHot = 1.0;   // o kolik °C dál od komfortu je další stupeň zimy / horka
float humMin = 40.0, humMax = 60.0, humStep = 10.0;  // komfortní vlhkost (%) a krok stupňů sucho / vlhko
unsigned long lastUpdateTime = 0;

// --- Historie (oprava na 288) ---
#define HISTORY_SIZE 288
float history[HISTORY_SIZE];
float humHistory[HISTORY_SIZE];  // vlhkost po 5 s (jen DHT11), stejný index jako history
int historyIndex = 0;
int historyCount = 0;

String tempAvgMode = "1m";  // 1s,1m,5m,15m,1h,custom
int tempAvgCustomSec = 60;  // použije se jen pro mode=custom

// --- Průměrování 5 měření ---
float avgBuf[5];
int avgCount = 0;

// --- Cache pro BTC & citace (aby se to zbytečně nevolalo moc často) ---
unsigned long lastBTCFetch = 0;
float btcUSD = NAN, btcCZK = NAN;

unsigned long lastQuoteFetch = 0;
String cachedQuote = "";
String otaLastError = "";
bool otaLastSuccess = false;
bool otaUploadStarted = false;
bool otaUploadEnded = false;
bool otaSizeKnown = false;
size_t otaBytesExpected = 0;
size_t otaBytesWritten = 0;
int otaLastErrorCode = 0;
esp_ota_handle_t otaHandle = 0;
const esp_partition_t* otaTargetPart = NULL;
int otaFirstByte = -1;
String otaTargetLabel = "";
String otaRunningLabel = "";
Preferences prefs;
String webAdminUser = String(WEB_ADMIN_USER);
String deviceHostname = DEVICE_HOSTNAME;   // z NVS (netcfg/host), mění se v nastavení → Síť
String webAdminPass = String(WEB_ADMIN_PASS);

float getAveragedTemperature();
float getDelta1h();

// --- EEPROM ---
#define EEPROM_COMFORT_MIN 0
#define EEPROM_COMFORT_MAX 4
#define EEPROM_CALIBRATION 8
#define EEPROM_SENSOR_TYPE 12

String otaErrorToString(esp_err_t err) {
  if (err == ESP_OK) return "OK";
  return String(esp_err_to_name(err));
}

// Hostname: 1–32 znaků, písmena bez diakritiky, číslice, '-' a '_', nezačíná ani nekončí pomlčkou
bool validHostname(const String& h) {
  if (h.length() < 1 || h.length() > 32 || h[0] == '-' || h[h.length() - 1] == '-') return false;
  for (size_t i = 0; i < h.length(); i++) {
    char c = h[i];
    if (!isalnum((unsigned char)c) && c != '-' && c != '_') return false;
  }
  return true;
}

void loadHostname() {
  if (!prefs.begin("netcfg", true)) return;
  String h = prefs.getString("host", "");
  prefs.end();
  if (validHostname(h)) deviceHostname = h;
}

bool requireAuth();

// POST /api/hostname {"hostname":"…"} – prázdné = výchozí; uloží a restartuje (DHCP ho pošle routeru při připojení)
void handleHostnamePost() {
  if (!requireAuth()) return;
  DynamicJsonDocument doc(256);
  if (deserializeJson(doc, server.arg("plain"))) {
    server.send(400, "application/json", "{\"error\":\"Bad JSON\"}");
    return;
  }
  String h = doc["hostname"] | "";
  h.trim();
  if (h.length() == 0) h = DEVICE_HOSTNAME;
  if (!validHostname(h)) {
    server.send(400, "application/json", "{\"error\":\"Neplatný hostname: 1–32 znaků, jen písmena bez diakritiky, číslice, - a _\"}");
    return;
  }
  if (prefs.begin("netcfg", false)) {
    if (h == DEVICE_HOSTNAME) prefs.remove("host");
    else prefs.putString("host", h);
    prefs.end();
  }
  deviceHostname = h;
  server.send(200, "application/json", "{\"status\":\"saved\",\"message\":\"Uloženo, restartuji\"}");
  delay(500);
  ESP.restart();
}

bool requireAuth() {
#if !BOARD_HAS_ETH
  // Klient připojený k nastavovacímu hotspotu (běží jen když teploměr nemá Wi-Fi) smí bez hesla –
  // aby šla Wi-Fi nastavit i z telefonu v captive portálu.
  if (apActive) {
    IPAddress c = server.client().remoteIP(), ap = WiFi.softAPIP();
    if (c[0] == ap[0] && c[1] == ap[1] && c[2] == ap[2]) return true;
  }
#endif
  if (server.authenticate(webAdminUser.c_str(), webAdminPass.c_str())) return true;
  server.requestAuthentication(BASIC_AUTH, "IT teplomer settings");
  return false;
}

// Klíč obrázku podle teploty (ok_1, zima_1..3, horko_1..3, error); vlastní odkazy řeší dashboard (UI cfg.img)
const char* selectMemeKey() {
  float temp = getAveragedTemperature();
  if (isnan(temp) || temp <= -999) return "error";
  if (temp < (comfortMin - 2 * stepCold)) return "zima_3";
  if (temp < (comfortMin - stepCold)) return "zima_2";
  if (temp < comfortMin) return "zima_1";
  if (temp > (comfortMax + 2 * stepHot)) return "horko_3";
  if (temp > (comfortMax + stepHot)) return "horko_2";
  if (temp > comfortMax) return "horko_1";
  return "ok_1";
}

float averageHumiditySec(int windowSec);
// Stupeň vlhkosti (sucho_1..3, vlhko_1..3, ok); "" = bez vlhkoměru / zatím nenaměřeno
const char* selectHumKey() {
  if (sensorType != SENSOR_DHT11) return "";
  float h = averageHumiditySec(60);
  if (isnan(h)) h = dhtHumidity;
  if (isnan(h)) return "";
  if (h < humMin - 2 * humStep) return "sucho_3";
  if (h < humMin - humStep) return "sucho_2";
  if (h < humMin) return "sucho_1";
  if (h > humMax + 2 * humStep) return "vlhko_3";
  if (h > humMax + humStep) return "vlhko_2";
  if (h > humMax) return "vlhko_1";
  return "ok";
}
String selectMemeURL() { return memeBaseURL + selectMemeKey() + ".png"; }

// --- HTML stránky: zdroj ve web/*.html, gzip verze generuje tools/build_web.py do web_pages.h ---
#include "web_pages.h"
void sendGzipPage(const uint8_t* data, size_t len) {
  server.sendHeader("Content-Encoding", "gzip");
  server.sendHeader("Cache-Control", "no-cache");
  server.send_P(200, "text/html; charset=utf-8", (const char*)data, len);
}

// --- EEPROM ---
void saveComfortToEEPROM() {
  EEPROM.write(EEPROM_SENSOR_TYPE, sensorType);
  EEPROM.put(EEPROM_COMFORT_MIN, comfortMin);
  EEPROM.put(EEPROM_COMFORT_MAX, comfortMax);
  EEPROM.put(EEPROM_CALIBRATION, calibration);
  EEPROM.commit();
}
void loadComfortFromEEPROM() {
  uint8_t storedType = EEPROM.read(EEPROM_SENSOR_TYPE);
  deviceWasConfigured = (storedType != 0xFF);
  if (storedType == SENSOR_DS18B20 || storedType == SENSOR_NTC || storedType == SENSOR_DHT11) {
    sensorType = storedType;
  } else {
    sensorType = DEFAULT_SENSOR_TYPE;  // prázdná EEPROM (0xFF) = výchozí čidlo desky
  }
#if !ENABLE_DS18B20
  if (sensorType == SENSOR_DS18B20) sensorType = DEFAULT_SENSOR_TYPE;
#endif
  EEPROM.get(EEPROM_COMFORT_MIN, comfortMin);
  EEPROM.get(EEPROM_COMFORT_MAX, comfortMax);
  EEPROM.get(EEPROM_CALIBRATION, calibration);

  if (isnan(comfortMin) || comfortMin < 5 || comfortMin > 50) comfortMin = 21.0;
  if (isnan(comfortMax) || comfortMax < 5 || comfortMax > 50) comfortMax = 24.0;
  if (isnan(calibration)) calibration = 0.0;

  Serial.print("[EEPROM] comfortMin: ");
  Serial.println(comfortMin);
  Serial.print("[EEPROM] comfortMax: ");
  Serial.println(comfortMax);
  Serial.print("[EEPROM] calibration: ");
  Serial.println(calibration);
}

void saveURLConfig() {
  if (!prefs.begin("urlcfg", false)) return;
  prefs.putString("meme", memeBaseURL);
  prefs.putString("citace", citaceURL);
  prefs.putString("odpocty", odpoctyURL);
  prefs.putString("avg_mode", tempAvgMode);
  prefs.putInt("avg_custom_sec", tempAvgCustomSec);
  prefs.end();
}

void saveURLConfig();
void loadURLConfig() {
  bool opened = prefs.begin("urlcfg", true);
  bool hasUrls = opened && prefs.isKey("citace");
  if (opened) prefs.end();
  if (!hasUrls) {
    // první start této verze: starší zařízení drží původní citace/odpočty, nové dostane vzory
    citaceURL = deviceWasConfigured ? String(LEGACY_CITACE_URL) : String(DEFAULT_CITACE_URL);
    odpoctyURL = deviceWasConfigured ? String(LEGACY_ODP_URL) : String(DEFAULT_ODP_URL);
    saveURLConfig();
  }
  if (!prefs.begin("urlcfg", true)) return;
  String m = prefs.getString("meme", String(GITHUB_BASE_URL));
  String c = prefs.getString("citace", citaceURL);
  String o = prefs.getString("odpocty", odpoctyURL);
  String mode = prefs.getString("avg_mode", "1m");
  int customSec = prefs.getInt("avg_custom_sec", 60);
  prefs.end();

  m.trim();
  c.trim();
  o.trim();

  if (m.length() > 0) memeBaseURL = m;
  if (c.length() > 0) citaceURL = c;
  if (o.length() > 0) odpoctyURL = o;

  mode.trim();
  if (mode == "1s" || mode == "1m" || mode == "5m" || mode == "15m" || mode == "1h" || mode == "custom") {
    tempAvgMode = mode;
  } else {
    tempAvgMode = "1m";
  }
  if (customSec < 1) customSec = 1;
  if (customSec > 86400) customSec = 86400;
  tempAvgCustomSec = customSec;
}

void saveAuthConfig() {
  if (!prefs.begin("authcfg", false)) return;
  prefs.putString("user", webAdminUser);
  prefs.putString("pass", webAdminPass);
  prefs.end();
}

void loadAuthConfig() {
  if (!prefs.begin("authcfg", true)) return;
  String u = prefs.getString("user", String(WEB_ADMIN_USER));
  String p = prefs.getString("pass", String(WEB_ADMIN_PASS));
  prefs.end();

  u.trim();
  p.trim();
  if (u.length() > 0) webAdminUser = u;
  if (p.length() > 0) webAdminPass = p;
}

void saveSensorConfig() {
  if (!prefs.begin("sensorcfg", false)) return;
  prefs.putFloat("ntc_series", ntcSeriesResistor);
  prefs.putFloat("ntc_nominal_r", ntcNominalResistance);
  prefs.putFloat("ntc_nominal_t", ntcNominalTemperature);
  prefs.putFloat("ntc_b", ntcBCoefficient);
  prefs.putFloat("ntc_vref", ntcVRef);
  prefs.putInt("ntc_adcmax", ntcAdcMax);
  prefs.putString("ntc_wiring", ntcWiring);
  prefs.putFloat("step_cold", stepCold);
  prefs.putFloat("step_hot", stepHot);
  prefs.putFloat("hum_min", humMin);
  prefs.putFloat("hum_max", humMax);
  prefs.putFloat("hum_step", humStep);
  prefs.end();
}

void loadSensorConfig() {
  if (!prefs.begin("sensorcfg", true)) return;
  ntcSeriesResistor = prefs.getFloat("ntc_series", DEFAULT_NTC_SERIES_RESISTOR);
  ntcNominalResistance = prefs.getFloat("ntc_nominal_r", DEFAULT_NTC_NOMINAL_RESISTANCE);
  ntcNominalTemperature = prefs.getFloat("ntc_nominal_t", DEFAULT_NTC_NOMINAL_TEMPERATURE);
  ntcBCoefficient = prefs.getFloat("ntc_b", DEFAULT_NTC_B_COEFFICIENT);
  ntcVRef = prefs.getFloat("ntc_vref", DEFAULT_NTC_VREF);
  ntcAdcMax = prefs.getInt("ntc_adcmax", DEFAULT_NTC_ADC_MAX);
  ntcWiring = prefs.getString("ntc_wiring", "pullup");
  stepCold = prefs.getFloat("step_cold", 1.0);
  stepHot = prefs.getFloat("step_hot", 1.0);
  humMin = prefs.getFloat("hum_min", 40.0);
  humMax = prefs.getFloat("hum_max", 60.0);
  humStep = prefs.getFloat("hum_step", 10.0);
  prefs.end();
  if (!(stepCold >= 0.1f && stepCold <= 10.0f)) stepCold = 1.0;
  if (!(stepHot >= 0.1f && stepHot <= 10.0f)) stepHot = 1.0;
  if (!(humMin >= 0 && humMax <= 100 && humMin < humMax)) { humMin = 40.0; humMax = 60.0; }
  if (!(humStep >= 1.0f && humStep <= 50.0f)) humStep = 10.0;

  if (ntcSeriesResistor <= 0) ntcSeriesResistor = DEFAULT_NTC_SERIES_RESISTOR;
  if (ntcNominalResistance <= 0) ntcNominalResistance = DEFAULT_NTC_NOMINAL_RESISTANCE;
  if (ntcNominalTemperature < -50 || ntcNominalTemperature > 150) ntcNominalTemperature = DEFAULT_NTC_NOMINAL_TEMPERATURE;
  if (ntcBCoefficient < 1000 || ntcBCoefficient > 10000) ntcBCoefficient = DEFAULT_NTC_B_COEFFICIENT;
  if (ntcVRef <= 0.1f || ntcVRef > 5.0f) ntcVRef = DEFAULT_NTC_VREF;
  if (ntcAdcMax < 255 || ntcAdcMax > 65535) ntcAdcMax = DEFAULT_NTC_ADC_MAX;
  if (ntcWiring != "pullup" && ntcWiring != "pulldown") ntcWiring = "pullup";
}

// --- Čtení teploty ---
void readTemperature() {
  float rawTemp = -999.0;
  if (sensorType == SENSOR_NTC) {
    rawTemp = readNTCTemperature();
  } else if (sensorType == SENSOR_DHT11) {
    // DHT11 zvládne nejvýš 1 čtení za ~1-2 s; mezitím vracíme poslední hodnotu
    if (lastDhtReadAt == 0 || millis() - lastDhtReadAt >= 2000UL) {
      lastDhtReadAt = millis();
      float t, h;
      if (readDHT11(t, h)) {
        dhtTemperature = t;
        dhtHumidity = h;
      }
    }
    if (!isnan(dhtTemperature)) rawTemp = dhtTemperature;
  } else {
#if ENABLE_DS18B20
    sensors.requestTemperatures();
    rawTemp = sensors.getTempCByIndex(0);
    if (rawTemp == DEVICE_DISCONNECTED_C) rawTemp = -999.0;
#endif
  }
  if (rawTemp > -100.0 && rawTemp < 100.0) {
    lastRawTemperature = rawTemp;
    lastValidTemperature = rawTemp + calibration;
    temperature = rawTemp + calibration;
  }
}

// --- Helper: kruhové přidání do historie (chronologicky) ---
void pushHistory(float v) {
  humHistory[historyIndex] = (sensorType == SENSOR_DHT11) ? dhtHumidity : NAN;
  history[historyIndex] = v;
  historyIndex = (historyIndex + 1) % HISTORY_SIZE;
  if (historyCount < HISTORY_SIZE) historyCount++;
}

float averageFromRecentHistorySec(int windowSec) {
  if (historyCount <= 0) return NAN;
  if (windowSec < 1) windowSec = 1;

  int samplesNeeded = (windowSec + 4) / 5;  // commit historie je po ~5 s
  if (samplesNeeded < 1) samplesNeeded = 1;
  int samplesToUse = samplesNeeded;
  if (samplesToUse > historyCount) samplesToUse = historyCount;
  if (samplesToUse > HISTORY_SIZE) samplesToUse = HISTORY_SIZE;

  float sum = 0.0f;
  int valid = 0;
  for (int i = 0; i < samplesToUse; i++) {
    int idx = (historyIndex - 1 - i + HISTORY_SIZE) % HISTORY_SIZE;
    float v = history[idx];
    if (!isnan(v)) {
      sum += v;
      valid++;
    }
  }
  if (valid == 0) return NAN;
  return sum / valid;
}

// Průměr vlhkosti za posledních windowSec sekund (z 5s historie)
float averageHumiditySec(int windowSec) {
  int n = (windowSec + 4) / 5;
  if (n > historyCount) n = historyCount;
  float sum = 0.0f;
  int valid = 0;
  for (int i = 0; i < n; i++) {
    float v = humHistory[(historyIndex - 1 - i + HISTORY_SIZE) % HISTORY_SIZE];
    if (!isnan(v)) { sum += v; valid++; }
  }
  return valid ? sum / valid : NAN;
}

float averageFromRecentMinuteHistory(int windowMinutes) {
  if (minuteHistoryCount <= 0) return NAN;
  if (windowMinutes < 1) windowMinutes = 1;

  int samplesToUse = windowMinutes;
  if (samplesToUse > minuteHistoryCount) samplesToUse = minuteHistoryCount;
  if (samplesToUse > MIN_HISTORY_MINUTES) samplesToUse = MIN_HISTORY_MINUTES;

  float sum = 0.0f;
  int valid = 0;
  for (int i = 0; i < samplesToUse; i++) {
    int idx = (minuteHistoryIdx - 1 - i + MIN_HISTORY_MINUTES) % MIN_HISTORY_MINUTES;
    float v = minuteHistory[idx];
    if (!isnan(v)) {
      sum += v;
      valid++;
    }
  }
  if (valid == 0) return NAN;
  return sum / valid;
}

float getAveragedTemperature() {
  if (tempAvgMode == "1s") return temperature;
  if (tempAvgMode == "1m") return averageFromRecentHistorySec(60);
  if (tempAvgMode == "5m") return averageFromRecentHistorySec(5 * 60);
  if (tempAvgMode == "15m") return averageFromRecentHistorySec(15 * 60);
  if (tempAvgMode == "1h") return averageFromRecentMinuteHistory(60);

  // custom: krátké intervaly bereme z 5s historie, delší z minutové
  int customSec = tempAvgCustomSec;
  if (customSec < 1) customSec = 1;
  if (customSec <= HISTORY_SIZE * 5) {
    return averageFromRecentHistorySec(customSec);
  }
  int customMin = (customSec + 59) / 60;
  return averageFromRecentMinuteHistory(customMin);
}

// --- API handlery ---
// NaN → null v JSONu
void setNum(JsonDocument& doc, const char* key, float v) {
  if (isnan(v)) doc[key] = (char*)0;
  else doc[key] = roundf(v * 100.0f) / 100.0f;
}

// Hodnota podle jména – pro /api/value (monitoring, Zabbix). NaN = zatím nic nenaměřeno.
bool metricByName(const String& n, float& v) {
  if (n == "temperature") v = getAveragedTemperature();
  else if (n == "now") v = temperature;
  else if (n == "avg1m") v = averageFromRecentHistorySec(60);
  else if (n == "avg5m") v = averageFromRecentHistorySec(5 * 60);
  else if (n == "avg15m") v = averageFromRecentHistorySec(15 * 60);
  else if (n == "avg1h") v = averageFromRecentMinuteHistory(60);
  else if (n == "delta1h") v = getDelta1h();
  else if (n == "humidity") v = (sensorType == SENSOR_DHT11) ? dhtHumidity : NAN;
  else if (n == "humidityAvg15m") v = (sensorType == SENSOR_DHT11) ? averageHumiditySec(15 * 60) : NAN;
  else if (n == "uptime") v = millis() / 1000;
  else return false;
  return true;
}

// GET /api/value?name=avg15m → jen číslo jako text (pro jednoduché monitorovací nástroje)
void handleValue() {
  String n = server.hasArg("name") ? server.arg("name") : String("temperature");
  float v;
  if (!metricByName(n, v)) {
    server.send(400, "text/plain", "neznama hodnota; povolene: temperature now avg1m avg5m avg15m avg1h delta1h humidity humidityAvg15m uptime");
    return;
  }
  if (isnan(v)) {
    server.send(503, "text/plain", "zatim nenamereno");
    return;
  }
  server.send(200, "text/plain", n == "uptime" ? String((unsigned long)v) : String(v, 2));
}

void handleTemp() {
  StaticJsonDocument<768> doc;
  int analogRaw = useNTC ? analogRead(THERMISTOR_PIN) : -1;
  float tAvg = getAveragedTemperature();
  doc["temperature"] = isnan(tAvg) ? -999.0 : tAvg;
  doc["delta1h"] = getDelta1h();                                       // může být NaN
  doc["calibration"] = calibration;
  doc["rawTemperature"] = isnan(lastRawTemperature) ? -999.0 : lastRawTemperature;
  doc["calibratedTemperature"] = isnan(temperature) ? -999.0 : temperature;
  doc["sensorType"] = sensorTypeName();
  doc["analogRaw"] = analogRaw;
  doc["avgMode"] = tempAvgMode;
  setNum(doc, "now", temperature);
  setNum(doc, "avg1m", averageFromRecentHistorySec(60));
  setNum(doc, "avg5m", averageFromRecentHistorySec(5 * 60));
  setNum(doc, "avg15m", averageFromRecentHistorySec(15 * 60));
  setNum(doc, "avg1h", averageFromRecentMinuteHistory(60));
  doc["uptime"] = millis() / 1000;
  if (sensorType == SENSOR_DHT11) {
    setNum(doc, "humidityAvg15m", averageHumiditySec(15 * 60));
    if (isnan(dhtHumidity)) doc["humidity"] = (char*)0;  // null = zatím nic nenaměřeno
    else doc["humidity"] = dhtHumidity;
    doc["sensorError"] = dhtLastError;
    doc["sensorErrorCount"] = dhtErrorCount;
  }
  String json;
  serializeJson(doc, json);
  server.send(200, "application/json", json);
}

void handleHistory() {
  StaticJsonDocument<4096> doc;
  JsonArray arr = doc.to<JsonArray>();
  // Vrátíme chronologicky: nejstarší → nejnovější
  for (int i = 0; i < HISTORY_SIZE; i++) {
    int idx = (historyIndex + i) % HISTORY_SIZE;
    arr.add(history[idx]);
  }
  String json;
  serializeJson(doc, json);
  server.send(200, "application/json", json);
}

void handleStatus() {
  StaticJsonDocument<640> doc;
  doc["uptime"] = millis() / 1000;
  doc["version"] = FW_VERSION;
  doc["buildTarget"] = FW_BUILD_TARGET;
  doc["board"] = BOARD_NAME;
  doc["hostname"] = deviceHostname;
  doc["hostnameDefault"] = DEVICE_HOSTNAME;
#if BOARD_HAS_ETH
  doc["network"] = "ethernet";
  doc["ip"] = ETH.localIP().toString();
  doc["mac"] = ETH.macAddress();
  doc["linkSpeedMbps"] = ETH.linkSpeed();
#else
  doc["network"] = "wifi";
  doc["ip"] = WiFi.localIP().toString();
  doc["mac"] = WiFi.macAddress();
  doc["rssi"] = WiFi.RSSI();
  doc["ssid"] = WiFi.SSID();
  doc["setupAP"] = apActive;
#endif
  doc["updateState"] = updState;
  doc["updateLatest"] = updLatest;
  doc["comfortMin"] = comfortMin;
  doc["comfortMax"] = comfortMax;
  doc["calibration"] = calibration;
  doc["sensorType"] = sensorTypeName();
  String json;
  serializeJson(doc, json);
  server.send(200, "application/json", json);
}

void handleMeme() {
  StaticJsonDocument<512> doc;
  doc["meme"] = selectMemeURL();
  doc["key"] = selectMemeKey();
  doc["humKey"] = selectHumKey();
  String json;
  serializeJson(doc, json);
  server.send(200, "application/json", json);
}

void handleSetComfort() {
  if (!requireAuth()) return;
  if (server.method() == HTTP_POST) {
    StaticJsonDocument<200> doc;
    DeserializationError err = deserializeJson(doc, server.arg("plain"));
    if (err) return server.send(400, "application/json", "{\"error\":\"Bad JSON\"}");
    comfortMin = doc["comfortMin"] | comfortMin;
    comfortMax = doc["comfortMax"] | comfortMax;
    calibration = doc["calibration"] | calibration;
    String type = doc["sensorType"] | sensorTypeName();
    sensorType = sensorTypeFromName(type);
    saveComfortToEEPROM();
    server.send(200, "application/json", "{\"status\":\"updated\"}");
  } else {
    server.send(405, "application/json", "{\"error\":\"Method Not Allowed\"}");
  }
}

void applyMainConfig(JsonDocument& doc);
void handleSetConfig() {
  if (!requireAuth()) return;
  if (server.method() == HTTP_POST) {
    DynamicJsonDocument doc(2048);
    DeserializationError err = deserializeJson(doc, server.arg("plain"));
    if (err) return server.send(400, "application/json", "{\"error\":\"Bad JSON\"}");
    applyMainConfig(doc);
    server.send(200, "application/json", "{\"status\":\"updated\"}");
  } else {
    server.send(405, "application/json", "{\"error\":\"Method Not Allowed\"}");
  }
}

void applyMainConfig(JsonDocument& doc) {
  {
    comfortMin = doc["comfortMin"] | comfortMin;
    comfortMax = doc["comfortMax"] | comfortMax;
    calibration = doc["calibration"] | calibration;
    String type = doc["sensorType"] | sensorTypeName();
    sensorType = sensorTypeFromName(type);
    float v = doc["stepCold"] | stepCold;
    if (v >= 0.1f && v <= 10.0f) stepCold = v;
    v = doc["stepHot"] | stepHot;
    if (v >= 0.1f && v <= 10.0f) stepHot = v;
    float hMin = doc["humMin"] | humMin, hMax = doc["humMax"] | humMax;
    if (hMin >= 0 && hMax <= 100 && hMin < hMax) { humMin = hMin; humMax = hMax; }
    v = doc["humStep"] | humStep;
    if (v >= 1.0f && v <= 50.0f) humStep = v;

    String newMeme = doc["memeBaseURL"] | memeBaseURL;
    String newCitace = doc["citaceURL"] | citaceURL;
    String newOdpocty = doc["odpoctyURL"] | odpoctyURL;
    String newAvgMode = doc["tempAvgMode"] | tempAvgMode;
    int newCustomSec = doc["tempAvgCustomSec"] | tempAvgCustomSec;
    String newAdminUser = doc["adminUser"] | webAdminUser;
    String newAdminPass = doc["adminPass"] | webAdminPass;
    newMeme.trim();
    newCitace.trim();
    newOdpocty.trim();
    newAvgMode.trim();
    newAdminUser.trim();
    newAdminPass.trim();
    if (newMeme.length() > 0) memeBaseURL = newMeme;
    if (newCitace.length() > 0) citaceURL = newCitace;
    if (newOdpocty.length() > 0) odpoctyURL = newOdpocty;
    if (newAvgMode == "1s" || newAvgMode == "1m" || newAvgMode == "5m" || newAvgMode == "15m" || newAvgMode == "1h" || newAvgMode == "custom") {
      tempAvgMode = newAvgMode;
    }
    if (newCustomSec < 1) newCustomSec = 1;
    if (newCustomSec > 86400) newCustomSec = 86400;
    tempAvgCustomSec = newCustomSec;
    if (newAdminUser.length() > 0) webAdminUser = newAdminUser;
    if (newAdminPass.length() > 0) webAdminPass = newAdminPass;

    float newNtcSeries = doc["ntcSeriesResistor"] | ntcSeriesResistor;
    float newNtcNominalR = doc["ntcNominalResistance"] | ntcNominalResistance;
    float newNtcNominalT = doc["ntcNominalTemperature"] | ntcNominalTemperature;
    float newNtcB = doc["ntcBCoefficient"] | ntcBCoefficient;
    float newNtcVRef = doc["ntcVRef"] | ntcVRef;
    int newNtcAdcMax = doc["ntcAdcMax"] | ntcAdcMax;
    String newNtcWiring = doc["ntcWiring"] | ntcWiring;
    newNtcWiring.trim();
    newNtcWiring.toLowerCase();

    if (newNtcSeries > 1.0f && newNtcSeries <= 1000000.0f) ntcSeriesResistor = newNtcSeries;
    if (newNtcNominalR > 1.0f && newNtcNominalR <= 1000000.0f) ntcNominalResistance = newNtcNominalR;
    if (newNtcNominalT >= -50.0f && newNtcNominalT <= 150.0f) ntcNominalTemperature = newNtcNominalT;
    if (newNtcB >= 1000.0f && newNtcB <= 10000.0f) ntcBCoefficient = newNtcB;
    if (newNtcVRef >= 0.1f && newNtcVRef <= 5.0f) ntcVRef = newNtcVRef;
    if (newNtcAdcMax >= 255 && newNtcAdcMax <= 65535) ntcAdcMax = newNtcAdcMax;
    if (newNtcWiring == "pullup" || newNtcWiring == "pulldown") ntcWiring = newNtcWiring;

    // Při změně URL vynulujeme cache, ať se nové zdroje načtou hned.
    cachedQuote = "";
    odpoctyCache = "";
    lastQuoteFetch = 0;
    lastOdpoctyFetch = 0;

    saveComfortToEEPROM();
    saveURLConfig();
    saveAuthConfig();
    saveSensorConfig();
  }
}

void fillMainConfig(JsonObject doc, bool withPass);
void handleGetConfig() {
  if (!requireAuth()) return;
  DynamicJsonDocument doc(3072);
  fillMainConfig(doc.to<JsonObject>(), true);
  String json;
  serializeJson(doc, json);
  server.send(200, "application/json", json);
}

void fillMainConfig(JsonObject doc, bool withPass) {
  doc["comfortMin"] = comfortMin;
  doc["comfortMax"] = comfortMax;
  doc["stepCold"] = stepCold;
  doc["stepHot"] = stepHot;
  doc["humMin"] = humMin;
  doc["humMax"] = humMax;
  doc["humStep"] = humStep;
  doc["calibration"] = calibration;
  doc["sensorType"] = sensorTypeName();
  doc["memeBaseURL"] = memeBaseURL;
  doc["citaceURL"] = citaceURL;
  doc["odpoctyURL"] = odpoctyURL;
  doc["tempAvgMode"] = tempAvgMode;
  doc["tempAvgCustomSec"] = tempAvgCustomSec;
  doc["adminUser"] = webAdminUser;
  if (withPass) doc["adminPass"] = webAdminPass;
  doc["ntcSeriesResistor"] = ntcSeriesResistor;
  doc["ntcNominalResistance"] = ntcNominalResistance;
  doc["ntcNominalTemperature"] = ntcNominalTemperature;
  doc["ntcBCoefficient"] = ntcBCoefficient;
  doc["ntcVRef"] = ntcVRef;
  doc["ntcAdcMax"] = ntcAdcMax;
  doc["ntcWiring"] = ntcWiring;
}

void handleClearHistory() {
  if (!requireAuth()) return;
  if (server.method() != HTTP_POST) {
    server.send(405, "application/json", "{\"error\":\"Method Not Allowed\"}");
    return;
  }

  for (int i = 0; i < HISTORY_SIZE; i++) history[i] = humHistory[i] = NAN;
  historyIndex = 0;
  historyCount = 0;

  for (int i = 0; i < MIN_HISTORY_MINUTES; i++) minuteHistory[i] = NAN;
  minuteHistoryIdx = 0;
  minuteHistoryCount = 0;
  minuteSum = 0.0;
  minuteSamples = 0;
  minuteAvgTemp = temperature;
  lastMinuteCommit = millis();

  server.send(200, "application/json", "{\"status\":\"history_cleared\"}");
}

void pushMinuteHistory(float v) {
  minuteHistory[minuteHistoryIdx] = v;
  minuteHistoryIdx = (minuteHistoryIdx + 1) % MIN_HISTORY_MINUTES;
  if (minuteHistoryCount < MIN_HISTORY_MINUTES) minuteHistoryCount++;
}

float getDelta1h() {
  const int back = 60;
  if (minuteHistoryCount < back + 1) return NAN;

  int idxLatest = (minuteHistoryIdx - 1 + MIN_HISTORY_MINUTES) % MIN_HISTORY_MINUTES;
  int idxPast = (idxLatest - back + MIN_HISTORY_MINUTES) % MIN_HISTORY_MINUTES;
  float latest = minuteHistory[idxLatest];
  float past = minuteHistory[idxPast];
  if (isnan(latest) || isnan(past)) return NAN;
  return latest - past;
}

// --- HTTPS fetch helper (bez certifikátu pro jednoduchost) ---
bool httpsGET(const char* url, String& payload) {
  SecureClient client;
  client.setTimeout(12000);
  client.setInsecure();  // pokud chceš pevný cert, můžeme doplnit root CA
  PlainClient plain;
  HTTPClient https;
  https.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  bool isHttps = strncmp(url, "https://", 8) == 0;
  if (!(isHttps ? https.begin(client, url) : https.begin(plain, url))) return false;
  int code = https.GET();
  if (code == 200) {
    payload = https.getString();
    https.end();
    return true;
  }
  https.end();
  return false;
}

// --- BTC ceny (cache 60 s) ---
void handleBTC() {
  if (!uiBtc) {
    server.send(200, "application/json", "{\"disabled\":true}");
    return;
  }
  unsigned long now = millis();
  if (now - lastBTCFetch > 3600000 || isnan(btcUSD) || isnan(btcCZK)) {
    String body;
    if (httpsGET(COINGECKO_URL, body)) {
      StaticJsonDocument<512> doc;
      DeserializationError err = deserializeJson(doc, body);
      if (!err) {
        btcUSD = doc["bitcoin"]["usd"] | NAN;
        btcCZK = doc["bitcoin"]["czk"] | NAN;
        lastBTCFetch = now;
      }
    }
  }
  StaticJsonDocument<128> out;
  if (!isnan(btcUSD)) out["usd"] = btcUSD;
  if (!isnan(btcCZK)) out["czk"] = btcCZK;
  out["age_ms"] = (int)(millis() - lastBTCFetch);
  String json;
  serializeJson(out, json);
  server.send(200, "application/json", json);
}

// --- Citace (cache 60 s; náhodná řádka) ---
void handleCitace() {
  if (!uiCitace) {
    server.send(200, "application/json", "{\"disabled\":true}");
    return;
  }
  unsigned long now = millis();
  if (now - lastQuoteFetch > 3600000 || cachedQuote.length() == 0) {
    String txt;
    if (httpsGET(citaceURL.c_str(), txt)) {
      // Normalizace konců řádků na '\n'
      txt.replace("\r\n", "\n");
      txt.replace('\r', '\n');

      int n = txt.length();
      // Spočítat počet řádků (počet \n + 1 pokud není prázdné)
      int lines = 0;
      if (n > 0) {
        lines = 1;
        for (int i = 0; i < n; i++)
          if (txt[i] == '\n') lines++;
      }

      if (lines <= 0) {
        cachedQuote = "(soubor prázdný)";
      } else {
        // Náhodný výběr řádku
        randomSeed(esp_random() ^ now);
        int pick = random(0, lines);

        int lineIdx = 0;
        int prev = 0;
        for (int i = 0; i <= n; i++) {
          if (i == n || txt[i] == '\n') {
            if (lineIdx == pick) {
              String line = txt.substring(prev, i);
              line.trim();
              if (line.length() == 0) line = "(prázdná řádka)";
              cachedQuote = line;
              break;
            }
            lineIdx++;
            prev = i + 1;
          }
        }
      }
      lastQuoteFetch = now;
    }
  }

  StaticJsonDocument<256> out;
  out["quote"] = cachedQuote.length() ? cachedQuote : String("Bez citace");
  String json;
  serializeJson(out, json);
  server.send(200, "application/json", json);
}

void handleOdpocty() {
  if (!uiOdpocty) {
    server.send(200, "application/json", "{\"events\":[]}");
    return;
  }
  unsigned long now = millis();
  // Cache 1 hodina (stejně jako BTC/citace)
  if (now - lastOdpoctyFetch > 3600000UL || odpoctyCache.length() == 0) {
    String body;
    if (httpsGET(odpoctyURL.c_str(), body) && body.length() > 0) {
      odpoctyCache = body;
      lastOdpoctyFetch = now;
    }
  }
  if (odpoctyCache.length() == 0) {
    server.send(502, "application/json", "{\"error\":\"fetch_failed\"}");
  } else {
    server.send(200, "application/json", odpoctyCache);
  }
}


// ============================================================================
//  Pomocné: bool z JSON (true/false i 1/0), bezpečně s výchozí hodnotou
// ============================================================================
bool jsonBool(JsonVariantConst v, bool def) {
  if (v.isNull()) return def;
  if (v.is<bool>()) return v.as<bool>();
  if (v.is<int>()) return v.as<int>() != 0;
  if (v.is<const char*>()) {
    String s = v.as<const char*>();
    return s == "1" || s == "true" || s == "on";
  }
  return def;
}

// ============================================================================
//  Vzhled stránky (ukládá se v NVS "uicfg"; výchozí hodnoty má dashboard v JS)
// ============================================================================
#define UI_CFG_MAX 3500   // vč. pořadí a vlastních odkazů obrázků (NVS řetězec max ~4000 B)
#define UI_TEXT_MAX 3000
String uiCfgJson = "{}";
String uiCss = "";
String uiHtop = "";
String uiHbot = "";

void parseUiFlags() {
  DynamicJsonDocument d(6144);
  if (deserializeJson(d, uiCfgJson)) {
    uiBtc = uiCitace = uiOdpocty = true;
    return;
  }
  uiBtc = jsonBool(d["show"]["btc"], true);
  uiCitace = jsonBool(d["show"]["citace"], true);
  uiOdpocty = jsonBool(d["show"]["odpocty"], true);
}

void loadUiConfig() {
  if (prefs.begin("uicfg", true)) {
    uiCfgJson = prefs.getString("cfg", "{}");
    uiCss = prefs.getString("css", "");
    uiHtop = prefs.getString("htop", "");
    uiHbot = prefs.getString("hbot", "");
    prefs.end();
  }
  if (uiCfgJson.length() == 0) uiCfgJson = "{}";
  parseUiFlags();
}

void saveUiConfig() {
  if (!prefs.begin("uicfg", false)) return;
  prefs.putString("cfg", uiCfgJson);
  prefs.putString("css", uiCss);
  prefs.putString("htop", uiHtop);
  prefs.putString("hbot", uiHbot);
  prefs.end();
}

// Vrátí "" když OK, jinak popis chyby.
String applyUiJson(JsonVariantConst v) {
  if (v.isNull()) return "";
  String cfg = "{}";
  if (!v["cfg"].isNull()) {
    cfg = "";
    serializeJson(v["cfg"], cfg);
  }
  String css = v["css"] | "";
  String htop = v["htop"] | "";
  String hbot = v["hbot"] | "";
  if (cfg.length() > UI_CFG_MAX) return "Konfigurace vzhledu je moc dlouhá";
  if (css.length() > UI_TEXT_MAX || htop.length() > UI_TEXT_MAX || hbot.length() > UI_TEXT_MAX)
    return "Vlastní CSS/HTML může mít nejvýš 3000 znaků na pole";
  uiCfgJson = cfg;
  uiCss = css;
  uiHtop = htop;
  uiHbot = hbot;
  saveUiConfig();
  parseUiFlags();
  return "";
}

void fillUi(JsonObject o) {
  o["cfg"] = serialized(uiCfgJson);
  o["css"] = uiCss;
  o["htop"] = uiHtop;
  o["hbot"] = uiHbot;
}

void handleUiGet() {
  DynamicJsonDocument doc(16384);
  fillUi(doc.to<JsonObject>());
  String json;
  serializeJson(doc, json);
  server.send(200, "application/json", json);
}

void handleUiPost() {
  if (!requireAuth()) return;
  DynamicJsonDocument doc(16384);
  if (deserializeJson(doc, server.arg("plain"))) {
    server.send(400, "application/json", "{\"error\":\"Bad JSON\"}");
    return;
  }
  String err = applyUiJson(doc.as<JsonVariantConst>());
  if (err.length()) {
    DynamicJsonDocument out(256);
    out["error"] = err;
    String json;
    serializeJson(out, json);
    server.send(400, "application/json", json);
    return;
  }
  // vypnuté zdroje už nestahovat, zapnuté načíst znovu
  cachedQuote = "";
  odpoctyCache = "";
  lastQuoteFetch = 0;
  lastOdpoctyFetch = 0;
  server.send(200, "application/json", "{\"status\":\"updated\"}");
}

// ============================================================================
//  Aktualizace firmware z GitHubu (firmware/manifest.json)
// ============================================================================
#ifndef UPDATE_REPO
#define UPDATE_REPO "marek9336/SIKO_teplomer"
#endif
#define DEFAULT_MANIFEST_URL "https://raw.githubusercontent.com/" UPDATE_REPO "/refs/heads/main/firmware/manifest.json"

bool updAutoCheck = true;
bool updAutoInstall = false;
int updHour = 3;        // hodina automatické instalace (místní čas), -1 = kdykoli
int updIntervalH = 24;  // jak často hledat
String updManifestURL = DEFAULT_MANIFEST_URL;
String updLatestURL = "";
String updLatestSha = "";
uint32_t updLatestSize = 0;
String updNotes = "";
String updLastError = "";
unsigned long updLastCheckAt = 0;  // millis (0 = ještě nikdy)
time_t updLastCheckEpoch = 0;
int updProgress = 0;
bool updCheckRequested = false;
bool updInstallRequested = false;

String boardKey() {
#if CONFIG_IDF_TARGET_ESP32P4
  esp_chip_info_t ci;
  esp_chip_info(&ci);
  return ci.revision < 300 ? "esp32p4-rev1" : "esp32p4";
#elif CONFIG_IDF_TARGET_ESP32C3
  return "esp32c3";
#else
  return CONFIG_IDF_TARGET;
#endif
}

// porovná "1.2.10" vs "1.2.9": >0 když a je novější
int cmpVersion(const String& a, const String& b) {
  int ia = 0, ib = 0;
  for (int part = 0; part < 4; part++) {
    long va = 0, vb = 0;
    while (ia < (int)a.length() && isDigit(a[ia])) va = va * 10 + (a[ia++] - '0');
    while (ib < (int)b.length() && isDigit(b[ib])) vb = vb * 10 + (b[ib++] - '0');
    if (va != vb) return va > vb ? 1 : -1;
    while (ia < (int)a.length() && !isDigit(a[ia])) ia++;
    while (ib < (int)b.length() && !isDigit(b[ib])) ib++;
  }
  return 0;
}

void loadUpdateConfig() {
  if (!prefs.begin("updcfg", true)) return;
  updAutoCheck = prefs.getBool("auto", true);
  updAutoInstall = prefs.getBool("inst", false);
  updHour = prefs.getInt("hour", 3);
  updIntervalH = prefs.getInt("ivl", 24);
  String u = prefs.getString("url", DEFAULT_MANIFEST_URL);
  prefs.end();
  u.trim();
  if (u.length() > 0) updManifestURL = u;
  if (updHour < -1 || updHour > 23) updHour = 3;
  if (updIntervalH < 1 || updIntervalH > 720) updIntervalH = 24;
}

void saveUpdateConfig() {
  if (!prefs.begin("updcfg", false)) return;
  prefs.putBool("auto", updAutoCheck);
  prefs.putBool("inst", updAutoInstall);
  prefs.putInt("hour", updHour);
  prefs.putInt("ivl", updIntervalH);
  prefs.putString("url", updManifestURL);
  prefs.end();
}

void applyUpdateJson(JsonVariantConst v) {
  if (v.isNull()) return;
  updAutoCheck = jsonBool(v["autoCheck"], updAutoCheck);
  updAutoInstall = jsonBool(v["autoInstall"], updAutoInstall);
  int h = v["hour"] | updHour;
  int ivl = v["intervalH"] | updIntervalH;
  String url = v["manifestURL"] | updManifestURL;
  url.trim();
  if (h >= -1 && h <= 23) updHour = h;
  if (ivl >= 1 && ivl <= 720) updIntervalH = ivl;
  if (url.length() > 0) updManifestURL = url;
  saveUpdateConfig();
}

void fillUpdateConfig(JsonObject o) {
  o["autoCheck"] = updAutoCheck;
  o["autoInstall"] = updAutoInstall;
  o["hour"] = updHour;
  o["intervalH"] = updIntervalH;
  o["manifestURL"] = updManifestURL;
}

bool checkForUpdate() {
  updState = "checking";
  updLastCheckAt = millis() | 1;
  time(&updLastCheckEpoch);
  String body;
  if (!httpsGET(updManifestURL.c_str(), body)) {
    updState = "error";
    updLastError = "Manifest se nepodařilo stáhnout";
    return false;
  }
  DynamicJsonDocument m(6144);
  if (deserializeJson(m, body)) {
    updState = "error";
    updLastError = "Manifest není platný JSON";
    return false;
  }
  String key = boardKey();
  JsonVariantConst b = m["boards"][key];
  if (b.isNull()) {
    updState = "error";
    updLastError = "Manifest nemá firmware pro tuto desku (" + key + ")";
    return false;
  }
  updLatest = b["version"] | "";
  updLatestURL = b["url"] | "";
  updLatestSha = b["sha256"] | "";
  updLatestSize = b["size"] | 0;
  updNotes = m["notes"] | "";
  if (updLatestURL.length() > 0 && !updLatestURL.startsWith("http")) {
    // relativní cesta vůči manifestu
    updLatestURL = updManifestURL.substring(0, updManifestURL.lastIndexOf('/') + 1) + updLatestURL;
  }
  updLastError = "";
  updState = (updLatest.length() && cmpVersion(updLatest, FW_VERSION) > 0) ? "available" : "uptodate";
  Serial.printf("[UPD] %s: aktualni %s, nejnovejsi %s\n", updState.c_str(), FW_VERSION, updLatest.c_str());
  return true;
}

bool installUpdate() {
  if (updLatestURL.length() == 0) {
    updState = "error";
    updLastError = "Není známá adresa firmware, nejdřív zkontroluj aktualizace";
    return false;
  }
  updState = "installing";
  updProgress = 0;
  Serial.printf("[UPD] Stahuji %s\n", updLatestURL.c_str());

  SecureClient secure;
  secure.setInsecure();
  PlainClient plain;
  HTTPClient http;
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.setTimeout(20000);
  bool begun = updLatestURL.startsWith("https") ? http.begin(secure, updLatestURL) : http.begin(plain, updLatestURL);
  if (!begun) {
    updState = "error";
    updLastError = "Nelze otevřít adresu firmware";
    return false;
  }
  int code = http.GET();
  if (code != 200) {
    http.end();
    updState = "error";
    updLastError = "Stažení firmware selhalo (HTTP " + String(code) + ")";
    return false;
  }
  int len = http.getSize();
  if (len <= 0 && updLatestSize > 0) len = updLatestSize;

  const esp_partition_t* part = esp_ota_get_next_update_partition(NULL);
  if (part == NULL || (len > 0 && (uint32_t)len > part->size)) {
    http.end();
    updState = "error";
    updLastError = part == NULL ? "Chybí OTA oddíl" : "Firmware je větší než OTA oddíl";
    return false;
  }
  esp_ota_handle_t h = 0;
  if (esp_ota_begin(part, len > 0 ? (size_t)len : OTA_SIZE_UNKNOWN, &h) != ESP_OK) {
    http.end();
    updState = "error";
    updLastError = "esp_ota_begin selhal";
    return false;
  }

#if USE_SHA2BUILDER
  SHA256Builder sha;
  sha.begin();
#else
  mbedtls_sha256_context sha;
  mbedtls_sha256_init(&sha);
  mbedtls_sha256_starts(&sha, 0);
#endif
  auto* stream = http.getStreamPtr();
  static uint8_t buf[2048];
  size_t total = 0;
  unsigned long lastData = millis();
  String err = "";
  while (len <= 0 || total < (size_t)len) {
    size_t avail = stream->available();
    if (avail) {
      int r = stream->readBytes(buf, avail > sizeof(buf) ? sizeof(buf) : avail);
      if (r <= 0) continue;
      if (total == 0) {
        if (buf[0] != 0xE9) { err = "Soubor není firmware ESP"; break; }
#ifdef FW_CHIP_ID
        if (r >= 14 && ((int)buf[12] | ((int)buf[13] << 8)) != FW_CHIP_ID) { err = "Firmware je pro jiný čip"; break; }
#endif
      }
      if (esp_ota_write(h, buf, r) != ESP_OK) { err = "Zápis do flash selhal"; break; }
#if USE_SHA2BUILDER
      sha.add(buf, r);
#else
      mbedtls_sha256_update(&sha, buf, r);
#endif
      total += r;
      lastData = millis();
      if (len > 0) updProgress = (int)(total * 100 / (size_t)len);
    } else {
      if (!http.connected() && len <= 0) break;
      if (millis() - lastData > 20000UL) { err = "Stahování se zaseklo"; break; }
      delay(2);
    }
  }
  http.end();
  uint8_t digest[32];
#if USE_SHA2BUILDER
  sha.calculate();
  sha.getBytes(digest);
#else
  mbedtls_sha256_finish(&sha, digest);
  mbedtls_sha256_free(&sha);
#endif

  if (err.length() == 0 && len > 0 && total != (size_t)len) err = "Neúplné stažení";
  if (err.length() == 0 && updLatestSha.length() == 64) {
    char hex[65];
    for (int i = 0; i < 32; i++) sprintf(hex + i * 2, "%02x", digest[i]);
    if (!updLatestSha.equalsIgnoreCase(String(hex))) err = "Kontrolní součet SHA-256 nesedí";
  }
  if (err.length() == 0 && esp_ota_end(h) != ESP_OK) err = "Ověření obrazu selhalo";
  else if (err.length()) esp_ota_abort(h);
  if (err.length() == 0 && esp_ota_set_boot_partition(part) != ESP_OK) err = "Nelze aktivovat nový oddíl";
  if (err.length()) {
    updState = "error";
    updLastError = err;
    Serial.printf("[UPD] Chyba: %s\n", err.c_str());
    return false;
  }
  updState = "restarting";
  updProgress = 100;
  Serial.println("[UPD] Hotovo, restartuji");
  delay(800);
  ESP.restart();
  return true;
}

void updateLoop() {
  if (updCheckRequested) {
    updCheckRequested = false;
    checkForUpdate();
  }
  if (updInstallRequested) {
    updInstallRequested = false;
    if (updState != "available") checkForUpdate();
    if (updState == "available") installUpdate();
    return;
  }
  if (!netConnected) return;
  if (updAutoCheck) {
    unsigned long ivl = (unsigned long)updIntervalH * 3600000UL;
    bool due = (updLastCheckAt == 0) ? (millis() > 120000UL) : (millis() - updLastCheckAt >= ivl);
    if (due) checkForUpdate();
  }
  if (updAutoInstall && updState == "available") {
    struct tm t;
    bool timeOk = getLocalTime(&t, 0);
    if (updHour < 0 || (timeOk && t.tm_hour == updHour)) installUpdate();
  }
}

void handleUpdateGet() {
  DynamicJsonDocument doc(2048);
  doc["current"] = FW_VERSION;
  doc["board"] = boardKey();
  doc["state"] = updState;
  doc["latest"] = updLatest;
  doc["notes"] = updNotes;
  doc["error"] = updLastError;
  doc["progress"] = updProgress;
  doc["lastCheckAgoSec"] = updLastCheckAt ? (long)((millis() - updLastCheckAt) / 1000) : -1;
  struct tm t;
  if (getLocalTime(&t, 0)) {
    char b[24];
    strftime(b, sizeof(b), "%d.%m.%Y %H:%M", &t);
    doc["deviceTime"] = b;
  }
  fillUpdateConfig(doc.createNestedObject("config"));
  String json;
  serializeJson(doc, json);
  server.send(200, "application/json", json);
}

void handleUpdateConfigPost() {
  if (!requireAuth()) return;
  DynamicJsonDocument doc(1024);
  if (deserializeJson(doc, server.arg("plain"))) {
    server.send(400, "application/json", "{\"error\":\"Bad JSON\"}");
    return;
  }
  applyUpdateJson(doc.as<JsonVariantConst>());
  server.send(200, "application/json", "{\"status\":\"updated\"}");
}

void handleUpdateCheck() {
  if (!requireAuth()) return;
  updCheckRequested = true;
  server.send(202, "application/json", "{\"status\":\"checking\"}");
}

void handleUpdateInstall() {
  if (!requireAuth()) return;
  updInstallRequested = true;
  server.send(202, "application/json", "{\"status\":\"installing\"}");
}

// ============================================================================
//  Záloha a obnova nastavení
// ============================================================================
void fillMainConfig(JsonObject doc, bool withPass);
void applyMainConfig(JsonDocument& doc);

void handleConfigExport() {
  if (!requireAuth()) return;
  DynamicJsonDocument doc(20000);
  doc["type"] = "siko-teplomer-config";
  doc["fwVersion"] = FW_VERSION;
  doc["board"] = BOARD_NAME;
  fillMainConfig(doc.createNestedObject("config"), false);
  fillUi(doc.createNestedObject("ui"));
  fillUpdateConfig(doc.createNestedObject("update"));
  String json;
  serializeJsonPretty(doc, json);
  server.sendHeader("Content-Disposition", "attachment; filename=\"teplomer-nastaveni.json\"");
  server.send(200, "application/json", json);
}

void handleConfigImport() {
  if (!requireAuth()) return;
  DynamicJsonDocument doc(24000);
  if (deserializeJson(doc, server.arg("plain"))) {
    server.send(400, "application/json", "{\"error\":\"Soubor není platný JSON\"}");
    return;
  }
  if (String((const char*)(doc["type"] | "")) != "siko-teplomer-config") {
    server.send(400, "application/json", "{\"error\":\"Není to záloha nastavení teploměru\"}");
    return;
  }
  String err = applyUiJson(doc["ui"].as<JsonVariantConst>());
  if (err.length()) {
    server.send(400, "application/json", "{\"error\":\"Vzhled: neplatná data\"}");
    return;
  }
  applyUpdateJson(doc["update"].as<JsonVariantConst>());
  if (!doc["config"].isNull()) {
    DynamicJsonDocument c(4096);
    c.set(doc["config"]);
    applyMainConfig(c);
  }
  server.send(200, "application/json", "{\"status\":\"imported\"}");
}

// ============================================================================
//  Wi-Fi (jen ESP32-C3): údaje v NVS, ne v binárce; bez nich setup AP
// ============================================================================
#if !BOARD_HAS_ETH
#ifndef SETUP_AP_PASSWORD
#define SETUP_AP_PASSWORD "teplomer"
#endif
String wifiSsid = "";
String wifiPass = "";
unsigned long apStartedAt = 0;
unsigned long wifiLastOkAt = 0;

void loadWifiConfig() {
  if (!prefs.begin("wificfg", true)) return;
  wifiSsid = prefs.getString("ssid", "");
  wifiPass = prefs.getString("pass", "");
  prefs.end();
}

void saveWifiConfig() {
  if (!prefs.begin("wificfg", false)) return;
  prefs.putString("ssid", wifiSsid);
  prefs.putString("pass", wifiPass);
  prefs.end();
}

DNSServer dnsServer;  // captive portál: všechny dotazy v hotspotu vedou na teploměr

void startSetupAP() {
  if (apActive) return;
  String mac = WiFi.macAddress();
  mac.replace(":", "");
  String name = "Teplomer-Setup-" + mac.substring(mac.length() - 4);
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(name.c_str(), SETUP_AP_PASSWORD);
  apActive = true;
  apStartedAt = millis();
  dnsServer.start(53, "*", WiFi.softAPIP());
  Serial.printf("[WiFi] Nastavovací síť %s (heslo %s), adresa http://%s/settings\n", name.c_str(), SETUP_AP_PASSWORD,
                WiFi.softAPIP().toString().c_str());
}

void connectWifi() {
  loadWifiConfig();
#ifdef WIFI_SSID
  // jednorázový přenos údajů ze secrets.h (soukromé sestavení) do NVS
  if (wifiSsid.length() == 0 && String(WIFI_SSID).length() > 0 && String(WIFI_SSID) != "TvojeWiFi") {
    wifiSsid = WIFI_SSID;
    wifiPass = WIFI_PASSWORD;
    saveWifiConfig();
  }
#endif
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(deviceHostname.c_str());
  wifi_config_t stored;
  bool hasStored = esp_wifi_get_config(WIFI_IF_STA, &stored) == ESP_OK && stored.sta.ssid[0] != 0;
  if (wifiSsid.length() == 0 && !hasStored) {
    Serial.println("[WiFi] Wi-Fi není zadaná – spouštím hotspot");
    startSetupAP();
    return;
  }
  if (wifiSsid.length() > 0) WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());
  else WiFi.begin();  // údaje, které si Wi-Fi uložila za předchozí verze firmware
  unsigned long t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 30000UL) {
    delay(500);
    Serial.print(".");
  }
  if (WiFi.status() == WL_CONNECTED) {
    netConnected = true;
    wifiLastOkAt = millis();
    if (wifiSsid.length() == 0) {  // převzít údaje ze starého firmware
      wifiSsid = WiFi.SSID();
      wifiPass = WiFi.psk();
      saveWifiConfig();
    }
  } else {
    Serial.println("\n[WiFi] Nepřipojeno");
    startSetupAP();
  }
}

void wifiLoop() {
  bool ok = WiFi.status() == WL_CONNECTED;
  netConnected = ok;
  if (ok) wifiLastOkAt = millis();
  if (apActive) dnsServer.processNextRequest();
  if (!ok && !apActive && millis() - wifiLastOkAt > 60000UL) startSetupAP();
  // po připojení nechat nastavovací síť ještě 5 minut, pak vypnout
  if (ok && apActive && millis() - apStartedAt > 300000UL) {
    dnsServer.stop();
    WiFi.softAPdisconnect(true);
    WiFi.mode(WIFI_STA);
    apActive = false;
  }
}

void handleWifiScan() {
  if (!requireAuth()) return;
  int n = WiFi.scanNetworks();
  DynamicJsonDocument d(4096);
  JsonArray a = d.to<JsonArray>();
  for (int i = 0; i < n && i < 25; i++) {
    JsonObject o = a.createNestedObject();
    o["ssid"] = WiFi.SSID(i);
    o["rssi"] = WiFi.RSSI(i);
  }
  WiFi.scanDelete();
  String json;
  serializeJson(d, json);
  server.send(200, "application/json", json);
}

void handleWifiPost() {
  if (!requireAuth()) return;
  DynamicJsonDocument doc(512);
  if (deserializeJson(doc, server.arg("plain"))) {
    server.send(400, "application/json", "{\"error\":\"Bad JSON\"}");
    return;
  }
  String s = doc["ssid"] | "";
  String p = doc["pass"] | "";
  s.trim();
  if (s.length() == 0) {
    server.send(400, "application/json", "{\"error\":\"Chybí název sítě\"}");
    return;
  }
  wifiSsid = s;
  wifiPass = p;
  saveWifiConfig();
  server.send(200, "application/json", "{\"status\":\"saved\",\"message\":\"Uloženo, restartuji\"}");
  delay(500);
  ESP.restart();
}
#endif


#if BOARD_HAS_ETH
// Volá se z jiného vlákna (síťová úloha) – jen nastavujeme příznak a logujeme.
void onNetEvent(arduino_event_id_t event) {
  switch (event) {
    case ARDUINO_EVENT_ETH_START:
      ETH.setHostname(deviceHostname.c_str());
      break;
    case ARDUINO_EVENT_ETH_CONNECTED:
      Serial.println("[ETH] Kabel připojen");
      break;
    case ARDUINO_EVENT_ETH_GOT_IP:
      Serial.print("[ETH] IP: ");
      Serial.println(ETH.localIP());
      netConnected = true;
      break;
    case ARDUINO_EVENT_ETH_LOST_IP:
    case ARDUINO_EVENT_ETH_DISCONNECTED:
    case ARDUINO_EVENT_ETH_STOP:
      Serial.println("[ETH] Odpojeno");
      netConnected = false;
      break;
    default:
      break;
  }
}
#endif

void setup() {
  Serial.begin(115200);
  EEPROM.begin(16);
#if ENABLE_DS18B20
  sensors.begin();
#endif
  dhtInit();
  loadComfortFromEEPROM();
  loadURLConfig();
  loadAuthConfig();
  loadSensorConfig();
  loadHostname();
  loadUiConfig();
  loadUpdateConfig();
  readTemperature();
  for (int i = 0; i < MIN_HISTORY_MINUTES; i++) minuteHistory[i] = NAN;
  minuteHistoryCount = 0;
  minuteAvgTemp = temperature;  // do prvního commit-u ukaž aktuální
  lastMinuteCommit = millis();  // start 1min okna

#if BOARD_HAS_ETH
  Network.onEvent(onNetEvent);
  if (!ETH.begin(ETH_PHY_IP101, ETH_PHY_ADDR_CFG, 31, 52, 51, EMAC_CLK_EXT_IN)) {
    Serial.println("[ETH] Start Ethernetu selhal (PHY nenalezen?)");
  }
  unsigned long ethWaitStart = millis();
  while (!netConnected && millis() - ethWaitStart < 15000UL) {
    delay(250);
    Serial.print(".");
  }
  if (netConnected) Serial.println("\nEthernet připojen!");
  else Serial.println("\n[ETH] Zatím bez IP (je zapojený kabel?), pokračuji – IP se vypíše po připojení.");
  Serial.print("ESP MAC adresa: ");
  Serial.println(ETH.macAddress());
  Serial.print("ESP hostname: ");
  Serial.println(deviceHostname);
  Serial.print("ComfortMin: ");
  Serial.println(comfortMin);
  Serial.print("ComfortMax: ");
  Serial.println(comfortMax);
  Serial.print("ESP IP adresa: ");
  Serial.println(ETH.localIP());
#else
  connectWifi();
  Serial.println(netConnected ? "\nWiFi připojeno!" : "\nWiFi zatím nepřipojeno – nastav ji přes nastavovací síť.");
  Serial.print("ESP MAC adresa: ");
  Serial.println(WiFi.macAddress());
  Serial.print("ESP hostname: ");
  Serial.println(WiFi.getHostname());
  Serial.print("ESP SSID: ");
  Serial.println(WiFi.SSID());
  Serial.print("ESP RSSI: ");
  Serial.println(WiFi.RSSI());
  Serial.print("ESP BSSID: ");
  Serial.println(WiFi.BSSIDstr());
  Serial.print("ESP channel: ");
  Serial.println(WiFi.channel());
  Serial.print("ComfortMin: ");
  Serial.println(comfortMin);
  Serial.print("ComfortMax: ");
  Serial.println(comfortMax);
  Serial.print("ESP IP adresa: ");
  Serial.println(WiFi.localIP());
#endif

  // čas pro automatické aktualizace (CET/CEST)
  configTzTime("CET-1CEST,M3.5.0,M10.5.0/3", "pool.ntp.org", "time.google.com");

  // Inicializace historie
  for (int i = 0; i < HISTORY_SIZE; i++) history[i] = humHistory[i] = NAN;
  historyCount = 0;

  server.on("/", []() {
    sendGzipPage(INDEX_HTML_GZ, INDEX_HTML_GZ_LEN);
  });
  server.on("/api/temp", handleTemp);
  server.on("/api/history", handleHistory);
  server.on("/api/value", handleValue);
  server.on("/api/status", handleStatus);
  server.on("/api/hostname", HTTP_POST, handleHostnamePost);
  server.on("/api/config", HTTP_GET, handleGetConfig);
  server.on("/api/config", HTTP_POST, handleSetConfig);
  server.on("/api/clearhistory", HTTP_POST, handleClearHistory);
  server.on("/api/meme", handleMeme);
  server.on("/api/setcomfort", handleSetComfort);
  server.on("/api/odpocty", handleOdpocty);
  server.on("/api/ui", HTTP_GET, handleUiGet);
  server.on("/api/ui", HTTP_POST, handleUiPost);
  server.on("/api/update", HTTP_GET, handleUpdateGet);
  server.on("/api/update/config", HTTP_POST, handleUpdateConfigPost);
  server.on("/api/update/check", HTTP_POST, handleUpdateCheck);
  server.on("/api/update/install", HTTP_POST, handleUpdateInstall);
  server.on("/api/config/export", HTTP_GET, handleConfigExport);
  server.on("/api/config/import", HTTP_POST, handleConfigImport);
#if !BOARD_HAS_ETH
  server.on("/api/wifi", HTTP_POST, handleWifiPost);
  server.on("/api/wifi/scan", HTTP_GET, handleWifiScan);
#endif
  server.on(
    "/update", HTTP_POST,
    []() {
      if (!requireAuth()) return;
      bool ok = otaUploadStarted && otaUploadEnded && otaLastSuccess && otaLastError.length() == 0;
      StaticJsonDocument<256> out;
      out["ok"] = ok;
      out["version"] = FW_VERSION;
      out["upload_started"] = otaUploadStarted;
      out["upload_ended"] = otaUploadEnded;
      out["bytes_written"] = (uint32_t)otaBytesWritten;
      out["bytes_expected"] = (uint32_t)otaBytesExpected;
      out["first_byte"] = otaFirstByte;
      out["target_partition"] = otaTargetLabel;
      out["running_partition"] = otaRunningLabel;
      if (ok) {
        out["message"] = "OTA OK, restartuji...";
      } else {
        if (otaLastError.length() == 0) {
          if (!otaUploadStarted) otaLastError = "Upload handler not triggered";
          else if (!otaUploadEnded) otaLastError = "Upload did not finish";
          else otaLastError = "OTA finalize failed";
        }
        out["message"] = "OTA FAIL";
        out["error"] = otaLastError;
        out["error_code"] = otaLastErrorCode;
      }
      String response;
      serializeJson(out, response);
      server.sendHeader("Connection", "close");
      server.send(ok ? 200 : 500, "application/json", response);
      delay(500);
      if (ok) ESP.restart();
      otaUploadStarted = false;
      otaUploadEnded = false;
      otaLastSuccess = false;
      otaSizeKnown = false;
      otaBytesExpected = 0;
      otaBytesWritten = 0;
      otaLastErrorCode = 0;
      otaHandle = 0;
      otaTargetPart = NULL;
      otaFirstByte = -1;
      otaTargetLabel = "";
      otaRunningLabel = "";
    },
    []() {
      if (!server.authenticate(webAdminUser.c_str(), webAdminPass.c_str())) {
        server.requestAuthentication(BASIC_AUTH, "IT teplomer settings");
        return;
      }
      HTTPUpload& upload = server.upload();
      if (upload.status == UPLOAD_FILE_START) {
        otaLastError = "";
        otaLastSuccess = false;
        otaUploadStarted = true;
        otaUploadEnded = false;
        otaSizeKnown = (upload.totalSize > 0);
        otaBytesExpected = upload.totalSize;
        otaBytesWritten = 0;
        otaLastErrorCode = 0;
        otaHandle = 0;
        otaTargetPart = NULL;
        otaFirstByte = -1;
        otaTargetLabel = "";
        otaRunningLabel = "";

        const esp_partition_t* runningPart = esp_ota_get_running_partition();
        if (runningPart != NULL) otaRunningLabel = String(runningPart->label);

        otaTargetPart = esp_ota_get_next_update_partition(NULL);
        if (otaTargetPart == NULL) {
          otaLastError = "No OTA partition available";
          otaLastErrorCode = (int)ESP_ERR_NOT_FOUND;
          return;
        }
        otaTargetLabel = String(otaTargetPart->label);

        size_t beginSize = otaSizeKnown ? upload.totalSize : OTA_SIZE_UNKNOWN;
        esp_err_t err = esp_ota_begin(otaTargetPart, beginSize, &otaHandle);
        if (err != ESP_OK) {
          otaLastErrorCode = (int)err;
          otaLastError = otaErrorToString(err);
          Serial.printf("[OTA] begin failed: %s (%d)\n", otaLastError.c_str(), otaLastErrorCode);
        }
      } else if (upload.status == UPLOAD_FILE_WRITE) {
        if (otaHandle == 0 || otaTargetPart == NULL) {
          if (otaLastError.length() > 0) return;  // upload už byl odmítnut, zbytek dat jen zahodit
          otaLastError = "OTA write before begin";
          otaLastErrorCode = (int)ESP_FAIL;
          otaLastSuccess = false;
          return;
        }
        if (otaBytesWritten == 0 && upload.currentSize > 0) {
          otaFirstByte = (int)upload.buf[0];
          if (otaFirstByte != 0xE9) {
            otaLastError = "Invalid image magic (expected 0xE9)";
            otaLastErrorCode = (int)ESP_ERR_OTA_VALIDATE_FAILED;
            otaLastSuccess = false;
            esp_ota_abort(otaHandle);
            otaHandle = 0;
            return;
          }
#ifdef FW_CHIP_ID
          if (upload.currentSize >= 14) {
            int chipId = (int)upload.buf[12] | ((int)upload.buf[13] << 8);
            if (chipId != FW_CHIP_ID) {
              otaLastError = String("Firmware je pro jiny cip (chip_id ") + chipId + ", tato deska " + FW_CHIP_ID + " = " + BOARD_NAME + ")";
              otaLastErrorCode = (int)ESP_ERR_OTA_VALIDATE_FAILED;
              otaLastSuccess = false;
              esp_ota_abort(otaHandle);
              otaHandle = 0;
              return;
            }
          }
#endif
        }
        esp_err_t err = esp_ota_write(otaHandle, (const void*)upload.buf, upload.currentSize);
        if (err != ESP_OK) {
          otaLastErrorCode = (int)err;
          otaLastError = otaErrorToString(err);
          otaLastSuccess = false;
          Serial.printf("[OTA] write failed: %s (%d)\n", otaLastError.c_str(), otaLastErrorCode);
        } else {
          otaBytesWritten += upload.currentSize;
        }
      } else if (upload.status == UPLOAD_FILE_ABORTED) {
        otaLastError = "Upload aborted by client";
        otaLastSuccess = false;
        otaUploadEnded = false;
        otaLastErrorCode = (int)ESP_ERR_INVALID_STATE;
        if (otaHandle != 0) {
          esp_ota_abort(otaHandle);
          otaHandle = 0;
        }
      } else if (upload.status == UPLOAD_FILE_END) {
        otaUploadEnded = true;
        if (otaHandle == 0 || otaTargetPart == NULL) {
          if (otaLastError.length() == 0) {  // nepřepisovat konkrétní důvod (jiný čip, špatná hlavička)
            otaLastError = "OTA end without valid handle";
            otaLastErrorCode = (int)ESP_FAIL;
          }
          otaLastSuccess = false;
        } else {
          esp_err_t err = esp_ota_end(otaHandle);
          if (err != ESP_OK) {
            otaLastErrorCode = (int)err;
            otaLastError = otaErrorToString(err);
            otaLastSuccess = false;
            Serial.printf("[OTA] end failed: %s (%d)\n", otaLastError.c_str(), otaLastErrorCode);
          } else {
            err = esp_ota_set_boot_partition(otaTargetPart);
            if (err != ESP_OK) {
              otaLastErrorCode = (int)err;
              otaLastError = otaErrorToString(err);
              otaLastSuccess = false;
              Serial.printf("[OTA] activate failed: %s (%d)\n", otaLastError.c_str(), otaLastErrorCode);
            } else {
              otaLastSuccess = true;
            }
          }
          otaHandle = 0;
        }
      }
    });

  // Nové endpointy:
  server.on("/api/btc", handleBTC);
  server.on("/api/citace", handleCitace);

  // /settings
  server.on("/settings", HTTP_GET, []() {
    if (!requireAuth()) return;
    sendGzipPage(SETTINGS_HTML_GZ, SETTINGS_HTML_GZ_LEN);
  });

  // neznámé adresy: v hotspotu přesměrovat na nastavení Wi-Fi (captive portál telefonu), jinak 404
  server.onNotFound([]() {
#if !BOARD_HAS_ETH
    if (apActive) {
      server.sendHeader("Location", String("http://") + WiFi.softAPIP().toString() + "/settings#sec-wifi", true);
      server.send(302, "text/plain", "");
      return;
    }
#endif
    server.send(404, "text/plain", "Not found");
  });

  server.begin();
}

void loop() {
  static unsigned long lastSampleAt = 0;
  static unsigned long lastConsoleLog = 0;
  unsigned long now = millis();
  server.handleClient();
#if !BOARD_HAS_ETH
  wifiLoop();
#endif
  updateLoop();

  // Čtení jednou za sekundu bez blokování celé smyčky
  if (now - lastSampleAt >= 1000UL) {
    lastSampleAt = now;
    readTemperature();

    if (!isnan(temperature) && temperature > -100.0 && temperature < 100.0) {
      minuteSum += temperature;
      minuteSamples++;

      if (avgCount < 5) {
        avgBuf[avgCount++] = temperature;
      } else {
        for (int i = 1; i < 5; i++) avgBuf[i - 1] = avgBuf[i];
        avgBuf[4] = temperature;
      }
    }
  }

  // každých 60 s zveřejni průměr poslední minuty
  if (millis() - lastMinuteCommit >= 60000UL) {
    if (minuteSamples > 0) {
      minuteAvgTemp = minuteSum / minuteSamples;
    }
    // push do minutové historie pro Δ1h
    pushMinuteHistory(minuteAvgTemp);

    // reset okna
    minuteSum = 0.0;
    minuteSamples = 0;
    lastMinuteCommit = millis();
  }

  // každých ~5 s uložit průměr 5 posledních měření do historie
  if (millis() - lastUpdateTime > 5000) {
    if (avgCount > 0) {
      float sum = 0;
      for (int i = 0; i < avgCount; i++) sum += avgBuf[i];
      float avg = sum / avgCount;
      pushHistory(avg);
      // vyprázdnit pro další okno
      avgCount = 0;
    } else {
      // není nová validní data → push NAN pro konzistenci
      pushHistory(NAN);
    }
    lastUpdateTime = millis();
  }

  if (millis() - lastConsoleLog > 5000) {
    if (useNTC) {
      int analogValue = analogRead(THERMISTOR_PIN);
      Serial.print("Analogová data: ");
      Serial.print(analogValue);
      Serial.print(" | NTC raw: ");
      Serial.print(lastRawTemperature);
    } else if (sensorType == SENSOR_DHT11) {
      Serial.print("DHT11 raw: ");
      Serial.print(lastRawTemperature);
      Serial.print(" °C | vlhkost: ");
      Serial.print(dhtHumidity);
      Serial.print(" % | chyba: ");
      Serial.print(dhtLastError);
      Serial.print(" (celkem ");
      Serial.print(dhtErrorCount);
      Serial.print(")");
    } else {
      Serial.print("DS18B20 raw: ");
      Serial.print(lastRawTemperature);
    }
    Serial.print(" | Kalibrovaná teplota: ");
    Serial.println(temperature);
    lastConsoleLog = millis();
  }

  delay(2);
}

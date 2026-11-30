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
#include <mbedtls/sha256.h>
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
#include <WiFiClientSecure.h>
typedef WiFiClientSecure SecureClient;
typedef WiFiClient PlainClient;
#endif
#include <Update.h>
#include <math.h>
#include <esp_ota_ops.h>
#include <esp_err.h>
#include <Preferences.h>

#define FW_VERSION "1.2.0"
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
unsigned long lastUpdateTime = 0;

// --- Historie (oprava na 288) ---
#define HISTORY_SIZE 288
float history[HISTORY_SIZE];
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

bool requireAuth() {
  if (server.authenticate(webAdminUser.c_str(), webAdminPass.c_str())) return true;
  server.requestAuthentication(BASIC_AUTH, "IT teplomer settings");
  return false;
}

String selectMemeURL() {
  float temp = getAveragedTemperature();

  Serial.print("Teplota: ");
  Serial.println(temp);

  if (isnan(temp) || temp <= -999) {
    return memeBaseURL + "error.png";
  } else if (temp < (comfortMin - 2.0)) {
    return memeBaseURL + "zima_3.png";
  } else if (temp < (comfortMin - 1.0)) {
    return memeBaseURL + "zima_2.png";
  } else if (temp < comfortMin) {
    return memeBaseURL + "zima_1.png";
  } else if (temp > (comfortMax + 2.0)) {
    return memeBaseURL + "horko_3.png";
  } else if (temp > (comfortMax + 1.0)) {
    return memeBaseURL + "horko_2.png";
  } else if (temp > comfortMax) {
    return memeBaseURL + "horko_1.png";
  } else {
    return memeBaseURL + "ok_1.png";
  }
}

// --- HTML ---
const char index_html[] PROGMEM = R"rawliteral(
<!DOCTYPE HTML><html><head>
<meta charset="UTF-8"><meta name="viewport" content="width=device-width, initial-scale=1">
<title>Teploměr</title>
<link rel="icon" href="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 64 64'%3E%3Ctext y='50' font-size='50'%3E%F0%9F%90%A5%3C/text%3E%3C/svg%3E">
<style>
  :root { --bg:#1e1e1e; --fg:#f0f0f0; --accent:#00d1b2; --muted:#ddd; --scale:1; }
  body { background:var(--bg); color:var(--fg); font-family:Arial, sans-serif; text-align:center; margin:0; padding:0; font-size:calc(1.8em * var(--scale)); }
  h1 { margin:20px 0 6px; font-size:2em; font-weight:bold; }
  h1 a { text-decoration:none; }
  #temperature { font-size:2.5em; color:var(--accent); }
  #meme { max-width:100%; max-height:calc(100vh - 520px); margin-top:10px; border-radius:10px; }
  .small { margin:8px 0; font-size:0.9em; color:var(--muted); }
  #countdownEvents { white-space:pre-line; }
  [data-c] { display:none; }
</style>
<style id="customCss"></style>
</head><body>
<h1><span id="title">Teploměr</span> <a href='/settings' id="titleIcon">🐥</a></h1>
<div id="customTop" data-c="customTop"></div>
<div id="stardate" data-c="stardate"></div>
<div id="clock" data-c="clock"></div>
<div id="internetTime" data-c="beats"></div>
<div id="lunchBeats" data-c="lunchBeats"></div>
<div id="obed" data-c="lunch"></div>
<div data-c="temp">Teplota: <span id="temperature">--</span> °C</div>
<div id="humidityRow" data-c="humidity">Vlhkost: <span id="humidity">--</span> %</div>
<div id="delta" class="small" data-c="delta">Δ poslední hodina: -- °C</div>
<img id="meme" src="" alt="" data-c="meme">
<div id="btc" class="small" data-c="btc">₿TC: <span id="btc_usd">--</span> USD <br> <span id="btc_czk">--</span> CZK</div>
<div id="citace" class="small" data-c="citace">„…načítám citaci…“</div>
<div id="countdownEvents" class="small" data-c="odpocty">🗓️ Načítám události…</div>
<div id="customBottom" data-c="customBottom"></div>

<script>
// ---- Konfigurace vzhledu: výchozí hodnoty, přepíše je /api/ui ----
let UI = {
  title: "IT teploměr", titleIcon: "🐥",
  show: { stardate:1, clock:1, beats:1, lunchBeats:1, lunch:1, temp:1, humidity:1, delta:1, meme:1, btc:1, citace:1, odpocty:1, customTop:0, customBottom:0 },
  lunchTime: "11:40", lunchLabel: "Oběd bude za", lunchWeekdays: 0,
  beatsLabel: "Internetový čas", countdownCount: 3,
  fontScale: 100, bg: "#1e1e1e", fg: "#f0f0f0", accent: "#00d1b2"
};
const $ = id => document.getElementById(id);
const on = k => !!(UI.show && UI.show[k]);
let LAST = {};  // poslední hodnoty pro vlastní komponenty (data-v="temperature" apod.)

function bindValues() {
  document.querySelectorAll("[data-v]").forEach(el => {
    const v = LAST[el.getAttribute("data-v")];
    if (v !== undefined) el.textContent = v;
  });
}

function injectHtml(target, html) {
  // vložit HTML a spustit případné <script> (vlastní komponenty, edituje jen admin)
  target.innerHTML = html || "";
  target.querySelectorAll("script").forEach(old => {
    const s = document.createElement("script");
    for (const a of old.attributes) s.setAttribute(a.name, a.value);
    s.textContent = old.textContent;
    old.replaceWith(s);
  });
}

function applyUi(data) {
  if (data && data.cfg) {
    const c = data.cfg;
    for (const k in c) if (k !== "show") UI[k] = c[k];
    if (c.show) for (const k in c.show) UI.show[k] = c.show[k];
  }
  const r = document.documentElement.style;
  r.setProperty("--bg", UI.bg); r.setProperty("--fg", UI.fg); r.setProperty("--accent", UI.accent);
  r.setProperty("--scale", (Number(UI.fontScale) || 100) / 100);
  $("title").textContent = UI.title;
  $("titleIcon").textContent = UI.titleIcon || "⚙️";
  document.querySelectorAll("[data-c]").forEach(el => {
    el.style.display = on(el.getAttribute("data-c")) ? (el.tagName === "IMG" ? "inline" : "block") : "none";
  });
  if (data) {
    $("customCss").textContent = data.css || "";
    if (on("customTop")) injectHtml($("customTop"), data.htop);
    if (on("customBottom")) injectHtml($("customBottom"), data.hbot);
  }
}

// ---- Čas, beaty, oběd (počítá prohlížeč; vypnuté se nepočítají) ----
function lunchParts() {
  const m = /^(\d{1,2}):(\d{2})$/.exec(UI.lunchTime || "11:40");
  return m ? [Number(m[1]), Number(m[2])] : [11, 40];
}
function toBeats(d) {
  const utc = d.getUTCHours() + d.getUTCMinutes() / 60 + d.getUTCSeconds() / 3600;
  return Math.floor(((utc + 1) * 1000) / 24) % 1000;
}
function nextLunchTarget(now) {
  const [h, m] = lunchParts();
  let t = new Date(now.getFullYear(), now.getMonth(), now.getDate(), h, m, 0, 0);
  if (now >= t) t = new Date(t.getTime() + 24 * 3600 * 1000);
  if (UI.lunchWeekdays) while (t.getDay() === 0 || t.getDay() === 6) t = new Date(t.getTime() + 24 * 3600 * 1000);
  return t;
}
function fmtHMS(ms) {
  if (ms <= 0) return "00:00:00";
  const s = Math.floor(ms / 1000);
  return [Math.floor(s / 3600), Math.floor((s % 3600) / 60), s % 60].map(x => String(x).padStart(2, "0")).join(":");
}
function fmtDHMS(ms) {
  if (ms <= 0) return "00:00:00";
  const s = Math.floor(ms / 1000), days = Math.floor(s / 86400);
  const hms = fmtHMS((s % 86400) * 1000);
  if (days > 0) return `${days} ${days === 1 ? "den" : (days <= 4 ? "dny" : "dní")} ${hms}`;
  return hms;
}
function tick() {
  const now = new Date();
  LAST.clock = now.toLocaleString("cs-CZ");
  if (on("clock")) $("clock").textContent = LAST.clock;
  if (on("stardate")) $("stardate").textContent = "Hvězdné datum: " + ((now.getFullYear() - 2000) * 1000 + now.getMonth() * 83 + now.getDate());
  if (on("beats")) $("internetTime").textContent = UI.beatsLabel + ": " + String(toBeats(now)).padStart(3, "0") + " beatů";
  if (on("lunchBeats") || on("lunch")) {
    const t = nextLunchTarget(now);
    if (on("lunchBeats")) $("lunchBeats").textContent = "Oběd je ve " + toBeats(t) + " beatech";
    if (on("lunch")) $("obed").textContent = UI.lunchLabel + ": " + fmtHMS(t - now);
  }
  if (on("odpocty")) renderCountdowns();
  bindValues();
}

// ---- Data z ESP ----
async function updateData() {
  try {
    const t = await fetch("/api/temp").then(r => r.json());
    const temp = (t.temperature !== undefined && t.temperature > -100) ? Number(t.temperature) : NaN;
    LAST.temperature = isNaN(temp) ? "--" : temp.toFixed(1);
    $("temperature").textContent = LAST.temperature;
    document.title = UI.title + " - " + LAST.temperature + "°C";
    const d = (t.delta1h !== undefined && t.delta1h !== null && !isNaN(t.delta1h)) ? Number(t.delta1h) : NaN;
    LAST.delta = isNaN(d) ? "--" : ((d > 0 ? "+" : "") + d.toFixed(1));
    if (on("delta")) $("delta").textContent = "Δ poslední hodina: " + LAST.delta + " °C";
    const hasHum = (t.humidity !== undefined);
    $("humidityRow").style.display = (hasHum && on("humidity")) ? "block" : "none";
    if (hasHum) {
      const h = (t.humidity === null) ? NaN : Number(t.humidity);
      LAST.humidity = isNaN(h) ? "--" : h.toFixed(0);
      $("humidity").textContent = LAST.humidity;
    }
    if (on("meme")) {
      const m = await fetch("/api/meme").then(r => r.json());
      if ($("meme").src !== m.meme) $("meme").src = m.meme;
    }
    bindValues();
  } catch (e) { document.title = UI.title + " - --°C"; console.error(e); }
}
async function updateBTC() {
  try {
    const p = await fetch("/api/btc").then(r => r.json());
    if (p && p.usd && p.czk) {
      $("btc_usd").textContent = Number(p.usd).toLocaleString("en-US", { maximumFractionDigits: 0 });
      $("btc_czk").textContent = Number(p.czk).toLocaleString("cs-CZ", { maximumFractionDigits: 0 });
    }
  } catch (e) { console.error(e); }
}
async function updateCitace() {
  try {
    const res = await fetch("/api/citace").then(r => r.json());
    if (res && res.quote) $("citace").textContent = "„" + res.quote + "“";
  } catch (e) { console.error(e); }
}

// ---- Odpočty: start (ISO), repeat:"yearly", easter:<posun dní od Velikonoční neděle> ----
let countdownList = [];
function easterSunday(y) {
  const a = y % 19, b = Math.floor(y / 100), c = y % 100, d = Math.floor(b / 4), e = b % 4;
  const f = Math.floor((b + 8) / 25), g = Math.floor((b - f + 1) / 3), h = (19 * a + b - d - g + 15) % 30;
  const i = Math.floor(c / 4), k = c % 4, l = (32 + 2 * e + 2 * i - h - k) % 7, m = Math.floor((a + 11 * h + 22 * l) / 451);
  const month = Math.floor((h + l - 7 * m + 114) / 31), day = ((h + l - 7 * m + 114) % 31) + 1;
  return new Date(y, month - 1, day);
}
function parseStartMs(item) {
  const keys = ["start", "start_utc", "startISO", "datetime", "time", "iso", "ts", "epoch"];
  let v; for (const k of keys) if (item[k] !== undefined) { v = item[k]; break; }
  if (v === undefined) return NaN;
  if (typeof v === "number") return v > 1e12 ? v : v * 1000;
  const d = new Date(v); if (!isNaN(d.getTime())) return d.getTime();
  const n = Number(v); return isNaN(n) ? NaN : (n > 1e12 ? n : n * 1000);
}
function nextOccurrenceMs(item, nowMs) {
  const now = new Date(nowMs);
  if (item.easter !== undefined) {
    for (let y = now.getFullYear(); y <= now.getFullYear() + 1; y++) {
      const e = easterSunday(y); e.setDate(e.getDate() + Number(item.easter));
      if (e.getTime() > nowMs) return e.getTime();
    }
    return NaN;
  }
  const s = parseStartMs(item);
  if (isNaN(s) || item.repeat !== "yearly" || s > nowMs) return s;
  const d = new Date(s);
  for (let y = now.getFullYear(); y <= now.getFullYear() + 1; y++) {
    const t = new Date(y, d.getMonth(), d.getDate(), d.getHours(), d.getMinutes(), 0, 0).getTime();
    if (t > nowMs) return t;
  }
  return NaN;
}
function renderCountdowns() {
  const el = $("countdownEvents");
  const now = Date.now();
  const up = countdownList.map(it => ({ it, s: nextOccurrenceMs(it, now) }))
    .filter(e => !isNaN(e.s) && e.s > now).sort((a, b) => a.s - b.s)
    .slice(0, Math.max(1, Number(UI.countdownCount) || 3));
  if (!up.length) { el.textContent = "🗓️ Žádná příští událost"; return; }
  el.textContent = up.map((e, i) => `${i === 0 ? "⏳" : "➡️"} ${e.it.title || "Událost"}: ${fmtDHMS(e.s - now)}`).join("\n");
}
async function loadCountdowns() {
  try {
    const data = await fetch("/api/odpocty?ts=" + Date.now()).then(r => r.json());
    countdownList = Array.isArray(data) ? data : (data && Array.isArray(data.events) ? data.events : []);
  } catch (e) { console.error("odpocty:", e); }
}

// ---- Start: nejdřív načíst vzhled, pak spustit jen zapnuté části ----
(async () => {
  try { applyUi(await fetch("/api/ui").then(r => r.json())); } catch (e) { applyUi(null); }
  tick(); setInterval(tick, 1000);
  updateData(); setInterval(updateData, 5000);
  if (on("btc")) { updateBTC(); setInterval(updateBTC, 3600000); }
  if (on("citace")) { updateCitace(); setInterval(updateCitace, 3600000); }
  if (on("odpocty")) { await loadCountdowns(); setInterval(loadCountdowns, 3600000); }
})();
</script></body></html>
)rawliteral";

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
  prefs.end();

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
void handleTemp() {
  StaticJsonDocument<384> doc;
  int analogRaw = useNTC ? analogRead(THERMISTOR_PIN) : -1;
  float tAvg = getAveragedTemperature();
  doc["temperature"] = isnan(tAvg) ? -999.0 : tAvg;
  doc["delta1h"] = getDelta1h();                                       // může být NaN
  doc["calibration"] = calibration;
  doc["rawTemperature"] = isnan(lastRawTemperature) ? -999.0 : lastRawTemperature;
  doc["calibratedTemperature"] = isnan(temperature) ? -999.0 : temperature;
  doc["sensorType"] = sensorTypeName();
  doc["analogRaw"] = analogRaw;
  if (sensorType == SENSOR_DHT11) {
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
  StaticJsonDocument<512> doc;
  doc["uptime"] = millis() / 1000;
  doc["version"] = FW_VERSION;
  doc["buildTarget"] = FW_BUILD_TARGET;
  doc["board"] = BOARD_NAME;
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
  StaticJsonDocument<200> doc;
  doc["meme"] = selectMemeURL();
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
  DynamicJsonDocument doc(2048);
  fillMainConfig(doc.to<JsonObject>(), true);
  String json;
  serializeJson(doc, json);
  server.send(200, "application/json", json);
}

void fillMainConfig(JsonObject doc, bool withPass) {
  doc["comfortMin"] = comfortMin;
  doc["comfortMax"] = comfortMax;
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

  for (int i = 0; i < HISTORY_SIZE; i++) history[i] = NAN;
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
#define UI_CFG_MAX 2000
#define UI_TEXT_MAX 3000
String uiCfgJson = "{}";
String uiCss = "";
String uiHtop = "";
String uiHbot = "";

void parseUiFlags() {
  DynamicJsonDocument d(3072);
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

  mbedtls_sha256_context sha;
  mbedtls_sha256_init(&sha);
  mbedtls_sha256_starts(&sha, 0);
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
      mbedtls_sha256_update(&sha, buf, r);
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
  mbedtls_sha256_finish(&sha, digest);
  mbedtls_sha256_free(&sha);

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

void startSetupAP() {
  if (apActive) return;
  String mac = WiFi.macAddress();
  mac.replace(":", "");
  String name = "Teplomer-Setup-" + mac.substring(mac.length() - 4);
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(name.c_str(), SETUP_AP_PASSWORD);
  apActive = true;
  apStartedAt = millis();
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
  WiFi.setHostname(DEVICE_HOSTNAME);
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
  if (!ok && !apActive && millis() - wifiLastOkAt > 120000UL) startSetupAP();
  // po připojení nechat nastavovací síť ještě 5 minut, pak vypnout
  if (ok && apActive && millis() - apStartedAt > 300000UL) {
    WiFi.softAPdisconnect(true);
    WiFi.mode(WIFI_STA);
    apActive = false;
  }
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

#if !BOARD_HAS_ETH
const char WIFI_CARD_HTML[] PROGMEM = R"rawliteral(
  <div class="card">
    <h2 class="title">Wi-Fi</h2>
    <div class="muted" id="wifiInfo">Načítám…</div>
    <form id="wifiForm">
      <div class="row"><label>Název sítě (SSID)</label><input type="text" name="ssid" maxlength="32" style="width:100%;max-width:320px;"></div>
      <div class="row"><label>Heslo</label><input type="password" name="pass" maxlength="64" style="width:100%;max-width:320px;"></div>
      <div class="ota-actions"><button type="submit">💾 Uložit a restartovat</button></div>
      <div class="muted">Údaje se ukládají jen v zařízení (ne do firmware ani zálohy). Když se teploměr nepřipojí, vytvoří síť „Teplomer-Setup-xxxx“ (heslo <code>teplomer</code>) a nastavení je pak na http://192.168.4.1/settings.</div>
    </form>
  </div>
<script>
fetch("/api/status").then(r => r.json()).then(s => {
  document.getElementById("wifiInfo").textContent = "Připojeno k: " + (s.ssid || "—") + (s.rssi ? " (" + s.rssi + " dBm)" : "") + (s.setupAP ? " · běží nastavovací síť" : "");
}).catch(() => {});
document.getElementById("wifiForm").addEventListener("submit", e => {
  e.preventDefault();
  const f = e.target;
  if (!confirm("Uložit Wi-Fi a restartovat? Při špatném hesle se teploměr přepne do nastavovací sítě.")) return;
  fetch("/api/wifi", { method:"POST", headers:{ "Content-Type":"application/json" }, body: JSON.stringify({ ssid: f.ssid.value, pass: f.pass.value }) })
    .then(r => r.json()).then(j => alert(j.message || j.error || "OK")).catch(() => {});
});
</script>
)rawliteral";
#endif

#if BOARD_HAS_ETH
// Volá se z jiného vlákna (síťová úloha) – jen nastavujeme příznak a logujeme.
void onNetEvent(arduino_event_id_t event) {
  switch (event) {
    case ARDUINO_EVENT_ETH_START:
      ETH.setHostname(DEVICE_HOSTNAME);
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
  Serial.println(DEVICE_HOSTNAME);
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
  for (int i = 0; i < HISTORY_SIZE; i++) history[i] = NAN;
  historyCount = 0;

  server.on("/", []() {
    server.send_P(200, "text/html", index_html);
  });
  server.on("/api/temp", handleTemp);
  server.on("/api/history", handleHistory);
  server.on("/api/status", handleStatus);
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
    String html = R"rawliteral(
<!DOCTYPE html><html><head><meta charset='UTF-8'><title>Nastavení</title>
<style>
  body { background:#161616; color:#fff; font-family:Segoe UI,Arial,sans-serif; margin:0; padding:16px; }
  .wrap { max-width:760px; margin:0 auto; }
  .card { background:#222; border:1px solid #343434; border-radius:12px; padding:14px; margin:12px 0; }
  .title { font-size:1.3em; margin:0 0 8px; color:#ffd700; }
  .version { font-size:0.95em; color:#cfcfcf; margin-bottom:8px; }
  .row { display:block; margin:8px 0; }
  label { display:block; margin-bottom:4px; color:#ddd; }
  input, select, button { font-size:1em; padding:8px; margin:4px 0; border-radius:8px; border:1px solid #444; background:#111; color:#fff; }
  input[type=number], select { width:100%; max-width:320px; }
  button { cursor:pointer; background:#2c3e50; }
  button:hover { background:#34506a; }
  .danger { background:#5a2a2a; }
  .ota-actions { display:flex; gap:8px; flex-wrap:wrap; align-items:center; }
  .progress-wrap { margin-top:8px; }
  progress { width:100%; height:18px; }
  #otaLog { background:#0f0f0f; color:#b9f7b9; border:1px solid #333; border-radius:8px; padding:8px; min-height:80px; white-space:pre-wrap; overflow-wrap:anywhere; }
  .muted { color:#aaa; font-size:0.9em; }
  .toast { position:fixed; right:16px; top:16px; background:#1f6f3d; color:#fff; border:1px solid #2f9d58; border-radius:10px; padding:10px 14px; opacity:0; transform:translateY(-8px); transition:all .25s ease; z-index:9999; pointer-events:none; }
  .toast.show { opacity:1; transform:translateY(0); }
  textarea { width:100%; max-width:720px; font-family:Consolas,monospace; font-size:0.9em; padding:8px; border-radius:8px; border:1px solid #444; background:#111; color:#fff; box-sizing:border-box; }
  .checks label { display:inline-block; margin:4px 14px 4px 0; color:#ddd; }
  .colors input[type=color] { width:64px; height:40px; padding:2px; }
  input[type=checkbox] { width:auto; }
</style></head><body>
<div class="wrap">
  <h1 class="title"><a href='/' style='text-decoration:none;color:#ffd700;'>🐥</a> Nastavení</h1>
  <div class="version">Aktuální verze: <strong id="fwVersion">1.2.0</strong></div>

  <div class="card">
    <h2 class="title">Konfigurace měření</h2>
    <form id="settingsForm">
      <div class="row">
        <label>Komfort Min</label>
        <input type="number" step="0.1" name="comfortMin">
        <div class="muted">Dolní hranice komfortu pro vyhodnocení stavu teploty.</div>
      </div>
      <div class="row">
        <label>Komfort Max</label>
        <input type="number" step="0.1" name="comfortMax">
        <div class="muted">Horní hranice komfortu pro vyhodnocení stavu teploty.</div>
      </div>
      <div class="row">
        <label>Kalibrace</label>
        <input type="number" step="0.1" name="calibration">
        <div class="muted">Kalibrace je offset v °C: <strong>výsledná teplota = surová teplota + kalibrace</strong>.</div>
        <div class="muted" id="calibrationLive">Aktuálně: surová -- °C + kalibrace -- °C = -- °C</div>
      </div>
      <div class="row">
        <label>Typ čidla (doporučeno analog/NTC)</label>
        <select name="sensorType">
          <option value="ds18b20">DS18B20</option>
          <option value="ntc">NTC (analog)</option>
          <option value="dht11">DHT11 (teplota + vlhkost)</option>
        </select>
        <div class="muted">Vyber typ fyzicky připojeného čidla. Při špatné volbě budou hodnoty nesmyslné.</div>
      </div>
      <div id="ntcConfig" class="row">
        <label>NTC zapojení děliče</label>
        <select name="ntcWiring">
          <option value="pullup">Pull-up (Rfix na VCC, NTC na GND)</option>
          <option value="pulldown">Pull-down (NTC na VCC, Rfix na GND)</option>
        </select>
        <div class="muted">Musí odpovídat skutečnému zapojení, jinak teplota vyjde chybně.</div>
      </div>
      <div id="ntcSeriesRow" class="row">
        <label>NTC pevný rezistor (ohm)</label>
        <input type="number" min="1" step="1" name="ntcSeriesResistor">
        <div class="muted">Hodnota pevného rezistoru v děliči (typicky 10000).</div>
      </div>
      <div id="ntcNominalRRow" class="row">
        <label>NTC nominální odpor při T0 (ohm)</label>
        <input type="number" min="1" step="1" name="ntcNominalResistance">
        <div class="muted">Typicky 10000 ohm při 25 °C.</div>
      </div>
      <div id="ntcNominalTRow" class="row">
        <label>NTC nominální teplota T0 (°C)</label>
        <input type="number" step="0.1" name="ntcNominalTemperature">
        <div class="muted">Referenční teplota pro nominální odpor, běžně 25 °C.</div>
      </div>
      <div id="ntcBRow" class="row">
        <label>NTC B koeficient</label>
        <input type="number" min="1000" max="10000" step="1" name="ntcBCoefficient">
        <div class="muted">Beta parametr z datasheetu NTC (často 3950).</div>
      </div>
      <div id="ntcVRefRow" class="row">
        <label>ADC referenční napětí (V)</label>
        <input type="number" min="0.1" max="5" step="0.01" name="ntcVRef">
        <div class="muted">Typicky 3.30 V (podle napájení a kalibrace ADC).</div>
      </div>
      <div id="ntcAdcMaxRow" class="row">
        <label>ADC maximum</label>
        <input type="number" min="255" max="65535" step="1" name="ntcAdcMax">
        <div class="muted">Pro 12bit ADC je standardně 4095.</div>
      </div>
      <div class="row">
        <label>Výpočet teploty pro GUI/API</label>
        <select name="tempAvgMode">
          <option value="1s">Poslední 1 vteřina</option>
          <option value="1m">Průměr 1 minuta</option>
          <option value="5m">Průměr 5 minut</option>
          <option value="15m">Průměr 15 minut</option>
          <option value="1h">Průměr 1 hodina</option>
          <option value="custom">Vlastní</option>
        </select>
        <div class="muted">Volí, jaká hodnota teploty se zobrazuje v GUI a posílá do API/Zabbixu.</div>
      </div>
      <div class="row" id="customIntervalRow">
        <label>Vlastní interval (sekundy)</label>
        <input type="number" min="1" max="86400" step="1" name="tempAvgCustomSec">
        <div class="muted">Použije se pouze při volbě „Vlastní“.</div>
      </div>
      <div class="row">
        <label>URL obrázků (GITHUB_BASE_URL)</label>
        <input type="text" name="memeBaseURL" style="width:100%;max-width:720px;">
        <div class="muted">Base URL pro obrázky stavů (zima/horko/ok/error).</div>
      </div>
      <div class="row">
        <label>URL citací (CITACE_URL)</label>
        <input type="text" name="citaceURL" style="width:100%;max-width:720px;">
        <div class="muted">Textový soubor s citacemi, jedna citace na řádek.</div>
      </div>
      <div class="row">
        <label>URL odpočtů (ODP_URL)</label>
        <input type="text" name="odpoctyURL" style="width:100%;max-width:720px;">
        <div class="muted">JSON se seznamem odpočtů/událostí pro hlavní obrazovku.</div>
      </div>
      <div class="row">
        <label>Admin uživatel (Basic Auth)</label>
        <input type="text" name="adminUser" style="width:100%;max-width:320px;">
        <div class="muted">Přihlašovací jméno pro změnu nastavení a OTA.</div>
      </div>
      <div class="row">
        <label>Admin heslo (Basic Auth)</label>
        <input type="text" name="adminPass" style="width:100%;max-width:320px;">
        <div class="muted">Heslo pro změnu nastavení a OTA.</div>
      </div>
      <div class="ota-actions">
        <button type="submit">💾 Uložit změny</button>
        <button type="button" class="danger" onclick="clearHistory()">🗑️ Smazat historii</button>
      </div>
    </form>
  </div>

  <div class="card">
    <h2 class="title">OTA aktualizace</h2>
    <form id="otaForm" enctype="multipart/form-data">
      <div class="row">
        <label>Firmware soubor (.bin)</label>
        <input id="otaFile" type="file" name="update" accept=".bin" required>
        <div class="muted">Nahrávej pouze firmware z této aplikace pro stejnou desku (ESP32-C3 / ESP32-P4). Binárku pro jiný čip zařízení odmítne.</div>
      </div>
      <div class="ota-actions">
        <button id="otaBtn" type="submit">⬆️ Nahrát firmware</button>
      </div>
      <div class="progress-wrap">
        <progress id="otaProgress" value="0" max="100"></progress>
        <div class="muted" id="otaProgressText">Připraveno</div>
      </div>
    </form>
    <h3 class="title" style="font-size:1.05em;">OTA log</h3>
    <pre id="otaLog">Čekám na soubor...</pre>
  </div>
</div>
  <div class="card">
    <h2 class="title">Vzhled stránky</h2>
    <form id="uiForm">
      <div class="row"><label>Název teploměru</label><input type="text" name="title" maxlength="60" style="width:100%;max-width:420px;"></div>
      <div class="row"><label>Ikona za názvem (odkaz do nastavení)</label><input type="text" name="titleIcon" maxlength="8" style="max-width:120px;"></div>
      <div class="row">
        <label>Co zobrazovat</label>
        <div id="uiShow" class="checks"></div>
        <div class="muted">Hodiny, hvězdné datum, beaty a oběd počítá prohlížeč – vypnutím se jen nezobrazí. BTC, citace a odpočty stahuje teploměr z internetu; po vypnutí je přestane stahovat (šetří výkon).</div>
      </div>
      <div class="row"><label>Čas oběda</label><input type="time" name="lunchTime" style="max-width:160px;"></div>
      <div class="row"><label>Text odpočtu oběda</label><input type="text" name="lunchLabel" maxlength="60" style="width:100%;max-width:420px;"></div>
      <div class="row"><label><input type="checkbox" name="lunchWeekdays"> Oběd jen v pracovní dny (přes víkend odpočítávat do pondělí)</label></div>
      <div class="row"><label>Popisek internetového času</label><input type="text" name="beatsLabel" maxlength="60" style="width:100%;max-width:420px;"></div>
      <div class="row"><label>Počet zobrazených odpočtů</label><input type="number" name="countdownCount" min="1" max="10" step="1"></div>
      <div class="row"><label>Velikost písma (%)</label><input type="number" name="fontScale" min="50" max="200" step="5"></div>
      <div class="row colors">
        <label>Barvy: pozadí / text / zvýraznění</label>
        <input type="color" name="bg"> <input type="color" name="fg"> <input type="color" name="accent">
      </div>
      <div class="row">
        <label>Vlastní CSS</label>
        <textarea name="css" rows="4" maxlength="3000" placeholder="#temperature { font-size: 3em; }"></textarea>
      </div>
      <div class="row">
        <label>Vlastní komponenta nahoře (HTML)</label>
        <textarea name="htop" rows="4" maxlength="3000" placeholder="&lt;div&gt;Ahoj kancelář!&lt;/div&gt;"></textarea>
      </div>
      <div class="row">
        <label>Vlastní komponenta dole (HTML)</label>
        <textarea name="hbot" rows="4" maxlength="3000"></textarea>
        <div class="muted">Zobrazí se, když je zaškrtnutá „Vlastní komponenta“. Živé hodnoty: <code>&lt;span data-v="temperature"&gt;&lt;/span&gt;</code>
          (dále <code>humidity</code>, <code>delta</code>, <code>clock</code>). Funguje i &lt;script&gt; – edituje jen admin. Max 3000 znaků na pole.</div>
      </div>
      <div class="ota-actions">
        <button type="submit">💾 Uložit vzhled</button>
        <button type="button" onclick="window.open('/', '_blank')">👁️ Otevřít hlavní stránku</button>
        <button type="button" class="danger" onclick="uiReset()">↩️ Výchozí vzhled</button>
      </div>
    </form>
  </div>

  <div class="card">
    <h2 class="title">Aktualizace firmware</h2>
    <div id="updInfo" class="muted">Načítám…</div>
    <form id="updForm">
      <div class="row"><label><input type="checkbox" name="autoCheck"> Automaticky hledat aktualizace</label></div>
      <div class="row"><label>Hledat každých (hodin)</label><input type="number" name="intervalH" min="1" max="720" step="1"></div>
      <div class="row"><label><input type="checkbox" name="autoInstall"> Automaticky instalovat</label></div>
      <div class="row">
        <label>Instalovat v hodinu (místní čas)</label>
        <select name="hour" id="updHour"></select>
        <div class="muted">Nastavení teploměru (vzhled, kalibrace, Wi-Fi, URL…) se aktualizací nemění – je uložené mimo firmware.</div>
      </div>
      <div class="row"><label>Adresa manifestu</label><input type="text" name="manifestURL" style="width:100%;max-width:720px;"></div>
      <div class="ota-actions">
        <button type="submit">💾 Uložit</button>
        <button type="button" onclick="updAction('check')">🔍 Zkontrolovat teď</button>
        <button type="button" id="updInstallBtn" onclick="updAction('install')" disabled>⬇️ Nainstalovat</button>
      </div>
    </form>
  </div>

  <div class="card">
    <h2 class="title">Záloha nastavení</h2>
    <div class="ota-actions">
      <button type="button" onclick="location.href='/api/config/export'">⬇️ Stáhnout zálohu (.json)</button>
      <input type="file" id="importFile" accept=".json,application/json">
      <button type="button" onclick="importConfig()">⬆️ Obnovit ze zálohy</button>
    </div>
    <div class="muted">Záloha obsahuje vše kromě hesel (admin, Wi-Fi). Hodí se před pokusy s vlastním HTML.</div>
  </div>
%%WIFI_CARD%%
<script>
const UI_DEFAULTS = {
  title: "IT teploměr", titleIcon: "🐥",
  show: { stardate:1, clock:1, beats:1, lunchBeats:1, lunch:1, temp:1, humidity:1, delta:1, meme:1, btc:1, citace:1, odpocty:1, customTop:0, customBottom:0 },
  lunchTime: "11:40", lunchLabel: "Oběd bude za", lunchWeekdays: 0,
  beatsLabel: "Internetový čas", countdownCount: 3, fontScale: 100, bg: "#1e1e1e", fg: "#f0f0f0", accent: "#00d1b2"
};
const UI_LABELS = { stardate:"Hvězdné datum", clock:"Hodiny a datum", beats:"Internetový čas (beaty)", lunchBeats:"Oběd v beatech",
  lunch:"Odpočet do oběda", temp:"Teplota", humidity:"Vlhkost (jen DHT11)", delta:"Změna za hodinu", meme:"Obrázek podle teploty",
  btc:"Cena BTC", citace:"Citace", odpocty:"Odpočty událostí", customTop:"Vlastní komponenta nahoře", customBottom:"Vlastní komponenta dole" };
const uiForm = document.getElementById("uiForm");
(function(){
  const box = document.getElementById("uiShow");
  for (const k in UI_LABELS) {
    const l = document.createElement("label");
    l.innerHTML = '<input type="checkbox" data-show="' + k + '"> ' + UI_LABELS[k];
    box.appendChild(l);
  }
  const hs = document.getElementById("updHour");
  hs.add(new Option("kdykoli", "-1"));
  for (let h = 0; h < 24; h++) hs.add(new Option(h + ":00", String(h)));
})();
function uiFill(data){
  const c = Object.assign({}, UI_DEFAULTS, (data && data.cfg) || {});
  c.show = Object.assign({}, UI_DEFAULTS.show, (data && data.cfg && data.cfg.show) || {});
  for (const k of ["title","titleIcon","lunchTime","lunchLabel","beatsLabel","countdownCount","fontScale","bg","fg","accent"]) uiForm[k].value = c[k];
  uiForm.lunchWeekdays.checked = !!Number(c.lunchWeekdays);
  document.querySelectorAll("[data-show]").forEach(cb => cb.checked = !!Number(c.show[cb.dataset.show]));
  uiForm.css.value = (data && data.css) || ""; uiForm.htop.value = (data && data.htop) || ""; uiForm.hbot.value = (data && data.hbot) || "";
}
function uiLoad(){ fetch("/api/ui").then(r => r.json()).then(uiFill).catch(() => uiFill(null)); }
function uiSave(body){
  return fetch("/api/ui", { method:"POST", headers:{ "Content-Type":"application/json" }, body: JSON.stringify(body) })
    .then(r => r.json().then(j => { if (!r.ok) throw new Error(j.error || r.status); return j; }));
}
uiForm.addEventListener("submit", e => {
  e.preventDefault();
  const cfg = { show:{} };
  for (const k of ["title","titleIcon","lunchTime","lunchLabel","beatsLabel","bg","fg","accent"]) cfg[k] = uiForm[k].value;
  cfg.countdownCount = Number(uiForm.countdownCount.value) || 3;
  cfg.fontScale = Number(uiForm.fontScale.value) || 100;
  cfg.lunchWeekdays = uiForm.lunchWeekdays.checked ? 1 : 0;
  document.querySelectorAll("[data-show]").forEach(cb => cfg.show[cb.dataset.show] = cb.checked ? 1 : 0);
  uiSave({ cfg, css: uiForm.css.value, htop: uiForm.htop.value, hbot: uiForm.hbot.value })
    .then(() => showToast("Vzhled uložen")).catch(err => alert("Chyba: " + err.message));
});
function uiReset(){
  if (!confirm("Vrátit vzhled na výchozí (včetně smazání vlastního HTML/CSS)?")) return;
  uiSave({ cfg:{}, css:"", htop:"", hbot:"" }).then(() => { uiLoad(); showToast("Vzhled obnoven"); }).catch(err => alert("Chyba: " + err.message));
}
uiLoad();

// --- aktualizace ---
const updForm = document.getElementById("updForm");
let updPoll = null, updFilled = false;
const UPD_STATES = { idle:"zatím nekontrolováno", checking:"hledám…", uptodate:"máš nejnovější verzi", available:"je dostupná nová verze",
  installing:"instaluji…", restarting:"restartuji…", error:"chyba" };
function updRender(s){
  let t = "Verze: <b>" + s.current + "</b> (deska " + s.board + ") · stav: <b>" + (UPD_STATES[s.state] || s.state) + "</b>";
  if (s.latest) t += " · nejnovější: <b>" + s.latest + "</b>";
  if (s.state === "installing") t += " · " + s.progress + " %";
  if (s.error) t += "<br>⚠️ " + s.error;
  if (s.notes) t += "<br>📝 " + s.notes;
  if (s.lastCheckAgoSec >= 0) t += "<br>Naposledy kontrolováno před " + Math.round(s.lastCheckAgoSec / 60) + " min";
  if (s.deviceTime) t += " · čas zařízení " + s.deviceTime;
  document.getElementById("updInfo").innerHTML = t;
  document.getElementById("updInstallBtn").disabled = s.state !== "available";
  if (!updFilled && s.config) {
    updFilled = true;
    updForm.autoCheck.checked = s.config.autoCheck; updForm.autoInstall.checked = s.config.autoInstall;
    updForm.intervalH.value = s.config.intervalH; updForm.hour.value = String(s.config.hour); updForm.manifestURL.value = s.config.manifestURL;
  }
  const busy = (s.state === "checking" || s.state === "installing");
  if (busy && !updPoll) updPoll = setInterval(updLoad, 2000);
  if (!busy && updPoll && s.state !== "restarting") { clearInterval(updPoll); updPoll = null; }
}
function updLoad(){
  fetch("/api/update?ts=" + Date.now()).then(r => r.json()).then(updRender).catch(() => {
    if (updPoll) { clearInterval(updPoll); updPoll = null; document.getElementById("updInfo").textContent = "Zařízení se restartuje…"; waitForDeviceAndReload(); }
  });
}
function updAction(a){
  if (a === "install" && !confirm("Nainstalovat novou verzi? Zařízení se restartuje, nastavení zůstane.")) return;
  fetch("/api/update/" + a, { method:"POST" }).then(() => { setTimeout(updLoad, 300); if (!updPoll) updPoll = setInterval(updLoad, 2000); });
}
updForm.addEventListener("submit", e => {
  e.preventDefault();
  const body = { autoCheck: updForm.autoCheck.checked, autoInstall: updForm.autoInstall.checked,
    intervalH: Number(updForm.intervalH.value) || 24, hour: Number(updForm.hour.value), manifestURL: updForm.manifestURL.value.trim() };
  fetch("/api/update/config", { method:"POST", headers:{ "Content-Type":"application/json" }, body: JSON.stringify(body) })
    .then(r => { if (!r.ok) throw new Error(r.status); showToast("Uloženo"); }).catch(err => alert("Chyba: " + err.message));
});
updLoad();

// --- záloha ---
function importConfig(){
  const f = document.getElementById("importFile").files[0];
  if (!f) { alert("Vyber soubor se zálohou."); return; }
  f.text().then(txt => fetch("/api/config/import", { method:"POST", headers:{ "Content-Type":"application/json" }, body: txt }))
    .then(r => r.json().then(j => { if (!r.ok) throw new Error(j.error || r.status); }))
    .then(() => { alert("Nastavení obnoveno."); location.reload(); })
    .catch(err => alert("Obnova selhala: " + err.message));
}
</script>
<div id="toast" class="toast">Update úspěšný</div>
<script>
function setVisible(selector, visible){
  const el = document.querySelector(selector);
  if (!el) return;
  el.style.display = visible ? "block" : "none";
}

function refreshConditionalRows(){
  const sensorSel = document.querySelector('select[name="sensorType"]');
  const avgSel = document.querySelector('select[name="tempAvgMode"]');
  const isNTC = sensorSel && sensorSel.value === "ntc";
  setVisible("#ntcConfig", isNTC);
  setVisible("#ntcSeriesRow", isNTC);
  setVisible("#ntcNominalRRow", isNTC);
  setVisible("#ntcNominalTRow", isNTC);
  setVisible("#ntcBRow", isNTC);
  setVisible("#ntcVRefRow", isNTC);
  setVisible("#ntcAdcMaxRow", isNTC);

  const isCustomAvg = avgSel && avgSel.value === "custom";
  setVisible("#customIntervalRow", isCustomAvg);
}

fetch('/api/config').then(r => r.json()).then(cfg => {
  for (let k in cfg) if (document.forms[0][k]) document.forms[0][k].value = cfg[k];
  refreshConditionalRows();
}).catch(() => {
  refreshConditionalRows();
});
fetch('/api/status').then(r => r.json()).then(s => {
  if (s && s.version) document.getElementById('fwVersion').textContent = s.version;
}).catch(() => {});

const sensorSelect = document.querySelector('select[name="sensorType"]');
if (sensorSelect) sensorSelect.addEventListener("change", refreshConditionalRows);
const avgModeSelect = document.querySelector('select[name="tempAvgMode"]');
if (avgModeSelect) avgModeSelect.addEventListener("change", refreshConditionalRows);

document.getElementById("settingsForm").addEventListener("submit", function(e){
  e.preventDefault();
  let data = {}; const form = e.target;
  for (let i=0; i<form.elements.length; i++) {
    let el = form.elements[i];
    if (!el.name) continue;
    if (el.tagName === "SELECT") {
      data[el.name] = el.value;
      continue;
    }
    if (el.type === "number") {
      const raw = (el.value || "").trim();
      if (!raw) continue;
      const n = Number(raw);
      if (Number.isFinite(n)) data[el.name] = n;
      continue;
    }
    const raw = (el.value || "").trim();
    if (raw) data[el.name] = raw;
  }
  fetch("/api/config", {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify(data)
  }).then(() => alert("Uloženo!"));
});

function clearHistory(){
  fetch("/api/clearhistory", { method:"POST" })
    .then(r => r.json())
    .then(() => alert("Historie smazána."))
    .catch(() => alert("Chyba při mazání historie."));
}

const otaForm = document.getElementById("otaForm");
const otaProgress = document.getElementById("otaProgress");
const otaProgressText = document.getElementById("otaProgressText");
const otaLog = document.getElementById("otaLog");
const otaBtn = document.getElementById("otaBtn");
const toast = document.getElementById("toast");
let lastRawTempForHelp = NaN;
let rawSamples5s = [];

function logOTA(msg){
  otaLog.textContent += "\n" + msg;
  otaLog.scrollTop = otaLog.scrollHeight;
}

function showToast(msg){
  toast.textContent = msg;
  toast.classList.add("show");
  setTimeout(() => toast.classList.remove("show"), 3500);
}

if (localStorage.getItem("ota_update_success") === "1") {
  localStorage.removeItem("ota_update_success");
  showToast("Update úspěšný");
}

function renderCalibrationHelp(){
  const live = document.getElementById("calibrationLive");
  const calibInput = document.querySelector('input[name="calibration"]');
  if (!live || !calibInput) return;
  const cal = Number(calibInput.value);
  if (!Number.isFinite(lastRawTempForHelp) || !Number.isFinite(cal)) {
    live.textContent = "Aktuálně (raw průměr 5 s): surová -- °C + kalibrace -- °C = -- °C";
    return;
  }
  const out = lastRawTempForHelp + cal;
  live.textContent = "Aktuálně (raw průměr 5 s): surová " + lastRawTempForHelp.toFixed(1) + " °C + kalibrace " + cal.toFixed(1) + " °C = " + out.toFixed(1) + " °C";
}

document.querySelector('input[name="calibration"]').addEventListener("input", renderCalibrationHelp);

function pushRawSample(v){
  const now = Date.now();
  rawSamples5s.push({ ts: now, value: v });
  rawSamples5s = rawSamples5s.filter(s => (now - s.ts) <= 5000);
}

function calcRaw5sAvg(){
  if (!rawSamples5s.length) return NaN;
  let sum = 0;
  let cnt = 0;
  for (const s of rawSamples5s) {
    if (Number.isFinite(s.value)) {
      sum += s.value;
      cnt++;
    }
  }
  if (!cnt) return NaN;
  return sum / cnt;
}

function sampleRawForCalibration(){
  fetch('/api/temp?ts=' + Date.now(), { cache: "no-store" })
    .then(r => r.json())
    .then(t => {
      const raw = Number(t.rawTemperature);
      if (Number.isFinite(raw) && raw > -100 && raw < 150) {
        pushRawSample(raw);
      }
    })
    .catch(() => {});
}

function refreshCalibrationLiveFrom5sAvg(){
  const avgRaw = calcRaw5sAvg();
  if (Number.isFinite(avgRaw)) lastRawTempForHelp = avgRaw;
  renderCalibrationHelp();
}

function waitForDeviceAndReload(){
  const maxAttempts = 60; // ~60 s
  let attempts = 0;
  const timer = setInterval(() => {
    attempts++;
    fetch("/api/status?ts=" + Date.now(), { cache: "no-store" })
      .then(r => {
        if (!r.ok) throw new Error("not-ready");
        return r.json();
      })
      .then(() => {
        clearInterval(timer);
        localStorage.setItem("ota_update_success", "1");
        location.reload();
      })
      .catch(() => {
        otaProgressText.textContent = "Čekám na zařízení po restartu... (" + attempts + "s)";
        if (attempts >= maxAttempts) {
          clearInterval(timer);
          otaBtn.disabled = false;
          otaProgressText.textContent = "Zařízení se neozvalo, obnov stránku ručně.";
          logOTA("Timeout při čekání na reboot.");
        }
      });
  }, 1000);
}

function startRebootCountdown(seconds){
  let left = seconds;
  otaBtn.disabled = true;
  otaProgress.value = 100;
  otaProgressText.textContent = "Restart zařízení za " + left + " s";
  const t = setInterval(() => {
    left--;
    if (left > 0) {
      otaProgressText.textContent = "Restart zařízení za " + left + " s";
      return;
    }
    clearInterval(t);
    otaProgressText.textContent = "Kontroluji dostupnost zařízení...";
    waitForDeviceAndReload();
  }, 1000);
}

otaForm.addEventListener("submit", function(e){
  e.preventDefault();
  const fileInput = document.getElementById("otaFile");
  if (!fileInput.files || !fileInput.files[0]) {
    alert("Vyber .bin soubor.");
    return;
  }
  const file = fileInput.files[0];
  otaProgress.value = 0;
  otaProgressText.textContent = "Start uploadu...";
  otaLog.textContent = "Vybraný soubor: " + file.name + " (" + file.size + " B)";
  otaBtn.disabled = true;

  const formData = new FormData();
  formData.append("update", file);

  const xhr = new XMLHttpRequest();
  xhr.open("POST", "/update", true);

  xhr.upload.onprogress = function(ev){
    if (ev.lengthComputable) {
      const pct = Math.round((ev.loaded / ev.total) * 100);
      otaProgress.value = pct;
      otaProgressText.textContent = "Nahrávání: " + pct + "%";
    }
  };

  xhr.onload = function(){
    otaBtn.disabled = false;
    let resp = {};
    try { resp = JSON.parse(xhr.responseText || "{}"); } catch(_e){}
    if (xhr.status >= 200 && xhr.status < 300 && resp.ok) {
      otaProgress.value = 100;
      otaProgressText.textContent = "Hotovo, zařízení se restartuje";
      logOTA("OTA OK: " + (resp.message || "restart"));
      startRebootCountdown(10);
    } else {
      otaProgressText.textContent = "OTA selhalo";
      logOTA("OTA FAIL: " + (resp.error || resp.message || "neznámá chyba"));
      if (resp.error_code !== undefined) logOTA("Kód chyby: " + resp.error_code);
      if (resp.upload_started !== undefined) logOTA("Upload started: " + resp.upload_started);
      if (resp.upload_ended !== undefined) logOTA("Upload ended: " + resp.upload_ended);
      if (resp.bytes_written !== undefined) logOTA("Bytes written: " + resp.bytes_written);
      if (resp.bytes_expected !== undefined) logOTA("Bytes expected: " + resp.bytes_expected);
      if (resp.first_byte !== undefined) logOTA("First byte: " + resp.first_byte);
      if (resp.running_partition) logOTA("Running partition: " + resp.running_partition);
      if (resp.target_partition) logOTA("Target partition: " + resp.target_partition);
    }
  };

  xhr.onerror = function(){
    otaBtn.disabled = false;
    otaProgressText.textContent = "Chyba spojení";
    logOTA("Síťová chyba během uploadu.");
  };

  xhr.send(formData);
});

// Nápověda kalibrace: sběr raw každou 1 s, přepočet labelu každých 5 s (průměr za posledních 5 s)
sampleRawForCalibration();
setInterval(sampleRawForCalibration, 1000);
refreshCalibrationLiveFrom5sAvg();
setInterval(refreshCalibrationLiveFrom5sAvg, 5000);
</script>
</body></html>
)rawliteral";
#if BOARD_HAS_ETH
    html.replace("%%WIFI_CARD%%", "");
#else
    html.replace("%%WIFI_CARD%%", FPSTR(WIFI_CARD_HTML));
#endif
    server.send(200, "text/html", html);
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

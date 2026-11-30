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
#if BOARD_HAS_ETH
#include <ETH.h>
#include <NetworkClientSecure.h>
typedef NetworkClientSecure SecureClient;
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
#endif
#include <Update.h>
#include <math.h>
#include <esp_ota_ops.h>
#include <esp_err.h>
#include <Preferences.h>

#define FW_VERSION "1.1.0"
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
#ifndef DEFAULT_CITACE_URL
#define DEFAULT_CITACE_URL GITHUB_RAW_BASE "citace.txt"
#endif
#ifndef DEFAULT_ODP_URL
#define DEFAULT_ODP_URL GITHUB_RAW_BASE "odpocty.json"
#endif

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
<meta charset="UTF-8"><title>IT teploměr - --°C</title>
<link rel="icon" href="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 64 64'%3E%3Ctext y='50' font-size='50'%3E%F0%9F%90%A5%3C/text%3E%3C/svg%3E">
<style>
  body {
    background-color: #1e1e1e;
    color: #f0f0f0;
    font-family: Arial, sans-serif;
    text-align: center;
    margin: 0; padding: 0;
    font-size: 1.8em;
  }
  h1 { margin-top: 20px; font-size: 2.5em; }
  #temperature { font-size: 2.5em; color: #00d1b2; }
  #meme {
    max-width: 100%;
    max-height: calc(100vh - 520px);
    margin-top: 10px; border-radius: 10px;
  }
  #graph {
    width: calc(100% - 20px);
    height: auto; background: #2a2a2a;
    margin: 20px auto; display: block;
  }
  #btc, #citace { margin: 8px 0; font-size: 0.9em; color:#ddd; }
  #countdownEvents { white-space: pre-line; }
</style>
</head><body>
<h1 style="font-size:2em; font-weight:bold;">IT teploměr <a href='/settings' style='text-decoration:none;'>🐥</a></h1>
<div id="stardate"></div>
<div id="clock"></div>
<div id="internetTime"></div>
<div id="lunchBeats"></div>
<div id="obed"></div>
<div>Teplota: <span id="temperature">--</span> °C</div>
<div id="humidityRow" style="display:none;">Vlhkost: <span id="humidity">--</span> %</div>
<div id="delta" style="font-size:0.9em;color:#ddd;">Δ poslední hodina: -- °C</div>
<!--<canvas id="graph" width="800" height="300"></canvas>-->

<img id="meme" src="" alt="Meme obrázek">

<div id="btc">₿TC: <span id="btc_usd">--</span> USD <br> <span id="btc_czk">--</span> CZK</div>
<div id="citace">„…načítám citaci…“</div>

<div id="countdownEvents" style="margin: 8px 0; font-size: 0.9em; color:#ddd;">
  🗓️ Načítám události…
</div>


<script>
function updateClock() {
  const now = new Date();
  document.getElementById("clock").innerText = now.toLocaleString("cs-CZ");
  const stardate = (now.getFullYear() - 2000) * 1000 + now.getMonth() * 83 + now.getDate();
  document.getElementById("stardate").innerText = "Hvězdné datum: " + stardate;
  const utc = now.getUTCHours() + now.getUTCMinutes() / 60 + now.getUTCSeconds() / 3600;
  const bmt = utc + 1;
  const beat = Math.floor((bmt * 1000) / 24) % 1000;
  document.getElementById("internetTime").innerText = "Internetový čas: " + beat.toString().padStart(3, '0') + " beatů";
  document.getElementById("lunchBeats").innerText = "Oběd je ve 485 beatech";
}
setInterval(updateClock, 1000); updateClock();

async function updateData() {
  try {
    const t = await fetch("/api/temp").then(r => r.json());
    // minutový průměr
    const temp = (t.temperature !== undefined && !isNaN(t.temperature)) ? Number(t.temperature) : NaN;
    document.getElementById("temperature").innerText = isNaN(temp) ? '--' : temp.toFixed(1);
    document.title = "IT teploměr - " + (isNaN(temp) ? "--" : temp.toFixed(1)) + "°C";

    // delta 1h
    const d = (t.delta1h !== undefined && !isNaN(t.delta1h)) ? Number(t.delta1h) : NaN;
    const sign = isNaN(d) ? "" : (d > 0 ? "+" : "");
    document.getElementById("delta").innerText = "Δ poslední hodina: " + (isNaN(d) ? "--" : (sign + d.toFixed(1))) + " °C";

    // vlhkost (jen čidla, která ji měří – DHT11)
    const hasHum = (t.humidity !== undefined);
    document.getElementById("humidityRow").style.display = hasHum ? "block" : "none";
    if (hasHum) {
      const h = (t.humidity === null) ? NaN : Number(t.humidity);
      document.getElementById("humidity").innerText = isNaN(h) ? '--' : h.toFixed(0);
    }

    // meme
    const m = await fetch("/api/meme").then(r => r.json());
    document.getElementById("meme").src = m.meme;

  } catch (e) {
    document.title = "IT teploměr - --°C";
    console.error("Chyba:", e);
  }
}
setInterval(updateData, 5000); updateData();  // klidně nech 5 s, mění se jen když /api/temp “commitne” minutu

async function updateBTC() {
  try {
    const p = await fetch("/api/btc").then(r => r.json());
    if (p && p.usd && p.czk) {
      document.getElementById("btc_usd").innerText = Number(p.usd).toLocaleString("en-US", {maximumFractionDigits:0});
      document.getElementById("btc_czk").innerText = Number(p.czk).toLocaleString("cs-CZ", {maximumFractionDigits:0});
    }
  } catch(e){ console.error(e); }
}
setInterval(updateBTC, 3600000); updateBTC(); // 1 hodina

async function updateCitace() {
  try {
    const res = await fetch("/api/citace").then(r => r.json());
    if (res && res.quote) {
      document.getElementById("citace").innerText = "„" + res.quote + "“";
    }
  } catch(e){ console.error(e); }
}
setInterval(updateCitace, 3600000); updateCitace(); // 1 hodina

function drawChart(data) {
  const c = document.getElementById("graph");
  const ctx = c.getContext("2d");
  ctx.clearRect(0, 0, c.width, c.height);

  const filtered = data.filter(n => n !== 0 && !isNaN(n) && n > -100);
  if (filtered.length < 2) return;

  const minTemp = Math.floor(Math.min(...filtered));
  const maxTemp = Math.ceil(Math.max(...filtered));
  const padding = 1;
  const yMin = minTemp - padding;
  const yMax = maxTemp + padding;
  const yRange = yMax - yMin;

  ctx.strokeStyle = "#444";
  ctx.fillStyle = "#aaa";
  ctx.font = "14px Arial";
  ctx.textAlign = "left";
  const yStep = Math.ceil(yRange / 6);

  for (let y = yMin; y <= yMax; y += yStep) {
    const yPos = c.height - ((y - yMin) / yRange) * c.height;
    ctx.beginPath();
    ctx.moveTo(0, yPos);
    ctx.lineTo(c.width, yPos);
    ctx.stroke();
    ctx.fillText(y + "°C", 5, yPos - 5);
  }

  ctx.strokeStyle = "#00d1b2";
  ctx.beginPath();
  const sx = c.width / (filtered.length - 1);
  filtered.forEach((t, i) => {
    const x = i * sx;
    const y = c.height - ((t - yMin) / yRange) * c.height;
    if (!isNaN(y)) {
      i === 0 ? ctx.moveTo(x, y) : ctx.lineTo(x, y);
    }
  });
  ctx.stroke();

  const now = new Date();
  ctx.fillStyle = "#aaa";
  ctx.textAlign = "center";

  let labelStep;
  if (filtered.length <= 60) labelStep = 5;
  else if (filtered.length <= 720) labelStep = 60;
  else labelStep = 180;

  for (let i = 0; i < filtered.length; i += labelStep) {
    const past = new Date(now.getTime() - (filtered.length - 1 - i) * 5 * 1000);
    let label = "";

    if (filtered.length <= 60) {
      label = past.getSeconds().toString().padStart(2, "0") + "s";
    } else if (filtered.length <= 720) {
      label = past.getHours().toString().padStart(2, "0") + ":" +
              past.getMinutes().toString().padStart(2, "0");
    } else {
      label = past.getHours().toString().padStart(2, "0") + ":00";
    }
    const x = i * sx;
    ctx.fillText(label, x, c.height - 5);
  }
}

// Odpočet do oběda (každý den 11:40 místního času)
function nextLunchTarget(now) {
  const target = new Date(now.getFullYear(), now.getMonth(), now.getDate(), 11, 40, 0, 0);
  return (now >= target) ? new Date(target.getTime() + 24*3600*1000) : target;
}
function fmtHMS(ms) {
  if (ms <= 0) return "00:00:00";
  const totalSec = Math.floor(ms / 1000);
  const hh = String(Math.floor(totalSec / 3600)).padStart(2,"0");
  const mm = String(Math.floor((totalSec % 3600) / 60)).padStart(2,"0");
  const ss = String(totalSec % 60).padStart(2,"0");
  return `${hh}:${mm}:${ss}`;
}
function fmtDHMS(ms) {
  if (ms <= 0) return "00:00:00";
  const totalSec = Math.floor(ms / 1000);
  const days = Math.floor(totalSec / 86400);
  const rem  = totalSec % 86400;
  const hh   = String(Math.floor(rem / 3600)).padStart(2,"0");
  const mm   = String(Math.floor((rem % 3600) / 60)).padStart(2,"0");
  const ss   = String(rem % 60).padStart(2,"0");
  if (days > 0) {
    const dWord = (days === 1 ? "den" : (days >= 2 && days <= 4 ? "dny" : "dní"));
    return `${days} ${dWord} ${hh}:${mm}:${ss}`;
  }
  return `${hh}:${mm}:${ss}`;
}
function updateLunchCountdown() {
  const now = new Date();
  const t = nextLunchTarget(now);
  const diff = t.getTime() - now.getTime();
  const el = document.getElementById("obed");
  if (el) el.textContent = "Oběd bude za: " + fmtHMS(diff);
}
setInterval(updateLunchCountdown, 1000);
updateLunchCountdown();
let countdownList = [];
let currentEvent = null;
let currentStartMs = null;
let currentEndMs = null;

// Parse začátku: podporujeme víc klíčů a formátů (ISO s 'Z' / +offset i číslo epoch)
function parseStartMs(item) {
  if (!item) return NaN;
  // preferované klíče
  const keys = ["start", "start_utc", "startISO", "datetime", "time", "iso", "ts", "epoch"];
  let v;
  for (const k of keys) {
    if (item[k] !== undefined) { v = item[k]; break; }
  }
  if (v === undefined) return NaN;
  if (typeof v === "number") return (v > 1e12 ? v : v * 1000); // epoch ms/s
  const d = new Date(v);
  if (!isNaN(d.getTime())) return d.getTime();          // ISO string
  // fallback: pokud někdo dá epoch v sekundách jako string
  const n = Number(v);
  if (!isNaN(n)) return (n > 1e12 ? n : n * 1000);
  return NaN;
}

function parseEndMs(item) {
  if (!item) return NaN;
  if (item.end !== undefined) {
    if (typeof item.end === "number") return item.end;
    const d = new Date(item.end);
    if (!isNaN(d.getTime())) return d.getTime();
  }
  if (item.durationMinutes !== undefined) {
    const start = parseStartMs(item);
    if (!isNaN(start)) return start + Number(item.durationMinutes) * 60000;
  }
  return NaN; // není-li definováno, bereme jen start
}

function normalizeList(raw) {
  // JSON může být pole, nebo {events:[...]}
  if (Array.isArray(raw)) return raw;
  if (raw && Array.isArray(raw.events)) return raw.events;
  return [];
}

// vyber nejbližší budoucí
function pickNextEvent(list) {
  const now = Date.now();
  let best = null;
  let bestStart = Infinity;
  for (const it of list) {
    const s = parseStartMs(it);
    if (!isNaN(s) && s > now && s < bestStart) {
      best = it; bestStart = s;
    }
  }
  if (best) {
    currentEvent = best;
    currentStartMs = parseStartMs(best);
    currentEndMs = parseEndMs(best);
    return true;
  }
  return false;
}

function getUpcomingEvents(list, nowMs) {
  const out = [];
  for (const it of list) {
    const s = parseStartMs(it);
    if (!isNaN(s) && s > nowMs) out.push({ item: it, startMs: s });
  }
  out.sort((a, b) => a.startMs - b.startMs);
  return out;
}

function renderGenericCountdown() {
  const el = document.getElementById("countdownEvents");
  if (!el) return;
  if ((!currentEvent || !currentStartMs) && !pickNextEvent(countdownList)) {
    el.textContent = "🗓️ Žádná příští událost";
    return;
  }

  const now = Date.now();
  const diff = currentStartMs - now;
  let firstLine = "";
  const title = currentEvent.title || "Událost";
  if (diff > 0) {
    firstLine = `⏳ ${title}: ${fmtDHMS(diff)}`;
  } else {
    // po začátku: pokud je definovaný konec, ukaz 'Probíhá'; jinak přejdi na další
    if (!isNaN(currentEndMs) && now < currentEndMs) {
      firstLine = `🟢 ${title}: probíhá`;
    } else {
      // vyber další z již nacachovaného listu, ať to hned přepne
      if (!pickNextEvent(countdownList)) {
        el.textContent = "🗓️ Žádná příští událost";
        return;
      }
      renderGenericCountdown();
      return;
    }
  }

  const lines = [firstLine];
  const cutoff = (currentStartMs > now) ? currentStartMs : now;
  const nextTwo = getUpcomingEvents(countdownList, now)
    .filter(e => e.startMs > cutoff)
    .slice(0, 2);

  for (const ev of nextTwo) {
    const t = ev.item.title || "Událost";
    lines.push(`➡️ ${t}: ${fmtDHMS(ev.startMs - now)}`);
  }
  el.textContent = lines.join("\n");
}

async function loadCountdowns() {
  try {
    // proxy přes ESP kvůli CORS + máme 1h cache na backendu
    const data = await fetch("/api/odpocty?ts=" + Date.now()).then(r => r.json());
    countdownList = normalizeList(data);

    // seřadit pro jistotu podle startu
    countdownList.sort((a,b) => parseStartMs(a) - parseStartMs(b));

    // vyber nejbližší
    pickNextEvent(countdownList);
  } catch(e) {
    console.error("odpocty load fail:", e);
  }
}

// refresh UI každou sekundu, data každou hodinu (stejný rytmus jako BTC/citace)
setInterval(renderGenericCountdown, 1000);
setInterval(loadCountdowns, 3600000);
loadCountdowns();
renderGenericCountdown();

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

void loadURLConfig() {
  if (!prefs.begin("urlcfg", true)) return;
  String m = prefs.getString("meme", String(GITHUB_BASE_URL));
  String c = prefs.getString("citace", String(DEFAULT_CITACE_URL));
  String o = prefs.getString("odpocty", String(DEFAULT_ODP_URL));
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
#endif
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

void handleSetConfig() {
  if (!requireAuth()) return;
  if (server.method() == HTTP_POST) {
    StaticJsonDocument<1024> doc;
    DeserializationError err = deserializeJson(doc, server.arg("plain"));
    if (err) return server.send(400, "application/json", "{\"error\":\"Bad JSON\"}");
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
    server.send(200, "application/json", "{\"status\":\"updated\"}");
  } else {
    server.send(405, "application/json", "{\"error\":\"Method Not Allowed\"}");
  }
}

void handleGetConfig() {
  if (!requireAuth()) return;
  StaticJsonDocument<1024> doc;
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
  doc["adminPass"] = webAdminPass;
  doc["ntcSeriesResistor"] = ntcSeriesResistor;
  doc["ntcNominalResistance"] = ntcNominalResistance;
  doc["ntcNominalTemperature"] = ntcNominalTemperature;
  doc["ntcBCoefficient"] = ntcBCoefficient;
  doc["ntcVRef"] = ntcVRef;
  doc["ntcAdcMax"] = ntcAdcMax;
  doc["ntcWiring"] = ntcWiring;
  String json;
  serializeJson(doc, json);
  server.send(200, "application/json", json);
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
  HTTPClient https;
  if (!https.begin(client, url)) return false;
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
  WiFi.setHostname(DEVICE_HOSTNAME);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }
  Serial.println("\nWiFi připojeno!");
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
</style></head><body>
<div class="wrap">
  <h1 class="title"><a href='/' style='text-decoration:none;color:#ffd700;'>🐥</a> Nastavení</h1>
  <div class="version">Aktuální verze: <strong id="fwVersion">1.1.0</strong></div>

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
    server.send(200, "text/html", html);
  });

  server.begin();
}

void loop() {
  static unsigned long lastSampleAt = 0;
  static unsigned long lastConsoleLog = 0;
  unsigned long now = millis();
  server.handleClient();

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


# 🌡️ IT Teploměr ESP32

Chytrý teploměr s webovým rozhraním, REST API a aktualizacemi z GitHubu. Jeden zdrojový kód pro dvě desky:

| Deska | Síť | Výchozí čidlo |
|---|---|---|
| **ESP32-C3** (původní kancelářská) | Wi-Fi | DS18B20 / NTC |
| **Waveshare ESP32-P4-ETH** | Ethernet (RJ45, volitelně PoE) | DHT11 (teplota + vlhkost) |

Deska se pozná automaticky podle čipu zvoleného v Arduino IDE.

## 📦 Funkce
- Měření teploty přes DS18B20, NTC nebo DHT11 (DHT11 i vlhkost)
- Obrázek podle teploty: komfortní rozsah + vlastní krok stupňů zimy/horka (např. 0,5 °C);
  u DHT11 i komfortní vlhkost se 3 stupni sucha/vlhka (obrázky vlhkosti jen když je zadáte, teplota má přednost)
- Dashboard (`/`): hodiny, hvězdné datum, internetový čas, odpočet do oběda, teplota, meme obrázek,
  citace, odpočty událostí, cena BTC – **vše jde zapnout/vypnout v nastavení**
- **Vzhled stránky** v `/settings`: pořadí komponent (přetažením), vlastní odkazy obrázků, název, ikona, čas oběda, barvy, velikost písma, počet odpočtů,
  vlastní CSS a vlastní HTML komponenty (i se `<script>`) – bez zásahu do kódu
- **Aktualizace**: hledání nových verzí na GitHubu, ruční i automatická instalace (v nastavenou hodinu),
  kontrola SHA-256 a typu čipu. Nastavení zařízení se aktualizací nemění.
- **Záloha nastavení**: stažení do `.json` a obnova (bez hesel)
- OTA nahrání `.bin` ručně přes `/settings` – binárku pro jiný čip zařízení odmítne
- Vlastní **hostname** (nastavení → 🌐 Síť), aby šly kusy v routeru rozlišit
- Basic Auth pro nastavení a zápisové endpointy

## 🍴 Vlastní kopie (fork) pro váš tým
Na nové zařízení stačí nahrát hotovou binárku z `firmware/` (nebo přeložit) – vše ostatní se nastaví ve webu.

1. Udělejte si fork a v něm vlastní `citace.txt` a `odpocty.json`
   (vzory: `citace.example.txt`, `odpocty.example.json` se státními svátky ČR).
2. V `/settings` zadejte URL na raw soubory vašeho forku (`https://raw.githubusercontent.com/<vy>/<repo>/refs/heads/main/odpocty.json`).
3. Nové zařízení má bez nastavení vzorové citace a **státní svátky ČR**.
4. Aktualizace firmware chodí dál z tohoto repa (adresa manifestu v nastavení → Aktualizace).

### Formát odpočtů
```json
{ "events": [
  { "title": "Porada", "start": "2026-12-01T09:00:00" },
  { "title": "Štědrý den", "start": "2026-12-24T00:00:00", "repeat": "yearly" },
  { "title": "Velikonoční pondělí", "easter": 1 }
]}
```
`repeat: "yearly"` = každý rok, `easter: N` = N dní od Velikonoční neděle. Čas bez zóny = místní čas.

## 📶 Wi-Fi (ESP32-C3)
Údaje se ukládají v zařízení, **ne do firmware**. Když se teploměr nepřipojí (první start, změna sítě),
vytvoří síť **`Teplomer-Setup-xxxx`** (heslo `teplomer`) – připojte se a otevřete
`http://192.168.4.1/settings` → sekce Wi-Fi. Po aktualizaci ze starší verze 1.0.x si teploměr
Wi-Fi převezme sám (z uložených údajů Wi-Fi čipu).

## 🔌 Zapojení

### ESP32-P4-ETH + DHT11
Deska natočená USB-C nahoru (RJ45 dole), pravá řada pinů shora:

| DHT11 | Pin na desce | Pozice v pravé řadě |
|---|---|---|
| VCC | `3V3` | 5. |
| DATA | `20` (GPIO20) | 6. |
| GND | `GND` | 8. |

- Napájení **3V3**, nikdy `VBUS`/`VSYS` (5 V). Modul DHT11 má pull-up na sobě.
- **PoE**: deska PoE sama neumí – potřebuje **Waveshare PoE Module (B)** nasazený na 6pin lištu u RJ45.
  Firmware nic nastavovat nemusí (modul jen napájí desku 5 V z Ethernetu, síť jde dál přes RJ45 desky).
  Switch musí umět PoE (802.3af).

### ESP32-C3
- DS18B20: data GPIO4 · NTC: GPIO2 · DHT11: GPIO5 (piny jde přepsat v `secrets.h`)

## 🛠️ Překlad (Arduino IDE 2)
Sketch je ve složce `SIKO_teplomer/` (otevřít `SIKO_teplomer/SIKO_teplomer.ino`).

1. Zkopírujte `secrets.h.template` → `SIKO_teplomer/secrets.h` (stačí nechat zakomentované).
2. **Boards Manager** → „esp32 by Espressif Systems“:
   - ESP32-C3: verze **3.3.x** (s 4.x je firmware o ~7 % větší a do výchozího oddílu 1,25 MB se vejde těsně)
   - ESP32-P4: verze **4.0+** (nebo 3.3+)
3. **Library Manager**: `ArduinoJson` (6 i 7), pro C3 navíc `OneWire` a `DallasTemperature`.
4. Deska (Tools):
   - **ESP32-C3**: *ESP32C3 Dev Module*, Partition Scheme *Default 4MB with spiffs*
     (na novém kusu doporučeno *Minimal SPIFFS (1.9MB APP with OTA)* – víc místa pro budoucí verze)
   - **ESP32-P4-ETH**: *ESP32P4 Dev Module*, Partition Scheme **Minimal SPIFFS (1.9MB APP with OTA)**,
     *Chip Variant* podle revize čipu: ROM `esp32p4-eco2` (první řádek v sériové konzoli po resetu)
     = **Before v3.00**, novější = **v3.00 or newer**. Špatná volba = bootloop „Illegal instruction“.
5. První nahrání přes USB-C (115200 Bd), další přes web.

### Úprava HTML stránek
Zdroj je ve `web/index.html` a `web/settings.html`. Do firmware jdou zkomprimované (šetří ~30 kB flash):
po úpravě spusťte `python tools/build_web.py` – přegeneruje `SIKO_teplomer/web_pages.h`.

## 🚀 Vydání nové verze
1. Zvyšte `FW_VERSION` v `SIKO_teplomer.ino`.
2. Přeložte binárky (`Sketch > Export Compiled Binary`) – **s `secrets.h` bez Wi-Fi údajů!**
3. `python tools/make_manifest.py <verze> --notes "co je nového" --forbid "<SSID firemní Wi-Fi>" esp32c3=c3.bin esp32p4-rev1=p4.bin esp32p4=p4v3.bin`
   – zkopíruje binárky do `firmware/`, spočítá SHA-256 a aktualizuje `firmware/manifest.json`.
4. Commit + push. Teploměry novou verzi najdou samy (nebo tlačítkem „Zkontrolovat teď“).

## 🔧 API
Přehled s klikacími adresami je i přímo v zařízení: `/settings` → **🔌 API**.

- `GET /api/value?name=avg15m` – jen číslo jako text (pro Zabbix / monitoring), 503 = zatím nenaměřeno.
  Hodnoty: `temperature` (jako na stránce), `now`, `avg1m`, `avg5m`, `avg15m`, `avg1h`, `delta1h`,
  `humidity`, `humidityAvg15m` (DHT11), `uptime`
- `GET /api/temp` – vše v JSONu: `temperature`, `now`, `avg1m/5m/15m/1h`, `delta1h`, `humidity`, `humidityAvg15m`
- `GET /api/status` – verze, deska, síť, IP, MAC, hostname
- `POST /api/hostname` – `{"hostname":"teplomer-1"}` změní hostname a restartuje (prázdné = výchozí)
- `GET /api/ui`, `POST /api/ui` – vzhled stránky (POST s Basic Auth)
- `GET /api/update`, `POST /api/update/check|install|config` – aktualizace
- `GET /api/config/export`, `POST /api/config/import` – záloha nastavení
- `GET /api/config`, `POST /api/config` – konfigurace měření · `POST /api/clearhistory`
- `POST /update` – ruční OTA `.bin` · `POST /api/wifi` – Wi-Fi (C3)
- `GET /api/history`, `/api/meme`, `/api/btc`, `/api/citace`, `/api/odpocty`

## 🔐 Přihlášení do nastavení
Výchozí `admin` / `change-me` – **změňte** v `/settings`.


# 🌡️ IT Teploměr ESP32

Chytrý teploměr s webovým rozhraním, REST API a OTA aktualizacemi. Jeden zdrojový kód pro dvě desky:

| Deska | Síť | Výchozí čidlo |
|---|---|---|
| **ESP32-C3** (původní kancelářská) | Wi-Fi | DS18B20 / NTC |
| **Waveshare ESP32-P4-ETH** | Ethernet (RJ45, volitelně PoE) | DHT11 (teplota + vlhkost) |

Deska se pozná automaticky podle čipu zvoleného v Arduino IDE, kód se nemění.

## 📦 Funkce
- Měření teploty přes DS18B20, NTC nebo DHT11 (DHT11 i vlhkost)
- Webový dashboard (`/`) s hodinami, meme obrázkem, citací, odpočty a cenou BTC
- API (`/api/temp`, `/api/status`, `/api/history`, `/api/config`…)
- OTA aktualizace ze souboru přes `/settings` – binárka pro jiný čip se odmítne
- Basic Auth pro nastavení a zápisové endpointy

## 🍴 Vlastní kopie (fork) pro váš tým
1. Udělejte si fork repozitáře.
2. Ve forku přepište `citace.txt` a `odpocty.json` vlastním obsahem
   (vzor formátu: `citace.example.txt`, `odpocty.example.json`).
3. Zkopírujte `secrets.h.template` jako `secrets.h` a vyplňte:
   - `GITHUB_REPO "vas-github/SIKO_teplomer"` → citace, odpočty i obrázky se berou z vašeho forku,
   - Wi-Fi (jen ESP32-C3),
   - `WEB_ADMIN_USER` / `WEB_ADMIN_PASS`.
4. Přeložte a nahrajte (viz níže). URL jde později změnit i v `/settings` bez nového firmware.

## 🔌 Zapojení

### ESP32-P4-ETH + DHT11
Deska natočená USB-C nahoru (RJ45 dole), pravá řada pinů shora:

| DHT11 | Pin na desce | Pozice v pravé řadě |
|---|---|---|
| VCC | `3V3` | 5. |
| DATA | `20` (GPIO20) | 6. |
| GND | `GND` | 8. |

- Napájení **3V3**, nikdy `VBUS`/`VSYS` (5 V).
- Modul DHT11 má pull-up rezistor na sobě. Holé čidlo potřebuje 10 kΩ mezi DATA a 3V3.
- Ethernet: piny RMII a PHY jsou na desce pevně dané, nic se nezapojuje.

### ESP32-C3
- DS18B20: data GPIO4 · NTC: GPIO2 · DHT11: GPIO5

Piny jde přepsat v `secrets.h` (`DHT_PIN`, `THERMISTOR_PIN`).

## 🛠️ Překlad a nahrání (Arduino IDE 2)
1. **Boards Manager** → „esp32 by Espressif Systems“ – pro ESP32-P4 je potřeba **verze 3.3 nebo novější**.
2. **Library Manager**: `ArduinoJson` (6.x i 7.x), pro C3 navíc `OneWire` a `DallasTemperature`.
3. Deska:
   - **ESP32-C3**: *ESP32C3 Dev Module*. Pozor: s jádrem 4.x zabírá firmware ~99 % výchozího oddílu (1,25 MB);
     pro jistotu překládejte C3 s jádrem **3.3.x** (stejné jako dosavadní 1.0.x, ~1,21 MB).
   - **ESP32-P4-ETH**: *ESP32P4 Dev Module* a v menu Tools:
     - *Partition Scheme*: **Minimal SPIFFS (1.9MB APP with OTA)**
     - *Chip Variant*: podle revize čipu. Desky s ROM `esp32p4-eco2` (první řádek po resetu v sériové konzoli)
       potřebují **Before v3.00**, novější **v3.00 or newer**. Špatná volba = bootloop „Illegal instruction“.
     - *USB CDC On Boot* je jedno – firmware na P4 posílá výpisy vždy na UART0 (USB-C přes CH343).
4. První nahrání přes USB-C (port CH343, 115200 Bd). Další už přes `/settings` → OTA
   (`Sketch > Export Compiled Binary`). Binárku pro jiný čip zařízení odmítne.

## 🔧 API přehled
- `GET /api/temp` – teplota (+ `humidity` u DHT11)
- `GET /api/status` – verze, deska, síť, IP
- `GET /api/config`, `POST /api/config` – konfigurace (Basic Auth)
- `POST /api/clearhistory` – smaže historii (Basic Auth)
- `POST /update` – OTA upload `.bin` (Basic Auth)
- `GET /api/history`, `/api/meme`, `/api/btc`, `/api/citace`, `/api/odpocty`

## 🔐 Přihlášení do nastavení
- Výchozí Basic Auth: `admin` / `change-me` – **změňte** v `/settings` nebo v `secrets.h`.

## 📂 PowerShell
`PowerShell/get-full-info.ps1` získá a nastaví vše přes API z terminálu.

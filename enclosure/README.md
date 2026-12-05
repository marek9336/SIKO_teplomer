# Krabička pro ESP32-P4-ETH (PoE) + DHT11

![náhled](nahled.png)

- **Hlavní krabička**: deska leží na 4 sloupcích (kolíčky do montážních děr), RJ45 a USB-C vedou ven,
  BOOT/RESET jdou zmáčknout špendlíkem z boku. Větrání: nasávání dole vlevo, odvod nahoře ve víku.
- **Komora čidla** je přilepená v rohu u USB-C (společná stěna, kabely projdou otvorem v ní), dole u stolu –
  teplo z ESP stoupá nahoru. Ohřev přes stěnu dorovnejte kalibrací v nastavení (Měření → kalibrace).
  Dupont konektory zůstávají – při rozebrání se jen vytáhnou. Víčko komory se zasouvá bokem (nad ním je úchyt víka).
- Spodek i víko se tisknou bez podpěr: sloupky jsou žebry přichycené ke stěnám, úchyty šroubů mají šikmou podpěru 45°
  (díra prochází skrz, ve víku je v podpěře zahloubení Ø 6,5 mm pro hlavu šroubu), větrací otvory mají horní hranu do špičky.
- Víko drží 4 šrouby **M3 × 12** (samořezné do spodku). Víčko komory je nasouvací.

Rozměry: prostor nad deskou 24 mm (PoE Module (B) sahá 19,5 mm + vzduch), pod deskou 25 mm (dupont konektory
a ohyb kabelů), přední sloupky mají pod deskou tenký krk Ø 2,6 mm v délce 10 mm kvůli tlačítkům BOOT/RESET.

## Tisk (Ender 3)
| díl | soubor | orientace | poznámka |
|---|---|---|---|
| zkušební rámeček | `fittest.stl` | jak je | **vytiskni první** (~10 min): deska musí sednout na kolíčky a do rámu |
| spodek | `base.stl` | dnem dolů | bez podpěr |
| víko | `lid.stl` | vrchem dolů | bez podpěr |
| víčko komory | `podcap.stl` | plochou dolů | bez podpěr |

PETG nebo PLA, vrstva 0,2 mm, 3 perimetry, výplň 20 %.

## Úpravy
Model je parametrický: `krabicka.scad` v OpenSCADu, rozměry nahoře v souboru. Rozměry desky jsou z výkresu
Waveshare (21,0 × 77,9 mm, díry 1,4/19,6 × 22,2/76,3 mm). **Odhadnuté** (doměř pravítkem): výška RJ45 (`rj_h`),
přesah RJ45 (`rj_over`); PoE modul je změřený (`top_h`). Export: `openscad -D part=1 -o base.stl krabicka.scad`
(1 base, 2 lid, 3 podcap, 4 fittest).

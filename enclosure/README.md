# Krabička pro ESP32-P4-ETH (PoE) + DHT11

![náhled](nahled.png)

- **Hlavní krabička**: deska leží na 4 sloupcích (kolíčky do montážních děr), RJ45 a USB-C vedou ven,
  BOOT/RESET jdou zmáčknout špendlíkem z boku. Větrání: nasávání dole vlevo, odvod nahoře ve víku.
- **Komora čidla** je vedle, spojená jen kanálkem pro 3 kabely (15 mm vzduchová mezera), dole u stolu –
  teplo z ESP stoupá nahoru a čidlo neohřívá. Dupont konektory zůstávají – při rozebrání se jen vytáhnou.
- Víko drží 4 šrouby **M3 × 12** (samořezné do spodku). Víčko komory je nasouvací.

> ⚠️ **STL zatím odpovídají starší verzi** (bez PoE modulu, nízké sloupky). `krabicka.scad` je aktuální:
> prostor nad deskou 21 mm pro PoE Module (B), pod deskou 32 mm pro dupont konektory, tenké přední sloupky.
> Do přegenerování exportuj STL z OpenSCADu sám (níže).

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
přesah RJ45 (`rj_over`), prostor pro PoE modul (`top_h`). Export: `openscad -D part=1 -o base.stl krabicka.scad`
(1 base, 2 lid, 3 podcap, 4 fittest).

#!/usr/bin/env python3
"""Zapíše binárky vydání do firmware/ a aktualizuje firmware/manifest.json.

  python tools/make_manifest.py 1.2.0 --notes "Co je nového" esp32c3=cesta.bin esp32p4-rev1=cesta.bin esp32p4=cesta.bin

Klíče desek: esp32c3, esp32p4 (čip v3.0+), esp32p4-rev1 (čip před v3.0, ROM eco2).
Teploměr si podle klíče stáhne svou binárku a ověří SHA-256 i typ čipu.
Do binárek pro publikaci NIKDY nepřekládat secrets.h s Wi-Fi údaji.
"""
import argparse, hashlib, json, shutil
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
FW = ROOT / "firmware"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("version")
    ap.add_argument("--notes", default="")
    ap.add_argument("--forbid", action="append", default=[],
                    help="text, který v binárce nesmí být (např. SSID/heslo firemní Wi-Fi); lze opakovat")
    ap.add_argument("bins", nargs="+", help="deska=cesta.bin")
    a = ap.parse_args()
    FW.mkdir(exist_ok=True)
    man_path = FW / "manifest.json"
    man = json.loads(man_path.read_text(encoding="utf-8")) if man_path.exists() else {"boards": {}}
    for spec in a.bins:
        board, src = spec.split("=", 1)
        data = Path(src).read_bytes()
        if data[0] != 0xE9:
            raise SystemExit(f"{src}: není firmware ESP")
        for bad in ["TvojeWiFi", "TvojeHeslo"] + a.forbid:
            if bad.encode("utf-8") in data:
                raise SystemExit(f"{src}: binárka obsahuje zakázaný text (Wi-Fi údaje?) – nepublikovat!")
        name = f"teplomer-{board}-{a.version}.bin"
        shutil.copyfile(src, FW / name)
        man["boards"][board] = {"version": a.version, "url": name, "size": len(data),
                                "sha256": hashlib.sha256(data).hexdigest()}
        print(f"{board}: {name} {len(data)} B")
    man["latest"] = a.version
    if a.notes:
        man["notes"] = a.notes
    man_path.write_text(json.dumps(man, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    print("manifest:", man_path)


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Vygeneruje SIKO_teplomer/web_pages.h z web/index.html a web/settings.html (gzip, šetří flash).

Spusť po každé úpravě souborů ve web/:   python tools/build_web.py
Běžné úpravy vzhledu přitom nejsou potřeba – ty jdou v nastavení teploměru („Vzhled stránky“).
"""
import gzip
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PAGES = [("INDEX_HTML_GZ", "web/index.html"), ("SETTINGS_HTML_GZ", "web/settings.html")]


def main():
    out = ["// VYGENEROVÁNO nástrojem tools/build_web.py – needitovat ručně, upravuj web/*.html.",
           "#pragma once", "#include <Arduino.h>", ""]
    for name, rel in PAGES:
        raw = (ROOT / rel).read_bytes()
        gz = gzip.compress(raw, compresslevel=9, mtime=0)
        out.append(f"// {rel}: {len(raw)} B -> gzip {len(gz)} B")
        out.append(f"const uint8_t {name}[] PROGMEM = {{")
        for i in range(0, len(gz), 20):
            out.append("  " + ", ".join(f"0x{b:02x}" for b in gz[i:i + 20]) + ",")
        out.append("};")
        out.append(f"const size_t {name}_LEN = {len(gz)};")
        out.append("")
        print(f"{rel}: {len(raw)} B -> {len(gz)} B")
    (ROOT / "SIKO_teplomer" / "web_pages.h").write_text("\n".join(out), encoding="utf-8")


if __name__ == "__main__":
    main()

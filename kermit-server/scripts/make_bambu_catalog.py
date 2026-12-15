"""Builds kermit_server/static/bambu_catalog.json from the slicer's Bambu filament colour list
(resources/profiles/BBL/filament/filaments_color_codes.json). Run it again when that list changes:
    python kermit-server/scripts/make_bambu_catalog.py
"""

import json
import os

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SRC = os.path.join(ROOT, "resources", "profiles", "BBL", "filament", "filaments_color_codes.json")
DEST = os.path.join(ROOT, "kermit-server", "kermit_server", "static", "bambu_catalog.json")

with open(SRC, encoding="utf-8") as f:
    data = json.load(f)["data"]
entries = [{
    "code": e["fila_color_code"],          # Bambu's 5-digit colour code, e.g. 10101
    "fila_id": e["fila_id"],               # filament id, e.g. GFA00 (SKU material part A00)
    "material": e["fila_type"],            # e.g. PLA Basic
    "color_code": e["color_code"],         # SKU colour part, e.g. K0
    "color_name": e["fila_color_name"].get("en", ""),
    "colors": [c[:7] for c in e["fila_color"]],
} for e in data]
entries.sort(key=lambda e: (e["material"], e["code"]))
with open(DEST, "w", encoding="utf-8", newline="\n") as f:
    json.dump(entries, f, separators=(",", ":"), ensure_ascii=False)
    f.write("\n")
print(f"{len(entries)} filaments -> {DEST}")

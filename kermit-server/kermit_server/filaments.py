"""Filament inventory: every roll in the office, tracked by a QR label stuck on it.

A roll is created when its label is printed (status "label"), set up when the label is first scanned
(the filament it holds, read from a Bambu barcode or picked by hand, and its weight), and then moves
between "storage", "printer" (loaded into a Bambu printer, optionally in a known AMS slot) and
"empty". Every change is logged as an event on the roll.

The slicer reports what each Bambu printer's AMS holds (POST /api/filaments/printers/sync). For a
roll loaded into that printer, the tray it sits in gives the remaining weight whenever the printer
measures it (Bambu RFID spools: remain % x spool weight), so the inventory follows the printers
without anyone weighing rolls again.

Bambu barcodes are read without a lookup service: the spool SKU (A00-K0-1.75-1000-SPL) names the
filament id (GF + A00) and the colour (K0), and the 5-digit colour code (10101) names both. Both are
in bambu_catalog.json, generated from the slicer's own Bambu colour list. A barcode neither form
matches is learned the first time someone picks its filament by hand.
"""

from __future__ import annotations

import asyncio
import json
import os
import re
import secrets
from functools import lru_cache
from typing import Any, Callable, Literal, Optional

import segno
from fastapi import Depends, FastAPI, HTTPException, Request
from fastapi.responses import StreamingResponse
from pydantic import BaseModel, Field

from .db import Database, now_iso

STATUSES = ("label", "storage", "printer", "empty")
CODE_ALPHABET = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789"
CODE_LEN = 5
MAX_LABELS = 200
STATIC_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "static")

SCHEMA = """
CREATE TABLE IF NOT EXISTS filament_rolls (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    code TEXT NOT NULL UNIQUE,
    status TEXT NOT NULL DEFAULT 'label',
    brand TEXT NOT NULL DEFAULT '',
    material TEXT NOT NULL DEFAULT '',
    category TEXT NOT NULL DEFAULT '',
    color_name TEXT NOT NULL DEFAULT '',
    color_hex TEXT NOT NULL DEFAULT '',
    fila_id TEXT NOT NULL DEFAULT '',
    bambu_code TEXT NOT NULL DEFAULT '',
    sku TEXT NOT NULL DEFAULT '',
    diameter REAL NOT NULL DEFAULT 1.75,
    nominal_g REAL,
    remaining_g REAL,
    spool_g REAL,
    printer_dev_id TEXT NOT NULL DEFAULT '',
    ams_slot TEXT NOT NULL DEFAULT '',
    location TEXT NOT NULL DEFAULT '',
    notes TEXT NOT NULL DEFAULT '',
    rfid_uuid TEXT NOT NULL DEFAULT '',
    created_at TEXT NOT NULL,
    updated_at TEXT NOT NULL,
    updated_by INTEGER REFERENCES users(id),
    weighed_at TEXT,
    synced_at TEXT
);
CREATE INDEX IF NOT EXISTS filament_rolls_printer ON filament_rolls(printer_dev_id);

CREATE TABLE IF NOT EXISTS filament_events (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    roll_id INTEGER NOT NULL REFERENCES filament_rolls(id) ON DELETE CASCADE,
    at TEXT NOT NULL,
    user_id INTEGER REFERENCES users(id),
    kind TEXT NOT NULL,
    detail TEXT NOT NULL DEFAULT '',
    remaining_g REAL
);
CREATE INDEX IF NOT EXISTS filament_events_roll ON filament_events(roll_id, id);

CREATE TABLE IF NOT EXISTS filament_printers (
    dev_id TEXT PRIMARY KEY,
    name TEXT NOT NULL DEFAULT '',
    model TEXT NOT NULL DEFAULT '',
    trays TEXT NOT NULL DEFAULT '[]',
    seen_at TEXT NOT NULL,
    seen_by INTEGER REFERENCES users(id)
);

CREATE TABLE IF NOT EXISTS filament_barcodes (
    barcode TEXT PRIMARY KEY,
    filament TEXT NOT NULL,
    learned_at TEXT NOT NULL,
    learned_by INTEGER REFERENCES users(id)
);
"""

# What a barcode can name, and what a roll copies from it.
FILAMENT_FIELDS = ("brand", "material", "category", "color_name", "color_hex", "fila_id", "bambu_code", "sku",
                   "diameter", "nominal_g", "spool_g")
ROLL_FIELDS = ("code", "status", *FILAMENT_FIELDS, "remaining_g", "printer_dev_id", "ams_slot", "location",
               "notes", "rfid_uuid", "created_at", "updated_at", "updated_by", "weighed_at", "synced_at")

# The retail barcode on a Bambu Lab box is an EAN-13 under Bambu's GS1 prefix that doesn't spell out the
# filament; the SKU is printed beside it as text. EANs seen on real boxes, so they work at once; others are
# learned the first time someone types the label's filament code or picks the filament.
BAMBU_EAN_PREFIX = "6975337"
BAMBU_EANS = {
    "6975337030041": "A01-W2-1.75-1000-SPLFREE",  # PLA Matte Ivory White, refill
}

_SKU_RE = re.compile(r"(?<![A-Z0-9])([A-Z]\d{2})-([A-Z]\d{1,2})(?:-(\d\.\d{1,2}))?(?:-(\d{3,4}))?(?:-([A-Z]{3,8}))?")
_COLOR_CODE_RE = re.compile(r"(?<!\d)(\d{5})(?!\d)")
_HEX_RE = re.compile(r"^#[0-9A-Fa-f]{6}$")


def category_of(material: str) -> str:
    """The family a material belongs to, for grouping: 'PLA Basic' -> 'PLA', 'Support for PLA' -> 'Support'."""
    m = material.strip()
    if not m:
        return "Other"
    if m.lower().startswith("support"):
        return "Support"
    head = re.split(r"[\s\-+/]", m, maxsplit=1)[0].upper()
    return {"PA6": "PA", "PAHT": "PA", "PA12": "PA", "PET": "PET-CF"}.get(head, head)


@lru_cache(maxsize=1)
def catalog() -> list[dict]:
    with open(os.path.join(STATIC_DIR, "bambu_catalog.json"), encoding="utf-8") as f:
        return json.load(f)


def catalog_filament(entry: dict) -> dict:
    """The roll fields a Bambu catalog entry gives."""
    return {"brand": "Bambu Lab", "material": entry["material"], "category": category_of(entry["material"]),
            "color_name": entry["color_name"], "color_hex": entry["colors"][0] if entry["colors"] else "",
            "fila_id": entry["fila_id"], "bambu_code": entry["code"], "diameter": 1.75}


def parse_bambu(text: str) -> dict | None:
    """The filament a Bambu barcode names (SKU or 5-digit colour code), or None."""
    upper = text.upper()
    if m := _SKU_RE.search(upper):
        fila_id, color = "GF" + m.group(1), m.group(2)
        entry = next((e for e in catalog() if e["fila_id"] == fila_id and e["color_code"] == color), None)
        if entry is not None:
            fil = catalog_filament(entry)
            fil["sku"] = m.group(0)
            if m.group(3):
                fil["diameter"] = float(m.group(3))
            if m.group(4):
                fil["nominal_g"] = float(m.group(4))
            return fil
    for m in _COLOR_CODE_RE.finditer(text):
        entry = next((e for e in catalog() if e["code"] == m.group(1)), None)
        if entry is not None:
            return catalog_filament(entry)
    return None


def new_code() -> str:
    return "".join(secrets.choice(CODE_ALPHABET) for _ in range(CODE_LEN))


def slot_order(slot: str) -> tuple:
    return (slot[:1] if slot[:1].isalpha() and len(slot) == 2 else "~" + slot, slot)


def _hex6(color: str) -> str:
    c = (color or "").lstrip("#").upper()
    return f"#{c[:6]}" if len(c) >= 6 and re.fullmatch(r"[0-9A-F]{6,8}", c) else ""


class FilamentStore:
    def __init__(self, db: Database):
        self.db = db
        with db._lock:
            db._conn.executescript(SCHEMA)

    # -- rolls -------------------------------------------------------------
    def _roll(self, row) -> dict | None:
        if row is None:
            return None
        d = {k: row[k] for k in ROLL_FIELDS}
        d["id"] = row["id"]
        d["printer_name"] = row["printer_name"] if "printer_name" in row.keys() else None
        return d

    _SELECT = ("SELECT r.*, p.name AS printer_name FROM filament_rolls r"
               " LEFT JOIN filament_printers p ON p.dev_id = r.printer_dev_id")

    def list_rolls(self) -> list[dict]:
        return [self._roll(r) for r in self.db._all(f"{self._SELECT} ORDER BY r.category, r.material, r.color_name, r.code")]

    def get_roll(self, code: str) -> dict | None:
        return self._roll(self.db._one(f"{self._SELECT} WHERE r.code = ?", (code.upper(),)))

    def rolls_where(self, sql: str, args: tuple) -> list[dict]:
        return [self._roll(r) for r in self.db._all(f"{self._SELECT} WHERE {sql}", args)]

    def create_rolls(self, count: int, user_id: int, fields: dict | None = None) -> list[dict]:
        ts, codes = now_iso(), []
        with self.db._lock:
            self.db._conn.execute("BEGIN")
            try:
                for _ in range(count):
                    while True:
                        code = new_code()
                        if self.db._conn.execute("SELECT 1 FROM filament_rolls WHERE code = ?", (code,)).fetchone() is None:
                            break
                    cols = {"code": code, "status": "label", "created_at": ts, "updated_at": ts, "updated_by": user_id,
                            **(fields or {})}
                    cur = self.db._conn.execute(
                        f"INSERT INTO filament_rolls ({', '.join(cols)}) VALUES ({', '.join('?' * len(cols))})",
                        tuple(cols.values()))
                    self.db._conn.execute(
                        "INSERT INTO filament_events (roll_id, at, user_id, kind, detail, remaining_g) VALUES (?, ?, ?, ?, ?, ?)",
                        (cur.lastrowid, ts, user_id, "created", "Label printed" if cols["status"] == "label" else "Added",
                         cols.get("remaining_g")))
                    codes.append(code)
                self.db._conn.execute("COMMIT")
            except BaseException:
                self.db._conn.execute("ROLLBACK")
                raise
        return [self.get_roll(c) for c in codes]

    def update_roll(self, code: str, fields: dict, user_id: int | None, events: list[tuple[str, str]]) -> dict:
        ts = now_iso()
        roll = self.get_roll(code)
        fields = {**fields, "updated_at": ts, "updated_by": user_id}
        with self.db._lock:
            self.db._conn.execute("BEGIN")
            try:
                cols = ", ".join(f"{k} = ?" for k in fields)
                self.db._conn.execute(f"UPDATE filament_rolls SET {cols} WHERE id = ?", (*fields.values(), roll["id"]))
                remaining = fields.get("remaining_g", roll["remaining_g"])
                for kind, detail in events:
                    self.db._conn.execute(
                        "INSERT INTO filament_events (roll_id, at, user_id, kind, detail, remaining_g) VALUES (?, ?, ?, ?, ?, ?)",
                        (roll["id"], ts, user_id, kind, detail, remaining))
                self.db._conn.execute("COMMIT")
            except BaseException:
                self.db._conn.execute("ROLLBACK")
                raise
        return self.get_roll(code)

    def delete_roll(self, code: str) -> None:
        self.db._exec("DELETE FROM filament_rolls WHERE code = ?", (code.upper(),))

    def events(self, code: str, limit: int = 100) -> list[dict]:
        rows = self.db._all(
            "SELECT e.*, u.display_name FROM filament_events e JOIN filament_rolls r ON r.id = e.roll_id"
            " LEFT JOIN users u ON u.id = e.user_id WHERE r.code = ? ORDER BY e.id DESC LIMIT ?", (code.upper(), limit))
        return [{"at": r["at"], "kind": r["kind"], "detail": r["detail"], "remaining_g": r["remaining_g"],
                 "by": r["display_name"]} for r in rows]

    # -- barcodes ----------------------------------------------------------
    def learned(self, barcode: str) -> dict | None:
        row = self.db._one("SELECT filament FROM filament_barcodes WHERE barcode = ?", (barcode,))
        return json.loads(row["filament"]) if row else None

    def learn(self, barcode: str, filament: dict, user_id: int) -> None:
        self.db._exec("INSERT INTO filament_barcodes (barcode, filament, learned_at, learned_by) VALUES (?, ?, ?, ?)"
                      " ON CONFLICT (barcode) DO UPDATE SET filament = excluded.filament,"
                      " learned_at = excluded.learned_at, learned_by = excluded.learned_by",
                      (barcode, json.dumps(filament), now_iso(), user_id))

    def spool_weight_for(self, brand: str, sku: str) -> float | None:
        """The empty-spool weight last entered for this SKU, else for this brand."""
        for sql, arg in (("sku = ?", sku), ("brand = ?", brand)):
            if arg:
                row = self.db._one(f"SELECT spool_g FROM filament_rolls WHERE {sql} AND spool_g IS NOT NULL"
                                   " ORDER BY updated_at DESC LIMIT 1", (arg,))
                if row:
                    return row["spool_g"]
        return None

    # -- printers ----------------------------------------------------------
    def list_printers(self) -> list[dict]:
        rows = self.db._all("SELECT * FROM filament_printers ORDER BY name, dev_id")
        return [{"dev_id": r["dev_id"], "name": r["name"], "model": r["model"], "trays": json.loads(r["trays"]),
                 "seen_at": r["seen_at"]} for r in rows]

    def get_printer(self, dev_id: str) -> dict | None:
        return next((p for p in self.list_printers() if p["dev_id"] == dev_id), None)

    def save_printer(self, dev_id: str, name: str, model: str, trays: list[dict], user_id: int) -> None:
        self.db._exec("INSERT INTO filament_printers (dev_id, name, model, trays, seen_at, seen_by) VALUES (?, ?, ?, ?, ?, ?)"
                      " ON CONFLICT (dev_id) DO UPDATE SET name = excluded.name, model = excluded.model,"
                      " trays = excluded.trays, seen_at = excluded.seen_at, seen_by = excluded.seen_by",
                      (dev_id, name, model, json.dumps(trays), now_iso(), user_id))


# -- request bodies -------------------------------------------------------
Text = Optional[str]


class RollPatch(BaseModel):
    status: Optional[Literal["storage", "printer", "empty"]] = None
    brand: Text = Field(default=None, max_length=64)
    material: Text = Field(default=None, max_length=64)
    category: Text = Field(default=None, max_length=32)
    color_name: Text = Field(default=None, max_length=64)
    color_hex: Text = Field(default=None, max_length=7)
    fila_id: Text = Field(default=None, max_length=32)
    bambu_code: Text = Field(default=None, max_length=16)
    sku: Text = Field(default=None, max_length=64)
    diameter: Optional[float] = Field(default=None, gt=0, lt=10)
    nominal_g: Optional[float] = Field(default=None, ge=0, le=100000)
    remaining_g: Optional[float] = Field(default=None, ge=0, le=100000)
    spool_g: Optional[float] = Field(default=None, ge=0, le=10000)
    printer_dev_id: Text = Field(default=None, max_length=64)
    ams_slot: Text = Field(default=None, max_length=8)
    location: Text = Field(default=None, max_length=128)
    notes: Text = Field(default=None, max_length=2000)
    barcode: Text = Field(default=None, max_length=256)  # a scanned barcode that names this filament


class RollNew(RollPatch):
    pass


class LabelsIn(BaseModel):
    count: int = Field(ge=1, le=MAX_LABELS)


class QrIn(BaseModel):
    codes: list[str] = Field(max_length=MAX_LABELS)


class LookupIn(BaseModel):
    text: str = Field(min_length=1, max_length=512)


class TrayIn(BaseModel):
    slot: str = Field(max_length=8)
    type: str = Field(default="", max_length=64)
    setting_id: str = Field(default="", max_length=32)
    color: str = Field(default="", max_length=16)
    remain: int = -1                     # percent the printer measured, -1 when it doesn't know
    weight: float = 0                    # the spool's nominal filament weight the printer reports, in g
    uuid: str = Field(default="", max_length=64)


class PrinterIn(BaseModel):
    dev_id: str = Field(min_length=1, max_length=64)
    name: str = Field(default="", max_length=128)
    model: str = Field(default="", max_length=64)
    trays: list[TrayIn] = Field(default_factory=list, max_length=64)


class SyncIn(BaseModel):
    printers: list[PrinterIn] = Field(max_length=100)


def _bad(status: int, detail: str) -> HTTPException:
    return HTTPException(status_code=status, detail=detail)


def _g(value: float | None) -> str:
    return "?" if value is None else f"{round(value):d} g"


def _no_uuid(uuid: str) -> bool:
    return not uuid or set(uuid) <= {"0"}


def add_routes(app: FastAPI, db: Database, current_user: Callable, public_url: Callable[[Request], str]) -> FilamentStore:
    store = FilamentStore(db)
    app.state.filaments = store
    # Open live streams (phones and the slicer's Filaments tab); each change is pushed to all of them.
    listeners: set[asyncio.Queue] = set()
    app.state.filament_listeners = listeners

    def notify(kind: str, codes: list[str] | None = None) -> None:
        for q in list(listeners):
            try:
                q.put_nowait({"type": kind, "codes": codes or []})
            except asyncio.QueueFull:
                pass  # a stalled client reloads everything when it reconnects

    @app.get("/api/filaments/stream")
    async def stream(request: Request, user: dict = Depends(current_user)):
        """Server-sent events: one message per change, so every open page refreshes at once."""
        q: asyncio.Queue = asyncio.Queue(maxsize=200)
        listeners.add(q)

        async def events():
            try:
                yield 'retry: 3000\ndata: {"type": "hello", "codes": []}\n\n'
                while not await request.is_disconnected():
                    try:
                        msg = await asyncio.wait_for(q.get(), 15)
                        yield f"data: {json.dumps(msg)}\n\n"
                    except asyncio.TimeoutError:
                        yield ": ping\n\n"
            finally:
                listeners.discard(q)

        # X-Accel-Buffering keeps nginx from holding the events back.
        return StreamingResponse(events(), media_type="text/event-stream",
                                 headers={"Cache-Control": "no-store", "X-Accel-Buffering": "no"})

    def roll_or_404(code: str) -> dict:
        roll = store.get_roll(code)
        if roll is None:
            raise _bad(404, "no roll has this label")
        return roll

    def label(request: Request, code: str) -> dict:
        url = f"{public_url(request)}/m/r/{code}"
        qr = segno.make(url, error="m")
        return {"code": code, "url": url, "svg": qr.svg_inline(scale=4, border=0, dark="#000")}

    @app.get("/api/filaments/catalog")
    async def get_catalog():
        return catalog()

    @app.get("/api/filaments/rolls")
    async def list_rolls(user: dict = Depends(current_user)):
        return store.list_rolls()

    @app.get("/api/filaments/rolls/{code}")
    async def get_roll(code: str, user: dict = Depends(current_user)):
        return {**roll_or_404(code), "events": store.events(code)}

    @app.post("/api/filaments/labels")
    async def make_labels(body: LabelsIn, request: Request, user: dict = Depends(current_user)):
        rolls = store.create_rolls(body.count, user["id"])
        notify("rolls", [r["code"] for r in rolls])
        return [label(request, r["code"]) for r in rolls]

    @app.post("/api/filaments/labels/qr")
    async def relabel(body: QrIn, request: Request, user: dict = Depends(current_user)):
        return [label(request, roll_or_404(c)["code"]) for c in body.codes]

    def apply_patch(roll: dict, body: RollPatch, user: dict) -> tuple[dict, list[tuple[str, str]]]:
        fields = body.model_dump(exclude_unset=True)
        barcode = (fields.pop("barcode", None) or "").strip()
        for key in ("brand", "material", "category", "color_name", "fila_id", "bambu_code", "sku", "printer_dev_id",
                    "ams_slot", "location", "notes"):
            if key in fields:
                fields[key] = (fields[key] or "").strip()
        if fields.get("color_hex"):
            if not _HEX_RE.match(fields["color_hex"]):
                raise _bad(400, "color_hex must look like #RRGGBB")
            fields["color_hex"] = fields["color_hex"].upper()
        if "material" in fields and not fields.get("category"):
            fields["category"] = category_of(fields["material"])
        events: list[tuple[str, str]] = []
        merged = {**roll, **fields}
        status = fields.get("status")
        if roll["status"] == "label" and status is None:
            status = fields["status"] = "storage"  # set up from its label
        if roll["status"] == "label":
            events.append(("setup", f"Set up as {merged['brand']} {merged['material']} {merged['color_name']}".strip()))
        if status == "printer":
            dev_id = merged.get("printer_dev_id") or ""
            printer = store.get_printer(dev_id) if dev_id else None
            if printer is None:
                raise _bad(400, "pick a printer the slicer has reported")
            slot = merged.get("ams_slot") or ""
            if roll["status"] != "printer" or slot != roll["ams_slot"] or dev_id != roll["printer_dev_id"]:
                if slot:  # a slot holds one roll: the one it held goes back to storage
                    for other in store.rolls_where("r.printer_dev_id = ? AND r.ams_slot = ? AND r.code != ?",
                                                   (dev_id, slot, roll["code"])):
                        store.update_roll(other["code"], {"status": "storage", "printer_dev_id": "", "ams_slot": ""},
                                          user["id"], [("unloaded", f"Replaced in {printer['name']} {slot} by {roll['code']}")])
                events.append(("loaded", f"Loaded into {printer['name']}{' ' + slot if slot else ''}"))
        elif status is not None:
            fields["printer_dev_id"], fields["ams_slot"] = "", ""
            if status != roll["status"] and roll["status"] != "label":
                events.append((status, {"storage": "Back in storage", "empty": "Marked empty"}[status]))
        if "remaining_g" in fields and fields["remaining_g"] != roll["remaining_g"]:
            fields["weighed_at"] = now_iso()
            events.append(("weighed", f"Weighed: {_g(fields['remaining_g'])}" if roll["remaining_g"] is None else
                           f"Weight {_g(roll['remaining_g'])} -> {_g(fields['remaining_g'])}"))
        if barcode and not parse_bambu(barcode) and merged.get("material"):
            store.learn(barcode, {k: merged.get(k) for k in FILAMENT_FIELDS if k != "spool_g"}, user["id"])
        if not events and fields:
            events.append(("edited", "Details changed"))
        return fields, events

    @app.patch("/api/filaments/rolls/{code}")
    async def patch_roll(code: str, body: RollPatch, user: dict = Depends(current_user)):
        roll = roll_or_404(code)
        fields, events = apply_patch(roll, body, user)
        saved = store.update_roll(roll["code"], fields, user["id"], events)
        notify("rolls", [saved["code"]])
        return saved

    @app.post("/api/filaments/rolls")
    async def add_roll(body: RollNew, user: dict = Depends(current_user)):
        """A roll without a printed label (it can get one later from the label page)."""
        roll = store.create_rolls(1, user["id"])[0]
        fields, events = apply_patch(roll, body, user)
        saved = store.update_roll(roll["code"], fields, user["id"], events)
        notify("rolls", [saved["code"]])
        return saved

    @app.delete("/api/filaments/rolls/{code}")
    async def delete_roll(code: str, user: dict = Depends(current_user)):
        roll_or_404(code)
        store.delete_roll(code)
        notify("rolls", [code.upper()])
        return {"ok": True}

    @app.post("/api/filaments/lookup")
    async def lookup(body: LookupIn, user: dict = Depends(current_user)):
        """What a scanned code is: one of our roll labels, a Bambu filament, or a barcode we don't know."""
        text = body.text.strip()
        m = re.search(r"/m/r/([A-Za-z0-9]{%d})\b" % CODE_LEN, text) or re.search(r"[?&]r=([A-Za-z0-9]{%d})\b" % CODE_LEN, text)
        code = m.group(1) if m else (text if re.fullmatch(r"[A-Za-z0-9]{%d}" % CODE_LEN, text) else None)
        if code and (roll := store.get_roll(code)) is not None:
            return {"kind": "roll", "roll": roll}
        fil = store.learned(text) or parse_bambu(BAMBU_EANS.get(text, text))
        if fil is not None:
            spool = store.spool_weight_for(fil.get("brand", ""), fil.get("sku", ""))
            return {"kind": "filament", "barcode": text, "filament": {**fil, "spool_g": spool}}
        return {"kind": "unknown", "barcode": text, "bambu": text.startswith(BAMBU_EAN_PREFIX)}

    @app.get("/api/filaments/printers")
    async def list_printers(user: dict = Depends(current_user)):
        return store.list_printers()

    @app.post("/api/filaments/printers/sync")
    async def sync_printers(body: SyncIn, user: dict = Depends(current_user)):
        """The slicer's view of its Bambu printers' AMS trays. Updates the rolls loaded in them."""
        updated: list[str] = []
        for p in body.printers:
            trays = sorted((t.model_dump() for t in p.trays), key=lambda t: slot_order(t["slot"]))
            for t in trays:
                t["color"] = _hex6(t["color"])
            name = p.name or (store.get_printer(p.dev_id) or {}).get("name") or p.dev_id
            store.save_printer(p.dev_id, name, p.model, trays, user["id"])
            updated += sync_printer(p.dev_id, name, trays, user["id"])
        notify("rolls" if updated else "printers", sorted(set(updated)))
        return {"updated": sorted(set(updated))}

    def sync_printer(dev_id: str, name: str, trays: list[dict], user_id: int) -> list[str]:
        by_slot = {t["slot"]: t for t in trays}
        loaded = [r for r in store.rolls_where("r.printer_dev_id = ?", (dev_id,)) if r["status"] == "printer"]
        taken = {r["ams_slot"] for r in loaded if r["ams_slot"]}
        updated = []
        # A roll whose RFID spool shows up in a tray is in that tray, scanned out or not.
        for t in trays:
            if _no_uuid(t["uuid"]):
                continue
            for r in store.rolls_where("r.rfid_uuid = ?", (t["uuid"],)):
                if r["status"] != "printer" or r["printer_dev_id"] != dev_id or r["ams_slot"] != t["slot"]:
                    store.update_roll(r["code"], {"status": "printer", "printer_dev_id": dev_id, "ams_slot": t["slot"]},
                                      user_id, [("loaded", f"Found in {name} {t['slot']} by the printer")])
                    loaded = [x for x in loaded if x["code"] != r["code"]] + [store.get_roll(r["code"])]
                    taken.add(t["slot"])
        for r in loaded:
            tray = by_slot.get(r["ams_slot"]) if r["ams_slot"] else None
            if tray is None and not r["ams_slot"]:
                # Not told which slot: the one tray holding this filament and colour, if only one does.
                same = [t for t in trays if t["slot"] not in taken and (
                    (r["fila_id"] and t["setting_id"] == r["fila_id"]) or
                    (r["material"] and t["type"] and t["type"].upper() in r["material"].upper())) and
                    (not r["color_hex"] or not t["color"] or t["color"].upper() == r["color_hex"].upper())]
                if len(same) == 1:
                    tray = same[0]
                    taken.add(tray["slot"])
            if tray is None:
                continue
            fields: dict[str, Any] = {"synced_at": now_iso()}
            events = []
            if tray["slot"] != r["ams_slot"]:
                fields["ams_slot"] = tray["slot"]
                events.append(("located", f"In {name} {tray['slot']}"))
            if not r["rfid_uuid"] and not _no_uuid(tray["uuid"]):
                fields["rfid_uuid"] = tray["uuid"]
            if tray["remain"] >= 0 and tray["weight"] > 0:
                grams = round(tray["remain"] * tray["weight"] / 100.0)
                if r["remaining_g"] is None or abs(grams - r["remaining_g"]) >= 1:
                    fields["remaining_g"] = grams
                    events.append(("ams", f"{name} {tray['slot']} reports {tray['remain']}% -> {grams} g"))
            if events or len(fields) > 1:
                store.update_roll(r["code"], fields, user_id, events)
                updated.append(r["code"])
            else:
                store.db._exec("UPDATE filament_rolls SET synced_at = ? WHERE code = ?", (fields["synced_at"], r["code"]))
        return updated

    return store

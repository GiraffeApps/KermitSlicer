"""SQLite storage. One connection, guarded by a lock; every call is short."""

from __future__ import annotations

import json
import os
import sqlite3
import threading
from datetime import datetime, timezone
from typing import Any

# Distinct, pleasant user colors; a user's color is picked by id.
PALETTE = [
    "#F94144", "#F3722C", "#F8961E", "#F9C74F", "#90BE6D", "#43AA8B",
    "#4D908E", "#277DA1", "#577590", "#9B5DE5", "#F15BB5", "#00BBF9",
]

ROLES = ("owner", "editor", "viewer")
TARGET_KINDS = ("printer", "model", "type")
PRESET_TYPES = ("print", "filament", "printer")

SCHEMA = """
CREATE TABLE IF NOT EXISTS users (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    username TEXT NOT NULL UNIQUE COLLATE NOCASE,
    display_name TEXT NOT NULL,
    color TEXT NOT NULL DEFAULT '',
    provider TEXT NOT NULL DEFAULT 'password',
    external_id TEXT,
    password_hash TEXT,
    created_at TEXT NOT NULL
);
CREATE UNIQUE INDEX IF NOT EXISTS users_external ON users(provider, external_id) WHERE external_id IS NOT NULL;

CREATE TABLE IF NOT EXISTS projects (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    name TEXT NOT NULL,
    description TEXT NOT NULL DEFAULT '',
    owner_id INTEGER NOT NULL REFERENCES users(id),
    file_version INTEGER NOT NULL DEFAULT 0,
    op_seq INTEGER NOT NULL DEFAULT 0,
    created_at TEXT NOT NULL,
    updated_at TEXT NOT NULL
);

CREATE TABLE IF NOT EXISTS members (
    project_id INTEGER NOT NULL REFERENCES projects(id) ON DELETE CASCADE,
    user_id INTEGER NOT NULL REFERENCES users(id),
    role TEXT NOT NULL,
    PRIMARY KEY (project_id, user_id)
);

CREATE TABLE IF NOT EXISTS printers (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    project_id INTEGER NOT NULL REFERENCES projects(id) ON DELETE CASCADE,
    name TEXT NOT NULL,
    target_kind TEXT NOT NULL DEFAULT 'printer',
    printer_preset TEXT,
    printer_model TEXT,
    printer_type TEXT,
    bed_width REAL,
    bed_depth REAL,
    bed_height REAL,
    print_host TEXT
);

CREATE TABLE IF NOT EXISTS plates (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    project_id INTEGER NOT NULL REFERENCES projects(id) ON DELETE CASCADE,
    position INTEGER NOT NULL,
    name TEXT NOT NULL DEFAULT '',
    target_kind TEXT,
    target_value TEXT,
    printer_id INTEGER REFERENCES printers(id) ON DELETE SET NULL,
    bed_width REAL,
    bed_depth REAL,
    bed_height REAL,
    printed INTEGER NOT NULL DEFAULT 0,
    printed_by INTEGER REFERENCES users(id),
    printed_at TEXT
);

CREATE TABLE IF NOT EXISTS presets (
    project_id INTEGER NOT NULL REFERENCES projects(id) ON DELETE CASCADE,
    preset_type TEXT NOT NULL,
    name TEXT NOT NULL,
    body TEXT NOT NULL,
    updated_at TEXT NOT NULL,
    PRIMARY KEY (project_id, preset_type, name)
);

CREATE TABLE IF NOT EXISTS ops (
    project_id INTEGER NOT NULL REFERENCES projects(id) ON DELETE CASCADE,
    seq INTEGER NOT NULL,
    file_version INTEGER NOT NULL,
    op TEXT NOT NULL,
    user_id INTEGER NOT NULL,
    PRIMARY KEY (project_id, seq)
);
"""

PRINTER_FIELDS = ("name", "target_kind", "printer_preset", "printer_model", "printer_type",
                  "bed_width", "bed_depth", "bed_height", "print_host")
PLATE_FIELDS = ("position", "name", "target_kind", "target_value", "printer_id",
                "bed_width", "bed_depth", "bed_height", "printed", "printed_by", "printed_at")


def now_iso() -> str:
    return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def user_json(row: sqlite3.Row | None) -> dict | None:
    if row is None:
        return None
    return {k: row[k] for k in ("id", "username", "display_name", "color", "provider", "external_id")}


def project_json(row: sqlite3.Row) -> dict:
    return {k: row[k] for k in ("id", "name", "description", "owner_id", "file_version", "created_at", "updated_at")}


def printer_json(row: sqlite3.Row) -> dict:
    return {"id": row["id"], "project_id": row["project_id"], **{k: row[k] for k in PRINTER_FIELDS}}


def plate_json(row: sqlite3.Row) -> dict:
    d = {"id": row["id"], "project_id": row["project_id"], **{k: row[k] for k in PLATE_FIELDS}}
    d["printed"] = bool(d["printed"])
    return d


class Database:
    def __init__(self, path: str):
        if path != ":memory:":
            os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
        self._conn = sqlite3.connect(path, check_same_thread=False, isolation_level=None)
        self._conn.row_factory = sqlite3.Row
        self._lock = threading.RLock()
        with self._lock:
            self._conn.execute("PRAGMA foreign_keys = ON")
            if path != ":memory:":
                self._conn.execute("PRAGMA journal_mode = WAL")
            self._conn.executescript(SCHEMA)

    def close(self) -> None:
        self._conn.close()

    # -- helpers -----------------------------------------------------------
    def _one(self, sql: str, args: tuple = ()) -> sqlite3.Row | None:
        with self._lock:
            return self._conn.execute(sql, args).fetchone()

    def _all(self, sql: str, args: tuple = ()) -> list[sqlite3.Row]:
        with self._lock:
            return self._conn.execute(sql, args).fetchall()

    def _exec(self, sql: str, args: tuple = ()) -> sqlite3.Cursor:
        with self._lock:
            return self._conn.execute(sql, args)

    def _tx(self, statements: list[tuple[str, tuple]]) -> None:
        with self._lock:
            self._conn.execute("BEGIN")
            try:
                for sql, args in statements:
                    self._conn.execute(sql, args)
                self._conn.execute("COMMIT")
            except BaseException:
                self._conn.execute("ROLLBACK")
                raise

    # -- users -------------------------------------------------------------
    def create_user(self, username: str, display_name: str, password_hash: str | None,
                    provider: str = "password", external_id: str | None = None) -> dict:
        with self._lock:
            cur = self._conn.execute(
                "INSERT INTO users (username, display_name, provider, external_id, password_hash, created_at)"
                " VALUES (?, ?, ?, ?, ?, ?)",
                (username, display_name, provider, external_id, password_hash, now_iso()))
            uid = cur.lastrowid
            self._conn.execute("UPDATE users SET color = ? WHERE id = ?", (PALETTE[(uid - 1) % len(PALETTE)], uid))
        return self.get_user(uid)

    def get_user(self, user_id: int) -> dict | None:
        return user_json(self._one("SELECT * FROM users WHERE id = ?", (user_id,)))

    def get_user_row_by_name(self, username: str) -> sqlite3.Row | None:
        return self._one("SELECT * FROM users WHERE username = ?", (username,))

    def get_user_by_external(self, provider: str, external_id: str) -> dict | None:
        return user_json(self._one("SELECT * FROM users WHERE provider = ? AND external_id = ?", (provider, external_id)))

    def update_user_display_name(self, user_id: int, display_name: str) -> dict:
        self._exec("UPDATE users SET display_name = ? WHERE id = ?", (display_name, user_id))
        return self.get_user(user_id)

    def username_taken(self, username: str) -> bool:
        return self._one("SELECT 1 FROM users WHERE username = ?", (username,)) is not None

    # -- projects ----------------------------------------------------------
    def create_project(self, owner_id: int, name: str, description: str) -> dict:
        ts = now_iso()
        with self._lock:
            self._conn.execute("BEGIN")
            try:
                cur = self._conn.execute(
                    "INSERT INTO projects (name, description, owner_id, created_at, updated_at) VALUES (?, ?, ?, ?, ?)",
                    (name, description, owner_id, ts, ts))
                pid = cur.lastrowid
                self._conn.execute("INSERT INTO members (project_id, user_id, role) VALUES (?, ?, 'owner')", (pid, owner_id))
                self._conn.execute("COMMIT")
            except BaseException:
                self._conn.execute("ROLLBACK")
                raise
        return self.get_project(pid)

    def get_project(self, project_id: int) -> dict | None:
        row = self._one("SELECT * FROM projects WHERE id = ?", (project_id,))
        return project_json(row) if row else None

    def list_projects_for_user(self, user_id: int) -> list[dict]:
        rows = self._all(
            "SELECT p.*, m.role FROM projects p JOIN members m ON m.project_id = p.id"
            " WHERE m.user_id = ? ORDER BY p.updated_at DESC, p.id DESC", (user_id,))
        return [{**project_json(r), "role": r["role"]} for r in rows]

    def update_project(self, project_id: int, fields: dict) -> dict:
        if fields:
            cols = ", ".join(f"{k} = ?" for k in fields)
            self._exec(f"UPDATE projects SET {cols}, updated_at = ? WHERE id = ?",
                       (*fields.values(), now_iso(), project_id))
        return self.get_project(project_id)

    def touch_project(self, project_id: int) -> None:
        self._exec("UPDATE projects SET updated_at = ? WHERE id = ?", (now_iso(), project_id))

    def delete_project(self, project_id: int) -> None:
        self._exec("DELETE FROM projects WHERE id = ?", (project_id,))

    # -- members -----------------------------------------------------------
    def get_role(self, project_id: int, user_id: int) -> str | None:
        row = self._one("SELECT role FROM members WHERE project_id = ? AND user_id = ?", (project_id, user_id))
        return row["role"] if row else None

    def list_members(self, project_id: int) -> list[dict]:
        rows = self._all(
            "SELECT m.project_id, m.user_id, m.role, u.* FROM members m JOIN users u ON u.id = m.user_id"
            " WHERE m.project_id = ? ORDER BY CASE m.role WHEN 'owner' THEN 0 WHEN 'editor' THEN 1 ELSE 2 END, u.username",
            (project_id,))
        return [{"project_id": r["project_id"], "user_id": r["user_id"], "role": r["role"], "user": user_json(r)} for r in rows]

    def set_member(self, project_id: int, user_id: int, role: str) -> None:
        self._exec("INSERT INTO members (project_id, user_id, role) VALUES (?, ?, ?)"
                   " ON CONFLICT (project_id, user_id) DO UPDATE SET role = excluded.role", (project_id, user_id, role))

    def remove_member(self, project_id: int, user_id: int) -> None:
        self._exec("DELETE FROM members WHERE project_id = ? AND user_id = ?", (project_id, user_id))

    # -- printers ----------------------------------------------------------
    def list_printers(self, project_id: int) -> list[dict]:
        return [printer_json(r) for r in self._all("SELECT * FROM printers WHERE project_id = ? ORDER BY id", (project_id,))]

    def get_printer(self, project_id: int, printer_id: int) -> dict | None:
        row = self._one("SELECT * FROM printers WHERE project_id = ? AND id = ?", (project_id, printer_id))
        return printer_json(row) if row else None

    def create_printer(self, project_id: int, fields: dict) -> dict:
        cols = ["project_id", *fields]
        cur = self._exec(f"INSERT INTO printers ({', '.join(cols)}) VALUES ({', '.join('?' for _ in cols)})",
                         (project_id, *fields.values()))
        return self.get_printer(project_id, cur.lastrowid)

    def update_printer(self, project_id: int, printer_id: int, fields: dict) -> dict:
        if fields:
            cols = ", ".join(f"{k} = ?" for k in fields)
            self._exec(f"UPDATE printers SET {cols} WHERE project_id = ? AND id = ?", (*fields.values(), project_id, printer_id))
        return self.get_printer(project_id, printer_id)

    def delete_printer(self, project_id: int, printer_id: int) -> None:
        self._exec("DELETE FROM printers WHERE project_id = ? AND id = ?", (project_id, printer_id))

    # -- plates ------------------------------------------------------------
    def list_plates(self, project_id: int) -> list[dict]:
        return [plate_json(r) for r in self._all("SELECT * FROM plates WHERE project_id = ? ORDER BY position, id", (project_id,))]

    def get_plate(self, project_id: int, plate_id: int) -> dict | None:
        row = self._one("SELECT * FROM plates WHERE project_id = ? AND id = ?", (project_id, plate_id))
        return plate_json(row) if row else None

    def next_plate_position(self, project_id: int) -> int:
        row = self._one("SELECT MAX(position) AS m FROM plates WHERE project_id = ?", (project_id,))
        return 0 if row["m"] is None else row["m"] + 1

    def create_plate(self, project_id: int, fields: dict) -> dict:
        cols = ["project_id", *fields]
        cur = self._exec(f"INSERT INTO plates ({', '.join(cols)}) VALUES ({', '.join('?' for _ in cols)})",
                         (project_id, *fields.values()))
        return self.get_plate(project_id, cur.lastrowid)

    def update_plate(self, project_id: int, plate_id: int, fields: dict) -> dict:
        if fields:
            cols = ", ".join(f"{k} = ?" for k in fields)
            self._exec(f"UPDATE plates SET {cols} WHERE project_id = ? AND id = ?", (*fields.values(), project_id, plate_id))
        return self.get_plate(project_id, plate_id)

    def delete_plate(self, project_id: int, plate_id: int) -> None:
        self._exec("DELETE FROM plates WHERE project_id = ? AND id = ?", (project_id, plate_id))

    # -- presets -----------------------------------------------------------
    def list_presets(self, project_id: int) -> list[dict]:
        rows = self._all("SELECT preset_type, name, updated_at FROM presets WHERE project_id = ? ORDER BY preset_type, name",
                         (project_id,))
        return [dict(r) for r in rows]

    def get_preset(self, project_id: int, preset_type: str, name: str) -> str | None:
        row = self._one("SELECT body FROM presets WHERE project_id = ? AND preset_type = ? AND name = ?",
                        (project_id, preset_type, name))
        return row["body"] if row else None

    def put_preset(self, project_id: int, preset_type: str, name: str, body: str) -> dict:
        ts = now_iso()
        self._exec("INSERT INTO presets (project_id, preset_type, name, body, updated_at) VALUES (?, ?, ?, ?, ?)"
                   " ON CONFLICT (project_id, preset_type, name) DO UPDATE SET body = excluded.body, updated_at = excluded.updated_at",
                   (project_id, preset_type, name, body, ts))
        return {"preset_type": preset_type, "name": name, "updated_at": ts}

    def delete_preset(self, project_id: int, preset_type: str, name: str) -> bool:
        cur = self._exec("DELETE FROM presets WHERE project_id = ? AND preset_type = ? AND name = ?",
                         (project_id, preset_type, name))
        return cur.rowcount > 0

    # -- file version and op log -----------------------------------------
    def bump_file_version(self, project_id: int) -> int:
        """Increments the file version and clears the op log, atomically."""
        self._tx([
            ("UPDATE projects SET file_version = file_version + 1, updated_at = ? WHERE id = ?", (now_iso(), project_id)),
            ("DELETE FROM ops WHERE project_id = ?", (project_id,)),
        ])
        return self.get_project(project_id)["file_version"]

    def load_ops(self, project_id: int) -> tuple[int, list[dict]]:
        """Returns (last seq, ops of the current file version)."""
        row = self._one("SELECT op_seq, file_version FROM projects WHERE id = ?", (project_id,))
        if row is None:
            return 0, []
        rows = self._all("SELECT seq, file_version, op, user_id FROM ops WHERE project_id = ? AND file_version = ? ORDER BY seq",
                         (project_id, row["file_version"]))
        return row["op_seq"], [{"seq": r["seq"], "user_id": r["user_id"], "file_version": r["file_version"],
                                "op": json.loads(r["op"])} for r in rows]

    def append_op(self, project_id: int, seq: int, file_version: int, op: Any, user_id: int) -> None:
        self._tx([
            ("INSERT INTO ops (project_id, seq, file_version, op, user_id) VALUES (?, ?, ?, ?, ?)",
             (project_id, seq, file_version, json.dumps(op, separators=(",", ":")), user_id)),
            ("UPDATE projects SET op_seq = ? WHERE id = ?", (seq, project_id)),
        ])

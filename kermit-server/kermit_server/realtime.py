"""Realtime rooms: presence relay and the per-project op log.

Everything here runs on the event loop. State changes (accepting an op, joining, leaving) happen
without an await in between, so each one is atomic with respect to the others. Outgoing frames go
through a bounded per-session queue drained by a writer task, so a slow client never stalls the room;
a client whose queue overflows is dropped.
"""

from __future__ import annotations

import asyncio
import json
import math
import secrets
from dataclasses import dataclass, field
from typing import Any

from starlette.websockets import WebSocket

from .db import Database

SEND_QUEUE = 1024
MAX_SELECTION = 100_000
MAX_NAME = 1024
MAX_PREVIEW_OBJECTS = 64
CONFIG_SCOPES = ("print", "printer", "filament")

CLOSE_POLICY = 1008     # malformed frames
CLOSE_TOO_BIG = 1009    # frame over the size limit
CLOSE_TRY_LATER = 1013  # send queue overflow
CLOSE_IDLE = 4408       # no frame within the idle timeout
CLOSE_BAD_TOKEN = 4401
CLOSE_NOT_MEMBER = 4403
CLOSE_NO_PROJECT = 4404


def _dumps(obj: Any) -> str:
    return json.dumps(obj, separators=(",", ":"))


def _is_int(v) -> bool:
    return isinstance(v, int) and not isinstance(v, bool)


def _is_num(v) -> bool:
    return (isinstance(v, (int, float)) and not isinstance(v, bool)) and math.isfinite(v)


def _is_object_index(v) -> bool:
    return _is_int(v) and v >= 0


def _is_values(v) -> bool:
    return isinstance(v, dict) and len(v) > 0 and all(isinstance(k, str) and isinstance(x, str) for k, x in v.items())


def _is_instances(v) -> bool:
    return (isinstance(v, list) and len(v) > 0
            and all(isinstance(m, list) and len(m) == 16 and all(_is_num(x) for x in m) for m in v))


def validate_preview(objects) -> list[dict] | None:
    """Returns a preview frame's objects reduced to their known fields, or None when the shape is invalid."""
    if not (isinstance(objects, list) and len(objects) <= MAX_PREVIEW_OBJECTS):
        return None
    out = []
    for o in objects:
        if not (isinstance(o, dict) and _is_object_index(o.get("object")) and _is_instances(o.get("instances"))):
            return None
        out.append({"object": o["object"], "instances": o["instances"]})
    return out


def validate_op(op) -> dict | None:
    """Returns the op reduced to its known fields, or None when its shape is invalid."""
    if not isinstance(op, dict):
        return None
    kind = op.get("kind")
    if kind == "transform":
        if _is_object_index(op.get("object")) and _is_instances(op.get("instances")):
            return {"kind": kind, "object": op["object"], "instances": op["instances"]}
    elif kind == "config":
        if op.get("scope") in CONFIG_SCOPES and _is_values(op.get("values")):
            out = {"kind": kind, "scope": op["scope"], "values": op["values"]}
            # The printer preset the values belong to: a project's plates can use different printers.
            printer = op.get("printer")
            if isinstance(printer, str) and len(printer) <= MAX_NAME:
                out["printer"] = printer
            return out
    elif kind == "object_config":
        if _is_object_index(op.get("object")) and _is_values(op.get("values")):
            return {"kind": kind, "object": op["object"], "values": op["values"]}
    elif kind == "rename":
        name = op.get("name")
        if _is_object_index(op.get("object")) and isinstance(name, str) and len(name) <= MAX_NAME:
            return {"kind": kind, "object": op["object"], "name": name}
    return None


class _Close:
    def __init__(self, code: int):
        self.code = code


@dataclass(eq=False)
class Session:
    ws: WebSocket
    session_id: str
    user: dict
    role: str
    cursor: dict | None = None
    selection: list[int] = field(default_factory=list)
    client: str | None = None
    queue: asyncio.Queue = field(default_factory=lambda: asyncio.Queue(SEND_QUEUE))
    writer: asyncio.Task | None = None
    closing: bool = False
    # Set once the server has closed the socket, which ends the read loop without waiting for the client.
    closed: asyncio.Event = field(default_factory=asyncio.Event)

    def peer(self) -> dict:
        return {"session_id": self.session_id, "user": self.user, "cursor": self.cursor, "selection": self.selection}

    def send(self, frame: str | dict) -> None:
        if self.closing:
            return
        try:
            self.queue.put_nowait(frame if isinstance(frame, str) else _dumps(frame))
        except asyncio.QueueFull:
            self._abort(CLOSE_TRY_LATER)

    def close(self, code: int) -> None:
        if self.closing:
            return
        self.closing = True
        try:
            self.queue.put_nowait(_Close(code))
        except asyncio.QueueFull:
            self._abort(code)

    def _abort(self, code: int) -> None:
        self.closing = True
        if self.writer:
            self.writer.cancel()
        asyncio.get_running_loop().create_task(self._safe_close(code))

    async def _safe_close(self, code: int) -> None:
        try:
            await self.ws.close(code)
        except Exception:
            pass
        self.closed.set()

    async def run_writer(self) -> None:
        try:
            while True:
                item = await self.queue.get()
                if isinstance(item, _Close):
                    await self._safe_close(item.code)
                    return
                await self.ws.send_text(item)
        except asyncio.CancelledError:
            raise
        except Exception:
            self.closing = True
            self.closed.set()

    async def receive(self, timeout: float) -> dict | None:
        """Next ASGI message, None once the server closed the socket; raises TimeoutError when idle."""
        recv = asyncio.ensure_future(self.ws.receive())
        closed = asyncio.ensure_future(self.closed.wait())
        try:
            done, _ = await asyncio.wait({recv, closed}, timeout=timeout, return_when=asyncio.FIRST_COMPLETED)
        finally:
            closed.cancel()
            if not recv.done():
                recv.cancel()
        if recv in done:
            return recv.result()
        if closed in done:
            return None
        raise asyncio.TimeoutError


@dataclass(eq=False)
class Room:
    project_id: int
    file_version: int
    seq: int
    ops: list[dict]
    sessions: dict[str, Session] = field(default_factory=dict)


class Hub:
    def __init__(self, db: Database, idle_seconds: float, max_frame: int):
        self.db = db
        self.idle_seconds = idle_seconds
        self.max_frame = max_frame
        self.rooms: dict[int, Room] = {}

    # -- rooms -------------------------------------------------------------
    def _room(self, project_id: int) -> Room:
        room = self.rooms.get(project_id)
        if room is None:
            project = self.db.get_project(project_id)
            seq, ops = self.db.load_ops(project_id)
            room = Room(project_id, project["file_version"] if project else 0, seq, ops)
            self.rooms[project_id] = room
        return room

    def broadcast(self, project_id: int, frame: dict, exclude: Session | None = None) -> None:
        room = self.rooms.get(project_id)
        if not room:
            return
        text = _dumps(frame)
        for s in list(room.sessions.values()):
            if s is not exclude:
                s.send(text)

    def meta(self, project_id: int, kind: str, data: Any) -> None:
        self.broadcast(project_id, {"type": "meta", "kind": kind, "data": data})

    def file_replaced(self, project_id: int, version: int, updated_by: int) -> None:
        """Called after a new project file was stored: resets the op log and tells the room."""
        room = self.rooms.get(project_id)
        if room:
            room.file_version = version
            room.ops = []
        self.meta(project_id, "file", {"version": version, "updated_by": updated_by})

    def set_role(self, project_id: int, user_id: int, role: str) -> None:
        room = self.rooms.get(project_id)
        for s in (room.sessions.values() if room else ()):
            if s.user["id"] == user_id:
                s.role = role

    def kick_user(self, project_id: int, user_id: int, code: int = CLOSE_NOT_MEMBER) -> None:
        room = self.rooms.get(project_id)
        for s in list(room.sessions.values()) if room else ():
            if s.user["id"] == user_id:
                s.close(code)

    def close_room(self, project_id: int, code: int = CLOSE_NO_PROJECT) -> None:
        room = self.rooms.get(project_id)
        for s in list(room.sessions.values()) if room else ():
            s.close(code)

    # -- a connection ------------------------------------------------------
    async def serve(self, ws: WebSocket, project_id: int, user: dict, role: str) -> None:
        room = self._room(project_id)
        session_id = secrets.token_urlsafe(6)
        while session_id in room.sessions:
            session_id = secrets.token_urlsafe(6)
        session = Session(ws=ws, session_id=session_id, user=user, role=role)
        session.writer = asyncio.get_running_loop().create_task(session.run_writer())
        session.send({
            "type": "welcome",
            "you": {"session_id": session_id, "user": user},
            "peers": [s.peer() for s in room.sessions.values()],
            "file_version": room.file_version,
            "seq": room.seq,
            "state": list(room.ops),
        })
        room.sessions[session_id] = session
        self.broadcast(project_id, {"type": "peer_join", "peer": session.peer()}, exclude=session)
        try:
            await self._read_loop(room, session)
        finally:
            room.sessions.pop(session_id, None)
            self.broadcast(project_id, {"type": "peer_leave", "session_id": session_id})
            if not room.sessions and self.rooms.get(project_id) is room:
                del self.rooms[project_id]
            session.close(1000)
            try:
                await asyncio.wait_for(session.writer, timeout=5)
            except (asyncio.TimeoutError, asyncio.CancelledError, Exception):
                session.writer.cancel()

    async def _read_loop(self, room: Room, session: Session) -> None:
        while not session.closing:
            try:
                message = await session.receive(self.idle_seconds)
            except asyncio.TimeoutError:
                session.close(CLOSE_IDLE)
                return
            except Exception:
                return
            if message is None or message["type"] == "websocket.disconnect":
                return
            text = message.get("text")
            if text is None:
                data = message.get("bytes") or b""
                if len(data) > self.max_frame:
                    session.close(CLOSE_TOO_BIG)
                    return
                try:
                    text = data.decode()
                except UnicodeDecodeError:
                    session.close(CLOSE_POLICY)
                    return
            if len(text) > self.max_frame:
                session.close(CLOSE_TOO_BIG)
                return
            try:
                frame = json.loads(text)
            except ValueError:
                session.close(CLOSE_POLICY)
                return
            if not isinstance(frame, dict) or not self._handle(room, session, frame):
                session.close(CLOSE_POLICY)
                return

    def _handle(self, room: Room, session: Session, frame: dict) -> bool:
        """Handles one client frame. Returns False when the client broke the protocol."""
        kind = frame.get("type")
        if kind == "ping":
            session.send({"type": "pong"})
        elif kind == "hello":
            client = frame.get("client")
            session.client = client[:128] if isinstance(client, str) else None
        elif kind == "cursor":
            pos, plate = frame.get("pos"), frame.get("plate")
            if pos is not None and not (isinstance(pos, list) and len(pos) == 3 and all(_is_num(x) for x in pos)):
                return False
            if plate is not None and not _is_int(plate):
                return False
            session.cursor = {"pos": pos, "plate": plate}
            self.broadcast(room.project_id, {"type": "cursor", "session_id": session.session_id, "pos": pos, "plate": plate},
                           exclude=session)
        elif kind == "selection":
            objects = frame.get("objects")
            if not (isinstance(objects, list) and len(objects) <= MAX_SELECTION and all(_is_object_index(o) for o in objects)):
                return False
            session.selection = objects
            self.broadcast(room.project_id, {"type": "selection", "session_id": session.session_id, "objects": objects},
                           exclude=session)
        elif kind == "preview" and session.role != "viewer":
            # Live transforms during a drag: relayed, never stored. The finished drag arrives as an op.
            # Viewers' previews fall through to the unknown-frame case and are ignored.
            objects = validate_preview(frame.get("objects"))
            if objects is None:
                return False
            self.broadcast(room.project_id, {"type": "preview", "session_id": session.session_id,
                                             "file_version": room.file_version, "objects": objects}, exclude=session)
        elif kind == "op":
            self._handle_op(room, session, frame)
        # Unknown frame types are ignored so newer clients can talk to this server.
        return True

    def _handle_op(self, room: Room, session: Session, frame: dict) -> None:
        client_seq = frame.get("client_seq")
        if not _is_int(client_seq):
            client_seq = None

        def nack(reason: str) -> None:
            session.send({"type": "nack", "client_seq": client_seq, "reason": reason})

        if session.role == "viewer":
            return nack("forbidden: viewers cannot edit")
        if client_seq is None:
            return nack("invalid op: client_seq must be an integer")
        op = validate_op(frame.get("op"))
        if op is None:
            return nack("invalid op")
        if frame.get("file_version") != room.file_version:
            return nack("stale file_version")
        seq = room.seq + 1
        user_id = session.user["id"]
        self.db.append_op(room.project_id, seq, room.file_version, op, user_id)
        room.seq = seq
        room.ops.append({"seq": seq, "user_id": user_id, "file_version": room.file_version, "op": op})
        session.send({"type": "ack", "client_seq": client_seq, "seq": seq})
        self.broadcast(room.project_id, {"type": "op", "seq": seq, "session_id": session.session_id, "user_id": user_id,
                                         "file_version": room.file_version, "op": op}, exclude=session)

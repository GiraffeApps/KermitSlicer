"""HTTP API and WebSocket endpoint. Build the app with create_app()."""

from __future__ import annotations

import html
import json
import os
import re
import secrets
import sqlite3
import time
from contextlib import asynccontextmanager
from typing import Literal, Optional
from urllib.parse import parse_qs

from fastapi import Depends, FastAPI, HTTPException, Request, WebSocket
from fastapi.exceptions import RequestValidationError
from fastapi.responses import FileResponse, HTMLResponse, JSONResponse, RedirectResponse, Response
from pydantic import BaseModel, Field
from starlette.concurrency import run_in_threadpool

from . import __version__, filaments, printsphere, sso, updates
from .auth import (MIN_PASSWORD, LoginLimiter, check_password, hash_password, make_token, token_user_id,
                   valid_username)
from .config import Settings
from .db import PRESET_TYPES, Database, now_iso
from .realtime import CLOSE_BAD_TOKEN, CLOSE_NO_PROJECT, CLOSE_NOT_MEMBER, Hub

EDIT_ROLES = ("owner", "editor")
ANY_ROLE = ("owner", "editor", "viewer")
MAX_PRESET_BYTES = 4 * 1024 * 1024
BED_FIELDS = ("bed_width", "bed_depth", "bed_height")
PS_START_KEY = "printsphere-start"
# A dummy hash so unknown usernames take as long to reject as wrong passwords.
_DUMMY_HASH = hash_password(secrets.token_hex(8))

Name = Field(min_length=1, max_length=128)
OptText = Optional[str]


class RegisterIn(BaseModel):
    username: str
    password: str
    display_name: Optional[str] = Field(default=None, max_length=64)


class LoginIn(BaseModel):
    username: str
    password: str


class PollIn(BaseModel):
    login_id: str = Field(max_length=128)
    poll_secret: str = Field(max_length=128)


class ProjectIn(BaseModel):
    name: str = Name
    description: str = Field(default="", max_length=4096)


class ProjectPatch(BaseModel):
    name: Optional[str] = Field(default=None, min_length=1, max_length=128)
    description: Optional[str] = Field(default=None, max_length=4096)


class MemberIn(BaseModel):
    username: str
    role: Literal["editor", "viewer"]


class PrinterIn(BaseModel):
    name: str = Name
    target_kind: Literal["printer", "model", "type"] = "printer"
    printer_preset: OptText = None
    printer_model: OptText = None
    printer_type: OptText = None
    bed_width: Optional[float] = Field(default=None, gt=0)
    bed_depth: Optional[float] = Field(default=None, gt=0)
    bed_height: Optional[float] = Field(default=None, ge=0)
    print_host: OptText = None


class PrinterPatch(PrinterIn):
    name: Optional[str] = Field(default=None, min_length=1, max_length=128)
    target_kind: Optional[Literal["printer", "model", "type"]] = None


class PlateIn(BaseModel):
    name: Optional[str] = Field(default=None, max_length=128)
    position: Optional[int] = Field(default=None, ge=0)
    target_kind: Optional[Literal["printer", "model", "type"]] = None
    target_value: OptText = None
    printer_id: Optional[int] = None
    bed_width: Optional[float] = Field(default=None, gt=0)
    bed_depth: Optional[float] = Field(default=None, gt=0)
    bed_height: Optional[float] = Field(default=None, ge=0)


class PlatePatch(PlateIn):
    printed: Optional[bool] = None


def _bad(status: int, detail: str) -> HTTPException:
    return HTTPException(status_code=status, detail=detail)


def _page(title: str, message: str, status: int) -> HTMLResponse:
    """A small self-contained page for the browser tab of a PrintSphere sign-in."""
    title, message = html.escape(title), html.escape(message)
    return HTMLResponse(status_code=status, headers={"Cache-Control": "no-store"}, content=(
        "<!DOCTYPE html><html lang=\"en\"><head><meta charset=\"utf-8\">"
        "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">"
        f"<title>{title} - KermitSlicer</title><style>body{{font-family:system-ui,sans-serif;max-width:32rem;"
        "margin:15vh auto;padding:0 1rem;color:#1d2a1d}h1{font-size:1.4rem}</style></head>"
        f"<body><h1>{title}</h1><p>{message}</p></body></html>"))


def _confirm_page(title: str, lines: list[str], action: str, nonce: str, button: str) -> HTMLResponse:
    """A page with a single confirm button that POSTs `nonce` to `action`."""
    body = "".join(f"<p>{html.escape(line)}</p>" for line in lines)
    page = _page(title, "", 200).body.decode().replace("<p></p>", body + (
        f"<form method=\"post\" action=\"{html.escape(action)}\">"
        f"<input type=\"hidden\" name=\"nonce\" value=\"{html.escape(nonce)}\">"
        f"<button type=\"submit\" style=\"font-size:1rem;padding:.5rem 1.5rem\">{html.escape(button)}</button></form>"))
    return HTMLResponse(page, headers={"Cache-Control": "no-store", "X-Frame-Options": "DENY"})


def _sanitize_username(name: str) -> str:
    name = re.sub(r"[^A-Za-z0-9_.-]", "_", name.split("@")[0] if "@" in name else name)[:32]
    return name if len(name) >= 3 else (name + "___")[:3]


def create_app(settings: Settings | None = None) -> FastAPI:
    settings = settings or Settings.from_env()
    os.makedirs(settings.data_dir, exist_ok=True)
    db = Database(settings.db_path)
    hub = Hub(db, settings.ws_idle_seconds, settings.ws_max_frame)
    limiter = LoginLimiter(settings.login_max_failures, settings.login_window_seconds)
    # Counts PrintSphere sign-in starts per client address (every start counts, not only failures).
    start_limiter = LoginLimiter(settings.printsphere_start_max, settings.login_window_seconds)
    pending_logins = printsphere.PendingLogins()
    web_sessions: dict[str, tuple[float, int]] = {}  # SSO cookie -> (expiry, user id)

    @asynccontextmanager
    async def lifespan(_app: FastAPI):
        yield
        db.close()

    app = FastAPI(title="kermit-server", version=__version__, lifespan=lifespan)
    app.state.settings, app.state.db, app.state.hub, app.state.limiter = settings, db, hub, limiter
    app.state.pending_logins = pending_logins
    app.state.printsphere_transport = None  # tests put an httpx transport here to stand in for PrintSphere
    app.state.sso_transport = None          # and here for the SSO dashboard

    @app.exception_handler(RequestValidationError)
    async def _validation_error(_request: Request, exc: RequestValidationError):
        parts = []
        for err in exc.errors():
            loc = ".".join(str(p) for p in err.get("loc", ()) if p != "body")
            parts.append(f"{loc}: {err.get('msg')}" if loc else str(err.get("msg")))
        return JSONResponse(status_code=422, content={"detail": "; ".join(parts) or "invalid request"})

    # -- helpers -----------------------------------------------------------
    async def current_user(request: Request) -> dict:
        header = request.headers.get("authorization", "")
        token = header[7:].strip() if header.lower().startswith("bearer ") else None
        uid = token_user_id(token, settings.jwt_secret)
        user = db.get_user(uid) if uid is not None else None
        if user is None and token is None:
            user = await web_user(request)
        if user is None:
            raise HTTPException(401, "not authenticated", headers={"WWW-Authenticate": "Bearer"})
        return user

    async def web_user(request: Request) -> dict | None:
        """The user of a page on this server (the phone site) signed in to the office SSO. Only requests
        that carry X-Kermit-Web count: a page elsewhere cannot add that header to a cross-site request
        without a CORS preflight, which this server never allows, so the cookie can't be used to forge one."""
        config = sso.SsoConfig.from_env()
        if config is None or request.headers.get("x-kermit-web") != "1":
            return None
        token = request.cookies.get(config.cookie, "")
        if not token:
            return None
        cached = web_sessions.get(token)
        if cached is not None and cached[0] > time.monotonic():
            return db.get_user(cached[1])
        try:
            sso_user = await sso.verify(config, token, transport=app.state.sso_transport)
        except sso.SsoError as e:
            raise _bad(502, str(e))
        if sso_user is None or not config.allows(sso_user.email):
            return None
        user = link_sso_user(sso_user)
        if len(web_sessions) > 1000:
            web_sessions.clear()
        web_sessions[token] = (time.monotonic() + 60, user["id"])
        return user

    def public_url(request: Request) -> str:
        configured = os.environ.get("KERMIT_PUBLIC_URL", "").strip().rstrip("/")
        return configured or str(request.base_url).rstrip("/")

    def require(project_id: int, user: dict, roles: tuple[str, ...]) -> str:
        if db.get_project(project_id) is None:
            raise _bad(404, "project not found")
        role = db.get_role(project_id, user["id"])
        if role is None:
            raise _bad(403, "not a member of this project")
        if role not in roles:
            raise _bad(403, f"role '{role}' cannot do this")
        return role

    def auth_result(user: dict) -> dict:
        return {"token": make_token(user["id"], settings.jwt_secret, settings.token_days), "user": user}

    def client_ip(request: Request) -> str:
        return request.client.host if request.client else "unknown"

    def file_path(project_id: int) -> str:
        return os.path.join(settings.data_dir, f"project-{project_id}.3mf")

    def changed(project_id: int, kind: str, data) -> None:
        db.touch_project(project_id)
        hub.meta(project_id, kind, data)

    # -- service -----------------------------------------------------------
    @app.get("/api/health")
    async def health():
        return {"ok": True, "version": __version__}

    @app.get("/api/auth/providers")
    async def providers():
        sso_config = sso.SsoConfig.from_env()
        return {"password": settings.allow_password_login,
                "printsphere": {"enabled": printsphere.enabled(), "name": "PrintSphere"},
                "sso": {"enabled": sso_config is not None, "name": sso_config.name if sso_config else ""}}

    # -- slicer updates (no sign-in: the slicer checks before anyone signs in) --
    @app.get("/api/updates/{platform}")
    async def update_manifest(platform: str):
        data = updates.manifest(settings.updates_dir, platform)
        if data is None:
            raise _bad(404, "no update published for this platform")
        return {**data, "url": f"/api/updates/{platform}/files/{data['file']}"}

    @app.get("/api/updates/{platform}/latest")
    async def update_latest(platform: str):
        """The current installer under a link that stays the same across releases, for sharing."""
        data = updates.manifest(settings.updates_dir, platform)
        if data is None:
            raise _bad(404, "no update published for this platform")
        return FileResponse(os.path.join(settings.updates_dir, platform, data["file"]),
                            media_type="application/octet-stream", filename=data["file"],
                            headers={"Cache-Control": "no-store"})

    @app.get("/api/updates/{platform}/files/{file_name}")
    async def update_file(platform: str, file_name: str):
        path = updates.installer_path(settings.updates_dir, platform, file_name)
        if path is None:
            raise _bad(404, "no such installer")
        return FileResponse(path, media_type="application/octet-stream", filename=file_name)

    @app.post("/api/auth/register")
    async def register(body: RegisterIn):
        if not settings.allow_registration or not settings.allow_password_login:
            raise _bad(403, "registration is disabled")
        if not valid_username(body.username):
            raise _bad(400, "username must be 3-32 characters of letters, digits, '_', '.' or '-'")
        if len(body.password) < MIN_PASSWORD:
            raise _bad(400, f"password must be at least {MIN_PASSWORD} characters")
        if db.username_taken(body.username):
            raise _bad(409, "username is taken")
        pw_hash = await run_in_threadpool(hash_password, body.password)
        try:
            user = db.create_user(body.username, (body.display_name or "").strip() or body.username, pw_hash)
        except sqlite3.IntegrityError:
            raise _bad(409, "username is taken")
        return auth_result(user)

    @app.post("/api/auth/login")
    async def login(body: LoginIn, request: Request):
        if not settings.allow_password_login:
            raise _bad(403, "password sign-in is disabled; use single sign-on")
        ip = client_ip(request)
        if limiter.blocked(body.username, ip):
            raise _bad(429, "too many failed logins, try again later")
        row = db.get_user_row_by_name(body.username)
        ok = await run_in_threadpool(check_password, body.password, row["password_hash"] if row else _DUMMY_HASH)
        if not row or not ok or not row["password_hash"]:
            limiter.failed(body.username, ip)
            raise _bad(401, "invalid username or password")
        limiter.succeeded(body.username, ip)
        return auth_result(db.get_user(row["id"]))

    # -- PrintSphere sign-in ------------------------------------------------
    # The slicer starts a sign-in, opens `url` in the user's browser and polls for the result. The
    # browser goes through /go (which ties the sign-in to that browser with a cookie) to PrintSphere
    # and back to /callback, where kermit-server exchanges the code and mints the kermit token.
    def printsphere_config() -> printsphere.PrintSphereConfig:
        config = printsphere.PrintSphereConfig.from_env()
        if config is None:
            raise _bad(404, "PrintSphere login is not enabled")
        return config

    def browser_cookie(login_id: str) -> str:
        return f"kermit_ps_{login_id}"

    @app.post("/api/auth/printsphere/start")
    async def printsphere_start(request: Request):
        config = printsphere_config()
        login = start_login(request)
        return {"login_id": login.login_id, "poll_secret": login.poll_secret,
                "url": f"{config.public_url}/api/auth/printsphere/go/{login.login_id}",
                "expires_in": int(pending_logins.ttl)}

    @app.get("/api/auth/printsphere/go/{login_id}")
    async def printsphere_go(login_id: str):
        config = printsphere_config()
        login = pending_logins.get(login_id)
        if login is None:
            return _page("Sign-in expired", "This sign-in link has expired. Start the sign-in again from the slicer.", 410)
        if login.browser_nonce is not None:
            return _page("Link already used",
                         "This sign-in link was already opened. Start the sign-in again from the slicer.", 409)
        login.browser_nonce = secrets.token_urlsafe(16)
        challenge = printsphere.code_challenge(login.code_verifier)
        resp = RedirectResponse(printsphere.authorize_url(config, login.state, challenge), status_code=302)
        resp.set_cookie(browser_cookie(login_id), login.browser_nonce, max_age=int(pending_logins.ttl),
                        path="/api/auth/printsphere/callback", httponly=True, samesite="lax",
                        secure=config.public_url.startswith("https://"))
        return resp

    @app.get("/api/auth/printsphere/callback")
    async def printsphere_callback(request: Request, state: str = "", code: str = "", error: str = "",
                                   error_description: str = ""):
        config = printsphere_config()
        login = pending_logins.by_state(state) if state else None
        if login is None or login.status != "pending":
            return _page("Sign-in failed", "This sign-in has expired or was already completed. "
                                           "Start the sign-in again from the slicer.", 400)

        def fail(reason: str, status: int) -> HTMLResponse:
            login.status, login.error = "failed", reason
            return _page("Sign-in failed", f"{reason}. Start the sign-in again from the slicer.", status)

        cookie = request.cookies.get(browser_cookie(login.login_id))
        if not cookie or login.browser_nonce is None or not secrets.compare_digest(cookie, login.browser_nonce):
            return fail("The sign-in did not finish in the browser that started it", 400)
        if error:
            reason = "Sign-in was cancelled on PrintSphere" if error == "access_denied" else \
                f"PrintSphere reported an error ({error[:64]}{': ' + error_description[:200] if error_description else ''})"
            return fail(reason, 400)
        if not code:
            return fail("PrintSphere did not return a sign-in code", 400)
        login.status = "exchanging"
        try:
            ps_user = await printsphere.fetch_user(config, code, login.code_verifier,
                                                   transport=app.state.printsphere_transport)
        except printsphere.PrintSphereError as e:
            return fail(str(e), 502)
        user = link_printsphere_user(ps_user)
        login.status, login.result = "ok", auth_result(user)
        resp = _page("Signed in", f"Signed in to KermitSlicer as {user['display_name']}. "
                                  "You can close this tab and return to the slicer.", 200)
        resp.delete_cookie(browser_cookie(login.login_id), path="/api/auth/printsphere/callback")
        return resp

    def link_printsphere_user(ps_user: printsphere.PrintSphereUser) -> dict:
        display = ps_user.name[:64]
        user = db.get_user_by_external("printsphere", ps_user.sub)
        if user:
            if user["display_name"] != display:
                user = db.update_user_display_name(user["id"], display)
            return user
        base = _sanitize_username(ps_user.email or ps_user.name)
        name, n = base, 1
        while db.username_taken(name):
            suffix = f"-ps{n if n > 1 else ''}"
            name, n = base[:32 - len(suffix)] + suffix, n + 1
        return db.create_user(name, display, None, provider="printsphere", external_id=ps_user.sub)

    def poll_result(body: PollIn):
        login = pending_logins.get(body.login_id)
        if login is None or not secrets.compare_digest(login.poll_secret, body.poll_secret):
            return JSONResponse(status_code=410, content={"detail": "sign-in expired or unknown; start again"})
        if login.status == "ok":
            pending_logins.pop(login.login_id)
            return login.result
        if login.status == "failed":
            pending_logins.pop(login.login_id)
            return JSONResponse(status_code=410, content={"detail": login.error})
        return JSONResponse(status_code=202, content={"status": "pending"})

    @app.post("/api/auth/printsphere/poll")
    async def printsphere_poll(body: PollIn):
        return poll_result(body)

    def start_login(request: Request):
        ip = client_ip(request)
        if start_limiter.blocked(PS_START_KEY, ip):
            raise _bad(429, "too many sign-in attempts, try again later")
        start_limiter.failed(PS_START_KEY, ip)  # counts every start
        login = pending_logins.start()
        if login is None:
            raise _bad(503, "too many sign-ins in progress, try again later")
        return login

    # -- office SSO (see sso.py) -------------------------------------------
    def sso_config() -> sso.SsoConfig:
        config = sso.SsoConfig.from_env()
        if config is None:
            raise _bad(404, "SSO sign-in is not enabled")
        return config

    @app.post("/api/auth/sso/start")
    async def sso_start(request: Request):
        config = sso_config()
        login = start_login(request)
        login.code = sso.confirm_code()
        return {"login_id": login.login_id, "poll_secret": login.poll_secret, "code": login.code,
                "url": f"{config.public_url}/api/auth/sso/go/{login.login_id}",
                "expires_in": int(pending_logins.ttl)}

    async def sso_browser_user(config: sso.SsoConfig, request: Request) -> sso.SsoUser | None:
        token = request.cookies.get(config.cookie, "")
        try:
            return await sso.verify(config, token, transport=app.state.sso_transport) if token else None
        except sso.SsoError as e:
            raise _bad(502, str(e))

    def sso_login_or_page(login_id: str) -> "printsphere.PendingLogin | HTMLResponse":
        login = pending_logins.get(login_id)
        if login is None or login.code is None:
            return _page("Sign-in expired", "This sign-in link has expired. Start the sign-in again from the slicer.", 410)
        if login.status != "pending":
            return _page("Link already used", "This sign-in was already completed. Start the sign-in again from the slicer.", 409)
        return login

    @app.get("/api/auth/sso/go/{login_id}")
    async def sso_go(request: Request, login_id: str, tried: int = 0):
        config = sso_config()
        login = sso_login_or_page(login_id)
        if isinstance(login, HTMLResponse):
            return login
        user = await sso_browser_user(config, request)
        if user is None:
            if tried:
                # Back from the dashboard and still no session: its cookie does not reach this server.
                return _page("Sign-in failed", f"{config.name} sign-in did not reach KermitSlicer. Sign in on the "
                                               f"{config.name} dashboard first, then start the sign-in again from the slicer.", 400)
            return RedirectResponse(config.login_redirect(f"{config.public_url}/api/auth/sso/go/{login_id}?tried=1"),
                                    status_code=302)
        login.browser_nonce = secrets.token_urlsafe(24)
        return _confirm_page("Sign in to KermitSlicer",
                             [f"Sign in to KermitSlicer as {user.name} ({user.email})?",
                              f"Check that KermitSlicer shows the code {login.code}. If it doesn't, or you did not "
                              f"just start a sign-in, close this tab."],
                             f"{config.public_url}/api/auth/sso/go/{login_id}", login.browser_nonce, "Sign in")

    @app.post("/api/auth/sso/go/{login_id}")
    async def sso_confirm(request: Request, login_id: str):
        config = sso_config()
        login = sso_login_or_page(login_id)
        if isinstance(login, HTMLResponse):
            return login
        form = (await request.body()).decode("utf-8", "replace")
        nonce = (parse_qs(form).get("nonce") or [""])[0]
        if login.browser_nonce is None or not secrets.compare_digest(nonce, login.browser_nonce):
            return _page("Sign-in failed", "This confirmation is out of date. Start the sign-in again from the slicer.", 400)
        user = await sso_browser_user(config, request)
        if user is None:
            return _page("Sign-in failed", f"You are no longer signed in to {config.name}. "
                                           "Start the sign-in again from the slicer.", 400)
        kermit_user = link_sso_user(user)
        login.status, login.result = "ok", auth_result(kermit_user)
        return _page("Signed in", f"Signed in to KermitSlicer as {kermit_user['display_name']}. "
                                  "You can close this tab and return to the slicer.", 200)

    def link_sso_user(sso_user: sso.SsoUser) -> dict:
        display = sso_user.name[:64]
        user = db.get_user_by_external("sso", sso_user.email)
        if user:
            if user["display_name"] != display:
                user = db.update_user_display_name(user["id"], display)
            return user
        base = _sanitize_username(sso_user.email)
        name, n = base, 2
        while db.username_taken(name):
            suffix = f"-{n}"
            name, n = base[:32 - len(suffix)] + suffix, n + 1
        return db.create_user(name, display, None, provider="sso", external_id=sso_user.email)

    @app.post("/api/auth/sso/poll")
    async def sso_poll(body: PollIn):
        return poll_result(body)

    @app.get("/api/auth/sso/web")
    async def sso_web(request: Request, return_to: str = ""):
        """Sends a browser through the SSO dashboard's sign-in and back to a page of this server."""
        config = sso_config()
        base = public_url(request)
        if not return_to.startswith(base + "/"):
            return_to = f"{base}/m/"
        return RedirectResponse(config.login_redirect(return_to), status_code=302)

    @app.get("/api/me")
    async def me(user: dict = Depends(current_user)):
        return user

    # -- projects ----------------------------------------------------------
    @app.get("/api/projects")
    async def list_projects(user: dict = Depends(current_user)):
        return db.list_projects_for_user(user["id"])

    @app.post("/api/projects")
    async def create_project(body: ProjectIn, user: dict = Depends(current_user)):
        return {**db.create_project(user["id"], body.name.strip() or body.name, body.description), "role": "owner"}

    @app.get("/api/projects/{project_id}")
    async def get_project(project_id: int, user: dict = Depends(current_user)):
        role = require(project_id, user, ANY_ROLE)
        return {"project": db.get_project(project_id), "role": role, "members": db.list_members(project_id),
                "printers": db.list_printers(project_id), "plates": db.list_plates(project_id)}

    @app.patch("/api/projects/{project_id}")
    async def patch_project(project_id: int, body: ProjectPatch, user: dict = Depends(current_user)):
        require(project_id, user, EDIT_ROLES)
        fields = {k: v for k, v in body.model_dump(exclude_unset=True).items() if v is not None}
        project = db.update_project(project_id, fields)
        hub.meta(project_id, "project", project)
        return project

    @app.delete("/api/projects/{project_id}")
    async def delete_project(project_id: int, user: dict = Depends(current_user)):
        require(project_id, user, ("owner",))
        db.delete_project(project_id)
        try:
            os.remove(file_path(project_id))
        except FileNotFoundError:
            pass
        hub.meta(project_id, "project", {"id": project_id, "deleted": True})
        hub.close_room(project_id, CLOSE_NO_PROJECT)
        return {"ok": True}

    # -- members -----------------------------------------------------------
    def find_or_invite_user(name: str):
        """The user an owner means by a username or an SSO email. With SSO on, an office email (or a
        bare name in the only allowed domain) that has never signed in gets an account now, which
        their first sign-in takes over, so colleagues can be added before they have used KermitSlicer."""
        config = sso.SsoConfig.from_env()
        email = name.lower() if "@" in name else None
        if email is None and config is not None and len(config.email_domains) == 1:
            row = db.get_user_row_by_name(name)
            if row is not None:
                return row
            email = f"{name.lower()}@{config.email_domains[0]}"
        if email is not None and config is not None:
            existing = db.get_user_by_external("sso", email)
            if existing is not None:
                return db.get_user_row_by_name(existing["username"])
            if not sso.valid_email(email) or not config.allows(email):
                raise _bad(400, f"'{name}' is not an email address {config.name} sign-in accepts")
            invited = link_sso_user(sso.SsoUser(email=email, name=email.split("@")[0]))
            return db.get_user_row_by_name(invited["username"])
        row = db.get_user_row_by_name(name)
        if row is None:
            raise _bad(404, "no such user")
        return row

    @app.post("/api/projects/{project_id}/members")
    async def add_member(project_id: int, body: MemberIn, user: dict = Depends(current_user)):
        require(project_id, user, ("owner",))
        row = find_or_invite_user(body.username.strip())
        if db.get_role(project_id, row["id"]) == "owner":
            raise _bad(400, "the owner's role cannot be changed")
        db.set_member(project_id, row["id"], body.role)
        hub.set_role(project_id, row["id"], body.role)
        members = db.list_members(project_id)
        changed(project_id, "members", members)
        return next(m for m in members if m["user_id"] == row["id"])

    @app.delete("/api/projects/{project_id}/members/{user_id}")
    async def remove_member(project_id: int, user_id: int, user: dict = Depends(current_user)):
        role = require(project_id, user, ANY_ROLE)
        if role != "owner" and user_id != user["id"]:
            raise _bad(403, "only the owner can remove other members")
        target_role = db.get_role(project_id, user_id)
        if target_role is None:
            raise _bad(404, "not a member")
        if target_role == "owner":
            raise _bad(400, "the owner cannot leave or be removed; delete the project instead")
        db.remove_member(project_id, user_id)
        changed(project_id, "members", db.list_members(project_id))
        hub.kick_user(project_id, user_id, CLOSE_NOT_MEMBER)
        return {"ok": True}

    # -- printers ----------------------------------------------------------
    @app.get("/api/projects/{project_id}/printers")
    async def list_printers(project_id: int, user: dict = Depends(current_user)):
        require(project_id, user, ANY_ROLE)
        return db.list_printers(project_id)

    @app.post("/api/projects/{project_id}/printers")
    async def add_printer(project_id: int, body: PrinterIn, user: dict = Depends(current_user)):
        require(project_id, user, EDIT_ROLES)
        printer = db.create_printer(project_id, body.model_dump())
        changed(project_id, "printers", db.list_printers(project_id))
        return printer

    def get_printer_or_404(project_id: int, printer_id: int) -> dict:
        printer = db.get_printer(project_id, printer_id)
        if printer is None:
            raise _bad(404, "printer not found")
        return printer

    @app.patch("/api/projects/{project_id}/printers/{printer_id}")
    async def patch_printer(project_id: int, printer_id: int, body: PrinterPatch, user: dict = Depends(current_user)):
        require(project_id, user, EDIT_ROLES)
        get_printer_or_404(project_id, printer_id)
        fields = body.model_dump(exclude_unset=True)
        for key in ("name", "target_kind"):
            if key in fields and fields[key] is None:
                raise _bad(400, f"{key} cannot be null")
        printer = db.update_printer(project_id, printer_id, fields)
        changed(project_id, "printers", db.list_printers(project_id))
        return printer

    @app.delete("/api/projects/{project_id}/printers/{printer_id}")
    async def delete_printer(project_id: int, printer_id: int, user: dict = Depends(current_user)):
        require(project_id, user, EDIT_ROLES)
        get_printer_or_404(project_id, printer_id)
        db.delete_printer(project_id, printer_id)
        changed(project_id, "printers", db.list_printers(project_id))
        hub.meta(project_id, "plates", db.list_plates(project_id))  # plates aimed at it lost their printer_id
        return {"ok": True}

    # -- plates ------------------------------------------------------------
    def resolve_plate_target(project_id: int, fields: dict, current: dict | None) -> None:
        """Checks printer_id and copies the printer's bed size onto a plate aimed at it."""
        merged = {**(current or {}), **fields}
        printer_id = merged.get("printer_id")
        if printer_id is None:
            return
        printer = db.get_printer(project_id, printer_id)
        if printer is None:
            raise _bad(400, "printer_id is not a printer of this project")
        target_changed = current is None or "printer_id" in fields or "target_kind" in fields
        if merged.get("target_kind") == "printer" and target_changed:
            for dim in BED_FIELDS:
                if fields.get(dim) is None:
                    fields[dim] = printer[dim]

    @app.get("/api/projects/{project_id}/plates")
    async def list_plates(project_id: int, user: dict = Depends(current_user)):
        require(project_id, user, ANY_ROLE)
        return db.list_plates(project_id)

    @app.post("/api/projects/{project_id}/plates")
    async def add_plate(project_id: int, body: PlateIn, user: dict = Depends(current_user)):
        require(project_id, user, EDIT_ROLES)
        fields = body.model_dump()
        resolve_plate_target(project_id, fields, None)
        if fields["position"] is None:
            fields["position"] = db.next_plate_position(project_id)
        if fields["name"] is None:
            fields["name"] = f"Plate {fields['position'] + 1}"
        plate = db.create_plate(project_id, fields)
        changed(project_id, "plates", db.list_plates(project_id))
        return plate

    @app.patch("/api/projects/{project_id}/plates/{plate_id}")
    async def patch_plate(project_id: int, plate_id: int, body: PlatePatch, user: dict = Depends(current_user)):
        require(project_id, user, EDIT_ROLES)
        current = db.get_plate(project_id, plate_id)
        if current is None:
            raise _bad(404, "plate not found")
        fields = body.model_dump(exclude_unset=True)
        for key in ("name", "position"):
            if key in fields and fields[key] is None:
                raise _bad(400, f"{key} cannot be null")
        resolve_plate_target(project_id, fields, current)
        if "printed" in fields:
            printed = bool(fields["printed"])
            if printed and current["printed"]:
                del fields["printed"]  # already printed: keep who and when
            else:
                fields["printed"] = int(printed)
                fields["printed_by"] = user["id"] if printed else None
                fields["printed_at"] = now_iso() if printed else None
        plate = db.update_plate(project_id, plate_id, fields)
        changed(project_id, "plates", db.list_plates(project_id))
        return plate

    @app.delete("/api/projects/{project_id}/plates/{plate_id}")
    async def delete_plate(project_id: int, plate_id: int, user: dict = Depends(current_user)):
        require(project_id, user, EDIT_ROLES)
        if db.get_plate(project_id, plate_id) is None:
            raise _bad(404, "plate not found")
        db.delete_plate(project_id, plate_id)
        changed(project_id, "plates", db.list_plates(project_id))
        return {"ok": True}

    # -- project file ------------------------------------------------------
    @app.get("/api/projects/{project_id}/file")
    async def get_file(project_id: int, user: dict = Depends(current_user)):
        require(project_id, user, ANY_ROLE)
        version = db.get_project(project_id)["file_version"]
        path = file_path(project_id)
        if version == 0 or not os.path.exists(path):
            raise _bad(404, "no project file uploaded yet")
        return FileResponse(path, media_type="application/octet-stream", filename=f"project-{project_id}.3mf",
                            headers={"X-Kermit-File-Version": str(version)})

    @app.put("/api/projects/{project_id}/file")
    async def put_file(project_id: int, request: Request, user: dict = Depends(current_user)):
        require(project_id, user, EDIT_ROLES)
        base_header = request.headers.get("x-kermit-base-version")
        try:
            base = int(base_header) if base_header is not None else None
        except ValueError:
            raise _bad(400, "X-Kermit-Base-Version must be an integer")

        def conflict() -> JSONResponse | None:
            current = db.get_project(project_id)["file_version"]
            if base is not None and base != current:
                return JSONResponse(status_code=409, headers={"X-Kermit-File-Version": str(current)},
                                    content={"detail": "file version conflict", "version": current})
            return None

        if (resp := conflict()) is not None:
            return resp
        limit = settings.max_file_bytes
        declared = request.headers.get("content-length")
        if declared and declared.isdigit() and int(declared) > limit:
            raise _bad(413, f"file is larger than {settings.max_file_mb} MB")
        final = file_path(project_id)
        tmp = f"{final}.{secrets.token_hex(4)}.tmp"
        size = 0
        try:
            with open(tmp, "wb") as f:
                async for chunk in request.stream():
                    size += len(chunk)
                    if size > limit:
                        raise _bad(413, f"file is larger than {settings.max_file_mb} MB")
                    f.write(chunk)
                f.flush()
                os.fsync(f.fileno())
            if size == 0:
                raise _bad(400, "empty file")
            # From here to the end nothing awaits, so the check, the swap and the bump are atomic.
            if db.get_project(project_id) is None:
                raise _bad(404, "project not found")
            if (resp := conflict()) is not None:
                return resp
            os.replace(tmp, final)
        finally:
            if os.path.exists(tmp):
                os.remove(tmp)
        version = db.bump_file_version(project_id)
        hub.file_replaced(project_id, version, user["id"])
        return {"version": version}

    # -- presets -----------------------------------------------------------
    def check_preset_key(preset_type: str, name: str) -> None:
        if preset_type not in PRESET_TYPES:
            raise _bad(400, "preset type must be print, filament or printer")
        if not name or len(name) > 128:
            raise _bad(400, "preset name must be 1-128 characters")

    @app.get("/api/projects/{project_id}/presets")
    async def list_presets(project_id: int, user: dict = Depends(current_user)):
        require(project_id, user, ANY_ROLE)
        return db.list_presets(project_id)

    @app.get("/api/projects/{project_id}/presets/{preset_type}/{name:path}")
    async def get_preset(project_id: int, preset_type: str, name: str, user: dict = Depends(current_user)):
        require(project_id, user, ANY_ROLE)
        check_preset_key(preset_type, name)
        body = db.get_preset(project_id, preset_type, name)
        if body is None:
            raise _bad(404, "preset not found")
        return Response(content=body, media_type="application/json")

    @app.put("/api/projects/{project_id}/presets/{preset_type}/{name:path}")
    async def put_preset(project_id: int, preset_type: str, name: str, request: Request,
                         user: dict = Depends(current_user)):
        require(project_id, user, EDIT_ROLES)
        check_preset_key(preset_type, name)
        raw = await request.body()
        if len(raw) > MAX_PRESET_BYTES:
            raise _bad(413, "preset is too large")
        try:
            body = json.loads(raw)
        except ValueError:
            raise _bad(400, "preset body must be JSON")
        info = db.put_preset(project_id, preset_type, name, json.dumps(body, separators=(",", ":")))
        changed(project_id, "presets", db.list_presets(project_id))
        return info

    @app.delete("/api/projects/{project_id}/presets/{preset_type}/{name:path}")
    async def delete_preset(project_id: int, preset_type: str, name: str, user: dict = Depends(current_user)):
        require(project_id, user, EDIT_ROLES)
        check_preset_key(preset_type, name)
        if not db.delete_preset(project_id, preset_type, name):
            raise _bad(404, "preset not found")
        changed(project_id, "presets", db.list_presets(project_id))
        return {"ok": True}

    # -- filament inventory and its phone site ------------------------------
    filaments.add_routes(app, db, current_user, public_url)
    web_dir = os.path.join(filaments.STATIC_DIR, "web")

    @app.get("/m")
    async def phone_site_root():
        return RedirectResponse("m/", status_code=302)

    @app.get("/m/")
    async def phone_site():
        return FileResponse(os.path.join(web_dir, "index.html"), headers={"Cache-Control": "no-cache"})

    @app.get("/m/r/{code}")
    async def phone_site_roll(code: str):
        """A roll label's QR code points here; the phone's camera app opens it."""
        if not re.fullmatch(r"[A-Za-z0-9]{1,16}", code):
            raise _bad(404, "not a roll label")
        return RedirectResponse(f"../?r={code.upper()}", status_code=302)

    @app.get("/m/static/{name}")
    async def phone_site_file(name: str):
        path = os.path.join(web_dir, name) if re.fullmatch(r"[A-Za-z0-9_.-]+", name) else ""
        if name.startswith("zxing"):
            path = os.path.join(filaments.STATIC_DIR, "vendor", name)
        if not path or not os.path.isfile(path):
            raise _bad(404, "no such file")
        return FileResponse(path, headers={"Cache-Control": "no-cache"})

    # -- realtime ----------------------------------------------------------
    @app.websocket("/ws/projects/{project_id}")
    async def project_socket(websocket: WebSocket, project_id: int):
        await websocket.accept()
        uid = token_user_id(websocket.query_params.get("token"), settings.jwt_secret)
        user = db.get_user(uid) if uid is not None else None
        if user is None:
            return await websocket.close(CLOSE_BAD_TOKEN)
        if db.get_project(project_id) is None:
            return await websocket.close(CLOSE_NO_PROJECT)
        role = db.get_role(project_id, user["id"])
        if role is None:
            return await websocket.close(CLOSE_NOT_MEMBER)
        await hub.serve(websocket, project_id, user, role)

    return app

"""PrintSphere sign-in (OAuth 2.0 authorization code with PKCE).

kermit-server is the OAuth client: it holds the client secret, sends the user's browser to
PrintSphere, exchanges the returned code and reads the user from the userinfo endpoint. The slicer
only starts a sign-in and polls for its result (see app.py), so it never sees PrintSphere secrets.

Everything specific to PrintSphere's API lives in this module. HTTP calls take an optional httpx
transport so tests can stand in for PrintSphere.
"""

from __future__ import annotations

import base64
import hashlib
import os
import secrets
import time
from dataclasses import dataclass, field
from urllib.parse import urlencode

import httpx

SCOPE = "openid profile email"
PENDING_SECONDS = 600
MAX_PENDING = 10_000


@dataclass
class PrintSphereUser:
    sub: str
    email: str | None
    name: str
    account_type: str | None = None


@dataclass
class PrintSphereConfig:
    url: str
    client_id: str
    client_secret: str
    public_url: str
    timeout: float = 10.0

    @property
    def redirect_uri(self) -> str:
        return f"{self.public_url}/api/auth/printsphere/callback"

    @classmethod
    def from_env(cls) -> "PrintSphereConfig | None":
        """The configuration, or None unless the URL, client id, secret and public URL are all set."""
        values = [os.environ.get(name, "").strip() for name in
                  ("PRINTSPHERE_URL", "PRINTSPHERE_CLIENT_ID", "PRINTSPHERE_CLIENT_SECRET", "KERMIT_PUBLIC_URL")]
        if not all(values):
            return None
        url, client_id, client_secret, public_url = values
        return cls(url=url.rstrip("/"), client_id=client_id, client_secret=client_secret,
                   public_url=public_url.rstrip("/"))


class PrintSphereError(Exception):
    """A sign-in failed; the message is shown to the user."""


def enabled() -> bool:
    return PrintSphereConfig.from_env() is not None


def code_challenge(verifier: str) -> str:
    """The PKCE S256 challenge for a code verifier."""
    return base64.urlsafe_b64encode(hashlib.sha256(verifier.encode()).digest()).rstrip(b"=").decode()


def authorize_url(config: PrintSphereConfig, state: str, code_challenge: str) -> str:
    query = urlencode({"response_type": "code", "client_id": config.client_id, "redirect_uri": config.redirect_uri,
                       "state": state, "code_challenge": code_challenge, "code_challenge_method": "S256",
                       "scope": SCOPE})
    return f"{config.url}/oauth/authorize?{query}"


def _json(resp: httpx.Response):
    try:
        return resp.json()
    except ValueError:
        return None


async def fetch_user(config: PrintSphereConfig, code: str, code_verifier: str, *,
                     transport: httpx.AsyncBaseTransport | None = None) -> PrintSphereUser:
    """Exchanges an authorization code and returns the signed-in user. Raises PrintSphereError."""
    try:
        async with httpx.AsyncClient(base_url=config.url, timeout=config.timeout, transport=transport,
                                     follow_redirects=False) as client:
            resp = await client.post("/oauth/token", auth=(config.client_id, config.client_secret), data={
                "grant_type": "authorization_code", "code": code, "redirect_uri": config.redirect_uri,
                "code_verifier": code_verifier})
            data = _json(resp)
            if resp.status_code != 200 or not isinstance(data, dict) or not isinstance(data.get("access_token"), str):
                error = data.get("error") if isinstance(data, dict) else None
                if error == "invalid_grant":
                    raise PrintSphereError("The sign-in code was invalid or had expired")
                raise PrintSphereError(f"PrintSphere refused the sign-in ({str(error)[:64] if error else f'HTTP {resp.status_code}'})")
            info = await client.get("/oauth/userinfo", headers={"Authorization": f"Bearer {data['access_token']}"})
            if info.status_code == 401:
                raise PrintSphereError("This PrintSphere account is disabled")
            user = _json(info)
            if info.status_code != 200 or not isinstance(user, dict) or not isinstance(user.get("sub"), str) \
                    or not user["sub"]:
                raise PrintSphereError(f"PrintSphere user lookup failed (HTTP {info.status_code})")
    except httpx.HTTPError as e:
        raise PrintSphereError(f"PrintSphere is unreachable ({type(e).__name__})") from e
    email = user.get("email") if isinstance(user.get("email"), str) and user.get("email") else None
    name = user.get("name") if isinstance(user.get("name"), str) and user["name"].strip() else None
    account_type = user.get("account_type") if isinstance(user.get("account_type"), str) else None
    return PrintSphereUser(sub=user["sub"], email=email, name=(name or email or user["sub"]).strip(),
                           account_type=account_type)


@dataclass(eq=False)
class PendingLogin:
    login_id: str
    poll_secret: str
    state: str
    code_verifier: str
    expires: float
    browser_nonce: str | None = None  # set when the browser opens the /go link
    status: str = "pending"           # pending, exchanging, ok, failed
    result: dict | None = None        # {token, user} once ok
    error: str | None = None
    code: str | None = None           # SSO sign-ins: the code the slicer and the confirmation page show


@dataclass
class PendingLogins:
    """Sign-ins started by the slicer and not yet collected, kept in memory for PENDING_SECONDS."""
    ttl: float = PENDING_SECONDS
    _by_id: dict[str, PendingLogin] = field(default_factory=dict)

    def _prune(self) -> None:
        now = time.monotonic()
        for login_id in [k for k, v in self._by_id.items() if v.expires <= now]:
            del self._by_id[login_id]

    def start(self) -> PendingLogin | None:
        """A new pending login, or None when too many are open."""
        self._prune()
        if len(self._by_id) >= MAX_PENDING:
            return None
        login = PendingLogin(login_id=secrets.token_urlsafe(16), poll_secret=secrets.token_urlsafe(32),
                             state=secrets.token_urlsafe(32), code_verifier=secrets.token_urlsafe(64),
                             expires=time.monotonic() + self.ttl)
        self._by_id[login.login_id] = login
        return login

    def get(self, login_id: str) -> PendingLogin | None:
        self._prune()
        return self._by_id.get(login_id)

    def by_state(self, state: str) -> PendingLogin | None:
        self._prune()
        return next((v for v in self._by_id.values() if secrets.compare_digest(v.state, state)), None)

    def pop(self, login_id: str) -> None:
        self._by_id.pop(login_id, None)

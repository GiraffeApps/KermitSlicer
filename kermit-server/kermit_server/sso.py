"""Sign-in through an office SSO dashboard that sets a session cookie, such as the WZMH Workspace
Dashboard at apps.wzmh.com.

The dashboard signs people in and sets a cookie holding its session token on its domain. Apps
served under the same domain receive that cookie and ask the dashboard whether the token is valid
(POST {token} to its verify URL, answered with {valid, user: {email, displayName, name}}). They
never decode the token themselves.

The slicer is not a browser and cannot read that cookie, so kermit-server bridges the two: the
slicer starts a sign-in and opens a link to kermit-server in the user's browser. kermit-server is
served on the dashboard's domain, so that request carries the cookie; when it is missing the
browser is sent through the dashboard's login page and back. The page then shows who is signing in
and the code the slicer shows, and the sign-in completes only when the user confirms it there, so
a sign-in link someone else started cannot quietly sign their slicer in as you. The slicer polls
for the result as it does for PrintSphere.
"""

from __future__ import annotations

import os
import re
import secrets
from dataclasses import dataclass
from urllib.parse import urlencode

import httpx

CODE_ALPHABET = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789"


@dataclass
class SsoUser:
    email: str
    name: str


@dataclass
class SsoConfig:
    verify_url: str       # the dashboard's token check, e.g. http://127.0.0.1:3006/api/auth/verify
    login_url: str        # where a browser signs in, e.g. http://apps.wzmh.com/ (gets ?return_to=)
    public_url: str       # this server as the browser reaches it, e.g. http://apps.wzmh.com/kermit
    cookie: str = "wzmh_sso_token"
    name: str = "WZMH"
    email_domains: tuple[str, ...] = ()  # owners may add people from these domains before they sign in; empty = any
    timeout: float = 10.0

    @classmethod
    def from_env(cls) -> "SsoConfig | None":
        """The configuration, or None unless the verify URL, login URL and public URL are all set."""
        verify, login, public = (os.environ.get(n, "").strip() for n in
                                 ("KERMIT_SSO_VERIFY_URL", "KERMIT_SSO_LOGIN_URL", "KERMIT_PUBLIC_URL"))
        if not (verify and login and public):
            return None
        return cls(verify_url=verify, login_url=login, public_url=public.rstrip("/"),
                   cookie=os.environ.get("KERMIT_SSO_COOKIE", "").strip() or "wzmh_sso_token",
                   name=os.environ.get("KERMIT_SSO_NAME", "").strip() or "WZMH",
                   email_domains=tuple(d.strip().lower().lstrip("@") for d in
                                       os.environ.get("KERMIT_SSO_EMAIL_DOMAINS", "").split(",") if d.strip()))

    def allows(self, email: str) -> bool:
        return not self.email_domains or email.rsplit("@", 1)[-1] in self.email_domains

    def login_redirect(self, return_to: str) -> str:
        sep = "&" if "?" in self.login_url else "?"
        return f"{self.login_url}{sep}{urlencode({'return_to': return_to})}"


class SsoError(Exception):
    """The dashboard could not be asked; the message is shown to the user."""


_EMAIL_RE = re.compile(r"^[A-Za-z0-9._%+'-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}$")


def valid_email(email: str) -> bool:
    return len(email) <= 254 and bool(_EMAIL_RE.match(email))


def enabled() -> bool:
    return SsoConfig.from_env() is not None


def confirm_code() -> str:
    """A short code shown both in the slicer and on the confirmation page."""
    code = "".join(secrets.choice(CODE_ALPHABET) for _ in range(6))
    return f"{code[:3]}-{code[3:]}"


async def verify(config: SsoConfig, token: str, *,
                 transport: httpx.AsyncBaseTransport | None = None) -> SsoUser | None:
    """The user a dashboard token belongs to, or None when it is not valid. Raises SsoError."""
    if not token or len(token) > 8192:
        return None
    try:
        async with httpx.AsyncClient(timeout=config.timeout, transport=transport, follow_redirects=False) as client:
            resp = await client.post(config.verify_url, json={"token": token})
    except httpx.HTTPError as e:
        raise SsoError(f"{config.name} sign-in is unreachable ({type(e).__name__})") from e
    if resp.status_code in (401, 403):
        return None
    try:
        data = resp.json()
    except ValueError:
        data = None
    if resp.status_code != 200 or not isinstance(data, dict):
        raise SsoError(f"{config.name} sign-in check failed (HTTP {resp.status_code})")
    user = data.get("user")
    if data.get("valid") is not True or not isinstance(user, dict):
        return None
    email = user.get("email")
    if not isinstance(email, str) or "@" not in email:
        return None
    name = next((v.strip() for v in (user.get("displayName"), user.get("name"))
                 if isinstance(v, str) and v.strip()), email)
    return SsoUser(email=email.strip().lower(), name=name)

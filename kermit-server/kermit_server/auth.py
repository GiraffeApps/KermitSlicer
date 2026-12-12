"""Passwords, tokens, username rules and the failed-login limiter."""

from __future__ import annotations

import re
import time
from collections import defaultdict, deque
from datetime import datetime, timedelta, timezone

import bcrypt
import jwt

USERNAME_RE = re.compile(r"^[A-Za-z0-9_.-]{3,32}$")
MIN_PASSWORD = 8
# bcrypt only looks at the first 72 bytes; longer inputs are rejected by bcrypt 4.1+.
MAX_PASSWORD_BYTES = 72
BCRYPT_ROUNDS = 12  # tests lower this


def valid_username(username: str) -> bool:
    return bool(USERNAME_RE.match(username))


def hash_password(password: str) -> str:
    return bcrypt.hashpw(password.encode()[:MAX_PASSWORD_BYTES], bcrypt.gensalt(BCRYPT_ROUNDS)).decode()


def check_password(password: str, password_hash: str | None) -> bool:
    if not password_hash:
        return False
    try:
        return bcrypt.checkpw(password.encode()[:MAX_PASSWORD_BYTES], password_hash.encode())
    except ValueError:
        return False


def make_token(user_id: int, secret: str, days: int) -> str:
    now = datetime.now(timezone.utc)
    return jwt.encode({"sub": str(user_id), "iat": now, "exp": now + timedelta(days=days)}, secret, algorithm="HS256")


def token_user_id(token: str | None, secret: str) -> int | None:
    if not token:
        return None
    try:
        payload = jwt.decode(token, secret, algorithms=["HS256"], options={"require": ["exp", "sub"]})
        return int(payload["sub"])
    except (jwt.PyJWTError, ValueError, TypeError):
        return None


class LoginLimiter:
    """Counts failed logins per (username, ip) in a sliding window."""

    def __init__(self, max_failures: int, window_seconds: float):
        self.max_failures = max_failures
        self.window = window_seconds
        self._failures: dict[tuple[str, str], deque[float]] = defaultdict(deque)

    def _prune(self, key: tuple[str, str]) -> deque[float]:
        q = self._failures[key]
        cutoff = time.monotonic() - self.window
        while q and q[0] < cutoff:
            q.popleft()
        if not q:
            del self._failures[key]
        return q

    def blocked(self, username: str, ip: str) -> bool:
        return len(self._prune((username.lower(), ip))) >= self.max_failures

    def failed(self, username: str, ip: str) -> None:
        self._failures[(username.lower(), ip)].append(time.monotonic())

    def succeeded(self, username: str, ip: str) -> None:
        self._failures.pop((username.lower(), ip), None)

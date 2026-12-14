"""Settings read from the environment."""

from __future__ import annotations

import os
from dataclasses import dataclass

DEV_JWT_SECRET = "kermit-dev-insecure-secret-do-not-use-in-production"


def _env_bool(name: str, default: bool) -> bool:
    value = os.environ.get(name)
    if value is None or value.strip() == "":
        return default
    return value.strip().lower() in ("1", "true", "yes", "on")


@dataclass
class Settings:
    jwt_secret: str
    db_path: str = "./data/kermit.db"
    data_dir: str = "./data/files"
    updates_dir: str = "./data/updates"
    dev: bool = False
    allow_registration: bool = True
    allow_password_login: bool = True
    max_file_mb: int = 200
    host: str = "0.0.0.0"
    port: int = 8787
    token_days: int = 30
    ws_idle_seconds: float = 60.0
    ws_max_frame: int = 256 * 1024
    login_max_failures: int = 10
    login_window_seconds: float = 300.0
    printsphere_start_max: int = 20  # PrintSphere sign-in starts per client address per login window

    @property
    def max_file_bytes(self) -> int:
        return self.max_file_mb * 1024 * 1024

    @classmethod
    def from_env(cls) -> "Settings":
        dev = _env_bool("KERMIT_DEV", False)
        secret = os.environ.get("KERMIT_JWT_SECRET", "")
        if not secret:
            if not dev:
                raise RuntimeError("KERMIT_JWT_SECRET is not set (set KERMIT_DEV=1 to use an insecure development secret)")
            secret = DEV_JWT_SECRET
        return cls(
            jwt_secret=secret,
            db_path=os.environ.get("KERMIT_DB", "./data/kermit.db"),
            data_dir=os.environ.get("KERMIT_DATA_DIR", "./data/files"),
            updates_dir=os.environ.get("KERMIT_UPDATES_DIR", "./data/updates"),
            dev=dev,
            allow_registration=_env_bool("KERMIT_ALLOW_REGISTRATION", True),
            allow_password_login=_env_bool("KERMIT_PASSWORD_LOGIN", True),
            max_file_mb=int(os.environ.get("KERMIT_MAX_FILE_MB", "200")),
            host=os.environ.get("KERMIT_HOST", "0.0.0.0"),
            port=int(os.environ.get("KERMIT_PORT", "8787")),
        )

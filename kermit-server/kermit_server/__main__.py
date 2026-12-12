"""Runs the server: python -m kermit_server (host and port from KERMIT_HOST / KERMIT_PORT)."""

import logging
import os
import re

import uvicorn

from .app import create_app
from .config import Settings

_TOKEN_RE = re.compile(r"token=[^&\s\"]+")


class _RedactTokens(logging.Filter):
    """Keeps WebSocket tokens (sent as ?token=) out of the access log."""

    def filter(self, record: logging.LogRecord) -> bool:
        if record.args:
            record.args = tuple(_TOKEN_RE.sub("token=***", a) if isinstance(a, str) else a for a in record.args)
        record.msg = _TOKEN_RE.sub("token=***", str(record.msg))
        return True


def main() -> None:
    settings = Settings.from_env()
    for name in ("uvicorn.access", "uvicorn.error"):
        logging.getLogger(name).addFilter(_RedactTokens())
    uvicorn.run(
        create_app(settings),
        host=settings.host,
        port=settings.port,
        ws_max_size=settings.ws_max_frame,
        proxy_headers=True,
        forwarded_allow_ips=os.environ.get("KERMIT_FORWARDED_ALLOW_IPS", "127.0.0.1"),
    )


if __name__ == "__main__":
    main()

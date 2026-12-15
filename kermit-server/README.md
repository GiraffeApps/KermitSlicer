# kermit-server

The shared backend for KermitSlicer's collaborative projects: accounts (local or PrintSphere),
projects and their members, printers, plates, the project 3MF, project presets, and the realtime
relay that carries cursors, selections and edits between everyone who has a project open.

The API and the realtime protocol are specified in
[docs/HLSD/kermit-collaboration.md](../docs/HLSD/kermit-collaboration.md).

```
kermit_server/
  app.py          REST endpoints and the WebSocket route (create_app())
  realtime.py     rooms, presence, op validation, op log, meta broadcasts
  db.py           SQLite schema and queries
  auth.py         bcrypt, JWT, username rules, failed-login limiter
  printsphere.py  PrintSphere OAuth client and pending sign-ins (isolated adapter)
  sso.py          office SSO through a dashboard session cookie (WZMH Workspace Dashboard)
  config.py       settings from the environment
  updates.py      slicer installers for auto-update, and the publish command
```

## Configuration

| Variable | Default | Meaning |
|---|---|---|
| `KERMIT_JWT_SECRET` | (required) | HS256 signing secret, at least 32 random bytes. The server refuses to start without it unless `KERMIT_DEV=1`. |
| `KERMIT_DEV` | `0` | `1` allows a fixed, insecure development secret. Never in production. |
| `KERMIT_DB` | `./data/kermit.db` | SQLite database file. |
| `KERMIT_DATA_DIR` | `./data/files` | Directory for project files. |
| `KERMIT_HOST` | `0.0.0.0` | Listen address. |
| `KERMIT_PORT` | `8787` | Listen port. |
| `KERMIT_PASSWORD_LOGIN` | `1` | `0` turns off username and password sign-in (and registration), leaving SSO or PrintSphere. |
| `KERMIT_ALLOW_REGISTRATION` | `1` | `0` disables `POST /api/auth/register` (existing and PrintSphere users can still sign in). |
| `KERMIT_MAX_FILE_MB` | `200` | Largest accepted project file. |
| `KERMIT_UPDATES_DIR` | `./data/updates` | Slicer installers handed out to clients (see Slicer updates). |
| `KERMIT_FORWARDED_ALLOW_IPS` | `127.0.0.1` | Proxies whose `X-Forwarded-For` is trusted (uvicorn `forwarded_allow_ips`). Set it to your reverse proxy's address, or `*` if the server is reachable only through the proxy. |
| `PRINTSPHERE_URL` | (unset) | Base URL of the PrintSphere instance, for example `https://printsphere.ca`. |
| `PRINTSPHERE_CLIENT_ID` | (unset) | OAuth client id kermit-server is registered under at PrintSphere. |
| `PRINTSPHERE_CLIENT_SECRET` | (unset) | That client's secret. Keep it out of version control. |
| `KERMIT_PUBLIC_URL` | (unset) | The address clients reach this server at, for example `https://kermit.example.com`. Sign-in links and the OAuth redirect URI are built from it; register `{KERMIT_PUBLIC_URL}/api/auth/printsphere/callback` as the client's redirect URI at PrintSphere. |

| `KERMIT_SSO_VERIFY_URL` | (unset) | The SSO dashboard's token check, for example `http://127.0.0.1:3006/api/auth/verify`. |
| `KERMIT_SSO_LOGIN_URL` | (unset) | The dashboard page that signs a browser in; it gets `?return_to=`. |
| `KERMIT_SSO_COOKIE` | `wzmh_sso_token` | The dashboard's session cookie. |
| `KERMIT_SSO_NAME` | `WZMH` | Shown on the slicer's sign-in button. |
| `KERMIT_SSO_EMAIL_DOMAINS` | (any) | Comma-separated email domains. A project owner can add someone by SSO email before they have signed in; their account is created then and taken over at their first sign-in. With one domain, a bare name such as `jdoe` means `jdoe@<domain>`. |

SSO sign-in is enabled when `KERMIT_SSO_VERIFY_URL`, `KERMIT_SSO_LOGIN_URL` and `KERMIT_PUBLIC_URL` are set. The server must be served on the dashboard's domain so the browser sends it the dashboard's cookie (see `kermit_server/sso.py`).

PrintSphere sign-in is enabled only when all four of these variables are set. Started sign-ins are kept in memory for 10 minutes, so a restart cancels the ones in
progress, and with several server processes the slicer's poll must reach the one that started it.

Other limits are fixed in code: tokens last 30 days, 10 failed logins per username and client
address within 5 minutes return 429, as do more than 20 PrintSphere sign-in starts per client
address within 5 minutes, WebSocket frames are at most 256 KiB, and a socket that sends
nothing for 60 seconds is closed (clients send `ping` frames to stay connected).

## Running locally

```bash
python3 -m venv .venv
.venv/bin/pip install -r requirements-dev.txt
KERMIT_DEV=1 .venv/bin/python -m kermit_server
curl http://127.0.0.1:8787/api/health
```

`uvicorn --factory kermit_server.app:create_app` also works, but `python -m kermit_server` applies
the WebSocket frame limit, trusted-proxy setting and token redaction in the access log.

## Tests

```bash
.venv/bin/python -m pytest
```

The suite uses FastAPI's `TestClient` (HTTP and WebSocket) against a temporary database, and mocks
PrintSphere with `httpx.MockTransport`.

## Deploying with Docker Compose

```bash
echo "KERMIT_JWT_SECRET=$(openssl rand -hex 32)" > .env
docker compose up -d --build
```

The image runs as an unprivileged user and keeps the database and files in the `kermit-data`
volume (`/data`). The compose file publishes the port on `127.0.0.1` only; put a TLS reverse proxy
in front of it so clients connect with `https://` and `wss://`. Back up the volume to back up
everything.

The proxy must pass WebSocket upgrades on `/ws/`, allow uploads as large as `KERMIT_MAX_FILE_MB`,
and keep idle WebSocket connections open for longer than the 60 s idle timeout.

nginx:

```nginx
server {
    listen 443 ssl;
    server_name kermit.example.com;
    # ssl_certificate ...; ssl_certificate_key ...;

    client_max_body_size 200m;

    location /ws/ {
        proxy_pass http://127.0.0.1:8787;
        proxy_http_version 1.1;
        proxy_set_header Upgrade $http_upgrade;
        proxy_set_header Connection "upgrade";
        proxy_set_header Host $host;
        proxy_set_header X-Forwarded-For $proxy_add_x_forwarded_for;
        proxy_set_header X-Forwarded-Proto $scheme;
        proxy_read_timeout 120s;
        proxy_send_timeout 120s;
    }

    location / {
        proxy_pass http://127.0.0.1:8787;
        proxy_set_header Host $host;
        proxy_set_header X-Forwarded-For $proxy_add_x_forwarded_for;
        proxy_set_header X-Forwarded-Proto $scheme;
        proxy_request_buffering off;
    }
}
```

Caddy handles WebSocket upgrades on its own:

```
kermit.example.com {
    reverse_proxy 127.0.0.1:8787
}
```

With the default `KERMIT_FORWARDED_ALLOW_IPS=*` in the compose file, only the proxy should be able
to reach the container's port, which the `127.0.0.1` port binding ensures.

## Behaviour notes

- Timestamps are ISO 8601 UTC strings (`2026-01-31T12:00:00Z`).
- `DELETE` calls return `{"ok": true}`.
- `GET /api/projects` entries and `GET /api/projects/{id}` carry the caller's `role`; members are
  `{project_id, user_id, role, user}`.
- `POST /api/projects/{id}/members` adds a member or changes an existing member's role (`editor` or
  `viewer`); open sessions pick up the new role at once. A removed member's sockets close with 4403,
  and a deleted project's with 4404 after a `meta {kind: "project", data: {id, deleted: true}}`.
- A `meta` event's `data` is the updated object for `project`, `{version, updated_by}` for `file`,
  and the full updated list for `members`, `printers`, `plates` and `presets`. Meta events go to
  every socket in the room, including the one whose user made the change.
- `seq` counts accepted ops over the project's lifetime; it does not restart when a new file is
  uploaded, but the op log (`state` in `welcome`) does.
- Each `state` entry is `{seq, user_id, file_version, op}`.
- A peer's `cursor` is `{pos, plate}` as last sent, or `null` before the first cursor frame. A cursor
  frame with `pos: null` hides the cursor.
- `preview` frames are relayed to the other sockets and never stored; viewers' previews are dropped.
- Frames that are not JSON objects, oversized frames and malformed `cursor` / `selection` /
  `preview` frames close the socket (1008, or 1009 for size). Malformed ops are answered with
  `nack`. Unknown frame types are ignored. Idle sockets close with 4408; a client whose outgoing queue overflows is
  dropped with 1013.

## Filament inventory and its phone site

`/m/` is a phone-friendly page for the office's filament rolls; the slicer's Filaments tab shows the
same page. Rolls are tracked by printed QR labels whose code links to `<KERMIT_PUBLIC_URL>/m/r/<code>`,
so a phone's own camera app opens a roll's page, which also works over plain http where browsers
refuse live camera access. Bambu spool barcodes are read from a photo. See `kermit_server/filaments.py`
for the model and the AMS weight sync the slicer feeds.

- Sign-in: the SSO cookie on requests carrying `X-Kermit-Web: 1` (the page adds it), or a bearer token.
- Live updates: `GET /api/filaments/stream` is a server-sent event stream; behind nginx it relies on
  the `X-Accel-Buffering: no` header the server sends.
- `scripts/make_bambu_catalog.py` regenerates `kermit_server/static/bambu_catalog.json` from the
  slicer's Bambu colour list when that list changes.

## Slicer updates

KermitSlicer checks the server it signs in to for a newer version shortly after it starts and every
four hours. A newer installer is downloaded in the background and its SHA-256 checked against the
manifest. On Windows it then installs silently, per user, when KermitSlicer closes (or straight
away from the notification's "Restart and install now" link) and KermitSlicer starts again. On
other platforms the user is pointed at the downloaded installer.

Publish a release from the server's shell, inside the container when using Docker:

```bash
python -m kermit_server.updates publish --platform windows-x64 --version 2.6.1 \
    --notes "What changed" KermitSlicer_Windows_Installer_V2.6.1_x64.exe
python -m kermit_server.updates show
```

`--version` must be the version the installer installs (`SoftFever_VERSION` in `version.inc`): a
client installs it only when it is newer than its own. Publishing copies the installer next to a
`manifest.json` under `KERMIT_UPDATES_DIR/<platform>/` and removes the previous installer. Platforms
are `windows-x64`, `windows-arm64`, `macos-arm64`, `macos-x64` and `linux-x64`.

`GET /api/updates/<platform>` returns the manifest (`version`, `file`, `sha256`, `size`, `notes`,
`published`, `url`) and `GET /api/updates/<platform>/files/<file>` the installer.
`GET /api/updates/<platform>/latest` serves the current installer under a link that never changes,
for sharing with new users (for the office: `http://apps.wzmh.com/kermit/api/updates/windows-x64/latest`). Neither needs a
sign-in, because a client checks before anyone has signed in. Serve the server over https: the
client checks the certificate of an https server, and the checksum only proves the file matches
what this server published.

## Deploying on SV-APP1 (WZMH office)

`deploy/sv-app1/` holds what the office server needs. kermit-server runs as the `service` user
under systemd (not Docker), on `127.0.0.1:3070`, behind the nginx that serves `apps.wzmh.com`, at
`http://apps.wzmh.com/kermit`. Sign-in goes through the WZMH Workspace Dashboard: KermitSlicer
opens a link to `/kermit/api/auth/sso/go/...` in the browser, which carries the dashboard's
`wzmh_sso_token` cookie, kermit-server checks it with the dashboard's `/api/auth/verify` over
loopback, and the user confirms the code KermitSlicer shows. Accounts are keyed by email.

One-time setup, with sudo:

1. `~/KermitSlicer/.env` from `env.example`, with a fresh `KERMIT_JWT_SECRET`, mode 600.
2. `kermit-server.service` into `/etc/systemd/system/`, then `systemctl enable kermit-server`.
3. `nginx-map.conf` into `/etc/nginx/conf.d/`, the `location` blocks of `nginx-location.conf` into
   the `apps.wzmh.com` site above its catch-all, then `nginx -t` and a reload.
4. A sudoers line letting `service` run `systemctl restart kermit-server`.

Each deploy after that, as `service`, in the deploy-only shallow checkout `~/KermitSlicer/repo`
(`git pull` refuses there, so fetch and reset): `git fetch --depth 1 origin <branch> && git reset
--hard FETCH_HEAD && kermit-server/deploy/sv-app1/deploy.sh`.
It builds the release in its own venv, switches `current`, restarts and health-checks, and rolls
back if the check fails.

Build KermitSlicer for the office with `-DKERMIT_DEFAULT_SERVER=http://apps.wzmh.com/kermit` so a
new install finds the server, and publish each installer as `service` with the server's settings:

```bash
set -a; . ~/KermitSlicer/.env; set +a
cd ~/KermitSlicer/current && .venv/bin/python -m kermit_server.updates publish \
    --platform windows-x64 --version 2.6.1 --notes "..." /path/to/KermitSlicer_Windows_Installer_V2.6.1_x64.exe
```

The office network serves plain http, so tokens and installers cross the LAN unencrypted; the
installer's SHA-256 only proves it matches what the server published.

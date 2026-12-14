#!/usr/bin/env bash
# Deploys kermit-server on SV-APP1 as the `service` user, from a checkout of the KermitSlicer repo:
#   kermit-server/deploy/sv-app1/deploy.sh [git-ref]
# Each release goes to ~/KermitSlicer/releases/<sha> with its own venv; `current` and `previous`
# link to the live and the last release. The service is restarted and health-checked, and the
# previous release is put back if the check fails. Data stays in ~/KermitSlicer/data.
set -euo pipefail

APP_DIR="${APP_DIR:-$HOME/KermitSlicer}"
REPO_DIR="$(cd "$(dirname "$0")/../../.." && pwd)"
REF="${1:-HEAD}"
SERVICE=kermit-server
KEEP=3

cd "$REPO_DIR"
SHA="$(git rev-parse --short=12 "$REF")"
RELEASE="$APP_DIR/releases/$SHA"
mkdir -p "$APP_DIR/releases" "$APP_DIR/data/files" "$APP_DIR/data/updates"
[ -f "$APP_DIR/.env" ] || { echo "Missing $APP_DIR/.env (see env.example)"; exit 1; }
PORT="$(sed -n 's/^KERMIT_PORT=//p' "$APP_DIR/.env")"

if [ ! -d "$RELEASE" ]; then
    tmp="$(mktemp -d "$APP_DIR/releases/.new-XXXX")"
    git archive "$SHA" kermit-server | tar -x -C "$tmp" --strip-components=1
    python3 -m venv "$tmp/.venv"
    "$tmp/.venv/bin/pip" install --quiet --upgrade pip
    "$tmp/.venv/bin/pip" install --quiet -r "$tmp/requirements.txt"
    mv "$tmp" "$RELEASE"
fi

old="$(readlink "$APP_DIR/current" || true)"
ln -sfn "$RELEASE" "$APP_DIR/current.new" && mv -T "$APP_DIR/current.new" "$APP_DIR/current"
[ -n "$old" ] && [ "$old" != "$RELEASE" ] && ln -sfn "$old" "$APP_DIR/previous"

sudo systemctl restart "$SERVICE"
for _ in $(seq 1 20); do
    if curl -fsS "http://127.0.0.1:${PORT:-3070}/api/health" >/dev/null 2>&1; then
        echo "kermit-server $SHA is up"
        ls -1dt "$APP_DIR"/releases/*/ | tail -n +$((KEEP + 1)) | grep -v -e "$RELEASE" -e "${old:-^$}" | xargs -r rm -rf
        exit 0
    fi
    sleep 1
done

echo "Health check failed; rolling back to ${old:-nothing}" >&2
if [ -n "$old" ]; then
    ln -sfn "$old" "$APP_DIR/current.new" && mv -T "$APP_DIR/current.new" "$APP_DIR/current"
    sudo systemctl restart "$SERVICE"
fi
exit 1

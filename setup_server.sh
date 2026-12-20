#!/usr/bin/env bash
set -euo pipefail
umask 077

APP_DIR="$(cd "$(dirname "$0")" && pwd)"
PORT=8001
SERVICE_USER=storybox-app
PIP_INDEX_URL="${PIP_INDEX_URL:-https://mirrors.aliyun.com/pypi/simple/}"

if [ "$(id -u)" -ne 0 ]; then echo "Run: sudo bash setup_server.sh" >&2; exit 1; fi
. /etc/os-release
if [ "${ID:-}:${VERSION_ID:-}" != ubuntu:22.04 ] && [ "${ID:-}:${VERSION_ID:-}" != ubuntu:24.04 ]; then
  echo "This installer supports Ubuntu 22.04 and 24.04 only. It does not change your OS." >&2; exit 1
fi
if [ "$APP_DIR" != /opt/StoryTelling ]; then
  echo "Install the code in /opt/StoryTelling first." >&2; exit 1
fi

export DEBIAN_FRONTEND=noninteractive
apt-get update -q
apt-get install -y -q python3 python3-venv postgresql openssl curl ca-certificates
systemctl enable --now postgresql
id "$SERVICE_USER" >/dev/null 2>&1 || useradd --system --user-group --no-create-home --home-dir /var/lib/storybox --shell /usr/sbin/nologin "$SERVICE_USER"

if [ -f "$APP_DIR/.env" ]; then
  if ! grep -qE '^DATABASE_URL=.+$' "$APP_DIR/.env"; then
    echo "Existing .env has no DATABASE_URL. Restore the original file before running again." >&2; exit 1
  fi
else
  if [ "$(runuser -u postgres -- psql -tAc "SELECT 1 FROM pg_roles WHERE rolname='storybox'")" = 1 ] ||
     [ "$(runuser -u postgres -- psql -tAc "SELECT 1 FROM pg_database WHERE datname='storybox'")" = 1 ]; then
    echo "Existing Story Box database or role detected. Restore its .env; no password or data changed." >&2; exit 1
  fi
  read -r -s -p 'DeepSeek API key (input hidden): ' DS_KEY
  echo
  if [[ ! "$DS_KEY" =~ ^[A-Za-z0-9_-]+$ ]]; then echo "Invalid/empty key format." >&2; exit 1; fi
  DB_PASS="$(openssl rand -hex 24)"
  printf "CREATE ROLE storybox WITH LOGIN PASSWORD '%s';\n" "$DB_PASS" | runuser -u postgres -- psql -q -v ON_ERROR_STOP=1
  runuser -u postgres -- createdb -O storybox storybox
  printf 'DEEPSEEK_API_KEY=%s\nDATABASE_URL=postgresql://storybox:%s@127.0.0.1:5432/storybox\nDEEPSEEK_MODEL=deepseek-flash\nALLOW_SELF_REGISTRATION=0\n' "$DS_KEY" "$DB_PASS" > "$APP_DIR/.env"
fi
umask 022
chown "$SERVICE_USER:$SERVICE_USER" "$APP_DIR/.env"
chmod 600 "$APP_DIR/.env"
chmod 755 "$APP_DIR"
chmod a+r "$APP_DIR"/*.py
chmod -R a+rX "$APP_DIR/static"

python3 -m venv "$APP_DIR/.venv"
"$APP_DIR/.venv/bin/pip" install --disable-pip-version-check -r "$APP_DIR/requirements.txt" -i "$PIP_INDEX_URL"

if [ -d "$APP_DIR/audio" ]; then
  install -d -o "$SERVICE_USER" -g "$SERVICE_USER" -m 0750 /var/lib/storybox/audio
  find "$APP_DIR/audio" -maxdepth 1 -type f -name '*.mp3' -exec cp -n -t /var/lib/storybox/audio -- {} +
  find /var/lib/storybox/audio -maxdepth 1 -type f -name '*.mp3' -exec chown "$SERVICE_USER:$SERVICE_USER" {} +
fi

cat > /etc/systemd/system/storybox.service <<UNIT
[Unit]
Description=Story Box server
After=network-online.target postgresql.service
Wants=network-online.target

[Service]
User=$SERVICE_USER
Group=$SERVICE_USER
WorkingDirectory=$APP_DIR
StateDirectory=storybox
StateDirectoryMode=0750
Environment=AUDIO_DIR=/var/lib/storybox/audio
Environment=PYTHONDONTWRITEBYTECODE=1
UMask=0077
NoNewPrivileges=true
ExecStart=$APP_DIR/.venv/bin/uvicorn server:app --host 127.0.0.1 --port $PORT --forwarded-allow-ips 127.0.0.1
Restart=on-failure
RestartSec=3

[Install]
WantedBy=multi-user.target
UNIT
systemctl daemon-reload
systemctl enable storybox
systemctl restart storybox
for i in {1..20}; do
  if curl --max-time 2 -fsS "http://127.0.0.1:$PORT/healthz"; then
    echo; echo "Story Box is listening on loopback. Do not open TCP 8001 or 5432 publicly."
    exit 0
  fi
  sleep 1
done
echo "Startup failed. Check: sudo journalctl -u storybox -n 80 --no-pager" >&2
exit 1

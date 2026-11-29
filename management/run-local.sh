#!/usr/bin/env bash
# Start Postgres and NATS on this laptop, then the phone web app.
# NATS listens on every interface, port 4222, with no authentication.
# Postgres stays on localhost. Run this inside `nix shell nixpkgs#nats-server nixpkgs#postgresql`.
set -euo pipefail
cd "$(dirname "$0")"
LOCAL="$PWD/.local"
mkdir -p "$LOCAL/run"

if [[ ! -x "$LOCAL/venv/bin/python" ]]; then
  /usr/bin/python3 -m venv "$LOCAL/venv"
  "$LOCAL/venv/bin/pip" install -r requirements.txt
fi

if [[ ! -f "$LOCAL/pg/PG_VERSION" ]]; then
  initdb -D "$LOCAL/pg" --username=battery --auth=trust --no-locale --encoding=UTF8
fi

if ! pg_isready -h 127.0.0.1 -p 5432 >/dev/null 2>&1; then
  pg_ctl -D "$LOCAL/pg" -l "$LOCAL/postgres.log" \
    -o "-p 5432 -k $LOCAL/run -c listen_addresses=127.0.0.1" start
fi

if ! psql -h 127.0.0.1 -p 5432 -U battery -d postgres -tAc \
  "select 1 from pg_database where datname = 'battery'" | grep -q 1; then
  createdb -h 127.0.0.1 -p 5432 -U battery battery
fi

if ! ss -ltn | grep -q ':4222'; then
  nats-server -a 0.0.0.0 -p 4222 >"$LOCAL/nats.log" 2>&1 &
  echo $! >"$LOCAL/nats.pid"
  sleep 0.3
fi

exec "$LOCAL/venv/bin/uvicorn" server:app --host 0.0.0.0 --port 8080

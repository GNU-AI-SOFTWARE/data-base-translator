#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
#
# e2e-env.sh (data-base) — VM or host environment for test_curate_e2e.
#   VM:  DB=/db (mounted translator)
#   host: DB=<tmp>/db emulated as a file pair (.in commands / .out
#         responses) pumped into a persistent db-translator stdio
#         process backed by a disposable PostgreSQL cluster.
# Helpers: dwrite <json>, dread, host_cleanup

set -u

E2E_HERE=$(cd "$(dirname "$0")" && pwd)
DB_BIN=$(cd "$E2E_HERE/../src" && pwd)/db-translator

if [ "${GNUAI_VM_TEST:-0}" = "1" ] && [ -e /db ]; then
    ON_VM=1
    DB=/db
    dwrite() { printf '%s\n' "$1" >> "$DB" 2>/dev/null; }
    dread() { cat "$DB" 2>/dev/null; }
    host_cleanup() { :; }
else
    ON_VM=0
    GNUAI_HOST_WORK=$(mktemp -d /tmp/gnuai-db-e2e.XXXXXX)
    export GNUAI_HOST_WORK
    DB=$GNUAI_HOST_WORK/db
    : > "$DB.in"; : > "$DB.out"

    PGBIN=""
    for d in /usr/lib/postgresql/*/bin /usr/local/pgsql/bin; do
        [ -x "$d/initdb" ] && { PGBIN=$d; break; }
    done
    aspg() {
        if [ "$(id -u)" = "0" ] && id postgres >/dev/null 2>&1; then
            if command -v runuser >/dev/null 2>&1; then
                runuser -u postgres -- "$@"
            else
                su postgres -s /bin/sh -c "$*"
            fi
        else
            "$@"
        fi
    }
    PGPORT=$((55900 + ($$ % 400)))
    CI="dbname=gnuai host=127.0.0.1 port=$PGPORT"
    if [ -n "$PGBIN" ]; then
        aspg "$PGBIN/initdb" -D "$GNUAI_HOST_WORK/cluster" \
            -A trust --no-locale >/dev/null 2>&1
        aspg "$PGBIN/pg_ctl" -D "$GNUAI_HOST_WORK/cluster" \
            -l "$GNUAI_HOST_WORK/pg.log" \
            -o "-c listen_addresses=127.0.0.1 -p $PGPORT -k $GNUAI_HOST_WORK" start >/dev/null 2>&1
        w=0; while [ $w -lt 20 ]; do
            "$PGBIN/pg_isready" -h 127.0.0.1 -p "$PGPORT" >/dev/null 2>&1 && break
            sleep 0.5; w=$((w+1))
        done
        aspg "$PGBIN/createdb" -h 127.0.0.1 -p "$PGPORT" gnuai >/dev/null 2>&1
    fi

    ( tail -f "$DB.in" | "$DB_BIN" --conninfo "$CI" >> "$DB.out" 2>/dev/null ) >/dev/null 2>&1 &
    DB_PUMP=$!
    # wait until the engine answers
    w=0; while [ $w -lt 20 ]; do
        printf '%s\n' '{"status": true}' >> "$DB.in"
        sleep 0.5
        [ -s "$DB.out" ] && break
        w=$((w+1))
    done

    dwrite() { printf '%s\n' "$1" >> "$DB.in" 2>/dev/null; }
    dread() { tail -1 "$DB.out" 2>/dev/null; }   # one JSON line per command
    host_cleanup() {
        kill $DB_PUMP 2>/dev/null
        for p in $(pgrep -f "db-translator --conninfo"); do kill -9 $p 2>/dev/null; done
        if [ -n "$PGBIN" ] && [ -d "$GNUAI_HOST_WORK/cluster" ]; then
            aspg "$PGBIN/pg_ctl" -D "$GNUAI_HOST_WORK/cluster" stop -m immediate >/dev/null 2>&1
        fi
        rm -rf "$GNUAI_HOST_WORK"
    }
fi

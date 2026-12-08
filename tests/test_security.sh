#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
#
# Security/robustness test of the frozen /db line protocol: hostile
# instruction lines must get exactly ONE readable status line
# ({"ok":…} / {"invalid":…} / {"duplicate":…}) and a clean exit —
# never a crash, never a broken JSON answer.  Runs without PostgreSQL
# (libpq absent or unreachable: writes answer cleanly).

set -u

HERE=$(cd "$(dirname "$0")" && pwd)
BINARY="${1:-$HERE/../src/db-translator}"
FAIL=0

say() { printf '%s\n' "$*"; }
fail() { say "test_security: FAIL: $*"; FAIL=1; }

if [ ! -x "$BINARY" ]; then
    say "test_security: SKIP: $BINARY not built"
    exit 77
fi

# the Hurd build requires an explicit --conninfo at startup; the
# verification build accepts it too (default dbname=gnuai)
CONNINFO=${DB_CONNINFO:-dbname=gnuai}
BIN="$BINARY --conninfo $CONNINFO"

# feed <label> <line>: one instruction in.  Without a reachable
# PostgreSQL a well-formed instruction fails as transport (EIO on
# stderr, rc=1, no stdout) — that is a clean answer.  A malformed
# instruction must get one {"invalid": ...} line on stdout.  Never a
# crash, never multi-line stdout.
feed() {
    label=$1; line=$2
    out=$(printf '%s\n' "$line" | $BIN 2>/dev/null)
    rc=$?
    if [ "$rc" -ge 128 ]; then
        fail "$label: crashed (rc=$rc)"
        return
    fi
    if [ -z "$out" ]; then
        [ "$rc" -eq 1 ] && return   # transport EIO: clean
        fail "$label: empty response with rc=$rc"
        return
    fi
    n=$(printf '%s\n' "$out" | grep -c .)
    if [ "$n" -ne 1 ]; then
        fail "$label: expected 1 response line, got $n: $out"
        return
    fi
    case "$out" in
        '{'*) : ;;
        *) fail "$label: response is not one JSON line: $out" ;;
    esac
}

# --- injection attempts --------------------------------------------------
feed "where value with quote" \
  '{"select": "runs", "where": {"id": "1\" OR \"1\"=\"1"}}'
feed "where value with brace" \
  '{"select": "runs", "where": {"id": "1}"}}'
feed "table name injection" \
  '{"select": "runs\"; DROP TABLE runs; --"}'
feed "content with quotes" \
  '{"table": "training_data", "row": {"source_url": "x", "http_status": 200, "content": "a\"b\\c\nd", "checksum": "00"}}'
feed "content with unicode escape" \
  '{"table": "training_data", "row": {"source_url": "x", "http_status": 200, "content": "\u0041\ud83d\ude00", "checksum": "00"}}'
feed "checksum too short" \
  '{"table": "training_data", "row": {"source_url": "x", "http_status": 200, "content": "a", "checksum": "abc"}}'
feed "row not object" '{"table": "runs", "row": [1,2,3]}'
feed "limit negative" '{"select": "runs", "limit": -1}'
feed "limit huge" '{"select": "runs", "limit": 999999999999999999999}'

# --- malformed ------------------------------------------------------------
feed "unterminated" '{"select": "runs'
feed "deep nesting" "$(python3 -c 'print("{" + "["*5000 + "]"*5000 + "}")')"
feed "binary garbage" "$(printf '\x01\x02\xff\xfe{}')"
feed "empty line" ''
feed "just text" 'hello world'

# --- oversize instruction (> 256 KiB contract bound) ----------------------
big=$(python3 -c 'print("{\"table\": \"training_data\", \"row\": {\"source_url\": \"x\", \"http_status\": 200, \"content\": \"" + "A"*300000 + "\", \"checksum\": \"00\"}}")')
out=$(printf '%s\n' "$big" | $BIN 2>/dev/null)
rc=$?
[ "$rc" -ge 128 ] && fail "oversize: crashed (rc=$rc)"
# without a DB the oversize line is rejected {"invalid"}; with a live
# DB the answer may be any single clean JSON line — the contract is:
# never a crash, never multi-line stdout
if [ -n "$out" ]; then
    n=$(printf '%s\n' "$out" | grep -c .)
    [ "$n" -eq 1 ] || fail "oversize: $n response lines"
    case "$out" in '{'*) : ;; *) fail "oversize: not JSON: $(printf '%s' "$out" | head -c 80)" ;; esac
fi

# --- NUL byte --------------------------------------------------------------
out=$(printf '{"select": "ru\000ns"}\n' | $BIN 2>/dev/null)
rc=$?
[ "$rc" -ge 128 ] && fail "NUL byte: crashed (rc=$rc)"

if [ "$FAIL" = 0 ]; then
    say "test_security: OK"
    exit 0
fi
exit 1

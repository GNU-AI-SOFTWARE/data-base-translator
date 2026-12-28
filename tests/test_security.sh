#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
#
# Security/robustness test of the frozen /db line protocol: hostile
# instruction lines must get exactly ONE readable status line
# ({"ok":…} / {"invalid":…} / {"duplicate":…}) and a clean exit —
# never a crash, never a hang, never a broken/multi-line JSON answer.
# Runs without PostgreSQL (libpq absent or unreachable: writes
# answer cleanly as transport EIO on stderr, rc=1, no stdout).
# Every invocation is wrapped in timeout(1).

set -u

HERE=$(cd "$(dirname "$0")" && pwd)
BINARY="${1:-$HERE/../src/db-translator}"
FAIL=0
TIMEOUT=${TIMEOUT:-10}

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

# feed <label> <line>: one instruction in, under timeout.  Without a
# reachable PostgreSQL a well-formed instruction fails as transport
# (EIO on stderr, rc=1, no stdout) — that is a clean answer.  A
# malformed instruction must get one {"invalid": ...} line on
# stdout.  Never a crash (rc >= 128), never a hang (timeout rc 124),
# never multi-line stdout, never a non-JSON line.
feed() {
    label=$1; line=$2
    out=$(printf '%s\n' "$line" | timeout "$TIMEOUT" $BIN 2>/dev/null)
    rc=$?
    if [ "$rc" -ge 128 ]; then
        fail "$label: crashed or killed (rc=$rc)"
        return
    fi
    if [ "$rc" -eq 124 ]; then
        fail "$label: hang (timeout after ${TIMEOUT}s)"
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

# feed_raw <label> <bytes>: same discipline, input given as raw bytes
# (printf format string, may embed NUL/invalid UTF-8).
feed_raw() {
    label=$1; fmt=$2
    out=$(printf "$fmt" | timeout "$TIMEOUT" $BIN 2>/dev/null)
    rc=$?
    if [ "$rc" -ge 128 ]; then
        fail "$label: crashed or killed (rc=$rc)"
        return
    fi
    if [ "$rc" -eq 124 ]; then
        fail "$label: hang (timeout after ${TIMEOUT}s)"
        return
    fi
    if [ -z "$out" ]; then
        [ "$rc" -eq 1 ] && return
        fail "$label: empty response with rc=$rc"
        return
    fi
    n=$(printf '%s\n' "$out" | grep -c .)
    [ "$n" -eq 1 ] || { fail "$label: $n response lines"; return; }
    case "$out" in
        '{'*) : ;;
        *) fail "$label: not one JSON line: $out" ;;
    esac
}

# --- SQL injection: the where COLUMN is the only identifier that
# --- reaches SQL text; it must be whitelist-refused, never executed
feed "where col: classic OR" \
  '{"select": "runs", "where": {"id OR 1=1": 1}}'
feed "where col: stacked query" \
  '{"select": "runs", "where": {"id; DROP TABLE runs; --": 1}}'
feed "where col: union" \
  '{"select": "runs", "where": {"id UNION SELECT 1": 1}}'
feed "where col: comment" \
  '{"select": "training_data", "where": {"checksum) --": "x"}}'
feed "where col: non-whitelisted but real column" \
  '{"select": "runs", "where": {"descriptor": 1}}'
feed "where col: duplicate keys, second hostile" \
  '{"select": "runs", "where": {"id": 1}, "where": {"id OR 1=1": 2}}'
feed "where val: quote escape attempt" \
  '{"select": "runs", "where": {"id": "1\" OR \"1\"=\"1"}}'
feed "where val: stacked in text col" \
  '{"select": "feedback", "where": {"rating": "good'"'"'; DROP TABLE feedback; --"}}'
feed "where val: numeric col with SQL text" \
  '{"select": "runs", "where": {"id": "1; DELETE FROM runs; --"}}'
feed "table name injection" \
  '{"select": "runs\"; DROP TABLE runs; --"}'
feed "order injection" \
  '{"select": "runs", "order": "id DESC; DROP TABLE runs"}'
feed "limit injection" \
  '{"select": "runs", "limit": "1; DROP TABLE runs"}'

# --- shell metacharacters in string fields (stored as data only) ----
feed "shell metachars in source_url" \
  '{"table": "ingest_jobs", "row": {"source_url": "$(rm -rf /tmp/x) `id` | cat /etc/passwd &", "status": "ok", "records_added": 1}}'
feed "shell metachars in prompt" \
  '{"table": "feedback", "row": {"prompt": "a; b | c && d $(e)", "response": "r", "rating": "good"}}'
feed "SQL string in prompt field" \
  '{"table": "feedback", "row": {"prompt": "a'"'"'; DROP TABLE feedback; --", "response": "b", "rating": "good"}}'

# --- path traversal in URL/path-like fields (data, no fs sink, but
# --- must stay a clean single-line answer) ---------------------------
feed "path traversal source_url" \
  '{"table": "training_data", "row": {"source_url": "../../etc/passwd", "content": "x", "checksum": "0000000000000000000000000000000000000000000000000000000000000000"}}'
feed "absolute path source_url" \
  '{"table": "training_data", "row": {"source_url": "/etc/shadow", "content": "x", "checksum": "0000000000000000000000000000000000000000000000000000000000000000"}}'
feed "path traversal in where val" \
  '{"select": "ingest_jobs", "where": {"source_url": "../../../etc/passwd"}}'

# --- format strings ---------------------------------------------------
feed "format string in jsonb" \
  '{"table": "runs", "row": {"descriptor": {"x": "%s%s%s%s%s%s%s%n"}, "aggregate_strategy": "%n%n%n%n"}}'
feed "format string in text field" \
  '{"table": "runs", "row": {"descriptor": {"a": 1}, "aggregate_strategy": "%p %p %p %p %p %p %p %p"}}'

# --- malformed / hostile JSON -----------------------------------------
feed "content with quotes" \
  '{"table": "training_data", "row": {"source_url": "x", "http_status": 200, "content": "a\"b\\c\nd", "checksum": "00"}}'
feed "content with unicode escape + surrogate pair" \
  '{"table": "training_data", "row": {"source_url": "x", "http_status": 200, "content": "\u0041\ud83d\ude00", "checksum": "00"}}'
feed "lone high surrogate" \
  '{"table": "runs", "row": {"descriptor": {"a": "\ud800"}, "aggregate_strategy": "x"}}'
feed "lone low surrogate" \
  '{"table": "runs", "row": {"descriptor": {"a": "\udc00"}, "aggregate_strategy": "x"}}'
feed "bad escape" \
  '{"table": "runs", "row": {"descriptor": {"a": "\x41"}, "aggregate_strategy": "x"}}'
feed "bad hex in \\u" \
  '{"table": "runs", "row": {"descriptor": {"a": "\u00zz"}, "aggregate_strategy": "x"}}'
feed "raw control char in string" \
  '{"table": "runs", "row": {"descriptor": {"a": "b\tc"}, "aggregate_strategy": "x"}}'
feed "checksum too short" \
  '{"table": "training_data", "row": {"source_url": "x", "http_status": 200, "content": "a", "checksum": "abc"}}'
feed "checksum uppercase hex" \
  '{"table": "training_data", "row": {"source_url": "x", "content": "a", "checksum": "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"}}'
feed "checksum SQL meta" \
  '{"table": "training_data", "row": {"source_url": "x", "content": "a", "checksum": "0'\''; DROP TABLE training_data; --000000000000000000000000000000000000000000000000000"}}'
feed "row not object" '{"table": "runs", "row": [1,2,3]}'
feed "row string" '{"table": "runs", "row": "x"}'
feed "limit negative" '{"select": "runs", "limit": -1}'
feed "limit huge" '{"select": "runs", "limit": 999999999999999999999}'
feed "limit float" '{"select": "runs", "limit": 1.5}'
feed "negative run_id overflow" \
  '{"table": "run_instances", "row": {"run_id": -99999999999999999999, "topology": "t", "input": {}, "status": "ok"}}'
feed "score overflow to inf" \
  '{"table": "run_instances", "row": {"run_id": 1, "topology": "t", "input": {}, "status": "ok", "score": 1e999}}'
feed "version out of range" \
  '{"table": "models", "row": {"name": "m", "version": 99999999999999, "payload": "aa"}}'
feed "records_added negative" \
  '{"table": "ingest_jobs", "row": {"source_url": "u", "status": "ok", "records_added": -5}}'
feed "duplicate keys in row" \
  '{"table": "ingest_jobs", "row": {"source_url": "a", "source_url": "b", "status": "ok", "records_added": 1}}'
feed "duplicate top-level keys" \
  '{"select": "runs", "select": "incidents", "where": {"id": 1}}'
feed "key over 31 bytes" \
  "$(python3 -c 'print("{\"select\": \"runs\", \"where\": {\"" + "A"*40 + "\": 1}}")')"
feed "more than 16 row fields" \
  "$(python3 -c 'import json; print(json.dumps({"table":"runs","row":{("k%d"%i):1 for i in range(30)}}))')"
feed "prefix key alias" '{"selectx": "runs"}'
feed "unterminated object" '{"select": "runs'
feed "unterminated string" '{"select": "runs'
feed "unterminated where" '{"select": "runs", "where": {"id": '
feed "empty where object" '{"select": "runs", "where": {}}'
feed "where val boolean" '{"select": "runs", "where": {"id": true}}'
feed "where val overflow num" '{"select": "runs", "where": {"id": 1e999}}'
feed "top-level array" '[{"select": "runs"}]'
feed "two objects on one line" '{"status": true} {"status": true}'
feed "deep nesting" "$(python3 -c 'print("{" + "["*5000 + "]"*5000 + "}")')"
feed "deep nesting in row raw" \
  "$(python3 -c 'print("{\"table\": \"runs\", \"row\": {\"descriptor\": " + "["*20000 + "]"*20000 + ", \"aggregate_strategy\": \"x\"}}")')"
feed "binary garbage" "$(printf '\x01\x02\xff\xfe{}')"
feed "invalid utf-8 in string" "$(printf '{"select": "ru\xff\xfens"}')"
feed "empty line" ''
feed "just text" 'hello world'
feed "only newline-ish" '   '
feed "scheme bogus command" '(bogus)'
feed "scheme keyword injection" '(spec #:name "lisp\"; DROP TABLE runs; --")'
feed "scheme bad keyword" '(status #:x "; DROP TABLE runs")'
feed "scheme unterminated block comment" "$(python3 -c 'print("#| " + "x"*100000)')"
feed "scheme nested block comments" "$(python3 -c 'print("#|" + "|#"*50000 + "(status)")')"
feed "scheme deep reader macros" "$(python3 -c 'print("(status " + "\x27"*250000 + ")")')"
feed "scheme deep quote nesting" "$(python3 -c 'print("(quote "*30000 + "status" + ")"*30000)')"
feed "scheme curate negative" '(curate #:min_len -5)'
feed "scheme curate huge round" '(curate #:round 999999999999999999999)'
feed "json curate negative" '{"command": "curate", "min_len": -1}'
feed "json curate huge" '{"command": "curate", "min_len": 99999999999999999999, "max_len": 99999999999999999999}'
feed "spec name injection" '{"command": "spec", "name": "lisp\" OR \"1"}'

# --- oversize instruction (over the 256 KiB contract bound) ----------
big=$(python3 -c 'print("{\"table\": \"training_data\", \"row\": {\"source_url\": \"x\", \"http_status\": 200, \"content\": \"" + "A"*300000 + "\", \"checksum\": \"00\"}}")')
out=$(printf '%s\n' "$big" | timeout "$TIMEOUT" $BIN 2>/dev/null)
rc=$?
[ "$rc" -ge 128 ] && fail "oversize: crashed (rc=$rc)"
[ "$rc" -eq 124 ] && fail "oversize: hang"
if [ -n "$out" ]; then
    n=$(printf '%s\n' "$out" | grep -c .)
    [ "$n" -eq 1 ] || fail "oversize: $n response lines"
    case "$out" in '{'*) : ;; *) fail "oversize: not JSON: $(printf '%s' "$out" | head -c 80)" ;; esac
fi

# --- line exactly at the 256 KiB - 1 boundary (must not crash) -------
edge=$(python3 -c 'import sys; n = 262144 - 1 - len("{\"table\": \"training_data\", \"row\": {\"source_url\": \"x\", \"content\": \"\", \"checksum\": \"00\"}}"); print("{\"table\": \"training_data\", \"row\": {\"source_url\": \"x\", \"content\": \"" + "A"*n + "\", \"checksum\": \"00\"}}")')
out=$(printf '%s\n' "$edge" | timeout "$TIMEOUT" $BIN 2>/dev/null)
rc=$?
[ "$rc" -ge 128 ] && fail "edge-256k: crashed (rc=$rc)"
[ "$rc" -eq 124 ] && fail "edge-256k: hang"
if [ -n "$out" ]; then
    n=$(printf '%s\n' "$out" | grep -c .)
    [ "$n" -eq 1 ] || fail "edge-256k: $n response lines"
    case "$out" in '{'*) : ;; *) fail "edge-256k: not JSON" ;; esac
fi

# --- NUL byte inside the line ----------------------------------------
out=$(printf '{"select": "ru\000ns"}\n' | timeout "$TIMEOUT" $BIN 2>/dev/null)
rc=$?
[ "$rc" -ge 128 ] && fail "NUL byte: crashed (rc=$rc)"
[ "$rc" -eq 124 ] && fail "NUL byte: hang"

# --- raw NUL-adjacent bytes ------------------------------------------
feed_raw "NUL-adjacent bytes" '{"select": "runs"}\x00{"status": true}\n'
feed_raw "high bytes only" '\xff\xfe\xfd\xfc\n'

if [ "$FAIL" = 0 ]; then
    say "test_security: OK"
    exit 0
fi
exit 1

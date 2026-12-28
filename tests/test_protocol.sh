#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
#
# Protocol test over the verification binary: the same engine as
# the mounted translator, over standard streams (SPEC.md section
# 6).  It runs on any POSIX system, with or without libpq:
# transport dependent assertions are only made when the binary
# was built without the driver.

set -u

# The verification binary speaks the line protocol on stdio: on
# GNU/Hurd it is built as db-translator-repl (db-translator is
# the mounted trivfs translator); everywhere else db-translator
# IS the verification binary.
BINARY="${1:-../src/db-translator}"
if [ -z "${1:-}" ] && [ -x ../src/db-translator-repl ] \
   && ../src/db-translator-repl --version >/dev/null 2>&1; then
    BINARY=../src/db-translator-repl
fi
FAIL=0

say() { printf '%s\n' "$*"; }
fail() { say "test_protocol: FAIL: $*"; FAIL=1; }

if [ ! -x "$BINARY" ]; then
    say "test_protocol: SKIP: $BINARY not built"
    exit 77
fi

# --- 1. The status request answers the state of the base ----------
OUT=$(printf '%s\n' '{"status": true}' | "$BINARY" 2>/dev/null)
[ "$?" = 0 ] || fail "status request must exit 0"
printf '%s' "$OUT" | grep -q '^{"connected":' \
    || fail "status must be one JSON line starting with connected"
printf '%s' "$OUT" | grep -q '"schema":' \
    || fail "status must report the schema"
printf '%s' "$OUT" | grep -q '"writes":' \
    || fail "status must report the counters"
printf '%s' "$OUT" | grep -q '"libpq":' \
    || fail "status must report the driver"

# --- 2. Contract violations are answers, never crashes -----------
OUT=$(printf '%s\n' '{"table": "runs", "row":' | "$BINARY" 2>/dev/null)
printf '%s' "$OUT" | grep -q '{"invalid": "json"}' \
    || fail "malformed JSON must answer invalid json"

OUT=$(printf '%s\n' \
    '{"table": "training_data", "row": {"source_url": "u", "content": "c", "checksum": "abc"}}' \
    | "$BINARY" 2>/dev/null)
printf '%s' "$OUT" | grep -q '{"invalid": "checksum"}' \
    || fail "bad checksum must answer invalid checksum"

OUT=$(printf '%s\n' '{"select": "nope"}' | "$BINARY" 2>/dev/null)
printf '%s' "$OUT" | grep -q '{"invalid": "table"}' \
    || fail "select of an unknown table must answer invalid table"

OUT=$(printf '%s\n' '{"select": "runs", "where": {"descriptor": 1}}' | "$BINARY" 2>/dev/null)
printf '%s' "$OUT" | grep -q '{"invalid": "descriptor"}' \
    || fail "select where on a non-whitelisted column must name the column"

OUT=$(printf '%s\n' \
    '{"table": "nope", "row": {"kind": "crash"}}' \
    | "$BINARY" 2>/dev/null)
printf '%s' "$OUT" | grep -q '{"invalid": "table"}' \
    || fail "unknown table must answer invalid table"

# --- 3. Counters accumulate across the session --------------------
# Two invalid lines, then a status: the counter must read 2.
IN='{"table": "runs", "row": {}}
{"table": "training_data", "row": {"source_url": "u", "content": "c", "checksum": "zz"}}
{"status": true}'
OUT=$(printf '%s\n' "$IN" | "$BINARY" 2>/dev/null)
printf '%s' "$OUT" | grep -q '"invalid": 2}' \
    || fail "the status must count the two invalid lines"

# --- 4. The toolong line is refused, not crash --------------------
# DBT_MAX_LINE is 256 KiB: a line of 256 KiB + 16 without newline
# must answer invalid toolong and the session must continue.
LONG=$(head -c 262160 /dev/zero | tr '\0' 'a')
OUT=$(printf '{"table": "runs", "row": {"descriptor": {"a": "%s"}, "aggregate_strategy": "m"}}\n{"status": true}\n' \
    "$LONG" | "$BINARY" 2>/dev/null)
printf '%s' "$OUT" | grep -q '{"invalid": "toolong"}' \
    || fail "an oversized line must answer invalid toolong"
printf '%s' "$OUT" | grep -q '"invalid": 1}' \
    || fail "the oversized line must be counted once"

# --- 5. Writes without the libpq driver fail as EIO ---------------
# Only when the binary was built without the driver: with the
# driver the same lines belong to test_pg.sh (real persistence).
OUT=$(printf '%s\n' '{"status": true}' | "$BINARY" 2>/dev/null)
if printf '%s' "$OUT" | grep -q '"libpq": false'; then
    printf '%s\n' \
        '{"table": "runs", "row": {"descriptor": {}, "aggregate_strategy": "m"}}' \
        | "$BINARY" >/dev/null 2>/tmp/dbt_stderr.$$
    RC=$?
    grep -q 'EIO' /tmp/dbt_stderr.$$ \
        || fail "a write without the driver must report EIO"
    [ "$RC" = 1 ] || fail "a session with a transport failure must exit 1"
    rm -f /tmp/dbt_stderr.$$
fi

# --- 6. The spec command serves the embedded reference standards ----
# {"command": "spec", "name": "lisp"} answers the R7RS report of the
# Scheme language (version de developpement) archived under
# docs/standards/r7rs/ in the GNU AI repo.
OUT=$(printf '%s\n' '{"command": "spec", "name": "lisp"}' | "$BINARY" 2>/dev/null)
printf '%s' "$OUT" | grep -q '"command": "spec"' \
    || fail "spec must answer with the command field: $OUT"
printf '%s' "$OUT" | grep -q '"spec": "lisp"' \
    || fail "spec must answer with the lisp name: $OUT"
printf '%s' "$OUT" | grep -q '"version": "dev"' \
    || fail "spec must carry the dev version: $OUT"
printf '%s' "$OUT" | grep -q 'standards.scheme.org/official/r7rs.pdf' \
    || fail "spec must carry the canonical R7RS url: $OUT"
printf '%s' "$OUT" | grep -q '"(scheme base)"' \
    || fail "spec must list the R7RS standard libraries: $OUT"
printf '%s' "$OUT" | grep -q '"srfi_count": 75' \
    || fail "spec must count the 75 SRFI of docs.scheme.org: $OUT"
printf '%s' "$OUT" | grep -q 'https://docs.scheme.org/' \
    || fail "spec must reference https://docs.scheme.org/: $OUT"

OUT=$(printf '%s\n' '{"command": "spec"}' | "$BINARY" 2>/dev/null)
printf '%s' "$OUT" | grep -q '{"invalid": "name"}' \
    || fail "spec without a name must answer invalid name: $OUT"

OUT=$(printf '%s\n' '{"command": "spec", "name": "r8rs"}' | "$BINARY" 2>/dev/null)
printf '%s' "$OUT" | grep -q '{"invalid": "spec"}' \
    || fail "an unknown spec must answer invalid spec: $OUT"

# --- 7. The same instructions in Scheme syntax (R7RS) -----------------
# A line starting with '(' is a S-expression: same commands, same
# keyword names with '#:', same JSON answers.
OUT=$(printf '%s\n' '(status)' | "$BINARY" 2>/dev/null)
printf '%s' "$OUT" | grep -q '^{"connected":' \
    || fail "scheme (status) must answer the status line: $OUT"

OUT=$(printf '%s\n' '(spec #:name "lisp")' | "$BINARY" 2>/dev/null)
printf '%s' "$OUT" | grep -q '"command": "spec"' \
    || fail "scheme (spec #:name \"lisp\") must serve lisp: $OUT"
printf '%s' "$OUT" | grep -q '"srfi_count": 75' \
    || fail "scheme spec must carry all the scheme features: $OUT"

OUT=$(printf '%s\n' '(spec)' | "$BINARY" 2>/dev/null)
printf '%s' "$OUT" | grep -q '{"invalid": "name"}' \
    || fail "scheme (spec) without name must answer invalid name: $OUT"

OUT=$(printf '%s\n' '(bogus 1)' | "$BINARY" 2>/dev/null)
printf '%s' "$OUT" | grep -q '{"invalid": "command"}' \
    || fail "scheme unknown command must answer invalid command: $OUT"

if [ "$FAIL" = 0 ]; then
    say "test_protocol: OK"
    exit 0
fi
exit 1

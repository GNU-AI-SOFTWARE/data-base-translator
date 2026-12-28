#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
#
# Integration test against a DISPOSABLE PostgreSQL cluster: the
# suite creates and destroys its own instance (PLAN.md section 7),
# no test ever writes to a real base.  Skips (77) when the binary
# has no libpq driver or when the PostgreSQL client tools are not
# installed on this machine.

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
WORK=""

say() { printf '%s\n' "$*"; }
fail() { say "test_pg: FAIL: $*"; FAIL=1; }

cleanup()
{
    if [ -n "$WORK" ] && [ -d "$WORK/cluster" ]; then
        aspg pg_ctl -D "$WORK/cluster" stop -m immediate >/dev/null 2>&1
    fi
    [ -n "$WORK" ] && rm -rf "$WORK"
}
trap cleanup EXIT INT TERM

if [ ! -x "$BINARY" ]; then
    say "test_pg: SKIP: $BINARY not built"
    exit 77
fi

# The driver must be built in: without it the writes cannot reach
# any server and the whole test is meaningless.
OUT=$(printf '%s\n' '{"status": true}' | "$BINARY" 2>/dev/null)
printf '%s' "$OUT" | grep -q '"libpq": true' || {
    say "test_pg: SKIP: binary built without the libpq driver"
    exit 77
}

# The disposable cluster needs the PostgreSQL client tools.  Debian
# keeps them in a versioned directory outside PATH; other systems
# have them in /usr/bin or /usr/local/pgsql/bin.
if ! command -v initdb >/dev/null 2>&1; then
    for d in /usr/lib/postgresql/*/bin /usr/local/pgsql/bin; do
        if [ -x "$d/initdb" ]; then
            PATH="$d:$PATH"
            export PATH
            break
        fi
    done
fi
for tool in initdb pg_ctl createdb psql; do
    command -v "$tool" >/dev/null 2>&1 || {
        say "test_pg: SKIP: $tool not available"
        exit 77
    }
done

WORK=$(mktemp -d)
# Pick a free TCP port instead of a fixed one: a leftover postmaster
# of a previous run on a hardcoded port must not fail (or worse, be
# talked to) — bind port 0, read the assigned port, close.
if command -v python3 >/dev/null 2>&1; then
    PORT=$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1]); s.close()')
else
    PORT=5499
fi
[ -n "$PORT" ] || PORT=5499
# The socket lives in the work directory: no privilege on
# /var/run/postgresql, and no collision with any system cluster.
mkdir -p "$WORK/sock"
CONNINFO="host=127.0.0.1 port=$PORT dbname=gnuai user=gnuai"

# initdb/pg_ctl refuse to run as root: when the suite runs as root,
# hand the disposable cluster to the unprivileged postgres user.
# runuser is not installed everywhere (only su): use whichever exists.
aspg() {
    if [ "$(id -u)" = "0" ] && id postgres >/dev/null 2>&1; then
        if command -v runuser >/dev/null 2>&1; then
            runuser -u postgres -- "$@"
        else
            su postgres -s /bin/sh -c "$(printf '%s ' "$@" | sed "s/'/'\\''/g; s/^/'/; s/$/'/")"
        fi
    else
        "$@"
    fi
}
if [ "$(id -u)" = "0" ] && id postgres >/dev/null 2>&1; then
    chown -R postgres:postgres "$WORK"
fi
# initdb rejects the guest unset/invalid locale
LC_ALL=C
export LC_ALL

aspg initdb -D "$WORK/cluster" -U gnuai --auth=trust >/dev/null 2>&1 \
    || { say "test_pg: FAIL: initdb"; exit 1; }
aspg pg_ctl -D "$WORK/cluster" -l "$WORK/postgres.log" \
    -o "-p $PORT -c listen_addresses=127.0.0.1 -c fsync=off -c unix_socket_directories=$WORK/sock" \
    -w start >/dev/null 2>&1 \
    || { say "test_pg: FAIL: starting the cluster"; exit 1; }
createdb -h 127.0.0.1 -p $PORT -U gnuai gnuai >/dev/null 2>&1 \
    || { fail "createdb"; }

# --- 1. A complete orchestrated run, written line by line ----------
# The acceptance scenario of PLAN.md phase 1: one run, two
# instances, one fetched training row.
CS1=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa
CS2=bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb

IN="{\"table\": \"runs\", \"row\": {\"descriptor\": {\"instances\": 2}, \"aggregate_strategy\": \"majority\"}}
{\"table\": \"run_instances\", \"row\": {\"run_id\": 1, \"topology\": \"10,20,5\", \"input\": [0.5, 0.3], \"status\": \"ok\"}}
{\"table\": \"run_instances\", \"row\": {\"run_id\": 1, \"topology\": \"10,30,5\", \"seed\": 7, \"input\": [0.5, 0.3], \"output\": [0.9], \"score\": 0.5, \"status\": \"ok\"}}
{\"table\": \"training_data\", \"row\": {\"source_url\": \"https://example.org/a\", \"http_status\": 200, \"content\": \"hello\", \"checksum\": \"$CS1\"}}
{\"status\": true}"

OUT=$(printf '%s\n' "$IN" | "$BINARY" --conninfo "$CONNINFO" 2>/dev/null)
[ "$?" = 0 ] || fail "the session must exit 0 against a live base"

printf '%s\n' "$OUT" | sed -n '1p' | grep -q '{"ok": true, "id": 1}' \
    || fail "the first run must be attributed id 1"
printf '%s\n' "$OUT" | sed -n '2p' | grep -q '{"ok": true, "id": 1}' \
    || fail "the first instance must be attributed id 1"
printf '%s\n' "$OUT" | sed -n '3p' | grep -q '{"ok": true, "id": 2}' \
    || fail "the second instance must be attributed id 2"
printf '%s\n' "$OUT" | sed -n '5p' | grep -q '"connected": true' \
    || fail "the status must report a live connection"

# The schema was created idempotently, the rows are in the base.
Q="psql -h 127.0.0.1 -p $PORT -U gnuai -d gnuai -tAc"
N=$($Q "select count(*) from runs" 2>/dev/null)
[ "$N" = "1" ] || fail "runs must hold one row (got '$N')"
N=$($Q "select count(*) from run_instances" 2>/dev/null)
[ "$N" = "2" ] || fail "run_instances must hold two rows (got '$N')"
N=$($Q "select content from training_data where http_status = 200" 2>/dev/null)
[ "$N" = "hello" ] || fail "training_data must hold the fetched content"

# --- 2. A duplicate checksum is a status, not an error -------------
OUT=$(printf '%s\n' \
    "{\"table\": \"training_data\", \"row\": {\"source_url\": \"u2\", \"content\": \"hello again\", \"checksum\": \"$CS1\"}}" \
    | "$BINARY" --conninfo "$CONNINFO" 2>/dev/null)
printf '%s' "$OUT" | grep -q '{"duplicate": 1}' \
    || fail "a known checksum must answer duplicate with the existing id"

# --- 3. A foreign key violation is a readable status ---------------
OUT=$(printf '%s\n' \
    '{"table": "run_instances", "row": {"run_id": 999, "topology": "1", "input": [], "status": "ok"}}' \
    | "$BINARY" --conninfo "$CONNINFO" 2>/dev/null)
printf '%s' "$OUT" | grep -q '{"invalid": "run_id"}' \
    || fail "an unknown run_id must answer invalid run_id"

# --- 4. A different checksum writes a second training row -----------
# The duplicate attempt above consumed sequence id 2 (BIGSERIAL
# increments even on a refused insert): the second distinct row is
# attributed id 3.  The contract promises an attributed id, the
# sequence is the base's business.
OUT=$(printf '%s\n' \
    "{\"table\": \"training_data\", \"row\": {\"source_url\": \"u3\", \"content\": \"world\", \"checksum\": \"$CS2\"}}" \
    | "$BINARY" --conninfo "$CONNINFO" 2>/dev/null)
printf '%s' "$OUT" | grep -q '{"ok": true, "id": 3}' \
    || fail "the second training row must be attributed the next id"

# --- 5. Phase 5.2: feedback ingestion is idempotent -------------------
# Same (prompt, response) submitted twice: the second is a duplicate
# carrying the EXISTING id, and the table holds exactly one row.
FB='{"table": "feedback", "row": {"prompt": "q1", "response": "r1", "rating": "good", "source_url": "test://fb"}}'
OUT=$(printf '%s\n' "$FB" | "$BINARY" --conninfo "$CONNINFO" 2>/dev/null)
printf '%s' "$OUT" | grep -q '{"ok": true, "id": 1}' \
    || fail "the first feedback row must be attributed id 1: $OUT"
OUT=$(printf '%s\n' "$FB" | "$BINARY" --conninfo "$CONNINFO" 2>/dev/null)
printf '%s' "$OUT" | grep -q '{"duplicate": 1}' \
    || fail "the second identical feedback must answer duplicate with id 1: $OUT"
N=$($Q "select count(*) from feedback where prompt = 'q1'" 2>/dev/null)
[ "$N" = "1" ] || fail "doublons = 0 au second passage: feedback holds $N rows, want 1"

# --- 6. Phase 7.2: curation pass over training_data --------------------
# Two good rows (one semantic duplicate of the other), one junk row,
# all under distinct checksums.  curate must keep the first of the
# semantic pair, drop the junk, and persist a manifest whose hash is
# reproducible across two passes with the same parameters.
C3=cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc
C4=dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd
C5=eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee
IN="{\"table\": \"training_data\", \"row\": {\"source_url\": \"autolearn://run-1\", \"content\": \"{\\\"input\\\": [0.10001, 0.2], \\\"output\\\": [0.50001, 0.6]}\", \"checksum\": \"$C3\"}}
{\"table\": \"training_data\", \"row\": {\"source_url\": \"conversation://run-2\", \"content\": \"{\\\"input\\\": [0.10002, 0.2], \\\"output\\\": [0.50002, 0.6]}\", \"checksum\": \"$C4\"}}
{\"table\": \"training_data\", \"row\": {\"source_url\": \"web://junk\", \"content\": \"xx\", \"checksum\": \"$C5\"}}"
printf '%s\n' "$IN" | "$BINARY" --conninfo "$CONNINFO" >/dev/null 2>&1

OUT=$(printf '%s\n' '{"command": "curate", "min_len": 16, "round": 4}' \
    | "$BINARY" --conninfo "$CONNINFO" 2>/dev/null)
printf '%s' "$OUT" | grep -q '"command": "curate"' \
    || fail "curate must answer a curate response: $OUT"
printf '%s' "$OUT" | grep -q '"kept": 1' \
    || fail "curate must keep 1 row (only the first of the semantic pair survives): $OUT"
H1=$(printf '%s' "$OUT" | sed -n 's/.*"dataset_hash": "\([0-9a-f]*\)".*/\1/p')
[ ${#H1} = 64 ] || fail "dataset_hash must be 64 hex chars: $OUT"
printf '%s' "$OUT" | grep -q '"dropped_dup": 1' \
    || fail "the semantic duplicate must be dropped: $OUT"
printf '%s' "$OUT" | grep -q '"dropped_quality": 3' \
    || fail "the junk rows must be dropped by quality filters: $OUT"

# the manifest is persisted and selectable
N=$($Q "select count(*) from curated_datasets" 2>/dev/null)
[ "$N" = "1" ] || fail "curated_datasets must hold the manifest (got '$N')"
N=$($Q "select dataset_hash from curated_datasets" 2>/dev/null)
[ "$N" = "$H1" ] || fail "the manifest hash must match the response ($N vs $H1)"

# reproducible: same table + same params -> same hash
OUT2=$(printf '%s\n' '{"command": "curate", "min_len": 16, "round": 4}' \
    | "$BINARY" --conninfo "$CONNINFO" 2>/dev/null)
H2=$(printf '%s' "$OUT2" | sed -n 's/.*"dataset_hash": "\([0-9a-f]*\)".*/\1/p')
[ "$H1" = "$H2" ] || fail "dataset hash must be reproducible ($H1 vs $H2)"

# a select on curated_datasets goes through the whitelisted read half
OUT=$(printf '%s\n' '{"select": "curated_datasets", "limit": 4}' \
    | "$BINARY" --conninfo "$CONNINFO" 2>/dev/null)
printf '%s' "$OUT" | grep -q '"count": 2' \
    || fail "select curated_datasets must list both manifests: $OUT"

if [ "$FAIL" = 0 ]; then
    say "test_pg: OK"
    exit 0
fi
exit 1

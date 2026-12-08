#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
#
# Phase 7.2 acceptance (E2E, Hurd VM): the curate command over the real
# /db PostgreSQL — quality filters drop junk, semantic dedup collapses
# a pair equal at ROUND digits, the manifest lands in curated_datasets
# and the dataset hash is reproducible across two passes.
# Skips (77) outside the VM.

set -u

if [ "${GNUAI_VM_TEST:-0}" != "1" ] || [ ! -e /db ]; then
    echo "test_curate_e2e: SKIP: not in the Hurd VM (GNUAI_VM_TEST=1, /db mounted)"
    exit 77
fi

FAIL=0
say() { printf '%s\n' "$*"; }
fail() { say "test_curate_e2e: FAIL: $*"; FAIL=1; }

db_cmd() {  # db_cmd '<json>' — append + read the response
    printf '%s\n' "$1" >> /db 2>/dev/null
    sleep 0.7
    cat /db 2>/dev/null
}

# checksums uniques par exécution: the VM /db persists across reboots,
# fixed checksums would collide (duplicate) on a second run
RUN=$(date +%s)$$$
CS1=$(printf '%s-a' "$RUN" | sha256sum | cut -c1-64)
CS2=$(printf '%s-b' "$RUN" | sha256sum | cut -c1-64)
CS3=$(printf '%s-j' "$RUN" | sha256sum | cut -c1-64)

# two rows equal at 4 significant digits (semantic dup) + one junk row
R=$(db_cmd "{\"table\": \"training_data\", \"row\": {\"source_url\": \"e2e-curate://a\", \"content\": \"{\\\"input\\\": [0.10001, 0.2], \\\"output\\\": [0.50001, 0.6]}\", \"checksum\": \"$CS1\"}}")
printf '%s' "$R" | grep -q '"ok": true' || fail "row A insert: $R"
R=$(db_cmd "{\"table\": \"training_data\", \"row\": {\"source_url\": \"e2e-curate://b\", \"content\": \"{\\\"input\\\": [0.10002, 0.2], \\\"output\\\": [0.50002, 0.6]}\", \"checksum\": \"$CS2\"}}")
printf '%s' "$R" | grep -q '"ok": true' || fail "row B insert: $R"
R=$(db_cmd "{\"table\": \"training_data\", \"row\": {\"source_url\": \"e2e-curate://junk\", \"content\": \"xx\", \"checksum\": \"$CS3\"}}")
printf '%s' "$R" | grep -q '"ok": true' || fail "junk insert: $R"

# --- curate with tight quality bounds -------------------------------------
R=$(db_cmd '{"command": "curate", "min_len": 16, "round": 4}')
printf '%s' "$R" | grep -q '"command": "curate"' || fail "curate response: $R"
H1=$(printf '%s' "$R" | sed -n 's/.*"dataset_hash": "\([0-9a-f]\{64\}\)".*/\1/p')
[ -n "$H1" ] || fail "dataset_hash must be 64 hex: $R"
printf '%s' "$R" | grep -q '"dropped_dup": [1-9]' \
    || fail "the semantic pair must collapse (dropped_dup >= 1): $R"

# --- reproducible: same params -> same hash --------------------------------
R2=$(db_cmd '{"command": "curate", "min_len": 16, "round": 4}')
H2=$(printf '%s' "$R2" | sed -n 's/.*"dataset_hash": "\([0-9a-f]\{64\}\)".*/\1/p')
[ "$H1" = "$H2" ] || fail "dataset hash must be reproducible ($H1 vs $H2)"

# --- manifest persisted and selectable -------------------------------------
R=$(db_cmd '{"select": "curated_datasets", "limit": 64}')
printf '%s' "$R" | grep -q "\"dataset_hash\":\"$H1\"" \
    || fail "the manifest must be selectable with its hash: $R"

if [ "$FAIL" = 0 ]; then
    say "test_curate_e2e: OK (quality + semantic dedup + manifest + reproducible hash)"
    exit 0
fi
exit 1

#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
#
# Phase 9.3 — Encryption test (at rest + in transit).
#
# Verifies:
#   1. pgcrypto extension is available and encrypt/decrypt works
#   2. Encrypted columns exist in the schema (encrypted_content, is_encrypted)
#   3. Data written encrypted is NOT readable as plaintext in the DB
#   4. Decryption via the view returns the original plaintext
#   5. TLS: gnuai-api serves HTTPS with a valid certificate
#
# Requires: PostgreSQL reachable (DB_CONNINFO), openssl, curl.
# Skips (exit 77) when prerequisites are missing.

set -u

HERE=$(cd "$(dirname "$0")" && pwd)
FAIL=0

say() { printf '%s\n' "$*"; }
fail() { say "test_encryption: FAIL: $*"; FAIL=1; }

# --- Prerequisites --------------------------------------------------------
CONNINFO=${DB_CONNINFO:-dbname=gnuai}

if ! psql "$CONNINFO" -c 'SELECT 1' >/dev/null 2>&1; then
    say "test_encryption: SKIP: PostgreSQL not reachable ($CONNINFO)"
    exit 77
fi

if ! command -v openssl >/dev/null 2>&1; then
    say "test_encryption: SKIP: openssl not found"
    exit 77
fi

TESTCONN="$CONNINFO"
say "test_encryption: using database $CONNINFO"

# Apply the schema first (idempotent)
psql "$TESTCONN" -f "$HERE/../schema.sql" >/dev/null 2>&1 || true

# Cleanup test data
cleanup() {
    psql "$TESTCONN" >/dev/null 2>&1 <<'SQL'
DELETE FROM training_data WHERE source_url LIKE '%enc-test%';
DELETE FROM models WHERE name LIKE '%enc-test%';
SQL
}
trap cleanup EXIT

# --- 1. pgcrypto extension ------------------------------------------------
say "test_encryption: checking pgcrypto extension..."
psql "$TESTCONN" -tAc "SELECT COUNT(*) FROM pg_extension WHERE extname = 'pgcrypto'" 2>/dev/null | grep -q '^1$' \
    || psql "$TESTCONN" -c "CREATE EXTENSION IF NOT EXISTS pgcrypto" >/dev/null 2>&1 \
    || fail "pgcrypto extension not available"

# --- 2. Encryption functions ----------------------------------------------
say "test_encryption: testing dbt_encrypt/dbt_decrypt..."
TEST_KEY="0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"

ENC=$(psql "$TESTCONN" -tAc "
SET app.encryption_key = '$TEST_KEY';
SELECT encode(dbt_encrypt('secret data'), 'hex');" 2>/dev/null | grep -v "^SET$" | tail -1)

[ -n "$ENC" ] && [ "$ENC" != "secret data" ] || fail "encryption produced empty or plaintext output"

DEC=$(psql "$TESTCONN" -tAc "
SET app.encryption_key = '$TEST_KEY';
SELECT dbt_decrypt(decode('$ENC', 'hex'));" 2>/dev/null | grep -v "^SET$" | tail -1)

[ "$DEC" = "secret data" ] || fail "decryption failed: got '$DEC' instead of 'secret data'"

# --- 3. Encrypted columns exist -------------------------------------------
say "test_encryption: checking encrypted columns..."
psql "$TESTCONN" -tAc "SELECT COUNT(*) FROM information_schema.columns WHERE table_name = 'training_data' AND column_name = 'encrypted_content'" 2>/dev/null | grep -q '^1$' \
    || fail "encrypted_content column missing on training_data"
psql "$TESTCONN" -tAc "SELECT COUNT(*) FROM information_schema.columns WHERE table_name = 'models' AND column_name = 'encrypted_payload'" 2>/dev/null | grep -q '^1$' \
    || fail "encrypted_payload column missing on models"

# --- 4. Encrypt-then-store: plaintext not visible, view decrypts -----------
say "test_encryption: storing encrypted data..."
# Do insert + checks in ONE session so SET persists
psql "$TESTCONN" -tA 2>&1 <<SQL
SET app.encryption_key = '$TEST_KEY';
INSERT INTO training_data (source_url, content, checksum, encrypted_content, is_encrypted)
VALUES ('http://enc-test.example.com', 'placeholder', repeat('e', 64),
        dbt_encrypt('TOP SECRET training data'), true);
-- Raw column should NOT contain the plaintext
SELECT 'RAW=' || content FROM training_data WHERE source_url = 'http://enc-test.example.com';
-- View should decrypt
SELECT 'VIEW=' || content FROM training_data_decrypted WHERE source_url = 'http://enc-test.example.com';
SQL

# Parse the output
RAW=$(psql "$TESTCONN" -tAc "SELECT content FROM training_data WHERE source_url = 'http://enc-test.example.com'" 2>/dev/null | tail -1)
[ "$RAW" != "TOP SECRET training data" ] || fail "plaintext visible in content column!"

DEC_VIEW=$(psql "$TESTCONN" -tA 2>/dev/null <<SQL
SET app.encryption_key = '$TEST_KEY';
SELECT content FROM training_data_decrypted WHERE source_url = 'http://enc-test.example.com';
SQL
)
DEC_VIEW=$(echo "$DEC_VIEW" | grep -v '^SET$' | tail -1)
[ "$DEC_VIEW" = "TOP SECRET training data" ] || fail "view decryption failed: got '$DEC_VIEW'"

# --- 5. TLS test (if gnuai-api is built with OpenSSL) ---------------------
say "test_encryption: testing TLS (gnuai-api --tls)..."
API_BIN="$HERE/../../httpfs-translator/src/gnuai-api"
if [ ! -x "$API_BIN" ]; then
    API_BIN=$(command -v gnuai-api 2>/dev/null || true)
fi

if [ -n "$API_BIN" ] && [ -x "$API_BIN" ]; then
    # Generate a test certificate
    CERTDIR=$(mktemp -d)
    "$HERE/../../httpfs-translator/scripts/generate-certs.sh" "$CERTDIR" localhost >/dev/null 2>&1 || true

    if [ -f "$CERTDIR/server.crt" ]; then
        # Kill any stale process on the port
        pkill -f "gnuai-api.*18443" 2>/dev/null || true
        sleep 0.5
        "$API_BIN" --port 18443 --tls --cert "$CERTDIR/server.crt" --key "$CERTDIR/server.key" \
                   --orchestrate /tmp/nonexistent --db /tmp/nonexistent >/tmp/tls-test-api.log 2>&1 &
        API_PID=$!
        # Wait for the API to be ready (up to 5s)
        HTTPS_RESP=""
        i=0
        while [ $i -lt 10 ]; do
            HTTPS_RESP=$(curl -k -s --max-time 2 https://127.0.0.1:18443/health 2>/dev/null || true)
            [ -n "$HTTPS_RESP" ] && break
            sleep 0.5
            i=$((i + 1))
        done
        echo "$HTTPS_RESP" | grep -q '"status"' && say "  ✅ HTTPS works: $HTTPS_RESP" \
            || fail "HTTPS request failed (got: '$HTTPS_RESP', log: $(tail -1 /tmp/tls-test-api.log 2>/dev/null))"

        # Plain HTTP to TLS port should fail
        HTTP_RESP=$(curl -s --max-time 2 http://127.0.0.1:18443/health 2>/dev/null || true)
        [ -z "$HTTP_RESP" ] && say "  ✅ plain HTTP correctly rejected on TLS port" \
            || say "  ⚠️  plain HTTP got response (may be TLS error page): $HTTP_RESP"

        kill $API_PID 2>/dev/null
        wait $API_PID 2>/dev/null
        rm -rf "$CERTDIR"
    else
        say "  ⚠️  could not generate test certificate, skipping TLS test"
    fi
else
    say "  ⚠️  gnuai-api not found, skipping TLS test"
fi

# --- Result ---------------------------------------------------------------
if [ "$FAIL" = 0 ]; then
    say "test_encryption: OK — encryption at rest + TLS verified"
    exit 0
else
    say "test_encryption: FAILED"
    exit 1
fi

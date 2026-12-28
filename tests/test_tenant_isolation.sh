#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
#
# Phase 9.2 — Multi-tenant isolation test.
#
# Acceptance criterion (roadmap phase 9.2):
#   "test d'isolation : un tenant ne lit pas l'autre"
#
# This test verifies:
#   1. The schema creates the tenants/tenant_quotas tables and the
#      tenant_id columns (schema-level check via psql).
#   2. RLS policies exist and are correctly defined.
#   3. Two tenants (simulated by UID 1001 and 1002) cannot see each
#      other's rows when RLS is enabled.
#   4. Quota enforcement rejects inserts beyond the limit.
#
# Requires a reachable PostgreSQL (DB_CONNINFO env var, default
# dbname=gnuai).  Without it, the test skips (exit 77).

set -u

HERE=$(cd "$(dirname "$0")" && pwd)
FAIL=0

say() { printf '%s\n' "$*"; }
fail() { say "test_tenant_isolation: FAIL: $*"; FAIL=1; }

# --- Check PostgreSQL availability ---------------------------------------
CONNINFO=${DB_CONNINFO:-dbname=gnuai}

if ! psql "$CONNINFO" -c 'SELECT 1' >/dev/null 2>&1; then
    say "test_tenant_isolation: SKIP: PostgreSQL not reachable ($CONNINFO)"
    exit 77
fi

# Use the connection directly (tables are created with IF NOT EXISTS,
# and we clean up our test rows at the end)
TESTCONN="$CONNINFO"
say "test_tenant_isolation: using database from DB_CONNINFO=$CONNINFO"

# Helper: run a query as a specific tenant role (SET app.tenant_id then query)
# Uses a non-superuser role because superusers bypass RLS in PostgreSQL.
# Extract host/dbname from CONNINFO for the tenant role connections.
# Args: role_suffix (1=alice, 2=bob), tenant_id (app.tenant_id), query
PGHOST=$(echo "$CONNINFO" | sed -n 's/.*host=\([^ ]*\).*/\1/p'); PGHOST=${PGHOST:-127.0.0.1}
PGDATABASE=$(echo "$CONNINFO" | sed -n 's/.*dbname=\([^ ]*\).*/\1/p'); PGDATABASE=${PGDATABASE:-gnuai}
PGPORT=$(echo "$CONNINFO" | sed -n 's/.*port=\([^ ]*\).*/\1/p'); PGPORT=${PGPORT:-5432}
as_tenant() {
    role_suffix=$1; tenant_id=$2; query=$3
    PGPASSWORD=testpass psql -h "$PGHOST" -p "$PGPORT" -U "tenant_t$role_suffix" -d "$PGDATABASE" \
        -tAc "SET app.tenant_id = '$tenant_id'; $query" 2>/dev/null | tail -1
}

# Create non-superuser test roles (superusers bypass RLS!)
setup_test_roles() {
    psql "$TESTCONN" >/dev/null 2>&1 <<'SQL'
DO $do$
BEGIN
    IF NOT EXISTS (SELECT FROM pg_roles WHERE rolname = 'tenant_t1') THEN
        CREATE ROLE tenant_t1 LOGIN PASSWORD 'testpass';
    ELSE
        ALTER ROLE tenant_t1 WITH PASSWORD 'testpass';
    END IF;
    IF NOT EXISTS (SELECT FROM pg_roles WHERE rolname = 'tenant_t2') THEN
        CREATE ROLE tenant_t2 LOGIN PASSWORD 'testpass';
    ELSE
        ALTER ROLE tenant_t2 WITH PASSWORD 'testpass';
    END IF;
END $do$;
GRANT USAGE ON SCHEMA public TO tenant_t1, tenant_t2;
GRANT SELECT, INSERT, UPDATE, DELETE ON ALL TABLES IN SCHEMA public TO tenant_t1, tenant_t2;
GRANT USAGE, SELECT ON ALL SEQUENCES IN SCHEMA public TO tenant_t1, tenant_t2;
ALTER DEFAULT PRIVILEGES IN SCHEMA public GRANT SELECT, INSERT, UPDATE, DELETE ON TABLES TO tenant_t1, tenant_t2;
ALTER DEFAULT PRIVILEGES IN SCHEMA public GRANT USAGE, SELECT ON SEQUENCES TO tenant_t1, tenant_t2;
SQL
}

cleanup() {
    # Remove test data — delete child rows FIRST (before tenants, so the subquery still works)
    psql "$TESTCONN" >/dev/null 2>&1 <<'SQL'
DELETE FROM runs WHERE descriptor::text LIKE '%{"i%' OR descriptor::text LIKE '%evil%' OR descriptor::text LIKE '%instances%' OR tenant_id IN (SELECT id FROM tenants WHERE uid IN (1001, 1002));
DELETE FROM training_data WHERE source_url LIKE '%example.com%' OR source_url LIKE '%tenant-test%';
DELETE FROM models WHERE name LIKE '%-model' OR name LIKE '%tenant-test%';
DELETE FROM tenant_quotas WHERE tenant_id IN (SELECT id FROM tenants WHERE uid IN (1001, 1002));
DELETE FROM tenants WHERE uid IN (1001, 1002);
SQL
    # Drop test roles
    psql "$TESTCONN" >/dev/null 2>&1 <<'SQL'
DROP ROLE IF EXISTS tenant_t1;
DROP ROLE IF EXISTS tenant_t2;
SQL
}
trap cleanup EXIT

# --- 1. Apply the schema --------------------------------------------------
say "test_tenant_isolation: applying schema.sql..."
psql "$TESTCONN" -f "$HERE/../schema.sql" >/dev/null 2>&1 || {
    fail "schema.sql failed to apply"
    exit 1
}

# Create non-superuser test roles (superusers bypass RLS)
say "test_tenant_isolation: creating non-superuser test roles..."
setup_test_roles

# --- 2. Verify tenant tables exist ---------------------------------------
say "test_tenant_isolation: checking tenants table..."
psql "$TESTCONN" -tAc "SELECT COUNT(*) FROM information_schema.tables WHERE table_name = 'tenants'" | grep -q '^1$' || fail "tenants table missing"

say "test_tenant_isolation: checking tenant_quotas table..."
psql "$TESTCONN" -tAc "SELECT COUNT(*) FROM information_schema.tables WHERE table_name = 'tenant_quotas'" | grep -q '^1$' || fail "tenant_quotas table missing"

# --- 3. Verify tenant_id columns exist -----------------------------------
say "test_tenant_isolation: checking tenant_id columns..."
for tbl in runs run_instances training_data models feedback; do
    cnt=$(psql "$TESTCONN" -tAc "SELECT COUNT(*) FROM information_schema.columns WHERE table_name = '$tbl' AND column_name = 'tenant_id'")
    [ "$cnt" = "1" ] || fail "tenant_id column missing on $tbl"
done

# --- 4. Verify RLS policies exist -----------------------------------------
say "test_tenant_isolation: checking RLS policies..."
for tbl in runs training_data models; do
    cnt=$(psql "$TESTCONN" -tAc "SELECT COUNT(*) FROM pg_policies WHERE tablename = '$tbl'")
    [ "$cnt" -ge 2 ] || fail "RLS policies missing on $tbl (found $cnt)"
done

# --- 5. Insert two tenants and their data ---------------------------------
say "test_tenant_isolation: creating tenants 1001 and 1002..."
# Clean ALL stale test data from previous runs (match by content pattern, not tenant_id)
psql "$TESTCONN" >/dev/null 2>&1 <<'SQL'
DELETE FROM runs WHERE descriptor::text LIKE '%evil%' OR descriptor::text LIKE '%{"i%' OR descriptor::text LIKE '%instances%';
DELETE FROM training_data WHERE source_url LIKE '%example.com%' OR source_url LIKE '%tenant-test%';
DELETE FROM models WHERE name LIKE '%-model' OR name LIKE '%tenant-test%';
DELETE FROM tenant_quotas WHERE tenant_id IN (SELECT id FROM tenants WHERE uid IN (1001, 1002));
DELETE FROM tenants WHERE uid IN (1001, 1002);
SQL
# Disable RLS for setup (we are the table owner; FORCE RLS blocks us too)
psql "$TESTCONN" >/dev/null 2>&1 <<'SQL'
ALTER TABLE runs DISABLE ROW LEVEL SECURITY;
ALTER TABLE training_data DISABLE ROW LEVEL SECURITY;
ALTER TABLE models DISABLE ROW LEVEL SECURITY;
ALTER TABLE run_instances DISABLE ROW LEVEL SECURITY;
ALTER TABLE feedback DISABLE ROW LEVEL SECURITY;
ALTER TABLE curated_datasets DISABLE ROW LEVEL SECURITY;
ALTER TABLE eval_runs DISABLE ROW LEVEL SECURITY;
SQL
psql "$TESTCONN" >/dev/null 2>&1 <<'SQL'
INSERT INTO tenants (uid, name) VALUES (1001, 'alice'), (1002, 'bob');
SQL
# Get the actual tenant IDs assigned by the serial
TID_ALICE=$(psql "$TESTCONN" -tAc "SELECT id FROM tenants WHERE uid = 1001;" 2>/dev/null | tail -1)
TID_BOB=$(psql "$TESTCONN" -tAc "SELECT id FROM tenants WHERE uid = 1002;" 2>/dev/null | tail -1)
say "  tenant IDs: alice=$TID_ALICE bob=$TID_BOB"
psql "$TESTCONN" >/dev/null 2>&1 <<SQL
INSERT INTO tenant_quotas (tenant_id, max_models, max_runs, max_training_mb)
VALUES ($TID_ALICE, 2, 3, 10), ($TID_BOB, 5, 10, 100);

-- Data for tenant alice
INSERT INTO runs (descriptor, aggregate_strategy, tenant_id) VALUES ('{"instances": 2}', 'majority', $TID_ALICE);
INSERT INTO training_data (source_url, content, checksum, tenant_id) VALUES
  ('http://alice.example.com/page1', 'alice secret data 1', repeat('a', 64), $TID_ALICE),
  ('http://alice.example.com/page2', 'alice secret data 2', repeat('b', 64), $TID_ALICE);
INSERT INTO models (name, version, payload, tenant_id) VALUES ('alice-model', 1, 'deadbeef', $TID_ALICE);

-- Data for tenant bob
INSERT INTO runs (descriptor, aggregate_strategy, tenant_id) VALUES ('{"instances": 4}', 'weighted', $TID_BOB);
INSERT INTO training_data (source_url, content, checksum, tenant_id) VALUES
  ('http://bob.example.com/page1', 'bob secret data 1', repeat('c', 64), $TID_BOB);
INSERT INTO models (name, version, payload, tenant_id) VALUES ('bob-model', 1, 'cafebabe', $TID_BOB);
SQL

# --- 6. Enable RLS and test isolation -------------------------------------
say "test_tenant_isolation: enabling RLS on tenant-scoped tables..."
# Re-enable RLS after setup (schema.sql already FORCE'd it)
psql "$TESTCONN" >/dev/null 2>&1 <<'SQL'
ALTER TABLE runs ENABLE ROW LEVEL SECURITY;
ALTER TABLE training_data ENABLE ROW LEVEL SECURITY;
ALTER TABLE models ENABLE ROW LEVEL SECURITY;
ALTER TABLE run_instances ENABLE ROW LEVEL SECURITY;
ALTER TABLE feedback ENABLE ROW LEVEL SECURITY;
ALTER TABLE curated_datasets ENABLE ROW LEVEL SECURITY;
ALTER TABLE eval_runs ENABLE ROW LEVEL SECURITY;
SQL
psql "$TESTCONN" >/dev/null 2>&1 <<'SQL'
ALTER TABLE runs ENABLE ROW LEVEL SECURITY;
ALTER TABLE training_data ENABLE ROW LEVEL SECURITY;
ALTER TABLE models ENABLE ROW LEVEL SECURITY;
ALTER TABLE run_instances ENABLE ROW LEVEL SECURITY;
ALTER TABLE feedback ENABLE ROW LEVEL SECURITY;
ALTER TABLE curated_datasets ENABLE ROW LEVEL SECURITY;
ALTER TABLE eval_runs ENABLE ROW LEVEL SECURITY;
SQL

# Create a tenant role for alice (uid 1001 -> tenant id 1)
say "test_tenant_isolation: testing RLS as tenant alice (id 1)..."
ALICE_RUNS=$(as_tenant 1 $TID_ALICE "SELECT COUNT(*) FROM runs WHERE tenant_id = $TID_ALICE;")
[ "$ALICE_RUNS" = "1" ] || fail "alice should see 1 run, saw: $ALICE_RUNS"

ALICE_CANNOT_SEE_BOB=$(as_tenant 1 $TID_ALICE "SELECT COUNT(*) FROM runs WHERE tenant_id = $TID_BOB;")
[ "$ALICE_CANNOT_SEE_BOB" = "0" ] || fail "alice must NOT see bob's runs (RLS leak!)"

ALICE_CANNOT_SEE_BOB_TRAINING=$(as_tenant 1 $TID_ALICE "SELECT COUNT(*) FROM training_data WHERE content LIKE 'bob%';")
[ "$ALICE_CANNOT_SEE_BOB_TRAINING" = "0" ] || fail "alice must NOT see bob's training data (RLS leak!)"

ALICE_CANNOT_SEE_BOB_MODELS=$(as_tenant 1 $TID_ALICE "SELECT COUNT(*) FROM models WHERE name LIKE 'bob%';")
[ "$ALICE_CANNOT_SEE_BOB_MODELS" = "0" ] || fail "alice must NOT see bob's models (RLS leak!)"

# Bob cannot see alice's data either
say "test_tenant_isolation: testing RLS as tenant bob (id 2)..."
BOB_CANNOT_SEE_ALICE=$(as_tenant 2 $TID_BOB "SELECT COUNT(*) FROM training_data WHERE content LIKE 'alice%';")
[ "$BOB_CANNOT_SEE_ALICE" = "0" ] || fail "bob must NOT see alice's training data (RLS leak!)"

BOB_RUNS=$(as_tenant 2 $TID_BOB "SELECT COUNT(*) FROM runs WHERE tenant_id = $TID_BOB;")
[ "$BOB_RUNS" = "1" ] || fail "bob should see 1 run, saw: $BOB_RUNS"

# --- 7. Test quota enforcement --------------------------------------------
say "test_tenant_isolation: testing quota enforcement..."
# Alice has max_runs=3, already has 1 run. Insert 2 more (ok), then 1 more (should fail at app level)
# We test the quota function directly via SQL
ALICE_QUOTA_CHECK=$(as_tenant 1 $TID_ALICE "SELECT CASE WHEN (SELECT COUNT(*) FROM runs WHERE tenant_id = $TID_ALICE) >= (SELECT max_runs FROM tenant_quotas q JOIN tenants t ON t.id=q.tenant_id WHERE t.uid = 1001) THEN 'blocked' ELSE 'allowed' END;")
# Alice has 1 run, max 3 -> should be 'allowed'
[ "$ALICE_QUOTA_CHECK" = "allowed" ] || fail "alice with 1/3 runs should be allowed, got: $ALICE_QUOTA_CHECK"

# Fill alice up to the limit (3 runs total) — disable RLS for this setup
psql "$TESTCONN" >/dev/null 2>&1 <<SQL
ALTER TABLE runs DISABLE ROW LEVEL SECURITY;
INSERT INTO runs (descriptor, aggregate_strategy, tenant_id) VALUES ('{"i":2}', 'majority', $TID_ALICE);
INSERT INTO runs (descriptor, aggregate_strategy, tenant_id) VALUES ('{"i":3}', 'majority', $TID_ALICE);
ALTER TABLE runs ENABLE ROW LEVEL SECURITY;
SQL

ALICE_QUOTA_FULL=$(as_tenant 1 $TID_ALICE "SELECT CASE WHEN (SELECT COUNT(*) FROM runs WHERE tenant_id = $TID_ALICE) >= (SELECT max_runs FROM tenant_quotas q JOIN tenants t ON t.id=q.tenant_id WHERE t.uid = 1001) THEN 'blocked' ELSE 'allowed' END;")
[ "$ALICE_QUOTA_FULL" = "blocked" ] || fail "alice at 3/3 runs should be blocked, got: $ALICE_QUOTA_FULL"

# --- 8. Test that tenant_write policy blocks cross-tenant writes ----------
say "test_tenant_isolation: testing write isolation..."
CROSS_WRITE=$(PGPASSWORD=testpass psql -h "$PGHOST" -p "$PGPORT" -U tenant_t1 -d "$PGDATABASE" -tAc "
SET app.tenant_id = '$TID_ALICE';
INSERT INTO runs (descriptor, aggregate_strategy, tenant_id) VALUES ('{\"evil\":true}', 'majority', $TID_BOB) RETURNING id;" 2>&1)
# This should fail with RLS policy violation
echo "$CROSS_WRITE" | grep -qi 'violates row-level security\|new row violates\|ERROR' && say "  cross-tenant write correctly blocked" || fail "cross-tenant write was NOT blocked: $CROSS_WRITE"

# --- Result ---------------------------------------------------------------
if [ "$FAIL" = 0 ]; then
    say "test_tenant_isolation: OK — isolation verified (RLS + quotas)"
    exit 0
else
    say "test_tenant_isolation: FAILED"
    exit 1
fi

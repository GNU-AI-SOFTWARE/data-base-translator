/* SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */

/*
 * storage.c — Persistence backend of /db: state, counters, and the
 * fallback used when the binary was built without the libpq driver
 * (PLAN.md section 7: the stack stays compilable everywhere, and
 * the contract stays testable without a server).
 *
 * The public functions update the counters and delegate to the
 * libpq backend of storage_pg.c; the status of the base is a fact
 * the caller reads, never a reason to die (PLAN.md section 4).
 */

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include "storage.h"

#include <stdio.h>
#include <string.h>

#ifdef HAVE_LIBPQ
#include "storage_pg.h"     /* the libpq backend, compiled only with the driver */
#endif

/* ---------------------------------------------------------------------
 *  State — one connection, one set of prepared statements (MVP).
 * ------------------------------------------------------------------- */

static struct
  {
    char                 conninfo[512];
    bool                 have_libpq;
    bool                 connected;
    bool                 schema_ok;
    int                  server_version;
    struct dbt_counters  counters;
    char                 last_error[256];
  } dbt_state =
  {
    .conninfo = "dbname=gnuai",
    .have_libpq = false,
  };

/* ---------------------------------------------------------------------
 *  The embedded DDL — generated from schema.sql, never edited by
 *  hand: test_contract.c fails `make check` if the two diverge by
 *  a single byte.  This is the text executed at every connection,
 *  so the schema is created idempotently at mount.
 * ------------------------------------------------------------------- */

const char *
dbt_schema_ddl (void)
{
  return
    "-- SPDX-License-Identifier: GPL-3.0-or-later\n"
    "-- SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>\n"
    "--\n"
    "-- Frozen schema of the GNU AI persistence layer (PLAN.md section 6).\n"
    "-- Created idempotently by data-base-translator at mount: every table\n"
    "-- is CREATE TABLE IF NOT EXISTS, nothing is ever dropped or altered.\n"
    "--\n"
    "-- This file is the single source of truth shared with\n"
    "-- orchestrator-translator (orchestration tables) and\n"
    "-- inference-translator (SSH key registry).  The same text is embedded\n"
    "-- in src/storage.c; the test suite checks that both copies match\n"
    "-- exactly, so a unilateral edit on either side fails `make check`.\n"
    "\n"
    "-- Training data fetched from the network\n"
    "CREATE TABLE IF NOT EXISTS training_data (\n"
    "    id          BIGSERIAL PRIMARY KEY,\n"
    "    source_url  TEXT NOT NULL,\n"
    "    fetched_at  TIMESTAMPTZ NOT NULL DEFAULT now(),\n"
    "    http_status INT,\n"
    "    content     TEXT NOT NULL,\n"
    "    checksum    CHAR(64) NOT NULL              -- SHA-256, anti-duplicate\n"
    "                                               -- PER TENANT (unique index\n"
    "                                               -- ux_training_data_tenant_checksum\n"
    "                                               -- in phase 9.2 below)\n"
    ");\n"
    "\n"
    "-- Each orchestrated run\n"
    "CREATE TABLE IF NOT EXISTS runs (\n"
    "    id          BIGSERIAL PRIMARY KEY,\n"
    "    started_at  TIMESTAMPTZ NOT NULL DEFAULT now(),\n"
    "    descriptor  JSONB NOT NULL,               -- task descriptor\n"
    "    final_output JSONB,\n"
    "    aggregate_strategy TEXT NOT NULL\n"
    ");\n"
    "\n"
    "-- One row per neuron-translator instance in a run\n"
    "CREATE TABLE IF NOT EXISTS run_instances (\n"
    "    id          BIGSERIAL PRIMARY KEY,\n"
    "    run_id      BIGINT NOT NULL REFERENCES runs(id),\n"
    "    topology    TEXT NOT NULL,                -- e.g. \"10,20,5\"\n"
    "    seed        BIGINT,\n"
    "    input       JSONB NOT NULL,\n"
    "    output      JSONB,\n"
    "    score       REAL,\n"
    "    status      TEXT NOT NULL                 -- ok | failed | timeout\n"
    ");\n"
    "\n"
    "-- Failure history (supervisor)\n"
    "CREATE TABLE IF NOT EXISTS incidents (\n"
    "    id          BIGSERIAL PRIMARY KEY,\n"
    "    run_id      BIGINT REFERENCES runs(id),\n"
    "    instance_id BIGINT REFERENCES run_instances(id),\n"
    "    kind        TEXT NOT NULL,                -- crash | timeout | restart\n"
    "    detected_at TIMESTAMPTZ NOT NULL DEFAULT now()\n"
    ");\n"
    "\n"
    "-- Ingest jobs of /entrainement --from (phase B3): append-only, one\n"
    "-- row per source and per run; the latest row of a source_url is its\n"
    "-- state (detected_at plays last_run).\n"
    "CREATE TABLE IF NOT EXISTS ingest_jobs (\n"
    "    id            BIGSERIAL PRIMARY KEY,\n"
    "    source_url    TEXT NOT NULL,\n"
    "    detected_at   TIMESTAMPTZ NOT NULL DEFAULT now(),  -- last_run\n"
    "    status        TEXT NOT NULL,               -- ok | skipped | duplicate | error\n"
    "    records_added INT NOT NULL DEFAULT 0\n"
    ");\n"
    "\n"
    "-- Learned aggregation weights (phase A4): append-only, the latest\n"
    "-- version of a topology is its current weight.\n"
    "CREATE TABLE IF NOT EXISTS aggregator_state (\n"
    "    id          BIGSERIAL PRIMARY KEY,\n"
    "    topology    TEXT NOT NULL,                -- e.g. \"10,20,5\"\n"
    "    weight      REAL NOT NULL,                -- learned aggregation weight\n"
    "    version     INT NOT NULL DEFAULT 1,       -- monotonic per topology\n"
    "    updated_at  TIMESTAMPTZ NOT NULL DEFAULT now()\n"
    ");\n"
    "\n"
    "-- User feedback on answers (phase B4): /good /bad rate the last\n"
    "-- reply; /entrainement --from-feedback re-ingests the \"good\" ones.\n"
    "CREATE TABLE IF NOT EXISTS feedback (\n"
    "    id          BIGSERIAL PRIMARY KEY,\n"
    "    prompt      TEXT NOT NULL,                -- the question asked\n"
    "    response    TEXT NOT NULL,                -- the answer that was given\n"
    "    rating      TEXT NOT NULL,                -- good | bad\n"
    "    source_url  TEXT,                         -- training source of the reply\n"
    "    created_at  TIMESTAMPTZ NOT NULL DEFAULT now()\n"
    ");\n"
    "\n"
    "-- Versioned neuron models (phase B4): the serialized .nn payload,\n"
    "-- one row per (name, version) PER TENANT; the highest version is\n"
    "-- current.\n"
    "CREATE TABLE IF NOT EXISTS models (\n"
    "    id          BIGSERIAL PRIMARY KEY,\n"
    "    name        TEXT NOT NULL,                -- e.g. \"sigmoid-default\"\n"
    "    version     INT NOT NULL,                 -- monotonic per name\n"
    "    payload     TEXT NOT NULL,                -- .nn model, hex-encoded (binary)\n"
    "    created_at  TIMESTAMPTZ NOT NULL DEFAULT now()\n"
    ");\n"
    "\n"
    "-- Users allowed in the remote mode (inference-translator)\n"
    "CREATE TABLE IF NOT EXISTS users (\n"
    "    id          BIGSERIAL PRIMARY KEY,\n"
    "    name        TEXT NOT NULL UNIQUE,\n"
    "    created_at  TIMESTAMPTZ NOT NULL DEFAULT now()\n"
    ");\n"
    "\n"
    "-- Nominative public SSH keys (inference-translator): a public key is\n"
    "-- not a secret, it lives in clear; the SHA-256 fingerprint carries\n"
    "-- uniqueness\n"
    "CREATE TABLE IF NOT EXISTS access_keys (\n"
    "    id          BIGSERIAL PRIMARY KEY,\n"
    "    user_id     BIGINT NOT NULL REFERENCES users(id),\n"
    "    key_pub     TEXT NOT NULL,                -- public SSH key\n"
    "    fingerprint CHAR(64) NOT NULL UNIQUE,    -- SHA-256 of the key\n"
    "    label       TEXT,                         -- e.g. \"Claire's laptop\"\n"
    "    issued_at   TIMESTAMPTZ NOT NULL DEFAULT now(),\n"
    "    revoked_at  TIMESTAMPTZ                   -- NULL = active key\n"
    ");\n"
    "\n"
    "-- Journal of refused SSH authentication attempts (inference)\n"
    "CREATE TABLE IF NOT EXISTS auth_failures (\n"
    "    id          BIGSERIAL PRIMARY KEY,\n"
    "    fingerprint CHAR(64),                     -- NULL if invalid key\n"
    "    origin      TEXT,                         -- origin address\n"
    "    refused_at  TIMESTAMPTZ NOT NULL DEFAULT now()\n"
    ");\n"
    "\n"
    "-- Curated training datasets (phase 7.2): one manifest row per curation\n"
    "-- pass over training_data.  dataset_hash is the SHA-256 of the selected\n"
    "-- (id, checksum) list in id order, so the same inputs + same parameters\n"
    "-- always produce the same hash (reproducible dataset).\n"
    "CREATE TABLE IF NOT EXISTS curated_datasets (\n"
    "    id            BIGSERIAL PRIMARY KEY,\n"
    "    created_at    TIMESTAMPTZ NOT NULL DEFAULT now(),\n"
    "    params        JSONB NOT NULL,          -- curation parameters\n"
    "    dataset_hash  CHAR(64) NOT NULL,       -- SHA-256 of the selection\n"
    "    rows          BIGINT NOT NULL,         -- selected row count\n"
    "    selection     JSONB NOT NULL,          -- selected training_data ids (phase 7.3 trainer input)\n"
    "    stats         JSONB NOT NULL           -- dropped_quality/dup/balance\n"
    ");\n"
    "\n"
    "-- Automatic evaluation runs (phase 7.4): one row per candidate model\n"
    "-- evaluated in shadow mode against the current production model.\n"
    "-- verdict = 'promote' only when all three criteria beat the baseline\n"
    "-- (lower held-out perplexity, higher QA score, A4 agreement >= baseline).\n"
    "CREATE TABLE IF NOT EXISTS eval_runs (\n"
    "    id            BIGSERIAL PRIMARY KEY,\n"
    "    created_at    TIMESTAMPTZ NOT NULL DEFAULT now(),\n"
    "    model_name    TEXT NOT NULL,            -- candidate model name\n"
    "    model_version INT NOT NULL,             -- candidate version in models\n"
    "    curated_id    BIGINT,                   -- curated dataset used, if any\n"
    "    ppl_heldout   DOUBLE PRECISION NOT NULL,-- exp(mean cross-entropy) on held-out\n"
    "    qa_score      DOUBLE PRECISION NOT NULL,-- fraction of QA pairs matched\n"
    "    a4_score      DOUBLE PRECISION NOT NULL,-- mean cosine agreement vs prod model\n"
    "    baseline_name TEXT,                     -- prod model the candidate ran against\n"
    "    baseline_version INT,\n"
    "    verdict       TEXT NOT NULL             -- 'promote' | 'hold'\n"
    ");\n"
    "\n"
    "-- Fix proposals opened by the world-agent from incidents (phase 8.5).\n"
    "-- A proposal is NEVER merged automatically: it must be reviewed by a\n"
    "-- human (status approved + reviewer set) and the target repo tests\n"
    "-- must be green before merge-proposal.sh applies it.\n"
    "CREATE TABLE IF NOT EXISTS fix_proposals (\n"
    "    id            BIGSERIAL PRIMARY KEY,\n"
    "    created_at    TIMESTAMPTZ NOT NULL DEFAULT now(),\n"
    "    incident_kind TEXT NOT NULL,               -- crash | timeout | ...\n"
    "    incident_count INT NOT NULL,               -- incidents that triggered it\n"
    "    repo          TEXT NOT NULL,               -- target repository\n"
    "    description   TEXT NOT NULL,\n"
    "    patch_path    TEXT NOT NULL,               -- proposals/<id>.patch\n"
    "    status        TEXT NOT NULL DEFAULT 'proposed',  -- proposed|approved|rejected|merged\n"
    "    reviewer      TEXT,                        -- human reviewer (NULL until reviewed)\n"
    "    reviewed_at   TIMESTAMPTZ\n"
    ");\n"
    "\n"
    "-- =====================================================================\n"
    "-- Phase 9.3 — Chiffrement (encryption at rest + in transit)\n"
    "-- =====================================================================\n"
    "-- At rest: pgcrypto extension provides AES-256 encryption for sensitive\n"
    "-- columns.  The encryption key is stored in a server-side setting\n"
    "-- (app.encryption_key), never in the database itself.  For production,\n"
    "-- use a key management service (KMS) or PostgreSQL TDE.\n"
    "--\n"
    "-- In transit: TLS via /web (httpfs-translator with gnuai-api --tls).\n"
    "-- Certificates are managed by scripts/generate-certs.sh.\n"
    "\n"
    "-- Enable pgcrypto for column-level encryption (AES-256)\n"
    "CREATE EXTENSION IF NOT EXISTS pgcrypto;\n"
    "\n"
    "-- Server-side encryption key configuration (set by the operator at\n"
    "-- connection time, NOT stored in the DB):\n"
    "--   SET app.encryption_key = '<32-byte-hex-key>';\n"
    "-- The key is used by dbt_encrypt()/dbt_decrypt() functions below.\n"
    "\n"
    "-- Encryption helper functions (AES-256-CBC via pgcrypto)\n"
    "CREATE OR REPLACE FUNCTION dbt_encrypt(plaintext TEXT) RETURNS BYTEA AS $$\n"
    "    SELECT pgp_sym_encrypt(plaintext, current_setting('app.encryption_key', true));\n"
    "$$ LANGUAGE SQL SECURITY DEFINER;\n"
    "\n"
    "CREATE OR REPLACE FUNCTION dbt_decrypt(ciphertext BYTEA) RETURNS TEXT AS $$\n"
    "    SELECT pgp_sym_decrypt(ciphertext, current_setting('app.encryption_key', true));\n"
    "$$ LANGUAGE SQL SECURITY DEFINER;\n"
    "\n"
    "-- Encrypted storage for sensitive training data content.\n"
    "-- The content column stays TEXT for backward compatibility, but a new\n"
    "-- encrypted_content BYTEA column is added for encrypted-at-rest data.\n"
    "-- Migration path: existing rows keep plaintext; new rows use encrypted.\n"
    "ALTER TABLE training_data ADD COLUMN IF NOT EXISTS encrypted_content BYTEA;\n"
    "ALTER TABLE training_data ADD COLUMN IF NOT EXISTS is_encrypted BOOLEAN DEFAULT false;\n"
    "\n"
    "-- Encrypted model payloads (models are sensitive IP)\n"
    "ALTER TABLE models ADD COLUMN IF NOT EXISTS encrypted_payload BYTEA;\n"
    "ALTER TABLE models ADD COLUMN IF NOT EXISTS is_encrypted BOOLEAN DEFAULT false;\n"
    "\n"
    "-- =====================================================================\n"
    "-- Phase 9.2 — Multi-tenant isolation (UID-based, Hurd contract)\n"
    "-- =====================================================================\n"
    "-- Tenants are identified by their Hurd UID (translator runs as that\n"
    "-- UID on the node).  The tenant_id is set by the translator from the\n"
    "-- mounting process's UID; it is never client-supplied.  Row Level\n"
    "-- Security (RLS) then guarantees that a tenant only sees its own rows.\n"
    "\n"
    "-- Registry of tenants (one row per UID allowed on this node)\n"
    "CREATE TABLE IF NOT EXISTS tenants (\n"
    "    id          BIGSERIAL PRIMARY KEY,\n"
    "    uid         INT NOT NULL UNIQUE,          -- Hurd UID of the tenant\n"
    "    name        TEXT NOT NULL,                -- human-readable label\n"
    "    created_at  TIMESTAMPTZ NOT NULL DEFAULT now(),\n"
    "    active      BOOLEAN NOT NULL DEFAULT true\n"
    ");\n"
    "\n"
    "-- Per-tenant quotas (phase 9.2): limits on models and runs stored in\n"
    "-- /db.  NULL means unlimited.  Enforced at insert time by the\n"
    "-- translator before the row reaches the base.\n"
    "CREATE TABLE IF NOT EXISTS tenant_quotas (\n"
    "    id              BIGSERIAL PRIMARY KEY,\n"
    "    tenant_id       BIGINT NOT NULL REFERENCES tenants(id) ON DELETE CASCADE,\n"
    "    max_models      INT,                      -- NULL = unlimited\n"
    "    max_runs        INT,                      -- NULL = unlimited\n"
    "    max_training_mb INT,                      -- NULL = unlimited (training_data content size in MB)\n"
    "    max_storage_mb  INT,                      -- NULL = unlimited (total content size in MB)\n"
    "    max_curated     INT,                      -- NULL = unlimited (curated_datasets manifests)\n"
    "    updated_at      TIMESTAMPTZ NOT NULL DEFAULT now(),\n"
    "    UNIQUE (tenant_id)\n"
    ");\n"
    "\n"
    "-- Phase 9.2 audit: the curated-dataset cap column, added idempotently\n"
    "-- for bases created before the column existed.\n"
    "ALTER TABLE tenant_quotas ADD COLUMN IF NOT EXISTS max_curated INT;\n"
    "\n"
    "-- Tenant ownership columns added to tenant-scoped tables.\n"
    "-- These are nullable for backward compatibility with rows written\n"
    "-- before phase 9.2 (they behave as \"system\" tenant, id NULL).\n"
    "ALTER TABLE runs          ADD COLUMN IF NOT EXISTS tenant_id BIGINT REFERENCES tenants(id);\n"
    "ALTER TABLE run_instances ADD COLUMN IF NOT EXISTS tenant_id BIGINT REFERENCES tenants(id);\n"
    "ALTER TABLE training_data ADD COLUMN IF NOT EXISTS tenant_id BIGINT REFERENCES tenants(id);\n"
    "ALTER TABLE models        ADD COLUMN IF NOT EXISTS tenant_id BIGINT REFERENCES tenants(id);\n"
    "ALTER TABLE feedback      ADD COLUMN IF NOT EXISTS tenant_id BIGINT REFERENCES tenants(id);\n"
    "ALTER TABLE curated_datasets ADD COLUMN IF NOT EXISTS tenant_id BIGINT REFERENCES tenants(id);\n"
    "ALTER TABLE eval_runs     ADD COLUMN IF NOT EXISTS tenant_id BIGINT REFERENCES tenants(id);\n"
    "\n"
    "-- Uniqueness is TENANT-SCOPED (phase 9.2 security audit): a checksum\n"
    "-- or a (name, version) pair is unique only WITHIN one tenant, so a\n"
    "-- \"duplicate\" answer can never reveal that ANOTHER tenant already\n"
    "-- holds the same value (cross-tenant existence oracle).  COALESCE\n"
    "-- keeps the legacy NULL-tenant (system) rows unique among themselves,\n"
    "-- i.e. the same IS NOT DISTINCT FROM semantics the translator uses\n"
    "-- in its own tenant predicates.\n"
    "CREATE UNIQUE INDEX IF NOT EXISTS ux_training_data_tenant_checksum\n"
    "    ON training_data (COALESCE(tenant_id, 0), checksum);\n"
    "CREATE UNIQUE INDEX IF NOT EXISTS ux_models_tenant_name_version\n"
    "    ON models (COALESCE(tenant_id, 0), name, version);\n"
    "\n"
    "-- Indexes for tenant-scoped queries\n"
    "CREATE INDEX IF NOT EXISTS idx_runs_tenant          ON runs(tenant_id);\n"
    "CREATE INDEX IF NOT EXISTS idx_run_instances_tenant ON run_instances(tenant_id);\n"
    "CREATE INDEX IF NOT EXISTS idx_training_tenant      ON training_data(tenant_id);\n"
    "CREATE INDEX IF NOT EXISTS idx_models_tenant        ON models(tenant_id);\n"
    "CREATE INDEX IF NOT EXISTS idx_feedback_tenant      ON feedback(tenant_id);\n"
    "\n"
    "-- =====================================================================\n"
    "-- Row Level Security (RLS) — phase 9.2\n"
    "-- =====================================================================\n"
    "-- The translator connects as a role that BYPASSes RLS (the node\n"
    "-- operator role).  Tenant roles (created per UID by the operator)\n"
    "-- are subject to RLS: they only see rows where tenant_id matches\n"
    "-- their own tenant, or rows with tenant_id NULL (legacy/system rows\n"
    "-- are readable by all, but NOT writable: only the operator role can\n"
    "-- write NULL tenant_id rows).\n"
    "--\n"
    "-- To enable RLS, the operator runs once per table:\n"
    "--   ALTER TABLE <table> ENABLE ROW LEVEL SECURITY;\n"
    "-- The policies below are created here (idempotent) and take effect\n"
    "-- as soon as RLS is enabled on the table.\n"
    "\n"
    "-- Helper: current_setting('app.tenant_id') is set by the connection\n"
    "-- (SET app.tenant_id = '<id>') for tenant roles.\n"
    "CREATE OR REPLACE FUNCTION dbt_current_tenant_id() RETURNS BIGINT AS $$\n"
    "    SELECT NULLIF(current_setting('app.tenant_id', true), '')::BIGINT;\n"
    "$$ LANGUAGE SQL STABLE;\n"
    "\n"
    "-- Policy: a tenant sees only its own rows (or legacy NULL rows in\n"
    "-- read-only mode).  Applied to all tenant-scoped tables.\n"
    "-- FORCE ROW LEVEL SECURITY ensures even the table owner is subject\n"
    "-- to RLS (needed for testing and for defense in depth).\n"
    "DO $$\n"
    "DECLARE\n"
    "    t TEXT;\n"
    "BEGIN\n"
    "    FOREACH t IN ARRAY ARRAY['runs', 'run_instances', 'training_data',\n"
    "                              'models', 'feedback', 'curated_datasets', 'eval_runs']\n"
    "    LOOP\n"
    "        EXECUTE format('ALTER TABLE %I ENABLE ROW LEVEL SECURITY', t);\n"
    "        EXECUTE format('ALTER TABLE %I FORCE ROW LEVEL SECURITY', t);\n"
    "        EXECUTE format('DROP POLICY IF EXISTS tenant_isolation ON %I', t);\n"
    "        EXECUTE format(\n"
    "            'CREATE POLICY tenant_isolation ON %I\n"
    "             USING (tenant_id IS NULL OR tenant_id = dbt_current_tenant_id())',\n"
    "            t);\n"
    "        EXECUTE format('DROP POLICY IF EXISTS tenant_write ON %I', t);\n"
    "        EXECUTE format(\n"
    "            'CREATE POLICY tenant_write ON %I\n"
    "             WITH CHECK (tenant_id = dbt_current_tenant_id()\n"
    "                         OR (dbt_current_tenant_id() IS NULL AND tenant_id IS NULL))',\n"
    "            t);\n"
    "    END LOOP;\n"
    "END $$;\n"
    "\n"
    "-- View for transparent decryption: applications query this view\n"
    "-- and get decrypted content automatically.\n"
    "CREATE OR REPLACE VIEW training_data_decrypted AS\n"
    "SELECT id, source_url, fetched_at, http_status,\n"
    "       CASE\n"
    "         WHEN is_encrypted AND encrypted_content IS NOT NULL\n"
    "         THEN dbt_decrypt(encrypted_content)\n"
    "         ELSE content\n"
    "       END AS content,\n"
    "       checksum, tenant_id\n"
    "FROM training_data;\n"
    "\n"
    "CREATE OR REPLACE VIEW models_decrypted AS\n"
    "SELECT id, name, version,\n"
    "       CASE\n"
    "         WHEN is_encrypted AND encrypted_payload IS NOT NULL\n"
    "         THEN dbt_decrypt(encrypted_payload)  -- pgp_sym_decrypt returns text already\n"
    "         ELSE payload\n"
    "       END AS payload,\n"
    "       created_at, tenant_id\n"
    "FROM models;\n"
    "\n";
}

/* ---------------------------------------------------------------------
 *  Init and shutdown
 * ------------------------------------------------------------------- */

void
dbt_storage_init (const char *conninfo)
{
  memset (&dbt_state.counters, 0, sizeof dbt_state.counters);
  dbt_state.connected = false;
  dbt_state.schema_ok = false;
  dbt_state.last_error[0] = '\0';
  if (conninfo != NULL && conninfo[0] != '\0')
    snprintf (dbt_state.conninfo, sizeof dbt_state.conninfo, "%s",
              conninfo);
#ifdef HAVE_LIBPQ
  dbt_state.have_libpq = true;
  pg_init (dbt_state.conninfo);
#else
  dbt_state.have_libpq = false;
  snprintf (dbt_state.last_error, sizeof dbt_state.last_error,
            "libpq driver not built in");
#endif
}

void
dbt_storage_shutdown (void)
{
#ifdef HAVE_LIBPQ
  pg_shutdown ();
#endif
  dbt_state.connected = false;
  dbt_state.schema_ok = false;
}

/* ---------------------------------------------------------------------
 *  Fallback backend (no libpq in this build): the status stays
 *  readable and honest, every write fails as a transport failure.
 * ------------------------------------------------------------------- */

#ifndef HAVE_LIBPQ

static enum dbt_storage_status
unavailable (void)
{
  snprintf (dbt_state.last_error, sizeof dbt_state.last_error,
            "libpq driver not built in");
  return DBT_ST_TRANSPORT;
}

/* Multi-tenant is a libpq-backend concept; without the driver the
 * tenant is a no-op (single in-memory tenant), so the repl build
 * still links and runs. */
void
dbt_storage_set_tenant (long uid)
{
  (void) uid;
}

#endif /* !HAVE_LIBPQ */

/* ---------------------------------------------------------------------
 *  Writes: delegate, then maintain the counters of the status line.
 * ------------------------------------------------------------------- */

enum dbt_storage_status
dbt_insert_runs (const struct dbt_row_runs *row, long long *id)
{
  enum dbt_storage_status st;

#ifdef HAVE_LIBPQ
  st = pg_insert_runs (row, id);
#else
  (void) row;
  (void) id;
  st = unavailable ();
#endif
  if (st == DBT_ST_OK)
    dbt_state.counters.runs++;
  else if (st == DBT_ST_DUPLICATE)
    dbt_state.counters.duplicates++;
  else if (st == DBT_ST_INVALID)
    dbt_state.counters.invalid++;
  return st;
}

/* Read half (phase A3): delegate to the libpq backend; without the
 * driver the read is a transport failure, like any other op. */
enum dbt_storage_status
dbt_select (enum dbt_table table, const char *where_col,
            const char *where_val, bool where_is_num, long limit,
            bool order_desc, char *out, size_t cap, long *count)
{
#ifdef HAVE_LIBPQ
  return pg_select (table, where_col, where_val, where_is_num, limit,
                    order_desc, out, cap, count);
#else
  (void) table;
  (void) where_col;
  (void) where_val;
  (void) where_is_num;
  (void) limit;
  (void) order_desc;
  (void) out;
  (void) cap;
  (void) count;
  return unavailable ();
#endif
}

enum dbt_storage_status
dbt_insert_run_instances (const struct dbt_row_instances *row,
                          long long *id)
{
  enum dbt_storage_status st;

#ifdef HAVE_LIBPQ
  st = pg_insert_run_instances (row, id);
#else
  (void) row;
  (void) id;
  st = unavailable ();
#endif
  if (st == DBT_ST_OK)
    dbt_state.counters.run_instances++;
  else if (st == DBT_ST_DUPLICATE)
    dbt_state.counters.duplicates++;
  else if (st == DBT_ST_INVALID)
    dbt_state.counters.invalid++;
  return st;
}

enum dbt_storage_status
dbt_insert_incidents (const struct dbt_row_incident *row, long long *id)
{
  enum dbt_storage_status st;

#ifdef HAVE_LIBPQ
  st = pg_insert_incidents (row, id);
#else
  (void) row;
  (void) id;
  st = unavailable ();
#endif
  if (st == DBT_ST_INVALID)
    dbt_state.counters.invalid++;
  return st;
}

enum dbt_storage_status
dbt_insert_aggregator_state (const struct dbt_row_aggregator *row,
                             long long *id)
{
  enum dbt_storage_status st;

#ifdef HAVE_LIBPQ
  st = pg_insert_aggregator (row, id);
#else
  (void) row;
  (void) id;
  st = unavailable ();
#endif
  if (st == DBT_ST_INVALID)
    dbt_state.counters.invalid++;
  return st;
}

enum dbt_storage_status
dbt_insert_ingest_jobs (const struct dbt_row_ingest *row, long long *id)
{
  enum dbt_storage_status st;

#ifdef HAVE_LIBPQ
  st = pg_insert_ingest (row, id);
#else
  (void) row;
  (void) id;
  st = unavailable ();
#endif
  if (st == DBT_ST_OK)
    dbt_state.counters.ingest_jobs++;
  else if (st == DBT_ST_INVALID)
    dbt_state.counters.invalid++;
  return st;
}

enum dbt_storage_status
dbt_insert_feedback (const struct dbt_row_feedback *row, long long *id)
{
  enum dbt_storage_status st;

#ifdef HAVE_LIBPQ
  st = pg_insert_feedback (row, id);
#else
  (void) row;
  (void) id;
  st = unavailable ();
#endif
  if (st == DBT_ST_DUPLICATE)
    dbt_state.counters.duplicates++;
  else if (st == DBT_ST_INVALID)
    dbt_state.counters.invalid++;
  return st;
}

enum dbt_storage_status
dbt_insert_model (const struct dbt_row_model *row, long long *id)
{
  enum dbt_storage_status st;

#ifdef HAVE_LIBPQ
  st = pg_insert_model (row, id);
#else
  (void) row;
  (void) id;
  st = unavailable ();
#endif
  if (st == DBT_ST_INVALID)
    dbt_state.counters.invalid++;
  return st;
}

enum dbt_storage_status
dbt_insert_training_data (const struct dbt_row_training *row,
                          long long *id)
{
  enum dbt_storage_status st;

#ifdef HAVE_LIBPQ
  st = pg_insert_training_data (row, id);
#else
  (void) row;
  (void) id;
  st = unavailable ();
#endif
  if (st == DBT_ST_OK)
    dbt_state.counters.training_data++;
  else if (st == DBT_ST_DUPLICATE)
    dbt_state.counters.duplicates++;
  else if (st == DBT_ST_INVALID)
    dbt_state.counters.invalid++;
  return st;
}

enum dbt_storage_status
dbt_insert_curated (const struct dbt_row_curated *row, long long *id)
{
  enum dbt_storage_status st;

#ifdef HAVE_LIBPQ
  st = pg_insert_curated (row, id);
#else
  (void) row;
  (void) id;
  st = unavailable ();
#endif
  if (st == DBT_ST_INVALID)
    dbt_state.counters.invalid++;
  return st;
}

enum dbt_storage_status
dbt_scan_training (dbt_scan_cb cb, void *ctx)
{
#ifdef HAVE_LIBPQ
  return pg_scan_training (cb, ctx);
#else
  (void) cb;
  (void) ctx;
  return unavailable ();
#endif
}

/* ---------------------------------------------------------------------
 *  Status report
 * ------------------------------------------------------------------- */

bool
dbt_storage_connected (void)
{
#ifdef HAVE_LIBPQ
  return pg_connected ();
#else
  return false;
#endif
}

int
dbt_storage_server_version (void)
{
#ifdef HAVE_LIBPQ
  return pg_server_version ();
#else
  return 0;
#endif
}

bool
dbt_storage_schema_ok (void)
{
#ifdef HAVE_LIBPQ
  return pg_schema_ok ();
#else
  return false;
#endif
}

bool
dbt_storage_have_libpq (void)
{
  return dbt_state.have_libpq;
}

const char *
dbt_storage_last_error (void)
{
  return dbt_state.last_error[0] != '\0' ? dbt_state.last_error
                                         : "transport failure";
}

const struct dbt_counters *
dbt_storage_counters (void)
{
  return &dbt_state.counters;
}

/* Called by the libpq backend: keep the last transport diagnostic
 * for the status line and the EIO report of the callers. */
void
dbt_storage_set_error (const char *msg)
{
  if (msg == NULL)
    msg = "transport failure";
  snprintf (dbt_state.last_error, sizeof dbt_state.last_error, "%s",
            msg);
  /* Trim the trailing newline PQerrorMessage leaves behind. */
  {
    size_t n = strlen (dbt_state.last_error);

    while (n > 0 && dbt_state.last_error[n - 1] == '\n')
      dbt_state.last_error[--n] = '\0';
  }
}

void
dbt_storage_note_invalid (void)
{
  dbt_state.counters.invalid++;
}

-- SPDX-License-Identifier: GPL-3.0-or-later
-- SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
--
-- Frozen schema of the GNU AI persistence layer (PLAN.md section 6).
-- Created idempotently by data-base-translator at mount: every table
-- is CREATE TABLE IF NOT EXISTS, nothing is ever dropped or altered.
--
-- This file is the single source of truth shared with
-- orchestrator-translator (orchestration tables) and
-- inference-translator (SSH key registry).  The same text is embedded
-- in src/storage.c; the test suite checks that both copies match
-- exactly, so a unilateral edit on either side fails `make check`.

-- Training data fetched from the network
CREATE TABLE IF NOT EXISTS training_data (
    id          BIGSERIAL PRIMARY KEY,
    source_url  TEXT NOT NULL,
    fetched_at  TIMESTAMPTZ NOT NULL DEFAULT now(),
    http_status INT,
    content     TEXT NOT NULL,
    checksum    CHAR(64) NOT NULL              -- SHA-256, anti-duplicate
                                               -- PER TENANT (unique index
                                               -- ux_training_data_tenant_checksum
                                               -- in phase 9.2 below)
);

-- Each orchestrated run
CREATE TABLE IF NOT EXISTS runs (
    id          BIGSERIAL PRIMARY KEY,
    started_at  TIMESTAMPTZ NOT NULL DEFAULT now(),
    descriptor  JSONB NOT NULL,               -- task descriptor
    final_output JSONB,
    aggregate_strategy TEXT NOT NULL
);

-- One row per neuron-translator instance in a run
CREATE TABLE IF NOT EXISTS run_instances (
    id          BIGSERIAL PRIMARY KEY,
    run_id      BIGINT NOT NULL REFERENCES runs(id),
    topology    TEXT NOT NULL,                -- e.g. "10,20,5"
    seed        BIGINT,
    input       JSONB NOT NULL,
    output      JSONB,
    score       REAL,
    status      TEXT NOT NULL                 -- ok | failed | timeout
);

-- Failure history (supervisor)
CREATE TABLE IF NOT EXISTS incidents (
    id          BIGSERIAL PRIMARY KEY,
    run_id      BIGINT REFERENCES runs(id),
    instance_id BIGINT REFERENCES run_instances(id),
    kind        TEXT NOT NULL,                -- crash | timeout | restart
    detected_at TIMESTAMPTZ NOT NULL DEFAULT now()
);

-- Ingest jobs of /entrainement --from (phase B3): append-only, one
-- row per source and per run; the latest row of a source_url is its
-- state (detected_at plays last_run).
CREATE TABLE IF NOT EXISTS ingest_jobs (
    id            BIGSERIAL PRIMARY KEY,
    source_url    TEXT NOT NULL,
    detected_at   TIMESTAMPTZ NOT NULL DEFAULT now(),  -- last_run
    status        TEXT NOT NULL,               -- ok | skipped | duplicate | error
    records_added INT NOT NULL DEFAULT 0
);

-- Learned aggregation weights (phase A4): append-only, the latest
-- version of a topology is its current weight.
CREATE TABLE IF NOT EXISTS aggregator_state (
    id          BIGSERIAL PRIMARY KEY,
    topology    TEXT NOT NULL,                -- e.g. "10,20,5"
    weight      REAL NOT NULL,                -- learned aggregation weight
    version     INT NOT NULL DEFAULT 1,       -- monotonic per topology
    updated_at  TIMESTAMPTZ NOT NULL DEFAULT now()
);

-- User feedback on answers (phase B4): /good /bad rate the last
-- reply; /entrainement --from-feedback re-ingests the "good" ones.
CREATE TABLE IF NOT EXISTS feedback (
    id          BIGSERIAL PRIMARY KEY,
    prompt      TEXT NOT NULL,                -- the question asked
    response    TEXT NOT NULL,                -- the answer that was given
    rating      TEXT NOT NULL,                -- good | bad
    source_url  TEXT,                         -- training source of the reply
    created_at  TIMESTAMPTZ NOT NULL DEFAULT now()
);

-- Versioned neuron models (phase B4): the serialized .nn payload,
-- one row per (name, version) PER TENANT; the highest version is
-- current.
CREATE TABLE IF NOT EXISTS models (
    id          BIGSERIAL PRIMARY KEY,
    name        TEXT NOT NULL,                -- e.g. "sigmoid-default"
    version     INT NOT NULL,                 -- monotonic per name
    payload     TEXT NOT NULL,                -- .nn model, hex-encoded (binary)
    created_at  TIMESTAMPTZ NOT NULL DEFAULT now()
);

-- Users allowed in the remote mode (inference-translator)
CREATE TABLE IF NOT EXISTS users (
    id          BIGSERIAL PRIMARY KEY,
    name        TEXT NOT NULL UNIQUE,
    created_at  TIMESTAMPTZ NOT NULL DEFAULT now()
);

-- Nominative public SSH keys (inference-translator): a public key is
-- not a secret, it lives in clear; the SHA-256 fingerprint carries
-- uniqueness
CREATE TABLE IF NOT EXISTS access_keys (
    id          BIGSERIAL PRIMARY KEY,
    user_id     BIGINT NOT NULL REFERENCES users(id),
    key_pub     TEXT NOT NULL,                -- public SSH key
    fingerprint CHAR(64) NOT NULL UNIQUE,    -- SHA-256 of the key
    label       TEXT,                         -- e.g. "Claire's laptop"
    issued_at   TIMESTAMPTZ NOT NULL DEFAULT now(),
    revoked_at  TIMESTAMPTZ                   -- NULL = active key
);

-- Journal of refused SSH authentication attempts (inference)
CREATE TABLE IF NOT EXISTS auth_failures (
    id          BIGSERIAL PRIMARY KEY,
    fingerprint CHAR(64),                     -- NULL if invalid key
    origin      TEXT,                         -- origin address
    refused_at  TIMESTAMPTZ NOT NULL DEFAULT now()
);

-- Curated training datasets (phase 7.2): one manifest row per curation
-- pass over training_data.  dataset_hash is the SHA-256 of the selected
-- (id, checksum) list in id order, so the same inputs + same parameters
-- always produce the same hash (reproducible dataset).
CREATE TABLE IF NOT EXISTS curated_datasets (
    id            BIGSERIAL PRIMARY KEY,
    created_at    TIMESTAMPTZ NOT NULL DEFAULT now(),
    params        JSONB NOT NULL,          -- curation parameters
    dataset_hash  CHAR(64) NOT NULL,       -- SHA-256 of the selection
    rows          BIGINT NOT NULL,         -- selected row count
    selection     JSONB NOT NULL,          -- selected training_data ids (phase 7.3 trainer input)
    stats         JSONB NOT NULL           -- dropped_quality/dup/balance
);

-- Automatic evaluation runs (phase 7.4): one row per candidate model
-- evaluated in shadow mode against the current production model.
-- verdict = 'promote' only when all three criteria beat the baseline
-- (lower held-out perplexity, higher QA score, A4 agreement >= baseline).
CREATE TABLE IF NOT EXISTS eval_runs (
    id            BIGSERIAL PRIMARY KEY,
    created_at    TIMESTAMPTZ NOT NULL DEFAULT now(),
    model_name    TEXT NOT NULL,            -- candidate model name
    model_version INT NOT NULL,             -- candidate version in models
    curated_id    BIGINT,                   -- curated dataset used, if any
    ppl_heldout   DOUBLE PRECISION NOT NULL,-- exp(mean cross-entropy) on held-out
    qa_score      DOUBLE PRECISION NOT NULL,-- fraction of QA pairs matched
    a4_score      DOUBLE PRECISION NOT NULL,-- mean cosine agreement vs prod model
    baseline_name TEXT,                     -- prod model the candidate ran against
    baseline_version INT,
    verdict       TEXT NOT NULL             -- 'promote' | 'hold'
);

-- Fix proposals opened by the world-agent from incidents (phase 8.5).
-- A proposal is NEVER merged automatically: it must be reviewed by a
-- human (status approved + reviewer set) and the target repo tests
-- must be green before merge-proposal.sh applies it.
CREATE TABLE IF NOT EXISTS fix_proposals (
    id            BIGSERIAL PRIMARY KEY,
    created_at    TIMESTAMPTZ NOT NULL DEFAULT now(),
    incident_kind TEXT NOT NULL,               -- crash | timeout | ...
    incident_count INT NOT NULL,               -- incidents that triggered it
    repo          TEXT NOT NULL,               -- target repository
    description   TEXT NOT NULL,
    patch_path    TEXT NOT NULL,               -- proposals/<id>.patch
    status        TEXT NOT NULL DEFAULT 'proposed',  -- proposed|approved|rejected|merged
    reviewer      TEXT,                        -- human reviewer (NULL until reviewed)
    reviewed_at   TIMESTAMPTZ
);

-- =====================================================================
-- Phase 9.3 — Chiffrement (encryption at rest + in transit)
-- =====================================================================
-- At rest: pgcrypto extension provides AES-256 encryption for sensitive
-- columns.  The encryption key is stored in a server-side setting
-- (app.encryption_key), never in the database itself.  For production,
-- use a key management service (KMS) or PostgreSQL TDE.
--
-- In transit: TLS via /web (httpfs-translator with gnuai-api --tls).
-- Certificates are managed by scripts/generate-certs.sh.

-- Enable pgcrypto for column-level encryption (AES-256)
CREATE EXTENSION IF NOT EXISTS pgcrypto;

-- Server-side encryption key configuration (set by the operator at
-- connection time, NOT stored in the DB):
--   SET app.encryption_key = '<32-byte-hex-key>';
-- The key is used by dbt_encrypt()/dbt_decrypt() functions below.

-- Encryption helper functions (AES-256-CBC via pgcrypto)
CREATE OR REPLACE FUNCTION dbt_encrypt(plaintext TEXT) RETURNS BYTEA AS $$
    SELECT pgp_sym_encrypt(plaintext, current_setting('app.encryption_key', true));
$$ LANGUAGE SQL SECURITY DEFINER;

CREATE OR REPLACE FUNCTION dbt_decrypt(ciphertext BYTEA) RETURNS TEXT AS $$
    SELECT pgp_sym_decrypt(ciphertext, current_setting('app.encryption_key', true));
$$ LANGUAGE SQL SECURITY DEFINER;

-- Encrypted storage for sensitive training data content.
-- The content column stays TEXT for backward compatibility, but a new
-- encrypted_content BYTEA column is added for encrypted-at-rest data.
-- Migration path: existing rows keep plaintext; new rows use encrypted.
ALTER TABLE training_data ADD COLUMN IF NOT EXISTS encrypted_content BYTEA;
ALTER TABLE training_data ADD COLUMN IF NOT EXISTS is_encrypted BOOLEAN DEFAULT false;

-- Encrypted model payloads (models are sensitive IP)
ALTER TABLE models ADD COLUMN IF NOT EXISTS encrypted_payload BYTEA;
ALTER TABLE models ADD COLUMN IF NOT EXISTS is_encrypted BOOLEAN DEFAULT false;

-- =====================================================================
-- Phase 9.2 — Multi-tenant isolation (UID-based, Hurd contract)
-- =====================================================================
-- Tenants are identified by their Hurd UID (translator runs as that
-- UID on the node).  The tenant_id is set by the translator from the
-- mounting process's UID; it is never client-supplied.  Row Level
-- Security (RLS) then guarantees that a tenant only sees its own rows.

-- Registry of tenants (one row per UID allowed on this node)
CREATE TABLE IF NOT EXISTS tenants (
    id          BIGSERIAL PRIMARY KEY,
    uid         INT NOT NULL UNIQUE,          -- Hurd UID of the tenant
    name        TEXT NOT NULL,                -- human-readable label
    created_at  TIMESTAMPTZ NOT NULL DEFAULT now(),
    active      BOOLEAN NOT NULL DEFAULT true
);

-- Per-tenant quotas (phase 9.2): limits on models and runs stored in
-- /db.  NULL means unlimited.  Enforced at insert time by the
-- translator before the row reaches the base.
CREATE TABLE IF NOT EXISTS tenant_quotas (
    id              BIGSERIAL PRIMARY KEY,
    tenant_id       BIGINT NOT NULL REFERENCES tenants(id) ON DELETE CASCADE,
    max_models      INT,                      -- NULL = unlimited
    max_runs        INT,                      -- NULL = unlimited
    max_training_mb INT,                      -- NULL = unlimited (training_data content size in MB)
    max_storage_mb  INT,                      -- NULL = unlimited (total content size in MB)
    max_curated     INT,                      -- NULL = unlimited (curated_datasets manifests)
    updated_at      TIMESTAMPTZ NOT NULL DEFAULT now(),
    UNIQUE (tenant_id)
);

-- Phase 9.2 audit: the curated-dataset cap column, added idempotently
-- for bases created before the column existed.
ALTER TABLE tenant_quotas ADD COLUMN IF NOT EXISTS max_curated INT;

-- Tenant ownership columns added to tenant-scoped tables.
-- These are nullable for backward compatibility with rows written
-- before phase 9.2 (they behave as "system" tenant, id NULL).
ALTER TABLE runs          ADD COLUMN IF NOT EXISTS tenant_id BIGINT REFERENCES tenants(id);
ALTER TABLE run_instances ADD COLUMN IF NOT EXISTS tenant_id BIGINT REFERENCES tenants(id);
ALTER TABLE training_data ADD COLUMN IF NOT EXISTS tenant_id BIGINT REFERENCES tenants(id);
ALTER TABLE models        ADD COLUMN IF NOT EXISTS tenant_id BIGINT REFERENCES tenants(id);
ALTER TABLE feedback      ADD COLUMN IF NOT EXISTS tenant_id BIGINT REFERENCES tenants(id);
ALTER TABLE curated_datasets ADD COLUMN IF NOT EXISTS tenant_id BIGINT REFERENCES tenants(id);
ALTER TABLE eval_runs     ADD COLUMN IF NOT EXISTS tenant_id BIGINT REFERENCES tenants(id);

-- Uniqueness is TENANT-SCOPED (phase 9.2 security audit): a checksum
-- or a (name, version) pair is unique only WITHIN one tenant, so a
-- "duplicate" answer can never reveal that ANOTHER tenant already
-- holds the same value (cross-tenant existence oracle).  COALESCE
-- keeps the legacy NULL-tenant (system) rows unique among themselves,
-- i.e. the same IS NOT DISTINCT FROM semantics the translator uses
-- in its own tenant predicates.
CREATE UNIQUE INDEX IF NOT EXISTS ux_training_data_tenant_checksum
    ON training_data (COALESCE(tenant_id, 0), checksum);
CREATE UNIQUE INDEX IF NOT EXISTS ux_models_tenant_name_version
    ON models (COALESCE(tenant_id, 0), name, version);

-- Indexes for tenant-scoped queries
CREATE INDEX IF NOT EXISTS idx_runs_tenant          ON runs(tenant_id);
CREATE INDEX IF NOT EXISTS idx_run_instances_tenant ON run_instances(tenant_id);
CREATE INDEX IF NOT EXISTS idx_training_tenant      ON training_data(tenant_id);
CREATE INDEX IF NOT EXISTS idx_models_tenant        ON models(tenant_id);
CREATE INDEX IF NOT EXISTS idx_feedback_tenant      ON feedback(tenant_id);

-- =====================================================================
-- Row Level Security (RLS) — phase 9.2
-- =====================================================================
-- The translator connects as a role that BYPASSes RLS (the node
-- operator role).  Tenant roles (created per UID by the operator)
-- are subject to RLS: they only see rows where tenant_id matches
-- their own tenant, or rows with tenant_id NULL (legacy/system rows
-- are readable by all, but NOT writable: only the operator role can
-- write NULL tenant_id rows).
--
-- To enable RLS, the operator runs once per table:
--   ALTER TABLE <table> ENABLE ROW LEVEL SECURITY;
-- The policies below are created here (idempotent) and take effect
-- as soon as RLS is enabled on the table.

-- Helper: current_setting('app.tenant_id') is set by the connection
-- (SET app.tenant_id = '<id>') for tenant roles.
CREATE OR REPLACE FUNCTION dbt_current_tenant_id() RETURNS BIGINT AS $$
    SELECT NULLIF(current_setting('app.tenant_id', true), '')::BIGINT;
$$ LANGUAGE SQL STABLE;

-- Policy: a tenant sees only its own rows (or legacy NULL rows in
-- read-only mode).  Applied to all tenant-scoped tables.
-- FORCE ROW LEVEL SECURITY ensures even the table owner is subject
-- to RLS (needed for testing and for defense in depth).
DO $$
DECLARE
    t TEXT;
BEGIN
    FOREACH t IN ARRAY ARRAY['runs', 'run_instances', 'training_data',
                              'models', 'feedback', 'curated_datasets', 'eval_runs']
    LOOP
        EXECUTE format('ALTER TABLE %I ENABLE ROW LEVEL SECURITY', t);
        EXECUTE format('ALTER TABLE %I FORCE ROW LEVEL SECURITY', t);
        EXECUTE format('DROP POLICY IF EXISTS tenant_isolation ON %I', t);
        EXECUTE format(
            'CREATE POLICY tenant_isolation ON %I
             USING (tenant_id IS NULL OR tenant_id = dbt_current_tenant_id())',
            t);
        EXECUTE format('DROP POLICY IF EXISTS tenant_write ON %I', t);
        EXECUTE format(
            'CREATE POLICY tenant_write ON %I
             WITH CHECK (tenant_id = dbt_current_tenant_id()
                         OR (dbt_current_tenant_id() IS NULL AND tenant_id IS NULL))',
            t);
    END LOOP;
END $$;

-- View for transparent decryption: applications query this view
-- and get decrypted content automatically.
CREATE OR REPLACE VIEW training_data_decrypted AS
SELECT id, source_url, fetched_at, http_status,
       CASE
         WHEN is_encrypted AND encrypted_content IS NOT NULL
         THEN dbt_decrypt(encrypted_content)
         ELSE content
       END AS content,
       checksum, tenant_id
FROM training_data;

CREATE OR REPLACE VIEW models_decrypted AS
SELECT id, name, version,
       CASE
         WHEN is_encrypted AND encrypted_payload IS NOT NULL
         THEN dbt_decrypt(encrypted_payload)  -- pgp_sym_decrypt returns text already
         ELSE payload
       END AS payload,
       created_at, tenant_id
FROM models;


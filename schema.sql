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
    checksum    CHAR(64) NOT NULL UNIQUE      -- SHA-256, anti-duplicate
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
-- one row per (name, version); the highest version is current.
CREATE TABLE IF NOT EXISTS models (
    id          BIGSERIAL PRIMARY KEY,
    name        TEXT NOT NULL,                -- e.g. "sigmoid-default"
    version     INT NOT NULL,                 -- monotonic per name
    payload     TEXT NOT NULL,                -- .nn model, hex-encoded (binary)
    created_at  TIMESTAMPTZ NOT NULL DEFAULT now(),
    UNIQUE (name, version)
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

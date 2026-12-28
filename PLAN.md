<!--
SPDX-License-Identifier: GPL-3.0-or-later
Copyright (C) 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>

This file is part of the Data Base Translator and is free software:
you can redistribute it and/or modify it under the terms of the GNU
General Public License as published by the Free Software Foundation,
either version 3 of the License, or (at your option) any later version.
-->

# Data Base Translator — Project and roadmap

`data-base-translator` is the **persistence layer** of the
GNU AI stack for GNU/Hurd. It performs no neural computation itself: it
exposes a PostgreSQL database as a Hurd filesystem, so
that the other translators — first of all
[orchestrator-translator](https://github.com/gnu-ai/orchestrator-translator)
— write and read their data (training data,
runs, results, incidents, the SSH public key registry of the remote
mode of
[inference-translator](https://github.com/gnu-ai/inference-translator))
through plain POSIX `write`/`read`, never by linking a
SQL client library nor opening a socket to the server.

License: GPLv3 or later. Language: C23, POSIX.1-2008,
Hurd interfaces (`trivfs`), PostgreSQL client via `libpq`.

---

## 1. Role and positioning

The Hurd spirit is respected: each responsibility stays in a
dedicated translator, persistence only **stores and serves**.

| Component | Responsibility | Link |
|---|---|---|
| `orchestrator-translator` | coordination: scheduler, supervisor, evaluator, aggregator; writes and reads via `/db` | gnu-ai/orchestrator-translator |
| `neuron-translator` | compute unit: feedforward sigmoid network, driven by POSIX | gnu-ai/neuron-translator |
| `inference-translator` | dialogue interface: prompts, structured queries, remote mode authenticated by SSH key | gnu-ai/inference-translator |
| `httpfs-translator` | pure HTTP transport → filesystem (`content`, `headers`, `status`) | gnu-ai/httpfs-translator |
| `data-base-translator` | PostgreSQL persistence: training data, runs, results, history, SSH keys | this repository |

### What this translator guarantees to the others

- **A single SQL entry point**: `data-base-translator` is
  the only component of the stack allowed to talk to PostgreSQL. The
  others know only `/db` and its exchange contract.
- **Durability from the first run**: every piece of data written by
  the orchestrator is persisted immediately; no "without
  DB" path can open up in the stack.
- **Replayability**: what was acquired over the network or computed
  can be read back later, identically, network off.
- **Private keys never seen**: the registry of the remote mode
  of `inference-translator` stores only **SSH public keys**
  and their fingerprints; a private key never crosses `/db`.

### What it does not do

- No orchestration, evaluation or aggregation logic: it
  stores scores, it does not compute them.
- No content interpretation: an HTTP `content` is an
  opaque `TEXT`, including a 404 error page.
- No decisions about the data: a duplicate (`checksum`) is
  reported to the caller, never silently overwritten nor ignored.
- No authorization decisions: it serves the public key
  registry; it is sshd (via `authorized_keys` generated from the
  registry) and the `inference` server that accept or refuse the
  connection.

---

## 2. Main features

1. **Translator mounted on `/db`**: driven by the POSIX
   commands (`settrans`, `write`, `read`), queryable with `cat`.
2. **Idempotent schema creation**: at mount, the tables
   `training_data`, `runs`, `run_instances`, `incidents`,
   `users`, `access_keys` and `auth_failures` (section 6)
   are created if absent, never destroying existing data.
3. **Record writes**: one JSON line submitted via
   `write` becomes a table row (`insert into training_data`,
   `insert into runs`, …) via prepared statements.
4. **Query reads**: a query submitted via `write` (filters,
   sorting, pagination) produces a stream of JSON lines readable by
   `read`: training sets, run history, incidents.
5. **SHA-256 deduplication**: the `UNIQUE` constraint on
   `training_data.checksum` is exposed to the caller as a
   readable status (`duplicate`), not as a fatal POSIX error.
6. **Tree navigation**: `/db/runs/<id>`,
   `/db/runs/<id>/instances`, `/db/training_data/<id>`,
   `/db/users`, `/db/access_keys` … directly readable, mirroring
   the SQL tables.
7. **State and diagnostics**: `/db/status` (server connection,
   schema version, counters), `/db/schema` (read-only DDL).
8. **SSH key registry**: registration of **public** SSH keys
   of the remote mode of `inference-translator`,
   SHA-256 anti-duplicate fingerprints, revocation, and the log of
   refused authentication attempts (`auth_failures`).

---

## 3. Architecture and data flows

### 3.1 Overview

```
        ┌──────────────────────────────────────┐
        │       orchestrator-translator        │
        │  scheduler / supervisor /           │
        │  evaluator / aggregator             │
        └───┬────────────────────────────▲───┘
            │ write (records,           │ read (queries,
            │      queries)               │      results)
            ▼                             │
        ┌───────────────────────┐
        │  data-base-translator │  /db : POSIX ↔ SQL
        │  trivfs / netfs       │
        └──────────┬────────────┘
                   │ libpq (prepared, one connection
                   │ per translator, not per query)
                   ▼
             ┌────────────┐
             │ PostgreSQL │
             └────────────┘
```

### 3.2 Nominal flow of a record

1. The orchestrator mounts `data-base-translator` on `/db` (e.g.
   `settrans /db /hurd/db-translator --conninfo "dbname=gnuai"`).
2. At startup, the translator checks the connection, creates or
   reuses the schema (section 6), exposes `/db/status`.
3. The orchestrator writes one JSON line:
   `{ "table": "runs", "row": { "descriptor": …,
   "aggregate_strategy": "majority" } }`.
4. The translator turns the line into a prepared statement, runs it,
   and makes the assigned id visible:
   `{ "ok": true, "id": 42 }`.
5. To read back: the orchestrator writes a query
   (`{ "select": "run_instances", "where": { "run_id": 42 } }`)
   then reads the result line by line, as JSON.

### 3.2 bis Nominal flow of an SSH key (remote mode of inference)

1. The cluster operator registers a user's **public** SSH key: they
   write one JSON line to `/db`:
   `{ "table": "access_keys", "row": { "user": "claire",
   "key_pub": "ssh-ed25519 AAAA…", "label": "laptop" } }`.
2. The translator computes the SHA-256 fingerprint of the public key,
   writes it along with `key_pub` (uniqueness is on `fingerprint`) and
   returns the assigned id: `{ "ok": true, "id": 7 }`.
   A public key is not a secret: it is stored in clear text.
3. The `inference` server reads the active registry
   (`{ "select": "access_keys", "where": { "revoked": false } }`)
   and **generates `authorized_keys` from this registry** — the only
   source of truth for remote access; sshd authenticates
   the user at SSH connection time.
4. Each SSH authentication failure is logged by the
   `inference` server:
   `{ "table": "auth_failures", "row": { "fingerprint": "…",
   "origin": "10.0.0.4" } }`.
5. Revoking is writing a date: `{ "revoke": "access_keys",
   "id": 7 }` sets `revoked_at` — then regenerate
   `authorized_keys`; never a deletion: the audit trail stays
   possible.

### 3.3 Interface contracts (key principle)

The `orchestrator → database` contract is frozen in phase 0 on the
orchestrator side; the `inference → database` contract (SSH key
registry) is frozen in phase 0 on the `inference-translator` side. This
repository implements them as they are. Every interaction goes through
the filesystem, never through sockets on the caller side, nor a
proprietary API:

| Contract | Exchange |
|---|---|
| `caller → /db` (write) | `write` of one JSON line: insertion (`table` + `row`) or query (`select` + filters). |
| `/db → caller` (read) | `read` of the result: JSON lines (one per record) or status (`{ "ok": … }`, `{ "duplicate": … }`). |
| `caller → /db` (navigation) | direct `read` of `/db/runs/<id>`, `/db/training_data/<id>`, `/db/incidents`, `/db/users`, `/db/access_keys`, … without a prior query. |
| `mount` | `settrans` of `/db` with the libpq `conninfo` string as argument; frozen nodes: `/db/status`, `/db/schema`, `/db/training_data`, `/db/runs`, `/db/run_instances`, `/db/incidents`, `/db/users`, `/db/access_keys`, `/db/auth_failures`. |
| `inference → /db` (keys) | `write` of an SSH public key record (`user` + `key_pub`), of a revocation or of an SSH authentication failure; `read` of the active registry to generate `authorized_keys`. |

---

## 4. Design decisions

### Why a translator, and not a library linked into the orchestrator?

Because each responsibility stays in a dedicated translator, and
the orchestrator must know neither the binaries nor the
implementation details of its neighbors. A translator mounted on
`/db` brings three guarantees that a library does not:

- **replaceability**: the PostgreSQL server (host, version,
  database) can change without recompiling the orchestrator — only
  `/db` and its `conninfo` move;
- **sharing**: several translators write into the same database
  without depending on a binding format;
- **inspection**: the state of the persistence is readable by
  the user with `cat`, like everything else in the stack.

### Zero allocation on the hot paths — and the SQL driver?

The discipline of `neuron-translator` and of the orchestrator
applies, adapted to the driver: prepared statements are
**allocated once and for all at mount** (the schema is known and frozen),
the JSON line buffers are pre-allocated contiguous areas,
and only the large responses (`content` of
`training_data`) are served in pages, with a read cursor.
No allocation per line on read, none per record on write.

### SQL errors ≠ POSIX errors

In the `httpfs` spirit ("a non-200 status is not a
POSIX error"), the **expected** constraints of the database are
usable data, not failures: a `checksum` duplicate is returned
as `{ "duplicate": <existing id> }` and the caller decides the
policy. Only transport-layer failures (server unreachable, lost
connection) surface as `EIO` — and in that case the translator retries
the connection and becomes readable again, it does not die.

### Content uniqueness lock

The SHA-256 fingerprint is computed by the **client** (the orchestrator
already holds the content) and supplied in the JSON line; the
translator only verifies it (length, hexadecimal) and
hands it to the `UNIQUE` constraint. The translator stays
ignorant of the contents.

### SSH keys: public by nature, private keys never seen

The registry stores only **public** SSH keys — they are
not secrets: they live in clear text, with a SHA-256 fingerprint
(`fingerprint`) that carries uniqueness and the failure log. The
private part never leaves the user's machine and never
crosses `/db`. Revocation is a date (`revoked_at`),
not a deletion — the audit trail stays possible. The translator does
not decide authorization: it serves the registry; sshd
authenticates via `authorized_keys` generated from this registry, the
`inference` server decides the rest.

### One connection, prepared statements

The MVP keeps **a single libpq connection** with a fixed set of
prepared statements (one per table and per contract operation type).
The connection pool only arrives if several concurrent
translators require it — measured before being built.

### The cluster from phase 3 on: measured concurrency, anticipated registry

From phase 3 on, several nodes of an orchestrator
cluster write and read **simultaneously** in `/db`. Three decisions:

1. The **lock on the libpq connection** is the default
   mechanism; the pool only arrives if measurements require it. The
   cluster does not force the pool — it makes it **measurable**.
2. The `users` and `access_keys` tables are created as early as phase 3
   (instead of phase 5), because the authentication of
   cluster nodes and users needs them from the
   first remote node. Their full exploitation
   (`authorized_keys` synchronization, `auth_failures` log)
   stays in phase 5.
3. No write must leave a partially visible state, whatever
   the number of writers — it is the **SQL transaction**
   that guarantees it, not the cluster topology.

---

## 5. Phases

Each phase has a deliverable, acceptance criteria and an
explicit dependency on the previous one. The SQL schema (section 6)
is **frozen on the orchestrator side in phase 0** for the
orchestration tables, and **frozen on the inference-translator side in phase 0**
for the SSH key registry; this repository implements them as they are
and does not modify them without a joint review.

### Phase 0 — Specification and contracts (before any code)

- Takeover of the `orchestrator → database` contract frozen by
  `orchestrator-translator` (section 3.3); at the same time, freezing of the
  exchange format: simple JSON lines, one instruction per
  line, one response per line.
- Takeover of the `inference → database` contract (SSH key
  registry of the remote mode) proposed by `inference-translator`
  (its phase 0): tables `users`, `access_keys`,
  `auth_failures` (section 6), public key registration, `authorized_keys`
  synchronization, revocation and SSH failure logging operations.
- Freezing of the `/db` tree: `status`, `schema`,
  `training_data`, `runs`, `run_instances`, `incidents`,
  `users`, `access_keys`, `auth_failures`, then
  navigation by id.
- Reference implementation of the SQL schema of section 6 (file
  `schema.sql`, source of truth shared with the orchestrator and
  the interface).
- Mount argument convention: libpq `conninfo`, migration
  options (`create`, `verify`, `readonly`).
- **Deliverable**: `SPEC.md` + compilable code skeleton.
- **Acceptance**: cross review of the contract with
  `orchestrator-translator` — in particular that the minimal scope
  required by its phase 1 (schema creation + writing of `runs` and
  `run_instances`) is covered without reservation — and cross review of the
  SSH key registry with `inference-translator` — the scope
  required by its phase 5 (registration, `authorized_keys`
  synchronization, revocation, failure log) is covered
  without reservation.

### Phase 1 — MVP: schema + writes

- libpq connection at mount, idempotent schema creation
  (`CREATE TABLE IF NOT EXISTS`), readable `/db/status`.
- Writing of `runs`, `run_instances` and `training_data` via
  prepared statements, with the assigned id returned.
- Reporting of the `checksum` duplicate as a `duplicate` status.
- **Deliverable**: `data-base-translator` compilable under Hurd, mounted
  on `/db`, able to record a complete run of the
  orchestrator.
- **Acceptance**: phase 1 of `orchestrator-translator`
  (a run with 2 and 8 `neuron-translator` instances) persists
  its `runs`/`run_instances` through this translator, and the rows are
  visible on the SQL side; `make check` green.

### Phase 2 — Incidents and reads

- Writing of `incidents` (crash, timeout, restart) — the supervisor
  of the orchestrator's phase 2 persists each incident as soon as it is
  detected.
- Read queries: `select` with simple filters and sorting
  (`where`, `order`), JSON line stream in `read`.
- `/db/runs/<id>` and `/db/runs/<id>/instances` directly
  navigable.
- **Deliverable**: complete `read` contract of the phase 0 freeze.
- **Acceptance**: the history of a run that survived the
  loss of an instance (orchestrator phase 2) is read back in full
  from `/db`: the run, its instances, the incident.

### Phase 3 — Served network acquisition: `training_data`

- Support for large contents: paginated write and read of the
  `content` field, POSIX read cursor, verified fingerprint.
- Archiving of the contents fetched via `httpfs-translator`
  (including 404s, with `http_status`) before their use.
- Queries by date range, by HTTP status, by absence in the database
  (is the `checksum` known?) to allow deduplication on the
  orchestrator side **before** downloading.
- **Cluster mode from this phase on**: concurrent writes and reads
  from several nodes of a cluster — lock on the
  shared libpq connection, connection pool if measurements
  require it, one coherent view per reader. Early creation
  of the `users` and `access_keys` tables (section 6) from this
  phase on, for the authentication of cluster nodes and users;
  their full exploitation (`authorized_keys`
  synchronization, `auth_failures` log) stays in phase 5.
- **Deliverable**: a complete orchestrator phase 3 task
  ("prompt → URL → content → N networks → result") archived and
  read back only via `/db`.
- **Acceptance**: the two traces of an orchestrator demonstration
  (real URL + 404 URL) are present in `training_data`,
  read back from `/db` without network access. The demonstration runs
  on a cluster of **two nodes** writing simultaneously to
  `/db`, with no partially visible state.

### Phase 4 — Replayability: exports and history

- Export of an archived training set as a stream of
  replayable input vectors (`replay` of the orchestrator's phase 4,
  network off).
- History and statistics: performance per topology computed
  **in SQL** from `run_instances` (the translator aggregates
  rows, it does not evaluate), served as JSON lines.
- Pagination and bounded memory limits on all reads.
- **Deliverable**: export and history commands of the contract.
- **Acceptance**: replay an orchestrator phase 3 task
  from the data read via `/db` only.

### Phase 5 — SSH key registry (remote mode of inference-translator)

- Writing of `users` and `access_keys`: registration of a
  **public** named SSH key, SHA-256 fingerprint computed by the
  translator, uniqueness on `fingerprint`.
- Read of the active registry by the `inference` server to
  **generate `authorized_keys`** — the registry is the only source
  of truth for remote access.
- Revocation by simply writing a date (`revoked_at`) then
  regenerating `authorized_keys`: revoking a user touches
  neither their other keys nor the other users; the audit
  stays complete.
- SSH authentication failure log: each refused connection
  becomes an `auth_failures` row (submitted fingerprint,
  origin, timestamp).
- Navigation: `/db/users`, `/db/access_keys` directly
  readable.
- **Deliverable**: complete key registry, served only via
  `/db`.
- **Acceptance**: an SSH session authenticated by a key from the
  registry reaches the `inference` server (phase 5
  of `inference-translator`); a revoked or unknown key is
  refused, each refusal is logged, and no private key
  appears in the database.

### Phase 6 — Hardening, tests, CI

- Automatic reconnection to the PostgreSQL server, documented
  read-only behavior, bounded queries (limits imposed on the
  filters), transport failure logging.
- Deterministic test suite: embedded schema on a disposable
  PostgreSQL instance (container or VM), tests for duplicates,
  pagination, reconnection, SSH key registration/revocation,
  load tests (tens of thousands of rows).
- CI under QEMU GNU/Hurd, driven by the sandbox
  [gnu-ai/mistral-vm-debian-hurd](https://github.com/gnu-ai/mistral-vm-debian-hurd).
- User and architecture documentation (`docs/architecture.md`).
- **Deliverable**: version 1.0.

### Phase 7 — `training_data` as the LLM's memory

- `training_data` served in paginated, bounded reads for grounding:
  keyword search of the excerpts cited in `params.context`
  (inference phase 9) and served to `/reply` (phase 10).
- Feedback table: the client's `/good` / `/bad` write the pair
  {prompt, response, rating}; `/entrainement --from-feedback` re-ingests
  it and versions the `.nn` model — the loop `/db` → `.nn` → `/llm1…N` →
  `/reply` closes.
- **Deliverable**: paginated reads of `training_data` + feedback table +
  procedures.
- **Acceptance**: every cited response is readable in pure
  POSIX (`cat /db/training_data/<id>`, verifiable SHA-256 checksum);
  `make check` green.
- **Depends on**: phases 1–3 + inference phases 9–10.

---

## 6. PostgreSQL schema (frozen on the orchestrator and inference sides, implemented here)

This schema is the source of truth shared with
`orchestrator-translator` (its section 6) for the
orchestration tables, and with `inference-translator` (its section 3.5)
for the SSH key registry. Any evolution is decided in a
joint review, never unilaterally.

```sql
-- Training data fetched from the network
CREATE TABLE IF NOT EXISTS training_data (
    id          BIGSERIAL PRIMARY KEY,
    source_url  TEXT NOT NULL,
    fetched_at  TIMESTAMPTZ NOT NULL DEFAULT now(),
    http_status INT,
    content     TEXT NOT NULL,
    checksum    CHAR(64) NOT NULL UNIQUE      -- SHA-256, anti-doublon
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

-- History of failures (supervisor)
CREATE TABLE IF NOT EXISTS incidents (
    id          BIGSERIAL PRIMARY KEY,
    run_id      BIGINT REFERENCES runs(id),
    instance_id BIGINT REFERENCES run_instances(id),
    kind        TEXT NOT NULL,                -- crash | timeout | restart
    detected_at TIMESTAMPTZ NOT NULL DEFAULT now()
);

-- Users allowed in the remote mode (inference-translator)
CREATE TABLE IF NOT EXISTS users (
    id          BIGSERIAL PRIMARY KEY,
    name        TEXT NOT NULL UNIQUE,
    created_at  TIMESTAMPTZ NOT NULL DEFAULT now()
);

-- Named public SSH keys (inference-translator): a public key
-- is not a secret, it lives in clear text; the
-- SHA-256 fingerprint carries uniqueness
CREATE TABLE IF NOT EXISTS access_keys (
    id          BIGSERIAL PRIMARY KEY,
    user_id     BIGINT NOT NULL REFERENCES users(id),
    key_pub     TEXT NOT NULL,                -- SSH public key
    fingerprint CHAR(64) NOT NULL UNIQUE,     -- SHA-256 of the key
    label       TEXT,                         -- e.g. "Claire's laptop"
    issued_at   TIMESTAMPTZ NOT NULL DEFAULT now(),
    revoked_at  TIMESTAMPTZ                   -- NULL = active key
);

-- Log of refused SSH authentication attempts (inference)
CREATE TABLE IF NOT EXISTS auth_failures (
    id          BIGSERIAL PRIMARY KEY,
    fingerprint CHAR(64),                      -- NULL if invalid key
    origin      TEXT,                         -- origin address
    refused_at  TIMESTAMPTZ NOT NULL DEFAULT now()
);
```

---

## 7. Technical constraints and conventions

- **Language of code and comments**: English, Claude
  Delannoy style (abundant comments), in coherence with
  `neuron-translator` and `orchestrator-translator`.
- **C23 / POSIX.1-2008**, Hurd libraries (`trivfs` for the MVP,
  `netfs` as soon as navigation by id grows).
- **`libpq` only**, prepared statements, no SQL built
  by concatenation: the contract's JSON lines are mapped
  onto parameters, never interpolated.
- **Zero allocation on the hot paths**: prepared statements
  at mount, pre-allocated contiguous areas, paginated reads.
- **Multi-threaded and multi-user**: the translator must serve
  several callers and several users **simultaneously** —
  concurrent queries properly serialized (lock on the
  shared libpq connection), paginated read cursor specific to
  each reader, no unprotected global state; it is this
  requirement that decides, backed by measurements, the move from a
  single connection to a connection pool.
- **SQL constraints ≠ POSIX errors**: duplicate, missing row,
  missing field are readable statuses (`duplicate`, `empty`,
  `invalid`), only transport failures surface as `EIO`.
- **Private keys never seen**: the registry stores only
  public SSH keys (in clear text — they are public by nature) and their
  SHA-256 fingerprints; a private key never crosses `/db`.
- Each translator stays replaceable: the orchestrator knows
  only `/db` and the exchange contract, never this binary.

### Unit test strategy

- **Minimal home-made harness**: `CHECK` macros and counters in
  C23/POSIX, zero external framework — same convention as
  `tests/test_neuron.c` (`neuron-translator`) and the
  `httpfs-translator` suite; `make check` is the standard target, required
  by the acceptance criteria.
- **Disposable instance**: the suite creates and destroys its own
  test database (idempotent schema, section 6) — no test writes into a
  real database; here no memory backend: it is PostgreSQL or
  nothing, from phase 1 on.
- **Constraints as statuses**: `checksum` duplicate, missing
  row, missing field are tested as readable responses
  (`duplicate`, `empty`, `invalid`), never as errors.
- **Transaction on every write**: in the manner of the
  `neuron-translator` persistence tests (truncated file, corrupted
  magic, trailing bytes), a failure mid-processing must
  never leave a partially visible state on the `/db` side.
- **Bounded pagination**: paginated reads verified on generated
  large contents, memory measured.

---

## 8. Synthetic milestones

| Phase | Content | Depends on | Expected by (stack) |
|---|---|---|---|
| 0 | Specification, contracts, `schema.sql` | — | orchestrator phase 0, inference phase 0 |
| 1 | MVP: schema + writes `runs`/`run_instances`/`training_data` | 0 | orchestrator phase 1 |
| 2 | `incidents` + read queries | 1 | orchestrator phase 2 |
| 3 | Large contents, deduplication before download | 1 | orchestrator phase 3 |
| 4 | Replayability, exports, SQL history | 2, 3 | orchestrator phase 4 |
| 5 | SSH key registry: `users`, `access_keys`, `auth_failures` | 1 | inference phase 5 |
| 6 | Hardening, Hurd CI, v1.0 | 1–5 | orchestrator phase 6, inference phase 7 |
| 7 | `training_data` served for grounding + `/good`/`/bad` feedback | 3 + inference 9–10 | LLM stack |

Milestones 1→2 and 1→3 can advance in parallel, like the
orchestrator's workstreams. The database is not a
construction site in itself: it is a permanent property of the stack — this
repository only faithfully implements the contracts and the schema
frozen together, then serves them fast, without leaks, and without ever
deciding in place of the caller. The SSH key registry follows the
same rule: the translator serves the registry, sshd authenticates, the
`inference` server decides.

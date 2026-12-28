<!--
SPDX-License-Identifier: GPL-3.0-or-later
Copyright (C) 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>

Kanban of the Data Base Translator, derived from PLAN.md: one card per
task. Moving a card = moving it between the sections
below. The detail of the deliverables and acceptance criteria
remains in PLAN.md.
-->

# Data Base Translator — Kanban

Derived from [`PLAN.md`](PLAN.md). Each card is prefixed by its
phase; the acceptance criteria of each phase are in the plan.

## To do

### Phase 2 — Incidents and reads
- [ ] Write the incidents (`crash`, `timeout`, `restart`), persisted as soon as they are detected
- [ ] Read queries: `select` with simple filters and sorting (`where`, `order`), JSON row stream
- [ ] Direct navigation `/db/runs/<id>` and `/db/runs/<id>/instances`

### Phase 3 — Served network acquisition: `training_data`
- [ ] Support for large contents: paginated write and read of the `content` field, POSIX cursor, verified fingerprint
- [ ] Archive the contents fetched via httpfs-translator (including 404s, with `http_status`)
- [ ] Queries by date range, HTTP status, absence in the database (`checksum`) for deduplication before download
- [ ] Cluster mode: concurrent multi-node writes and reads (libpq lock, `users`/`access_keys` tables anticipated)

### Phase 4 — Replayability: exports and history
- [ ] Export of an archived training set as a stream of replayable input vectors
- [ ] History and statistics: performance per topology computed in SQL, served as JSON lines
- [ ] Pagination and bounded memory limits on all reads

### Phase 5 — SSH key registry (remote mode of inference-translator)
- [ ] Writing of `users` and `access_keys`: named public key, SHA-256 fingerprint, uniqueness on `fingerprint`
- [ ] Generation of `authorized_keys` from the active registry (the only source of truth for remote access)
- [ ] Revocation by writing a date (`revoked_at`) then re-generation of `authorized_keys`
- [ ] Log of SSH authentication failures (`auth_failures`: fingerprint, origin, timestamp)
- [ ] Directly readable navigation `/db/users` and `/db/access_keys`

### Phase 6 — Hardening, tests, CI
- [ ] Automatic PostgreSQL reconnection, documented read-only mode, bounded queries, transport failure log
- [ ] Deterministic test suite on a disposable PostgreSQL instance (duplicates, pagination, reconnection, SSH keys, load)
- [ ] User and architecture documentation (`docs/architecture.md`)

## In progress

_(nothing)_

## Done

### Phase 6 — Hardening, tests, CI (started)
- [x] CI under QEMU GNU/Hurd, driven by [gnu-ai/mistral-vm-debian-hurd](https://github.com/gnu-ai/mistral-vm-debian-hurd) (`.github/workflows/hurd.yml`)

### Phase 1 — MVP: schema + writes
- [x] libpq connection at mount, idempotent schema creation (`CREATE TABLE IF NOT EXISTS`), readable `/db/status`
- [x] Writing of `runs`, `run_instances` and `training_data` via prepared statements, with the assigned id returned
- [x] Reporting of the `checksum` duplicate as a `duplicate` status

### Phase 0 — Specification and contracts
- [x] Takeover of the `orchestrator → database` contract and freezing of the exchange format (JSON lines, one instruction and one response per line)
- [x] Takeover of the `inference → database` contract (SSH key registry: `users`, `access_keys`, `auth_failures`)
- [x] Freezing of the `/db` tree (status, schema, tables, navigation by id)
- [x] Reference implementation of the SQL schema (`schema.sql`, shared source of truth)
- [x] Mount argument convention (`conninfo` libpq, `create`/`verify`/`readonly` options)
- [x] Deliverable: `SPEC.md` + compilable skeleton

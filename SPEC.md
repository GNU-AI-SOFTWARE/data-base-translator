<!--
SPDX-License-Identifier: GPL-3.0-or-later
SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>

This file is part of the Data Base Translator and is free software:
you can redistribute it and/or modify it under the terms of the GNU
General Public License as published by the Free Software Foundation,
either version 3 of the License, or (at your option) any later version.
-->

# data-base-translator — SPEC (contract as implemented, phase 1)

This document restates, as implemented, the contract frozen by the
`PLAN.md` (sections 3.3, 5 phases 0–1 and 6). It is the cross-reference
for `orchestrator-translator` (orchestration tables) and
`inference-translator` (SSH key registry, phase 5).

## 1. Mount

```
settrans -a /db db-translator --conninfo "dbname=gnuai"
```

- `--conninfo STRING`: the libpq `conninfo` string (dbname, host,
  port, user, password, connect_timeout…); it is the only connection
  argument, the caller never opens a socket.
- At startup: libpq connection, **idempotent** creation of the schema
  (`CREATE TABLE IF NOT EXISTS`, text of `schema.sql`), a
  single connection with a fixed set of prepared statements (one per
  table and per contract operation).
- A connection failure is not fatal: the translator stays mounted
  and readable; each write retries the connection, only the
  transport layer can fail (`EIO`).

## 2. The `/db` node in phase 1 (trivfs)

The MVP is a `trivfs` translator: a single node, mounted on `/db`,
which speaks the "one JSON line in, one JSON line out" protocol. The
complete frozen tree (`/db/status`, `/db/schema`, `/db/runs/<id>`, …)
is served by the same contract as soon as navigation by id requires
`netfs` (phase 2+); in phase 1, each role of the tree is obtained
through the protocol:

| Role | In phase 1 (trivfs, one node) | In netfs (phase 2+) |
|---|---|---|
| State and diagnostics | `read` of `/db` at mount, or `write` of `{"status": true}` then `read` | `cat /db/status` |
| Insert | `write` of `{"table": …, "row": …}` then `read` of the response | `write` on `/db/<table>` |
| Query (phase 2) | `write` of `{"select": …}` then `read` | `cat /db/<table>/<id>` |

A reader never sees another reader's response: each open
file carries its own read cursor; the response to the
last completed instruction is the data served.

## 3. Writes (frozen)

One instruction = **one complete JSON line** (terminated by `\n`),
one object per line:

```json
{"table": "runs", "row": {"descriptor": {"instances": 3}, "aggregate_strategy": "majority"}}
{"table": "run_instances", "row": {"run_id": 42, "topology": "10,20,5", "input": [0.5], "status": "ok"}}
{"table": "training_data", "row": {"source_url": "https://…", "http_status": 200, "content": "…", "checksum": "64 hex chars"}}
{"status": true}
```

Fields per table (types refer to JSON):

- **`runs`**: `descriptor` (object, required, served raw to `jsonb`),
  `aggregate_strategy` (string, required), `final_output`
  (object, optional).
- **`run_instances`**: `run_id` (integer, required), `topology`
  (string, required), `input` (object or array, required, raw),
  `status` (string, required); optional and nullable: `seed`
  (integer), `output` (object or array), `score` (number).
- **`training_data`**: `source_url` (string, required),
  `content` (string, required), `checksum` (string of 64
  lowercase hexadecimal characters, required); `http_status`
  (integer, optional, nullable).

Rules:

- An unknown field, an unexpected type or a missing `row` key
  make the line `invalid` (readable response, never a fatal
  POSIX error); `checksum` is verified (length, hexadecimal)
  by the translator before reaching the database.
- `null` and absence are equivalent for optional fields.
- Line not terminated by `\n` or too long: `invalid` response,
  buffer reset. The phase 1 limit is 256 KiB per
  instruction (paginated large contents arrive in phase 3).
- `"select"` is recognized but refused in phase 1 (`invalid`):
  reads arrive in phase 2.

## 4. Responses (frozen)

Always one JSON line, readable by `read`:

| Response | Meaning |
|---|---|
| `{"ok": true, "id": 42}` | Insert done, id assigned by the database. |
| `{"duplicate": 17}` | `UNIQUE` constraint on `checksum`: the existing id is returned, the caller decides the policy. |
| `{"invalid": "checksum"}` | Line rejected by the contract (also: `line`, `json`, `table`, `field`, `type`, `key`, `run_id`, `descriptor`). |
| `{"empty": true}` | Query with no result (phase 2). |
| `{"status": …}` | State: `{"connected": …, "server_version": …, "schema": …, "libpq": …, "writes": {…}}`. |

- The **expected** database constraints (duplicate, foreign key,
  malformed JSON) are readable statuses (`duplicate`,
  `invalid`), not POSIX errors.
- Only transport failures (server unreachable, lost connection)
  surface as `EIO` on `write`; the translator retries
  the connection on the next one and never dies.

## 5. Status

`read` at mount, or instruction `{"status": true}`:

```json
{"connected": true, "server_version": 170002, "schema": true, "libpq": true,
 "writes": {"runs": 0, "run_instances": 0, "training_data": 0, "duplicates": 0, "invalid": 0}}
```

The counters are those of the translator since its mount. `libpq`
is `false` when the binary was compiled without the driver
(verification build): every write then answers `EIO` (transport),
the status stays readable.

## 6. Verification mode (non-Hurd)

On a POSIX system without Hurd, the same binary reads lines on
standard input and prints the responses on standard output
(transport errors on `stderr`, exit status 1): the contract
is testable everywhere, exactly like the core of
`neuron-translator`. This is the mode used by the tests
`test_protocol.sh` and `test_pg.sh`.

## 7. Assumed limits in phase 1

- A single libpq connection (PLAN section 4); the connection
  pool will only arrive if several concurrent translators
  require it, measured before being built.
- The trivfs server handles RPCs in a single thread: no
  shared mutable state without a lock, one cursor per open file and
  per reader.
- `incidents`, `users`, `access_keys`, `auth_failures` are created
  at mount (whole frozen schema) but not yet writable:
  phases 2 and 5.

## 8. Phase 9.2 — Multi-tenant (isolation by UID)

The translator runs under the tenant's UID (Hurd contract: `settrans`
starts the translator with the caller's UID).  At startup, the
translator reads its UID via `getuid()` and registers it as tenant:

- **UID 0 (root)** = system tenant: sees everything, no quotas.
- **UID > 0** = tenant: strict isolation via Row Level Security.

### Added schema (phase 9.2)

- `tenants(id, uid UNIQUE, name, created_at, active)` — tenant registry.
- `tenant_quotas(tenant_id, max_models, max_runs, max_training_mb, max_storage_mb)` — per-tenant quotas (NULL = unlimited).
- `tenant_id` columns added to the tables: `runs`, `run_instances`,
  `training_data`, `models`, `feedback`, `curated_datasets`, `eval_runs`.

### Row Level Security (RLS)

- RLS is **FORCE**d on all scoped tables: even the owner
  is subject to the policies.
- Policy `tenant_isolation`: `USING (tenant_id IS NULL OR tenant_id = dbt_current_tenant_id())`
- Policy `tenant_write`: `WITH CHECK (tenant_id = dbt_current_tenant_id() OR (dbt_current_tenant_id() IS NULL AND tenant_id IS NULL))`
- `dbt_current_tenant_id()` reads `current_setting('app.tenant_id')`, set
  by the translator at connection time (`SET app.tenant_id = '<id>'`).

### Quotas

Before each insert into `runs`, `models` or `training_data`, the
translator checks the tenant's quota (`dbt_check_quota`).  If the quota
is exceeded, the insert is refused with `{"invalid": "quota"}`.

### Acceptance test

`tests/test_tenant_isolation.sh` checks:
1. One tenant (UID 1001) does not see another tenant's rows (UID 1002).
2. A tenant cannot write into another tenant's rows (RLS blocks).
3. Quotas block inserts beyond the limit.
4. The system tenant (root) sees everything.

## 9. Phase 9.3 — Encryption (at rest + in transit)

### At rest (PostgreSQL)

- `pgcrypto` extension for AES-256 encryption of sensitive columns.
- Functions `dbt_encrypt(TEXT) → BYTEA` and `dbt_decrypt(BYTEA) → TEXT`.
- Encryption key in `app.encryption_key` (session setting, never
  stored in the database).  For production: external KMS or PostgreSQL TDE.
- Encrypted columns: `training_data.encrypted_content`,
  `models.encrypted_payload` (+ `is_encrypted` flags).
- Transparent decryption views: `training_data_decrypted`,
  `models_decrypted`.

### In transit (TLS)

- `gnuai-api --tls --cert server.crt --key server.key` serves HTTPS.
- TLS 1.2+ only (`SSL_CTX_set_min_proto_version`).
- Self-signed certificates for dev/test: `scripts/generate-certs.sh`.
- Production: certificates from a real CA (Let's Encrypt, internal PKI).

### Acceptance test

`tests/test_encryption.sh` checks:
1. pgcrypto available, encrypt/decrypt round-trip OK.
2. Encrypted data is NOT readable in clear text in the raw column.
3. The view decrypts correctly.
4. gnuai-api --tls answers over HTTPS, refuses plain HTTP.

- [x] Phase 5.2: idempotent ingestion of `feedback` (2026-12-02):
      lookup `(prompt, response)` before INSERT (new prepared
      statement `dbt_sel_feedback`), frozen schema unchanged; second pass →
      `{"duplicate": id}` with the existing id + `duplicates` counter.
      Test: `test_pg.sh` section 5 (duplicates = 0 on the second pass).
# ToDo

- [x] Select `"order": "id DESC"` (2026-12-02): optional key,
  only accepted value (anything else → `invalid` on `order`), never
  injected into the SQL.  Used by the orchestrator's crash
  recovery (most recent runs first).  Test:
  `test_contract.c` (accept / reject / injection rejected).
SPDX-License-Identifier: GPL-3.0-or-later
Copyright (C) 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>

Consolidated roadmap of the GNU AI stack, derived from the PLAN.md
of each repository. The order in which the translators are written is
dictated by the cross-dependencies (section « Jalons » of each PLAN.md).
-->

# GNU AI — Consolidated ToDo (full stack)

## 1. State of the repositories (October 2026)

| Repository | State | Current phase |
|---|---|---|
| `neuron-translator` | Done (v1.0, src + tests) | — |
| `mistral-vm-debian-hurd` | Done (QEMU CI sandbox) | — |
| `httpfs-translator` | In progress: phases 2–3 done (transport + htmlfs/jsonfs/csvfs) | 1 (CI) + end of 3 (cluster) + 4 |
| `data-base-translator` | No code (PLAN.md only) | **0 to code first** |
| `orchestrator-translator` | No code (PLAN.md only) | **0, right after data-base** |
| `inference-translator` | No code (PLAN.md only) | 0–1, parallel track |

## 2. Priority order — translators to code first

Justification from the dependencies of the PLAN.md files:

1. **`data-base-translator` phases 0–1** — the orchestrator integrates PostgreSQL
   *from its phase 1* and writes directly against the frozen contract: nothing can
   move without the minimal scope (schema creation + writing of `runs`
   and `run_instances`).
2. **`orchestrator-translator` phases 0–1** — heart of the stack; its phase 0
   (contracts + SQL schema) is co-frozen with data-base phase 0 (cross review).
3. **`inference-translator` phases 0–1** — direct prerequisite of the
   orchestrator's phase 3 (network acquisition); can advance in parallel with the
   orchestrator's phase 1.
4. **`httpfs-translator`** (end of phase 1 CI + cluster item of phase 3) —
   the essential part is already served; finishing touches to interleave.
5. The rest follows the order of the phases below.

## 3. P0 — Critical (blocks the whole stack)

### data-base-translator
- [ ] Phase 0: takeover of the `orchestrator → database` contract + SSH
      key registry (`inference → database`); freezing of the `/db` tree;
      `schema.sql` (source of truth, section 6 of the PLAN); mount
      conventions (`conninfo`, options `create`/`verify`/`readonly`).
- [ ] Phase 0: deliverable `SPEC.md` + compilable skeleton; **cross review**
      with orchestrator-translator and inference-translator.

### orchestrator-translator
- [ ] Phase 0: freezing of the contracts (section 3.3), JSON task descriptor
      format, `storage_write`/`storage_read` layer (data-base-translator
      backend by default, memory for tests only),
      mount points `/llm<N>`, `/web`, `/inference`, `/db`,
      `/orchestrate`, JSON trio `request`/`status`/`result`.
- [ ] Phase 0: deliverable `SPEC.md` + compilable skeleton.

## 4. P1 — Stack MVP (data-base + orchestrator, synchronized)

### data-base-translator
- [ ] Phase 1: libpq connection at mount, idempotent schema creation,
      readable `/db/status`.
- [ ] Phase 1: prepared writes of `runs`, `run_instances`,
      `training_data` with id returned; `checksum` duplicate rendered
      as a `duplicate` status.
- [ ] Phase 1: compilable under Hurd, `make check` green.
- [ ] Acceptance: the orchestrator's phase 1 persists its
      `runs`/`run_instances` via `/db`, rows visible on the SQL side.

### orchestrator-translator
- [ ] Phase 1: scheduler (N `neuron-translator` instances on `/llm1…N`,
      different topologies), input distribution, output collection.
- [ ] Phase 1: aggregator (majority vote + uniform average);
      minimal `/orchestrate` translator: `run`, `status`, `result` (JSON
      trio types 2–3).
- [ ] Phase 1: persistence from the first execution via `/db`.
- [ ] Acceptance: full execution under Debian GNU/Hurd (QEMU), 2 then 8
      instances, `make check` green, trace in `runs`/`run_instances`.

### httpfs-translator (to interleave, no dependency)
- [ ] Phase 1: Debian GNU/Hurd GitHub Actions workflow under QEMU
      (via mistral-vm-debian-hurd).
- [ ] Phase 1: embedded C test suite `libmicrohttpd` v1 (Range, truncated
      responses, error codes, post-read SHA256) if not fully covered
      by the existing tests.

## 5. P2 — Parallel workstreams (after the MVP)

Two tracks advance in parallel: **1→2** (supervisor) and **1→3**
(network acquisition).

### Track A: supervisor (orchestrator 2 + data-base 2)
- [ ] inference-translator phase 0: freezing of the JSON trio, `/inference`
      tree, remote mode (SSH, frames, keys), editor protocol;
      `SPEC.md` + compilable skeleton.
- [ ] inference-translator phase 1: `/inference` translator mounted, `write`
      of the prompt, URL extraction, `read` of `request`/`urls`/`task`/
      `status`, heuristic task detection; `make check` green.
- [ ] orchestrator-translator phase 2: supervisor (timeout, restart,
      failure log), parallelism, queue, resource limits;
      each incident persisted in `incidents`.
- [ ] data-base-translator phase 2: writing of `incidents`, read
      queries (`where`, `order`), navigation `/db/runs/<id>` and
      `/db/runs/<id>/instances`.
- [ ] Track A acceptance: a task survives the loss of an instance; the
      run, its instances and the incident are read back in full from `/db`.

### Track B: network acquisition (orchestrator 3 + data-base 3)
- [ ] orchestrator-translator phase 3: read of `/inference/request`,
      dynamic mounting of `httpfs`, documented non-200 policy,
      content → vector transformation, archiving in `training_data`
      before use.
- [ ] data-base-translator phase 3: paginated contents, POSIX cursor,
      verified fingerprint, queries by date/status/absence in the
      database (deduplication before download).
- [ ] httpfs-translator end of phase 3: validation of the cluster
      multi-node operation (one seek/Range cursor per open file and
      per reader, stacking without a single-node topology).
- [ ] Track B acceptance: complete task « prompt → URL → content → N networks
      → result »; demonstration with a real URL and a 404, both
      traces in `training_data`, read back without a network.

## 6. P3 — Replayability and interface (after tracks A and B)

- [ ] data-base-translator phase 4: export of replayable streams, per-topology
      statistics in SQL, bounded pagination.
- [ ] orchestrator-translator phase 4: `replay` and `history` commands,
      replay from the archived data (network off), history of the
      `run_instances`.
- [ ] inference-translator phase 2: `inference` client (banner, multi-line
      termios input, `$VISUAL`/`$EDITOR` → nano → vi, commands
      `/editor`, `/task`, `/submit`, `/status`, `/quit`, narration).
- [ ] inference-translator phase 3: 256-color ANSI, highlighting
      (URLs, JSON), animations (spinner, typewriter), streaming of
      `status`/`result`; `NO_COLOR` and non-TTY outputs respected.
- [ ] inference-translator phase 4: end to end with the orchestrator
      (depends on phases 1–3 of both sides).
- [ ] Acceptance: replay an orchestrator phase 3 task from `/db`
      only; same prompt via the UI and via plain `tee`/`cat`.

## 7. P4 — Remote mode and improvement loop

- [ ] data-base-translator phase 5: SSH key registry (`users`,
      `access_keys`, `auth_failures`), SHA-256 fingerprint, revocation by
      date, navigation `/db/users`, `/db/access_keys`.
- [ ] inference-translator phase 5: `inference-server` per SSH session,
      `hello`/`request`/`status`/`result`/`error` frames, generation
      of `authorized_keys` from the registry, `inference --remote`.
- [ ] Acceptance: same result locally and remotely (only `--remote`
      changes); revoked key blocked without affecting the others; refusals
      logged; no private key in the database.
- [ ] orchestrator-translator phase 5: per-instance scores, learned
      weighted aggregation, automatic topology selection; possible
      additions to neuron-translator (`stats`, seed).
- [ ] inference-translator phase 6: session history, `history`/`replay`
      commands on the client side, consistent with `/orchestrate`.

## 8. P5 — Hardening and v1.0 (all repositories)

- [ ] httpfs-translator phase 4: test migration to `libmicrohttpd` v2,
      multi-task/multi-user (one cursor per reader, locks, no serialized
      global state), Mach IPC optimization (zero copy).
- [ ] data-base-translator phase 6: automatic reconnection, documented
      read-only mode, bounded queries, disposable PostgreSQL tests + load,
      Hurd CI, docs; **v1.0**.
- [ ] orchestrator-translator phase 6: load tests (100+ instances),
      Hurd CI, docs; **v1.0**.
- [ ] inference-translator phase 7: pseudo-terminal tests, local loopback
      test sshd, Hurd CI, docs (`interface.md`, `remote.md`,
      `architecture.md`); **v1.0**.

## 9. Cross-cutting rules (reminders from the PLAN.md files)

- C23 / POSIX.1-2008, `trivfs` for the MVPs then `netfs`.
- Home-made harness (`CHECK`, `make check`), zero external framework.
- Zero allocation on the hot paths.
- SQL/HTTP errors ≠ POSIX errors: readable statuses (`duplicate`,
  `empty`, `invalid`, non-200 codes).
- Contracts frozen in phase 0, cross-reviewed between repositories; a
  translator never knows the binaries of its neighbors, only the mount
  points.
- CI under QEMU GNU/Hurd driven by `mistral-vm-debian-hurd`.

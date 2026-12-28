/* SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */

/*
 * storage.h — Persistence backend interface of /db (PLAN.md 3.3).
 *
 * The callers of this layer (the ops engine, the trivfs hooks, the
 * verification REPL) never see libpq: they see statuses.  The
 * expected constraints of the database are data (DBT_ST_DUPLICATE,
 * DBT_ST_INVALID), only the transport layer fails
 * (DBT_ST_TRANSPORT, surfaced as EIO by the callers).
 *
 * One connection, one fixed set of prepared statements per table
 * and per operation, prepared once after each (re)connection — the
 * single connection is the documented MVP choice of PLAN.md
 * section 4; a pool would only come measured.
 */

#ifndef DBT_STORAGE_H
#define DBT_STORAGE_H

#include <stdbool.h>

#include "contract.h"
#include "curate.h"

enum dbt_storage_status
  {
    DBT_ST_OK = 0,     /* row written, id attributed by the base */
    DBT_ST_DUPLICATE,  /* UNIQUE checksum: the EXISTING id is returned */
    DBT_ST_INVALID,    /* the base refused the row (expected constraint) */
    DBT_ST_EMPTY,      /* query without result (phase 2) */
    DBT_ST_TRANSPORT,  /* server unreachable or connection lost */
    DBT_ST_TOOLONG,    /* select result exceeds the response bound */
  };

struct dbt_counters
  {
    long runs;
    long run_instances;
    long training_data;
    long incidents;
    long ingest_jobs;
    long duplicates;
    long invalid;
  };

/* One shot initialization (at mount, or at REPL startup). */
void dbt_storage_init (const char *conninfo);
void dbt_storage_shutdown (void);

/* Writes.  On DBT_ST_OK and DBT_ST_DUPLICATE, *ID receives the
 * attributed (resp. existing) identifier. */
enum dbt_storage_status dbt_insert_runs (const struct dbt_row_runs *row,
                                         long long *id);
enum dbt_storage_status dbt_insert_run_instances (
                                const struct dbt_row_instances *row,
                                long long *id);
enum dbt_storage_status dbt_insert_incidents (
                               const struct dbt_row_incident *row,
                                         long long *id);
enum dbt_storage_status dbt_insert_aggregator_state (
                               const struct dbt_row_aggregator *row,
                                         long long *id);
enum dbt_storage_status dbt_insert_ingest_jobs (
                               const struct dbt_row_ingest *row,
                                         long long *id);
enum dbt_storage_status dbt_insert_feedback (
                               const struct dbt_row_feedback *row,
                                         long long *id);
enum dbt_storage_status dbt_insert_model (
                               const struct dbt_row_model *row,
                                         long long *id);
enum dbt_storage_status dbt_insert_training_data (
                                const struct dbt_row_training *row,
                                long long *id);
/* Phase 7.2: manifest of one curation pass (written by curate only). */
enum dbt_storage_status dbt_insert_curated (
                                const struct dbt_row_curated *row,
                                long long *id);
/* Phase 7.2: full scan of training_data in id order; the row pointers
 * are valid only during the callback. */
typedef void (*dbt_scan_cb) (const struct dbt_scan_row *row, void *ctx);
enum dbt_storage_status dbt_scan_training (dbt_scan_cb cb, void *ctx);

/* Read half (phase A3): one whitelisted table, one optional
 * single-column equality filter, one row cap.  The rows are rendered
 * as a JSON array BODY (no surrounding brackets) into OUT; *COUNT
 * receives the row count.  Returns DBT_ST_EMPTY when no row matches. */
enum dbt_storage_status dbt_select (enum dbt_table table,
                                    const char *where_col,
                                    const char *where_val,
                                    bool where_is_num,
                                    long limit, bool order_desc,
                                    char *out, size_t cap,
                                    long *count);

/* Status report of the /db/status kind. */
bool dbt_storage_connected (void);
int  dbt_storage_server_version (void);    /* 0: unknown */
bool dbt_storage_schema_ok (void);         /* schema applied at connect */
bool dbt_storage_have_libpq (void);        /* driver compiled in */
const char *dbt_storage_last_error (void); /* last transport diagnostic */

/* Counters since mount, and the "invalid" increment used by the
 * ops engine for contract violations. */
const struct dbt_counters *dbt_storage_counters (void);
void dbt_storage_note_invalid (void);

/* Used by the libpq backend to record a transport diagnostic. */
void dbt_storage_set_error (const char *msg);

/* The embedded copy of schema.sql — the DDL executed at connect,
 * idempotently.  The test suite checks that it matches the
 * schema.sql file byte for byte: the two can never drift apart. */
const char *dbt_schema_ddl (void);

/* Phase 9.2: multi-tenant support.  The tenant is set at init from
 * the mounting process's UID (Hurd contract).  UID 0 = system tenant
 * (no isolation, no quotas). */
void dbt_storage_set_tenant (long uid);
long dbt_storage_tenant_id (void);
/* Check the quota of the current tenant for a table before insert.
 * Returns DBT_ST_INVALID when the quota is exceeded. */
enum dbt_storage_status dbt_check_quota (const char *table_name);

#endif /* DBT_STORAGE_H */

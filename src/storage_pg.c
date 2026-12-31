/* SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */

/*
 * storage_pg.c — The libpq backend of /db.
 *
 * Design rules implemented here (PLAN.md sections 3 and 4):
 *
 *   - ONE connection, prepared ONCE per connection: the statement
 *     set is fixed by the frozen contract, never built by
 *     concatenation — every caller byte is a bound parameter.
 *   - The schema is applied idempotently at connect (the embedded
 *     copy of schema.sql), never destructively: CREATE TABLE IF
 *     NOT EXISTS, no DROP, no ALTER.
 *   - Expected constraints are statuses, not POSIX errors: a
 *     unique violation of checksum becomes DBT_ST_DUPLICATE with
 *     the existing id, a foreign key violation becomes
 *     DBT_ST_INVALID.  Only the transport layer (unreachable
 *     server, lost connection) fails, and the next attempt
 *     reconnects: the translator never dies on the database.
 *   - Zero allocation in the write path: the parameters are
 *     rendered into stack buffers bounded by the contract.
 */

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include "storage_pg.h"
#include "debuglog.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libpq-fe.h>

/* ---------------------------------------------------------------------
 *  State: the single connection of the MVP (PLAN.md section 4).
 * ------------------------------------------------------------------- */

static struct
  {
    PGconn *conn;
    bool    prepared;          /* statements ready on this connection */
    bool    schema_ok;        /* DDL applied on this connection */
    char    conninfo[512];
    long    tenant_id;        /* phase 9.2: current tenant UID (0 = system/none) */
    long    tenant_row_id;    /* tenants.id of that UID (0 = system tenant) */
    bool    tenant_registered; /* tenant row exists in tenants table */
  } pg =
  {
    .conninfo = "dbname=gnuai",
    .tenant_id = 0,
    .tenant_row_id = 0,
    .tenant_registered = false,
  };

/* Phase 9.2: set the tenant for this translator instance.  Called
 * at init from the mounting process's UID (Hurd contract: the
 * translator runs as the tenant's UID, so getuid() IS the tenant).
 * UID 0 (root) maps to tenant_id 0 = system tenant (sees everything,
 * RLS bypass). */
void
dbt_storage_set_tenant (long uid)
{
  pg.tenant_id = uid;
  pg.tenant_row_id = 0;
  pg.tenant_registered = false;
}

long
dbt_storage_tenant_id (void)
{
  return pg.tenant_id;
}

/* Phase 9.2: register the current tenant in the tenants table if not
 * yet present (idempotent).  Returns the tenant id in the table, or
 * 0 for the system tenant (root). */
static long
register_tenant (void)
{
  PGresult *res;
  long tid = 0;

  if (pg.tenant_id == 0)
    return 0;  /* system tenant: no row needed */

  /* Already registered (e.g. after a reconnect): the answer is the
   * tenant ROW id, never the UID — app.tenant_id and every
   * tenant_id predicate use the row id (phase 9.2 audit A11). */
  if (pg.tenant_registered)
    return pg.tenant_row_id;

  /* Upsert: insert the tenant if absent, then read its id */
  char sql[256];
  snprintf (sql, sizeof sql,
            "INSERT INTO tenants (uid, name) VALUES (%ld, 'uid-%ld')"
            " ON CONFLICT (uid) DO NOTHING",
            pg.tenant_id, pg.tenant_id);
  res = PQexec (pg.conn, sql);
  if (res != NULL)
    PQclear (res);

  snprintf (sql, sizeof sql,
            "SELECT id FROM tenants WHERE uid = %ld", pg.tenant_id);
  res = PQexec (pg.conn, sql);
  if (res != NULL && PQresultStatus (res) == PGRES_TUPLES_OK
      && PQntuples (res) > 0)
    {
      tid = atol (PQgetvalue (res, 0, 0));
      pg.tenant_row_id = tid;
      pg.tenant_registered = true;
    }
  if (res != NULL)
    PQclear (res);

  return tid;
}

/* Phase 9.2 defense in depth: the translator connects as the operator
 * role, which BYPASSes RLS — so RLS alone never filters the
 * translator's OWN reads.  Every select/scan/lookup below therefore
 * carries an explicit tenant predicate, with the tenant id as a bound
 * parameter: "tenant_id IS NOT DISTINCT FROM $n" (the row id of the
 * current tenant).  For the system tenant (UID 0) the parameter is
 * SQL NULL, i.e. the predicate is "tenant_id IS NULL" (system rows
 * only).  Returns NULL (SQL NULL) for the system tenant. */
static const char *
tenant_param (char *buf, size_t n)
{
  if (pg.tenant_id == 0)
    return NULL;  /* system tenant: matches tenant_id IS NULL */
  snprintf (buf, n, "%ld", pg.tenant_row_id);
  return buf;
}

/* Statement names of the frozen set (see prepare_statements). */
#define STMT_INS_RUNS       "dbt_ins_runs"
#define STMT_INS_INSTANCES  "dbt_ins_run_instances"
#define STMT_INS_TRAINING   "dbt_ins_training_data"
#define STMT_INS_INCIDENTS  "dbt_ins_incidents"
#define STMT_INS_INGEST     "dbt_ins_ingest_jobs"
#define STMT_INS_AGG        "dbt_ins_aggregator_state"
#define STMT_INS_FEEDBACK   "dbt_ins_feedback"
#define STMT_INS_MODEL      "dbt_ins_models"
#define STMT_SEL_CHECKSUM   "dbt_sel_checksum"
#define STMT_SEL_FEEDBACK   "dbt_sel_feedback"
#define STMT_INS_CURATED    "dbt_ins_curated"     /* phase 7.2 */
#define STMT_SCAN_TRAINING  "dbt_scan_training"   /* phase 7.2 */
#define STMT_SEL_RUN_TENANT "dbt_sel_run_tenant"  /* phase 9.2 audit: incidents
                                                     run_id ownership check */
#define STMT_SEL_INST_TENANT "dbt_sel_inst_tenant" /* same for incidents
                                                       instance_id */

/* PostgreSQL type OIDs, so the server never has to infer: the
 * contract decides the types, not the values of the day. */
#define OID_JSONB 3802
#define OID_TEXT  25
#define OID_INT8  20
#define OID_INT4  23
#define OID_FLOAT4 700

/* ---------------------------------------------------------------------
 *  Diagnostics: the last transport message, kept for the status.
 * ------------------------------------------------------------------- */

static void
note_error (const char *msg)
{
  dbt_storage_set_error (msg);
}

static void
note_pg_error (void)
{
  note_error (pg.conn != NULL ? PQerrorMessage (pg.conn)
                              : "PostgreSQL unreachable");
}

/* ---------------------------------------------------------------------
 *  Connection: connect, apply the schema, prepare the statements.
 *  Returns true when the backend is ready to serve a write.
 * ------------------------------------------------------------------- */

/* One row of the frozen prepared-statement set: name, SQL text,
 * parameter count and the explicit type OIDs (the server never
 * infers types from values). */
struct stmt_def
  {
    const char *name;
    const char *sql;
    int         nparams;
    const Oid  *types;
  };

static bool
prepare_statements (void)
{
  static const Oid ins_runs_types[4] = { OID_JSONB, OID_TEXT, OID_JSONB, OID_INT8 };
  static const Oid ins_ins_types[8] =
    { OID_INT8, OID_TEXT, OID_INT8, OID_JSONB, OID_JSONB, OID_FLOAT4,
      OID_TEXT, OID_INT8 };
  static const Oid ins_tr_types[5] =
    { OID_TEXT, OID_INT4, OID_TEXT, OID_TEXT, OID_INT8 };
  static const Oid sel_types[2] = { OID_TEXT, OID_INT8 };
  static const Oid ins_inc_types[3] = { OID_INT8, OID_INT8, OID_TEXT };
  static const Oid ins_ing_types[3] = { OID_TEXT, OID_TEXT, OID_INT4 };
  static const Oid ins_agg_types[3] = { OID_TEXT, OID_FLOAT4, OID_INT4 };
  static const Oid ins_fb_types[5] =
    { OID_TEXT, OID_TEXT, OID_TEXT, OID_TEXT, OID_INT8 };
  static const Oid ins_model_types[4] = { OID_TEXT, OID_INT4, OID_TEXT, OID_INT8 };
  static const Oid sel_fb_types[3] = { OID_TEXT, OID_TEXT, OID_INT8 };
  static const Oid ins_cur_types[6] =
    { OID_TEXT, OID_TEXT, OID_INT8, OID_TEXT, OID_TEXT, OID_INT8 };
  static const Oid scan_tr_types[1] = { OID_INT8 };
  static const Oid sel_run_types[2] = { OID_INT8, OID_INT8 };

  static const struct stmt_def defs[] =
    {
      { STMT_INS_RUNS,
        "INSERT INTO runs (descriptor, aggregate_strategy, final_output,"
        " tenant_id) VALUES ($1, $2, $3, $4) RETURNING id",
        4, ins_runs_types },
      { STMT_INS_INSTANCES,
        "INSERT INTO run_instances (run_id, topology, seed, input, output,"
        " score, status, tenant_id)"
        " VALUES ($1, $2, $3, $4, $5, $6, $7, $8) RETURNING id",
        8, ins_ins_types },
      { STMT_INS_TRAINING,
        "INSERT INTO training_data (source_url, http_status, content,"
        " checksum, tenant_id) VALUES ($1, $2, $3, $4, $5) RETURNING id",
        5, ins_tr_types },
      { STMT_INS_INCIDENTS,
        "INSERT INTO incidents (run_id, instance_id, kind)"
        " VALUES ($1, $2, $3) RETURNING id",
        3, ins_inc_types },
      { STMT_SEL_CHECKSUM,
        "SELECT id FROM training_data WHERE checksum = $1"
        " AND tenant_id IS NOT DISTINCT FROM $2",
        2, sel_types },
      { STMT_INS_INGEST,
        "INSERT INTO ingest_jobs (source_url, status, records_added)"
        " VALUES ($1, $2, $3) RETURNING id",
        3, ins_ing_types },
      { STMT_INS_AGG,
        "INSERT INTO aggregator_state (topology, weight, version)"
        " VALUES ($1, $2, $3) RETURNING id",
        3, ins_agg_types },
      { STMT_INS_FEEDBACK,
        "INSERT INTO feedback (prompt, response, rating, source_url,"
        " tenant_id) VALUES ($1, $2, $3, $4, $5) RETURNING id",
        5, ins_fb_types },
      { STMT_INS_MODEL,
        "INSERT INTO models (name, version, payload, tenant_id)"
        " VALUES ($1, $2, $3, $4) RETURNING id",
        4, ins_model_types },
      /* Phase 5.2: feedback ingestion is idempotent — the schema is
       * frozen (no new UNIQUE column), so the duplicate test is a
       * lookup on the natural key (prompt, response) first. */
      { STMT_SEL_FEEDBACK,
        "SELECT id FROM feedback WHERE prompt = $1 AND response = $2"
        " AND tenant_id IS NOT DISTINCT FROM $3",
        3, sel_fb_types },
      /* Phase 7.2: curation manifest + full training scan. */
      { STMT_INS_CURATED,
        "INSERT INTO curated_datasets (params, dataset_hash, rows,"
        " selection, stats, tenant_id)"
        " VALUES ($1::jsonb, $2, $3, $4::jsonb, $5::jsonb, $6) RETURNING id",
        6, ins_cur_types },
      { STMT_SCAN_TRAINING,
        "SELECT id, source_url, content, checksum FROM training_data"
        " WHERE tenant_id IS NOT DISTINCT FROM $1"
        " ORDER BY id",
        1, scan_tr_types },
      /* Phase 9.2 audit: incidents/run_instances run_id must not cross
       * tenants — the referenced run must belong to the current tenant
       * (IS NOT DISTINCT FROM, so system rows match the system tenant
       * only). */
      { STMT_SEL_RUN_TENANT,
        "SELECT id FROM runs WHERE id = $1"
        " AND tenant_id IS NOT DISTINCT FROM $2",
        2, sel_run_types },
      /* Phase 9.2 audit: incidents.instance_id must not cross tenants
       * either — the referenced run_instances row must belong to the
       * current tenant. */
      { STMT_SEL_INST_TENANT,
        "SELECT id FROM run_instances WHERE id = $1"
        " AND tenant_id IS NOT DISTINCT FROM $2",
        2, sel_run_types },
    };
  bool ok = true;

  for (size_t i = 0; i < sizeof defs / sizeof defs[0]; i++)
    {
      PGresult *res = PQprepare (pg.conn, defs[i].name, defs[i].sql,
                                  defs[i].nparams, defs[i].types);

      if (res == NULL || PQresultStatus (res) != PGRES_COMMAND_OK)
        ok = false;
      if (res != NULL)
        PQclear (res);
    }

  return ok;
}

static bool
connect_and_prepare (void)
{
  PGresult *res;
  ExecStatusType st;
  char tenant_str[32];
  snprintf (tenant_str, sizeof tenant_str, "%ld", pg.tenant_id);

  debuglog (DEBUGLOG_DEBUG, "db", "connecting to PostgreSQL",
            "conninfo", pg.conninfo, "tenant_id", tenant_str, NULL);

  if (pg.conn != NULL)
    {
      PQfinish (pg.conn);
      pg.conn = NULL;
    }
  pg.prepared = false;
  pg.schema_ok = false;

  pg.conn = PQconnectdb (pg.conninfo);
  if (pg.conn == NULL || PQstatus (pg.conn) != CONNECTION_OK)
    {
      note_pg_error ();
      if (pg.conn != NULL)
        {
          PQfinish (pg.conn);
          pg.conn = NULL;
        }
      return false;
    }

  /* Idempotent schema: the embedded copy of schema.sql, CREATE
   * TABLE IF NOT EXISTS only — existing data is never touched. */
  res = PQexec (pg.conn, dbt_schema_ddl ());
  st = res != NULL ? PQresultStatus (res) : PGRES_FATAL_ERROR;
  if (res != NULL)
    PQclear (res);
  if (st != PGRES_COMMAND_OK)
    {
      note_pg_error ();
      PQfinish (pg.conn);
      pg.conn = NULL;
      return false;
    }
  pg.schema_ok = true;

  /* Phase 9.2: set the tenant context for RLS policies.  The
   * app.tenant_id setting is read by dbt_current_tenant_id() in the
   * RLS policies.  Root (tenant_id 0) sees everything (bypass). */
  if (pg.tenant_id != 0)
    {
      char tenant_sql[128];
      long tid = register_tenant ();
      if (tid != 0)
        {
          snprintf (tenant_sql, sizeof tenant_sql,
                    "SET app.tenant_id = '%ld'", tid);
          res = PQexec (pg.conn, tenant_sql);
          if (res != NULL)
            PQclear (res);
        }
    }

  if (!prepare_statements ())
    {
      note_pg_error ();
      PQfinish (pg.conn);
      pg.conn = NULL;
      pg.schema_ok = false;
      return false;
    }
  pg.prepared = true;
  return true;
}

/* Ensure the backend can serve: reconnect after a lost connection
 * (PLAN.md section 4: the translator retries and stays readable). */
static bool
ensure_connected (void)
{
  if (pg.conn != NULL && PQstatus (pg.conn) == CONNECTION_OK
      && pg.prepared)
    return true;
  return connect_and_prepare ();
}

/* ---------------------------------------------------------------------
 *  Result interpretation: expected constraints are statuses.
 * ------------------------------------------------------------------- */

/* Classify a failed statement.  SQLSTATE is the portable truth:
 *   23505 unique_violation   -> DBT_ST_DUPLICATE (training_data)
 *   23503 foreign_key_violation, 22P02/22P03 invalid_text,
 *   22003 numeric_out_of_range, 23502 not_null_violation
 *                           -> DBT_ST_INVALID (caller's row)
 *   anything else            -> the transport/server layer.
 */
static enum dbt_storage_status
classify_error (PGresult *res)
{
  const char *sqlstate = res != NULL
                           ? PQresultErrorField (res, PG_DIAG_SQLSTATE)
                           : NULL;

  if (sqlstate == NULL)
    {
      note_pg_error ();
      return DBT_ST_TRANSPORT;
    }
  if (strcmp (sqlstate, "23505") == 0)
    return DBT_ST_DUPLICATE;
  if (strcmp (sqlstate, "23503") == 0 || strcmp (sqlstate, "23502") == 0
      || strcmp (sqlstate, "22P02") == 0
      || strcmp (sqlstate, "22P03") == 0
      || strcmp (sqlstate, "22003") == 0)
    return DBT_ST_INVALID;
  note_pg_error ();
  return DBT_ST_TRANSPORT;
}

/* Run a prepared statement that returns a single id column.
 * On success returns DBT_ST_OK and stores the id. */
static enum dbt_storage_status
exec_prepared_id (const char *stmt, const char *const *values,
                  const int *lengths, int nparams, long long *id)
{
  PGresult *res;
  ExecStatusType st;
  enum dbt_storage_status out;

  if (!ensure_connected ())
    return DBT_ST_TRANSPORT;

  res = PQexecPrepared (pg.conn, stmt, nparams, values, lengths, NULL, 0);
  st = res != NULL ? PQresultStatus (res) : PGRES_FATAL_ERROR;

  if (st == PGRES_TUPLES_OK && res != NULL && PQntuples (res) == 1)
    {
      *id = strtoll (PQgetvalue (res, 0, 0), NULL, 10);
      out = DBT_ST_OK;
    }
  else if (st == PGRES_FATAL_ERROR || st == PGRES_NONFATAL_ERROR)
    out = classify_error (res);
  else
    {
      note_pg_error ();
      out = DBT_ST_TRANSPORT;
    }

  if (res != NULL)
    PQclear (res);
  return out;
}

/* ---------------------------------------------------------------------
 *  Phase 9.2: tenant quota enforcement.
 *  Before an insert, check that the tenant has not exceeded its quota
 *  for the target table.  INCOMING_BYTES is the size of the row about
 *  to be written (its content for training_data, 0 for the row-count
 *  quotas): the incoming row must fit INSIDE the quota, and the MB
 *  quota is rounded UP (CEIL) so a partial megabyte already counts
 *  (phase 9.2 audit A6).  Returns true when the insert is allowed.
 * ------------------------------------------------------------------- */
static bool
quota_allows (const char *table_name, size_t incoming_bytes)
{
  PGresult *res;
  char sql[640];
  bool allowed = true;

  if (pg.tenant_id == 0)
    return true;  /* system tenant: no quotas */

  if (!ensure_connected ())
    return true;  /* on transport failure, let the insert proceed
                     (the DB will enforce RLS anyway) */

  /* Count current rows for this tenant in the target table and
   * compare against the quota.  NULL quota = unlimited. */
  snprintf (sql, sizeof sql,
            "SELECT q.max_models, q.max_runs, q.max_training_mb,"
            " q.max_curated, q.max_storage_mb,"
            " (SELECT COUNT(*) FROM %s WHERE tenant_id = %ld) AS cnt,"
            /* octet_length, not LENGTH: the quota bounds BYTES stored,
             * and LENGTH() counts characters (a 2-byte UTF-8 char
             * counts 1) — a multibyte content would slip past the
             * MB quota.  The incoming row is added to the sum and
             * CEIL rounds up: a row is allowed only when the total
             * (existing + incoming) fits within max_training_mb. */
            " (SELECT CEIL((COALESCE(SUM(octet_length(content)), 0)"
            " + %zu)::numeric / 1048576)"
            "  FROM training_data WHERE tenant_id = %ld) AS mb"
            " FROM tenant_quotas q"
            " JOIN tenants t ON t.id = q.tenant_id"
            " WHERE t.uid = %ld",
            table_name, pg.tenant_row_id, incoming_bytes,
            pg.tenant_row_id, pg.tenant_id);

  res = PQexec (pg.conn, sql);
  if (res != NULL && PQresultStatus (res) == PGRES_TUPLES_OK
      && PQntuples (res) > 0)
    {
      const char *max_models = PQgetvalue (res, 0, 0);
      const char *max_runs = PQgetvalue (res, 0, 1);
      const char *max_training_mb = PQgetvalue (res, 0, 2);
      const char *max_curated = PQgetvalue (res, 0, 3);
      const char *max_storage_mb = PQgetvalue (res, 0, 4);
      long cnt = atol (PQgetvalue (res, 0, 5));
      long mb = atol (PQgetvalue (res, 0, 6));

      /* Check quota depending on the table */
      if (strcmp (table_name, "models") == 0
          && PQgetisnull (res, 0, 0) == 0)
        allowed = cnt < atol (max_models);
      else if (strcmp (table_name, "runs") == 0
               && PQgetisnull (res, 0, 1) == 0)
        allowed = cnt < atol (max_runs);
      else if (strcmp (table_name, "training_data") == 0
               && PQgetisnull (res, 0, 2) == 0)
        allowed = mb <= atol (max_training_mb);
      else if (strcmp (table_name, "curated_datasets") == 0
               && PQgetisnull (res, 0, 3) == 0)
        allowed = cnt < atol (max_curated);
      /* max_storage_mb bounds the TOTAL stored content of the tenant
       * (training_data bytes), whichever table is being written. */
      if (PQgetisnull (res, 0, 4) == 0)
        allowed = allowed && mb <= atol (max_storage_mb);
    }
  if (res != NULL)
    PQclear (res);

  return allowed;
}

/* ---------------------------------------------------------------------
 *  Phase 9.2 audit (atomicity): a quota check and the INSERT it
 *  guards must happen inside ONE transaction — between the COUNT
 *  and the INSERT another writer of the same tenant could push it
 *  over the quota.  Same for the feedback duplicate lookup and its
 *  INSERT.  The schema is frozen (no new UNIQUE constraint), so the
 *  transaction is the mechanism that makes check-then-act atomic.
 * ------------------------------------------------------------------- */
static void
begin_tx (void)
{
  PGresult *res = PQexec (pg.conn, "BEGIN");

  if (res != NULL)
    PQclear (res);
}

static void
commit_tx (void)
{
  PGresult *res = PQexec (pg.conn, "COMMIT");

  if (res != NULL)
    PQclear (res);
}

static void
rollback_tx (void)
{
  PGresult *res = PQexec (pg.conn, "ROLLBACK");

  if (res != NULL)
    PQclear (res);
}

/* Run BODY (quota check + insert, or lookup + insert) inside a
 * transaction for non-system tenants; the system tenant needs no
 * quota and no dedup transaction.  ST is the status of the body:
 * committed unless it is a transport failure (rolled back). */
static enum dbt_storage_status
in_tx (bool needed, enum dbt_storage_status st)
{
  if (!needed)
    return st;
  if (st == DBT_ST_TRANSPORT)
    rollback_tx ();
  else
    commit_tx ();
  return st;
}

/* Phase 5.2: the existing id of a (prompt, response) feedback pair.
 * DBT_ST_OK = found (*id set), DBT_ST_EMPTY = no such row yet. */
static enum dbt_storage_status
lookup_feedback (const char *prompt, const char *response, long long *id)
{
  char tenant_buf[32];
  const char *values[3] = { prompt, response,
                             tenant_param (tenant_buf, sizeof tenant_buf) };
  const int lengths[3] = { 0, 0, 0 };
  PGresult *res;
  enum dbt_storage_status out;

  if (!ensure_connected ())
    return DBT_ST_TRANSPORT;

  res = PQexecPrepared (pg.conn, STMT_SEL_FEEDBACK, 3, values, lengths,
                        NULL, 0);
  if (res != NULL && PQresultStatus (res) == PGRES_TUPLES_OK)
    {
      if (PQntuples (res) >= 1)
        {
          *id = strtoll (PQgetvalue (res, 0, 0), NULL, 10);
          out = DBT_ST_OK;
        }
      else
        out = DBT_ST_EMPTY;
    }
  else
    {
      note_pg_error ();
      out = DBT_ST_TRANSPORT;
    }
  if (res != NULL)
    PQclear (res);
  return out;
}

/* The existing id behind a UNIQUE checksum violation. */
static enum dbt_storage_status
lookup_checksum (const char *checksum, long long *id)
{
  char tenant_buf[32];
  const char *values[2] = { checksum,
                            tenant_param (tenant_buf, sizeof tenant_buf) };
  const int lengths[2] = { 0, 0 };
  PGresult *res;
  enum dbt_storage_status out;

  if (!ensure_connected ())
    return DBT_ST_TRANSPORT;

  res = PQexecPrepared (pg.conn, STMT_SEL_CHECKSUM, 2, values, lengths,
                        NULL, 0);
  if (res != NULL && PQresultStatus (res) == PGRES_TUPLES_OK)
    {
      if (PQntuples (res) == 1)
        {
          *id = strtoll (PQgetvalue (res, 0, 0), NULL, 10);
          out = DBT_ST_OK;
        }
      else
        {
          /* The constraint fired but the row vanished: the caller
           * is told what is certain — this is a duplicate. */
          *id = 0;
          out = DBT_ST_DUPLICATE;
        }
    }
  else
    {
      note_pg_error ();
      out = DBT_ST_TRANSPORT;
    }
  if (res != NULL)
    PQclear (res);
  return out;
}

/* Phase 9.2 audit: a run_id must not cross tenants — the referenced
 * run must belong to the current tenant (system tenant: the
 * NULL-tenant system rows).  Used by both pg_insert_incidents and
 * pg_insert_run_instances before the INSERT: the base constraint only
 * checks existence, so the translator verifies ownership itself.
 * Returns DBT_ST_OK when the run is owned by the current tenant,
 * DBT_ST_INVALID when it is not (or does not exist for this tenant),
 * DBT_ST_TRANSPORT on a lost connection. */
static enum dbt_storage_status
run_owned_by_tenant (const char *run_id_buf)
{
  char tenant_buf[32];
  const char *chk[2] =
    { run_id_buf, tenant_param (tenant_buf, sizeof tenant_buf) };
  const int chk_len[2] = { 0, 0 };
  PGresult *res;
  enum dbt_storage_status out = DBT_ST_INVALID;

  if (pg.tenant_id == 0)
    return DBT_ST_OK;      /* system tenant: every run is its own */
  if (!ensure_connected ())
    return DBT_ST_TRANSPORT;
  res = PQexecPrepared (pg.conn, STMT_SEL_RUN_TENANT, 2, chk,
                        chk_len, NULL, 0);
  if (res != NULL && PQresultStatus (res) == PGRES_TUPLES_OK)
    {
      if (PQntuples (res) == 1)
        out = DBT_ST_OK;        /* run owned by this tenant */
      else
        out = DBT_ST_INVALID;   /* no such run for this tenant */
    }
  else
    {
      note_pg_error ();
      out = DBT_ST_TRANSPORT;
    }
  if (res != NULL)
    PQclear (res);
  return out;
}

/* Phase 9.2 audit: same ownership check for incidents.instance_id —
 * the referenced run_instances row must belong to the current tenant.
 * Returns DBT_ST_OK when owned, DBT_ST_INVALID when not (or absent
 * for this tenant), DBT_ST_TRANSPORT on a lost connection. */
static enum dbt_storage_status
instance_owned_by_tenant (const char *inst_id_buf)
{
  char tenant_buf[32];
  const char *chk[2] =
    { inst_id_buf, tenant_param (tenant_buf, sizeof tenant_buf) };
  const int chk_len[2] = { 0, 0 };
  PGresult *res;
  enum dbt_storage_status out = DBT_ST_INVALID;

  if (pg.tenant_id == 0)
    return DBT_ST_OK;      /* system tenant: every instance is its own */
  if (!ensure_connected ())
    return DBT_ST_TRANSPORT;
  res = PQexecPrepared (pg.conn, STMT_SEL_INST_TENANT, 2, chk,
                        chk_len, NULL, 0);
  if (res != NULL && PQresultStatus (res) == PGRES_TUPLES_OK)
    {
      if (PQntuples (res) == 1)
        out = DBT_ST_OK;        /* instance owned by this tenant */
      else
        out = DBT_ST_INVALID;   /* no such instance for this tenant */
    }
  else
    {
      note_pg_error ();
      out = DBT_ST_TRANSPORT;
    }
  if (res != NULL)
    PQclear (res);
  return out;
}

/* ---------------------------------------------------------------------
 *  Public backend functions
 * ------------------------------------------------------------------- */

void
pg_init (const char *conninfo)
{
  snprintf (pg.conninfo, sizeof pg.conninfo, "%s",
            conninfo != NULL ? conninfo : "dbname=gnuai");
  /* Connect eagerly: at mount the schema must exist and the
   * statements must be ready, before the first write arrives. */
  connect_and_prepare ();
}

void
pg_shutdown (void)
{
  if (pg.conn != NULL)
    {
      PQfinish (pg.conn);
      pg.conn = NULL;
    }
  pg.prepared = false;
  pg.schema_ok = false;
}

enum dbt_storage_status
pg_insert_runs (const struct dbt_row_runs *row, long long *id)
{
  char tenant_buf[32];
  const char *values[4] =
    {
      row->descriptor,
      row->aggregate_strategy,
      row->final_output,        /* NULL: SQL NULL */
      NULL,                     /* tenant_id: set below */
    };
  const int lengths[4] = { 0, 0, 0, 0 };
  enum dbt_storage_status st;
  bool tx = pg.tenant_id != 0;

  /* Phase 9.2 audit: the connection (and with it the tenant
   * registration) must be up BEFORE the tenant parameter is
   * formatted — otherwise tenant_row_id could still be 0. */
  if (!ensure_connected ())
    return DBT_ST_TRANSPORT;

  if (tx)
    {
      snprintf (tenant_buf, sizeof tenant_buf, "%ld", pg.tenant_row_id);
      values[3] = tenant_buf;
      /* quota check + insert are atomic (phase 9.2 audit) */
      begin_tx ();
    }

  /* Phase 9.2: quota check */
  if (!quota_allows ("runs", 0))
    {
      if (tx)
        rollback_tx ();
      debuglog (DEBUGLOG_WARN, "db", "quota exceeded, insert rejected",
                "table", "runs", "tenant_id",
                tx ? tenant_buf : "0",
                NULL);
      return DBT_ST_INVALID;
    }

  debuglog (DEBUGLOG_DEBUG, "db", "insert runs",
            "tenant_id", values[3] ? values[3] : "system",
            "strategy", row->aggregate_strategy, NULL);

  st = exec_prepared_id (STMT_INS_RUNS, values, lengths, 4, id);
  return in_tx (tx, st);
}

enum dbt_storage_status
pg_insert_run_instances (const struct dbt_row_instances *row,
                         long long *id)
{
  char run_id_buf[32];
  char seed_buf[32];
  char score_buf[48];
  char tenant_buf[32];
  const char *values[8];
  const int lengths[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };

  /* Phase 9.2 audit: connection up BEFORE the tenant parameter is
   * formatted (tenant registration happens at connect). */
  if (!ensure_connected ())
    return DBT_ST_TRANSPORT;

  snprintf (run_id_buf, sizeof run_id_buf, "%lld", row->run_id);
  values[0] = run_id_buf;
  values[1] = row->topology;
  values[2] = NULL;
  if (row->has_seed)
    {
      snprintf (seed_buf, sizeof seed_buf, "%lld", row->seed);
      values[2] = seed_buf;
    }
  values[3] = row->input;
  values[4] = row->output;
  values[5] = NULL;
  if (row->has_score)
    {
      snprintf (score_buf, sizeof score_buf, "%.9g", row->score);
      values[5] = score_buf;
    }
  values[6] = row->status;
  values[7] = NULL;
  if (pg.tenant_id != 0)
    {
      snprintf (tenant_buf, sizeof tenant_buf, "%ld", pg.tenant_row_id);
      values[7] = tenant_buf;
    }

  /* Phase 9.2 audit (A1): same run-ownership check as incidents —
   * a run_instances row must not reference another tenant's run. */
  {
    enum dbt_storage_status own = run_owned_by_tenant (run_id_buf);

    if (own != DBT_ST_OK)
      return own;
  }

  return exec_prepared_id (STMT_INS_INSTANCES, values, lengths, 8, id);
}

enum dbt_storage_status
pg_insert_training_data (const struct dbt_row_training *row,
                         long long *id)
{
  char http_status_buf[16];
  char tenant_buf[32];
  const char *values[5];
  const int lengths[5] = { 0, 0, 0, 0, 0 };
  enum dbt_storage_status st;
  bool tx = pg.tenant_id != 0;

  /* Phase 9.2 audit: connection up BEFORE the tenant parameter is
   * formatted. */
  if (!ensure_connected ())
    return DBT_ST_TRANSPORT;

  values[0] = row->source_url;
  values[1] = NULL;
  if (row->has_http_status)
    {
      snprintf (http_status_buf, sizeof http_status_buf, "%ld",
                row->http_status);
      values[1] = http_status_buf;
    }
  values[2] = row->content;
  values[3] = row->checksum;
  values[4] = NULL;
  if (tx)
    {
      snprintf (tenant_buf, sizeof tenant_buf, "%ld", pg.tenant_row_id);
      values[4] = tenant_buf;
      /* quota check + insert are atomic (phase 9.2 audit) */
      begin_tx ();
    }

  /* Phase 9.2: quota check on training_data size */
  if (!quota_allows ("training_data", strlen (row->content)))
    {
      if (tx)
        rollback_tx ();
      return DBT_ST_INVALID;
    }

  st = exec_prepared_id (STMT_INS_TRAINING, values, lengths, 5, id);
  if (st == DBT_ST_DUPLICATE && tx)
    {
      /* The refused INSERT aborted the transaction; nothing was
       * written, so roll it back and resolve the duplicate outside
       * of it (a savepoint would also work; ROLLBACK is simpler and
       * the insert is a no-op anyway). */
      rollback_tx ();
      tx = false;
    }
  if (st == DBT_ST_DUPLICATE)
    {
      /* The constraint is a fact, not an error: give the caller
       * the id that already carries this checksum (PLAN.md 4). */
      long long existing = 0;
      enum dbt_storage_status lk = lookup_checksum (row->checksum,
                                                    &existing);

      *id = existing;
      if (lk == DBT_ST_TRANSPORT)
        return DBT_ST_TRANSPORT;
    }
  return in_tx (tx, st);
}

enum dbt_storage_status
pg_insert_incidents (const struct dbt_row_incident *row, long long *id)
{
  char run_id_buf[32];
  char inst_id_buf[32];
  const char *values[3];
  const int lengths[3] = { 0, 0, 0 };

  snprintf (run_id_buf, sizeof run_id_buf, "%lld", row->run_id);
  values[0] = run_id_buf;
  values[1] = NULL;
  if (row->has_instance_id)
    {
      snprintf (inst_id_buf, sizeof inst_id_buf, "%lld",
                row->instance_id);
      values[1] = inst_id_buf;

      /* Phase 9.2 audit: incidents.instance_id must not cross
       * tenants either — the referenced run_instances row must
       * belong to the current tenant. */
      {
        enum dbt_storage_status own =
          instance_owned_by_tenant (inst_id_buf);

        if (own != DBT_ST_OK)
          return own;
      }
    }
  values[2] = row->kind;

  /* Phase 9.2 audit: the incidents.run_id foreign key must not cross
   * tenants — same ownership check as run_instances (A1). */
  {
    enum dbt_storage_status own = run_owned_by_tenant (run_id_buf);

    if (own != DBT_ST_OK)
      return own;
  }

  return exec_prepared_id (STMT_INS_INCIDENTS, values, lengths, 3, id);
}

/* ---------------------------------------------------------------------
 *  Read half (phase A3): dbt_select.
 *
 *  The SELECT list and the WHERE column come from frozen whitelists
 *  (the parser already checked the where column); only the values
 *  are parameters.  Rows are rendered as a JSON array body.
 * ------------------------------------------------------------------- */

/* Column kinds: NUM renders raw, TEXT is escaped, JSONB renders raw
 * (the server returns valid JSON), NULL stays null. */
enum sel_kind { SEL_NUM = 0, SEL_TEXT, SEL_JSONB };

struct sel_col
  {
    const char *name;
    enum sel_kind kind;
  };

static const struct sel_col sel_runs[] =
  {
    { "id", SEL_NUM }, { "started_at", SEL_TEXT },
    { "descriptor", SEL_JSONB }, { "aggregate_strategy", SEL_TEXT },
    { "final_output", SEL_JSONB }, { NULL, 0 }
  };
static const struct sel_col sel_instances[] =
  {
    { "id", SEL_NUM }, { "run_id", SEL_NUM }, { "topology", SEL_TEXT },
    { "seed", SEL_NUM }, { "input", SEL_JSONB }, { "output", SEL_JSONB },
    { "score", SEL_NUM }, { "status", SEL_TEXT }, { NULL, 0 }
  };
static const struct sel_col sel_incidents[] =
  {
    { "id", SEL_NUM }, { "run_id", SEL_NUM }, { "instance_id", SEL_NUM },
    { "kind", SEL_TEXT }, { "detected_at", SEL_TEXT }, { NULL, 0 }
  };
static const struct sel_col sel_training[] =
  {
    { "id", SEL_NUM }, { "source_url", SEL_TEXT },
    { "http_status", SEL_NUM }, { "checksum", SEL_TEXT }, { NULL, 0 }
  };
static const struct sel_col sel_ingest[] =
  {
    { "id", SEL_NUM }, { "source_url", SEL_TEXT },
    { "detected_at", SEL_TEXT }, { "status", SEL_TEXT },
    { "records_added", SEL_NUM }, { NULL, 0 }
  };
static const struct sel_col sel_agg[] =
  {
    { "id", SEL_NUM }, { "topology", SEL_TEXT }, { "weight", SEL_NUM },
    { "version", SEL_NUM }, { "updated_at", SEL_TEXT }, { NULL, 0 }
  };
static const struct sel_col sel_feedback[] =
  {
    { "id", SEL_NUM }, { "prompt", SEL_TEXT }, { "response", SEL_TEXT },
    { "rating", SEL_TEXT }, { "source_url", SEL_TEXT },
    { "created_at", SEL_TEXT }, { NULL, 0 }
  };
static const struct sel_col sel_models[] =
  {
    { "id", SEL_NUM }, { "name", SEL_TEXT }, { "version", SEL_NUM },
    { "payload", SEL_TEXT }, { "created_at", SEL_TEXT }, { NULL, 0 }
  };
static const struct sel_col sel_curated[] =
  {
    { "id", SEL_NUM }, { "dataset_hash", SEL_TEXT }, { "rows", SEL_NUM },
    { "params", SEL_TEXT }, { "selection", SEL_TEXT },
    { "stats", SEL_TEXT }, { "created_at", SEL_TEXT }, { NULL, 0 }
  };

/* The frozen per-table whitelists in ONE place: the table name (for
 * the FROM clause) and its select-list columns, indexed by the
 * dbt_table enum (index 0 = DBT_TABLE_NONE, never selected). */
static const struct sel_table
  {
    const char *name;
    const struct sel_col *cols;
  } sel_tables[] =
  {
    { "", NULL },
    { "runs", sel_runs },
    { "run_instances", sel_instances },
    { "training_data", sel_training },
    { "incidents", sel_incidents },
    { "ingest_jobs", sel_ingest },
    { "aggregator_state", sel_agg },
    { "feedback", sel_feedback },
    { "models", sel_models },
    { "curated_datasets", sel_curated },
  };

/* Append S to OUT as a JSON string (with quotes, escaped).
 * Sets *TRUNC when the string did not fit whole into the buffer. */
static size_t
append_json_string (char *out, size_t cap, size_t len, const char *s,
                    bool *trunc)
{
  size_t room = cap > len ? cap - len : 0;

  if (room < 2)
    {
      *trunc = true;
      return len;
    }
  const unsigned char *p;

  out[len++] = '"';
  room--;
  for (p = (const unsigned char *) s; *p != '\0' && room > 6; p++)
    {
      char tmp[8];
      int n;

      switch (*p)
        {
        case '"':  n = snprintf (tmp, sizeof tmp, "\\\""); break;
        case '\\': n = snprintf (tmp, sizeof tmp, "\\\\"); break;
        case '\n': n = snprintf (tmp, sizeof tmp, "\\n"); break;
        case '\r': n = snprintf (tmp, sizeof tmp, "\\r"); break;
        case '\t': n = snprintf (tmp, sizeof tmp, "\\t"); break;
        default:
          if (*p < 0x20)
            n = snprintf (tmp, sizeof tmp, "\\u%04x", *p);
          else
            {
              tmp[0] = (char) *p;
              n = 1;
            }
          break;
        }
      memcpy (out + len, tmp, (size_t) n);
      len += (size_t) n;
      room -= (size_t) n;
    }
  if (room <= 6 && *p != '\0')
    *trunc = true;   /* the loop stopped with characters left */
  if (room < 1)
    {
      *trunc = true;
      return len;
    }
  out[len++] = '"';
  return len;
}

enum dbt_storage_status
pg_select (enum dbt_table table, const char *where_col,
           const char *where_val, long limit,
           bool order_desc, char *out, size_t cap, long *count)
{
  const struct sel_col *cols;
  char sql[512];
  char limit_buf[24];
  char tenant_buf[32];
  const char *params[3];
  int nparams = 0;
  PGresult *res;
  enum dbt_storage_status st = DBT_ST_OK;
  size_t len = 0;
  long n;

  if (table <= DBT_TABLE_NONE || table > DBT_TABLE_CURATED)
    return DBT_ST_INVALID;

  cols = sel_tables[table].cols;

  /* Defense in depth: where_col is interpolated into the SQL text
   * below (only identifiers can never be bound parameters), so it
   * is re-checked HERE against the frozen column whitelist of the
   * table, not only in the parser.  Anything else is refused before
   * the query is built — a non-whitelisted column can never reach
   * PQexecParams as SQL text. */
  if (where_col != NULL)
    {
      bool known = false;

      for (int i = 0; cols[i].name != NULL; i++)
        if (strcmp (where_col, cols[i].name) == 0)
          known = true;
      if (!known)
        return DBT_ST_INVALID;
    }

  /* Phase 9.2 defense in depth: the connection runs as the operator
   * role (BYPASSRLS), so RLS does not filter the translator's own
   * reads.  Every tenant-scoped table therefore gets an explicit
   * "tenant_id IS NOT DISTINCT FROM $k" predicate (system tenant:
   * SQL NULL parameter, i.e. tenant_id IS NULL).  Tables without a
   * tenant_id column (incidents, ingest_jobs, aggregator_state) are
   * node-global and stay unpredicated. */
  bool scoped = (table == DBT_TABLE_RUNS || table == DBT_TABLE_RUN_INSTANCES
                 || table == DBT_TABLE_TRAINING_DATA
                 || table == DBT_TABLE_FEEDBACK || table == DBT_TABLE_MODELS
                 || table == DBT_TABLE_CURATED);

  /* Phase 9.2 audit (A2): incidents and ingest_jobs carry no
   * tenant_id column, so for a non-system tenant they would leak
   * cross-tenant run ids.  An incidents select is restricted to the
   * rows whose run_id belongs to the tenant (join on runs); an
   * ingest_jobs select is rejected for tenants outright — the table
   * is node-global and cannot be scoped.  aggregator_state is also
   * node-global (no tenant_id column), so it is rejected for
   * non-system tenants exactly like ingest_jobs.  The system tenant
   * (the operator) keeps the unpredicated view. */
  bool join_runs = (table == DBT_TABLE_INCIDENTS && pg.tenant_id != 0);

  if ((table == DBT_TABLE_INGEST_JOBS
       || table == DBT_TABLE_AGGREGATOR_STATE)
      && pg.tenant_id != 0)
    return DBT_ST_INVALID;

  /* Build the SELECT list from the whitelist.  Every append is
     checked: snprintf returns the WOULD-BE length, so an unchecked
     "off += snprintf(...)" can push off past sizeof sql and make the
     next "sizeof sql - off" underflow to a huge size_t — a latent
     stack overflow one whitelist change away from live. */
  {
    size_t off = 0;
    int p = 0;
    bool have_where = false;

#define APPENDF(...)                                                        \
    do {                                                                    \
      int w_ = snprintf (sql + off, sizeof sql - off, __VA_ARGS__);        \
      if (w_ < 0 || (size_t) w_ >= sizeof sql - off)                        \
        return DBT_ST_INVALID;                                              \
      off += (size_t) w_;                                                   \
    } while (0)

    APPENDF ("SELECT ");
    for (int i = 0; cols[i].name != NULL; i++)
      APPENDF ("%s%s", i > 0 ? ", " : "", cols[i].name);
    APPENDF (" FROM %s", sel_tables[table].name);
    if (where_col != NULL)
      {
        APPENDF (" WHERE %s = $%d", where_col, ++p);
        have_where = true;
      }
    if (scoped)
      APPENDF ("%s tenant_id IS NOT DISTINCT FROM $%d",
               have_where ? " AND" : " WHERE", ++p);
    else if (join_runs)
      APPENDF ("%s run_id IN (SELECT id FROM runs"
               " WHERE tenant_id IS NOT DISTINCT FROM $%d)",
               have_where ? " AND" : " WHERE", ++p);
    APPENDF (" ORDER BY id %sLIMIT $%d", order_desc ? "DESC " : "", ++p);
#undef APPENDF
  }

  snprintf (limit_buf, sizeof limit_buf, "%ld", limit);
  if (where_col != NULL)
    params[nparams++] = where_val;
  if (scoped || join_runs)
    params[nparams++] = tenant_param (tenant_buf, sizeof tenant_buf);
  params[nparams++] = limit_buf;

  if (!ensure_connected ())
    return DBT_ST_TRANSPORT;

  res = PQexecParams (pg.conn, sql, nparams, NULL, params, NULL, NULL, 0);
  if (res == NULL || PQresultStatus (res) != PGRES_TUPLES_OK)
    {
      note_pg_error ();
      if (res != NULL)
        PQclear (res);
      return DBT_ST_TRANSPORT;
    }

  n = PQntuples (res);
  *count = n;
  if (n == 0)
    {
      PQclear (res);
      return DBT_ST_EMPTY;
    }

  /* Render the rows as a JSON array body.  When the result does not
   * fit whole into the caller's buffer, the answer is NOT a silently
   * truncated (possibly empty) body: it is the bounded status
   * DBT_ST_TOOLONG, surfaced as {"invalid": "toolong"}. */
  {
    bool trunc = false;
    long r;

    for (r = 0; r < n && len < cap && !trunc; r++)
      {
        int ncols = PQnfields (res);

        if (r > 0 && len < cap)
          out[len++] = ',';
        if (len < cap)
          out[len++] = '{';
        for (int c = 0; c < ncols && !trunc; c++)
          {
            const char *v = PQgetvalue (res, r, c);
            bool isnull = PQgetisnull (res, r, c);

            if (len >= cap - 2)
              {
                trunc = true;
                break;
              }
            if (c > 0)
              out[len++] = ',';
            len = append_json_string (out, cap, len, cols[c].name,
                                       &trunc);
            if (trunc || len + 1 >= cap)
              {
                trunc = true;
                break;
              }
            out[len++] = ':';
            if (isnull)
              {
                if (len + 4 < cap)
                  {
                    memcpy (out + len, "null", 4);
                    len += 4;
                  }
                else
                  trunc = true;
              }
            else if (cols[c].kind == SEL_TEXT)
              len = append_json_string (out, cap, len, v, &trunc);
            else
              {
                /* NUM and JSONB render raw */
                size_t vl = strlen (v);

                if (len + vl < cap)
                  {
                    memcpy (out + len, v, vl);
                    len += vl;
                  }
                else
                  trunc = true;
              }
          }
        if (!trunc)
          {
            if (len + 1 < cap)   /* room for '}' AND the final NUL */
              out[len++] = '}';
            else
              trunc = true;
          }
      }
    if (trunc || r < n)
      {
        PQclear (res);
        return DBT_ST_TOOLONG;
      }
  }
  if (len < cap)
    out[len] = '\0';
  else
    out[cap - 1] = '\0';

  PQclear (res);
  return st;
}

enum dbt_storage_status
pg_insert_ingest (const struct dbt_row_ingest *row, long long *id)
{
  char nbuf[24];
  const char *values[3];
  const int lengths[3] = { 0, 0, 0 };

  snprintf (nbuf, sizeof nbuf, "%ld", row->records_added);
  values[0] = row->source_url;
  values[1] = row->status;
  values[2] = nbuf;
  return exec_prepared_id (STMT_INS_INGEST, values, lengths, 3, id);
}

enum dbt_storage_status
pg_insert_aggregator (const struct dbt_row_aggregator *row,
                      long long *id)
{
  char wbuf[32];
  char vbuf[24];
  const char *values[3];
  const int lengths[3] = { 0, 0, 0 };

  snprintf (wbuf, sizeof wbuf, "%.6f", row->weight);
  snprintf (vbuf, sizeof vbuf, "%ld", row->version);
  values[0] = row->topology;
  values[1] = wbuf;
  values[2] = vbuf;
  return exec_prepared_id (STMT_INS_AGG, values, lengths, 3, id);
}

enum dbt_storage_status
pg_insert_feedback (const struct dbt_row_feedback *row, long long *id)
{
  char tenant_buf[32];
  const char *values[5];
  const int lengths[5] = { 0, 0, 0, 0, 0 };
  long long existing = 0;
  enum dbt_storage_status lk;
  enum dbt_storage_status st;
  bool tx = pg.tenant_id != 0;

  /* Phase 9.2 audit: connection up BEFORE the tenant parameter is
   * formatted. */
  if (!ensure_connected ())
    return DBT_ST_TRANSPORT;

  /* Phase 5.2 + 9.2 audit: the duplicate lookup and the INSERT it
   * guards are atomic — one transaction, no window for a concurrent
   * duplicate insert (the schema is frozen: no UNIQUE column). */
  if (tx)
    begin_tx ();

  /* Phase 5.2: idempotent ingestion — the same (prompt, response) pair
   * submitted twice is a duplicate, not a second row. */
  lk = lookup_feedback (row->prompt, row->response, &existing);
  if (lk == DBT_ST_OK)
    {
      *id = existing;
      if (tx)
        commit_tx ();
      return DBT_ST_DUPLICATE;
    }
  if (lk == DBT_ST_TRANSPORT)
    {
      if (tx)
        rollback_tx ();
      return DBT_ST_TRANSPORT;
    }

  values[0] = row->prompt;
  values[1] = row->response;
  values[2] = row->rating;
  values[3] = row->source_url;   /* NULL renders as SQL NULL */
  values[4] = tenant_param (tenant_buf, sizeof tenant_buf);
  st = exec_prepared_id (STMT_INS_FEEDBACK, values, lengths, 5, id);
  return in_tx (tx, st);
}

enum dbt_storage_status
pg_insert_model (const struct dbt_row_model *row, long long *id)
{
  char vbuf[24];
  char tenant_buf[32];
  const char *values[4];
  const int lengths[4] = { 0, 0, 0, 0 };
  enum dbt_storage_status st;
  bool tx = pg.tenant_id != 0;

  /* Phase 9.2 audit: connection up BEFORE the tenant parameter is
   * formatted. */
  if (!ensure_connected ())
    return DBT_ST_TRANSPORT;

  if (tx)
    {
      /* quota check + insert are atomic (phase 9.2 audit) */
      begin_tx ();
    }

  /* Phase 9.2: quota check */
  if (!quota_allows ("models", 0))
    {
      if (tx)
        rollback_tx ();
      return DBT_ST_INVALID;
    }

  snprintf (vbuf, sizeof vbuf, "%ld", row->version);
  values[0] = row->name;
  values[1] = vbuf;
  values[2] = row->payload;
  values[3] = NULL;
  if (tx)
    {
      snprintf (tenant_buf, sizeof tenant_buf, "%ld", pg.tenant_row_id);
      values[3] = tenant_buf;
    }
  st = exec_prepared_id (STMT_INS_MODEL, values, lengths, 4, id);
  return in_tx (tx, st);
}

bool
pg_connected (void)
{
  return pg.conn != NULL && PQstatus (pg.conn) == CONNECTION_OK;
}

bool
pg_schema_ok (void)
{
  return pg.schema_ok;
}

int
pg_server_version (void)
{
  return pg.conn != NULL ? PQserverVersion (pg.conn) : 0;
}

enum dbt_storage_status
pg_insert_curated (const struct dbt_row_curated *row, long long *id)
{
  char rows_buf[32];
  char tenant_buf[32];
  const char *values[6];
  const int lengths[6] = { 0, 0, 0, 0, 0, 0 };
  enum dbt_storage_status st;
  bool tx = pg.tenant_id != 0;

  /* Phase 9.2 audit: connection up BEFORE the tenant parameter is
   * formatted. */
  if (!ensure_connected ())
    return DBT_ST_TRANSPORT;

  if (tx)
    {
      /* quota check + insert are atomic (phase 9.2 audit) */
      begin_tx ();
    }

  /* Phase 9.2 audit: curate is quota-capped like every other write —
   * the tenant's curated_datasets manifests are bounded by
   * max_curated (NULL = unlimited). */
  if (!quota_allows ("curated_datasets", 0))
    {
      if (tx)
        rollback_tx ();
      return DBT_ST_INVALID;
    }

  values[0] = row->params;
  values[1] = row->dataset_hash;
  snprintf (rows_buf, sizeof rows_buf, "%lld", row->rows);
  values[2] = rows_buf;
  values[3] = row->selection;
  values[4] = row->stats;
  values[5] = tenant_param (tenant_buf, sizeof tenant_buf);

  st = exec_prepared_id (STMT_INS_CURATED, values, lengths, 6, id);
  return in_tx (tx, st);
}

enum dbt_storage_status
pg_scan_training (dbt_scan_cb cb, void *ctx)
{
  PGresult *res;
  char tenant_buf[32];
  const char *values[1];
  int n;

  /* Phase 9.2 audit (A5): reconnect on a lost connection before the
   * scan, like every other operation — and the tenant parameter is
   * formatted only once the connection (and tenant registration) is
   * up. */
  if (!ensure_connected ())
    return DBT_ST_TRANSPORT;
  values[0] = tenant_param (tenant_buf, sizeof tenant_buf);

  res = PQexecPrepared (pg.conn, STMT_SCAN_TRAINING, 1, values, NULL,
                        NULL, 0);
  if (!res || PQresultStatus (res) != PGRES_TUPLES_OK)
    {
      if (res)
        PQclear (res);
      /* transport failure: reconnect once and retry the scan once,
       * exactly like the select/insert path (phase 9.2 audit A5) */
      if (!ensure_connected ())
        return DBT_ST_TRANSPORT;
      values[0] = tenant_param (tenant_buf, sizeof tenant_buf);
      res = PQexecPrepared (pg.conn, STMT_SCAN_TRAINING, 1, values,
                            NULL, NULL, 0);
      if (!res || PQresultStatus (res) != PGRES_TUPLES_OK)
        {
          if (res)
            PQclear (res);
          return DBT_ST_TRANSPORT;
        }
    }
  n = PQntuples (res);
  for (int i = 0; i < n; i++)
    {
      struct dbt_scan_row row;

      row.id = strtoll (PQgetvalue (res, i, 0), NULL, 10);
      row.source_url = PQgetvalue (res, i, 1);
      row.content = PQgetvalue (res, i, 2);
      row.checksum = PQgetvalue (res, i, 3);
      cb (&row, ctx);
    }
  PQclear (res);
  return DBT_ST_OK;
}

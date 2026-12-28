/* SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */

/*
 * ops.c — The one line engine of /db (SPEC.md sections 3 to 5).
 *
 *     one instruction line  -->  one response line
 *
 * The engine owns the response slot: the answer to the last
 * completed instruction, or the status at mount.  Reads serve
 * that slot with one cursor per reader — no shared mutable state
 * beyond the slot itself, which the single threaded servers
 * (trivfs loop, REPL) update between complete instructions.
 *
 * All buffers are static and pre-allocated: the write path never
 * allocates, in the discipline of the stack.
 */

/*
 * ---------------------------------------------------------------------
 *  NOTE DU DÉVELOPPEUR (style Delannoy)
 * ---------------------------------------------------------------------
 *  Rôle de ce fichier : l'exécution des instructions du contrat sur le
 *  stockage (mémoire ou PostgreSQL via storage_pg.c).  C'est ici que
 *  les lignes deviennent des lignes de tables (runs, run_instances,
 *  incidents, training_data, models...) et que les select renvoient du
 *  JSON strictement borné.
 * ---------------------------------------------------------------------
 */
#include "ops.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "contract.h"
#include "curate.h"
#include "storage.h"

#include <stdlib.h>

/* The response slot and the parse arena, allocated once.  A select
 * renders its rows into ops_rows first, then the slot wraps them. */
static char  ops_slot[DBT_MAX_RESPONSE];
static size_t ops_slot_len;
static char  ops_scratch[DBT_SCRATCH];
static char  ops_rows[DBT_MAX_LINE];

/* Build the status line into the slot: the state of the base is
 * data, always readable, even when the server is down. */
static void
build_status (void)
{
  const struct dbt_counters *c = dbt_storage_counters ();
  size_t n = 0;
  int w;

  w = snprintf (ops_slot, sizeof ops_slot,
                "{\"connected\": %s, \"server_version\": %d, "
                "\"schema\": %s, \"libpq\": %s, \"writes\": {",
                dbt_storage_connected () ? "true" : "false",
                dbt_storage_server_version (),
                dbt_storage_schema_ok () ? "true" : "false",
                dbt_storage_have_libpq () ? "true" : "false");
  if (w < 0 || (size_t) w >= sizeof ops_slot)
    {
      ops_slot_len = 0;
      return;
    }
  n = (size_t) w;

  n = dbt_json_number (ops_slot, n, sizeof ops_slot, "runs",
                       c->runs);
  if (n + 1 < sizeof ops_slot)
    ops_slot[n++] = ',';
  n = dbt_json_number (ops_slot, n, sizeof ops_slot, "run_instances",
                       c->run_instances);
  if (n + 1 < sizeof ops_slot)
    ops_slot[n++] = ',';
  n = dbt_json_number (ops_slot, n, sizeof ops_slot, "training_data",
                       c->training_data);
  if (n + 1 < sizeof ops_slot)
    ops_slot[n++] = ',';
  n = dbt_json_number (ops_slot, n, sizeof ops_slot, "duplicates",
                       c->duplicates);
  if (n + 1 < sizeof ops_slot)
    ops_slot[n++] = ',';
  n = dbt_json_number (ops_slot, n, sizeof ops_slot, "ingest_jobs",
                       c->ingest_jobs);
  if (n + 1 < sizeof ops_slot)
    ops_slot[n++] = ',';
  n = dbt_json_number (ops_slot, n, sizeof ops_slot, "invalid",
                       c->invalid);
  w = snprintf (ops_slot + n, sizeof ops_slot - n, "}}");
  if (w < 0 || (size_t) w >= sizeof ops_slot - n)
    {
      ops_slot_len = 0;
      return;
    }
  ops_slot_len = n + (size_t) w;
}

/* Install a response in the slot (built by the contract layer). */
static void
set_response (size_t len)
{
  ops_slot_len = len;
}

void
ops_init (const char *conninfo)
{
  dbt_storage_init (conninfo);
  build_status ();
}

void
ops_shutdown (void)
{
  dbt_storage_shutdown ();
}

/* --- Phase 7.2: curation pass over training_data ----------------------
 * Scan all rows (id order), apply quality filters, semantic dedup and
 * source balancing, then persist the manifest in curated_datasets. */

struct scan_ctx
  {
    struct dbt_scan_row *rows;
    size_t n, cap;
    char *arena;                /* owns the string copies */
    size_t arena_used, arena_cap;
  };

static char *
arena_copy (struct scan_ctx *c, const char *s)
{
  size_t n = strlen (s) + 1;

  if (c->arena_used + n > c->arena_cap)
    {
      size_t ncap = c->arena_cap ? c->arena_cap * 2 : 65536;
      while (ncap < c->arena_used + n)
        ncap *= 2;
      char *na = realloc (c->arena, ncap);
      if (!na)
        return NULL;
      c->arena = na;
      c->arena_cap = ncap;
    }
  char *p = c->arena + c->arena_used;

  memcpy (p, s, n);
  c->arena_used += n;
  return p;
}

static void
scan_cb (const struct dbt_scan_row *row, void *ctx)
{
  struct scan_ctx *c = ctx;

  if (c->n == c->cap)
    {
      size_t ncap = c->cap ? c->cap * 2 : 256;
      struct dbt_scan_row *nr = realloc (c->rows, ncap * sizeof *nr);

      if (!nr)
        return;
      c->rows = nr;
      c->cap = ncap;
    }
  struct dbt_scan_row *r = &c->rows[c->n];

  r->id = row->id;
  r->source_url = arena_copy (c, row->source_url);
  r->content = arena_copy (c, row->content);
  r->checksum = arena_copy (c, row->checksum);
  if (r->source_url && r->content && r->checksum)
    c->n++;
}

static int
ops_do_curate (const struct dbt_request *req)
{
  struct scan_ctx ctx = { 0 };
  struct dbt_curate_params p;
  struct dbt_curate_result res;
  struct dbt_row_curated row;
  char params_json[256];
  char stats_json[256];
  char *selection_json = NULL;
  long long id = 0;
  enum dbt_storage_status st;

  p.min_len = req->cur_min_len;
  p.max_len = req->cur_max_len;
  p.max_per_source = req->cur_max_per_source;
  p.round = req->cur_round;

  st = dbt_scan_training (scan_cb, &ctx);
  if (st != DBT_ST_OK)
    {
      free (ctx.rows);
      free (ctx.arena);
      errno = EIO;
      return -1;
    }
  dbt_curate (ctx.rows, ctx.n, &p, &res);

  snprintf (params_json, sizeof params_json,
            "{\"min_len\": %ld, \"max_len\": %ld,"
            " \"max_per_source\": %ld, \"round\": %ld}",
            p.min_len, p.max_len, p.max_per_source, p.round);
  snprintf (stats_json, sizeof stats_json,
            "{\"total\": %ld, \"kept\": %ld, \"dropped_quality\": %ld,"
            " \"dropped_dup\": %ld, \"dropped_balance\": %ld}",
            res.total, res.kept, res.dropped_quality, res.dropped_dup,
            res.dropped_balance);
  /* selection as a JSON array of ids (bounded by the response cap;
   * the manifest is the trainer's input of phase 7.3) */
  {
    size_t cap = res.n * 22 + 4;
    selection_json = malloc (cap);

    if (selection_json)
      {
        size_t off = 0;

        off += (size_t) snprintf (selection_json + off, cap - off, "[");
        for (size_t i = 0; i < res.n && off < cap - 24; i++)
          off += (size_t) snprintf (selection_json + off, cap - off,
                                    "%s%lld", i ? "," : "", res.ids[i]);
        snprintf (selection_json + off, cap - off, "]");
      }
  }
  row.params = params_json;
  row.dataset_hash = res.dataset_hash;
  row.rows = res.kept;
  row.selection = selection_json ? selection_json : "[]";
  row.stats = stats_json;
  st = dbt_insert_curated (&row, &id);

  set_response (dbt_response_curate (ops_slot, sizeof ops_slot,
                                     st == DBT_ST_OK ? id : 0,
                                     res.dataset_hash, res.total, res.kept,
                                     res.dropped_quality, res.dropped_dup,
                                     res.dropped_balance));
  free (res.ids);
  free (res.checksums);
  free (ctx.rows);
  free (ctx.arena);
  free (selection_json);
  if (st == DBT_ST_TRANSPORT)
    {
      errno = EIO;
      return -1;
    }
  if (st == DBT_ST_INVALID)
    {
      dbt_storage_note_invalid ();
      set_response (dbt_response_invalid (ops_slot, sizeof ops_slot,
                                           DBT_INVALID_FIELD, "curate"));
    }
  return 0;
}

int
ops_process_line (const char *line, size_t len)
{
  struct dbt_request req;
  long long id = 0;
  enum dbt_storage_status st;

  /* Tolerate the CRLF of redirected pipes, then apply the limit
   * of the contract (large paginated contents arrive in phase 3). */
  while (len > 0 && line[len - 1] == '\r')
    len--;
  if (len >= DBT_MAX_LINE)
    {
      dbt_storage_note_invalid ();
      set_response (dbt_response_invalid (ops_slot, sizeof ops_slot,
                                           DBT_INVALID_TOOLONG, NULL));
      return 0;
    }

  dbt_parse (line, len, ops_scratch, sizeof ops_scratch, &req);

  switch (req.kind)
    {
    case DBT_REQ_STATUS:
      build_status ();
      return 0;

    case DBT_REQ_INVALID:
      dbt_storage_note_invalid ();
      set_response (dbt_response_invalid (ops_slot, sizeof ops_slot,
                                           req.invalid,
                                           req.invalid_detail));
      return 0;

    case DBT_REQ_SELECT:
      {
        long count = 0;
        enum dbt_storage_status st =
          dbt_select (req.table, req.sel_where_col, req.sel_where_val,
                      req.sel_where_is_num, req.sel_limit,
                      req.sel_order_desc,
                      ops_rows, sizeof ops_rows, &count);

        if (st == DBT_ST_OK || st == DBT_ST_EMPTY)
          set_response (dbt_response_select (
                          ops_slot, sizeof ops_slot,
                          st == DBT_ST_EMPTY ? "" : ops_rows, count));
        else if (st == DBT_ST_INVALID)
          {
            dbt_storage_note_invalid ();
            set_response (dbt_response_invalid (
                            ops_slot, sizeof ops_slot,
                            DBT_INVALID_FIELD,
                            req.sel_where_col != NULL
                              ? req.sel_where_col : "row"));
          }
        else
          {
            errno = EIO;
            return -1;
          }
        return 0;
      }

    case DBT_REQ_CURATE:
      return ops_do_curate (&req);

    case DBT_REQ_SPEC:
      /* Embedded reference standard (version dev), e.g. R7RS for
       * Scheme: read-only, answered from the contract layer. */
      set_response (dbt_response_spec (ops_slot, sizeof ops_slot,
                                        req.spec_name));
      return 0;

    case DBT_REQ_INSERT:
      break;
    }

  switch (req.table)
    {
    case DBT_TABLE_RUNS:
      st = dbt_insert_runs (&req.row.runs, &id);
      break;
    case DBT_TABLE_RUN_INSTANCES:
      st = dbt_insert_run_instances (&req.row.instances, &id);
      break;
    case DBT_TABLE_TRAINING_DATA:
      st = dbt_insert_training_data (&req.row.training, &id);
      break;
    case DBT_TABLE_INCIDENTS:
      st = dbt_insert_incidents (&req.row.incidents, &id);
      break;
    case DBT_TABLE_INGEST_JOBS:
      st = dbt_insert_ingest_jobs (&req.row.ingest, &id);
      break;
    case DBT_TABLE_AGGREGATOR_STATE:
      st = dbt_insert_aggregator_state (&req.row.aggregator, &id);
      break;
    case DBT_TABLE_FEEDBACK:
      st = dbt_insert_feedback (&req.row.feedback, &id);
      break;
    case DBT_TABLE_MODELS:
      st = dbt_insert_model (&req.row.model, &id);
      break;
    default:
      st = DBT_ST_INVALID;               /* unreachable by the parser */
      break;
    }

  switch (st)
    {
    case DBT_ST_OK:
      set_response (dbt_response_ok (ops_slot, sizeof ops_slot, id));
      return 0;
    case DBT_ST_DUPLICATE:
      set_response (dbt_response_duplicate (ops_slot,
                                             sizeof ops_slot, id));
      return 0;
    case DBT_ST_EMPTY:
      set_response (dbt_response_empty (ops_slot, sizeof ops_slot));
      return 0;
    case DBT_ST_INVALID:
      /* A constraint the base refused (foreign key, range): the
       * offending column is the useful part for the caller. */
      dbt_storage_note_invalid ();
      set_response (dbt_response_invalid (
                      ops_slot, sizeof ops_slot, DBT_INVALID_FIELD,
                      req.table == DBT_TABLE_RUN_INSTANCES
                        ? "run_id" : "row"));
      return 0;
    case DBT_ST_TRANSPORT:
    default:
      errno = EIO;
      return -1;
    }
}

const char *
ops_response (void)
{
  return ops_slot;
}

size_t
ops_response_len (void)
{
  return ops_slot_len;
}

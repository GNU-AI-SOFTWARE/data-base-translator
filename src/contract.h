/* SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */

/*
 * contract.h — The frozen JSON line contract of /db (PLAN.md 3.3).
 *
 * One instruction is ONE complete JSON line (newline terminated);
 * the answer is ONE JSON line.  Everything the caller needs to know
 * is in the data: a constraint of the database is a readable status
 * ("duplicate"), never a silent overwrite and never a fatal POSIX
 * error (PLAN.md section 4).
 *
 * This layer is pure C23/POSIX: no libpq, no Hurd library, no
 * allocation — the caller provides the buffers.  It is therefore
 * testable on any POSIX system, exactly like the neuron core.
 */

#ifndef DBT_CONTRACT_H
#define DBT_CONTRACT_H

#include <stdbool.h>
#include <stddef.h>

/* --- Limits (phase 1) ------------------------------------------------
 * Large paginated contents arrive with phase 3; until then one
 * instruction line is bounded, and so is the memory of every open
 * file of the translator. */
#define DBT_MAX_LINE     (256u * 1024u)     /* bytes per instruction */
#define DBT_MAX_FIELDS   16                 /* fields per "row" object */
#define DBT_MAX_KEY      31                 /* bytes per key, NUL excl. */
/* Scratch arena: a decoded string never exceeds its encoded span, but
 * an F_RAW value walks the span TWICE in the arena (once as the
 * skip_value scratchpad when it contains strings, once as the
 * verbatim copy_raw) — so the arena is sized at twice the line plus
 * a wide margin (phase 9.2 audit A8). */
#define DBT_SCRATCH      (2u * DBT_MAX_LINE + 8192u)
#define DBT_MAX_RESPONSE (256u * 1024u)      /* select rows ride here */

/* --- Instruction kinds ---------------------------------------------- */
enum dbt_kind
  {
    DBT_REQ_INVALID = 0,   /* contract violated; see req->invalid */
    DBT_REQ_INSERT,        /* {"table": ..., "row": {...}} */
    DBT_REQ_STATUS,        /* {"status": true} */
    DBT_REQ_SELECT,        /* {"select": ..., "where": {...}, "limit": n} */
    DBT_REQ_CURATE,        /* {"command": "curate", ...} — phase 7.2 */
    DBT_REQ_SPEC,          /* {"command": "spec", "name": "lisp"} — reference */
                           /*  embedded reference standard (dev version),  */
                           /*  e.g. the R7RS of the Scheme language        */
  };

/* --- Tables addressable in phase 1 ---------------------------------- */
enum dbt_table
  {
    DBT_TABLE_NONE = 0,
    DBT_TABLE_RUNS,
    DBT_TABLE_RUN_INSTANCES,
    DBT_TABLE_TRAINING_DATA,
    DBT_TABLE_INCIDENTS,
    DBT_TABLE_INGEST_JOBS,   /* phase B3: /entrainement --from journal */
    DBT_TABLE_AGGREGATOR_STATE, /* phase A4: learned weights */
    DBT_TABLE_FEEDBACK,      /* phase B4: /good /bad on answers */
    DBT_TABLE_MODELS,        /* phase B4: versioned .nn models */
    DBT_TABLE_CURATED,       /* phase 7.2: curated dataset manifests */
  };

/* --- Machine readable reasons of the "invalid" response -------------- */
enum dbt_invalid
  {
    DBT_INVALID_LINE = 0,  /* not one single complete JSON object */
    DBT_INVALID_JSON,      /* malformed JSON */
    DBT_INVALID_TABLE,     /* unknown table, or "table" missing */
    DBT_INVALID_FIELD,     /* required field missing */
    DBT_INVALID_TYPE,      /* field present with the wrong JSON type */
    DBT_INVALID_KEY,       /* unknown key, at top level or in the row */
    DBT_INVALID_CHECKSUM,  /* not 64 lowercase hexadecimal characters */
    DBT_INVALID_TOOLONG,   /* instruction line exceeds DBT_MAX_LINE */
    DBT_INVALID_VALUE,     /* field present, value out of range */
  };

/* Short stable token of a reason ("checksum", "json", ...), as it
 * appears in the response. */
const char *dbt_invalid_reason (enum dbt_invalid reason);

/* --- Typed rows ------------------------------------------------------
 * String pointers reference the caller's scratch arena and stay valid
 * as long as the arena does.  Raw JSON text (jsonb columns) is kept
 * verbatim: the server parses it, not us. */
struct dbt_row_runs
  {
    const char *descriptor;          /* raw JSON object, required */
    const char *aggregate_strategy;  /* decoded string, required */
    const char *final_output;        /* raw JSON, NULL when absent */
  };

struct dbt_row_instances
  {
    long long  run_id;               /* required */
    const char *topology;            /* required */
    bool        has_seed;
    long long   seed;                /* optional integer */
    const char *input;               /* raw JSON, required */
    const char *output;              /* raw JSON, NULL when absent */
    bool        has_score;
    double      score;               /* optional number */
    const char *status;              /* required */
  };

struct dbt_row_training
  {
    const char *source_url;           /* required */
    bool        has_http_status;
    long        http_status;         /* optional integer */
    const char *content;             /* required */
    const char *checksum;            /* 64 lowercase hex, required */
  };

struct dbt_row_incident
  {
    long long   run_id;               /* required, FK runs(id) */
    bool        has_instance_id;
    long long   instance_id;          /* optional, FK run_instances(id) */
    const char *kind;                 /* required: crash|timeout|restart */
  };

struct dbt_row_ingest
  {
    const char *source_url;           /* required */
    const char *status;               /* required: ok|skipped|duplicate|error */
    long        records_added;        /* required, >= 0 */
  };

struct dbt_row_aggregator
  {
    const char *topology;             /* required */
    double      weight;               /* required */
    long        version;              /* required, >= 1 */
  };

struct dbt_row_feedback
  {
    const char *prompt;               /* required */
    const char *response;             /* required */
    const char *rating;               /* required: good | bad */
    const char *source_url;           /* optional */
  };

struct dbt_row_model
  {
    const char *name;                 /* required */
    long        version;              /* required, >= 1 */
    const char *payload;              /* required: serialized .nn */
  };

struct dbt_row_curated            /* phase 7.2: written by curate only */
  {
    const char *params;               /* JSON object, required */
    const char *dataset_hash;         /* 64 lowercase hex, required */
    long long   rows;                 /* selected row count, >= 0 */
    const char *selection;            /* JSON array of ids, required */
    const char *stats;                /* JSON object, required */
  };

struct dbt_request
  {
    enum dbt_kind   kind;
    enum dbt_table  table;
    /* When kind is DBT_REQ_INVALID: the reason and, when relevant, the
     * offending key ("checksum", "run_id", ...). */
    enum dbt_invalid invalid;
    char             invalid_detail[DBT_MAX_KEY + 1];
    union
      {
        struct dbt_row_runs       runs;
        struct dbt_row_instances  instances;
        struct dbt_row_training   training;
        struct dbt_row_incident   incidents;
        struct dbt_row_ingest     ingest;
        struct dbt_row_aggregator aggregator;
        struct dbt_row_feedback   feedback;
        struct dbt_row_model      model;
        struct dbt_row_curated    curated;
      } row;
    /* When kind is DBT_REQ_SELECT: an optional single-column equality
     * filter.  Both strings reference the parse arena; the column is
     * always one of the whitelisted names of the table. */
    const char      *sel_where_col;
    const char      *sel_where_val;
    bool             sel_has_limit;
    long             sel_limit;
    bool             sel_order_desc;   /* "order": "id DESC" (A3 ext.) */
    /* DBT_REQ_CURATE (phase 7.2): all optional, defaults applied by
     * the parser: min_len 16, max_len 65536, max_per_source 0
     * (unlimited), round 4 significant digits for the semantic
     * checksum. */
    const char      *command;          /* "curate" or "spec" when set */
    /* DBT_REQ_SPEC: {"command": "spec", "name": "lisp"} — the name
     * references the parse arena and is required. */
    const char      *spec_name;
    bool             has_spec_name;
    bool             cur_has_min_len;
    long             cur_min_len;
    bool             cur_has_max_len;
    long             cur_max_len;
    bool             cur_has_max_per_source;
    long             cur_max_per_source;
    bool             cur_has_round;
    long             cur_round;
  };

/* Parse one complete instruction line (without its newline).
 *
 * LINE is read only; SCRATCH is the arena where decoded strings and
 * raw JSON spans are stored.  REQ is always filled: on failure its
 * kind is DBT_REQ_INVALID and invalid/invalid_detail explain why.
 * The function itself never allocates and never fails. */
void dbt_parse (const char *line, size_t len,
                char *scratch, size_t scratch_cap,
                struct dbt_request *req);

/* --- Response builders ------------------------------------------------
 * Write one JSON line (no trailing newline) into BUF and return its
 * length.  If the output does not fit, an empty response is written
 * and 0 returned: responses are tiny by construction. */
size_t dbt_response_ok (char *buf, size_t cap, long long id);
size_t dbt_response_duplicate (char *buf, size_t cap, long long id);
size_t dbt_response_invalid (char *buf, size_t cap,
                             enum dbt_invalid reason,
                             const char *detail); /* NULL: generic */
size_t dbt_response_empty (char *buf, size_t cap);
/* {"count": N, "rows": [ ... ]} — ROWS_JSON is a pre-rendered array
 * body (possibly empty) built by the storage layer. */
/* {"command": "curate", ...} result (phase 7.2). */
size_t dbt_response_curate (char *buf, size_t cap, long long dataset_id,
                            const char *dataset_hash, long total, long kept,
                            long dropped_quality, long dropped_dup,
                            long dropped_balance);
size_t dbt_response_select (char *buf, size_t cap,
                            const char *rows_json, long count);
/* {"command": "spec", "name": "lisp", ...} — embedded reference
 * standard (version dev): identity + scope of the document. */
size_t dbt_response_spec (char *buf, size_t cap, const char *name);

/* Append one field `"key": number` to a JSON object being built at
 * BUF (used by the status line in ops.c); returns the new length. */
size_t dbt_json_number (char *buf, size_t len, size_t cap,
                        const char *key, long long value);

#endif /* DBT_CONTRACT_H */

/* SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */

/*
 * curate.h — phase 7.2 curation of training_data (auto-training loop).
 *
 * One pass over the training rows, in id order, applying:
 *   1. quality filters  — content length bounds, the content must be a
 *      JSON object with numeric "input"/"output" arrays (the shape the
 *      trainer consumes), outputs not all identical, and a Shannon
 *      entropy floor to reject degenerate repetitions;
 *   2. semantic dedup   — a canonical form of (input, output) with the
 *      numbers rounded to ROUND significant digits, hashed with
 *      SHA-256: rows equal up to rounding collapse to the first one
 *      (lowest id), unlike the exact checksum of training_data;
 *   3. source balancing — at most MAX_PER_SOURCE rows per source scheme
 *      ("autolearn://..." -> "autolearn"), oldest first; 0 = unlimited.
 *
 * The selection is deterministic: the dataset hash is the SHA-256 of
 * the selected "id:checksum" lines in id order, so the same table
 * content + the same parameters always give the same hash.
 */

#ifndef DBT_CURATE_H
#define DBT_CURATE_H

#include <stdbool.h>
#include <stddef.h>

struct dbt_curate_params
  {
    long min_len;          /* content length bounds (bytes) */
    long max_len;
    long max_per_source;   /* 0 = unlimited */
    long round;            /* significant digits of the semantic form */
  };

/* One training_data row as seen by the curator.  The pointers are
 * valid only during the scan callback. */
struct dbt_scan_row
  {
    long long   id;
    const char *source_url;
    const char *content;
    const char *checksum;              /* 64 lowercase hex */
  };

struct dbt_curate_result
  {
    long total;              /* rows scanned */
    long kept;               /* rows selected */
    long dropped_quality;
    long dropped_dup;
    long dropped_balance;
    char dataset_hash[65];   /* SHA-256 hex of the selection */
    /* selected rows, id order: */
    long long *ids;
    char     (*checksums)[65];
    size_t    n;
  };

/* Pure curation pass over ROWS[0..N) (must be id-ascending).  Fills
 * OUT; the caller frees out->ids and out->checksums.  Never fails. */
void dbt_curate (const struct dbt_scan_row *rows, size_t n,
                 const struct dbt_curate_params *p,
                 struct dbt_curate_result *out);

/* Quality filter only (exposed for the unit tests). */
bool dbt_curate_quality_ok (const char *content, long min_len,
                            long max_len);

#endif /* DBT_CURATE_H */

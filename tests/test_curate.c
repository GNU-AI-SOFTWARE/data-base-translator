/* SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */

/* test_curate.c — phase 7.2 unit tests of the curation pass:
 * quality filters, semantic dedup (rounding), source balancing and
 * the reproducible dataset hash.  Pure code, no database. */

#include "../src/curate.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks_run = 0;
static int checks_failed = 0;

#define CHECK(cond)                                                     \
  do                                                                    \
    {                                                                   \
      checks_run++;                                                     \
      if (!(cond))                                                      \
        {                                                               \
          checks_failed++;                                              \
          printf ("test_curate: FAIL: %s (%s:%d)\n", #cond, __FILE__,   \
                  __LINE__);                                            \
        }                                                               \
    }                                                                   \
  while (0)

#define CHECK_STR(a, b)                                                 \
  do                                                                    \
    {                                                                   \
      checks_run++;                                                     \
      if (strcmp ((a), (b)) != 0)                                       \
        {                                                               \
          checks_failed++;                                              \
          printf ("test_curate: FAIL: \"%s\" != \"%s\" (%s:%d)\n",      \
                  (a), (b), __FILE__, __LINE__);                        \
        }                                                               \
    }                                                                   \
  while (0)

static char checksum_buf[65];

static const char *
fake_checksum (long long id)
{
  /* deterministic stand-in: 64 hex chars, unique per id */
  unsigned long long h = (unsigned long long) id * 2654435761ULL;

  for (int i = 0; i < 16; i++)
    {
      snprintf (checksum_buf + 4 * i, 5, "%04x", (unsigned) (h & 0xffff));
      h = h * 6364136223846793005ULL + 1442695040888963407ULL;
    }
  checksum_buf[64] = '\0';
  return checksum_buf;
}

static struct dbt_scan_row
mkrow (long long id, const char *url, const char *content)
{
  struct dbt_scan_row r;
  static char content_store[8][256];   /* per-call slots, see below */
  static int slot = 0;

  r.id = id;
  r.source_url = url;
  /* copy: callers reuse their buffer across rows */
  snprintf (content_store[slot], 256, "%s", content);
  r.content = content_store[slot];
  slot = (slot + 1) % 8;
  r.checksum = fake_checksum (id);
  return r;
}

static void
test_quality (void)
{
  struct dbt_curate_params p = { 16, 65536, 0, 4 };
  struct dbt_curate_result res;
  struct dbt_scan_row rows[4];

  rows[0] = mkrow (1, "autolearn://run-1",
                   "{\"input\": [0.1, 0.2], \"output\": [0.5, 0.6]}");
  /* too short */
  rows[1] = mkrow (2, "autolearn://run-2", "{\"input\": [1]}");
  /* not the trainer shape */
  rows[2] = mkrow (3, "web://x", "hello world, not json at all ....");
  /* degenerate: all outputs equal */
  rows[3] = mkrow (4, "autolearn://run-3",
                   "{\"input\": [0.1, 0.2], \"output\": [0.5, 0.5]}");

  dbt_curate (rows, 4, &p, &res);
  CHECK (res.total == 4);
  CHECK (res.kept == 1);
  CHECK (res.dropped_quality == 3);
  CHECK (res.ids[0] == 1);
  CHECK (res.n == 1);
  free (res.ids);
  free (res.checksums);
}

static void
test_semantic_dedup (void)
{
  struct dbt_curate_params p = { 8, 65536, 0, 4 };
  struct dbt_curate_result res;
  struct dbt_scan_row rows[3];

  /* same numbers at 4 significant digits -> same semantic hash */
  rows[0] = mkrow (1, "autolearn://run-1",
                   "{\"input\": [0.10001, 0.2], \"output\": [0.50001, 0.6]}");
  rows[1] = mkrow (2, "conversation://run-2",
                   "{\"input\": [0.10002, 0.2], \"output\": [0.50002, 0.6]}");
  /* genuinely different -> kept */
  rows[2] = mkrow (3, "autolearn://run-3",
                   "{\"input\": [0.9, 0.2], \"output\": [0.5, 0.7]}");

  dbt_curate (rows, 3, &p, &res);
  CHECK (res.kept == 2);
  CHECK (res.dropped_dup == 1);
  CHECK (res.ids[0] == 1);            /* lowest id wins */
  CHECK (res.ids[1] == 3);
  free (res.ids);
  free (res.checksums);
}

static void
test_balance (void)
{
  struct dbt_curate_params p = { 8, 65536, 2, 4 };
  struct dbt_curate_result res;
  struct dbt_scan_row rows[5];
  char content[128];

  for (int i = 0; i < 3; i++)
    {
      snprintf (content, sizeof content,
                "{\"input\": [0.%d, 0.2], \"output\": [0.5, 0.%d]}",
                i + 1, i + 1);
      rows[i] = mkrow (i + 1, "autolearn://run-x", content);
    }
  for (int i = 3; i < 5; i++)
    {
      snprintf (content, sizeof content,
                "{\"input\": [0.%d, 0.3], \"output\": [0.6, 0.%d]}",
                i, i);
      rows[i] = mkrow (i + 1, "web://example.org/page", content);
    }

  dbt_curate (rows, 5, &p, &res);
  /* autolearn capped at 2, web capped at 2 */
  CHECK (res.kept == 4);
  CHECK (res.dropped_balance == 1);
  CHECK (res.ids[0] == 1 && res.ids[1] == 2);   /* oldest first */
  CHECK (res.ids[2] == 4 && res.ids[3] == 5);
  free (res.ids);
  free (res.checksums);
}

static void
test_reproducible_hash (void)
{
  struct dbt_curate_params p = { 8, 65536, 0, 4 };
  struct dbt_curate_result a, b;
  struct dbt_scan_row rows[2];

  rows[0] = mkrow (1, "autolearn://run-1",
                   "{\"input\": [0.1, 0.2], \"output\": [0.5, 0.6]}");
  rows[1] = mkrow (2, "web://x", "{\"input\": [0.3], \"output\": [0.7, 0.8]}");

  dbt_curate (rows, 2, &p, &a);
  dbt_curate (rows, 2, &p, &b);
  CHECK_STR (a.dataset_hash, b.dataset_hash);   /* deterministic */
  CHECK (a.kept == 2);
  CHECK (strlen (a.dataset_hash) == 64);

  /* a different selection -> a different hash */
  dbt_curate (rows, 1, &p, &b);
  CHECK (strcmp (a.dataset_hash, b.dataset_hash) != 0);
  free (a.ids);
  free (a.checksums);
  free (b.ids);
  free (b.checksums);
}

int
main (void)
{
  test_quality ();
  test_semantic_dedup ();
  test_balance ();
  test_reproducible_hash ();
  printf ("test_curate: %d checks, %d failures\n", checks_run,
          checks_failed);
  return checks_failed > 0 ? EXIT_FAILURE : EXIT_SUCCESS;
}

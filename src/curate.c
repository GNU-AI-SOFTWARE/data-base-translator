/* SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */

/*
 * curate.c — phase 7.2: quality filters, semantic dedup, source
 * balancing and the reproducible dataset hash.  Pure code: no I/O,
 * no allocation failure paths that matter (the scan is bounded by the
 * table size; on OOM the row is dropped and counted as quality).
 */

#include "curate.h"
#include "sha256.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------------
 *  Minimal JSON reader for the trainer content shape:
 *    { "input": [num, ...], "output": [num, ...], ... }
 * ------------------------------------------------------------------- */

struct mini
  {
    const char *s;
    size_t pos;
    size_t len;
    int depth;          /* recursion guard of m_skip_value (see below) */
  };

/* m_skip_value recurses on nested objects/arrays; the depth cap keeps
 * the stack safe on every build (no tail-call guarantee at -O0), so a
 * hostile content of deeply nested brackets is rejected as invalid
 * instead of overflowing the stack.  No legitimate trainer content
 * nests anywhere near this. */
#define M_MAX_DEPTH 512

static void m_ws (struct mini *m)
{
  while (m->pos < m->len && isspace ((unsigned char) m->s[m->pos]))
    m->pos++;
}

static int m_peek (struct mini *m)
{
  return m->pos < m->len ? (unsigned char) m->s[m->pos] : -1;
}

static int m_next (struct mini *m)
{
  return m->pos < m->len ? (unsigned char) m->s[m->pos++] : -1;
}

/* Parse a JSON string into OUT (NUL-terminated), returns false on
 * malformed input. */
static bool m_string (struct mini *m, char *out, size_t cap, size_t *outlen)
{
  if (m_next (m) != '"')
    return false;
  size_t n = 0;
  while (m->pos < m->len)
    {
      int c = m_next (m);
      if (c == '"')
        {
          if (outlen)
            *outlen = n;
          if (out && n < cap)
            out[n] = '\0';
          else if (out)
            out[cap - 1] = '\0';
          return true;
        }
      if (c == '\\')
        {
          int e = m_next (m);
          if (e == -1)
            return false;
          c = e == 'n' ? '\n' : e == 't' ? '\t' : e;
        }
      if (out && n + 1 < cap)
        out[n++] = (char) c;
      else if (out)
        n++;
    }
  return false;
}

static bool m_number (struct mini *m, double *v)
{
  size_t start = m->pos;
  if (m_peek (m) == '-')
    m->pos++;
  while (m->pos < m->len
         && (isdigit ((unsigned char) m->s[m->pos]) || m->s[m->pos] == '.'
             || m->s[m->pos] == 'e' || m->s[m->pos] == 'E'
             || m->s[m->pos] == '+' || m->s[m->pos] == '-'))
    m->pos++;
  if (m->pos == start)
    return false;
  char buf[64];
  size_t n = m->pos - start;
  if (n >= sizeof buf)
    return false;
  memcpy (buf, m->s + start, n);
  buf[n] = '\0';
  *v = strtod (buf, NULL);
  return true;
}

static bool m_skip_value (struct mini *m)
{
  m_ws (m);
  int c = m_peek (m);
  if (c == '"')
    return m_string (m, NULL, 0, NULL);
  if (c == '{' || c == '[')
    {
      if (m->depth >= M_MAX_DEPTH)
        return false;         /* nesting too deep: invalid content */
      m->depth++;
      bool ok;
      if (c == '{')
        {
          m->pos++;
          m_ws (m);
          if (m_peek (m) == '}')
            {
              m->pos++;
              ok = true;
            }
          else
            for (;;)
              {
                m_ws (m);
                if (!m_string (m, NULL, 0, NULL))
                  { ok = false; break; }
                m_ws (m);
                if (m_next (m) != ':')
                  { ok = false; break; }
                if (!m_skip_value (m))
                  { ok = false; break; }
                m_ws (m);
                int d = m_next (m);
                if (d == ',')
                  continue;
                ok = d == '}';
                break;
              }
        }
      else
        {
          m->pos++;
          m_ws (m);
          if (m_peek (m) == ']')
            {
              m->pos++;
              ok = true;
            }
          else
            for (;;)
              {
                if (!m_skip_value (m))
                  { ok = false; break; }
                m_ws (m);
                int d = m_next (m);
                if (d == ',')
                  continue;
                ok = d == ']';
                break;
              }
        }
      m->depth--;
      return ok;
    }
  /* number / true / false / null */
  while (m->pos < m->len
         && !isspace ((unsigned char) m->s[m->pos])
         && m->s[m->pos] != ',' && m->s[m->pos] != '}' && m->s[m->pos] != ']')
    m->pos++;
  return m->pos > 0;
}

/* Parse a JSON array of finite numbers into a dynamic array. */
static bool m_num_array (struct mini *m, double **out, size_t *n_out)
{
  double *v = NULL;
  size_t n = 0, cap = 0;

  m_ws (m);
  if (m_next (m) != '[')
    return false;
  m_ws (m);
  if (m_peek (m) == ']')
    {
      m->pos++;
      free (v);
      return false;               /* empty array: not trainable */
    }
  for (;;)
    {
      double d;
      m_ws (m);
      if (!m_number (m, &d) || !isfinite (d))
        {
          free (v);
          return false;
        }
      if (n == cap)
        {
          cap = cap ? cap * 2 : 8;
          double *nv = realloc (v, cap * sizeof *nv);
          if (!nv)
            {
              free (v);
              return false;
            }
          v = nv;
        }
      v[n++] = d;
      m_ws (m);
      int c = m_next (m);
      if (c == ',')
        continue;
      if (c == ']')
        break;
      free (v);
      return false;
    }
  *out = v;
  *n_out = n;
  return true;
}

/* Validate the trainer shape and extract input/output arrays. */
static bool parse_content (const char *content, double **in, size_t *n_in,
                           double **out, size_t *n_out)
{
  struct mini m = { content, 0, strlen (content), 0 };

  *in = *out = NULL;
  *n_in = *n_out = 0;
  m_ws (&m);
  if (m_next (&m) != '{')
    return false;
  m_ws (&m);
  if (m_peek (&m) == '}')
    return false;
  for (;;)
    {
      char key[32];
      size_t kl = 0;

      m_ws (&m);
      if (!m_string (&m, key, sizeof key, &kl))
        return false;
      m_ws (&m);
      if (m_next (&m) != ':')
        return false;
      if (strcmp (key, "input") == 0)
        {
          if (!m_num_array (&m, in, n_in))
            return false;
        }
      else if (strcmp (key, "output") == 0)
        {
          if (!m_num_array (&m, out, n_out))
            return false;
        }
      else if (!m_skip_value (&m))
        return false;
      m_ws (&m);
      int c = m_next (&m);
      if (c == ',')
        continue;
      if (c != '}')
        return false;
      break;
    }
  m_ws (&m);
  if (m.pos != m.len || *in == NULL || *out == NULL)
    return false;
  return true;
}

/* Shannon entropy in bits per byte of the content. */
static double shannon (const char *s, size_t n)
{
  size_t freq[256] = { 0 };

  for (size_t i = 0; i < n; i++)
    freq[(unsigned char) s[i]]++;
  double h = 0.0;

  for (int i = 0; i < 256; i++)
    if (freq[i])
      {
        double p = (double) freq[i] / (double) n;
        h -= p * log2 (p);
      }
  return h;
}

bool dbt_curate_quality_ok (const char *content, long min_len, long max_len)
{
  double *in = NULL, *out = NULL;
  size_t n_in = 0, n_out = 0;
  bool ok = false;
  size_t len = strlen (content);

  if ((long) len < min_len || (long) len > max_len)
    return false;
  if (!parse_content (content, &in, &n_in, &out, &n_out))
    return false;
  /* degenerate row: every output identical */
  bool all_eq = true;

  for (size_t i = 1; i < n_out; i++)
    if (out[i] != out[0])
      all_eq = false;
  if (all_eq && n_out > 1)
    goto done;
  /* degenerate repetition: near-constant content */
  if (shannon (content, len) < 1.0)
    goto done;
  ok = true;
done:
  free (in);
  free (out);
  return ok;
}

/* ---------------------------------------------------------------------
 *  Semantic checksum: canonical "i:v,v|o:v,v" with ROUND significant
 *  digits, hashed.  Two rows equal up to rounding share the hash.
 * ------------------------------------------------------------------- */

static void semantic_hash (const char *content, long round,
                           char out[65])
{
  double *in = NULL, *outv = NULL;
  size_t n_in = 0, n_out = 0;
  char canon[8192];
  size_t off = 0;

  canon[0] = '\0';
  if (parse_content (content, &in, &n_in, &outv, &n_out))
    {
      off += (size_t) snprintf (canon + off, sizeof canon - off, "i:");
      for (size_t i = 0; i < n_in && off < sizeof canon - 32; i++)
        off += (size_t) snprintf (canon + off, sizeof canon - off,
                                  "%s%.*g", i ? "," : "", (int) round,
                                  in[i]);
      off += (size_t) snprintf (canon + off, sizeof canon - off, "|o:");
      for (size_t i = 0; i < n_out && off < sizeof canon - 32; i++)
        off += (size_t) snprintf (canon + off, sizeof canon - off,
                                  "%s%.*g", i ? "," : "", (int) round,
                                  outv[i]);
    }
  free (in);
  free (outv);
  dbt_sha256_hex (canon, strlen (canon), out);
}

/* ---------------------------------------------------------------------
 *  Tiny open-addressing set of 64-char hex strings.
 * ------------------------------------------------------------------- */

struct hset
  {
    char (*keys)[65];
    size_t cap;                  /* power of two */
    size_t n;
  };

static bool hset_init (struct hset *h, size_t expect)
{
  size_t cap = 16;

  while (cap < expect * 2)
    cap *= 2;
  h->keys = calloc (cap, 65);
  h->cap = cap;
  h->n = 0;
  return h->keys != NULL;
}

/* Insert KEY into the set.  A full table leaves the key out (the
 * load factor is kept below 1/2 by hset_init, so this cannot happen
 * in practice); a key already present is left as it is. */
/* constant-time equality for the 65-byte (64 hex + NUL) keys */
static int ct_key_eq (const char a[65], const char b[65])
{
  volatile unsigned char d = 0;
  for (int k = 0; k < 65; k++)
    d |= (unsigned char) a[k] ^ (unsigned char) b[k];
  return d == 0;
}

static void
hset_add (struct hset *h, const char key[65])
{
  if (h->n * 2 >= h->cap)
    return;                     /* full: drop (cannot happen) */
  /* hash the hex string itself */
  unsigned long hh = 1469598103934665603UL;

  for (int k = 0; k < 64; k++)
    hh = (hh ^ (unsigned char) key[k]) * 1099511628211UL;
  size_t slot = (size_t) (hh & (h->cap - 1));

  while (h->keys[slot][0] != '\0')
    {
      if (ct_key_eq (h->keys[slot], key))
        return;                 /* already present */
      slot = (slot + 1) & (h->cap - 1);
    }
  memcpy (h->keys[slot], key, 65);
  h->n++;
}

static bool hset_has (struct hset *h, const char key[65])
{
  unsigned long hh = 1469598103934665603UL;

  for (int k = 0; k < 64; k++)
    hh = (hh ^ (unsigned char) key[k]) * 1099511628211UL;
  size_t slot = (size_t) (hh & (h->cap - 1));

  while (h->keys[slot][0] != '\0')
    {
      if (ct_key_eq (h->keys[slot], key))
        return true;
      slot = (slot + 1) & (h->cap - 1);
    }
  return false;
}

/* ---------------------------------------------------------------------
 *  Per-source-scheme counters (few distinct schemes in practice).
 * ------------------------------------------------------------------- */

struct src_count
  {
    char scheme[64];
    long count;
  };

static const char *scheme_of (const char *url, char *buf, size_t cap)
{
  const char *sep = strstr (url, "://");
  size_t n = sep ? (size_t) (sep - url) : strlen (url);

  if (n >= cap)
    n = cap - 1;
  memcpy (buf, url, n);
  buf[n] = '\0';
  return buf;
}

void dbt_curate (const struct dbt_scan_row *rows, size_t n,
                 const struct dbt_curate_params *p,
                 struct dbt_curate_result *out)
{
  struct hset seen;
  struct src_count *srcs = NULL;
  size_t n_srcs = 0, src_cap = 0;
  struct dbt_sha256 dh;
  char line[96];

  memset (out, 0, sizeof *out);
  out->total = (long) n;
  if (!hset_init (&seen, n ? n : 1))
    {
      /* OOM: keep nothing, hash of the empty selection */
      dbt_sha256_hex ("", 0, out->dataset_hash);
      return;
    }
  out->ids = calloc (n ? n : 1, sizeof *out->ids);
  out->checksums = calloc (n ? n : 1, 65);
  if (!out->ids || !out->checksums)
    {
      free (out->ids);
      free (out->checksums);
      out->ids = NULL;
      out->checksums = NULL;
      free (seen.keys);
      dbt_sha256_hex ("", 0, out->dataset_hash);
      return;
    }

  dbt_sha256_init (&dh);
  for (size_t i = 0; i < n; i++)
    {
      const struct dbt_scan_row *r = &rows[i];
      char sem[65];
      char scheme[64];

      /* 1. quality */
      if (!dbt_curate_quality_ok (r->content, p->min_len, p->max_len))
        {
          out->dropped_quality++;
          continue;
        }
      /* 2. semantic dedup */
      semantic_hash (r->content, p->round, sem);
      if (hset_has (&seen, sem))
        {
          out->dropped_dup++;
          continue;
        }
      hset_add (&seen, sem);
      /* 3. source balancing */
      if (p->max_per_source > 0)
        {
          scheme_of (r->source_url, scheme, sizeof scheme);
          struct src_count *sc = NULL;

          for (size_t k = 0; k < n_srcs; k++)
            if (strcmp (srcs[k].scheme, scheme) == 0)
              sc = &srcs[k];
          if (sc == NULL)
            {
              if (n_srcs == src_cap)
                {
                  src_cap = src_cap ? src_cap * 2 : 8;
                  struct src_count *ns =
                    realloc (srcs, src_cap * sizeof *ns);
                  if (!ns)
                    {
                      out->dropped_balance++;
                      continue;
                    }
                  srcs = ns;
                }
              sc = &srcs[n_srcs++];
              memset (sc, 0, sizeof *sc);
              memcpy (sc->scheme, scheme, strlen (scheme));
            }
          if (sc->count >= p->max_per_source)
            {
              out->dropped_balance++;
              continue;
            }
          sc->count++;
        }
      /* selected: lowest id wins because the scan is id-ordered */
      out->ids[out->n] = r->id;
      memcpy (out->checksums[out->n], r->checksum, 65);
      out->n++;
      out->kept++;
      int w = snprintf (line, sizeof line, "%lld:%s\n", r->id,
                        r->checksum);
      /* snprintf returns the would-be length: clamp before hashing
         so a truncated line cannot make the hash read past it */
      if (w < 0)
        w = 0;
      if ((size_t) w >= sizeof line)
        w = (int) sizeof line - 1;
      dbt_sha256_update (&dh, line, (size_t) w);
    }
  unsigned char digest[32];

  dbt_sha256_final (&dh, digest);
  for (int i = 0; i < 32; i++)
    snprintf (out->dataset_hash + 2 * i, 3, "%02x", digest[i]);
  free (seen.keys);
  free (srcs);
}

/* SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */

/*
 * contract.c — The frozen JSON line contract of /db (PLAN.md 3.3).
 *
 * A hand written, allocation free, single pass JSON scanner.  Only
 * what the contract needs is accepted; everything else is a
 * readable "invalid" status, never a crash and never a guess.  The
 * discipline of the stack applies here: zero allocation in the hot
 * path — the caller provides the line, the scratch arena and the
 * request structure, all pre-allocated.
 */

/*
 * ---------------------------------------------------------------------
 *  DEVELOPER'S NOTE (Delannoy style)
 * ---------------------------------------------------------------------
 *  Role of this file: the frozen contract of /db.  Each line written
 *  to /db is a JSON instruction (insert/select/...) ; this file
 *  splits it into typed fields (F_STR/F_NUM/F_RAW/F_NULL) using
 *  an ARENA (scratch) whose size is that of the line: a decoded
 *  string can never overflow.
 *
 *  Two pitfalls fixed after audit:
 *    - parse_string() returns a pointer INTO THE ARENA, not into the
 *      line: reusing that pointer as an offset into sc.s was
 *      arithmetic between distinct objects (UB + OOB read) —
 *      the decoded string is used directly (sel_where_col) ;
 *    - the detail of an "invalid" response is client-controlled text:
 *      it is escaped (json_escape_into) before entering the
 *      response JSON, otherwise JSON injection.
 *  Integer fields (run_id, version, limit) require pure digits:
 *  "1.5" is rejected, not truncated.
 * ---------------------------------------------------------------------
 */
#include "contract.h"
#include "spec_data.h"
#include "scheme.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------------
 *  Reasons
 * ------------------------------------------------------------------- */

const char *
dbt_invalid_reason (enum dbt_invalid reason)
{
  switch (reason)
    {
    case DBT_INVALID_LINE:     return "line";
    case DBT_INVALID_JSON:     return "json";
    case DBT_INVALID_TABLE:   return "table";
    case DBT_INVALID_FIELD:   return "field";
    case DBT_INVALID_TYPE:    return "type";
    case DBT_INVALID_KEY:      return "key";
    case DBT_INVALID_CHECKSUM: return "checksum";
    case DBT_INVALID_TOOLONG: return "toolong";
    case DBT_INVALID_VALUE:   return "value";
    }
  return "line";
}

/* Copy an offending key into the request detail, bounded by the
 * contract's key limit: the detail is data for the caller's error
 * path, never a buffer hazard. */
static void
set_detail (struct dbt_request *req, const char *key)
{
  size_t n = strlen (key);

  if (n > DBT_MAX_KEY)
    n = DBT_MAX_KEY;
  memcpy (req->invalid_detail, key, n);
  req->invalid_detail[n] = '\0';
}

/* ---------------------------------------------------------------------
 *  Scanner state
 * ---------------------------------------------------------------------
 *  The scanner walks LINE by position.  Decoded strings and raw
 *  JSON spans are appended to the bump allocated SCRATCH arena,
 *  owned by the caller.  ERR remembers the first anomaly: the scan
 *  unwinds immediately, the caller gets ONE reason per line. */

struct scanner
  {
    const char *s;            /* the line */
    size_t      pos;
    size_t      len;
    char       *scratch;      /* arena base */
    size_t      scratch_cap;
    size_t      scratch_len;  /* bump cursor */
    int         err;          /* 0 ok, 1 JSON error, 2 arena full */
  };

static void
fail (struct scanner *sc, int err)
{
  if (sc->err == 0)
    sc->err = err;
}

/* Reserve N bytes in the arena.  The caller must set scratch_len to
 * the bytes actually used before the next reservation (reservations
 * are upper bounds, never left dangling). */
static char *
arena_take (struct scanner *sc, size_t n)
{
  char *p;

  if (sc->scratch_len + n > sc->scratch_cap)
    {
      fail (sc, 2);
      return NULL;
    }
  p = sc->scratch + sc->scratch_len;
  return p;
}

static void
skip_ws (struct scanner *sc)
{
  while (sc->pos < sc->len)
    {
      char c = sc->s[sc->pos];

      if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
        sc->pos++;
      else
        break;
    }
}

static int
peek (struct scanner *sc)
{
  return sc->pos < sc->len ? (unsigned char) sc->s[sc->pos] : -1;
}

static int
next (struct scanner *sc)
{
  return sc->pos < sc->len ? (unsigned char) sc->s[sc->pos++] : -1;
}

/* Length of one code point encoded as UTF-8. */
static size_t
utf8_len (unsigned long cp)
{
  if (cp < 0x80)
    return 1;
  if (cp < 0x800)
    return 2;
  if (cp < 0x10000)
    return 3;
  return 4;
}

/* Encode one code point as UTF-8 at OUT, advancing it. */
static void
put_utf8 (char **out, unsigned long cp)
{
  char *p = *out;

  if (cp < 0x80)
    p[0] = (char) cp;
  else if (cp < 0x800)
    {
      p[0] = (char) (0xC0 | (cp >> 6));
      p[1] = (char) (0x80 | (cp & 0x3F));
    }
  else if (cp < 0x10000)
    {
      p[0] = (char) (0xE0 | (cp >> 12));
      p[1] = (char) (0x80 | ((cp >> 6) & 0x3F));
      p[2] = (char) (0x80 | (cp & 0x3F));
    }
  else
    {
      p[0] = (char) (0xF0 | (cp >> 18));
      p[1] = (char) (0x80 | ((cp >> 12) & 0x3F));
      p[2] = (char) (0x80 | ((cp >> 6) & 0x3F));
      p[3] = (char) (0x80 | (cp & 0x3F));
    }
  *out = p + utf8_len (cp);
}

/* Read exactly 4 hex digits (after \u).  Returns the code point, or
 * (unsigned long) -1 on error. */
static unsigned long
read_hex4 (struct scanner *sc)
{
  unsigned long cp = 0;

  for (int i = 0; i < 4; i++)
    {
      int c = next (sc);
      int v;

      if (c >= '0' && c <= '9') v = c - '0';
      else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
      else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
      else
        {
          fail (sc, 1);
          return (unsigned long) -1;
        }
      cp = cp * 16 + (unsigned long) v;
    }
  return cp;
}

/* ---------------------------------------------------------------------
 *  parse_string — decode a JSON string into the arena.
 *
 *  The decoded form is never longer than the encoded form, so the
 *  whole remaining span is reserved once, then the reservation is
 *  trimmed to the bytes actually produced: at most one reservation
 *  is live at a time, and (decoded so far) + (reservation) never
 *  exceeds the line itself — the arena is sized with the line.
 * ------------------------------------------------------------------- */

static const char *
parse_string (struct scanner *sc, size_t *len_out)
{
  size_t base = sc->scratch_len;
  char *start;
  char *out;

  if (next (sc) != '"')
    {
      fail (sc, 1);
      return NULL;
    }
  start = arena_take (sc, sc->len - sc->pos + 1);
  if (start == NULL)
    return NULL;
  out = start;

  for (;;)
    {
      int c = peek (sc);

      if (c < 0)
        {
          fail (sc, 1);                   /* unterminated string */
          return NULL;
        }
      if (c < 0x20)
        {
          fail (sc, 1);                   /* raw control character */
          return NULL;
        }
      if (c == '"')
        {
          sc->pos++;
          *out = '\0';
          sc->scratch_len = base + (size_t) (out - start) + 1;
          if (len_out)
            *len_out = (size_t) (out - start);
          return start;
        }
      if (c == '\\')
        {
          sc->pos++;
          int e = next (sc);

          switch (e)
            {
            case '"':  *out++ = '"';  break;
            case '\\': *out++ = '\\'; break;
            case '/':  *out++ = '/';  break;
            case 'b':  *out++ = '\b'; break;
            case 'f':  *out++ = '\f'; break;
            case 'n':  *out++ = '\n'; break;
            case 'r':  *out++ = '\r'; break;
            case 't':  *out++ = '\t'; break;
            case 'u':
              {
                unsigned long cp = read_hex4 (sc);

                if (sc->err)
                  return NULL;
                /* Surrogate pair \uD8xx\uDCxx, per JSON. */
                if (cp >= 0xD800 && cp <= 0xDBFF
                    && sc->pos + 1 < sc->len
                    && sc->s[sc->pos] == '\\'
                    && sc->s[sc->pos + 1] == 'u')
                  {
                    unsigned long lo;

                    sc->pos += 2;
                    lo = read_hex4 (sc);
                    if (sc->err)
                      return NULL;
                    if (lo >= 0xDC00 && lo <= 0xDFFF)
                      cp = 0x10000
                           + ((cp - 0xD800) << 10)
                           + (lo - 0xDC00);
                    else
                      {
                        fail (sc, 1);
                        return NULL;
                      }
                  }
                /* A lone surrogate is passed as its code point:
                 * the contract is faithful, not a validator. */
                put_utf8 (&out, cp);
                break;
              }
            default:
              fail (sc, 1);
              return NULL;
            }
          continue;
        }
      *out++ = (char) c;
      sc->pos++;
    }
}

/* ---------------------------------------------------------------------
 *  skip_value — walk one JSON value without decoding it; the span
 *  [start, end) lies inside the LINE.  Used for raw jsonb fields:
 *  the server parses them, we carry them verbatim.
 * ------------------------------------------------------------------- */

static int
skip_value (struct scanner *sc, size_t *start_out, size_t *end_out)
{
  size_t start = sc->pos;
  int c = peek (sc);

  if (c == '"')
    {
      size_t ignored;

      if (parse_string (sc, &ignored) == NULL)
        return -1;                        /* arena scratchpad only */
      *start_out = start;
      *end_out = sc->pos;
      return 0;
    }

  if (c == '{' || c == '[')
    {
      int depth = 0;

      while (sc->pos < sc->len)
        {
          int d = peek (sc);

          if (d == '"')
            {
              size_t ignored;

              if (parse_string (sc, &ignored) == NULL)
                return -1;
              continue;
            }
          sc->pos++;
          if (d == '{' || d == '[')
            depth++;
          else if (d == '}' || d == ']')
            {
              depth--;
              if (depth == 0)
                {
                  *start_out = start;
                  *end_out = sc->pos;
                  return 0;
                }
              if (depth < 0)
                {
                  fail (sc, 1);
                  return -1;
                }
            }
        }
      fail (sc, 1);                       /* unbalanced */
      return -1;
    }

  /* Literals and numbers. */
  if (c == 't' && sc->len - sc->pos >= 4
      && memcmp (sc->s + sc->pos, "true", 4) == 0)
    {
      sc->pos += 4;
      *start_out = start;
      *end_out = sc->pos;
      return 0;
    }
  if (c == 'f' && sc->len - sc->pos >= 5
      && memcmp (sc->s + sc->pos, "false", 5) == 0)
    {
      sc->pos += 5;
      *start_out = start;
      *end_out = sc->pos;
      return 0;
    }
  if (c == 'n' && sc->len - sc->pos >= 4
      && memcmp (sc->s + sc->pos, "null", 4) == 0)
    {
      sc->pos += 4;
      *start_out = start;
      *end_out = sc->pos;
      return 0;
    }
  if (c == '-' || (c >= '0' && c <= '9'))
    {
      sc->pos++;                          /* sign or first digit */
      for (;;)
        {
          int d = peek (sc);

          if ((d >= '0' && d <= '9') || d == '.' || d == 'e'
              || d == 'E' || d == '+' || d == '-')
            sc->pos++;
          else
            break;
        }
      *start_out = start;
      *end_out = sc->pos;
      return 0;
    }

  fail (sc, 1);
  return -1;
}

/* Copy the span [start, end) of the LINE into the arena, verbatim
 * and NUL terminated: the raw text handed to the server for the
 * jsonb columns. */
static const char *
copy_raw (struct scanner *sc, size_t start, size_t end)
{
  char *p = arena_take (sc, end - start + 1);

  if (p == NULL)
    return NULL;
  memcpy (p, sc->s + start, end - start);
  p[end - start] = '\0';
  sc->scratch_len += end - start + 1;
  return p;
}

/* ---------------------------------------------------------------------
 *  Generic row field
 * ------------------------------------------------------------------- */

enum field_type
  {
    F_STR,      /* decoded string in the arena */
    F_NUM,      /* number span, NUL terminated in the arena */
    F_NULL,     /* JSON null */
    F_RAW,      /* object or array, verbatim span in the arena */
    F_BOOL,     /* true or false */
  };

struct field
  {
    char           key[DBT_MAX_KEY + 1];
    enum field_type type;
    const char    *str;     /* F_STR: decoded, NUL terminated */
    size_t         str_len;
    const char    *num;     /* F_NUM: NUL terminated span */
    const char    *raw;     /* F_RAW: verbatim, NUL terminated */
    bool           boolean;
  };

/* ---------------------------------------------------------------------
 *  Span helpers (spans are NUL terminated in the arena)
 * ------------------------------------------------------------------- */

/* A pure integer: optional '-', then digits only. */
static bool
span_is_integer (const char *s)
{
  if (*s == '\0')
    return false;
  if (*s == '-')
    s++;
  if (*s == '\0')
    return false;
  for (; *s != '\0'; s++)
    if (*s < '0' || *s > '9')
      return false;
  return true;
}

/* Range-checked integer conversion: a digits-only span beyond the
 * int8 range (e.g. 99999999999999999999) is refused, not silently
 * saturated by strtoll — the server columns are int8, and a
 * saturated value would be a lie (phase 9.2 audit A4). */
static bool
span_to_integer (const char *s, long long *out)
{
  char *end;
  long long v;

  if (!span_is_integer (s))
    return false;
  errno = 0;
  v = strtoll (s, &end, 10);
  if (errno == ERANGE || *end != '\0')
    return false;
  *out = v;
  return true;
}

/* A JSON number that is a non-negative integer, exactly as the
 * Scheme reader's s_num_int reads it: 1e3 is 1000, not 1 (the two
 * syntaxes must agree on the value of a curation parameter — the
 * atol() once used here stopped at the 'e' and read 1).  Rejects
 * non-numbers, fractions, negatives, NaN/inf and out-of-range
 * magnitudes. */
static bool
span_to_nonneg_long (const char *s, long *out)
{
  char *end;
  double d = strtod (s, &end);

  if (end == s || *end != '\0')
    return false;
  if (!(d >= 0.0 && d < 9.0e18))     /* also rejects NaN and inf */
    return false;
  if (d != (double) (long) d)
    return false;
  *out = (long) d;
  return true;
}

/* checksum: exactly 64 characters, all lowercase hex. */
static bool
span_is_checksum (const char *s)
{
  size_t n = strlen (s);

  if (n != 64)
    return false;
  for (size_t i = 0; i < n; i++)
    {
      char c = s[i];

      if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
        return false;
    }
  return true;
}

/* ---------------------------------------------------------------------
 *  Row object scan: fills FIELDS[0..*nfields).
 * ------------------------------------------------------------------- */

static int
parse_row_fields (struct scanner *sc, struct dbt_request *req,
                  struct field *fields, int *nfields)
{
  *nfields = 0;
  skip_ws (sc);
  if (next (sc) != '{')
    {
      fail (sc, 1);
      return -1;
    }
  skip_ws (sc);
  if (peek (sc) == '}')                   /* empty object: legal */
    {
      sc->pos++;
      return 0;
    }
  for (;;)
    {
      const char *key;
      size_t keylen = 0;
      struct field *f;

      skip_ws (sc);
      key = parse_string (sc, &keylen);
      if (key == NULL)
        return -1;

      if (*nfields >= DBT_MAX_FIELDS)
        {
          fail (sc, 1);
          return -1;
        }
      f = &fields[(*nfields)++];
      memset (f, 0, sizeof *f);

      /* A key longer than the contract's limit can only be an
       * unknown key: reported as such, truncated for the detail. */
      if (keylen > DBT_MAX_KEY)
        {
          req->invalid = DBT_INVALID_KEY;
          set_detail (req, key);
          return -1;
        }
      memcpy (f->key, key, keylen);
      f->key[keylen] = '\0';

      skip_ws (sc);
      if (next (sc) != ':')
        {
          fail (sc, 1);
          return -1;
        }
      skip_ws (sc);

      {
        int c = peek (sc);

        if (c == '"')
          {
            f->type = F_STR;
            f->str = parse_string (sc, &f->str_len);
            if (f->str == NULL)
              return -1;
          }
        else if (c == '{' || c == '[')
          {
            size_t s0, e0;

            f->type = F_RAW;
            if (skip_value (sc, &s0, &e0) < 0)
              return -1;
            f->raw = copy_raw (sc, s0, e0);
            if (f->raw == NULL)
              return -1;
          }
        else
          {
            size_t s0, e0;

            if (skip_value (sc, &s0, &e0) < 0)
              return -1;
            if (e0 - s0 == 4 && memcmp (sc->s + s0, "null", 4) == 0)
              f->type = F_NULL;
            else if (e0 - s0 == 4 && memcmp (sc->s + s0, "true", 4) == 0)
              {
                f->type = F_BOOL;
                f->boolean = true;
              }
            else if (e0 - s0 == 5 && memcmp (sc->s + s0, "false", 5) == 0)
              {
                f->type = F_BOOL;
                f->boolean = false;
              }
            else if (sc->s[s0] == '-' || (sc->s[s0] >= '0'
                                          && sc->s[s0] <= '9'))
              {
                f->type = F_NUM;
                f->num = copy_raw (sc, s0, e0);
                if (f->num == NULL)
                  return -1;
              }
            else
              {
                fail (sc, 1);
                return -1;
              }
          }
      }

      skip_ws (sc);
      {
        int c2 = next (sc);

        if (c2 == ',')
          continue;
        if (c2 == '}')
          return 0;
        fail (sc, 1);
        return -1;
      }
    }
}

/* ---------------------------------------------------------------------
 *  Field lookup used by the per table bindings.
 * ------------------------------------------------------------------- */

static const struct field *
find (const struct field *fields, int nfields, const char *key)
{
  for (int i = 0; i < nfields; i++)
    if (strcmp (fields[i].key, key) == 0)
      return &fields[i];
  return NULL;
}

/* Refuse any row key outside the frozen whitelist KNOWN (NULL
 * terminated): the contract is frozen, a typo must never silently
 * drop a field (PLAN.md section 3.3). */
static int
reject_unknown (const struct field *fields, int nfields,
                struct dbt_request *req, const char *const *known)
{
  for (int i = 0; i < nfields; i++)
    {
      bool ok = false;

      for (int j = 0; known[j] != NULL && !ok; j++)
        if (strcmp (fields[i].key, known[j]) == 0)
          ok = true;
      if (!ok)
        {
          req->invalid = DBT_INVALID_KEY;
          set_detail (req, fields[i].key);
          return -1;
        }
    }
  return 0;
}

/* Every binding failure sets the reason AND the offending key, so
 * the caller learns exactly what to fix in its next line. */

static int
bind_incidents (const struct field *fields, int nfields,
                struct dbt_request *req)
{
  const struct field *rid = find (fields, nfields, "run_id");
  const struct field *iid = find (fields, nfields, "instance_id");
  const struct field *k = find (fields, nfields, "kind");
  struct dbt_row_incident *r = &req->row.incidents;

  if (rid == NULL || rid->type != F_NUM)
    {
      req->invalid = rid == NULL ? DBT_INVALID_FIELD : DBT_INVALID_TYPE;
      set_detail (req, "run_id");
      return -1;
    }
  if (!span_to_integer (rid->num, &r->run_id))
    {
      req->invalid = DBT_INVALID_TYPE;
      set_detail (req, "run_id");
      return -1;
    }
  if (iid != NULL && iid->type == F_NUM)
    {
      r->has_instance_id = true;
      if (!span_to_integer (iid->num, &r->instance_id))
        {
          req->invalid = DBT_INVALID_TYPE;
          set_detail (req, "instance_id");
          return -1;
        }
    }
  else
    {
      r->has_instance_id = false;
      r->instance_id = 0;
    }
  if (k == NULL || k->type != F_STR)
    {
      req->invalid = k == NULL ? DBT_INVALID_FIELD : DBT_INVALID_TYPE;
      set_detail (req, "kind");
      return -1;
    }
  r->kind = k->str;
  return 0;
}

/* ingest_jobs (phase B3): one journal row per source and per run. */
static int
bind_ingest (const struct field *fields, int nfields,
             struct dbt_request *req)
{
  const struct field *u = find (fields, nfields, "source_url");
  const struct field *s = find (fields, nfields, "status");
  const struct field *n = find (fields, nfields, "records_added");
  struct dbt_row_ingest *r = &req->row.ingest;

  if (u == NULL || u->type != F_STR)
    {
      req->invalid = u == NULL ? DBT_INVALID_FIELD : DBT_INVALID_TYPE;
      set_detail (req, "source_url");
      return -1;
    }
  r->source_url = u->str;
  if (s == NULL || s->type != F_STR)
    {
      req->invalid = s == NULL ? DBT_INVALID_FIELD : DBT_INVALID_TYPE;
      set_detail (req, "status");
      return -1;
    }
  if (strcmp (s->str, "ok") != 0 && strcmp (s->str, "skipped") != 0
      && strcmp (s->str, "duplicate") != 0 && strcmp (s->str, "error") != 0)
    {
      req->invalid = DBT_INVALID_VALUE;
      set_detail (req, "status");
      return -1;
    }
  r->status = s->str;
  if (n == NULL || n->type != F_NUM)
    {
      req->invalid = n == NULL ? DBT_INVALID_FIELD : DBT_INVALID_TYPE;
      set_detail (req, "records_added");
      return -1;
    }
  /* Phase 9.2 audit (A9): a pure integer is required — strtol alone
   * would silently truncate "1.5" to 1. */
  {
    long long v;

    if (!span_to_integer (n->num, &v) || v < 0 || v > 2147483647LL)
      {
        req->invalid = span_is_integer (n->num) ? DBT_INVALID_VALUE
                                                  : DBT_INVALID_TYPE;
        set_detail (req, "records_added");
        return -1;
      }
    r->records_added = (long) v;
  }

  /* Unknown keys are refused, as for every frozen table. */
  {
    static const char *const known[] =
      { "source_url", "status", "records_added", NULL };

    return reject_unknown (fields, nfields, req, known);
  }
}

/* aggregator_state (phase A4): learned aggregation weights. */
static int
bind_aggregator (const struct field *fields, int nfields,
                 struct dbt_request *req)
{
  const struct field *t = find (fields, nfields, "topology");
  const struct field *w = find (fields, nfields, "weight");
  const struct field *v = find (fields, nfields, "version");
  struct dbt_row_aggregator *r = &req->row.aggregator;

  if (t == NULL || t->type != F_STR)
    {
      req->invalid = t == NULL ? DBT_INVALID_FIELD : DBT_INVALID_TYPE;
      set_detail (req, "topology");
      return -1;
    }
  r->topology = t->str;
  if (w == NULL || w->type != F_NUM)
    {
      req->invalid = w == NULL ? DBT_INVALID_FIELD : DBT_INVALID_TYPE;
      set_detail (req, "weight");
      return -1;
    }
  r->weight = strtod (w->num, NULL);
  /* Phase 9.2 audit (A10): a non-finite double (1e999 -> inf, or a
   * NaN literal) is refused as a value, never stored. */
  if (!isfinite (r->weight))
    {
      req->invalid = DBT_INVALID_VALUE;
      set_detail (req, "weight");
      return -1;
    }
  if (v == NULL || v->type != F_NUM)
    {
      req->invalid = v == NULL ? DBT_INVALID_FIELD : DBT_INVALID_TYPE;
      set_detail (req, "version");
      return -1;
    }
  long long ver;

  if (!span_to_integer (v->num, &ver) || ver < 1 || ver > 1000000000LL)
    {
      req->invalid = DBT_INVALID_VALUE;
      set_detail (req, "version");
      return -1;
    }
  r->version = (int) ver;
  {
    static const char *const known[] =
      { "topology", "weight", "version", NULL };

    return reject_unknown (fields, nfields, req, known);
  }
}

/* feedback (phase B4): one user rating on an answer. */
static int
bind_feedback (const struct field *fields, int nfields,
               struct dbt_request *req)
{
  const struct field *p = find (fields, nfields, "prompt");
  const struct field *r = find (fields, nfields, "response");
  const struct field *g = find (fields, nfields, "rating");
  const struct field *u = find (fields, nfields, "source_url");
  struct dbt_row_feedback *row = &req->row.feedback;

  if (p == NULL || p->type != F_STR)
    {
      req->invalid = p == NULL ? DBT_INVALID_FIELD : DBT_INVALID_TYPE;
      set_detail (req, "prompt");
      return -1;
    }
  row->prompt = p->str;
  if (r == NULL || r->type != F_STR)
    {
      req->invalid = r == NULL ? DBT_INVALID_FIELD : DBT_INVALID_TYPE;
      set_detail (req, "response");
      return -1;
    }
  row->response = r->str;
  if (g == NULL || g->type != F_STR)
    {
      req->invalid = g == NULL ? DBT_INVALID_FIELD : DBT_INVALID_TYPE;
      set_detail (req, "rating");
      return -1;
    }
  if (strcmp (g->str, "good") != 0 && strcmp (g->str, "bad") != 0)
    {
      req->invalid = DBT_INVALID_VALUE;
      set_detail (req, "rating");
      return -1;
    }
  row->rating = g->str;
  row->source_url = (u != NULL && u->type == F_STR) ? u->str : NULL;

  {
    static const char *const known[] =
      { "prompt", "response", "rating", "source_url", NULL };

    return reject_unknown (fields, nfields, req, known);
  }
}

/* models (phase B4): one versioned serialized .nn model. */
static int
bind_model (const struct field *fields, int nfields,
            struct dbt_request *req)
{
  const struct field *n = find (fields, nfields, "name");
  const struct field *v = find (fields, nfields, "version");
  const struct field *p = find (fields, nfields, "payload");
  struct dbt_row_model *r = &req->row.model;

  if (n == NULL || n->type != F_STR)
    {
      req->invalid = n == NULL ? DBT_INVALID_FIELD : DBT_INVALID_TYPE;
      set_detail (req, "name");
      return -1;
    }
  r->name = n->str;
  if (v == NULL || v->type != F_NUM)
    {
      req->invalid = v == NULL ? DBT_INVALID_FIELD : DBT_INVALID_TYPE;
      set_detail (req, "version");
      return -1;
    }
  long long ver;

  if (!span_to_integer (v->num, &ver) || ver < 1 || ver > 1000000000LL)
    {
      req->invalid = DBT_INVALID_VALUE;
      set_detail (req, "version");
      return -1;
    }
  r->version = (int) ver;
  if (p == NULL || p->type != F_STR)
    {
      req->invalid = p == NULL ? DBT_INVALID_FIELD : DBT_INVALID_TYPE;
      set_detail (req, "payload");
      return -1;
    }
  r->payload = p->str;

  {
    static const char *const known[] =
      { "name", "version", "payload", NULL };

    return reject_unknown (fields, nfields, req, known);
  }
}

static int
bind_runs (const struct field *fields, int nfields,
           struct dbt_request *req)
{
  const struct field *d = find (fields, nfields, "descriptor");
  const struct field *a = find (fields, nfields, "aggregate_strategy");
  const struct field *fo = find (fields, nfields, "final_output");

  if (d == NULL)
    {
      req->invalid = DBT_INVALID_FIELD;
      set_detail (req, "descriptor");
      return -1;
    }
  if (d->type != F_RAW || d->raw[0] != '{')
    {
      req->invalid = DBT_INVALID_TYPE;
      set_detail (req, "descriptor");
      return -1;
    }
  if (a == NULL)
    {
      req->invalid = DBT_INVALID_FIELD;
      set_detail (req, "aggregate_strategy");
      return -1;
    }
  if (a->type != F_STR)
    {
      req->invalid = DBT_INVALID_TYPE;
      set_detail (req, "aggregate_strategy");
      return -1;
    }
  if (fo != NULL)
    {
      if (fo->type == F_NULL)
        fo = NULL;                        /* null == absent */
      else if (fo->type != F_RAW)
        {
          req->invalid = DBT_INVALID_TYPE;
          set_detail (req, "final_output");
          return -1;
        }
    }

  /* Unknown keys are refused: the contract is frozen, a typo must
   * never silently drop a field (PLAN.md section 3.3). */
  {
    static const char *const known[] =
      { "descriptor", "aggregate_strategy", "final_output", NULL };
    int rc = reject_unknown (fields, nfields, req, known);

    if (rc < 0)
      return -1;
  }

  req->row.runs.descriptor = d->raw;
  req->row.runs.aggregate_strategy = a->str;
  req->row.runs.final_output = fo != NULL ? fo->raw : NULL;
  return 0;
}

static int
bind_instances (const struct field *fields, int nfields,
                struct dbt_request *req)
{
  const struct field *rid = find (fields, nfields, "run_id");
  const struct field *top = find (fields, nfields, "topology");
  const struct field *in = find (fields, nfields, "input");
  const struct field *out = find (fields, nfields, "output");
  const struct field *seed = find (fields, nfields, "seed");
  const struct field *score = find (fields, nfields, "score");
  const struct field *st = find (fields, nfields, "status");

  if (rid == NULL)
    {
      req->invalid = DBT_INVALID_FIELD;
      set_detail (req, "run_id");
      return -1;
    }
  if (rid->type != F_NUM
      || !span_to_integer (rid->num, &req->row.instances.run_id))
    {
      req->invalid = DBT_INVALID_TYPE;
      set_detail (req, "run_id");
      return -1;
    }

  if (top == NULL)
    {
      req->invalid = DBT_INVALID_FIELD;
      set_detail (req, "topology");
      return -1;
    }
  if (top->type != F_STR)
    {
      req->invalid = DBT_INVALID_TYPE;
      set_detail (req, "topology");
      return -1;
    }

  if (in == NULL)
    {
      req->invalid = DBT_INVALID_FIELD;
      set_detail (req, "input");
      return -1;
    }
  if (in->type != F_RAW)
    {
      req->invalid = DBT_INVALID_TYPE;
      set_detail (req, "input");
      return -1;
    }

  if (st == NULL)
    {
      req->invalid = DBT_INVALID_FIELD;
      set_detail (req, "status");
      return -1;
    }
  if (st->type != F_STR)
    {
      req->invalid = DBT_INVALID_TYPE;
      set_detail (req, "status");
      return -1;
    }

  /* Optional fields: null and absent are equivalent. */
  if (seed != NULL)
    {
      if (seed->type == F_NULL)
        seed = NULL;
      else if (seed->type == F_NUM
               && span_to_integer (seed->num, &req->row.instances.seed))
        req->row.instances.has_seed = true;
      else
        {
          req->invalid = DBT_INVALID_TYPE;
          set_detail (req, "seed");
          return -1;
        }
    }
  if (out != NULL)
    {
      if (out->type == F_NULL)
        out = NULL;
      else if (out->type != F_RAW)
        {
          req->invalid = DBT_INVALID_TYPE;
          set_detail (req, "output");
          return -1;
        }
    }
  if (score != NULL)
    {
      if (score->type == F_NULL)
        score = NULL;
      else if (score->type == F_NUM)
        {
          double sv = strtod (score->num, NULL);

          /* Phase 9.2 audit (A10): non-finite doubles are refused. */
          if (!isfinite (sv))
            {
              req->invalid = DBT_INVALID_VALUE;
              set_detail (req, "score");
              return -1;
            }
          req->row.instances.score = sv;
          req->row.instances.has_score = true;
        }
      else
        {
          req->invalid = DBT_INVALID_TYPE;
          set_detail (req, "score");
          return -1;
        }
    }

  {
    static const char *const known[] =
      { "run_id", "topology", "input", "output", "seed", "score",
        "status", NULL };
    int rc = reject_unknown (fields, nfields, req, known);

    if (rc < 0)
      return -1;
  }

  req->row.instances.topology = top->str;
  req->row.instances.input = in->raw;
  req->row.instances.output = out != NULL ? out->raw : NULL;
  req->row.instances.status = st->str;
  return 0;
}

static int
bind_training (const struct field *fields, int nfields,
               struct dbt_request *req)
{
  const struct field *url = find (fields, nfields, "source_url");
  const struct field *hs = find (fields, nfields, "http_status");
  const struct field *ct = find (fields, nfields, "content");
  const struct field *cs = find (fields, nfields, "checksum");

  if (url == NULL)
    {
      req->invalid = DBT_INVALID_FIELD;
      set_detail (req, "source_url");
      return -1;
    }
  if (url->type != F_STR)
    {
      req->invalid = DBT_INVALID_TYPE;
      set_detail (req, "source_url");
      return -1;
    }
  if (ct == NULL)
    {
      req->invalid = DBT_INVALID_FIELD;
      set_detail (req, "content");
      return -1;
    }
  if (ct->type != F_STR)
    {
      req->invalid = DBT_INVALID_TYPE;
      set_detail (req, "content");
      return -1;
    }
  if (cs == NULL)
    {
      req->invalid = DBT_INVALID_FIELD;
      set_detail (req, "checksum");
      return -1;
    }
  if (cs->type != F_STR)
    {
      req->invalid = DBT_INVALID_TYPE;
      set_detail (req, "checksum");
      return -1;
    }
  /* The translator stays ignorant of the contents but verifies the
   * shape of the unique key before it reaches the constraint. */
  if (!span_is_checksum (cs->str))
    {
      req->invalid = DBT_INVALID_CHECKSUM;
      set_detail (req, "checksum");
      return -1;
    }
  if (hs != NULL)
    {
      if (hs->type == F_NULL)
        hs = NULL;
      else if (hs->type == F_NUM && span_is_integer (hs->num))
        {
          req->row.training.has_http_status = true;
          req->row.training.http_status = strtol (hs->num, NULL, 10);
        }
      else
        {
          req->invalid = DBT_INVALID_TYPE;
          set_detail (req, "http_status");
          return -1;
        }
    }

  {
    static const char *const known[] =
      { "source_url", "content", "checksum", "http_status", NULL };
    int rc = reject_unknown (fields, nfields, req, known);

    if (rc < 0)
      return -1;
  }

  req->row.training.source_url = url->str;
  req->row.training.content = ct->str;
  req->row.training.checksum = cs->str;
  return 0;
}

/* ---------------------------------------------------------------------
 *  dbt_parse — one instruction line to one request.
 * ------------------------------------------------------------------- */

void
dbt_parse (const char *line, size_t len,
           char *scratch, size_t scratch_cap,
           struct dbt_request *req)
{
  struct scanner sc;
  struct field fields[DBT_MAX_FIELDS];
  int nfields = 0;
  const char *table_name = NULL;
  const char *command = NULL;
  bool have_row = false;
  bool have_status = false;
  bool have_select = false;

  memset (req, 0, sizeof *req);
  req->kind = DBT_REQ_INVALID;
  req->invalid = DBT_INVALID_LINE;

  sc.s = line;
  sc.pos = 0;
  sc.len = len;
  sc.scratch = scratch;
  sc.scratch_cap = scratch_cap;
  sc.scratch_len = 0;
  sc.err = 0;

  /* The line must be exactly one JSON object — or one Scheme
   * S-expression (syntaxe R7RS) starting with '(': same commands,
   * same keyword names with the '#:' prefix. */
  skip_ws (&sc);
  if (peek (&sc) == '(' || peek (&sc) == '\'' || peek (&sc) == '`'
      || (peek (&sc) == '#' && sc.pos + 1 < sc.len && sc.s[sc.pos + 1] == '|'))
    {
      int r = dbt_parse_scheme (line, len, scratch, scratch_cap, req);
      if (r != 0)
        return;                     /* 1 = parsed, -1 = invalid filled */
    }
  skip_ws (&sc);
  if (peek (&sc) != '{')
    return;
  sc.pos++;

  skip_ws (&sc);
  if (peek (&sc) == '}')
    {
      sc.pos++;
      skip_ws (&sc);
      if (sc.pos == sc.len)
        req->invalid = DBT_INVALID_TABLE;  /* no table, no status */
      return;
    }

  for (;;)
    {
      const char *key;
      size_t keylen = 0;

      skip_ws (&sc);
      key = parse_string (&sc, &keylen);
      if (key == NULL)
        {
          req->invalid = DBT_INVALID_JSON;
          return;
        }
      if (keylen > DBT_MAX_KEY)
        {
          req->invalid = DBT_INVALID_KEY;
          set_detail (req, key);
          return;
        }

      skip_ws (&sc);
      if (next (&sc) != ':')
        {
          req->invalid = DBT_INVALID_JSON;
          return;
        }
      skip_ws (&sc);

      if (strncmp (key, "table", 6) == 0)
        {
          size_t l = 0;

          table_name = parse_string (&sc, &l);
          if (table_name == NULL)
            {
              req->invalid = DBT_INVALID_JSON;
              return;
            }
        }
      else if (strncmp (key, "row", 4) == 0)
        {
          if (parse_row_fields (&sc, req, fields, &nfields) < 0)
            {
              if (req->invalid == DBT_INVALID_LINE)
                req->invalid = DBT_INVALID_JSON;
              return;
            }
          have_row = true;
        }
      else if (strncmp (key, "status", 7) == 0)
        {
          size_t s0, e0;

          if (skip_value (&sc, &s0, &e0) < 0
              || !(e0 - s0 == 4 && memcmp (sc.s + s0, "true", 4) == 0))
            {
              req->invalid = DBT_INVALID_TYPE;
              set_detail (req, "status");
              return;
            }
          have_status = true;
        }
      else if (strncmp (key, "select", 7) == 0)
        {
          size_t l = 0;

          table_name = parse_string (&sc, &l);
          if (table_name == NULL)
            {
              req->invalid = DBT_INVALID_JSON;
              return;
            }
          have_select = true;
        }
      else if (strncmp (key, "command", 8) == 0)
        {
          /* {"command": "curate", ...} (phase 7.2) and {"command":
           * "spec", "name": ...} (embedded reference standard, version
           * dev).  Anything else is a contract violation. */
          size_t l = 0;

          command = parse_string (&sc, &l);
          if (command == NULL)
            {
              req->invalid = DBT_INVALID_JSON;
              return;
            }
          if ((l != 6 || memcmp (command, "curate", 6) != 0)
              && (l != 4 || memcmp (command, "spec", 4) != 0))
            {
              req->invalid = DBT_INVALID_VALUE;
              set_detail (req, "command");
              return;
            }
          req->command = command;
        }
      else if (strncmp (key, "name", 5) == 0)
        {
          /* {"command": "spec", "name": "lisp"} — the name references
           * the parse arena; validated once the command is known. */
          size_t l = 0;

          req->spec_name = parse_string (&sc, &l);
          if (req->spec_name == NULL)
            {
              req->invalid = DBT_INVALID_JSON;
              return;
            }
          req->has_spec_name = true;
        }
      else if (strncmp (key, "min_len", 8) == 0
               || strncmp (key, "max_len", 8) == 0
               || strncmp (key, "max_per_source", 15) == 0
               || strncmp (key, "round", 6) == 0)
        {
          /* Phase 7.2 curation parameters: one non-negative integer
           * each, stored raw and validated at dispatch. */
          size_t v0, v1;
          char numbuf[24];
          long v;

          if (skip_value (&sc, &v0, &v1) < 0)
            {
              req->invalid = DBT_INVALID_JSON;
              return;
            }
          if (v1 - v0 >= sizeof numbuf)
            {
              req->invalid = DBT_INVALID_TYPE;
              set_detail (req, key);
              return;
            }
          memcpy (numbuf, sc.s + v0, v1 - v0);
          numbuf[v1 - v0] = '\0';
          /* Same reading as the Scheme reader (s_num_int): 1e3 is
           * 1000; fractions and non-numbers are refused. */
          if (!span_to_nonneg_long (numbuf, &v))
            {
              req->invalid = DBT_INVALID_VALUE;
              set_detail (req, key);
              return;
            }
          if (strncmp (key, "min_len", 8) == 0)
            { req->cur_min_len = v; req->cur_has_min_len = true; }
          else if (strncmp (key, "max_len", 8) == 0)
            { req->cur_max_len = v; req->cur_has_max_len = true; }
          else if (strncmp (key, "max_per_source", 15) == 0)
            { req->cur_max_per_source = v; req->cur_has_max_per_source = true; }
          else
            { req->cur_round = v; req->cur_has_round = true; }
        }
      else if (strncmp (key, "where", 6) == 0)
        {
          /* One single-column equality filter: {"where": {"col":
           * value}}.  The column is whitelisted per table below. */
          const char *col;
          size_t cl = 0;
          size_t v0, v1;

          skip_ws (&sc);
          if (next (&sc) != '{')
            {
              req->invalid = DBT_INVALID_JSON;
              return;
            }
          skip_ws (&sc);
          col = parse_string (&sc, &cl);
          if (col == NULL)
            {
              req->invalid = DBT_INVALID_JSON;
              return;
            }
          skip_ws (&sc);
          if (next (&sc) != ':')
            {
              req->invalid = DBT_INVALID_JSON;
              return;
            }
          skip_ws (&sc);
          if (peek (&sc) == '"')
            {
              /* decoded string content, without the quotes */
              size_t vl = 0;
              const char *dec = parse_string (&sc, &vl);

              if (dec == NULL)
                {
                  req->invalid = DBT_INVALID_JSON;
                  return;
                }
              req->sel_where_val = dec;
            }
          else
            {
              if (skip_value (&sc, &v0, &v1) < 0)
                {
                  req->invalid = DBT_INVALID_JSON;
                  return;
                }
              req->sel_where_val = copy_raw (&sc, v0, v1);
              if (req->sel_where_val == NULL)
                {
                  req->invalid = DBT_INVALID_TOOLONG;
                  return;
                }
            }
          skip_ws (&sc);
          if (next (&sc) != '}')
            {
              req->invalid = DBT_INVALID_JSON;
              return;
            }
          if (cl > DBT_MAX_KEY)
            {
              req->invalid = DBT_INVALID_KEY;
              set_detail (req, col);
              return;
            }
          /* col is the decoded key, already NUL-terminated in the
           * arena: use it directly (it does NOT point into sc.s). */
          req->sel_where_col = col;
        }
      else if (strncmp (key, "limit", 6) == 0)
        {
          size_t v0, v1;

          if (skip_value (&sc, &v0, &v1) < 0)
            {
              req->invalid = DBT_INVALID_JSON;
              return;
            }
          {
            char numbuf[24];

            if (v1 - v0 >= sizeof numbuf)
              {
                req->invalid = DBT_INVALID_TYPE;
                set_detail (req, "limit");
                return;
              }
            memcpy (numbuf, sc.s + v0, v1 - v0);
            numbuf[v1 - v0] = '\0';
            if (!span_is_integer (numbuf))
              {
                req->invalid = DBT_INVALID_TYPE;
                set_detail (req, "limit");
                return;
              }
            {
              long long lv;

              if (!span_to_integer (numbuf, &lv))
                lv = 1000000000LL;   /* saturate: digits-only already */
              if (lv < 0)
                {
                  /* A negative LIMIT would fail at the server as a
                   * transport error (EIO, no answer line); refuse it
                   * here as a readable invalid value. */
                  req->invalid = DBT_INVALID_VALUE;
                  set_detail (req, "limit");
                  return;
                }
              req->sel_limit = lv > 1000000000LL ? 1000000000LL : (long) lv;
            }
            req->sel_has_limit = true;
          }
        }
      else if (strncmp (key, "order", 5) == 0)
        {
          /* Optional row order for selects: only "id DESC" is supported
           * (crash recovery scans the most recent rows first).  Any
           * other value is rejected. */
          size_t l = 0;
          const char *v = parse_string (&sc, &l);

          if (v == NULL)
            {
              req->invalid = DBT_INVALID_JSON;
              return;
            }
          if (l == 7 && memcmp (v, "id DESC", 7) == 0)
            req->sel_order_desc = true;
          else
            {
              req->invalid = DBT_INVALID_VALUE;
              set_detail (req, "order");
              return;
            }
        }
      else
        {
          req->invalid = DBT_INVALID_KEY;
          set_detail (req, key);
          return;
        }

      skip_ws (&sc);
      {
        int c = next (&sc);

        if (c == ',')
          continue;
        if (c == '}')
          break;
        req->invalid = DBT_INVALID_JSON;
        return;
      }
    }

  /* Nothing but whitespace may follow the object. */
  skip_ws (&sc);
  if (sc.pos != sc.len)
    {
      req->invalid = DBT_INVALID_LINE;
      return;
    }

  if (command != NULL)
    {
      /* {"command": "curate"} / {"command": "spec"} are exclusive: no
       * table/row/status/select may ride along. */
      if (have_row || have_status || have_select || table_name != NULL)
        {
          req->invalid = DBT_INVALID_KEY;
          set_detail (req, "command");
          return;
        }
      if (strcmp (command, "spec") == 0)
        {
          /* {"command": "spec"} requires its "name". */
          if (!req->has_spec_name)
            {
              req->invalid = DBT_INVALID_FIELD;
              set_detail (req, "name");
              return;
            }
          req->kind = DBT_REQ_SPEC;
          return;
        }
      if (req->has_spec_name)
        {
          /* "name" is only meaningful for the spec command. */
          req->invalid = DBT_INVALID_KEY;
          set_detail (req, "name");
          return;
        }
      /* Phase 9.2 audit (A12): curate takes only its curation
       * parameters — the select keys (where/limit/order) are
       * refused, they have no meaning for a command. */
      if (req->sel_where_col != NULL || req->sel_has_limit
          || req->sel_order_desc)
        {
          req->invalid = DBT_INVALID_KEY;
          set_detail (req, req->sel_where_col != NULL ? "where"
                     : req->sel_has_limit ? "limit" : "order");
          return;
        }
      if (!req->cur_has_min_len)
        req->cur_min_len = 16;
      if (!req->cur_has_max_len)
        req->cur_max_len = 65536;
      if (!req->cur_has_max_per_source)
        req->cur_max_per_source = 0;         /* unlimited */
      if (!req->cur_has_round)
        req->cur_round = 4;
      if (req->cur_min_len > req->cur_max_len
          || req->cur_round > 9)
        {
          req->invalid = DBT_INVALID_VALUE;
          strcpy (req->invalid_detail,
                  req->cur_min_len > req->cur_max_len ? "max_len" : "round");
          return;
        }
      req->kind = DBT_REQ_CURATE;
      return;
    }

  if (have_status)
    {
      if (table_name != NULL || have_row)
        {
          req->invalid = DBT_INVALID_KEY;
          set_detail (req, "status");
          return;
        }
      req->kind = DBT_REQ_STATUS;
      return;
    }

  if (have_select)
    {
      /* The read half of the contract (phase A3): one table, one
       * optional single-column equality, one row cap.  Identifiers
       * never reach SQL: the column is checked against the frozen
       * whitelist of the table here, in the parser. */
      static const char *const cols_runs[] = { "id", NULL };
      static const char *const cols_inst[] =
        { "id", "run_id", "status", NULL };
      static const char *const cols_inc[] = { "id", "run_id", NULL };
      static const char *const cols_tr[] =
        { "id", "checksum", NULL };
      static const char *const cols_ingest[] =
        { "id", "source_url", NULL };
      static const char *const cols_agg[] =
        { "id", "topology", NULL };
      static const char *const cols_feedback[] =
        { "id", "rating", "source_url", NULL };
      static const char *const cols_models[] =
        { "id", "name", "version", NULL };
      static const char *const cols_curated[] =
        { "id", "dataset_hash", NULL };
      const char *const *cols = NULL;

      if (have_row)
        {
          req->invalid = DBT_INVALID_KEY;
          set_detail (req, "row");
          return;
        }
      if (strcmp (table_name, "runs") == 0)
        {
          req->table = DBT_TABLE_RUNS;
          cols = cols_runs;
        }
      else if (strcmp (table_name, "run_instances") == 0)
        {
          req->table = DBT_TABLE_RUN_INSTANCES;
          cols = cols_inst;
        }
      else if (strcmp (table_name, "incidents") == 0)
        {
          req->table = DBT_TABLE_INCIDENTS;
          cols = cols_inc;
        }
      else if (strcmp (table_name, "training_data") == 0)
        {
          req->table = DBT_TABLE_TRAINING_DATA;
          cols = cols_tr;
        }
      else if (strcmp (table_name, "ingest_jobs") == 0)
        {
          req->table = DBT_TABLE_INGEST_JOBS;
          cols = cols_ingest;
        }
      else if (strcmp (table_name, "aggregator_state") == 0)
        {
          req->table = DBT_TABLE_AGGREGATOR_STATE;
          cols = cols_agg;
        }
      else if (strcmp (table_name, "feedback") == 0)
        {
          req->table = DBT_TABLE_FEEDBACK;
          cols = cols_feedback;
        }
      else if (strcmp (table_name, "models") == 0)
        {
          req->table = DBT_TABLE_MODELS;
          cols = cols_models;
        }
      else if (strcmp (table_name, "curated_datasets") == 0)
        {
          req->table = DBT_TABLE_CURATED;
          cols = cols_curated;
        }
      else
        {
          req->invalid = DBT_INVALID_TABLE;
          return;
        }
      if (req->sel_where_col != NULL)
        {
          bool ok = false;

          for (int i = 0; cols[i] != NULL; i++)
            if (strcmp (req->sel_where_col, cols[i]) == 0)
              ok = true;
          if (!ok)
            {
              req->invalid = DBT_INVALID_FIELD;
              set_detail (req, req->sel_where_col);
              return;
            }
          /* Numeric columns (id, run_id, version in the whitelists
           * above) reject a non-integer value HERE: the server would
           * fail the comparison with a type error, which the storage
           * layer reports as a transport failure (EIO, no answer
           * line).  A readable invalid is answered instead.
           * Phase 9.2 audit (A4): a digits-only value beyond the int8
           * range is refused as a VALUE too — the server columns are
           * int8, and passing the span on would fail at the server as
           * numeric_out_of_range, i.e. as an unreadable transport. */
          if (strcmp (req->sel_where_col, "id") == 0
              || strcmp (req->sel_where_col, "run_id") == 0
              || strcmp (req->sel_where_col, "version") == 0)
            {
              long long ignored;

              if (!span_is_integer (req->sel_where_val))
                {
                  req->invalid = DBT_INVALID_TYPE;
                  set_detail (req, req->sel_where_col);
                  return;
                }
              if (!span_to_integer (req->sel_where_val, &ignored))
                {
                  req->invalid = DBT_INVALID_VALUE;
                  set_detail (req, req->sel_where_col);
                  return;
                }
            }
        }
      if (!req->sel_has_limit)
        req->sel_limit = 1024;      /* default row cap of a select */
      /* P0-1 (review .opencore 2026-12-22): the 4096 cap hid all recently
       * ingested training rows (conv data starts at id > 77k) from /reply.
       * Raise the ceiling to 1M rows; storage_pg paginates internally. */
      if (req->sel_limit > 1000000)
        req->sel_limit = 1000000;
      req->kind = DBT_REQ_SELECT;
      return;
    }

  if (!have_row || table_name == NULL)
    {
      req->invalid = DBT_INVALID_TABLE;
      return;
    }

  /* "table" decides the binding; every table has its own row shape
   * (PLAN.md section 6), and unknown tables are refused with the
   * offending name as detail. */
  if (strcmp (table_name, "runs") == 0)
    {
      req->table = DBT_TABLE_RUNS;
      if (bind_runs (fields, nfields, req) < 0)
        return;
    }
  else if (strcmp (table_name, "run_instances") == 0)
    {
      req->table = DBT_TABLE_RUN_INSTANCES;
      if (bind_instances (fields, nfields, req) < 0)
        return;
    }
  else if (strcmp (table_name, "training_data") == 0)
    {
      req->table = DBT_TABLE_TRAINING_DATA;
      if (bind_training (fields, nfields, req) < 0)
        return;
    }
  else if (strcmp (table_name, "incidents") == 0)
    {
      req->table = DBT_TABLE_INCIDENTS;
      if (bind_incidents (fields, nfields, req) < 0)
        return;
    }
  else if (strcmp (table_name, "ingest_jobs") == 0)
    {
      req->table = DBT_TABLE_INGEST_JOBS;
      if (bind_ingest (fields, nfields, req) < 0)
        return;
    }
  else if (strcmp (table_name, "aggregator_state") == 0)
    {
      req->table = DBT_TABLE_AGGREGATOR_STATE;
      if (bind_aggregator (fields, nfields, req) < 0)
        return;
    }
  else if (strcmp (table_name, "feedback") == 0)
    {
      req->table = DBT_TABLE_FEEDBACK;
      if (bind_feedback (fields, nfields, req) < 0)
        return;
    }
  else if (strcmp (table_name, "models") == 0)
    {
      req->table = DBT_TABLE_MODELS;
      if (bind_model (fields, nfields, req) < 0)
        return;
    }
  else
    {
      req->invalid = DBT_INVALID_TABLE;
      return;
    }

  req->kind = DBT_REQ_INSERT;
}

/* ---------------------------------------------------------------------
 *  Response builders
 * ------------------------------------------------------------------- */

size_t
dbt_response_ok (char *buf, size_t cap, long long id)
{
  int n = snprintf (buf, cap, "{\"ok\": true, \"id\": %lld}", id);

  return n < 0 || (size_t) n >= cap ? 0 : (size_t) n;
}

size_t
dbt_response_duplicate (char *buf, size_t cap, long long id)
{
  int n = snprintf (buf, cap, "{\"duplicate\": %lld}", id);

  return n < 0 || (size_t) n >= cap ? 0 : (size_t) n;
}

/* Append one JSON-escaped string (without surrounding quotes) into
 * buf at offset n, respecting cap.  Returns the new offset, or
 * (size_t) -1 when it would not fit. */
static size_t
json_escape_into (char *buf, size_t cap, size_t n, const char *s)
{
  static const char hex[] = "0123456789abcdef";

  for (; *s != '\0'; s++)
    {
      unsigned char c = (unsigned char) *s;
      const char *rep = NULL;
      char tmp[8];

      switch (c)
        {
        case '"':  rep = "\\\""; break;
        case '\\': rep = "\\\\"; break;
        case '\b': rep = "\\b";  break;
        case '\f': rep = "\\f";  break;
        case '\n': rep = "\\n";  break;
        case '\r': rep = "\\r";  break;
        case '\t': rep = "\\t";  break;
        default:
          if (c < 0x20)
            {
              tmp[0] = '\\'; tmp[1] = 'u'; tmp[2] = '0'; tmp[3] = '0';
              tmp[4] = hex[(c >> 4) & 0xF]; tmp[5] = hex[c & 0xF];
              tmp[6] = '\0';
              rep = tmp;
            }
          break;
        }
      if (rep == NULL)
        {
          if (n + 1 >= cap)
            return (size_t) -1;
          buf[n++] = (char) c;
        }
      else
        {
          size_t rl = strlen (rep);

          if (n + rl >= cap)
            return (size_t) -1;
          memcpy (buf + n, rep, rl);
          n += rl;
        }
    }
  return n;
}

size_t
dbt_response_invalid (char *buf, size_t cap,
                      enum dbt_invalid reason, const char *detail)
{
  const char *r = detail != NULL && detail[0] != '\0'
                    ? detail : dbt_invalid_reason (reason);
  /* The detail is attacker-controlled key text: it MUST be escaped,
   * embedding it raw would allow JSON injection into the response. */
  size_t n;

  if (cap < 16)
    return 0;
  memcpy (buf, "{\"invalid\": \"", 13);
  n = json_escape_into (buf, cap, 13, r);
  if (n == (size_t) -1 || n + 3 >= cap)
    return 0;
  buf[n++] = '"';
  buf[n++] = '}';
  buf[n] = '\0';
  return n;
}

size_t
dbt_response_empty (char *buf, size_t cap)
{
  int n = snprintf (buf, cap, "{\"empty\": true}");

  return n < 0 || (size_t) n >= cap ? 0 : (size_t) n;
}

size_t
dbt_response_select (char *buf, size_t cap,
                     const char *rows_json, long count)
{
  int n = snprintf (buf, cap, "{\"count\": %ld, \"rows\": [%s]}",
                    count, rows_json != NULL ? rows_json : "");

  /* Phase 9.2 audit (A3): a select answer that does not fit whole
   * into the response slot must never come out as a zero-length
   * (empty) line — it is the bounded error toolong instead. */
  if (n < 0 || (size_t) n >= cap)
    return dbt_response_invalid (buf, cap, DBT_INVALID_TOOLONG, NULL);
  return (size_t) n;
}

size_t
dbt_response_curate (char *buf, size_t cap, long long dataset_id,
                     const char *dataset_hash, long total, long kept,
                     long dropped_quality, long dropped_dup,
                     long dropped_balance)
{
  int n = snprintf (buf, cap,
                    "{\"command\": \"curate\", \"dataset_id\": %lld,"
                    " \"dataset_hash\": \"%s\", \"total\": %ld,"
                    " \"kept\": %ld, \"dropped_quality\": %ld,"
                    " \"dropped_dup\": %ld, \"dropped_balance\": %ld}",
                    dataset_id, dataset_hash, total, kept, dropped_quality,
                    dropped_dup, dropped_balance);

  return n < 0 || (size_t) n >= cap ? 0 : (size_t) n;
}

size_t
dbt_response_spec (char *buf, size_t cap, const char *name)
{
  /* Same embedded reference as /orchestrate's spec command: the ANSI
 * Common Lisp standard (X3.226-1994) with ALL the features documented
 * by the HyperSpec (CLHS chapters, packages, CLOS) — generated table
 * in src/spec_data.c, from docs/standards/common-lisp/ in the GNU AI repo. */
  size_t n = 0;
  const char *r = dbt_spec_response (name, &n);

  if (r == NULL)
    return dbt_response_invalid (buf, cap, DBT_INVALID_VALUE, "spec");
  if (n >= cap)
    return 0;
  memcpy (buf, r, n);
  return n;
}

size_t
dbt_json_number (char *buf, size_t len, size_t cap,
                 const char *key, long long value)
{
  size_t room = cap > len ? cap - len : 0;
  int n = snprintf (buf + len, room, "\"%s\": %lld", key, value);

  return n < 0 || (size_t) n >= room ? len : len + (size_t) n;
}

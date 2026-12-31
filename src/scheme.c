/* SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */

/*
 * scheme.c — Reader of /db instructions in Scheme syntax (R7RS).
 *
 * Subset: lists, '#:' keywords, strings, numbers, #t/#f booleans,
 * ';' comments.  Commands: (status), (spec …), (curate …).
 * Insert/select with a complex JSON "row" stay in JSON (the
 * line then does not start with '(').
 *
 * No allocation: strings/symbols decoded into the caller's arena.
 */

#include "scheme.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

struct ssc
  {
    const char *s;
    size_t pos, len;
    char *arena;
    size_t cap, used;
    int depth;          /* recursion guard of s_value (see below) */
  };

/* s_value recurses on reader macros (' ` , ,@ #') and on (quote ...);
 * the recursion depth is bounded by the line length, which alone is
 * not a safe bound for the stack on every build (-O0 keeps real
 * frames).  No legitimate instruction nests anywhere near this. */
#define SSC_MAX_DEPTH 512

static void
s_skip_ws (struct ssc *sc)
{
  for (;;)
    {
      while (sc->pos < sc->len)
        {
          char c = sc->s[sc->pos];
          if (c == ' ' || c == '\t' || c == '\n' || c == '\r')
            sc->pos++;
          else if (c == ';')                    /* commentaire de ligne */
            {
              while (sc->pos < sc->len && sc->s[sc->pos] != '\n')
                sc->pos++;
            }
          else if (c == '#' && sc->pos + 1 < sc->len
                   && sc->s[sc->pos + 1] == '|')
            break;                              /* bloc #| ... |# */
          else
            return;
        }
      /* commentaire bloc #| ... |#, imbriquable (Common Lisp) */
      if (sc->pos + 1 < sc->len && sc->s[sc->pos] == '#'
          && sc->s[sc->pos + 1] == '|')
        {
          int depth = 1;

          sc->pos += 2;
          while (sc->pos < sc->len && depth > 0)
            {
              if (sc->s[sc->pos] == '#' && sc->pos + 1 < sc->len
                  && sc->s[sc->pos + 1] == '|')
                { depth++; sc->pos += 2; }
              else if (sc->s[sc->pos] == '|' && sc->pos + 1 < sc->len
                       && sc->s[sc->pos + 1] == '#')
                { depth--; sc->pos += 2; }
              else
                sc->pos++;
            }
          continue;
        }
      return;
    }
}

static char
s_peek (struct ssc *sc)
{
  return sc->pos < sc->len ? sc->s[sc->pos] : '\0';
}

static char
s_next (struct ssc *sc)
{
  return sc->pos < sc->len ? sc->s[sc->pos++] : '\0';
}

static const char *
s_arena (struct ssc *sc, const char *p, size_t len)
{
  char *out;

  if (len + 1 > sc->cap - sc->used)
    return NULL;
  out = sc->arena + sc->used;
  memcpy (out, p, len);
  out[len] = '\0';
  sc->used += len + 1;
  return out;
}

static const char *
s_string (struct ssc *sc)
{
  char *buf;
  size_t n = 0;

  if (s_next (sc) != '"')
    return NULL;
  if (sc->used >= sc->cap)
    return NULL;
  buf = sc->arena + sc->used;
  while (sc->pos < sc->len)
    {
      char c = sc->s[sc->pos++];
      if (c == '"')
        {
          buf[n] = '\0';
          sc->used += n + 1;
          return buf;
        }
      if (c == '\\' && sc->pos < sc->len)
        {
          char e = sc->s[sc->pos++];
          switch (e)
            {
            case 'n': c = '\n'; break;
            case 't': c = '\t'; break;
            case 'r': c = '\r'; break;
            case '\\': c = '\\'; break;
            case '"': c = '"'; break;
            default: return NULL;
            }
        }
      if (n + 2 > sc->cap - sc->used)
        return NULL;
      buf[n++] = c;
    }
  return NULL;
}

static const char *
s_symbol (struct ssc *sc)
{
  size_t start = sc->pos;

  while (sc->pos < sc->len)
    {
      char c = sc->s[sc->pos];
      if (isspace ((unsigned char) c) || c == '(' || c == ')'
          || c == '"' || c == ';')
        break;
      sc->pos++;
    }
  if (sc->pos == start)
    return NULL;
  return s_arena (sc, sc->s + start, sc->pos - start);
}

enum sval_kind { SVAL_NONE, SVAL_STR, SVAL_SYM, SVAL_NUM, SVAL_BOOL,
                 SVAL_LIST, SVAL_KEYWORD, SVAL_END };

struct sval
  {
    enum sval_kind kind;
    const char *str;
    double num;
    int boolean;
  };

static struct sval s_value_impl (struct ssc *sc);

/* Bounded entry point: s_value_impl recurses through s_value on
 * reader macros (' ` , ,@ #') and (quote ...); the depth cap keeps
 * the stack safe on every build (no tail-call guarantee at -O0). */
static struct sval
s_value (struct ssc *sc)
{
  struct sval v;

  if (sc->depth >= SSC_MAX_DEPTH)
    {
      v.kind = SVAL_NONE; v.str = NULL; v.num = 0; v.boolean = 0;
      return v;                         /* nesting too deep */
    }
  sc->depth++;
  v = s_value_impl (sc);
  sc->depth--;
  return v;
}

static struct sval
s_value_impl (struct ssc *sc)
{
  struct sval v;
  char c;

  v.kind = SVAL_NONE; v.str = NULL; v.num = 0; v.boolean = 0;
  s_skip_ws (sc);
  c = s_peek (sc);
  if (c == '\0')
    return v;
  /* reader macros that yield the following value: ' ` , ,@ #' */
  if (c == '\'' || c == '`' || c == ','
      || (c == '#' && sc->pos + 1 < sc->len && sc->s[sc->pos + 1] == '\''))
    {
      sc->pos += (c == '#') ? 2 : 1;
      if (c == ',' && s_peek (sc) == '@')
        sc->pos++;
      return s_value (sc);
    }
  if (c == '#' && sc->pos + 1 < sc->len)
    {
      char n = sc->s[sc->pos + 1];
      /* #x1F #b101 #o17 : integer in base 2/8/16 (Common Lisp) — the
       * #(...) vector form is deliberately NOT read (no vector in
       * the subset: it falls through to an invalid value). */
      if (n == 'x' || n == 'X' || n == 'b' || n == 'B' || n == 'o' || n == 'O')
        {
          /* #x1F #b101 #o17 : integer in base 2/8/16 (Common Lisp) */
          int base = (n == 'x' || n == 'X') ? 16 : (n == 'b' || n == 'B') ? 2 : 8;
          size_t st0;
          const char *tok;
          char *e;
          long long n2;

          sc->pos += 2;
          st0 = sc->pos;
          while (sc->pos < sc->len && !isspace ((unsigned char) sc->s[sc->pos])
                 && sc->s[sc->pos] != '(' && sc->s[sc->pos] != ')'
                 && sc->s[sc->pos] != '"' && sc->s[sc->pos] != ';')
            sc->pos++;
          if (sc->pos == st0)
            return v;
          tok = s_arena (sc, sc->s + st0, sc->pos - st0);
          if (tok == NULL)
            return v;
          n2 = strtoll (tok, &e, base);
          if (e != tok && *e == '\0')
            {
              v.kind = SVAL_NUM; v.num = (double) n2;
              return v;
            }
          return v;
        }
      if (n == 't' || n == 'f')
        {
          sc->pos += 2;
          v.kind = SVAL_BOOL;
          v.boolean = (n == 't');
          return v;
        }
      if (n == ':')
        {
          sc->pos += 2;
          {
            const char *k = s_symbol (sc);
            if (k == NULL)
              return v;
            v.kind = SVAL_KEYWORD; v.str = k;
            return v;
          }
        }
      return v;
    }
  if (c == ')')
    {
      sc->pos++;
      v.kind = SVAL_END;
      return v;
    }
  if (c == '"')
    {
      const char *st = s_string (sc);
      if (st == NULL)
        return v;
      v.kind = SVAL_STR; v.str = st;
      return v;
    }
  if (c == '|')
    {
      /* symbol with spaces |symbol| (Common Lisp) */
      const char *sym;
      size_t st0;

      sc->pos++;
      st0 = sc->pos;
      while (sc->pos < sc->len && sc->s[sc->pos] != '|')
        sc->pos++;
      if (sc->pos >= sc->len)
        return v;
      sym = s_arena (sc, sc->s + st0, sc->pos - st0);
      sc->pos++;
      if (sym == NULL)
        return v;
      v.kind = SVAL_SYM; v.str = sym;
      return v;
    }
  if (c == ':')
    {
      /* Common Lisp keyword :name */
      sc->pos++;
      {
        const char *k = s_symbol (sc);
        if (k == NULL)
          return v;
        v.kind = SVAL_KEYWORD; v.str = k;
        return v;
      }
    }
  if (c == '(')
    {
      /* (quote v) as a value: evaluates to v */
      size_t save = sc->pos;
      const char *q;

      sc->pos++;
      s_skip_ws (sc);
      q = s_symbol (sc);
      if (q != NULL && strcmp (q, "quote") == 0)
        {
          struct sval inner = s_value (sc);

          s_skip_ws (sc);
          if (s_next (sc) != ')')
            {
              v.kind = SVAL_NONE;
              return v;
            }
          return inner;
        }
      sc->pos = save;
      v.kind = SVAL_LIST;
      return v;
    }
  /* number or symbol */
  {
    size_t start = sc->pos;
    const char *tok;
    char *endp;
    double d;

    while (sc->pos < sc->len)
      {
        char ch = sc->s[sc->pos];
        if (isspace ((unsigned char) ch) || ch == '(' || ch == ')'
            || ch == '"' || ch == ';' || ch == '\'' || ch == '`' || ch == ','
            || ch == '|')
          break;
        sc->pos++;
      }
    if (sc->pos == start)
      return v;
    tok = s_arena (sc, sc->s + start, sc->pos - start);
    if (tok == NULL)
      return v;
    d = strtod (tok, &endp);
    if (endp != tok && *endp == '\0')
      {
        v.kind = SVAL_NUM; v.num = d;
        return v;
      }
    {
      const char *slash = strchr (tok, '/');
      if (slash != NULL && slash != tok)
        {
          char *e1, *e2;
          double a = strtod (tok, &e1);
          double b = strtod (slash + 1, &e2);
          if (e1 == slash && *e2 == '\0' && b != 0)
            {
              v.kind = SVAL_NUM; v.num = a / b;   /* rationnel a/b */
              return v;
            }
        }
    }
    if (strcmp (tok, "t") == 0)
      {
        v.kind = SVAL_BOOL; v.boolean = 1;
        return v;
      }
    if (strcmp (tok, "nil") == 0)
      {
        v.kind = SVAL_BOOL; v.boolean = 0;
        return v;
      }
    v.kind = SVAL_SYM; v.str = tok;
    return v;
  }
}

static struct sval
s_list_next (struct ssc *sc)
{
  s_skip_ws (sc);
  if (s_peek (sc) == ')')
    {
      sc->pos++;
      {
        struct sval v;
        v.kind = SVAL_END; v.str = NULL; v.num = 0; v.boolean = 0;
        return v;
      }
    }
  return s_value (sc);
}

static void
s_fail (struct dbt_request *req, enum dbt_invalid why, const char *detail)
{
  req->kind = DBT_REQ_INVALID;
  req->invalid = why;
  if (detail != NULL)
    {
      strncpy (req->invalid_detail, detail, DBT_MAX_KEY);
      req->invalid_detail[DBT_MAX_KEY] = '\0';
    }
}

static bool
s_num_int (struct sval v, long *out)
{
  /* Same reading as the JSON parser's span_to_nonneg_long: a finite
   * non-negative integer in range (1e3 is 1000); the magnitude guard
   * also keeps the (long) cast defined. */
  if (v.kind != SVAL_NUM || !(v.num >= 0.0 && v.num < 9.0e18))
    return false;
  if (v.num != (double) (long) v.num)
    return false;
  *out = (long) v.num;
  return true;
}

int
dbt_parse_scheme (const char *line, size_t len,
                  char *scratch, size_t scratch_cap,
                  struct dbt_request *req)
{
  struct ssc sc;
  const char *cmd;
  bool positional_done = false;
  enum dbt_kind kind;

  memset (req, 0, sizeof *req);
  req->kind = DBT_REQ_INVALID;
  req->invalid = DBT_INVALID_LINE;

  sc.s = line;
  sc.pos = 0;
  sc.len = len;
  sc.arena = scratch;
  sc.cap = scratch_cap;
  sc.used = 0;
  sc.depth = 0;

  s_skip_ws (&sc);
  if (s_peek (&sc) == '\'' || s_peek (&sc) == '`')   /* '(c) or `(c) */
    {
      sc.pos++;
      s_skip_ws (&sc);
    }
  if (s_peek (&sc) != '(')
    return 0;                                   /* not scheme */
  sc.pos++;
  s_skip_ws (&sc);
  cmd = s_symbol (&sc);
  if (cmd == NULL)
    {
      s_fail (req, DBT_INVALID_JSON, "(");
      return -1;
    }

  /* Lisp form (quote x): the quoted symbol IS the command. */
  if (strcmp (cmd, "quote") == 0)
    {
      struct sval q = s_value (&sc);

      if (q.kind != SVAL_SYM)
        {
          s_fail (req, DBT_INVALID_VALUE, "quote");
          return -1;
        }
      cmd = q.str;
    }

  if (strcmp (cmd, "status") == 0)
    kind = DBT_REQ_STATUS;
  else if (strcmp (cmd, "spec") == 0)
    kind = DBT_REQ_SPEC;
  else if (strcmp (cmd, "curate") == 0)
    kind = DBT_REQ_CURATE;
  else
    {
      s_fail (req, DBT_INVALID_VALUE, "command");
      return -1;
    }
  req->kind = kind;
  if (kind == DBT_REQ_CURATE)
    req->command = cmd;

  for (;;)
    {
      struct sval k = s_list_next (&sc);

      if (k.kind == SVAL_END)
        break;
      if (k.kind == SVAL_KEYWORD)
        {
          struct sval v = s_value (&sc);
          long n;

          if (v.kind == SVAL_NONE)
            {
              s_fail (req, DBT_INVALID_JSON, k.str);
              return -1;
            }
          if (kind == DBT_REQ_SPEC && strcmp (k.str, "name") == 0)
            {
              if (v.kind != SVAL_STR)
                { s_fail (req, DBT_INVALID_TYPE, "name"); return -1; }
              req->spec_name = s_arena (&sc, v.str, strlen (v.str));
              req->has_spec_name = true;
              continue;
            }
          if (kind == DBT_REQ_CURATE
              && (strcmp (k.str, "min_len") == 0 || strcmp (k.str, "min-len") == 0
                  || strcmp (k.str, "max_len") == 0 || strcmp (k.str, "max-len") == 0
                  || strcmp (k.str, "max_per_source") == 0
                  || strcmp (k.str, "max-per-source") == 0
                  || strcmp (k.str, "round") == 0))
            {
              if (!s_num_int (v, &n))
                { s_fail (req, DBT_INVALID_VALUE, k.str); return -1; }
              if (strcmp (k.str, "min_len") == 0 || strcmp (k.str, "min-len") == 0)
                { req->cur_min_len = n; req->cur_has_min_len = true; }
              else if (strcmp (k.str, "max_len") == 0 || strcmp (k.str, "max-len") == 0)
                { req->cur_max_len = n; req->cur_has_max_len = true; }
              else if (strcmp (k.str, "max_per_source") == 0
                       || strcmp (k.str, "max-per-source") == 0)
                { req->cur_max_per_source = n; req->cur_has_max_per_source = true; }
              else
                { req->cur_round = n; req->cur_has_round = true; }
              continue;
            }
          s_fail (req, DBT_INVALID_KEY, k.str);
          return -1;
        }
      /* positional value: a single one, for (spec "lisp") */
      if (!positional_done && kind == DBT_REQ_SPEC)
        {
          positional_done = true;
          if (k.kind != SVAL_STR)
            { s_fail (req, DBT_INVALID_TYPE, "name"); return -1; }
          req->spec_name = s_arena (&sc, k.str, strlen (k.str));
          req->has_spec_name = true;
          continue;
        }
      s_fail (req, DBT_INVALID_KEY, "keyword");
      return -1;
    }

  s_skip_ws (&sc);
  if (sc.pos != sc.len)
    {
      s_fail (req, DBT_INVALID_LINE, cmd);
      return -1;
    }

  if (kind == DBT_REQ_SPEC && !req->has_spec_name)
    {
      s_fail (req, DBT_INVALID_FIELD, "name");
      return -1;
    }
  if (kind == DBT_REQ_CURATE)
    {
      if (!req->cur_has_min_len)
        req->cur_min_len = 16;
      if (!req->cur_has_max_len)
        req->cur_max_len = 65536;
      if (!req->cur_has_max_per_source)
        req->cur_max_per_source = 0;
      if (!req->cur_has_round)
        req->cur_round = 4;
      if (req->cur_min_len > req->cur_max_len || req->cur_round > 9)
        {
          s_fail (req, DBT_INVALID_VALUE,
                  req->cur_min_len > req->cur_max_len ? "max_len" : "round");
          return -1;
        }
    }
  return 1;
}

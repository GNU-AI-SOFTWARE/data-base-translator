/* SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */

/*
 * scheme.c — Lecteur d'instructions /db en syntaxe Scheme (R7RS).
 *
 * Sous-ensemble : listes, keywords '#:', chaînes, nombres, booléens
 * #t/#f, commentaires ';'.  Commandes : (status), (spec …), (curate …).
 * Les insert/select avec une "row" JSON complexe restent en JSON (la
 * ligne ne commence alors pas par '(').
 *
 * Aucune allocation : chaînes/symboles décodés dans l'arène du caller.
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
  };

static void
s_skip_ws (struct ssc *sc)
{
  while (sc->pos < sc->len)
    {
      char c = sc->s[sc->pos];
      if (c == ';')
        {
          while (sc->pos < sc->len && sc->s[sc->pos] != '\n')
            sc->pos++;
        }
      else if (c == ' ' || c == '\t' || c == '\n' || c == '\r')
        sc->pos++;
      else
        break;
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
                 SVAL_KEYWORD, SVAL_END };

struct sval
  {
    enum sval_kind kind;
    const char *str;
    double num;
    int boolean;
  };

static struct sval
s_value (struct ssc *sc)
{
  struct sval v;
  char c;

  v.kind = SVAL_NONE; v.str = NULL; v.num = 0; v.boolean = 0;
  s_skip_ws (sc);
  c = s_peek (sc);
  if (c == '\0')
    return v;
  if (c == '\'')                              /* Lisp quote: 'x = (quote x) */
    {
      sc->pos++;
      return s_value (sc);
    }
  if (c == ')')
    {
      sc->pos++;
      v.kind = SVAL_END;
      return v;
    }
  if (c == '"')
    {
      const char *s = s_string (sc);
      if (s == NULL)
        return v;
      v.kind = SVAL_STR; v.str = s;
      return v;
    }
  if (c == '#' && sc->pos + 1 < sc->len)
    {
      char n = sc->s[sc->pos + 1];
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
  {
    size_t start = sc->pos;
    const char *tok;
    char *end;
    double d;

    while (sc->pos < sc->len)
      {
        char ch = sc->s[sc->pos];
        if (isspace ((unsigned char) ch) || ch == '(' || ch == ')'
            || ch == '"' || ch == ';')
          break;
        sc->pos++;
      }
    if (sc->pos == start)
      return v;
    tok = s_arena (sc, sc->s + start, sc->pos - start);
    if (tok == NULL)
      return v;
    d = strtod (tok, &end);
    if (end != tok && *end == '\0')
      {
        v.kind = SVAL_NUM; v.num = d;
        return v;
      }
    /* Lisp booleans: t = true, nil = false. */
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
  if (v.kind != SVAL_NUM || v.num != (double) (long) v.num || v.num < 0)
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

  s_skip_ws (&sc);
  if (s_peek (&sc) == '\'')                     /* leading quote: '(status) */
    {
      sc.pos++;
      s_skip_ws (&sc);
    }
  if (s_peek (&sc) != '(')
    return 0;                                   /* pas du scheme */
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
      /* valeur positionnelle : une seule, pour (spec "r7rs") */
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

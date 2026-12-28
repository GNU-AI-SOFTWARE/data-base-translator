/* SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */

/*
 * scheme.h — Instructions de /db en syntaxe Scheme (R7RS).
 *
 * Une ligne qui commence par '(' est une S-expression :
 *   (status)
 *   (spec "lisp")   ou   (spec #:name "lisp")
 *   (curate #:min_len 16 #:max_len 65536 #:max_per_source 0 #:round 4)
 *
 * Mêmes commandes et mêmes mots-clés que le JSON ('#:' = keyword R7RS),
 * mêmes bornes et mêmes réponses "invalid" lisibles.
 */

#ifndef DBT_SCHEME_H
#define DBT_SCHEME_H

#include "contract.h"

#include <stddef.h>

/* Retourne 1 si parsé (req rempli), 0 si la ligne ne commence pas
 * par '(' (laisser lire le JSON), -1 si S-expression invalide. */
int dbt_parse_scheme (const char *line, size_t len,
                      char *scratch, size_t scratch_cap,
                      struct dbt_request *req);

#endif /* DBT_SCHEME_H */

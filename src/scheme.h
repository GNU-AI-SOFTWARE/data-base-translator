/* SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */

/*
 * scheme.h — /db instructions in Scheme syntax (R7RS).
 *
 * A line starting with '(' is an S-expression:
 *   (status)
 *   (spec "lisp")   or   (spec #:name "lisp")
 *   (curate #:min_len 16 #:max_len 65536 #:max_per_source 0 #:round 4)
 *
 * Same commands and same keywords as the JSON ('#:' = R7RS keyword),
 * same bounds and same readable "invalid" responses.
 */

#ifndef DBT_SCHEME_H
#define DBT_SCHEME_H

#include "contract.h"

#include <stddef.h>

/* Returns 1 if parsed (req filled), 0 if the line does not start
 * with '(' (let the JSON be read), -1 if the S-expression is invalid. */
int dbt_parse_scheme (const char *line, size_t len,
                      char *scratch, size_t scratch_cap,
                      struct dbt_request *req);

#endif /* DBT_SCHEME_H */

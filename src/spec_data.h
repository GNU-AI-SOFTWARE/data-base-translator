/* SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */

/* spec_data.h — embedded table of responses for the
 * {"command": "spec", "name": ...} command (reference standards, dev
 * version).  Content generated from docs/standards/r7rs/ of the
 * GNU AI repository (sources: https://docs.scheme.org/ and the
 * official R7RS report https://standards.scheme.org/official/r7rs.pdf). */

#ifndef DBT_SPEC_DATA_H
#define DBT_SPEC_DATA_H

#include <stddef.h>

/* Embedded JSON response for spec NAME; NULL if unknown.
 * LEN receives the length in bytes (without the trailing NUL). */
const char *dbt_spec_response (const char *name, size_t *len);

#endif /* DBT_SPEC_DATA_H */

/* SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */

/* spec_data.h — table embarquée des réponses de la commande
 * {"command": "spec", "name": ...} (standards de référence, version
 * de developpement).  Contenu généré depuis docs/standards/r7rs/ du
 * dépôt GNU AI (sources : https://docs.scheme.org/ et le rapport
 * officiel R7RS https://standards.scheme.org/official/r7rs.pdf). */

#ifndef DBT_SPEC_DATA_H
#define DBT_SPEC_DATA_H

#include <stddef.h>

/* Réponse JSON embarquée pour la spec NAME ; NULL si inconnue.
 * LEN reçoit la longueur en octets (sans le NUL final). */
const char *dbt_spec_response (const char *name, size_t *len);

#endif /* DBT_SPEC_DATA_H */

/* SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
 */

/*
 * debuglog.h — Phase 9.4: structured debug logging for the GNU AI stack.
 *
 * Features:
 *   - Log levels: DEBUG, INFO, WARN, ERROR, FATAL
 *   - Structured fields: component, tenant_id, run_id, node, key=value pairs
 *   - Log rotation: max size + max files, with timestamped rotation
 *   - Output: file + optional stderr (for debugging)
 *   - Thread-safe (mutex) for multi-threaded translators
 *   - Zero-allocation fast path when level is filtered out
 *
 * Usage:
 *   debuglog_init("/var/log/gnuai/orchestrator.log", DEBUGLOG_LEVEL_DEBUG,
 *                 10*1024*1024, 5, true);
 *   debuglog(DEBUGLOG_INFO, "orchestrator", "run submitted",
 *            "tenant_id", "42", "run_id", "123", NULL);
 *   debuglog_shutdown();
 */

#ifndef GNUAI_DEBUGLOG_H
#define GNUAI_DEBUGLOG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

typedef enum
  {
    DEBUGLOG_DEBUG = 0,
    DEBUGLOG_INFO,
    DEBUGLOG_WARN,
    DEBUGLOG_ERROR,
    DEBUGLOG_FATAL
  } debuglog_level_t;

/* Initialize the logger.
 *   path      — log file path (NULL = stderr only)
 *   min_level — minimum level to log
 *   max_size  — max file size in bytes before rotation (0 = no rotation)
 *   max_files — number of rotated files to keep (0 = no limit)
 *   to_stderr — also write to stderr
 * Returns 0 on success, -1 on failure. */
int debuglog_init (const char *path, debuglog_level_t min_level,
                  size_t max_size, int max_files, bool to_stderr);

/* Shutdown the logger (flush + close). */
void debuglog_shutdown (void);

/* Change the minimum level at runtime. */
void debuglog_set_level (debuglog_level_t level);

/* The main logging function.  Fields are key-value pairs terminated
 * by NULL.  Example:
 *   debuglog(DEBUGLOG_INFO, "db", "insert ok",
 *            "table", "runs", "id", "42", "tenant_id", "1", NULL);
 */
void debuglog (debuglog_level_t level, const char *component,
               const char *message, ...) __attribute__ ((sentinel));

/* Convenience macros with varargs for fields */
#define debuglog_fields(level, comp, msg, ...) \
    debuglog (level, comp, msg, ##__VA_ARGS__, NULL)

/* Level to string */
const char *debuglog_level_str (debuglog_level_t level);

/* Current log file path (for status endpoints) */
const char *debuglog_path (void);

#endif /* GNUAI_DEBUGLOG_H */

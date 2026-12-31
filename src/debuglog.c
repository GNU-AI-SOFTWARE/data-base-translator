/* SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
 */

/*
 * debuglog.c — Phase 9.4: structured debug logging implementation.
 *
 * Log line format (one line per entry, easy to grep/parse):
 *   2026-12-11T08:30:15Z [INFO ] [orchestrator] run submitted tenant_id=42 run_id=123
 *
 * Rotation: when the file exceeds max_size, rename to .1, .2, ...
 * keeping max_files old files.  Rotation is atomic (rename).
 */

#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "debuglog.h"

#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static struct
  {
    FILE *file;
    char path[512];
    debuglog_level_t min_level;
    size_t max_size;
    int max_files;
    bool to_stderr;
    pthread_mutex_t mutex;
    bool initialized;
  } log_state = { .mutex = PTHREAD_MUTEX_INITIALIZER };

static const char *level_names[] = { "DEBUG", "INFO", "WARN", "ERROR", "FATAL" };
static const char *level_colors[] = { "\033[36m", "\033[32m", "\033[33m", "\033[31m", "\033[1;31m" };
#define COLOR_RESET "\033[0m"

const char *
debuglog_level_str (debuglog_level_t level)
{
  if (level < DEBUGLOG_DEBUG || level > DEBUGLOG_FATAL)
    return "UNKNOWN";
  return level_names[level];
}

int
debuglog_init (const char *path, debuglog_level_t min_level,
               size_t max_size, int max_files, bool to_stderr)
{
  pthread_mutex_lock (&log_state.mutex);
  if (log_state.initialized)
    {
      pthread_mutex_unlock (&log_state.mutex);
      return -1;
    }

  log_state.min_level = min_level;
  log_state.max_size = max_size;
  log_state.max_files = max_files;
  log_state.to_stderr = to_stderr;

  if (path != NULL)
    {
      snprintf (log_state.path, sizeof log_state.path, "%s", path);
      log_state.file = fopen (path, "a");
      if (log_state.file == NULL)
        {
          pthread_mutex_unlock (&log_state.mutex);
          return -1;
        }
      setvbuf (log_state.file, NULL, _IOLBF, 0);  /* line buffered */
    }

  log_state.initialized = true;
  pthread_mutex_unlock (&log_state.mutex);
  return 0;
}

void
debuglog_shutdown (void)
{
  pthread_mutex_lock (&log_state.mutex);
  if (log_state.file != NULL)
    {
      fclose (log_state.file);
      log_state.file = NULL;
    }
  log_state.initialized = false;
  pthread_mutex_unlock (&log_state.mutex);
}

void
debuglog_set_level (debuglog_level_t level)
{
  pthread_mutex_lock (&log_state.mutex);
  log_state.min_level = level;
  pthread_mutex_unlock (&log_state.mutex);
}

const char *
debuglog_path (void)
{
  return log_state.path[0] != '\0' ? log_state.path : NULL;
}

/* Rotate the log file if it exceeds max_size */
static void
rotate_if_needed (void)
{
  if (log_state.max_size == 0 || log_state.file == NULL)
    return;

  struct stat st;
  if (fstat (fileno (log_state.file), &st) != 0)
    return;
  if ((size_t) st.st_size < log_state.max_size)
    return;

  fclose (log_state.file);
  log_state.file = NULL;

  /* Shift old files: .N -> .N+1 */
  if (log_state.max_files > 0)
    {
      for (int i = log_state.max_files - 1; i >= 1; i--)
        {
          char old[600], new[600];
          snprintf (old, sizeof old, "%s.%d", log_state.path, i);
          snprintf (new, sizeof new, "%s.%d", log_state.path, i + 1);
          rename (old, new);
        }
      char first[600];
      snprintf (first, sizeof first, "%s.1", log_state.path);
      rename (log_state.path, first);
    }
  else
    {
      /* No limit: just truncate */
      truncate (log_state.path, 0);
    }

  log_state.file = fopen (log_state.path, "a");
  if (log_state.file != NULL)
    setvbuf (log_state.file, NULL, _IOLBF, 0);
}

void
debuglog (debuglog_level_t level, const char *component,
          const char *message, ...)
{
  /* Validate the level FIRST: level_names[]/level_colors[] are indexed
   * by it below, an out-of-range value would read out of bounds. */
  if (level < DEBUGLOG_DEBUG || level > DEBUGLOG_FATAL)
    level = DEBUGLOG_ERROR;
  if (level < log_state.min_level)
    return;

  pthread_mutex_lock (&log_state.mutex);

  /* Timestamp: ISO 8601 UTC */
  char ts[32];
  time_t now = time (NULL);
  struct tm tm_utc;
  gmtime_r (&now, &tm_utc);
  strftime (ts, sizeof ts, "%Y-%m-%dT%H:%M:%SZ", &tm_utc);

  /* Build the line: TS [LEVEL] [component] message key=value ... */
  char line[4096];
  int off = snprintf (line, sizeof line, "%s [%-5s] [%-16s] %s",
                       ts, level_names[level], component, message);

  /* Append key=value fields from varargs */
  va_list ap;
  va_start (ap, message);
  const char *key;
  while (off < (int) sizeof line - 64 && (key = va_arg (ap, const char *)) != NULL)
    {
      const char *val = va_arg (ap, const char *);
      if (val == NULL)
        val = "(null)";
      off += snprintf (line + off, sizeof line - off, " %s=%s", key, val);
    }
  va_end (ap);

  if (off < (int) sizeof line - 2)
    {
      line[off++] = '\n';
      line[off] = '\0';
    }
  else
    {
      line[sizeof line - 2] = '\n';
      line[sizeof line - 1] = '\0';
    }

  /* Write to file */
  if (log_state.file != NULL)
    {
      rotate_if_needed ();
      fputs (line, log_state.file);
      fflush (log_state.file);
    }

  /* Write to stderr with colors */
  if (log_state.to_stderr)
    {
      fprintf (stderr, "%s%s%s [%-5s] [%-16s] %s%s",
               level_colors[level], ts, COLOR_RESET,
               level_names[level], component, message, COLOR_RESET);
      /* Append fields without colors */
      va_start (ap, message);
      while ((key = va_arg (ap, const char *)) != NULL)
        {
          const char *val = va_arg (ap, const char *);
          fprintf (stderr, " %s=%s", key, val ? val : "(null)");
        }
      va_end (ap);
      fputc ('\n', stderr);
      fflush (stderr);
    }

  pthread_mutex_unlock (&log_state.mutex);

  if (level == DEBUGLOG_FATAL)
    abort ();
}

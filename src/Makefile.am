# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>

# --- The heart of the contract ------------------------------------------
# contract.c (JSON line parser, responses), storage.c (states,
# counters, embedded DDL) and ops.c (one line -> one response engine)
# are pure C23/POSIX.  The libpq driver (storage_pg.c)
# is linked only when configure found it — without it the binary
# stays compilable, the status stays readable and honest.  The
# library is also what the test suite links against.
noinst_LIBRARIES = libdbtcore.a

libdbtcore_a_SOURCES = \
    contract.c \
    curate.c \
    sha256.c \
    storage.c \
    ops.c \
    debuglog.c \
    spec_data.c \
    scheme.c

# The internal headers are part of the core library: listing them
# here puts them in the distribution so the VPATH builds of
# `make distcheck` compile from the released tarball.
noinst_HEADERS = \
    contract.h \
    curate.h \
    ops.h \
    sha256.h \
    storage.h \
    storage_pg.h \
    debuglog.h \
    spec_data.h \
    scheme.h

if HAVE_LIBPQ
libdbtcore_a_SOURCES += storage_pg.c
libdbtcore_a_CPPFLAGS = $(AM_CPPFLAGS) $(LIBPQ_CFLAGS)
endif

AM_CPPFLAGS = -I$(top_srcdir)/src
AM_CFLAGS = $(C23_CFLAGS) -Wall -Wextra

bin_PROGRAMS = db-translator

# --- The binary's face, depending on the system --------------------------
# On GNU/Hurd, main-hurd.c follows the canonical structure of a
# trivfs translator (trivfs_startup then server loop) and
# trivfs-hooks.c implements the trivfs_S_* of the line protocol ;
# the verification binary (main.c, the same engine on the standard
# streams) is built under the name db-translator-repl: it is what
# the test suite drives (make check must stay green
# on Hurd as everywhere else).
if ON_HURD
bin_PROGRAMS += db-translator-repl

db_translator_SOURCES = trivfs-hooks.c main-hurd.c
db_translator_CPPFLAGS = $(AM_CPPFLAGS) -DON_HURD $(LIBPQ_CFLAGS)
db_translator_LDADD = libdbtcore.a -ltrivfs -lfshelp -lports -lm \
                      -lshouldbeinlibc $(LIBPQ_LIBS)

db_translator_repl_SOURCES = main.c
db_translator_repl_CPPFLAGS = $(AM_CPPFLAGS) $(LIBPQ_CFLAGS)
db_translator_repl_LDADD = libdbtcore.a $(LIBPQ_LIBS) -lm
else
db_translator_SOURCES = main.c
db_translator_CPPFLAGS = $(AM_CPPFLAGS) $(LIBPQ_CFLAGS)
db_translator_LDADD = libdbtcore.a $(LIBPQ_LIBS) -lm
endif

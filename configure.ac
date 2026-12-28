# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>

AC_INIT([data-base-translator], m4_esyscmd([cat VERSION | tr -d ' 
']), [claire@gnu-ai.org])
AC_CONFIG_SRCDIR([src/main.c])
AM_INIT_AUTOMAKE([-Wall -Werror foreign subdir-objects])

AC_CANONICAL_HOST

# System extensions (POSIX/XSI): defines _GNU_SOURCE etc. in config.h.
# Required by the POSIX.1-2008 interfaces used from phase 1.  This
# macro must run before anything that compiles.
AC_USE_SYSTEM_EXTENSIONS

AC_PROG_CC
AM_PROG_AR
AC_PROG_RANLIB

# The project is written in C23; some compilers still call this
# mode "c2x".  Require one of the two (same policy as
# httpfs-translator, for a homogeneous stack).
AC_CACHE_CHECK([whether the C compiler accepts C23], [dbt_cv_c23], [
  dbt_cv_c23=no
  for dbt_flag in -std=c23 -std=c2x; do
    dbt_save_CFLAGS=$CFLAGS
    CFLAGS="$CFLAGS $dbt_flag"
    AC_COMPILE_IFELSE(
      [AC_LANG_PROGRAM([[
        constexpr int dbt_c23_test = 1;
        static void *dbt_c23_p = nullptr;]],
        [[return dbt_c23_p == nullptr ? dbt_c23_test : 0;]])],
      [dbt_cv_c23=$dbt_flag])
    CFLAGS=$dbt_save_CFLAGS
    test "x$dbt_cv_c23" != xno && break
  done])
AS_IF([test "x$dbt_cv_c23" = xno],
      [AC_MSG_ERROR([a C23 compiler is required (GCC 13 or newer)])])
AC_SUBST([C23_CFLAGS], [$dbt_cv_c23])

AC_CONFIG_HEADERS([config.h])

# --- GNU/Hurd or not ----------------------------------------------------
# The heart of the contract (contract.c, ops.c, storage.c) is pure
# C23/POSIX and compiles everywhere; only the trivfs server loop and
# the linking of the Hurd libraries are specific to
# GNU/Hurd.  The host system decides which face is linked:
#   - gnu*/mach*  : main-hurd.c + trivfs-hooks.c (/db translator) ;
#   - otherwise   : main.c (verification binary on stdio —
#                   useful for `make check` and for continuous
#                   compilation on the other POSIX systems).
case "$host_os" in
  gnu*|mach*) hurd_system=yes ;;
  *)          hurd_system=no ;;
esac
AM_CONDITIONAL([ON_HURD], [test "x$hurd_system" = xyes])

# libpq is the contract of this translator (PLAN.md section 3): the
# driver is linked when present, and HAVE_LIBPQ announces it to the
# code.  Like libmicrohttpd in httpfs-translator,
# its absence is a warning, not an error: without a driver the
# binary stays compilable and testable (readable status, writes
# failing as transport errors), and the stack stays compilable everywhere.
PKG_CHECK_MODULES([LIBPQ], [libpq >= 12.0],
                  [have_libpq=yes], [have_libpq=no])
AM_CONDITIONAL([HAVE_LIBPQ], [test "x$have_libpq" = xyes])
AS_IF([test "x$have_libpq" = xyes],
      [AC_DEFINE([HAVE_LIBPQ], [1],
                 [Define to 1 when the libpq driver is linked in.])],
      [AC_MSG_WARN([libpq not found: the status stays readable, every write fails as EIO])])

AC_CONFIG_FILES([
    Makefile
    src/Makefile
    tests/Makefile
])
AC_OUTPUT

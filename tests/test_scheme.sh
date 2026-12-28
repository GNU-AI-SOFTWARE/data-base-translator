#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
#
# REGRESSION SUITE for the Scheme/Lisp instruction syntax of /db
# (src/scheme.c): (status), (spec ...), (curate ...), the Lisp
# spellings t/nil, quote ' and (quote ...), line comments ';', and
# the invalid shapes that must answer {"invalid": ...} without crash.

set -u

BINARY="${1:-../src/db-translator}"
if [ -z "${1:-}" ] && [ -x ../src/db-translator-repl ] \
   && ../src/db-translator-repl --version >/dev/null 2>&1; then
    BINARY=../src/db-translator-repl
fi
FAIL=0

say() { printf '%s\n' "$*"; }
fail() { say "test_scheme: FAIL: $*"; FAIL=1; }

if [ ! -x "$BINARY" ]; then
    say "test_scheme: SKIP: $BINARY not built"
    exit 77
fi

check() {
    line="$1"; pat="$2"
    OUT=$(printf '%s\n' "$line" | "$BINARY" 2>/dev/null)
    printf '%s' "$OUT" | grep -q "$pat" \
        || fail "line [$line] must match [$pat], got: $OUT"
}

# --- valid ------------------------------------------------------------
check '(status)'                        '^{"connected":'
check '(spec "common-lisp")'                   '"command": "spec"'
check '(spec #:name "common-lisp")'            '"spec": "common-lisp"'
# (curate ...) is valid but without PostgreSQL the transport fails (no
# response line): the parse is covered by the invalid case below.
check "'(status)"                        '^{"connected":'
check '(quote status)'                   '^{"connected":'
check "'(spec \"common-lisp\")"                '"spec": "common-lisp"'
check '; commentaire
(status)'                              '^{"connected":'

# --- invalid: readable answers, never a crash -------------------------
check '(bogus)'                         '{"invalid": "command"}'
check '(spec)'                          '{"invalid": "name"}'
check '(spec #:name "r8rs")'             '{"invalid": "spec"}'
check '(curate #:round 99)'            '{"invalid": "round"}'
check '(status'                         '{"invalid":'
check '(status))'                       '{"invalid":'
check '(status) extra'                  '{"invalid":'
check '("x")'                           '{"invalid":'

# --- Common Lisp reader forms ------------------------------------------
check '#| bloc #| imbrique |# |# (status)'       '^{"connected":'
check '`(status)'                                '^{"connected":'
check '(spec :name "common-lisp")'                       '"spec": "common-lisp"'
check "(quote (spec))"                           '{"invalid": "quote"}'

if [ "$FAIL" = 0 ]; then
    say "test_scheme: OK"
    exit 0
fi
exit 1

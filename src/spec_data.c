/* SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */

/* spec_data.c — generated from docs/standards/common-lisp/ (GNU AI repo):
 * all Common Lisp language features of the ANSI standard (HyperSpec
 * https://www.lispworks.com/documentation/HyperSpec/Front/) and of
 * CLtL2 (https://www.cs.cmu.edu/Groups/AI/html/cltl/cltl2.html). */

#include "spec_data.h"

#include <string.h>

static const char spec_common_lisp_json[] =
  "{\"command\": \"spec\", \"spec\": \"common-lisp\", \"title\": \"ANSI Common Lisp \\u2014 INCITS 226-1994 (X3.226-1994), HyperSpec 7.0\", \"language\": \"common-lisp\", \"version\": \"1994\", \"url\": \"https://www.lispworks.com/documentation/HyperSpec/Front/\", \"docs\": \"https://www.cs.cmu.edu/Groups/AI/html/cltl/cltl2.html\", \"packages\": [\"COMMON-LISP (surnom CL) \\u2014 ~1000 symboles externes (fonctions, macros, special operators, variables)\", \"COMMON-LISP-USER (surnom CL-USER) \\u2014 paquetage utilisateur par defaut\", \"KEYWORD \\u2014 symboles auto-evalues\"], \"clhs_chapters\": [\"1 Introduction\", \"2 Syntax\", \"3 Evaluation and Compilation\", \"4 Types and Classes\", \"5 Data and Control Flow\", \"6 Iteration\", \"7 Objects\", \"8 Structures\", \"9 Conditions\", \"10 Symbols\", \"11 Packages\", \"12 Numbers\", \"13 Characters\", \"14 Conses\", \"15 Arrays\", \"16 Strings\", \"17 Sequences\", \"18 Hash Tables\", \"19 Filenames\", \"20 Files\", \"21 Streams\", \"22 Printer\", \"23 Reader\", \"24 System Construction\", \"25 Environment\", \"26 Common Lisp Object System (CLOS)\"], \"features\": [\"CLOS : classes, fonctions generiques, methodes, multi-methodes, MOP (Meta-Object Protocol)\", \"systeme de conditions et restarts (define-condition, handler-bind, restart-case)\", \"macros (defmacro, backquote/quasiquote, macros de lecture)\", \"deux espaces de noms (fonctions/valeurs) et paquetages (packages, symboles)\", \"portee dynamique (variables speciales, defvar) et lexicale\", \"valeurs de retour multiples (values, multiple-value-bind)\", \"boucle LOOP et directive de formatage FORMAT\", \"arithmetique rationnelle et en virgule flottante, nombres complexes"
  "\", \"tableaux ajustables, chaines Unicode, sequences generiques\", \"lecture/ecriture S-expression (reader/printer), compilation vers code natif (compile)\", \"introspection et environnement (describe, apropos, room, time)\"], \"books\": [{\"title\": \"Common Lisp the Language, 2nd Edition (Steele) \\u2014 reference du langage pre-ANSI, base de la norme\", \"url\": \"https://www.cs.cmu.edu/Groups/AI/html/cltl/cltl2.html\"}, {\"title\": \"Practical Common Lisp (Seibel) \\u2014 tutoriel moderne\", \"url\": \"https://gigamonkeys.com/book/\"}, {\"title\": \"On Lisp (Graham) \\u2014 macros avancees\", \"url\": \"http://www.paulgraham.com/onlisp.html\"}, {\"title\": \"Let Over Lambda (Hoyte) \\u2014 macros, continuations, CLOS avance\", \"url\": \"https://letoverlambda.com/\"}, {\"title\": \"ANSI Common Lisp HyperSpec 7.0 \\u2014 forme hypertexte officielle de la norme\", \"url\": \"https://www.lispworks.com/documentation/HyperSpec/Front/\"}], \"implementations\": [\"SBCL\", \"Clozure CL (CCL)\", \"Allegro CL\", \"LispWorks\", \"CLISP\", \"ECL\", \"ABCL (JVM)\", \"Clasp\"], \"source\": \"https://www.lispworks.com/documentation/HyperSpec/Front/ + https://www.cs.cmu.edu/Groups/AI/html/cltl/cltl2.html\"}";

const char *
dbt_spec_response (const char *name, size_t *len)
{
  if (name != NULL && (strcmp (name, "common-lisp") == 0
                           || strcmp (name, "ansi-cl") == 0
                           || strcmp (name, "cl") == 0
                           || strcmp (name, "lisp") == 0)) /* lisp: generic alias */
    {
      *len = sizeof spec_common_lisp_json - 1;
      return spec_common_lisp_json;
    }
  return NULL;
}

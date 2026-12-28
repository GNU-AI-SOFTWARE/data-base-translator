<!--
SPDX-License-Identifier: GPL-3.0-or-later
SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
-->

# Project versioning (GNU AI)

## Rules

- A single **`VERSION`** file at the root of each repository: the
  semver `X.Y.Z` version of the package. It is the **source of truth**.
- `configure.ac` reads it: `AC_INIT([pkg], m4_esyscmd([cat VERSION | tr -d ' \n']), ...)`.
  Never edit the version by hand in `configure.ac`: the code does
  `#define VERSION PACKAGE_VERSION` (coming from `config.h`).
- The five translators form a **stack**: a stack release bumps *all*
  the repositories of the org with the same version:
  `scripts/release.sh 1.0.0 --all /path/to/clones`.
- Each release = commit `release: vX.Y.Z` + **annotated tag `vX.Y.Z`**
  (immutable, never rewritten, never forced) + section
  `## [X.Y.Z] — YYYY-MM-DD` in `CHANGELOG.md` (*Keep a
  Changelog* format), inserted as the **first** `## [X.Y.Z]` section of
  the file (that is the one the CI gate reads).
- `scripts/check-version.sh` (CI gate) checks: strict semver,
  `CHANGELOG.md` consistency, consistency of the latest `v*` tag.

## Usage

```sh
scripts/release.sh patch                 # 0.1.0 -> 0.1.1, this repo
scripts/release.sh minor                 # 0.1.0 -> 0.2.0
scripts/release.sh iterate               # auto iteration: 0.1.0 -> 0.1.1 -> 0.1.2 ...
scripts/release.sh 1.0.0                 # explicit version
scripts/release.sh 1.0.0 --all ~/gnu-ai  # the whole org stack
scripts/version.sh                       # current version
scripts/version.sh --next                # next iterative version
sh scripts/check-version.sh              # local check (also in CI)
git push origin main v1.0.0              # after a release
```

## Iterative versioning

The starting version is **0.1.0**. At each development iteration
(a "fix → test → ship" cycle), the patch is incremented
automatically:

```sh
scripts/version.sh --next                          # next version: 0.1.0 -> 0.1.1
scripts/release.sh iterate                         # cut the iteration: 0.1.0 -> 0.1.1
scripts/release.sh iterate --all ~/clones-org      # the whole stack at once
git push origin main v0.1.1                        # push branch + tag
```

Sequence: 0.1.0 → 0.1.1 → 0.1.2 → … The larger milestones remain
available: `minor` (0.1.x → 0.2.0), `major` (→ 1.0.0) or an
explicit `X.Y.Z` version. `iterate` is semantically `patch`, but the
name makes the iterative cycle explicit in the history (`release:
v0.1.1`, `v0.1.2`, …). At each iteration, the CI gate
`check-version.sh` keeps `VERSION`, `CHANGELOG.md` and the latest `v*`
tag consistent, and the binary shows the new version via
`PACKAGE_VERSION` after recompilation (e.g. banner « inference (GNU AI) 0.1.1 »).

## Why a VERSION file

Previously, the version was written by hand in `AC_INIT` *and* hardcoded
in the code (`#define VERSION "0.1.0"`): the two diverged at every
forgotten release. Now `autogen.sh` regenerates `configure`
from `VERSION`, `config.h` carries `PACKAGE_VERSION`, and the binary
shows the right version via `--version`. One place to edit,
zero divergence possible.

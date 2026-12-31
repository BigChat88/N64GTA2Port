#!/usr/bin/env bash
# Prepares the engine: downloads gta2_re (the GTA 2 decompilation) at the pinned commit, applies the N64 patch
# and generates the upper/lowercase compatibility headers. Run ONCE after cloning.
#   bash setup_engine.sh            (use --force to redo from scratch)
set -euo pipefail
cd "$(dirname "$0")"

UPSTREAM="https://github.com/CriminalRETeam/gta2_re.git"
PIN="02de8beeb766644417f195d360eba33af0ee491f"
DEST="src/gta2_re"

if [ -e "$DEST/Source" ]; then
  if [ "${1:-}" = "--force" ]; then
    echo "Redoing $DEST ..."; rm -rf "$DEST"
  else
    echo "$DEST already exists. To redo it: bash setup_engine.sh --force"; exit 0
  fi
fi

for t in git patch; do command -v "$t" >/dev/null || { echo "ERROR: install '$t' (e.g.: sudo apt install git patch)"; exit 1; }; done

mkdir -p "$DEST"
git -C "$DEST" init -q
git -C "$DEST" remote add origin "$UPSTREAM"
echo "Downloading gta2_re ($PIN) ..."
git -C "$DEST" fetch -q --depth 1 origin "$PIN"
git -C "$DEST" checkout -q FETCH_HEAD

echo "Applying assets/patches/gta2_re_n64.patch ..."
patch -p1 -d "$DEST" --dry-run -s < assets/patches/gta2_re_n64.patch >/dev/null || { echo "ERROR: the patch does not apply to this commit."; exit 1; }
patch -p1 -d "$DEST" -s < assets/patches/gta2_re_n64.patch

# The 2 headers whose names differ in case (for case-sensitive file systems). They only include the real one: with copies, "#pragma once"
# takes both for the same file only if their dates match to the second, so the build failed now and then with "redefinition of..."
mkdir -p src/compat_ci
printf '#pragma once\n#include "../gta2_re/Source/fix16.hpp"\n'       > src/compat_ci/Fix16.hpp
printf '#pragma once\n#include "../gta2_re/Source/miss2_0x11C.hpp"\n' > src/compat_ci/miss2_0x11c.hpp

echo "Engine ready. Next step: see README.md (Compile from source)."

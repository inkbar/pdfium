#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Edward Coleridge Smith
#
# Packs a native build into inkbar/out/inkbar-pdfium-<target>-<tag>.tar.gz and prints its SHA-256.
# Usage: inkbar/package-native.sh <target> <tag>. Run inkbar/build-native.sh <target> first, and
# have the manifest.json that inkbar/write-manifest.sh writes in inkbar/out. Needs GNU tar, jq and
# a host C compiler.
set -euo pipefail

TARGET="${1:?usage: package-native.sh <target> <tag>}"
TAG="${2:?usage: package-native.sh <target> <tag>}"
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$REPO"

OUT=inkbar/out
BUILD="out/embedpdf-runtime/$TARGET"
LIB="$OUT/$TARGET/libinkbar-pdfium.a"
LICENSES="$OUT/$TARGET/THIRD_PARTY_LICENSES"
COMPILER="$OUT/$TARGET/compiler"
ARCHIVE="$OUT/inkbar-pdfium-$TARGET-$TAG.tar.gz"
CC="${CC:-cc}"

fail() {
  echo "package-native.sh: $*" >&2
  exit 1
}
for f in "$LIB" "$LICENSES" "$COMPILER" "$BUILD/args.gn" "$OUT/manifest.json"; do
  [[ -f "$f" ]] || fail "$f not found."
done
[[ "$(jq -r .version "$OUT/manifest.json")" == "$TAG" ]] ||
  fail "$OUT/manifest.json is not for $TAG. Run inkbar/write-manifest.sh $TAG."
[[ "$(jq -r .forkCommit "$OUT/manifest.json")" == "$(git rev-parse HEAD)" ]] ||
  fail "$OUT/manifest.json was written for another commit."

SCRATCH="$(mktemp -d "$OUT/package.XXXXXX")"
trap 'rm -rf "$SCRATCH"' EXIT
STAGE="$SCRATCH/stage"
mkdir -p "$STAGE/lib" "$STAGE/include"
cp "$LIB" "$STAGE/lib/"
cp LICENSE NOTICE "$LICENSES" "$STAGE/"

# Every header of this repository that inkbar.h reaches, at the path it is included by.
"$CC" -M -I. -x c inkbar/inkbar.h | tr -d '\\' | tr -s '[:space:]' '\n' |
  sed -n 's#^\(\./\)\{0,1\}\(\(inkbar\|public\)/.*\.h\)$#\2#p' | sort -u > "$SCRATCH/headers"
[[ -s "$SCRATCH/headers" ]] || fail "found no headers."
while read -r header; do
  install -D -m 644 "$header" "$STAGE/include/$header"
done < "$SCRATCH/headers"

# The arguments are this build's own. The rest is the release's, the module's hash included.
jq --arg target "$TARGET" --arg gnArgs "$(tr '\n' ' ' < "$BUILD/args.gn" | sed 's/ $//')" \
  --arg compiler "$(cat "$COMPILER")" --arg librarySha256 "$(sha256sum "$LIB" | cut -d' ' -f1)" \
  '.gnArgs = $gnArgs | . + {target: $target, compiler: $compiler, librarySha256: $librarySha256}' \
  "$OUT/manifest.json" > "$STAGE/manifest.json"

# Fixed order, owner, modes and mtime keep the archive reproducible. gzip -n drops the timestamp.
tar --sort=name --owner=0 --group=0 --numeric-owner --mode='u=rwX,go=rX' --mtime='@0' -C "$STAGE" -cf - \
  LICENSE NOTICE THIRD_PARTY_LICENSES include lib manifest.json | gzip -9 -n > "$ARCHIVE"

# The archive must do without the checkout: a program compiles against its headers alone.
CHECK="$SCRATCH/check"
mkdir "$CHECK"
tar -xzf "$ARCHIVE" -C "$CHECK"
for f in LICENSE NOTICE THIRD_PARTY_LICENSES manifest.json lib/libinkbar-pdfium.a; do
  [[ -s "$CHECK/$f" ]] || fail "the archive has no $f, or an empty one."
done
echo '#include "inkbar/inkbar.h"' > "$CHECK/check.c"
(cd "$CHECK" && "$CC" -Werror -fsyntax-only -Iinclude check.c) || fail "the archive's headers do not compile."

sha256sum "$ARCHIVE" | cut -d' ' -f1

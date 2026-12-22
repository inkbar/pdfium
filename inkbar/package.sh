#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Edward Coleridge Smith
#
# Packs the build output into inkbar/out/inkbar-pdfium-wasm32-<tag>.tar.gz and prints its SHA-256.
# Usage: inkbar/package.sh <tag>. Run inkbar/write-manifest.sh first. Needs GNU tar.
set -euo pipefail

TAG="${1:?usage: package.sh <tag>}"
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$REPO"

OUT=inkbar/out
BUILD=out/embedpdf-runtime/wasm32
EMSCRIPTEN=third_party/emsdk/upstream/emscripten
ARCHIVE="$OUT/inkbar-pdfium-wasm32-$TAG.tar.gz"
for f in inkbar-pdfium.wasm inkbar-pdfium.mjs exports.txt manifest.json; do
  [[ -f "$OUT/$f" ]] || { echo "package.sh: $OUT/$f not found." >&2; exit 1; }
done

fail() {
  echo "package.sh: $*" >&2
  exit 1
}

source inkbar/licences.sh

DEPS="$(mktemp)"
trap 'rm -f "$DEPS"' EXIT
LICENSES="$OUT/THIRD_PARTY_LICENSES"
{
  echo 'Third-party software in inkbar-pdfium.wasm and inkbar-pdfium.mjs.'
  echo 'Each section names a library and the file its licence text comes from.'
  echo
  library_licences "$BUILD" "$DEPS"
  # Emscripten links its own C library, C++ library and compiler runtime into the module.
  section 'Emscripten' "$EMSCRIPTEN/LICENSE"
  section 'musl libc (Emscripten)' "$EMSCRIPTEN/system/lib/libc/musl/COPYRIGHT"
  section 'libc++ (Emscripten)' "$EMSCRIPTEN/system/lib/libcxx/LICENSE.TXT"
  section 'libc++abi (Emscripten)' "$EMSCRIPTEN/system/lib/libcxxabi/LICENSE.TXT"
  section 'compiler-rt (Emscripten)' "$EMSCRIPTEN/system/lib/compiler-rt/LICENSE.TXT"
} > "$LICENSES"

STAGE="$(mktemp -d)"
trap 'rm -rf "$STAGE" "$DEPS"' EXIT
cp "$OUT/inkbar-pdfium.wasm" "$OUT/inkbar-pdfium.mjs" "$OUT/exports.txt" "$OUT/manifest.json" "$LICENSES" LICENSE NOTICE "$STAGE/"

# Fixed order, owner and mtime keep the archive reproducible. gzip -n drops the timestamp.
tar --sort=name --owner=0 --group=0 --numeric-owner --mtime='@0' -C "$STAGE" -cf - \
  LICENSE NOTICE THIRD_PARTY_LICENSES exports.txt inkbar-pdfium.mjs inkbar-pdfium.wasm manifest.json |
  gzip -9 -n > "$ARCHIVE"
COUNT="$(tar -tzf "$ARCHIVE" | wc -l)"
(( COUNT == 7 )) || fail "the archive holds $COUNT files, not 7."

sha256sum "$ARCHIVE" | cut -d' ' -f1

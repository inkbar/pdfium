#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Edward Coleridge Smith
#
# The part of build-native.sh that compiles. Usage: inkbar/compile-native.sh <target>
# Runs inside the Alpine container, with the repository root as the working directory and
# PDFium's dependencies fetched.
set -euo pipefail

TARGET="${1:?usage: compile-native.sh <target>}"
MACHINE="$(uname -m)"
TOOLS=/opt/tools
NINJA=/usr/lib/ninja-build/bin/ninja

mkdir -p "$TOOLS"
export PATH="$TOOLS:$PATH"
git config --global --add safe.directory "*"

# GN calls the compiler by the musl toolchain prefix.
for tool in gcc g++ ar nm readelf; do
  ln -sfn "/usr/bin/$tool" "$TOOLS/$MACHINE-linux-musl-$tool"
done
# The gn package brings samurai, whose ninja prints no dependency log, which the licences are read from.
ln -sfn "$NINJA" "$TOOLS/ninja"

# PDFium's build files need the GN revision DEPS names. Its binary is built for glibc, and Alpine's
# package is another revision, so it is built here once and kept.
GN_REVISION="$(sed -n "s/^ *'gn_version': 'git_revision:\([0-9a-f]*\)',\$/\1/p" DEPS)"
[[ -n "$GN_REVISION" ]] || { echo "compile-native.sh: no gn_version in DEPS." >&2; exit 1; }
GN="$PWD/.embedpdf-runtime/gn-$MACHINE-$GN_REVISION"
if [[ ! -x "$GN" ]]; then
  rm -rf /opt/gn
  git clone -q https://gn.googlesource.com/gn /opt/gn
  git -C /opt/gn checkout -q "$GN_REVISION"
  (cd /opt/gn && CC=gcc CXX=g++ python3 build/gen.py --allow-warnings && "$NINJA" -C out gn >/dev/null)
  cp /opt/gn/out/gn "$GN"
fi
# .gn names a Python built for glibc.
printf '#!/bin/sh\nexec "%s" "$@" --script-executable=/usr/bin/python3\n' "$GN" > "$TOOLS/gn"
chmod +x "$TOOLS/gn"

# One of the musl patches changes a tracked file. Leave the checkout as it was.
trap 'scripts/embedpdf-runtime/unapply-patches.sh; rm -f third_party/highway/BUILD.gn.orig' EXIT
PDF_RUNTIME_SYNC=skip scripts/embedpdf-runtime/build-target.sh "$TARGET"
inkbar/link-native.sh "$TARGET"

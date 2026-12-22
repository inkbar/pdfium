#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Edward Coleridge Smith
#
# Fails when inkbar/inkbar.h does not declare a function that inkbar/exports.txt names or that a
# source in inkbar/ defines, does not
# compile as C or as C++, or declares a function of shim.c with another signature.
# Needs a host C and C++ compiler and no PDFium build.
set -euo pipefail

cd "$(dirname "${BASH_SOURCE[0]}")/.."
CC="${CC:-cc}"
CXX="${CXX:-c++}"

DECLARED="$("$CC" -E -P -Ipublic -I. inkbar/inkbar.h)"
MISSING=()
while read -r name; do
  # The C library declares these two.
  [[ -z "$name" || "$name" == malloc || "$name" == free ]] && continue
  grep -qE "\b$name[[:space:]]*\(" <<< "$DECLARED" || MISSING+=("$name")
done < <(
  cat inkbar/exports.txt
  # INK_Fonts_Install is what INK_Init calls.
  sed -nE 's/^[A-Za-z][A-Za-z0-9_ ]*[ *]+(INK_[A-Za-z0-9_]+)\(.*/\1/p' inkbar/*.cc inkbar/shim.c |
    grep -vx INK_Fonts_Install
)
if (( ${#MISSING[@]} > 0 )); then
  echo "check-header.sh: inkbar/inkbar.h does not declare: ${MISSING[*]}" >&2
  exit 1
fi

# C++ without PDFium's include paths and flags, as a consumer of the header compiles it.
"$CC" -std=c11 -Werror -fsyntax-only -I. -x c inkbar/inkbar.h
"$CXX" -std=c++17 -Werror -fsyntax-only -I. -x c++ inkbar/inkbar.h
# The definitions in shim.c after the header's declarations: a differing signature is an error.
"$CC" -std=c11 -fsyntax-only -Ipublic -I. -include inkbar/inkbar.h inkbar/shim.c

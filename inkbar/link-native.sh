#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Edward Coleridge Smith
#
# Archives PDFium's objects and Inkbar's into inkbar/out/<target>/libinkbar-pdfium.a, and links
# inkbar/out/<target>/smoke-native against it. Collects the licences of the libraries in it in
# inkbar/out/<target>/THIRD_PARTY_LICENSES. Usage: inkbar/link-native.sh <target>
# Runs inside the build container, with the repository root as the working directory.
set -euo pipefail

TARGET="${1:?usage: link-native.sh <target>}"
ROOT="$PWD"
BUILD="out/embedpdf-runtime/$TARGET"
LIB="$BUILD/obj/libembedpdf.a"
OUT="inkbar/out/$TARGET"
NINJA_FILE="$BUILD/obj/fpdfsdk/fpdfsdk.ninja"
TOOLCHAIN="$BUILD/toolchain.ninja"

fail() {
  echo "link-native.sh: $*" >&2
  exit 1
}
for f in "$LIB" "$NINJA_FILE" "$TOOLCHAIN"; do
  [[ -f "$f" ]] || fail "$f not found."
done

# The program a rule of toolchain.ninja runs, by the end of its name.
tool() {
  local rule="$1" suffix="$2" found
  found="$(awk -v rule="$rule" '$1 == "rule" { on = ($2 == rule) } on && $1 == "command" { print; exit }' "$TOOLCHAIN" |
    grep -oE "[^[:space:]\"=]*$suffix([[:space:]\"]|\$)" | head -n 1 | tr -d '[:space:]"')" || true
  [[ -n "$found" ]] || fail "no $suffix in the $rule rule of $TOOLCHAIN."
  echo "$found"
}
CC="$(tool cc gcc)"
CXX="$(tool cxx 'g\+\+')"
AR="$(tool alink ar)"

# As link.sh does: Inkbar's C++ reaches PDFium's internal classes, so it is compiled with the
# flags GN gave PDFium's own fpdfsdk sources, from the directory their paths are relative to.
FLAGS=""
for var in defines include_dirs cflags cflags_cc; do
  value="$(sed -n "s/^$var = //p" "$NINJA_FILE")"
  [[ -n "$value" ]] || fail "no $var in $NINJA_FILE."
  # A $ is a Ninja variable or escape, which eval below would read as shell.
  [[ "$value" != *'$'* ]] || fail "$var in $NINJA_FILE contains a \$, which cannot be expanded like Ninja: $value"
  FLAGS+=" $value"
done

rm -rf "$OUT"
mkdir -p "$OUT/obj"

# The objects are named apart from PDFium's, some of which have the same file names.
"$CC" -O2 -fPIC -c inkbar/shim.c -Ipublic -o "$OUT/obj/inkbar_shim.o"
compile() {
  # eval: Ninja runs the command through a shell, which strips the quoting in the defines.
  (cd "$BUILD" && eval "$CXX $FLAGS -c '$ROOT/inkbar/$1.cc' -o '$ROOT/$OUT/obj/inkbar_$1.o'")
}
# The same sources as link.sh, four at a time.
SOURCES=(appearance redact sanitize inspect render fonts text links report annots form)
for (( i = 0; i < ${#SOURCES[@]}; i += 4 )); do
  PIDS=()
  for source in "${SOURCES[@]:i:4}"; do
    compile "$source" &
    PIDS+=("$!")
  done
  for pid in "${PIDS[@]}"; do
    wait "$pid"
  done
done

# q appends without replacing a member of the same name. s writes the symbol index.
cp "$LIB" "$OUT/libinkbar-pdfium.a"
"$AR" qs "$OUT/libinkbar-pdfium.a" "$OUT"/obj/*.o

# The smoke check calls some of the functions. The archive must define all of them: those
# exports.txt names and every INK_* function the public header declares.
NM="${NM:-nm}"
"$NM" --defined-only -g "$OUT/libinkbar-pdfium.a" 2>/dev/null |
  awk '$2 == "T" || $2 == "W" { print $3 }' | sort -u > "$OUT/obj/defined"
{
  grep -vxE 'malloc|free' inkbar/exports.txt
  "$CC" -E -P -I. -x c inkbar/inkbar.h | grep -oE '\bINK_[A-Za-z0-9_]+ *\(' | tr -d ' ('
} | sort -u > "$OUT/obj/declared"
MISSING="$(comm -23 "$OUT/obj/declared" "$OUT/obj/defined")"
if [[ -n "$MISSING" ]]; then
  echo "link-native: the archive does not define: ${MISSING//$'\n'/ }" >&2
  exit 1
fi

# A static program needs every symbol it uses, those inside PDFium included.
"$CC" -std=c11 -Wall -Werror -O2 -I. -c inkbar/smoke-native.c -o "$OUT/smoke-native.o"
"$CXX" -static "$OUT/smoke-native.o" "$OUT/libinkbar-pdfium.a" -lm -lpthread -o "$OUT/smoke-native"

# Here, because only the ninja that built the library reads its log for certain.
source inkbar/licences.sh
{
  echo 'Third-party software in libinkbar-pdfium.a.'
  echo 'Each section names a library and the file its licence text comes from.'
  echo
  NINJA="$(command -v ninja)" library_licences "$BUILD" "$OUT/obj/deps"
} > "$OUT/THIRD_PARTY_LICENSES"
rm -r "$OUT/obj" "$OUT/smoke-native.o"
"$CXX" --version | head -n 1 > "$OUT/compiler"
ls -l "$OUT"

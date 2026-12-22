# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Edward Coleridge Smith
#
# What package.sh and link-native.sh share: the licence texts of the third-party libraries in
# libembedpdf.a. Sourced, from the repository root. The caller defines fail().

# Appends one licence section: a header with the library name and the file's path, then the file verbatim.
section() {
  local name="$1" file="$2"
  [[ -f "$file" ]] || fail "licence file $file for $name not found."
  printf '%s\n%s\n%s\n%s\n\n' \
    '================================================================================' \
    "$name" "$file" \
    '================================================================================'
  cat "$file"
  printf '\n\n'
}

# Prints the value of a "Key:" line in a README.chromium or README.pdfium file.
field() {
  sed -n "/^$1:/{s/^$1:[[:space:]]*//p;q;}" "$2"
}

# Prints the licence sections of the third-party libraries in the libembedpdf.a under build
# directory $1. $2 is a scratch file for the dependency log. NINJA names a ninja binary.
library_licences() {
  local BUILD="$1" DEPS="$2"
  local NINJA="${NINJA:-third_party/ninja/ninja}"
  local NINJA_FILES NINJA_FILE OBJECTS UNKNOWN LIBS lib readme candidate name file files

  # The third-party libraries in the binary are the ones whose sources or headers
  # went into an object in libembedpdf.a. Ninja's dependency log records both.
  mapfile -t NINJA_FILES < <(grep -rl '^build obj/libembedpdf.a:' "$BUILD/obj" --include='*.ninja')
  (( ${#NINJA_FILES[@]} == 1 )) || fail "expected one build rule for libembedpdf.a under $BUILD/obj."
  NINJA_FILE="${NINJA_FILES[0]}"
  [[ -x "$NINJA" ]] || fail "$NINJA not found. Set NINJA to a ninja binary."
  mapfile -t OBJECTS < <(grep '^build obj/libembedpdf.a:' "$NINJA_FILE" | tr ' ' '\n' | grep '\.o$')
  (( ${#OBJECTS[@]} > 0 )) || fail "libembedpdf.a has no objects in $NINJA_FILE."
  "$NINJA" -C "$BUILD" -t deps "${OBJECTS[@]}" > "$DEPS" || fail "ninja could not read the dependency log."
  # An object without recorded dependencies would hide the libraries it was built from. The
  # assembler records none, so a library's own assembly is told by its place.
  mapfile -t UNKNOWN < <(sed -n 's/^\(.*\): deps not found$/\1/p' "$DEPS" |
    grep -v '^obj/third_party/[^/]*/simd_asm/' || true)
  (( ${#UNKNOWN[@]} == 0 )) || fail "the dependency log has no entry for ${#UNKNOWN[@]} objects: ${UNKNOWN[*]}"
  mapfile -t LIBS < <(
    sed -n -e 's#^[[:space:]]\{1,\}\(\.\./\)*\(/ws/runtime/\)\{0,1\}\(third_party/[^/]*\)/.*#\3#p' \
      -e 's#^obj/\(third_party/[^/]*\)/simd_asm/.*: deps not found$#\1#p' "$DEPS" |
      grep -v '^third_party/emsdk$' |
      sort -u
  )
  (( ${#LIBS[@]} > 0 )) || fail "found no third-party libraries in the dependency log."

  for lib in "${LIBS[@]}"; do
    readme=""
    for candidate in "$lib/README.chromium" "$lib/README.pdfium"; do
      if [[ -f "$candidate" ]] && grep -q '^License File:' "$candidate"; then
        readme="$candidate"
        break
      fi
    done
    [[ -n "$readme" ]] || fail "$lib has no README.chromium or README.pdfium with a License File line."
    name="$(field Name "$readme")"
    [[ -n "$name" ]] || name="${lib#third_party/}"
    IFS=',' read -ra files <<< "$(field 'License File' "$readme")"
    (( ${#files[@]} > 0 )) || fail "$readme names no licence file."
    for file in "${files[@]}"; do
      file="$(echo "$file" | tr -d '[:space:]')"
      [[ -n "$file" ]] || continue
      if [[ "$file" == //* ]]; then
        file="${file#//}"
      else
        file="$lib/$file"
      fi
      section "$name" "$file"
    done
  done
}

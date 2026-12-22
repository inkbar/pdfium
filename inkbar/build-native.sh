#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Edward Coleridge Smith
#
# Builds inkbar/out/<target>/libinkbar-pdfium.a, a static library for Linux servers.
# Usage: inkbar/build-native.sh linuxmusl-x64|linuxmusl-arm64
#
# Two containers: the Ubuntu one of build.sh fetches PDFium's dependencies, whose tools need
# glibc, and an Alpine one compiles with Alpine's own GCC, which targets musl. The compiler runs
# natively, so the target must be the machine's own architecture.
# When the dependencies need fetching, detach HEAD (git checkout --detach) and commit or stash
# changes to tracked files first: gclient rebases a branch that is checked out.
# Needs an origin remote. Builds the checkout as it is, uncommitted changes included. Run from
# anywhere. CONTAINER=docker switches the runtime (default podman).
set -euo pipefail

TARGET="${1:-}"
case "$TARGET" in
  linuxmusl-x64) MACHINE=x86_64 ;;
  linuxmusl-arm64) MACHINE=aarch64 ;;
  *)
    echo "usage: build-native.sh linuxmusl-x64|linuxmusl-arm64" >&2
    exit 1
    ;;
esac
[[ "$(uname -m)" == "$MACHINE" ]] || {
  echo "build-native.sh: $TARGET builds on a $MACHINE machine, and this one is $(uname -m)." >&2
  exit 1
}

CONTAINER="${CONTAINER:-podman}"
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# build.sh holds the pins both builds share.
DEPOT_TOOLS_COMMIT="$(sed -n 's/^DEPOT_TOOLS_COMMIT=//p' "$REPO/inkbar/build.sh")"
SYNC_IMAGE="$(sed -n 's/^IMAGE="\([^"]*\)".*/\1/p' "$REPO/inkbar/build.sh")"
[[ -n "$DEPOT_TOOLS_COMMIT" && -n "$SYNC_IMAGE" ]] || {
  echo "build-native.sh: could not read DEPOT_TOOLS_COMMIT and IMAGE from build.sh." >&2
  exit 1
}
BUILD_IMAGE="docker.io/library/alpine@sha256:469c9ea410b9215eaee7976ba6c0639039b444be8e5d638f7abbada189971eb2" # alpine:3.23
FORK_URL="$(git -C "$REPO" remote get-url origin 2>/dev/null)" || {
  echo "build-native.sh: the checkout has no 'origin' remote. Add one with: git remote add origin <URL of inkbar/pdfium>" >&2
  exit 1
}

# label=disable: SELinux hosts deny container writes to the bind mount.
RUN=("$CONTAINER" run --rm --security-opt label=disable
  -e "HOST_UID=$(id -u)" -e "HOST_GID=$(id -g)" -v "$REPO:/ws/runtime" -w /ws/runtime)

# The steps before the build are those of build.sh, which explains them.
"${RUN[@]}" -e "PDF_RUNTIME_FORK_URL=$FORK_URL" -e "DEPOT_TOOLS_COMMIT=$DEPOT_TOOLS_COMMIT" "$SYNC_IMAGE" bash -euo pipefail -c '
export DEBIAN_FRONTEND=noninteractive DEPOT_TOOLS_UPDATE=1 DEPOT_TOOLS_PYTHON_BYPASS=1
apt-get update -qq
apt-get install -y -qq git python3 python-is-python3 curl patch xz-utils lsb-release ca-certificates file >/dev/null
if [[ "$(cat /proc/self/uid_map)" =~ ^[[:space:]]*0[[:space:]]+0[[:space:]]+4294967295 ]]; then
  trap "chown -R $HOST_UID:$HOST_GID /ws/runtime 2>/dev/null || true" EXIT
fi
git config --global --add safe.directory "*"
git config --global "url./ws/runtime/.git.insteadOf" "$PDF_RUNTIME_FORK_URL"
mkdir -p /ws/runtime/.cipd-site
ln -sfn /ws/runtime/.cipd-site /ws/.cipd
git clone -q https://chromium.googlesource.com/chromium/tools/depot_tools.git /opt/depot_tools
git -C /opt/depot_tools checkout -q "$DEPOT_TOOLS_COMMIT"
export PATH="/opt/depot_tools:$PATH"
gclient --version >/dev/null
PDF_RUNTIME_TARGET_OS_LIST=linux scripts/embedpdf-runtime/ensure-deps.sh
'

"${RUN[@]}" "$BUILD_IMAGE" sh -euc '
apk add -q --no-progress bash binutils coreutils file findutils g++ git grep linux-headers ninja-build patch python3 sed
status=0
inkbar/compile-native.sh "$1" || status=$?
if grep -Eq "^ *0 +0 +4294967295" /proc/self/uid_map; then
  chown -R "$HOST_UID:$HOST_GID" /ws/runtime 2>/dev/null || true
fi
exit $status
' sh "$TARGET"

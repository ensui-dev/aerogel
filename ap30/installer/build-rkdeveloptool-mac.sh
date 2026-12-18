#!/bin/bash
# Build the patched rkdeveloptool the Aerogel installer uses, for macOS
# (Apple silicon or Intel), into ./rkdeveloptool/rkdeveloptool next to this
# script. One-time step; needs Homebrew (https://brew.sh) and git.
#
# Source: https://github.com/rockchip-linux/rkdeveloptool (GPL-2.0), patched
# with patch-rkdeveloptool-echo-mini.sh (finite USB timeout, 32-sector
# transfers, 2207:262d listed as "Maskrom"). Upstream's 128-sector transfers
# can wedge the player's boot loader: never use an unpatched build (or
# Homebrew's own "rkdeveloptool" formula) with the installer.
set -euo pipefail
# The upstream commit this script builds, so every Mac build is the same
# source the patch was checked against. Keep it in step with
# RKDEVELOPTOOL.txt and docs/ap30/Building.md.
# 304f073 = upstream master since 2025-03-07 ("Merge pull request #106"),
# so it is what this script built when it was added (HEAD, unpinned).
RKDEV_COMMIT="304f073752fd25c854e1bcf05d8e7f925b1f4e14"
[[ "$RKDEV_COMMIT" =~ ^[0-9a-f]{40}$ ]] || {
    echo "RKDEV_COMMIT in $0 is not set to an upstream commit (40 hex digits)" >&2; exit 1; }
HERE="$(cd "$(dirname "$0")" && pwd)"
OUT="$HERE/rkdeveloptool"
# The patch: next to this script (release zip) or in the source tree.
PATCH="$HERE/patch-rkdeveloptool-echo-mini.sh"
[ -f "$PATCH" ] || PATCH="$HERE/../../tools/patch-rkdeveloptool-echo-mini.sh"
[ -f "$PATCH" ] || { echo "patch-rkdeveloptool-echo-mini.sh not found" >&2; exit 1; }

command -v brew >/dev/null || { echo "Homebrew is needed: https://brew.sh" >&2; exit 1; }
command -v git >/dev/null || { echo "git is needed (xcode-select --install)" >&2; exit 1; }
echo "Installing build dependencies with Homebrew (libusb, autoconf, automake, libtool, pkg-config)..."
brew install libusb autoconf automake libtool pkg-config

SRC="$(mktemp -d)/rkdeveloptool"
trap 'rm -rf "$(dirname "$SRC")"' EXIT
git clone https://github.com/rockchip-linux/rkdeveloptool.git "$SRC"
cd "$SRC"
git -c advice.detachedHead=false checkout --quiet "$RKDEV_COMMIT"
[ "$(git rev-parse HEAD)" = "$RKDEV_COMMIT" ] || { echo "checkout of $RKDEV_COMMIT failed" >&2; exit 1; }
bash "$PATCH"
autoreconf -i
# Upstream builds with -Werror; Apple clang flags its two variable-length
# arrays (a GCC/clang extension it accepts) as errors. Allow just that.
./configure CXXFLAGS="-g -O2 -Wno-vla-cxx-extension -Wno-unknown-warning-option"
make -j"$(sysctl -n hw.ncpu)"

mkdir -p "$OUT"
cp rkdeveloptool "$OUT/rkdeveloptool"
cp "$HERE/RKDEVELOPTOOL.txt" "$OUT/README.txt" 2>/dev/null || true
git rev-parse HEAD > "$OUT/SOURCE-COMMIT.txt"
echo
echo "Built: $OUT/rkdeveloptool (upstream $(cat "$OUT/SOURCE-COMMIT.txt"))"
"$OUT/rkdeveloptool" -v || true

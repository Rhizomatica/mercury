#!/usr/bin/env bash
# Build the Mercury Flatpak for the version in common/mercury_version.h.
#
# The tag is automatic: version 1.9.28 in the header means tag v1.9.28 in
# https://github.com/Rhizomatica/mercury.git. The script resolves the commit
# the tag points to, renders the manifest template with it, builds with
# flatpak-builder in a temporary directory and leaves
# Mercury-<version>-<arch>.flatpak in the repository root.
#
# Usage:
#   packaging/flatpak/build.sh [--render-only]
#
# --render-only prints the rendered manifest to stdout and stops.
# Set KEEP_WORK=1 to keep the temporary build directory.

set -euo pipefail

TOP="$(cd "$(dirname "$0")/../.." && pwd)"
MANIFEST="$TOP/packaging/flatpak/org.rhizomatica.mercury.yml"
UPSTREAM_URL="https://github.com/Rhizomatica/mercury.git"

VERSION="${MERCURY_VERSION:-$(sed -n 's/^#define MERCURY_VERSION "\([^"]*\)".*/\1/p' "$TOP/common/mercury_version.h" | head -n 1)}"
if [ -z "$VERSION" ]; then
    echo "error: could not read MERCURY_VERSION from common/mercury_version.h" >&2
    exit 1
fi
TAG="v$VERSION"

# Prefer the local tag (fast, works offline); fall back to ls-remote, which
# is what a CI checkout without tags needs. ^{} peels an annotated tag to
# the commit flatpak-builder expects next to the tag.
COMMIT=""
if COMMIT="$(git -C "$TOP" rev-parse --verify --quiet "$TAG^{commit}")" && [ -n "$COMMIT" ]; then
    :
elif COMMIT="$(git ls-remote "$UPSTREAM_URL" "refs/tags/$TAG^{}" | awk 'NR==1 {print $1}')" && [ -n "$COMMIT" ]; then
    :
elif COMMIT="$(git ls-remote "$UPSTREAM_URL" "refs/tags/$TAG" | awk 'NR==1 {print $1}')" && [ -n "$COMMIT" ]; then
    :
else
    echo "error: tag $TAG not found locally nor in $UPSTREAM_URL" >&2
    exit 1
fi

# The rendered manifest must sit next to the template so the relative file
# sources (desktop, icon, go.mod.yml) resolve to packaging/flatpak/.
RENDERED="$(mktemp "$TOP/packaging/flatpak/.rendered.XXXXXX.yml")"
cleanup_rendered() { rm -f "$RENDERED"; }
trap cleanup_rendered EXIT
sed -e "s/@TAG@/$TAG/g" -e "s/@COMMIT@/$COMMIT/g" "$MANIFEST" > "$RENDERED"

if [ "${1:-}" = "--render-only" ]; then
    cat "$RENDERED"
    exit 0
fi

if command -v flatpak-builder >/dev/null 2>&1; then
    BUILDER=(flatpak-builder)
elif flatpak info org.flatpak.Builder >/dev/null 2>&1; then
    BUILDER=(flatpak run org.flatpak.Builder)
else
    echo "error: flatpak-builder not found (install flatpak-builder or org.flatpak.Builder)" >&2
    exit 1
fi

# Not /tmp: when the builder is org.flatpak.Builder (itself a Flatpak) its
# /tmp is private, and `flatpak build-bundle` on the host would not see
# the repo. The user cache dir is visible to both.
mkdir -p "${XDG_CACHE_HOME:-$HOME/.cache}"
WORK="$(mktemp -d "${XDG_CACHE_HOME:-$HOME/.cache}/mercury-flatpak.XXXXXX")"
cleanup_work() { if [ "${KEEP_WORK:-0}" != "1" ]; then rm -rf "$WORK"; else echo "work dir kept: $WORK"; fi; }
trap 'cleanup_rendered; cleanup_work' EXIT

ARCH="$(uname -m)"
OUT="$TOP/Mercury-$VERSION-$ARCH.flatpak"

"${BUILDER[@]}" --user --repo="$WORK/repo" "$WORK/build" "$RENDERED"
flatpak build-bundle --arch="$ARCH" "$WORK/repo" "$OUT" org.rhizomatica.mercury stable

echo "=== Built Flatpak ==="
ls -lh "$OUT"

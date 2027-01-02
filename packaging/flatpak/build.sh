#!/usr/bin/env bash
# Build the Mercury Flatpak for the version in common/mercury_version.h.
#
# Source modes (MERCURY_FLATPAK_SOURCE):
#   head (default)  Build the checked-out commit (HEAD) from this
#                   repository. No tag is resolved, so a release build
#                   works before the v<version> tag exists (release.yml
#                   creates that tag only in its final job) and a CI run
#                   tests the commit under test instead of the last
#                   release. Uncommitted changes are not included:
#                   commit first. The rendered source is the local
#                   repository via the git source path property
#                   (../.. from the rendered manifest's directory),
#                   checked out at the rendered commit.
#   tag             Build tag v<version> from the upstream repository,
#                   as before. Kept only for preparing a future
#                   Flathub manifest, where sources must be the tagged
#                   release; CI and releases never use it.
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
SOURCE_MODE="${MERCURY_FLATPAK_SOURCE:-head}"

# The rendered manifest must sit next to the template so the relative file
# sources (desktop, icon, go.mod.yml) resolve to packaging/flatpak/.
RENDERED="$(mktemp "$TOP/packaging/flatpak/.rendered.XXXXXX.yml")"
cleanup_rendered() { rm -f "$RENDERED"; }

# head mode publishes this ref when HEAD is on no ref; see below.
REACH_REF=""
cleanup_reach_ref() { if [ -n "$REACH_REF" ]; then git -C "$TOP" update-ref -d "$REACH_REF" || true; fi; }
trap 'cleanup_rendered; cleanup_reach_ref' EXIT

case "$SOURCE_MODE" in
head)
    # Checked-out commit only: never resolve a tag on this path, so the
    # build also works for a version whose tag does not exist yet.
    if ! COMMIT="$(git -C "$TOP" rev-parse --verify HEAD)"; then
        echo "error: HEAD not resolvable; run from a git checkout (or set MERCURY_FLATPAK_SOURCE=tag)" >&2
        exit 1
    fi
    # flatpak-builder does not read this checkout directly: it fetches it into
    # its own clone with the refspec +refs/*:refs/*, so it receives only
    # commits that a ref points at. A pull request checkout, and
    # workflow_dispatch on a bare SHA, leave HEAD detached on a commit no ref
    # contains; the fetch then never delivers it and the builder stops with
    # "fatal: unable to read tree (<commit>)". Publish a ref for the build.
    if [ -z "$(git -C "$TOP" for-each-ref --count=1 --contains "$COMMIT" --format='%(refname)')" ]; then
        REACH_REF=refs/mercury-flatpak-build/head
        git -C "$TOP" update-ref "$REACH_REF" "$COMMIT"
    fi
    # A bare filesystem path in url: is not a URI; git sources take a
    # local repository through the path property instead. The rendered
    # manifest sits in packaging/flatpak/, so ../.. is this checkout.
    sed -e "s|url: $UPSTREAM_URL|path: ../..|" -e "/tag: '@TAG@'/d" -e "s/@COMMIT@/$COMMIT/g" "$MANIFEST" > "$RENDERED"
    ;;
tag)
    TAG="v$VERSION"
    # Prefer the local tag (fast, works offline); fall back to ls-remote,
    # which is what a CI checkout without tags needs. ^{} peels an
    # annotated tag to the commit flatpak-builder expects next to the tag.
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
    sed -e "s/@TAG@/$TAG/g" -e "s/@COMMIT@/$COMMIT/g" "$MANIFEST" > "$RENDERED"
    ;;
*)
    echo "error: MERCURY_FLATPAK_SOURCE must be head or tag, not '$SOURCE_MODE'" >&2
    exit 1
    ;;
esac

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
trap 'cleanup_rendered; cleanup_reach_ref; cleanup_work' EXIT

ARCH="$(uname -m)"
OUT="$TOP/Mercury-$VERSION-$ARCH.flatpak"

"${BUILDER[@]}" --user --repo="$WORK/repo" "$WORK/build" "$RENDERED"
flatpak build-bundle --arch="$ARCH" "$WORK/repo" "$OUT" org.rhizomatica.mercury stable

echo "=== Built Flatpak ==="
ls -lh "$OUT"

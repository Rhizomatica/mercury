#!/usr/bin/env bash
# Package Mercury's Linux GUI (mercury-ui) and its non-system shared libraries
# into a portable Mercury-<version>-<arch>.AppImage.
#
# Run `make fyne-ui` first (or invoke via `make fyne-ui-appimage`).

set -euo pipefail

TOP="$(cd "$(dirname "$0")/../.." && pwd)"
ARCH="${ARCH:-$(uname -m)}"

case "$ARCH" in
    x86_64|aarch64) ;;
    *)
        echo "error: unsupported AppImage architecture '$ARCH' (expected x86_64 or aarch64)" >&2
        exit 1
        ;;
esac

VERSION="${MERCURY_VERSION:-}"
if [ -z "$VERSION" ]; then
    VERSION="$(sed -n 's/^#define MERCURY_VERSION "\([^"]*\)".*/\1/p' "$TOP/common/mercury_version.h" | head -n 1)"
fi
if [ -z "$VERSION" ]; then
    echo "error: could not determine MERCURY_VERSION from common/mercury_version.h" >&2
    exit 1
fi

if [ ! -x "$TOP/mercury-ui" ]; then
    echo "error: '$TOP/mercury-ui' not found or not executable — run 'make fyne-ui' first" >&2
    exit 1
fi

APPDIR="$TOP/AppDir"
rm -rf "$APPDIR"
mkdir -p \
    "$APPDIR/usr/bin" \
    "$APPDIR/usr/share/metainfo"

STAGE_DIR="$(mktemp -d)"
trap 'rm -rf "$STAGE_DIR"' EXIT

install -m 755 "$TOP/mercury-ui" "$APPDIR/usr/bin/mercury-ui"
install -m 644 "$TOP/packaging/appimage/org.rhizomatica.mercury.desktop" \
    "$STAGE_DIR/org.rhizomatica.mercury.desktop"

BUILD_DATE="$(date -u +%Y-%m-%d)"
sed -e "s/@VERSION@/$VERSION/g" -e "s/@DATE@/$BUILD_DATE/g" \
    "$TOP/packaging/appimage/org.rhizomatica.mercury.metainfo.xml.in" \
    > "$APPDIR/usr/share/metainfo/org.rhizomatica.mercury.metainfo.xml"

mkdir -p "$APPDIR/usr/share/doc/mercury"
install -m 644 "$TOP/LICENSE" "$APPDIR/usr/share/doc/mercury/LICENSE"
if [ -f "$TOP/LICENSE-freedv" ]; then
    install -m 644 "$TOP/LICENSE-freedv" "$APPDIR/usr/share/doc/mercury/LICENSE-freedv"
fi
for lib in hamlib libgpiod openssl; do
    if [ -d "/opt/$lib/share/doc/$lib" ]; then
        mkdir -p "$APPDIR/usr/share/doc/$lib"
        cp -a "/opt/$lib/share/doc/$lib/." "$APPDIR/usr/share/doc/$lib/"
    fi
done

SRC_ICON="$TOP/gui_interface/fyne-ui/mercury-ui.png"
DST_ICON="$STAGE_DIR/org.rhizomatica.mercury.png"
if command -v convert >/dev/null 2>&1; then
    convert "$SRC_ICON" -resize 256x256 "$DST_ICON"
elif command -v magick >/dev/null 2>&1; then
    magick "$SRC_ICON" -resize 256x256 "$DST_ICON"
elif command -v python3 >/dev/null 2>&1 && python3 -c "import PIL" 2>/dev/null; then
    python3 -c "from PIL import Image; Image.open('$SRC_ICON').resize((256, 256)).save('$DST_ICON')"
else
    echo "error: ImageMagick ('convert'/'magick') or Python Pillow is required to resize the 256x256 icon" >&2
    exit 1
fi

if command -v desktop-file-validate >/dev/null 2>&1; then
    desktop-file-validate "$STAGE_DIR/org.rhizomatica.mercury.desktop"
fi
if command -v appstreamcli >/dev/null 2>&1; then
    appstreamcli validate --no-net "$APPDIR/usr/share/metainfo/org.rhizomatica.mercury.metainfo.xml"
fi

# Pinned linuxdeploy (1-alpha-20251107-1) and AppImage type2-runtime (20251108)
# verified by SHA-256 so builds never pull a moving 'continuous' runtime tag.
LINUXDEPLOY_TAG="1-alpha-20251107-1"
RUNTIME_TAG="20251108"
case "$ARCH" in
    x86_64)
        LINUXDEPLOY_NAME="linuxdeploy-x86_64.AppImage"
        LINUXDEPLOY_SHA256="c20cd71e3a4e3b80c3483cef793cda3f4e990aca14014d23c544ca3ce1270b4d"
        RUNTIME_NAME="runtime-x86_64"
        RUNTIME_SHA256="2fca8b443c92510f1483a883f60061ad09b46b978b2631c807cd873a47ec260d"
        ;;
    aarch64)
        LINUXDEPLOY_NAME="linuxdeploy-aarch64.AppImage"
        LINUXDEPLOY_SHA256="620095110d693282b8ebeb244a95b5e911cf8f65f76c88b4b47d16ae6346fcff"
        RUNTIME_NAME="runtime-aarch64"
        RUNTIME_SHA256="00cbdfcf917cc6c0ff6d3347d59e0ca1f7f45a6df1a428a0d6d8a78664d87444"
        ;;
esac

TOOLS_DIR="$TOP/.appimage-tools"
mkdir -p "$TOOLS_DIR"

if [ -n "${LINUXDEPLOY:-}" ]; then
    LINUXDEPLOY_BIN="$LINUXDEPLOY"
else
    LINUXDEPLOY_BIN="$TOOLS_DIR/$LINUXDEPLOY_NAME"
    LINUXDEPLOY_URL="https://github.com/linuxdeploy/linuxdeploy/releases/download/${LINUXDEPLOY_TAG}/${LINUXDEPLOY_NAME}"
    if [ ! -f "$LINUXDEPLOY_BIN" ] || ! echo "${LINUXDEPLOY_SHA256}  ${LINUXDEPLOY_BIN}" | sha256sum -c - >/dev/null 2>&1; then
        echo "Downloading $LINUXDEPLOY_NAME ($LINUXDEPLOY_TAG)..."
        curl -fsSL -o "${LINUXDEPLOY_BIN}.tmp" "$LINUXDEPLOY_URL"
        mv "${LINUXDEPLOY_BIN}.tmp" "$LINUXDEPLOY_BIN"
        echo "${LINUXDEPLOY_SHA256}  ${LINUXDEPLOY_BIN}" | sha256sum -c -
    fi
    chmod +x "$LINUXDEPLOY_BIN"
fi

if [ -n "${APPIMAGE_RUNTIME_FILE:-}" ]; then
    RUNTIME_BIN="$APPIMAGE_RUNTIME_FILE"
else
    RUNTIME_BIN="$TOOLS_DIR/${RUNTIME_NAME}-${RUNTIME_TAG}"
    RUNTIME_URL="https://github.com/AppImage/type2-runtime/releases/download/${RUNTIME_TAG}/${RUNTIME_NAME}"
    if [ ! -f "$RUNTIME_BIN" ] || ! echo "${RUNTIME_SHA256}  ${RUNTIME_BIN}" | sha256sum -c - >/dev/null 2>&1; then
        echo "Downloading $RUNTIME_NAME ($RUNTIME_TAG)..."
        curl -fsSL -o "${RUNTIME_BIN}.tmp" "$RUNTIME_URL"
        mv "${RUNTIME_BIN}.tmp" "$RUNTIME_BIN"
        echo "${RUNTIME_SHA256}  ${RUNTIME_BIN}" | sha256sum -c -
    fi
fi

OUT_FILE="$TOP/Mercury-${VERSION}-${ARCH}.AppImage"
rm -f "$OUT_FILE"

cd "$TOP"
# Run extracted (containers have no FUSE device) and skip stripping the Go/CGo binary.
export APPIMAGE_EXTRACT_AND_RUN=1
export NO_STRIP=1
export ARCH
export VERSION
export LDAI_OUTPUT="$OUT_FILE"
export LDAI_RUNTIME_FILE="$RUNTIME_BIN"
export OUTPUT="$OUT_FILE"
if [ -n "${APPIMAGE_UPDATE_INFO:-}" ]; then
    export LDAI_UPDATE_INFORMATION="$APPIMAGE_UPDATE_INFO"
fi

"$LINUXDEPLOY_BIN" \
    --appdir "$APPDIR" \
    --executable "$APPDIR/usr/bin/mercury-ui" \
    --desktop-file "$STAGE_DIR/org.rhizomatica.mercury.desktop" \
    --icon-file "$STAGE_DIR/org.rhizomatica.mercury.png" \
    --output appimage

if [ ! -f "$OUT_FILE" ]; then
    FOUND_APPIMAGE="$(find "$TOP" -maxdepth 1 -type f -name 'Mercury*.AppImage' | head -n 1 || true)"
    if [ -n "$FOUND_APPIMAGE" ]; then
        mv "$FOUND_APPIMAGE" "$OUT_FILE"
    else
        echo "error: linuxdeploy did not produce $OUT_FILE" >&2
        exit 1
    fi
fi
chmod +x "$OUT_FILE"

if [ "${APPIMAGE_SKIP_TEST:-0}" != "1" ]; then
    echo "=== Verifying AppDir icon and desktop entry ==="
    if [ ! -s "$APPDIR/.DirIcon" ]; then
        echo "error: '$APPDIR/.DirIcon' is missing or empty" >&2
        exit 1
    fi
    ICON_DESC="$(file -L "$APPDIR/.DirIcon")"
    printf '%s\n' "$ICON_DESC"
    printf '%s\n' "$ICON_DESC" | grep -q "PNG image data, 256 x 256"
    if [ ! -s "$APPDIR/org.rhizomatica.mercury.desktop" ]; then
        echo "error: '$APPDIR/org.rhizomatica.mercury.desktop' is missing or empty" >&2
        exit 1
    fi
    if [ ! -s "$APPDIR/usr/share/doc/mercury/LICENSE" ]; then
        echo "error: '$APPDIR/usr/share/doc/mercury/LICENSE' is missing or empty" >&2
        exit 1
    fi

    echo "=== Bundled libraries in AppDir/usr/lib ==="
    if [ -d "$APPDIR/usr/lib" ]; then
        ls -la "$APPDIR/usr/lib"
        FORBIDDEN="$(find "$APPDIR/usr/lib" -maxdepth 1 \( -type f -o -type l \) \
            \( -name 'libc.so.*' -o -name 'libGL.so.*' -o -name 'libEGL.so.*' -o -name 'libasound.so.*' \))"
        if [ -n "$FORBIDDEN" ]; then
            echo "error: host-owned system libraries should not be bundled:" >&2
            printf '%s\n' "$FORBIDDEN" >&2
            exit 1
        fi
    fi

    echo "=== Smoke-testing AppImage (-V, -l, -K) ==="
    V_OUT="$(env -u LD_LIBRARY_PATH "$OUT_FILE" --appimage-extract-and-run -V)"
    printf '%s\n' "$V_OUT"
    printf '%s\n' "$V_OUT" | grep -q "Rhizomatica Mercury Version"

    L_OUT="$(env -u LD_LIBRARY_PATH "$OUT_FILE" --appimage-extract-and-run -l)"
    printf '%s\n' "$L_OUT" | grep -q "DATAC1"
    printf '%s\n' "$L_OUT" | grep -q "MFSK"

    K_OUT="$(env -u LD_LIBRARY_PATH "$OUT_FILE" --appimage-extract-and-run -K)"
    printf '%s\n' "$K_OUT" | head -n 20
    printf '%s\n' "$K_OUT" | grep -qiE "Yaesu|Icom|Hamlib"
fi

echo "=== Built AppImage ==="
ls -lh "$OUT_FILE"

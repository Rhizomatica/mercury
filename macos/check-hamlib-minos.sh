#!/bin/sh
# Refuse to link Mercury against static libraries built for a newer macOS than
# the one we are building for.
#
#   macos/check-hamlib-minos.sh TARGET ARCHIVE...
#
# TARGET is the oldest macOS the build must run on (e.g. 12.0).  Each ARCHIVE
# (radio_io/hamlib-macos/lib/*.a) records, per object, the oldest macOS it was
# compiled for (LC_BUILD_VERSION "minos", or LC_VERSION_MIN_MACOSX "version" in
# older toolchains).  If any of them is newer than TARGET the result would not
# run on TARGET, so stop here with an explanation instead of letting the link
# fail or warn further down (issue #819: the vendored copies are built for 15.0
# and a Monterey build tripped over them).
#
# Needs otool (Xcode command line tools).  Without it, or when no version can
# be read, it warns and lets the build go on: this is a guard, not a gate.

if [ $# -lt 2 ]; then
	echo "usage: $0 TARGET ARCHIVE..." >&2
	exit 2
fi
target=$1
shift

if [ -z "$target" ]; then
	echo "warning: no target macOS version known; not checking $*" >&2
	exit 0
fi

if ! command -v otool >/dev/null 2>&1; then
	echo "warning: otool not found; not checking which macOS $* were built for" >&2
	exit 0
fi

newest=$(
	for a in "$@"; do otool -arch all -l "$a"; done 2>/dev/null | awk '
		/cmd LC_BUILD_VERSION/      { b = 1; v = 0; next }
		/cmd LC_VERSION_MIN_MACOSX/ { v = 1; b = 0; next }
		/cmd /                      { b = 0; v = 0 }
		b && $1 == "minos"   { print $2 }
		v && $1 == "version" { print $2 }' |
	sort -t. -k1,1n -k2,2n -k3,3n | tail -n 1
)

if [ -z "$newest" ]; then
	echo "warning: could not read which macOS $* were built for; not checking" >&2
	exit 0
fi

# Exit 0 when $1 is a newer version than $2 (major.minor.patch, numerically).
newer() {
	awk -v a="$1" -v b="$2" 'BEGIN {
		split(a, x, "."); split(b, y, ".")
		for (i = 1; i <= 3; i++) {
			if (x[i] + 0 > y[i] + 0) exit 0
			if (x[i] + 0 < y[i] + 0) exit 1
		}
		exit 1
	}'
}

if newer "$newest" "$target"; then
	cat >&2 <<EOF
error: the static Hamlib/libusb in radio_io/hamlib-macos/lib are built for
       macOS $newest, but this build targets macOS $target.
       A Mercury linked against them would not run on macOS $target.

       Rebuild libusb and Hamlib for macOS $target and put the two .a files in
       radio_io/hamlib-macos/lib (only this source tree uses them; libraries
       installed by Homebrew or MacPorts are not touched).  The steps are in
       docs/MACOS-UNIVERSAL.md, "Building for an older macOS".
EOF
	exit 1
fi
exit 0

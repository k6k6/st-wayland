#!/bin/sh
# Headless tests for Wayland native DnD, SUSPENDED state, and opaque region.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
work=$(mktemp -d "${TMPDIR:-/tmp}/st-wayland-features-test.XXXXXX")
trap 'if [ "${WAYLAND_FEATURES_TEST_KEEP:-0}" = 1 ]; then echo "Test tree: $work"; else rm -rf "$work"; fi' EXIT HUP INT TERM
cp "$root"/*.c "$root"/*.h "$root/Makefile" "$root/config.mk" "$work/"
cp -R "$root/patch" "$work/patch"
mkdir "$work/tools"
cp "$root/tools/wayland_features_test.c" "$work/tools/"
cd "$work"
packages='wayland-client wayland-cursor xkbcommon fontconfig freetype2 pixman-1 zlib libpng'
cflags=${CFLAGS:--O1 -g}
ldflags=${LDFLAGS:-}
make -s -j2 CFLAGS="$cflags" LDFLAGS="$ldflags" >build.log 2>&1 || { cat build.log >&2; exit 1; }
${CC:-cc} $cflags -DVERSION=\"test\" -Iprotocols \
	$(pkg-config --cflags $packages) tools/wayland_features_test.c \
	st.o patch/vec.o kitty_graphics.o protocols/*.o \
	$ldflags $(pkg-config --libs $packages) -lfcft -lm -lutil -lrt -o wayland-features-test
./wayland-features-test

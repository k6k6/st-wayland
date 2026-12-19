#!/bin/sh
# Headless Kitty Graphics Protocol test suite (no Wayland display or fonts needed).
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
work=$(mktemp -d "${TMPDIR:-/tmp}/st-kitty-graphics-test.XXXXXX")
trap 'if [ "${KITTY_GRAPHICS_TEST_KEEP:-0}" = 1 ]; then echo "Test tree: $work"; else rm -rf "$work"; fi' EXIT HUP INT TERM
cp "$root"/*.c "$root"/*.h "$root/Makefile" "$root/config.mk" "$work/"
cp -R "$root/patch" "$work/patch"
mkdir "$work/tools"
cp "$root/tools/kitty_graphics_test.c" "$work/tools/"
cd "$work"
cp patches.h patches.test-base.h
packages='wayland-client wayland-cursor xkbcommon fontconfig freetype2 pixman-1 zlib libpng'
cflags=${CFLAGS:--O1 -g}
ldflags=${LDFLAGS:-}
for variant in enabled no-anysize disabled; do
	python3 - "$variant" <<'PY'
from pathlib import Path
import re, sys
v = sys.argv[1]
p = Path('patches.test-base.h').read_text()
for key, value in [('KITTY_GRAPHICS_PATCH', v != 'disabled'), ('ANYSIZE_PATCH', v != 'no-anysize')]:
    p, n = re.subn(r'(#define ' + key + r')\s+\d+', lambda m: m[1] + ' ' + str(int(value)), p)
    assert n == 1
Path('patches.h').write_text(p)
PY
	kgr_sources='kitty_graphics.c'
	kgr_objects='kitty_graphics.o'
	if [ "$variant" = disabled ]; then
		kgr_sources=
		kgr_objects=
	fi
	if ! make -s -j2 KITTY_GRAPHICS_C="$kgr_sources" CFLAGS="$cflags" LDFLAGS="$ldflags" >"build-$variant.log" 2>&1; then
		cat "build-$variant.log" >&2
		exit 1
	fi
	${CC:-cc} $cflags -DVERSION=\"test\" -Iprotocols \
		$(pkg-config --cflags $packages) tools/kitty_graphics_test.c \
		st.o patch/vec.o $kgr_objects protocols/*.o \
		$ldflags -Wl,--wrap=ttyreply $(pkg-config --libs $packages) -lfcft -lm -lutil -lrt -o kitty-graphics-test
	printf '%s: ' "$variant"
	./kitty-graphics-test
done

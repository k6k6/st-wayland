#!/bin/sh
# Headless protocol and pixel-rendering tests for Kitty's Multiple Cursors
# Protocol. Requires normal build dependencies, python3 and DejaVu Sans Mono.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
work=$(mktemp -d "${TMPDIR:-/tmp}/st-multicursor-test.XXXXXX")
trap 'if [ "${MULTICURSOR_TEST_KEEP:-0}" = 1 ]; then echo "Test tree: $work"; else rm -rf "$work"; fi' EXIT HUP INT TERM
cp "$root"/*.c "$root"/*.h "$root/Makefile" "$root/config.mk" "$work/"
cp -R "$root/patch" "$work/patch"
mkdir "$work/tools"
cp "$root/tools/multicursor_test.c" "$work/tools/"
cd "$work"
cp patches.h patches.test-base.h
packages='wayland-client wayland-cursor xkbcommon fontconfig freetype2 pixman-1 zlib libpng'
cflags=${CFLAGS:--O1 -g}
ldflags=${LDFLAGS:-}
for variant in enabled no-reflow blink disabled; do
	python3 - "$variant" <<'PY'
from pathlib import Path
import re, sys
v = sys.argv[1]
p = Path('patches.test-base.h').read_text()
settings = {
    'KITTY_MULTI_CURSOR_PATCH': v != 'disabled',
    'REFLOW_PATCH': v != 'no-reflow',
    'BLINKING_CURSOR_PATCH': v == 'blink',
    'FONT2_PATCH': False,
}
for key, value in settings.items():
    p, n = re.subn(r'(#define ' + key + r')\s+\d+',
                   lambda m: m[1] + ' ' + str(int(value)), p)
    assert n == 1, key
Path('patches.h').write_text(p)
Path('config.h').write_text(Path('config.def.h').read_text())
PY
	if ! make -s -j2 CFLAGS="$cflags" LDFLAGS="$ldflags" >"build-$variant.log" 2>&1; then
		cat "build-$variant.log" >&2
		exit 1
	fi
	${CC:-cc} $cflags -DTEST_ST -Iprotocols -DVERSION=\"test\" \
		$(pkg-config --cflags $packages) -c tools/multicursor_test.c -o st-test.o
	${CC:-cc} $cflags -DTEST_WL -Iprotocols -DVERSION=\"test\" \
		$(pkg-config --cflags $packages) tools/multicursor_test.c st-test.o \
		patch/vec.o kitty_graphics.o protocols/*.o \
		$ldflags $(pkg-config --libs $packages) -lfcft -lm -lutil -lrt -o multicursor-test
	printf '%s: ' "$variant"
	./multicursor-test
done

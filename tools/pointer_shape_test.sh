#!/bin/sh
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
work=$(mktemp -d "${TMPDIR:-/tmp}/st-pointer-test.XXXXXX")
trap 'if [ "${POINTER_TEST_KEEP:-0}" = 1 ]; then echo "Test tree: $work"; else rm -rf "$work"; fi' EXIT HUP INT TERM
cp "$root"/*.c "$root"/*.h "$root/Makefile" "$root/config.mk" "$work/"
cp -R "$root/patch" "$work/patch"
mkdir "$work/tools"
cp "$root/tools/pointer_shape_test.c" "$work/tools/"
cd "$work"
cp patches.h patches.test-base.h
packages='wayland-client wayland-cursor xkbcommon fontconfig freetype2 pixman-1 zlib libpng'
cflags=${CFLAGS:--O1 -g}
ldflags=${LDFLAGS:-}
# Keep access to the static listener inside the disposable test tree.
cat > wl-test.c <<'EOF'
#include "wl.c"
void test_pointer_enter(uint32_t serial)
{
    pointer_enter(NULL, xw.pointer, serial, NULL, 0, 0);
}
EOF
for variant in ${POINTER_TEST_VARIANTS:-reflow openurl hide noreflow plain noreflowhide nourl minimal customcursor legacycursor}; do
  python3 - "$variant" <<'PY'
from pathlib import Path
import re, sys
v = sys.argv[1]
s = Path('patches.test-base.h').read_text()
settings = {'REFLOW_PATCH': v == 'reflow', 'OPENURLONCLICK_PATCH': v != 'hide', 'HIDECURSOR_PATCH': v != 'openurl'}
if v == 'openurl':
    settings = {'REFLOW_PATCH': True, 'OPENURLONCLICK_PATCH': True, 'HIDECURSOR_PATCH': False}
if v == 'hide':
    settings = {'REFLOW_PATCH': True, 'OPENURLONCLICK_PATCH': False, 'HIDECURSOR_PATCH': True}
if v == 'noreflow':
    settings = {'REFLOW_PATCH': False, 'OPENURLONCLICK_PATCH': True, 'HIDECURSOR_PATCH': False}
extra = {
    'plain': (True, False, False),
    'noreflowhide': (False, True, True),
    'nourl': (False, False, True),
    'minimal': (False, False, False),
    'customcursor': (True, True, True),
    'legacycursor': (True, True, True),
}
if v in extra:
    settings = dict(zip(('REFLOW_PATCH', 'OPENURLONCLICK_PATCH', 'HIDECURSOR_PATCH'), extra[v]))
for key, val in settings.items():
    s, n = re.subn(r'(#define ' + key + r')\s+\d+', lambda m: m[1] + ' ' + str(int(val)), s)
    assert n == 1, key
Path('patches.h').write_text(s)
config = Path('config.def.h').read_text()
if v in ('customcursor', 'legacycursor'):
    name = 'review-custom-cursor' if v == 'customcursor' else 'wait'
    config, n = re.subn(r'(static char \*mouseshape = )"[^"]*";', lambda m: m[1] + '"' + name + '";', config)
    assert n == 1
Path('config.h').write_text(config)
PY
  if ! make -s -j2 CFLAGS="$cflags" LDFLAGS="$ldflags" >"build-$variant.log" 2>&1; then
    cat "build-$variant.log" >&2; exit 1
  fi
  ${CC:-cc} $cflags -Dmain=st_program_main -Iprotocols -DVERSION=\"test\" \
    $(pkg-config --cflags $packages) -c wl-test.c -o wl-test.o
  ${CC:-cc} $cflags -Iprotocols -DVERSION=\"test\" \
    $(pkg-config --cflags $packages) tools/pointer_shape_test.c wl-test.o \
    patch/vec.o kitty_graphics.o protocols/*.o $ldflags \
    -Wl,--wrap=wl_proxy_marshal_flags \
    -Wl,--wrap=wl_cursor_theme_get_cursor -Wl,--wrap=wl_cursor_theme_load \
    -Wl,--wrap=wl_cursor_image_get_buffer -Wl,--wrap=wl_compositor_create_surface \
    -Wl,--wrap=wl_surface_set_buffer_scale -Wl,--wrap=wl_surface_attach \
    -Wl,--wrap=wl_surface_damage_buffer -Wl,--wrap=wl_surface_damage \
    -Wl,--wrap=wl_surface_commit \
    $(pkg-config --libs $packages) -lfcft -lm -lutil -lrt -o pointer-test
  printf '%s: ' "$variant"
  POINTER_TEST_VARIANT="$variant" ./pointer-test
done

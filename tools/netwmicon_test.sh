#!/bin/sh
# Legacy X11 icon switches must remain harmless on the native Wayland backend.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
work=$(mktemp -d "${TMPDIR:-/tmp}/st-netwmicon-test.XXXXXX")
trap 'if [ "${NETWMICON_TEST_KEEP:-0}" = 1 ]; then echo "Test tree: $work"; else rm -rf "$work"; fi' EXIT HUP INT TERM
cp "$root"/*.c "$root"/*.h "$root/Makefile" "$root/config.mk" "$work/"
cp -R "$root/patch" "$work/patch"
cd "$work"
cp patches.h patches.test-base.h
cflags=${CFLAGS:--O1 -g}
ldflags=${LDFLAGS:-}
for variant in disabled ff legacy both; do
	python3 - "$variant" <<'PY'
from pathlib import Path
import re, sys
v = sys.argv[1]
p = Path('patches.test-base.h').read_text()
for key, enabled in [('NETWMICON_FF_PATCH', v in ('ff', 'both')),
                     ('NETWMICON_LEGACY_PATCH', v in ('legacy', 'both'))]:
    p, n = re.subn(r'(#define ' + key + r')\s+\d+',
                   lambda m: m[1] + ' ' + str(int(enabled)), p)
    assert n == 1, key
Path('patches.h').write_text(p)
PY
	make -s clean
	if ! make -s -j2 CFLAGS="$cflags" LDFLAGS="$ldflags" >"build-$variant.log" 2>&1; then
		cat "build-$variant.log" >&2
		exit 1
	fi
	# These compatibility flags must not add native X11 calls or dependencies.
	nm -u st | LC_ALL=C sort >"symbols-$variant"
	if [ "$variant" != disabled ]; then
		cmp symbols-disabled "symbols-$variant"
	fi
	printf '%s: builds; native dependencies match disabled icons\n' "$variant"
done

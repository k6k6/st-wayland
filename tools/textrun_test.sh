#!/bin/sh
# Uses fcft's public headers directly: some installations omit the private
# tllist pkg-config dependency even though dynamic linking works correctly.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
work=$(mktemp -d "${TMPDIR:-/tmp}/st-textrun-test.XXXXXX")
trap 'rm -rf "$work"' EXIT HUP INT TERM

# Isolate from user fontconfig aliases so DejaVu Serif keeps its fi ligature.
if [ -z "${FONTCONFIG_FILE:-}" ]; then
	cat >"$work/fonts.conf" <<EOF
<?xml version="1.0"?>
<!DOCTYPE fontconfig SYSTEM "urn:fontconfig:fonts.dtd">
<fontconfig>
  <dir>/usr/share/fonts</dir>
  <dir>/usr/local/share/fonts</dir>
  <cachedir>$work/fc-cache</cachedir>
</fontconfig>
EOF
	export FONTCONFIG_FILE="$work/fonts.conf"
fi

for budget in 8388608 1024; do
	${CC:-cc} ${CFLAGS:--O1 -g} -DTEXTRUN_MAXBYTES="$budget" \
		$(pkg-config --cflags pixman-1) "$root/tools/textrun_test.c" \
		-lfcft $(pkg-config --libs pixman-1) ${LDFLAGS:-} -o "$work/test"
	"$work/test"
done

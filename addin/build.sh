#!/bin/sh
# Build + package the MIDIMouse addin into addin/dist/: armv7 (Gen1, MPC OS 3.x) and aarch64 (Gen2).
# Needs: arm-linux-gnueabihf-gcc, aarch64-linux-gnu-gcc, and the Open MPC tools (mpc-vst-plugins) for
# release_addin.py + catalog_check.py. Point MPCTOOLS at a CURRENT mpc-vst-plugins/tools checkout
# (default: ../mpc-vst-plugins/tools) - an old checkout ships an old installer template and the catalog flags it.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
MPCTOOLS=${MPCTOOLS:-$HERE/../mpc-vst-plugins/tools}
VER=${1:-1.0.0}
SRC="$HERE/../lab/mouse/midimouse.c"
ABOUT="Drive MPC from a USB mouse: wheel steps values, middle latches Shift, right-click cycles Grid tools, side buttons play/stop."
rm -f "$HERE"/dist/*.zip
cp "$HERE/../LICENSE" "$HERE/package/LICENSE"

build() {   # $1 = compiler, $2.. = extra flags
    cc=$1; shift
    work=$(mktemp -d)
    cp -r "$HERE/package/." "$work/"
    # gnu11 so glibc doesn't emit its C23-only fscanf/strtol symbols (keeps us under the catalog's glibc cap)
    "$cc" -std=gnu11 "$@" -U_FORTIFY_SOURCE -shared -fPIC -O2 -Wall -Wextra \
        -o "$work/midimouse.so" "$SRC" -lpthread -ldl
    python3 "$MPCTOOLS/release_addin.py" --dir "$work" --version "$VER" \
        --repo 3dthc/MPC-MIDI-Converter --license MIT --about "$ABOUT" -o "$HERE/dist"
    rm -rf "$work"
}
build arm-linux-gnueabihf-gcc -D_TIME_BITS=32
build aarch64-linux-gnu-gcc

for z in "$HERE"/dist/*.zip; do python3 "$MPCTOOLS/catalog_check.py" "$z" --catalog; done

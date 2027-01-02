#!/bin/sh
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

gcc -std=gnu99 -Wall -Wextra -fsanitize=address,undefined -g -O1 \
    "$root/tests/test_qr.c" \
    "$root/qr_time.c" \
    "$root/qr_luma.c" \
    "$root/qr_offset.c" \
    "$root/quirc/quirc.c" \
    "$root/quirc/decode.c" \
    "$root/quirc/identify.c" \
    "$root/quirc/version_db.c" \
    -lm -o "$tmp/test_qr"
"$tmp/test_qr"

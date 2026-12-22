#!/bin/bash
# Builds qpdump next to this script. Needs git, cmake, a C++ compiler, network once.
set -euo pipefail
T="$(cd "$(dirname "$0")" && pwd)"; B="$T/build"; REV=7ba65889d3d6d8a0d99b5360b028243ba843be3a   # v1.0.16
mkdir -p "$B"
if [ ! -d "$B/libde265/.git" ]; then
    git clone -q --depth 1 --branch v1.0.16 https://github.com/strukturag/libde265 "$B/libde265"
    [ "$(git -C "$B/libde265" rev-parse HEAD)" = "$REV" ] || { echo "unexpected libde265 revision" >&2; exit 1; }
    git -C "$B/libde265" apply "$T/libde265_ctu_bytes.patch"
fi
cmake -S "$B/libde265" -B "$B/out" -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF \
      -DENABLE_SDL=OFF -DENABLE_ENCODER=OFF -DCMAKE_POLICY_VERSION_MINIMUM=3.5 >/dev/null
cmake --build "$B/out" --target de265 -j 6 2>&1 | tail -1
LIB="$(find "$B/out" -name 'libde265.a' | head -1)"
c++ -O2 -std=c++17 -I"$B/libde265" -I"$B/out" -I"$B/libde265/libde265" -I"$B/out/libde265" "$T/qpdump.cc" "$LIB" -lpthread -o "$B/qpdump"
echo "built $B/qpdump"

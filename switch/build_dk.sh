#!/usr/bin/env bash
# Build Def Jam: Fight for NY (Xbox) with the bare-metal Deko3D renderer,
# vendored patched uam (19 patches), and XRTEX01 HD texture replacement.
#
# Output:
#   <SD_ROOT>/switch/defjamx/defjamx.nro
#   <SD_ROOT>/switch/defjamx/defjamx_env.txt
#   <SD_ROOT>/switch/defjamx/mods/    (drop Thunderstore HD packs here!)
#
# Environment:
#   DEVKITPRO     default /opt/devkitpro
#   BUILD_DIR     default $REPO/build-switch-dk
#   SD_ROOT       default $REPO/switch_sd
#   STAGE_GAME=0  skip copying the 2.9 GB disc files
#   LTO=1         enable Link-Time Optimization on lifted code
#   JOBS          override parallel build jobs
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
export DEVKITPRO="${DEVKITPRO:-/opt/devkitpro}"
BUILD="${BUILD_DIR:-$REPO/build-switch-dk}"
SD="${SD_ROOT:-$REPO/switch_sd}"
GEN="${DEFJAM_GEN_DIR:-$REPO/gen}"
GAME="${DEFJAM_GAME_SRC:-$REPO/game}"

fail() { echo "error: $*" >&2; exit 1; }
[ -f "$DEVKITPRO/cmake/Switch.cmake" ] || fail "devkitPro not found at $DEVKITPRO"
[ -f "$DEVKITPRO/libnx/include/deko3d.h" ] || fail "deko3d missing in $DEVKITPRO/libnx"
[ -f "$GEN/recomp_funcs.h" ] || fail "no generated code in $GEN (run tools/regen.sh)"

if [ -z "${JOBS:-}" ]; then
    mem_mb=$(( $(awk '/^MemAvailable:/ {print $2}' /proc/meminfo) / 1024 ))
    JOBS=$(( mem_mb / 1500 ))
    [ "$JOBS" -lt 1 ] && JOBS=1
    MAX_CPU=$(( $(nproc) - 1 ))
    [ "$MAX_CPU" -lt 1 ] && MAX_CPU=1
    [ "$JOBS" -gt "$MAX_CPU" ] && JOBS="$MAX_CPU"
fi

LTO_ARGS=(-DDEFJAM_LTO=OFF)
if [ "${LTO:-0}" = "1" ]; then
    LTO_ARGS=(-DDEFJAM_LTO=ON -DDEFJAM_LTO_JOBS="${LTO_JOBS:-2}")
fi

echo "[build_dk] configuring (JOBS=$JOBS, LTO=${LTO:-0})..."
env -u CFLAGS -u CXXFLAGS -u LDFLAGS /usr/bin/cmake -S "$REPO" -B "$BUILD" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$DEVKITPRO/cmake/Switch.cmake" \
    -DCMAKE_BUILD_TYPE=Release \
    -DDEFJAM_DEKO3D=ON \
    -DDEFJAM_VULKAN=OFF \
    -DDEFJAM_GEN_DIR="$GEN" \
    -DDEFJAM_SWITCH_ICON="$REPO/assets/icon.jpg" \
    "${LTO_ARGS[@]}"

echo "[build_dk] compiling with -j$JOBS..."
env -u CFLAGS -u CXXFLAGS -u LDFLAGS nice -n 10 ionice -c2 -n7 /usr/bin/ninja -C "$BUILD" -j"$JOBS"

DEST="$SD/switch/defjamx"
mkdir -p "$DEST/mods"
cp "$BUILD/defjam_recomp.nro" "$DEST/defjamx.nro"
[ -e "$DEST/defjamx_env.txt" ] || cp "$REPO/switch/defjamx_env.txt" "$DEST/defjamx_env.txt"
cp "$REPO/switch/LICENSES.txt" "$DEST/LICENSES.txt"

if [ "${STAGE_GAME:-0}" = "1" ] && [ -f "$GAME/default.xbe" ]; then
    mkdir -p "$DEST/game"
    rsync -a --size-only "$GAME/" "$DEST/game/" --exclude '*_analysis.json'
fi

echo ""
echo "[build_dk] DONE: $DEST/defjamx.nro ($(stat -c %s "$DEST/defjamx.nro") bytes)"
echo "  Put Thunderstore HD texture packs in: $DEST/mods/<pack_name>/manifest.ini"

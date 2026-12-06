#!/bin/bash
# build.sh [x86|arm64|all]: fpvrx + simbeats against kepyur's DSP (GPL-2.0). Run ./fetch-kepyur.sh first,
# or point KEPYUR at another checkout's native/ directory.
# Needs g++ (x86 build, for offline decoding and the simulator) and aarch64-linux-gnu-g++ (phone build).
set -e
cd "$(dirname "$0")"
K=${KEPYUR:-$PWD/third_party/kepyur/native}
[ -f "$K/dsp/video.h" ] || { echo "kepyur not found at $K: run ./fetch-kepyur.sh"; exit 1; }
SRC=""
for f in video demod acquire burst_lock channel_filter deinterlace field_rhythm filter_colour fold line_draw \
         line_hold line_separator picture_filters sync_levels vert_sync spectrum combine log; do SRC="$SRC $K/dsp/$f.cpp"; done
W=${1:-all}
mkdir -p out
if [ "$W" = x86 ] || [ "$W" = all ]; then
  g++ -std=c++20 -O3 -ffast-math -I$K/dsp -I$K/tests -o out/simbeats simbeats.cpp $SRC -lpthread
  g++ -std=c++20 -O3 -ffast-math -I$K/dsp -o out/fpvrx_x86 fpvrx.cpp $SRC -lpthread
fi
if [ "$W" = arm64 ] || [ "$W" = all ]; then
  aarch64-linux-gnu-g++ -std=c++20 -O3 -ffast-math -mcpu=cortex-a76 -static -I$K/dsp -o out/fpvrx fpvrx.cpp $SRC -lpthread
fi
ls -la out

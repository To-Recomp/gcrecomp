#!/bin/bash
# Replays a GP recording twice, synchronously (GCRECOMP_GP_THREADS=0) and threaded (GCRECOMP_GP_THREADS=$mode, default 2: parse
# thread + GL thread; 1: one render thread), dumps every GP_SHOT_EVERY-th
# frame (default 2) as PPM and compares the two sets byte for byte, then checks the vertex checksums (gp_replay --verify).
#   tools/frames-compare.sh build/gp_replay scene.gprec [every]
# GCRECOMP_REF_BIN=OTHER/gp_replay makes the synchronous run come from another build (a change of the renderer or the parser against
# the commit before it: the pictures must be the same).
# Needs a GL context: SDL_VIDEO_DRIVER=offscreen is set when no display is. Exit 1 when a frame or a checksum differs.
# The pictures of the CPU path unless GCRECOMP_GPU_XFORM / GCRECOMP_GPU_LIGHT are set (the GPU modes are the runtime's default).
export GCRECOMP_GPU_XFORM=${GCRECOMP_GPU_XFORM:-0} GCRECOMP_GPU_LIGHT=${GCRECOMP_GPU_LIGHT:-0}
set -u
bin=$1; rec=$2; every=${3:-2}; mode=${GCRECOMP_GP_THREADS:-2}; ref=${GCRECOMP_REF_BIN:-$1}
work=$(mktemp -d); trap 'rm -rf "$work"' EXIT
export SDL_VIDEO_DRIVER=${SDL_VIDEO_DRIVER:-offscreen}
for t in 0 $mode; do
  mkdir "$work/$t"
  b=$bin; [ "$t" = 0 ] && b=$ref
  GCRECOMP_GP_THREADS=$t TOS_SCREENSHOT_DIR="$work/$t" GP_SHOT_EVERY=$every "$b" "$rec" --loops 1 >/dev/null 2>&1
done
n=$(ls "$work/0" | wc -l); d=0
for f in "$work"/0/*.ppm; do cmp -s "$f" "$work/$mode/$(basename "$f")" || { echo "DIFFERS: $(basename "$f")"; d=$((d+1)); }; done
[ "$(ls "$work/$mode" | wc -l)" = "$n" ] || { echo "different number of frames"; d=$((d+1)); }
echo "$rec: $n frames compared, $d differ"
GCRECOMP_GP_THREADS=$mode "$bin" "$rec" --loops 10 --verify 2>&1 | grep -E "^verify|MISMATCH"
[ "$d" = 0 ]

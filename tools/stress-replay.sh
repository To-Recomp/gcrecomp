#!/bin/bash
# Replays a recording with GCRECOMP_GPU_XFORM=1 synchronously (the reference) and then many times with the render threads, a tiny pool of constants slots
# (GCRECOMP_GP_XFORM_SLOTS, so that the rings wrap every few draws) and randomised pauses in both threads (GCRECOMP_GP_STRESS=seed), and compares every
# presented frame byte for byte. Any difference is a race or a slot that was overwritten while a draw still needed it.
#   tools/stress-replay.sh build/gp_replay scene.gprec [runs] [slots]
# Exit status 1 when a frame differs. Needs a GL context (SDL_VIDEO_DRIVER=offscreen is set when none is).
set -u
bin=$1; rec=$2; runs=${3:-20}; slots=${4:-32}
work=$(mktemp -d); trap 'rm -rf "$work"' EXIT
export SDL_VIDEO_DRIVER=${SDL_VIDEO_DRIVER:-offscreen}
mkdir "$work/ref"
GCRECOMP_GPU_XFORM=1 GCRECOMP_GPU_LIGHT=1 GCRECOMP_GP_THREADS=0 TOS_SCREENSHOT_DIR="$work/ref" GP_SHOT_EVERY=2 "$bin" "$rec" --loops 1 >/dev/null 2>&1
bad=0
for i in $(seq 1 "$runs"); do
  mode=$((1 + i % 2))
  d="$work/run"; rm -rf "$d"; mkdir "$d"
  GCRECOMP_GPU_XFORM=1 GCRECOMP_GPU_LIGHT=1 GCRECOMP_GP_THREADS=$mode GCRECOMP_GP_XFORM_SLOTS=$slots GCRECOMP_GP_STRESS=$i TOS_SCREENSHOT_DIR="$d" GP_SHOT_EVERY=2 "$bin" "$rec" --loops 1 >/dev/null 2>&1
  n=0
  for f in "$work"/ref/*.ppm; do cmp -s "$f" "$d/$(basename "$f")" || n=$((n+1)); done
  [ "$(ls "$d" | wc -l)" = "$(ls "$work/ref" | wc -l)" ] || n=$((n+1000))
  [ "$n" = 0 ] || { echo "seed $i (threads $mode, $slots slots): $n frames differ"; bad=1; }
done
echo "$rec: $runs stress runs, $([ $bad = 0 ] && echo 'all frames identical' || echo 'MISMATCH')"
exit $bad

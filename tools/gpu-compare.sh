#!/bin/bash
# Renders a GP recording with the default path (the reference, one thread, no GPU flags) and with the experimental GPU flags (threads 0, 1
# and 2) and compares the frames and the depth buffers with a tolerance (tools/frames-diff.py): the GPU paths are not bit-identical.
#   GPU_COMPARE_FLAGS="GCRECOMP_GPU_XFORM=0 GCRECOMP_GPU_LIGHT=1" tools/gpu-compare.sh build/gp_replay scene.gprec [every] [outdir]
#   GPU_COMPARE_FLAGS="GCRECOMP_GPU_XFORM=1 GCRECOMP_GPU_LIGHT=1" GPU_COMPARE_DIFF="--max-diff 255 --over2 0.005 --mean 0.002" tools/gpu-compare.sh ...
# GPU_COMPARE_FLAGS: the environment of the test runs (default: the lighting alone). GPU_COMPARE_REF: the environment of the reference
# (default the CPU path, GCRECOMP_GPU_XFORM=0 GCRECOMP_GPU_LIGHT=0; e.g. GCRECOMP_GPU_XFORM=0 GCRECOMP_GPU_LIGHT=1 to compare the transform alone). GPU_COMPARE_DIFF: arguments of frames-diff.py (the acceptance
# thresholds). GPU_COMPARE_THREADS: the thread modes (default 0 1 2).
# outdir (default: a temporary directory that is removed) keeps the difference pictures of the worst frames: do not commit them.
set -u
bin=$1; rec=$2; every=${3:-1}; keep=${4:-}
here=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d); [ -z "$keep" ] && trap 'rm -rf "$work"' EXIT
export SDL_VIDEO_DRIVER=${SDL_VIDEO_DRIVER:-offscreen}
mkdir "$work/ref"
# shellcheck disable=SC2086
env ${GPU_COMPARE_REF:-GCRECOMP_GPU_XFORM=0 GCRECOMP_GPU_LIGHT=0} GCRECOMP_GP_THREADS=0 GP_SHOT_DEPTH=1 TOS_SCREENSHOT_DIR="$work/ref" GP_SHOT_EVERY=$every "$bin" "$rec" --loops 1 >/dev/null 2>&1
status=0
for t in ${GPU_COMPARE_THREADS:-0 1 2}; do
  mkdir "$work/t$t"
  # shellcheck disable=SC2086
  env ${GPU_COMPARE_FLAGS:-GCRECOMP_GPU_XFORM=0 GCRECOMP_GPU_LIGHT=1} GCRECOMP_GP_THREADS=$t GP_SHOT_DEPTH=1 TOS_SCREENSHOT_DIR="$work/t$t" GP_SHOT_EVERY=$every "$bin" "$rec" --loops 1 >/dev/null 2>&1
  echo "== $rec, ${GPU_COMPARE_FLAGS:-GCRECOMP_GPU_XFORM=0 GCRECOMP_GPU_LIGHT=1} (reference: ${GPU_COMPARE_REF:-the CPU path}), threads=$t"
  # shellcheck disable=SC2086
  python3 "$here/frames-diff.py" "$work/ref" "$work/t$t" ${GPU_COMPARE_DIFF:-} ${keep:+--out "$keep/$(basename "$rec" .gprec)-t$t"} || status=1
done
exit $status

#!/bin/bash
# Renders a GP recording with the CPU lighting (the reference, one thread) and with GCRECOMP_GPU_LIGHT=1 (threads 0 and 2) and compares the
# frames with a tolerance (tools/frames-diff.py): the GPU lighting is experimental and not bit-identical.
#   tools/gpu-light-compare.sh build/gp_replay scene.gprec [every] [outdir]
# outdir (default: a temporary directory that is removed) keeps the difference pictures of the worst frames: do not commit them.
set -u
bin=$1; rec=$2; every=${3:-1}; keep=${4:-}
here=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d); [ -z "$keep" ] && trap 'rm -rf "$work"' EXIT
export SDL_VIDEO_DRIVER=${SDL_VIDEO_DRIVER:-offscreen}
mkdir "$work/ref"
GCRECOMP_GPU_LIGHT=0 GCRECOMP_GP_THREADS=0 TOS_SCREENSHOT_DIR="$work/ref" GP_SHOT_EVERY=$every "$bin" "$rec" --loops 1 >/dev/null 2>&1
status=0
for t in ${GPU_LIGHT_THREADS:-0 1 2}; do
  mkdir "$work/t$t"
  GCRECOMP_GPU_LIGHT=1 GCRECOMP_GP_THREADS=$t TOS_SCREENSHOT_DIR="$work/t$t" GP_SHOT_EVERY=$every "$bin" "$rec" --loops 1 >/dev/null 2>&1
  echo "== $rec, GPU lighting, threads=$t"
  python3 "$here/frames-diff.py" "$work/ref" "$work/t$t" ${keep:+--out "$keep/$(basename "$rec" .gprec)-t$t"} || status=1
done
exit $status

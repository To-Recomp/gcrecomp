#!/usr/bin/env bash
# Survey which GP features a game uses over many saves: for every .gci of a directory, a card holding only that save,
# the game loads it, is looked at while the scene loads and walks (tools/input-scripts/tos-load-save.txt, tos-survey-loading.txt, tos-survey-walk.txt), and the renderer's own
# counters and the diagnostic bundles' summary.txt say what the scenes drew.
#
#   tools/feature-survey.sh --bin tos_boot --dol main.dol --files FILES --saves DIR --out OUT \
#       --card-gci build/card_gci [--game-code GQSF] [--seconds 150] [--only PATTERN] [--keep-shots]
#
# Per save, OUT/NAME/ gets run.log and the diag-* bundles; OUT/report.txt lists, per save, the `[GL]` feature lines of
# the log (printed at exit: draws with indirect texturing, with fog range adjustment, fog, mipmaps, ...) and every
# feature the bundles flag `NOT IMPLEMENTED`. Pictures of the game are removed unless --keep-shots; they never go to git.
# SURVEY_WRAP (environment) is a command put in front of each game run, e.g. `flock /var/tmp/lock nice -n 19`.
# --game-code rewrites the game code of the saves (a test aid: a save of another region of the same game is only
# seen by the game with its own code). The load script's first entry of the list is the save, so each save has its own card.
set -euo pipefail
here="$(cd "$(dirname "$0")/.." && pwd)"
bin=""; dol=""; files=""; saves=""; out=""; cardgci=""; code=""; seconds=150; only=""; keep=0
while [ $# -gt 0 ]; do
  case "$1" in
    --bin) bin="$2"; shift 2 ;; --dol) dol="$2"; shift 2 ;; --files) files="$2"; shift 2 ;; --saves) saves="$2"; shift 2 ;;
    --out) out="$2"; shift 2 ;; --card-gci) cardgci="$2"; shift 2 ;; --game-code) code="$2"; shift 2 ;;
    --seconds) seconds="$2"; shift 2 ;; --only) only="$2"; shift 2 ;; --keep-shots) keep=1; shift ;;
    -h|--help) awk 'NR>1 && /^#/ {sub(/^# ?/, ""); print; next} NR>1 {exit}' "$0"; exit 0 ;;
    *) echo "unknown option $1" >&2; exit 2 ;;
  esac
done
[ -n "$bin" ] && [ -n "$dol" ] && [ -n "$files" ] && [ -n "$saves" ] && [ -n "$out" ] && [ -n "$cardgci" ] || { echo "need --bin --dol --files --saves --out --card-gci" >&2; exit 2; }
mkdir -p "$out"; report="$out/report.txt"; : > "$report"
for gci in "$saves"/*${only}*.gci; do
  [ -f "$gci" ] || continue
  name="$(basename "$gci" .gci)"; dir="$out/$name"
  rm -rf "$dir" "$dir.card"; mkdir -p "$out"
  card="$out/$name.seed.card"; rm -f "$card"
  "$cardgci" "$card" import "$gci" ${code:+--game-code "$code"} >/dev/null
  # The game lists the saves by file name (TOS_000, TOS_001, ...): the cursor starts on the first entry.
  idx="$("$cardgci" "$card" list | sed -n 's/.* TOS_0*\([0-9][0-9]*\) .*/\1/p;s/.* TOS_\(000\) .*/0/p' | head -1)"
  load="$out/$name.load.txt"
  { sed -e '/NEXT-SAVE/d' -e '/^wait-file d.d/d' -e '/^wait 900/d' -e '/^shot loaded/d' "$here/tools/input-scripts/tos-load-save.txt" | awk -v n="${idx:-0}" '/^press A; wait 100 +# slot A/ {print; for (i = 0; i < n; i++) print "press D; wait 30"; next} {print}'; } > "$load"
  GCRECOMP_DIAG_DIR="$dir" ${SURVEY_WRAP:-} "$here/tools/run-scripted.sh" --bin "$bin" --dol "$dol" --files "$files" --card-in "$card" \
    --script "$load" --script "$here/tools/input-scripts/tos-survey-loading.txt" --script "$here/tools/input-scripts/tos-survey-walk.txt" \
    --seconds "$seconds" --out "$dir" --shot-every 100000 >/dev/null || true
  {
    echo "== $name"
    grep -E '^\[GL\] .*(indirect|range adjust|feature use)|^\[gp\] [0-9]+ frames' "$dir/run.log" | sort -u || true
    for s in "$dir"/diag-*/summary.txt; do [ -f "$s" ] && grep -H 'NOT IMPLEMENTED' "$s" || true; done
    grep -c 'game opened' "$dir/run.log" | sed 's/^/files opened: /' || true
  } >> "$report"
  rm -f "$card" "$dir.card" "$load"
  [ "$keep" = 1 ] || find "$dir" \( -name '*.ppm' -o -name '*.pgm' \) -delete
done
echo "report: $report"

#!/usr/bin/env bash
# Headless REAPER host test for every built format.
# usage: run_reaper_tests.sh <reaper-executable> <work-dir> [formats...]
# REAPER's plug-in paths (reaper.ini: vstpath / clap_path_* / lv2path_*) must
# point at the build artefacts. Needs Xvfb (xvfb-run) on Linux.
set -u
REAPER="$1"; WORK="$2"; shift 2
FORMATS=("${@:-VST3 CLAP LV2}")
[ $# -eq 0 ] && FORMATS=(VST3 CLAP LV2)
HERE="$(cd "$(dirname "$0")" && pwd)"
mkdir -p "$WORK/out"
python3 "$HERE/make_signals.py" "$WORK"
cp "$HERE/host_test.lua" "$WORK/"
tags=()
for f in "${FORMATS[@]}"; do
  tag=$(echo "$f" | tr '[:upper:]' '[:lower:]')
  rm -f "$WORK/out/${tag}_"*.wav
  ZR_DIR="$WORK" ZR_FORMAT="$f:ZeroRes" timeout 300 xvfb-run -a "$REAPER" -nosplash -new "$WORK/host_test.lua" >"$WORK/reaper_$tag.log" 2>&1
  echo "--- $f: $(tr '\n' ' ' < "$WORK/out/log_$tag.txt" | cut -c1-200)"
  tags+=("$tag")
done
python3 "$HERE/analyze.py" "$WORK" "${tags[@]}"

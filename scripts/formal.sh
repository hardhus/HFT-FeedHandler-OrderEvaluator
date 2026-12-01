#!/usr/bin/env bash
# Formal proofs (audit/16 S5): sby with the yosys-slang front end, every task below, one by one, then every
# mutant in firmware/formal/mutants.tsv (each must be caught).
# Usage: scripts/formal.sh [deep]   (deep: also the long black-box bmc runs with tagged words)
# Output: $HFT_BUILD_DIR/formal/<sby>_<task>/ ; exit 1 if any task fails (a cover task fails on an unreached
# cover, so no proof passes vacuously).
set -uo pipefail
cd "$(dirname "$0")/.."
out="${HFT_BUILD_DIR:-build}/formal"
mkdir -p "$out"
out="$(cd "$out" && pwd)"
cd firmware/formal  # sby resolves [files] from the working directory

runs=(
  "axis_skid_buffer prove" "axis_skid_buffer cover"
  "cdc_async_fifo prove_mbox" "cdc_async_fifo prove_ring"
  "cdc_async_fifo prove_rt_mbox" "cdc_async_fifo prove_rt_ring"
  "cdc_async_fifo cover_mbox" "cdc_async_fifo cover_ring"
  "cdc_async_fifo cover_rt_mbox" "cdc_async_fifo cover_rt_ring"
  "cdc_async_fifo powerup_mbox" "cdc_async_fifo powerup_ring" "cdc_async_fifo powerup_reach"
)
if [[ "${1:-}" == "deep" ]]; then
  runs+=("cdc_async_fifo rt_mbox" "cdc_async_fifo rt_ring" "cdc_async_fifo rt_cover_mbox" "cdc_async_fifo rt_cover_ring")
fi

fail=0
for r in "${runs[@]}"; do
  read -r name task <<<"$r"
  start=$(date +%s)
  if sby -f -d "$out/${name}_$task" "$name.sby" "$task" >"$out/${name}_$task.log" 2>&1; then
    status=PASS
  else
    status=FAIL
    fail=1
  fi
  printf '%s %-34s %4d s\n' "$status" "$name $task" "$(($(date +%s) - start))"
  if [[ $status == FAIL ]]; then grep -E 'failed assertion|unreached cover|ERROR' "$out/${name}_$task.log" | head -5; fi
done

# Mutants (mutants.tsv): each one must make its task fail with a counterexample, so a harness that got weaker
# (or an RTL change that a mutant no longer matches) fails here. Each runs on a copy of formal/ and rtl/common/.
src="$(cd ../rtl/common && pwd)"
while IFS=$'\t' read -r name sby task file script why; do
  [[ -z "$name" || "$name" == \#* ]] && continue
  d="$out/mut/$name"
  rm -rf "$d"
  mkdir -p "$d/formal" "$d/rtl/common"
  cp ./*.sby ./*.sv "$d/formal/"
  cp "$src"/*.sv "$d/rtl/common/"
  sed -e "$script" "$src/$file" >"$d/rtl/common/$file"
  start=$(date +%s)
  if cmp -s "$d/rtl/common/$file" "$src/$file"; then
    status="FAIL (mutant does not apply)"
  else
    (cd "$d/formal" && sby -f -d run "$sby.sby" "$task" >"$d/sby.log" 2>&1)
    rc=$?
    if [[ $rc -eq 2 ]] && grep -q 'failed assertion' "$d/sby.log"; then
      status="PASS (caught at $(grep 'failed assertion' "$d/sby.log" | grep -m1 -oE 'step [0-9]+$'))"
    else
      status="FAIL (survived, sby rc=$rc)"
    fi
  fi
  [[ $status == FAIL* ]] && fail=1
  printf '%s mutant %-26s %4d s  %s\n' "${status%% *}" "$name" "$(($(date +%s) - start))" "${status#* } - $why"
done <mutants.tsv
exit $fail

#!/usr/bin/env bash
# Runs the load reference barrier smoke test on:
#   1. the official runtime (baseline),
#   2. the forked runtime overlaid on the official one (same version), in several modes,
# and checks that every run passes and prints exactly the baseline output.
#
# Usage: run-smoke.sh <official dotnet root> <fork artifacts bin dir> <test dll> [checked jit dir]
#   e.g. run-smoke.sh /opt/dotnet artifacts/bin/coreclr/linux.x64.Release out/LrbSmoke.dll
set -euo pipefail

official_root=$1
fork_bin=$2
test_dll=$3
checked_jit_dir=${4:-}
runtime_version=10.0.15

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

make_overlay() {
    local dest=$1 jit_dir=$2
    mkdir -p "$dest/shared/Microsoft.NETCore.App"
    cp -a "$official_root/dotnet" "$official_root/host" "$dest/"
    cp -a "$official_root/shared/Microsoft.NETCore.App/$runtime_version" "$dest/shared/Microsoft.NETCore.App/"
    cp "$fork_bin/libcoreclr.so" "$dest/shared/Microsoft.NETCore.App/$runtime_version/"
    cp "$jit_dir/libclrjit.so" "$dest/shared/Microsoft.NETCore.App/$runtime_version/"
}

make_overlay "$work/fork" "$fork_bin"
if [[ -n "$checked_jit_dir" ]]; then
    make_overlay "$work/fork-checked-jit" "$checked_jit_dir"
fi

baseline_status=0
"$official_root/dotnet" "$test_dll" > "$work/baseline.txt" || baseline_status=$?
if [[ $baseline_status -ne 100 ]]; then
    echo "baseline run failed (exit $baseline_status)"
    exit 1
fi

failed=0
run_mode() {
    local name=$1 root=$2; shift 2
    local out="$work/$name.txt" err="$work/$name.err" status=0
    env "$@" "$root/dotnet" "$test_dll" > "$out" 2> "$err" || status=$?
    if [[ $status -ne 100 ]] || ! diff -q "$work/baseline.txt" "$out" > /dev/null; then
        echo "FAIL  $name (exit $status)"
        diff "$work/baseline.txt" "$out" | head -20 || true
        tail -20 "$err"
        failed=1
    else
        echo "ok    $name $(grep -h 'load reference barrier' "$err" || true)"
    fi
}

lrb=(DOTNET_GCForceLoadBarriers=1 DOTNET_GCLoadBarrierStats=1)

run_mode fork-plain              "$work/fork"
run_mode fork-lrb                "$work/fork" "${lrb[@]}"
run_mode fork-lrb-gcstress-gen0  "$work/fork" "${lrb[@]}" DOTNET_GCgen0size=0x20000
run_mode fork-lrb-fullopts       "$work/fork" "${lrb[@]}" DOTNET_TieredCompilation=0
run_mode fork-lrb-minopts        "$work/fork" "${lrb[@]}" DOTNET_JITMinOpts=1
run_mode fork-lrb-server-gc      "$work/fork" "${lrb[@]}" DOTNET_gcServer=1
run_mode fork-lrb-osr            "$work/fork" "${lrb[@]}" DOTNET_TC_OnStackReplacement_InitialCounter=1 DOTNET_OSR_HitLimit=1

if [[ -n "$checked_jit_dir" ]]; then
    run_mode checked-jit-lrb             "$work/fork-checked-jit" "${lrb[@]}"
    run_mode checked-jit-lrb-fullopts    "$work/fork-checked-jit" "${lrb[@]}" DOTNET_TieredCompilation=0
    for stress in 1 2 0x47 0x1000 0x2000; do
        run_mode "checked-jit-lrb-jitstress-$stress" "$work/fork-checked-jit" "${lrb[@]}" DOTNET_JitStress=$stress DOTNET_TieredCompilation=0
    done
    run_mode checked-jit-lrb-splittrees  "$work/fork-checked-jit" "${lrb[@]}" DOTNET_JitStressModeNames="STRESS_SPLIT_TREES_RANDOMLY STRESS_SPLIT_TREES_REMOVE_COMMAS" DOTNET_TieredCompilation=0
fi

exit $failed

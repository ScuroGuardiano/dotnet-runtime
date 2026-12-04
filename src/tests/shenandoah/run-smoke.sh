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
    cp "$fork_bin/libclrgcshen.so" "$dest/shared/Microsoft.NETCore.App/$runtime_version/"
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
        echo "ok    $name $(grep -h '^\[GC\] load reference barrier' "$err" || true)$(grep -h '^\[shenandoah\] cycles' "$err" | cut -d, -f1,3,4 || true)"
    fi
}

lrb=(DOTNET_GCForceLoadBarriers=1 DOTNET_GCLoadBarrierStats=1)
export DOTNET_GCShenStats=1

run_mode fork-plain              "$work/fork"
run_mode fork-lrb                "$work/fork" "${lrb[@]}"
run_mode fork-lrb-gcstress-gen0  "$work/fork" "${lrb[@]}" DOTNET_GCgen0size=0x20000
run_mode fork-lrb-fullopts       "$work/fork" "${lrb[@]}" DOTNET_TieredCompilation=0
run_mode fork-lrb-minopts        "$work/fork" "${lrb[@]}" DOTNET_JITMinOpts=1
run_mode fork-lrb-server-gc      "$work/fork" "${lrb[@]}" DOTNET_gcServer=1
run_mode fork-lrb-osr            "$work/fork" "${lrb[@]}" DOTNET_TC_OnStackReplacement_InitialCounter=1 DOTNET_OSR_HitLimit=1

# The Shenandoah-style GC (libclrgcshen.so). Default: every cycle completes in one pause
# (no barriers required), so it also runs on the official runtime.
shen=(DOTNET_GCName=libclrgcshen.so)
shen_official=(DOTNET_GCPath="$(realpath "$fork_bin/libclrgcshen.so")")
run_mode shen                    "$work/fork" "${shen[@]}"
run_mode shen-verify-aggressive  "$work/fork" "${shen[@]}" DOTNET_GCShenVerify=1 DOTNET_GCShenAggressive=1
run_mode shen-small-budget       "$work/fork" "${shen[@]}" DOTNET_GCShenVerify=1 DOTNET_GCShenAggressive=1 DOTNET_GCgen0size=0x80000
run_mode shen-fullopts           "$work/fork" "${shen[@]}" DOTNET_GCShenAggressive=1 DOTNET_TieredCompilation=0
run_mode shen-hard-limit         "$work/fork" "${shen[@]}" DOTNET_GCHeapHardLimit=0x10000000
run_mode shen-official           "$official_root" "${shen_official[@]}"
run_mode shen-official-verify    "$official_root" "${shen_official[@]}" DOTNET_GCShenVerify=1 DOTNET_GCShenAggressive=1

# Window mode: the cycle is split into two pauses and the mutator runs between them with
# forwarded objects in the heap (needs the barriers, i.e. the forked runtime). With
# GCShenVerify=1 the from-space copies are poisoned, so any use of a stale reference
# crashes (or is reported at the second pause) instead of silently reading old data.
win=("${shen[@]}" DOTNET_GCShenConcurrentWindow=1 DOTNET_GCShenVerify=1 DOTNET_GCShenAggressive=1)
run_mode shen-window             "$work/fork" "${shen[@]}" DOTNET_GCShenConcurrentWindow=1
run_mode shen-window-verify      "$work/fork" "${win[@]}"
run_mode shen-window-fullopts    "$work/fork" "${win[@]}" DOTNET_TieredCompilation=0
run_mode shen-window-minopts     "$work/fork" "${win[@]}" DOTNET_JITMinOpts=1
run_mode shen-window-osr         "$work/fork" "${win[@]}" DOTNET_TC_OnStackReplacement_InitialCounter=1 DOTNET_OSR_HitLimit=1
run_mode shen-window-small       "$work/fork" "${win[@]}" DOTNET_GCgen0size=0x80000
run_mode shen-window-long        "$work/fork" "${win[@]}" DOTNET_GCShenWindowMs=0x14
# The official runtime has no barriers: the window must be refused there, not opened.
run_mode shen-official-window    "$official_root" "${shen_official[@]}" DOTNET_GCShenConcurrentWindow=1 DOTNET_GCShenVerify=1 DOTNET_GCShenAggressive=1

if [[ -n "$checked_jit_dir" ]]; then
    run_mode checked-jit-lrb             "$work/fork-checked-jit" "${lrb[@]}"
    run_mode checked-jit-lrb-fullopts    "$work/fork-checked-jit" "${lrb[@]}" DOTNET_TieredCompilation=0
    for stress in 1 2 0x47 0x1000 0x2000; do
        run_mode "checked-jit-lrb-jitstress-$stress" "$work/fork-checked-jit" "${lrb[@]}" DOTNET_JitStress=$stress DOTNET_TieredCompilation=0
    done
    run_mode checked-jit-lrb-splittrees  "$work/fork-checked-jit" "${lrb[@]}" DOTNET_JitStressModeNames="STRESS_SPLIT_TREES_RANDOMLY STRESS_SPLIT_TREES_REMOVE_COMMAS" DOTNET_TieredCompilation=0
    run_mode checked-jit-window-verify   "$work/fork-checked-jit" "${win[@]}" DOTNET_TieredCompilation=0
    run_mode checked-jit-window-stress   "$work/fork-checked-jit" "${win[@]}" DOTNET_JitStress=2 DOTNET_TieredCompilation=0
fi

exit $failed

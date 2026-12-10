#!/usr/bin/env bash
# Runs the load reference barrier smoke test on:
#   1. the official runtime (baseline),
#   2. the forked runtime overlaid on the official one (same version), in several modes,
# and checks that every run passes and prints exactly the baseline output.
#
# Usage: run-smoke.sh <official dotnet root> <fork artifacts bin dir> <test dll> [checked jit dir]
#   e.g. run-smoke.sh /opt/dotnet artifacts/bin/coreclr/linux.x64.Release out/LrbSmoke.dll
# With LRB_FRAMEWORK=<dir> (the output of crossgen2/compile-framework.sh: the framework
# compiled with load reference barriers), also runs modes with that ReadyToRun code.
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
if [[ -n "${LRB_FRAMEWORK:-}" ]]; then
    make_overlay "$work/fork-r2r" "$fork_bin"
    cp "$LRB_FRAMEWORK"/*.dll "$work/fork-r2r/shared/Microsoft.NETCore.App/$runtime_version/"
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
        echo "ok    $name $(grep -h '^\[GC\] load reference barrier' "$err" || true)$(grep -h '^\[shenandoah\] cycles' "$err" | cut -d, -f1-4 || true)"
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

# The Shenandoah-style GC (libclrgcshen.so). Concurrent cycles are the default where the
# runtime negotiates the barriers (the fork); without them (the official runtime) every
# cycle completes in one pause. The stop-the-world modes below disable the concurrent cycles.
shen_name=(DOTNET_GCName=libclrgcshen.so)
shen=("${shen_name[@]}" DOTNET_GCShenConcurrent=0)
shen_official=(DOTNET_GCPath="$(realpath "$fork_bin/libclrgcshen.so")")
run_mode shen-default            "$work/fork" "${shen_name[@]}"
run_mode shen-official-default   "$official_root" "${shen_official[@]}"
run_mode shen                    "$work/fork" "${shen[@]}"
run_mode shen-verify-aggressive  "$work/fork" "${shen[@]}" DOTNET_GCShenVerify=1 DOTNET_GCShenAggressive=1
run_mode shen-small-budget       "$work/fork" "${shen[@]}" DOTNET_GCShenVerify=1 DOTNET_GCShenAggressive=1 DOTNET_GCgen0size=0x80000
run_mode shen-fullopts           "$work/fork" "${shen[@]}" DOTNET_GCShenAggressive=1 DOTNET_TieredCompilation=0
run_mode shen-hard-limit         "$work/fork" "${shen[@]}" DOTNET_GCHeapHardLimit=0x10000000
run_mode shen-pressure           "$work/fork" "${shen[@]}" DOTNET_GCShenVerify=1 DOTNET_GCHeapHardLimit=0xA000000
run_mode shen-official           "$official_root" "${shen_official[@]}"
run_mode shen-official-verify    "$official_root" "${shen_official[@]}" DOTNET_GCShenVerify=1 DOTNET_GCShenAggressive=1

# Concurrent mode: marking, evacuation and reference updating run concurrently with the
# mutator on the control thread (needs the barriers, i.e. the forked runtime). With
# GCShenVerify=1 the marking and the heap are verified at every cycle and the from-space
# copies are poisoned, so any use of a stale reference crashes (or is reported at final
# update refs) instead of silently reading old data. GCShenInducedConcurrent=1 makes
# GC.Collect wait for a concurrent cycle (the test calls it often); without it GC.Collect
# finishes the running cycle in a pause (degenerated cycle).
conc=("${shen_name[@]}" DOTNET_GCShenConcurrent=1 DOTNET_GCShenVerify=1 DOTNET_GCShenAggressive=1)
ind=("${conc[@]}" DOTNET_GCShenInducedConcurrent=1)
run_mode shen-conc               "$work/fork" "${shen_name[@]}" DOTNET_GCShenConcurrent=1
run_mode shen-conc-verify        "$work/fork" "${conc[@]}"
run_mode shen-conc-induced       "$work/fork" "${ind[@]}"
run_mode shen-conc-continuous    "$work/fork" "${ind[@]}" DOTNET_GCShenContinuous=1
run_mode shen-conc-phase-delay   "$work/fork" "${ind[@]}" DOTNET_GCShenPhaseDelayMs=2
run_mode shen-conc-stw-mark      "$work/fork" "${ind[@]}" DOTNET_GCShenStwMark=1
run_mode shen-conc-fullopts      "$work/fork" "${ind[@]}" DOTNET_GCShenContinuous=1 DOTNET_TieredCompilation=0
run_mode shen-conc-minopts       "$work/fork" "${ind[@]}" DOTNET_GCShenContinuous=1 DOTNET_JITMinOpts=1
run_mode shen-conc-osr           "$work/fork" "${ind[@]}" DOTNET_GCShenContinuous=1 DOTNET_TC_OnStackReplacement_InitialCounter=1 DOTNET_OSR_HitLimit=1
run_mode shen-conc-small         "$work/fork" "${ind[@]}" DOTNET_GCgen0size=0x80000
run_mode shen-conc-hard-limit    "$work/fork" "${ind[@]}" DOTNET_GCHeapHardLimit=0x10000000
# GC.Collect (stop-the-world by default) makes the running cycle degenerate in whatever
# phase it is; the memory-pressure test makes allocations fail during the cycles.
run_mode shen-conc-degenerate    "$work/fork" "${conc[@]}" DOTNET_GCShenContinuous=1 DOTNET_GCShenPhaseDelayMs=1
run_mode shen-conc-pressure      "$work/fork" "${ind[@]}" DOTNET_GCHeapHardLimit=0x8000000
# Stage 6. The objects allocated during marking marked concurrently in every cycle (and in
# rounds), more GC threads than the defaults, and the full GC (mark-compact): in every
# cycle, as the fallback of a heap too small for the live data (allocation failures after
# a regular cycle), and after an evacuation that runs out of memory (made to fail in every
# cycle after at most 0x400 copies).
run_mode shen-conc-new-objects   "$work/fork" "${ind[@]}" DOTNET_GCShenContinuous=1 DOTNET_GCShenConcNewObjectsMB=0
run_mode shen-conc-threads       "$work/fork" "${ind[@]}" DOTNET_GCShenContinuous=1 DOTNET_GCShenConcNewObjectsMB=0 DOTNET_GCShenConcThreads=4 DOTNET_GCShenParallelThreads=4
run_mode shen-full               "$work/fork" "${shen[@]}" DOTNET_GCShenVerify=1 DOTNET_GCShenAggressive=1 DOTNET_GCShenFull=1
run_mode shen-full-threads       "$work/fork" "${shen[@]}" DOTNET_GCShenVerify=1 DOTNET_GCShenAggressive=1 DOTNET_GCShenFull=1 DOTNET_GCShenParallelThreads=4
# The parallel full GC with a slice for each of the 4 workers, whatever the live size.
run_mode shen-full-slices        "$work/fork" "${shen[@]}" DOTNET_GCShenVerify=1 DOTNET_GCShenAggressive=1 DOTNET_GCShenFull=1 DOTNET_GCShenParallelThreads=4 DOTNET_GCShenFullSliceRegions=0
run_mode shen-pressure-full      "$work/fork" "${shen[@]}" DOTNET_GCShenVerify=1 DOTNET_GCHeapHardLimit=0x4000000
run_mode shen-conc-pressure-full "$work/fork" "${ind[@]}" DOTNET_GCHeapHardLimit=0x4000000
run_mode shen-conc-evac-oom      "$work/fork" "${ind[@]}" DOTNET_GCShenContinuous=1 DOTNET_GCShenEvacOOMStress=0x400
run_mode shen-conc-evac-oom-threads "$work/fork" "${ind[@]}" DOTNET_GCShenContinuous=1 DOTNET_GCShenEvacOOMStress=0x400 DOTNET_GCShenConcThreads=4 DOTNET_GCShenParallelThreads=4
# Stage 7. Without the inline fast path of the barrier (a helper call for every load), and
# without allocation pacing (allocations stall until the cycle ends instead).
run_mode shen-conc-no-fast-path  "$work/fork" "${ind[@]}" DOTNET_GCShenContinuous=1 DOTNET_JitLoadRefBarrierFastPath=0 DOTNET_TieredCompilation=0
run_mode shen-conc-pressure-no-pacing "$work/fork" "${ind[@]}" DOTNET_GCHeapHardLimit=0x8000000 DOTNET_GCShenPacing=0
# The official runtime has no barriers: the concurrent mode must be refused there.
run_mode shen-official-conc      "$official_root" "${shen_official[@]}" DOTNET_GCShenConcurrent=1 DOTNET_GCShenVerify=1 DOTNET_GCShenAggressive=1

if [[ -n "$checked_jit_dir" ]]; then
    run_mode checked-jit-lrb             "$work/fork-checked-jit" "${lrb[@]}"
    run_mode checked-jit-lrb-fullopts    "$work/fork-checked-jit" "${lrb[@]}" DOTNET_TieredCompilation=0
    for stress in 1 2 0x47 0x1000 0x2000; do
        run_mode "checked-jit-lrb-jitstress-$stress" "$work/fork-checked-jit" "${lrb[@]}" DOTNET_JitStress=$stress DOTNET_TieredCompilation=0
    done
    run_mode checked-jit-lrb-splittrees  "$work/fork-checked-jit" "${lrb[@]}" DOTNET_JitStressModeNames="STRESS_SPLIT_TREES_RANDOMLY STRESS_SPLIT_TREES_REMOVE_COMMAS" DOTNET_TieredCompilation=0
    run_mode checked-jit-conc-verify     "$work/fork-checked-jit" "${ind[@]}" DOTNET_GCShenContinuous=1 DOTNET_TieredCompilation=0
    run_mode checked-jit-conc-stress     "$work/fork-checked-jit" "${ind[@]}" DOTNET_GCShenContinuous=1 DOTNET_JitStress=2 DOTNET_TieredCompilation=0
    run_mode checked-jit-conc-no-fast-path "$work/fork-checked-jit" "${ind[@]}" DOTNET_GCShenContinuous=1 DOTNET_JitLoadRefBarrierFastPath=0 DOTNET_TieredCompilation=0
fi

# Stage 11. ReadyToRun code is used only when its load reference barriers match the GC
# (READYTORUN_FLAG_LOAD_REFERENCE_BARRIERS): run_r2r_mode checks the ReadyToRun log of the
# run, "used" (images accepted, none rejected for the barriers) or "rejected" (none accepted).
run_r2r_mode() {
    local name=$1 expect=$2 root=$3; shift 3
    run_mode "$name" "$root" "$@" DOTNET_ReadyToRunLogFile="$work/$name.r2r"
    local used rejected
    used=$(cat "$work/$name.r2r".* 2>/dev/null | grep -c "initialized successfully" || true)
    rejected=$(cat "$work/$name.r2r".* 2>/dev/null | grep -c "load reference barriers do not match" || true)
    if { [[ $expect == used ]] && { [[ $used == 0 ]] || [[ $rejected != 0 ]]; }; } ||
       { [[ $expect == rejected ]] && { [[ $used != 0 ]] || [[ $rejected == 0 ]]; }; }; then
        echo "FAIL  $name: ReadyToRun images $used used, $rejected rejected (expected: $expect)"
        failed=1
    else
        echo "      ReadyToRun images: $used used, $rejected rejected"
    fi
}

# The official framework has no barriers: rejected with Shenandoah.
run_r2r_mode shen-conc-official-r2r rejected "$work/fork" "${ind[@]}"
if [[ -n "${LRB_FRAMEWORK:-}" ]]; then
    # Code with barriers: rejected without them, used with them (with tiered compilation
    # until the methods are rejitted, without it for good).
    run_r2r_mode r2r-plain            rejected "$work/fork-r2r"
    run_r2r_mode r2r-lrb              used "$work/fork-r2r" "${lrb[@]}"
    run_r2r_mode r2r-lrb-tc-off       used "$work/fork-r2r" "${lrb[@]}" DOTNET_TieredCompilation=0
    # Shenandoah requires the barriers only when it runs concurrently (GCShenConcurrent=0:
    # every cycle in one pause, no barriers, the official framework is used).
    run_r2r_mode r2r-shen-stw         rejected "$work/fork-r2r" "${shen[@]}" DOTNET_GCShenVerify=1 DOTNET_GCShenAggressive=1
    run_r2r_mode r2r-shen-conc-verify-aggressive used "$work/fork-r2r" "${conc[@]}" DOTNET_TieredCompilation=0
    run_r2r_mode r2r-shen-conc        used "$work/fork-r2r" "${ind[@]}" DOTNET_GCShenContinuous=1
    run_r2r_mode r2r-shen-conc-tc-off used "$work/fork-r2r" "${ind[@]}" DOTNET_GCShenContinuous=1 DOTNET_TieredCompilation=0
    run_r2r_mode r2r-shen-conc-threads used "$work/fork-r2r" "${ind[@]}" DOTNET_GCShenContinuous=1 DOTNET_GCShenConcNewObjectsMB=0 DOTNET_GCShenConcThreads=4 DOTNET_GCShenParallelThreads=4 DOTNET_TieredCompilation=0
    run_r2r_mode r2r-shen-conc-degenerate used "$work/fork-r2r" "${conc[@]}" DOTNET_GCShenContinuous=1 DOTNET_GCShenPhaseDelayMs=1
    run_r2r_mode r2r-shen-conc-full   used "$work/fork-r2r" "${ind[@]}" DOTNET_GCShenFull=1 DOTNET_TieredCompilation=0
    run_r2r_mode r2r-shen-conc-pressure-full used "$work/fork-r2r" "${ind[@]}" DOTNET_GCHeapHardLimit=0x4000000
    run_r2r_mode r2r-shen-conc-evac-oom used "$work/fork-r2r" "${ind[@]}" DOTNET_GCShenContinuous=1 DOTNET_GCShenEvacOOMStress=0x400 DOTNET_TieredCompilation=0
fi

exit $failed

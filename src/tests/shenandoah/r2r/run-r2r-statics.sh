#!/usr/bin/env bash
# Builds StaticsTest, compiles it with crossgen2 --load-reference-barriers (StaticsLib stays IL,
# outside the version bubble: the test reaches its static through READYTORUN_FIXUP_FieldAddress)
# and runs it with Shenandoah on <dotnet root>, whose framework must be compiled with load
# reference barriers too (crossgen2/compile-framework.sh), in several modes.
#
# Usage: run-r2r-statics.sh <dotnet root> [out dir]
#   CROSSGEN2   crossgen2.dll (default: artifacts/bin/coreclr/linux.x64.Release/crossgen2/crossgen2.dll)
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../../../.." && pwd)
root=$(cd "$1" && pwd)
out=$(mkdir -p "${2:-$repo/artifacts/obj/shen-r2r-statics}" && cd "${2:-$repo/artifacts/obj/shen-r2r-statics}" && pwd)
crossgen2=${CROSSGEN2:-$repo/artifacts/bin/coreclr/linux.x64.Release/crossgen2/crossgen2.dll}
fx=$(ls -d "$root"/shared/Microsoft.NETCore.App/* | head -1)

dotnet build "$here/StaticsTest/StaticsTest.csproj" -c Release -nologo -v:q \
    "-p:RestoreConfigFile=$repo/src/tests/shenandoah/NuGet.config" \
    "-p:BaseIntermediateOutputPath=$out/obj/" "-p:OutputPath=$out/il/" > "$out/build.log" 2>&1 ||
    { tail -20 "$out/build.log"; exit 1; }

rm -rf "$out/r2r"
cp -a "$out/il" "$out/r2r"
dotnet "$crossgen2" -r "$fx/*.dll" -r "$out/il/StaticsLib.dll" --targetos linux --targetarch x64 -O \
    --load-reference-barriers --map "$out/il/StaticsTest.dll" -o "$out/r2r/StaticsTest.dll" > "$out/crossgen2.log" 2>&1 ||
    { tail -20 "$out/crossgen2.log"; exit 1; }
if ! grep -q "FieldAddress.*Statics.*S\b\|ShenR2R_Statics__S" "$out/r2r/StaticsTest.map"; then
    echo "error: no FieldAddress fixup for ShenR2R.Statics.S in $out/r2r/StaticsTest.map" >&2
    exit 1
fi

failed=0
run_mode() {
    local name=$1; shift
    local status=0 log="$out/$name.r2r"
    rm -f "$log".*
    env DOTNET_GCName=libclrgcshen.so DOTNET_GCShenStats=1 DOTNET_TieredCompilation=0 DOTNET_GCgen0size=0x400000 DOTNET_ReadyToRunLogFile="$log" "$@" \
        "$root/dotnet" "$out/r2r/StaticsTest.dll" > "$out/$name.txt" 2>&1 || status=$?
    if [[ $status -ne 100 ]]; then
        echo "FAIL  $name (exit $status): $(tail -3 "$out/$name.txt" | tr '\n' ' ')"
        failed=1
    elif ! grep -q 'initialized successfully: ".*StaticsTest.dll"' "$log".*; then
        echo "FAIL  $name: the ReadyToRun code of StaticsTest.dll was not used"
        failed=1
    else
        echo "ok    $name: $(head -1 "$out/$name.txt"); $(grep -h "^\[shenandoah\] cycles" "$out/$name.txt" | cut -d, -f1-5)"
    fi
}

run_mode r2r-statics-conc DOTNET_GCShenContinuous=1
run_mode r2r-statics-conc-delay DOTNET_GCShenContinuous=1 DOTNET_GCShenPhaseDelayMs=2
run_mode r2r-statics-conc-threads DOTNET_GCShenContinuous=1 DOTNET_GCShenConcThreads=4 DOTNET_GCShenParallelThreads=4
run_mode r2r-statics-verify DOTNET_GCShenContinuous=1 DOTNET_GCShenVerify=1 DOTNET_GCShenAggressive=1 DOTNET_GCShenInducedConcurrent=1
exit $failed

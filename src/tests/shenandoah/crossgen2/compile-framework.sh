#!/usr/bin/env bash
# Compiles the managed assemblies of a shared framework (Microsoft.NETCore.App) with crossgen2
# for a GC that relocates objects concurrently (--load-reference-barriers): the runtime uses
# ReadyToRun code with load reference barriers only, so with Shenandoah the official framework
# (ReadyToRun code without them) is JIT compiled. Each assembly is compiled on its own
# (no composite image, as the official framework on Linux); the input may be ReadyToRun already
# (crossgen2 compiles the IL again).
#
# Usage: compile-framework.sh <framework-dir> <output-dir> [crossgen2-options...]
#   framework-dir  e.g. /opt/dotnet/shared/Microsoft.NETCore.App/10.0.15
#   output-dir     receives the compiled assemblies (and <name>.log on failure); copy them over
#                  the framework of an overlay
# Environment:
#   CROSSGEN2   crossgen2.dll (default: artifacts/bin/coreclr/linux.x64.Release/crossgen2/crossgen2.dll,
#               see build-crossgen2.sh)
#   JOBS        assemblies compiled in parallel (default: nproc)
#   MIBC        profile data (.mibc) to compile with, as the official build does
#               (-m <file> --embed-pgo-data): StandardOptimizationData.mibc, see get-mibc.sh
#   BARRIERS    0: compile without load reference barriers (for comparisons with the
#               official framework; default 1)
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../../../.." && pwd)
if [[ $# -lt 2 ]]; then
    sed -n '2,22p' "$0" | sed 's/^# \{0,1\}//'
    exit 2
fi
fx=$(cd "$1" && pwd)
out=$(mkdir -p "$2" && cd "$2" && pwd)
shift 2
crossgen2=${CROSSGEN2:-$repo/artifacts/bin/coreclr/linux.x64.Release/crossgen2/crossgen2.dll}
jobs=${JOBS:-$(nproc)}
barriers=${BARRIERS:-1}
mibc=
if [[ -n "${MIBC:-}" ]]; then
    if [[ ! -f "$MIBC" ]]; then
        echo "error: $MIBC not found" >&2
        exit 1
    fi
    mibc="$(cd "$(dirname "$MIBC")" && pwd)/$(basename "$MIBC")"
fi

if [[ ! -f "$crossgen2" ]]; then
    echo "error: $crossgen2 not found (see build-crossgen2.sh)" >&2
    exit 1
fi
if [[ "$fx" == "$out" ]]; then
    echo "error: the output directory must not be the framework directory" >&2
    exit 1
fi

compile_one() {
    local dll=$1 name
    name=$(basename "$dll" .dll)
    # One thread per assembly: the assemblies are compiled in parallel.
    local options=(--targetos linux --targetarch x64 -O)
    if [[ "$barriers" != 0 ]]; then
        options+=(--load-reference-barriers)
    fi
    if [[ -n "$mibc" ]]; then
        options+=(-m "$mibc" --embed-pgo-data)
    fi
    if dotnet "$crossgen2" -r "$fx/*.dll" "${options[@]}" \
        --parallelism 1 "${@:2}" "$dll" -o "$out/$name.dll" > "$out/$name.log" 2>&1; then
        rm -f "$out/$name.log"
        echo "ok      $name"
    else
        rm -f "$out/$name.dll"
        echo "FAILED  $name (see $out/$name.log)"
    fi
}
export -f compile_one
export crossgen2 fx out barriers mibc

ls "$fx"/*.dll | xargs -P "$jobs" -I{} bash -c 'compile_one "$@"' _ {} "$@" | sort > "$out/compile.txt"

ok=$(grep -c '^ok' "$out/compile.txt" || true)
failed=$(grep -c '^FAILED' "$out/compile.txt" || true)
grep '^FAILED' "$out/compile.txt" || true
echo "compiled $ok assemblies, $failed failed: $out"
[[ "$failed" == 0 ]]

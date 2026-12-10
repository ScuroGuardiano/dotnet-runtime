#!/usr/bin/env bash
# Builds crossgen2 of this repository with a plain .NET SDK and nuget.org only (no Arcade, no
# repository build, no dnceng feeds):
# the repository Directory.Build.props/targets are replaced by build.props/build.targets of
# this directory. crossgen2 needs the native libjitinterface_x64.so and libclrjit_unix_x64_x64.so
# of the same sources (the JIT-EE interface and the JIT with load reference barriers):
#
#   cd artifacts/obj/coreclr/linux.x64.Release && make -j4 jitinterface_x64 clrjit_unix_x64_x64
#   cp jit/libclrjit_unix_x64_x64.so tools/aot/jitinterface/libjitinterface_x64.so ../../../bin/coreclr/linux.x64.Release/
#
# Usage: build-crossgen2.sh [native-dir [output-dir]]
#   native-dir  the directory with the native libraries (artifacts/bin/coreclr/linux.x64.Release)
#   output-dir  crossgen2 goes to <output-dir>/crossgen2 (default: native-dir); run it with
#               dotnet <output-dir>/crossgen2/crossgen2.dll
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../../../.." && pwd)
native=$(cd "${1:-$repo/artifacts/bin/coreclr/linux.x64.Release}" && pwd)
out=$(mkdir -p "${2:-$native}" && cd "${2:-$native}" && pwd)

for lib in libjitinterface_x64.so libclrjit_unix_x64_x64.so; do
    if [[ ! -f "$native/$lib" ]]; then
        echo "error: $native/$lib not found (see the header of $0)" >&2
        exit 1
    fi
done

dotnet build "$repo/src/coreclr/tools/aot/crossgen2/crossgen2.csproj" -c Release -nologo -v:minimal \
    "-p:DirectoryBuildPropsPath=$here/build.props" \
    "-p:DirectoryBuildTargetsPath=$here/build.targets" \
    "-p:CoreCLRArtifactsPath=$native" \
    "-p:ShenCrossgen2Out=$out" \
    "-p:ShenCrossgen2Obj=$repo/artifacts/obj/shen-crossgen2" \
    "-p:RestoreConfigFile=$repo/src/tests/shenandoah/NuGet.config"

echo "crossgen2: $out/crossgen2/crossgen2.dll"

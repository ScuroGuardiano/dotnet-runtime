#!/usr/bin/env bash
# Builds dotnet-pgo of this repository with a plain .NET SDK and nuget.org only, as
# build-crossgen2.sh builds crossgen2 (build.props/build.targets of this directory in place of
# the repository Directory.Build.props/targets). compile-framework.sh uses its "merge" command
# to make StandardOptimizationData.mibc from the optimization data, as crossgen-corelib.proj does.
#
# Usage: build-dotnet-pgo.sh [output-dir]
#   output-dir  dotnet-pgo goes to <output-dir>/dotnet-pgo
#               (default: artifacts/bin/coreclr/linux.x64.Release); run it with
#               dotnet <output-dir>/dotnet-pgo/dotnet-pgo.dll
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../../../.." && pwd)
out=$(mkdir -p "${1:-$repo/artifacts/bin/coreclr/linux.x64.Release}" && cd "${1:-$repo/artifacts/bin/coreclr/linux.x64.Release}" && pwd)

dotnet build "$repo/src/coreclr/tools/dotnet-pgo/dotnet-pgo.csproj" -c Release -nologo -v:minimal \
    "-p:DirectoryBuildPropsPath=$here/build.props" \
    "-p:DirectoryBuildTargetsPath=$here/build.targets" \
    "-p:ShenCrossgen2Out=$out" \
    "-p:ShenCrossgen2Obj=$repo/artifacts/obj/shen-crossgen2" \
    "-p:RestoreConfigFile=$repo/src/tests/shenandoah/NuGet.config" \
    "-p:PackAsTool=false" "-p:PackAsToolShimRuntimeIdentifiers=" \
    "-p:AppendTargetFrameworkToOutputPath=false"

echo "dotnet-pgo: $out/dotnet-pgo/dotnet-pgo.dll"

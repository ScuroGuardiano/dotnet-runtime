#!/usr/bin/env bash
# Makes StandardOptimizationData.mibc, the profile data the official build compiles the
# framework with (crossgen-corelib.proj, eng/codeOptimization.targets): downloads the package
# optimization.linux-x64.MIBC.Runtime of the version eng/Version.Details.props pins from the
# public dnceng feed and merges its .mibc files with dotnet-pgo (see build-dotnet-pgo.sh), as
# crossgen-corelib.proj does.
#
# Usage: get-mibc.sh <output-dir>
#   output-dir  receives StandardOptimizationData.mibc and the package (pkg/)
# Environment:
#   DOTNET_PGO  dotnet-pgo.dll (default: artifacts/bin/coreclr/linux.x64.Release/dotnet-pgo/dotnet-pgo.dll)
#   MIBC_FEED   the NuGet v3 feed with the package (default: dnceng public dotnet10-transport)
# The feed (pkgs.dev.azure.com) redirects the download to a blob storage host
# (*.vsblob.vsassets.io): a network that allows hosts by name has to allow both.
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../../../.." && pwd)
if [[ $# -lt 1 ]]; then
    sed -n '2,15p' "$0" | sed 's/^# \{0,1\}//'
    exit 2
fi
out=$(mkdir -p "$1" && cd "$1" && pwd)
dotnet_pgo=${DOTNET_PGO:-$repo/artifacts/bin/coreclr/linux.x64.Release/dotnet-pgo/dotnet-pgo.dll}
feed=${MIBC_FEED:-https://pkgs.dev.azure.com/dnceng/public/_packaging/dotnet10-transport/nuget/v3/flat2}

if [[ ! -f "$dotnet_pgo" ]]; then
    echo "error: $dotnet_pgo not found (see build-dotnet-pgo.sh)" >&2
    exit 1
fi

version=$(sed -n 's:.*<optimizationlinuxx64MIBCRuntimePackageVersion>\(.*\)</optimizationlinuxx64MIBCRuntimePackageVersion>.*:\1:p' \
    "$repo/eng/Version.Details.props")
if [[ -z "$version" ]]; then
    echo "error: no optimizationlinuxx64MIBCRuntimePackageVersion in eng/Version.Details.props" >&2
    exit 1
fi
id=optimization.linux-x64.mibc.runtime
pkg="$out/pkg"
rm -rf "$pkg"
mkdir -p "$pkg"
echo "downloading $id $version"
curl -fsSL --retry 3 -o "$pkg/$id.$version.nupkg" "$feed/$id/$version/$id.$version.nupkg"
# Only the data: the package has no code.
unzip -q "$pkg/$id.$version.nupkg" 'data/*.mibc' -d "$pkg"

inputs=()
for f in "$pkg"/data/*.mibc; do
    inputs+=("-i:$f")
done
dotnet "$dotnet_pgo" merge "-o:$out/StandardOptimizationData.mibc" "${inputs[@]}" --compressed false
echo "mibc: $out/StandardOptimizationData.mibc"

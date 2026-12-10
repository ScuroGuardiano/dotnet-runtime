#!/usr/bin/env bash
# Builds and runs tests of the dotnet/runtime test tree (src/tests) with a plain .NET SDK and
# nuget.org only (the test tree's own build needs the Arcade SDK and the dnceng feeds), on any
# runtime layout, e.g. the fork overlay with the Shenandoah GC.
#
#   run-runtime-tests.sh build <out dir> <test dir>...      e.g. build /tmp/rt GC
#   run-runtime-tests.sh run <out dir> <dotnet root> <run name> [VAR=value]...
#
# build: describes every project under src/tests/<test dir> (properties evaluated by MSBuild
#   with the conditions of linux-x64 CoreCLR), builds the ones that run (and their references)
#   into <out dir>, and evaluates the exclusions of src/tests/issues.targets. Projects whose path
#   matches the regular expression $SKIP (default: /GC/Stress/) are left out. As in the test tree,
#   XUnitWrapperGenerator generates the Main of the C# tests from their [Fact] methods and filter
#   attributes (ActiveIssue...); the IL tests without an entry point are libraries that
#   ShenILRunner (tools/ILRunner.cs) runs. The native test components (CMake) are built first, into
#   <out dir>/native. The projects are built $BATCH at a time (default 600). Needs network access
#   to nuget.org and github.com (Microsoft.DotNet.XUnitExtensions is built from its sources), and
#   cmake and clang.
# run: runs every built test (priority <= $PRIORITY, default 0) with the VAR=value settings,
#   $JOBS at a time (default 2), each with a timeout of $TIMEOUT seconds (default 600; the
#   long-running GC tests are skipped unless $LONG=1; $FILTER and $FILTER_OUT select test paths by
#   regular expression), and writes <out dir>/results/<run name>.txt:
#   "<test> PASS|FAIL|TIMEOUT|KILLED|SKIP <exit code> <seconds> [reason]". A test passes with exit
#   code 100; KILLED: SIGKILL before the timeout (the OOM killer). CORE_ROOT is the framework of
#   <dotnet root> with corerun ($CORERUN, default artifacts/bin/coreclr/linux.x64.Release/corerun).
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd "$here/../../../.." && pwd)
tests="$repo/src/tests"
dotnet_sdk=${DOTNET_SDK:-dotnet}

msbuild_props() {
    echo "-p:DirectoryBuildPropsPath=$here/Directory.Build.props" \
         "-p:DirectoryBuildTargetsPath=$here/Directory.Build.targets" \
         "-p:ShenTestOut=$out" "-p:RestoreConfigFile=$repo/src/tests/shenandoah/NuGet.config" \
         "-nologo" "-tl:false" "-nodeReuse:false"
}

describe_value() {   # <describe file> <key>: the first value
    grep -m1 "^$2=" "$1" | cut -d= -f2- || true
}

# The tools the test projects use (in <out dir>/tools), built once:
# - Microsoft.DotNet.XUnitExtensions (ActiveIssue, ConditionalFact...): only the dnceng feeds
#   have the package, so it is built from the sources of the version eng/Version.Details.xml
#   pins (in the VMR, dotnet/dotnet);
# - XUnitWrapperGenerator (src/tests/Common): generates the Main of the [Fact] tests and applies
#   their filter attributes, as in the test tree;
# - ShenILRunner (tools/ILRunner.cs): runs the IL tests that have no entry point.
build_tools() {
    local tools="$out/tools" sha
    mkdir -p "$tools"
    sha=$(grep -A3 'Dependency Name="Microsoft.DotNet.XUnitExtensions"' "$repo/eng/Version.Details.xml" | grep -o '<Sha>[0-9a-f]*' | cut -c6-)
    if [[ ! -f "$tools/xue-src/$sha" ]]; then
        rm -rf "$tools/xue-src"
        git init -q "$tools/xue-src"
        git -C "$tools/xue-src" remote add origin https://github.com/dotnet/dotnet
        git -C "$tools/xue-src" sparse-checkout set --no-cone 'src/arcade/src/Microsoft.DotNet.XUnitExtensions.Shared/*'
        git -C "$tools/xue-src" fetch -q --depth 1 --filter=blob:none origin "$sha"
        git -C "$tools/xue-src" checkout -q FETCH_HEAD
        touch "$tools/xue-src/$sha"
    fi
    local -a common=(-c Release -nologo -tl:false -nodeReuse:false -v:q -clp:ErrorsOnly
        -p:ImportDirectoryBuildProps=false -p:ImportDirectoryBuildTargets=false
        "-p:RestoreConfigFile=$repo/src/tests/shenandoah/NuGet.config")
    $dotnet_sdk build "$here/tools/XUnitExtensions.csproj" "${common[@]}" -p:XUnitVersion=2.9.3 \
        "-p:ShenXueSource=$tools/xue-src/src/arcade/src/Microsoft.DotNet.XUnitExtensions.Shared" \
        "-p:BaseIntermediateOutputPath=$tools/obj/xue/" -o "$tools/xue"
    local roslyn
    roslyn=$(grep -o '<MicrosoftCodeAnalysisVersion_LatestVS>[^<]*' "$repo/eng/Versions.props" | cut -d'>' -f2)
    $dotnet_sdk build "$tests/Common/XUnitWrapperGenerator/XUnitWrapperGenerator.csproj" "${common[@]}" \
        "-p:MicrosoftCodeAnalysisVersion_LatestVS=$roslyn" -p:LangVersion=latest \
        "-p:BaseIntermediateOutputPath=$tools/obj/gen/" -o "$tools/gen"
    $dotnet_sdk build "$here/tools/ILRunner.csproj" "${common[@]}" \
        "-p:BaseIntermediateOutputPath=$tools/obj/ilrunner/" -o "$tools/ilrunner"
}

# The native test components (the CMake projects under src/tests, e.g. the P/Invoke targets of
# JIT/jit64/hfa), as the test tree builds them (src/tests/build.sh: build_native), into
# <out>/native, a tree like src/tests; each test copies the libraries of its CMakeProjectReference
# from there (Directory.Build.targets). Needs cmake and clang, as the runtime build.
build_native() {
    if [[ ! -e "$repo/artifacts/obj/_version.c" ]]; then
        "$repo/eng/native/version/copy_version_files.sh"
    fi
    mkdir -p "$out/native"
    if ! "$repo/eng/native/gen-buildsys.sh" "$tests" "$out/native" x64 linux clang Release "" > "$out/native.log" 2>&1 ||
       ! make -C "$out/native" -j "$(nproc)" >> "$out/native.log" 2>&1; then
        echo "the native test components failed to build (see native.log)" >&2
        return 1
    fi
    echo "$(find "$out/native" -name "*.so" | wc -l) native test libraries"
}

# The IL projects none of whose sources has an .entrypoint (their tests are [Fact] methods).
il_libraries() {
    local p dir name src found
    { grep "\.ilproj$" "$out/projects.txt" || true; } | while read -r p; do
        dir=$(dirname "$p")
        name=$(basename "${p%.*}")
        found=0
        while read -r src; do
            # Most IL projects name their source $(MSBuildProjectName).il.
            src=${src//\$(MSBuildProjectName)/$name}
            if grep -q "\.entrypoint" "$dir/$src" 2>/dev/null; then found=1; fi
        done < <(grep -o 'Compile Include="[^"]*"' "$p" | cut -d'"' -f2 | tr '\\' '/')
        if [[ $found == 0 ]]; then echo "$p"; fi
    done
}

cmd_build() {
    out=$(realpath -m "$1"); shift
    # GC/Stress is the reliability framework (long runs driven by its own configuration).
    local skip=${SKIP-/GC/Stress/}
    mkdir -p "$out/describe"
    rm -f "$out/describe"/*.txt "$out/projects.txt"

    # Every project, except the merged runners (their tests are run one by one here).
    for dir in "$@"; do
        find "$tests/$dir" \( -name '*.csproj' -o -name '*.ilproj' \) | sort
    done | while read -r p; do
        if grep -q "MergedWrapperProjectReference" "$p"; then continue; fi
        if [[ -n "$skip" && "$p" =~ $skip ]]; then continue; fi
        echo "$p"
    done > "$out/projects.txt"
    echo "$(wc -l < "$out/projects.txt") projects"

    build_tools
    build_native

    # The IL projects use the MSBuild SDK Microsoft.NET.Sdk.IL (version in global.json). The SDK
    # resolver looks for it in the feeds of the repository NuGet.config (dnceng), but takes it
    # from the global packages folder when it is there: download it (and ilasm) from nuget.org.
    il_libraries > "$out/il-libraries.txt"
    if grep -q "\.ilproj$" "$out/projects.txt"; then
        local il_version
        il_version=$(grep -o "\"Microsoft.NET.Sdk.IL\": *\"[^\"]*\"" "$repo/global.json" | cut -d\" -f4)
        mkdir -p "$out/ilsdk"
        cat > "$out/ilsdk/ilsdk.csproj" <<EOF
<Project Sdk="Microsoft.NET.Sdk">
  <PropertyGroup><TargetFramework>net10.0</TargetFramework></PropertyGroup>
  <ItemGroup>
    <PackageDownload Include="Microsoft.NET.Sdk.IL" Version="[$il_version]" />
    <PackageDownload Include="runtime.linux-x64.Microsoft.NETCore.ILAsm" Version="[$il_version]" />
    <PackageDownload Include="runtime.linux-x64.Microsoft.NETCore.ILDAsm" Version="[$il_version]" />
  </ItemGroup>
</Project>
EOF
        $dotnet_sdk restore "$out/ilsdk/ilsdk.csproj" --configfile "$repo/src/tests/shenandoah/NuGet.config" -nologo -v:q
    fi
    echo "$(wc -l < "$out/il-libraries.txt") IL projects without an entry point"

    # Describe them all in one MSBuild run.
    {
        echo '<Project><ItemGroup>'
        local i=0
        while read -r p; do
            echo "<P Include=\"$p\" AdditionalProperties=\"ShenDescribeFile=$out/describe/$i.txt\" />"
            i=$((i + 1))
        done < "$out/projects.txt"
        echo '</ItemGroup><Target Name="Describe">'
        echo '<MSBuild Projects="@(P)" Targets="ShenDescribe" BuildInParallel="true" ContinueOnError="true" />'
        echo '</Target></Project>'
    } > "$out/describe.proj"
    $dotnet_sdk msbuild "$out/describe.proj" -t:Describe -m $(msbuild_props) -v:q > "$out/describe.log" 2>&1 || true

    # The projects that run (and so need a build); the run-only ones use another project's output.
    : > "$out/build-list.txt"
    for f in "$out"/describe/*.txt; do
        [[ "$(describe_value "$f" unsupported)" == "true" ]] && continue
        [[ "$(describe_value "$f" disabled)" == "true" ]] && continue
        [[ -n "$(describe_value "$f" projecttorun)" ]] && continue
        [[ "$(describe_value "$f" outputtype)" == "Exe" || "$(describe_value "$f" illibrary)" == "true" ]] || continue
        describe_value "$f" project >> "$out/build-list.txt"
    done
    echo "$(ls "$out"/describe/*.txt | wc -l) described, $(wc -l < "$out/build-list.txt") to build"

    # In batches: one MSBuild run over thousands of projects grows to several GB.
    : > "$out/build.log"
    rm -rf "$out/batches"; mkdir -p "$out/batches"
    split -l "${BATCH:-600}" "$out/build-list.txt" "$out/batches/list-"
    local batch
    for batch in "$out"/batches/list-*; do
        {
            echo '<Project Sdk="Microsoft.Build.Traversal/4.1.0"><ItemGroup>'
            while read -r p; do
                echo "<ProjectReference Include=\"$p\" />"
            done < "$batch"
            echo '</ItemGroup></Project>'
        } > "$batch.proj"
        $dotnet_sdk build "$batch.proj" -m -c Release $(msbuild_props) -v:q -clp:ErrorsOnly >> "$out/build.log" 2>&1 || true
        echo "built $(basename "$batch"): $(grep -cE "error [A-Z]+[0-9]+" "$out/build.log" || true) errors so far"
    done
    grep -E "error [A-Z]+[0-9]+" "$out/build.log" | sed -E 's/^.*\[(.*)\]$/\1/' | sort | uniq -c | sort -rn > "$out/build-errors.txt" || true
    # The compiler server of the build stays in memory (more than a GB) otherwise.
    $dotnet_sdk build-server shutdown > /dev/null 2>&1 || true
    echo "projects with build errors: $(cut -c9- "$out/build-errors.txt" | sort -u | wc -l) (see build-errors.txt, build.log)"

    # Exclusions of the test tree for linux-x64 CoreCLR.
    perl "$here/issues-excludes.pl" "$tests/issues.targets" > "$out/excludes.txt"
    echo "$(wc -l < "$out/excludes.txt") exclusions"
}

# The exclusion reason for a test (<relative dir>/<project name>), or nothing.
excluded() {
    local name=$1 pattern reason
    while IFS=$'\t' read -r pattern reason; do
        if [[ "$name" == "$pattern" || "$name" == "$pattern"/* ]]; then
            echo "excluded: ${reason:-issues.targets}"
            return
        fi
    done < "$out/excludes.txt"
}

run_one() {   # <describe file>: prints the result line
    local f=$1
    local project name target projecttorun args priority reason
    project=$(describe_value "$f" project)
    name=$(realpath --relative-to="$tests" "$(dirname "$project")")/$(basename "${project%.*}")
    # An IL project next to a C# one of the same name (Directory.Build.props: ShenOutputName).
    if [[ "$project" == *.ilproj && -f "${project%.*}.csproj" ]]; then name+="_il"; fi
    priority=$(describe_value "$f" priority); priority=${priority:-0}
    target=$(describe_value "$f" target)
    projecttorun=$(describe_value "$f" projecttorun)
    if [[ -n "$projecttorun" ]]; then
        local other
        other=$(grep -lx "project=$(realpath -m "$(dirname "$project")/$projecttorun")" "$out"/describe/*.txt | head -1)
        target=$(describe_value "$other" target)
    fi
    reason=""
    if [[ "$(describe_value "$f" unsupported)" == "true" || "$(describe_value "$f" disabled)" == "true" ]]; then
        reason="unsupported"
    elif [[ "$(describe_value "$f" outputtype)" != "Exe" && "$(describe_value "$f" illibrary)" != "true" && -z "$projecttorun" ]]; then
        return
    elif (( priority > ${PRIORITY:-0} )); then
        return
    elif [[ "$(describe_value "$f" longrunning)" == "true" && "${LONG:-0}" != "1" ]]; then
        reason="long-running"
    elif [[ -n "${FILTER:-}" && ! "$name" =~ $FILTER ]]; then
        return
    elif [[ -n "${FILTER_OUT:-}" && "$name" =~ $FILTER_OUT ]]; then
        return
    else
        reason=$(excluded "$name")
    fi
    if [[ -z "$reason" && ! -f "$target" ]]; then
        reason="not built"
    fi
    if [[ -n "$reason" ]]; then
        echo "$name SKIP - 0 $reason"
        return
    fi

    # The environment of the test: CLRTestEnvironmentVariable and the exports of its bash commands.
    local -a envs=()
    local line
    while IFS= read -r line; do envs+=("${line#env=}"); done < <(grep "^env=" "$f" || true)
    while IFS= read -r line; do
        if [[ "$line" =~ export[[:space:]]+([A-Za-z_][A-Za-z0-9_]*)=([^[:space:]]*) ]]; then
            envs+=("${BASH_REMATCH[1]}=${BASH_REMATCH[2]}")
        fi
    done < <(grep "^bash=" "$f" || true)
    args=$(describe_value "$f" args)
    local -a command=("$root/dotnet" "$target")
    if [[ "$(describe_value "$f" illibrary)" == "true" ]]; then
        command=("$root/dotnet" "$out/tools/ilrunner/ShenILRunner.dll" "$target")
    fi

    local log="$out/logs/$run_name/${name//\//_}.log" start status=0 elapsed result
    start=$(date +%s.%N)
    (cd "$(dirname "$target")" && env "${run_env[@]}" "${envs[@]}" timeout -k 10 "${TIMEOUT:-600}" "${command[@]}" $args) > "$log" 2>&1 || status=$?
    elapsed=$(printf "%.1f" "$(echo "$(date +%s.%N) - $start" | bc)")
    if [[ $status -eq 100 ]]; then result=PASS
    elif [[ $status -eq 124 ]] || [[ $status -eq 137 ]] && (( ${elapsed%.*} >= ${TIMEOUT:-600} )); then result=TIMEOUT
    elif [[ $status -eq 137 ]]; then result=KILLED   # SIGKILL before the timeout: the OOM killer
    else result=FAIL
    fi
    echo "$name $result $status $elapsed"
}

cmd_run() {
    out=$(realpath -m "$1"); root=$(realpath -m "$2"); run_name=$3; shift 3
    run_env=("$@")
    mkdir -p "$out/results" "$out/logs/$run_name"
    # CORE_ROOT, as in the test tree, for the tests that start corerun themselves
    # (JIT/Directed/tls/TestTLSWithLoadedDlls): the framework of <dotnet root> and corerun
    # ($CORERUN, default the one of the runtime build), linked into <out dir>/core_root/<run name>.
    local corerun=${CORERUN:-$repo/artifacts/bin/coreclr/linux.x64.Release/corerun}
    local fx=("$root"/shared/Microsoft.NETCore.App/*)
    if [[ -f "$corerun" && ${#fx[@]} -eq 1 && -d "${fx[0]}" ]]; then
        export CORE_ROOT="$out/core_root/$run_name"
        rm -rf "$CORE_ROOT"; mkdir -p "$CORE_ROOT"
        ln -s "$(realpath "${fx[0]}")"/* "$CORE_ROOT/"
        ln -sf "$(realpath "$corerun")" "$CORE_ROOT/corerun"
    fi
    export out root run_name tests PRIORITY LONG TIMEOUT FILTER FILTER_OUT
    export -f run_one describe_value excluded
    # bash cannot export arrays: pass the settings through a variable.
    export SHEN_RUN_ENV
    SHEN_RUN_ENV=$(printf '%s\n' "${run_env[@]}")
    ls "$out"/describe/*.txt | xargs -P "${JOBS:-2}" -I{} bash -c 'mapfile -t run_env <<< "$SHEN_RUN_ENV"; [[ -z "${run_env[0]}" ]] && run_env=(); run_one "$1"' _ {} \
        | tee "$out/results/$run_name.txt.tmp" | grep --line-buffered -E " (FAIL|TIMEOUT|KILLED) " || true
    sort "$out/results/$run_name.txt.tmp" > "$out/results/$run_name.txt"
    rm -f "$out/results/$run_name.txt.tmp"
    echo "$run_name: $(awk '{print $2}' "$out/results/$run_name.txt" | sort | uniq -c | tr '\n' ' ')"
}

case "${1:-}" in
    build) shift; cmd_build "$@" ;;
    run) shift; cmd_run "$@" ;;
    *) sed -n '2,23p' "$0"; exit 2 ;;
esac

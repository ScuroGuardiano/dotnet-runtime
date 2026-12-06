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
#   matches the regular expression $SKIP (default: /GC/Stress/) are left out.
# run: runs every built test (priority <= $PRIORITY, default 0) with the VAR=value settings,
#   $JOBS at a time (default 2), each with a timeout of $TIMEOUT seconds (default 600; the
#   long-running GC tests are skipped unless $LONG=1; $FILTER and $FILTER_OUT select test paths by
#   regular expression), and writes <out dir>/results/<run name>.txt:
#   "<test> PASS|FAIL|TIMEOUT|SKIP <exit code> <seconds> [reason]". A test passes with exit code 100.
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd "$here/../../../.." && pwd)
tests="$repo/src/tests"
dotnet_sdk=${DOTNET_SDK:-dotnet}

msbuild_props() {
    echo "-p:DirectoryBuildPropsPath=$here/Directory.Build.props" \
         "-p:DirectoryBuildTargetsPath=$here/Directory.Build.targets" \
         "-p:ShenTestOut=$out" "-p:RestoreConfigFile=$repo/src/tests/shenandoah/NuGet.config" \
         "-nologo" "-tl:false"
}

describe_value() {   # <describe file> <key>: the first value
    grep -m1 "^$2=" "$1" | cut -d= -f2- || true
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
        [[ "$(describe_value "$f" outputtype)" == "Exe" ]] || continue
        describe_value "$f" project >> "$out/build-list.txt"
    done
    echo "$(ls "$out"/describe/*.txt | wc -l) described, $(wc -l < "$out/build-list.txt") to build"

    {
        echo '<Project Sdk="Microsoft.Build.Traversal/4.1.0"><ItemGroup>'
        sed 's|.*|<ProjectReference Include="&" />|' "$out/build-list.txt"
        echo '</ItemGroup></Project>'
    } > "$out/build.proj"
    $dotnet_sdk build "$out/build.proj" -m -c Release $(msbuild_props) -v:q -clp:ErrorsOnly > "$out/build.log" 2>&1 || true
    grep -E "error [A-Z]+[0-9]+" "$out/build.log" | sed -E 's/^.*\[(.*)\]$/\1/' | sort | uniq -c | sort -rn > "$out/build-errors.txt" || true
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
    elif [[ "$(describe_value "$f" outputtype)" != "Exe" && -z "$projecttorun" ]]; then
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

    local log="$out/logs/$run_name/${name//\//_}.log" start status=0 elapsed result
    start=$(date +%s.%N)
    (cd "$(dirname "$target")" && env "${run_env[@]}" "${envs[@]}" timeout -k 10 "${TIMEOUT:-600}" "$root/dotnet" "$target" $args) > "$log" 2>&1 || status=$?
    elapsed=$(printf "%.1f" "$(echo "$(date +%s.%N) - $start" | bc)")
    if [[ $status -eq 100 ]]; then result=PASS
    elif [[ $status -eq 124 || $status -eq 137 ]]; then result=TIMEOUT
    else result=FAIL
    fi
    echo "$name $result $status $elapsed"
}

cmd_run() {
    out=$(realpath -m "$1"); root=$(realpath -m "$2"); run_name=$3; shift 3
    run_env=("$@")
    mkdir -p "$out/results" "$out/logs/$run_name"
    export out root run_name tests PRIORITY LONG TIMEOUT FILTER FILTER_OUT
    export -f run_one describe_value excluded
    # bash cannot export arrays: pass the settings through a variable.
    export SHEN_RUN_ENV
    SHEN_RUN_ENV=$(printf '%s\n' "${run_env[@]}")
    ls "$out"/describe/*.txt | xargs -P "${JOBS:-2}" -I{} bash -c 'mapfile -t run_env <<< "$SHEN_RUN_ENV"; [[ -z "${run_env[0]}" ]] && run_env=(); run_one "$1"' _ {} \
        | tee "$out/results/$run_name.txt.tmp" | grep --line-buffered -E " (FAIL|TIMEOUT) " || true
    sort "$out/results/$run_name.txt.tmp" > "$out/results/$run_name.txt"
    rm -f "$out/results/$run_name.txt.tmp"
    echo "$run_name: $(awk '{print $2}' "$out/results/$run_name.txt" | sort | uniq -c | tr '\n' ' ')"
}

case "${1:-}" in
    build) shift; cmd_build "$@" ;;
    run) shift; cmd_run "$@" ;;
    *) sed -n '2,17p' "$0"; exit 2 ;;
esac

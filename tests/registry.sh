#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
scenario=$1
base=$2
build=$3
log="$build/test-$scenario-$base.log"
trace=(--trace)
if nm -D "$build/githubsim" | rg '__asan_init' >/dev/null; then
    trace=()
fi
restart=${4:-false}
args=()
profile=$scenario
if $restart; then
    # Leave time to interrupt a claimed job while other jobs share the wave.
    profile="$build/registry-restart.conf"
    cp "$root/scenarios/$scenario.conf" "$profile"
    echo 'phase-ms="*tools/build.py*:1400,*apt-get update*:1400"' >> "$profile"
    args=(--slots 4)
fi
if [[ -n ${CORECI_TEST_DAEMON:-} ]]; then args+=(--daemon "$CORECI_TEST_DAEMON"); fi
"$root/scripts/run-coreci.sh" "${args[@]}" --simulator "$build/githubsim" --scenario "$profile" --base-port "$base" --keep "${trace[@]}" >"$log" 2>&1 &
launcher=$!
state=
simulator_pid=
succeeded=false
cleanup(){
    if [[ -n $simulator_pid ]]; then kill -CONT "$simulator_pid" 2>/dev/null || true; fi
    kill -TERM "$launcher" 2>/dev/null || true
    wait "$launcher" || true
    if [[ -d $state ]] && rg -q 'ERROR: (Address|Leak)Sanitizer|runtime error:' "$state"/{coreci,simulator}.log; then
        echo "Sanitizer diagnostic in $state" >&2; exit 1
    fi
    if $succeeded && [[ $state == /tmp/codex/artifacts/GitHubSim/run/* ]]; then
        rm -rf -- "$state"
    else
        echo "Diagnostics in $log and $state" >&2
    fi
}
trap cleanup EXIT
until [[ -n $state && -f $state/test.crt ]] && rg -q '^Dashboard ' "$log"; do
    kill -0 "$launcher" || { tail -12 "$log"; exit 1; }
    state=$(awk '/^Run directory/{print $3}' "$log")
    sleep .2
done
origin="https://localhost:$((base+1))"
http=(curl --noproxy '*' -fsS --max-time 8 --cacert "$state/test.crt")
group=$(dirname "$root")
# Derive expected identities from Git, independently of discovery and the event log.
git -C "$group/Packages" show HEAD:ci/registry.json | jq -r '.repositories[]' |
while IFS=/ read -r owner name; do
    repo="$group/$name"
    tag=$(git -C "$repo" tag --list | rg '^v[0-9]+\.[0-9]+\.[0-9]+$' | sort -V | tail -1)
    git -C "$repo" show origin/HEAD:ci/packages.json | jq -r --arg version "${tag#v}" '.package as $pkg | .targets[] | [$pkg,$version,.] | join("/")'
done | sort > "$state/expected"
if $restart; then
    simulator_pid=$(pgrep -P "$launcher" -x githubsim)
    for kind in build publication; do
        deadline=$((SECONDS+140))
        restarted=false
        until $restarted || ((SECONDS>=deadline)); do
            if "${http[@]}" "$origin/api/v1/status.json" -o "$state/status" 2>/dev/null &&
               jq -e --arg k "$kind" '.slots[]|select(.kind==$k and .stage=="running")' "$state/status" >/dev/null; then
                kill -STOP "$simulator_pid"
                if "${http[@]}" "$origin/api/v1/status.json" -o "$state/status" &&
                   jq -e --arg k "$kind" '.slots[]|select(.kind==$k and .stage=="running")' "$state/status" >/dev/null; then
                    before=$(pgrep -P "$launcher" -x core-ci)
                    kill -USR1 "$launcher"
                    until [[ $(pgrep -P "$launcher" -x core-ci || true) != "$before" ]] && curl --noproxy '*' -s --max-time 1 --cacert "$state/test.crt" "$origin/api/v1/status.json" >/dev/null; do
                        ((SECONDS<deadline)) || exit 1
                        sleep .05
                    done
                    echo "Restart during $kind: $before -> $(pgrep -P "$launcher" -x core-ci)"
                    restarted=true
                fi
                kill -CONT "$simulator_pid"
            fi
            sleep .05
        done
        $restarted || exit 1
    done
fi
complete=false
deadline=$((SECONDS+400))
until $complete || ((SECONDS>=deadline)); do
    kill -0 "$launcher"
    if "${http[@]}" "$origin/api/v1/status.json" -o "$state/status" 2>/dev/null; then
        if jq -e --arg scenario "$scenario" '
            .discovery_ready and (.items|length)>0 and
            (.reservations|.running+.queued+.publication)==0 and
            (.publications|all(.reconciled)) and
            (.items|all(if $scenario=="deterministic" then .state=="published"
                        elif .repo=="SNodeC/snode.c" then .state=="failed"
                        else .state=="enrolled" and (.condition=="blocked" or .condition=="waiting") end))' "$state/status" >/dev/null; then
            complete=true
        fi
    fi
    if ! $complete; then sleep 1; fi
done
$complete || { jq '[.items[]|{state,reason}]|group_by(.)|map([.[0],length])' "$state/status"; exit 1; }
jq -r '.items[].id' "$state/status" | sort | diff -u "$state/expected" -
until jq -es '([.[]|select(.event=="run_created")]|length) == ([.[]|select(.event=="workflow_run.completed")]|length)' "$state/events.jsonl" >/dev/null; do
    (( SECONDS < deadline )); kill -0 "$launcher"; sleep .2
done
jq -en --slurpfile event "$state/events.jsonl" --slurpfile status "$state/status" '
    ([$event[]|select(.event=="publication")|.items[]|select(.outcome=="published")|.request]|unique) as $published |
    ([$event[]|select(.event=="report" and .http==200 and .fields.outcome=="failed")|.id]|unique) as $failed |
    ([$event[]|select(.event=="outcome" and .conclusion=="success" and (.inputs|has("request_id")))|.inputs.request_id]|unique) as $built |
    ([$event[]|select(.event=="claim")|.run]|unique) as $claimed |
    ([$event[]|select(.event=="dispatch" and (.inputs|has("request_id")))|[.inputs.request_id,.inputs.target]]|sort) ==
        ([$status[0].items[]|select(.request != null)|[.request,.target]]|sort) and
    ([$event[]|select(.event=="claim")|.run]|sort)==$claimed and
    ([$event[]|select(.event=="report" and .http==200 and .fields.status=="finished")|.run]|sort)==$claimed and
    ([$event[]|select(.event=="report" and .fields.status!="finished")]|length)==0 and
    ([$event[]|select(.event=="run_created")|.id]|unique)==$claimed and
    ([$event[]|select(.event=="claim")|.id]|sort) == ([$event[]|select(.event=="claim")|.id]|unique) and
    ([$event[]|select(.event=="workflow_run.completed" and .http==200)|.run]|sort) ==
        ([$event[]|select(.event=="outcome" and (.inputs|has("publication_id")))|.run]|sort) and
    ([$event[]|select(.event=="workflow_run.completed" and .http==202 and .response=="ignored")|.run]|sort) ==
        ([$event[]|select(.event=="outcome" and (.inputs|has("request_id")))|.run]|sort) and
    $built==$published and
    ([$status[0].items[]|select(.state=="published")|.request]|unique)==$published and
    ([$status[0].items[]|select(.state=="failed")|.request]|unique)==$failed' >/dev/null
if ((${#trace[@]})); then
    for file in "$state/simulator.connect" "$state/coreci.connect"; do
        rg -q 'AF_INET' "$file"
        if rg 'AF_INET' "$file" | rg -v 'AF_INET,.*inet_addr\("127\.0\.0\.1"\)'; then
            echo "Unexpected network peer" >&2; exit 1
        fi
    done
fi
jq -c '[.items[]|.state]|group_by(.)|map([.[0],length])' "$state/status"
succeeded=true

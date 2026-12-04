#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
scenario=$1
base=$2
build=$3
log="$build/test-$scenario.log"
trace=(--trace)
if nm -D "$build/githubsim" | rg '__asan_init' >/dev/null; then
    trace=()
fi
"$root/scripts/run-coreci.sh" --simulator "$build/githubsim" --scenario "$scenario" --base-port "$base" --keep "${trace[@]}" >"$log" 2>&1 &
launcher=$!
state=
succeeded=false
cleanup(){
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
jq -en --slurpfile event "$state/events.jsonl" --slurpfile status "$state/status" '
    ([$event[]|select(.event=="publication")|.items[]|select(.outcome=="published")|.request]|unique) as $published |
    ([$event[]|select(.event=="report" and .http==200 and .fields.outcome=="failed")|.id]|unique) as $failed |
    ([$event[]|select(.event=="outcome" and .conclusion=="success" and (.inputs|has("request_id")))|.inputs.request_id]|unique) as $built |
    ([$event[]|select(.event=="claim")|.run]|unique) as $claimed |
    ([$event[]|select(.event=="claim")|.run]|sort)==$claimed and
    ([$event[]|select(.event=="report" and .http==200 and .fields.status=="finished")|.run]|sort)==$claimed and
    ([$event[]|select(.event=="report" and .fields.status!="finished")]|length)==0 and
    ([$event[]|select(.event=="run_created")|.id]|unique)==$claimed and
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

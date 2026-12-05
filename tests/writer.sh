#!/usr/bin/env bash
set -euo pipefail
scenario=$1 base=$2 binary=$3
root=$(cd "$(dirname "$0")/.." && pwd)
build=$(dirname "$binary")
log="$build/test-writer-$scenario.log"
profile=$scenario
if [[ $scenario == restore ]]; then profile=deterministic; fi
args=()
if [[ -n ${CORECI_TEST_DAEMON:-} ]]; then args+=(--daemon "$CORECI_TEST_DAEMON"); fi
"$root/scripts/run-coreci.sh" "${args[@]}" --scenario "$profile" --base-port "$base" --simulator "$binary" --keep >"$log" 2>&1 &
launcher=$!
state=
ok=false
cleanup(){
    kill -TERM "$launcher" 2>/dev/null || true
    wait "$launcher" || true
    if [[ -d $state ]] && rg -q 'ERROR: (Address|Leak)Sanitizer|runtime error:' "$state"/{coreci,simulator}.log; then
        echo "Sanitizer diagnostic in $state" >&2; exit 1
    fi
    if $ok && [[ $state == /tmp/codex/artifacts/GitHubSim/run/* ]]; then
        rm -rf -- "$state"
    else
        echo "Run $state, log $log" >&2
    fi
}
trap cleanup EXIT
until rg -q '^Dashboard ' "$log"; do kill -0 "$launcher"; sleep .2; done
state=$(awk '/^Run directory/{print $3}' "$log")
origin="https://localhost:$((base+1))"
http=(curl --noproxy '*' -fsS --cacert "$state/test.crt" --max-time 10)
sql=(mariadb --no-defaults --socket="$state/db.sock" -N -B simulation -e)
deadline=$((SECONDS+240))
case $scenario in
  restore)
    until "${http[@]}" "$origin/api/v1/status.json" 2>/dev/null | jq -e '.rollback_points | length >= 2' >/dev/null; do
        (( SECONDS < deadline )); kill -0 "$launcher"; sleep .2
    done
    "${http[@]}" -c "$state/cookies" -b "$state/cookies" -L "$origin/" >/dev/null
    status=409
    while [[ $status == 409 ]]; do
        (( SECONDS < deadline )); kill -0 "$launcher"
        point=$("${http[@]}" "$origin/api/v1/status.json" | jq -r '.rollback_points | .[-2] // empty')
        if [[ -n $point ]]; then
            status=$("${http[@]}" --no-fail -b "$state/cookies" -H "Origin: $origin" \
                --json "$(jq -nc --arg target "$point" '{target:$target}')" -o "$state/restore-response" -w '%{http_code}' "$origin/api/restore")
            if [[ $status == 409 ]]; then
                jq -e '.message=="rotation in progress" or .message=="ineligible rollback point"' "$state/restore-response" >/dev/null
            fi
        fi
        if [[ $status == 409 ]]; then sleep .2; fi
    done
    [[ $status == 200 ]]
    until rg -q '"event":"restore"' "$state/events.jsonl" && [[ $("${sql[@]}" 'SELECT status FROM restores ORDER BY id DESC LIMIT 1') == restored ]]; do
        (( SECONDS < deadline )); kill -0 "$launcher"; sleep 1
    done
    until jq -es '([.[]|select(.event=="outcome" and (.inputs|has("restore_id")))|.run]) as $restores |
        ($restores|length)==1 and any(.[]; .event=="workflow_run.completed" and .run==$restores[0] and .http==202 and .response=="ignored")' "$state/events.jsonl" >/dev/null; do
        (( SECONDS < deadline )); kill -0 "$launcher"; sleep .2
    done
    "${http[@]}" "$origin/api/v1/status.json" | jq -e '.paused' >/dev/null
    [[ $("${sql[@]}" "SELECT COUNT(*) FROM outputs o WHERE effective <> EXISTS(SELECT 1 FROM rollback_members m JOIN rollback_points p ON p.id=m.point_id WHERE p.name='$point' AND m.output_id=o.id)") == 0 ]]
    ;;
  transient|terminal)
    reason=artifact-unavailable
    if [[ $scenario == terminal ]]; then reason=artifact-invalid; fi
    request=
    until [[ -n $request ]]; do
        (( SECONDS < deadline )); kill -0 "$launcher"
        request=$(jq -rn --arg reason "$reason" 'first(inputs | select(.event=="publication") | .items[] | select(.failure==$reason) | .request) // empty' "$state/events.jsonl")
        sleep 1
    done
    expected=published
    if [[ $scenario == terminal ]]; then expected=failed; fi
    until "${http[@]}" "$origin/api/v1/status.json" | jq -e --arg req "$request" --arg s "$expected" 'any(.items[]; .request==$req and .state==$s)' >/dev/null; do
        (( SECONDS < deadline )); kill -0 "$launcher"; sleep 1
    done
    [[ $("${sql[@]}" "SELECT COUNT(*) FROM attempts a JOIN documents d ON d.id=a.document_id WHERE d.operation='$request'") == 1 ]]
    ;;
esac
ok=true

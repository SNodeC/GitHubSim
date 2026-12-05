#!/usr/bin/env bash
set -euo pipefail
binary=$1
group=$(cd "$(dirname "$0")/../.." && pwd)
pool=/tmp/codex/artifacts/GitHubSim/api
mkdir -p "$pool"
state=$(mktemp -d "$pool/XXXXXXXX")
pid=
cleanup(){
    if [[ -n $pid ]]; then kill -TERM "$pid" 2>/dev/null || true; wait "$pid" || true; fi
    if [[ -f $state/log ]] && rg -q 'ERROR: (Address|Leak)Sanitizer|runtime error:' "$state/log"; then
        echo "Sanitizer diagnostic in $state/log" >&2; exit 1
    fi
    rm -rf -- "$state"
}
trap cleanup EXIT
mkdir "$state/home"
clean=(env -i "PATH=/usr/bin:/bin" "HOME=$state/home" "TMPDIR=$state")
openssl genpkey -algorithm RSA -pkeyopt rsa_keygen_bits:2048 -out "$state/app.key" > /dev/null 2>&1
openssl rand -hex 32 >"$state/secret"
cat > "$state/config" <<CONF
[githubsim]
transport="http"
test-key="$state/app.key"
checkouts="$group"
callback-url="https://localhost:20467"
callback-secret-file="$state/secret"
event-log="$state/events"
api-min-ms=1000
api-max-ms=1000
deterministic=true
job-min-ms=140000
job-max-ms=140000
[githubsim-http.local]
host="127.0.0.1"
port=20463
[githubsim-http.socket]
reuse-address=true
CONF
command=("$binary" --config-file "$state/config" githubsim githubsim-http local socket)
for section in callback listener; do
    if [[ $section == callback ]]; then
        sed 's@https://localhost:20467@https://192.0.2.1:20467@' "$state/config" >"$state/bad"
    else
        sed 's@host="127.0.0.1"@host="0.0.0.0"@' "$state/config" >"$state/bad"
    fi
    if "${clean[@]}" timeout 3 "$binary" --config-file "$state/bad" githubsim githubsim-http local >"$state/negative" 2>&1; then
        echo 'Non-local address accepted' >&2; exit 1
    fi
    rg -q 'must use loopback' "$state/negative"
done
"${clean[@]}" "${command[@]}" >"$state/log" 2>&1 &
pid=$!
origin=http://localhost:20463
curlLocal=(curl --noproxy '*' -sS --max-time 4)
i=0
until "${curlLocal[@]}" "$origin/" >/dev/null 2>&1; do
    ((++i < 100)) || { cat "$state/log"; exit 1; }
    sleep .05
done
check_timing(){
    local path=$1 status=$2 kind=$3
    shift 3
    "${curlLocal[@]}" -o "$state/body" -w '%{http_code} %{time_starttransfer}\n' "$origin$path" "$@" |
        awk -v path="$path" -v status="$status" -v kind="$kind" '{
            print path, $1, $2 "s"
            exit !($1 == status && (kind == "github" ? $2 >= 0.95 : $2 < 0.8))
        }'
}
check_timing /oauth2/authorize 404 local
check_timing /oauth2/token 400 local -d 'grant_type=invalid'
check_timing /oauth2/introspect 200 local -d 'token=invalid'
jq -e '.active == false' "$state/body" >/dev/null
check_timing /app/installations/42/access_tokens 401 github -X POST
check_timing /repos/SNodeC/Packages/git/ref/heads/feed 401 github

b64(){ openssl base64 -A | tr '+/' '-_' | tr -d '='; }
now=$(date +%s)
header=$(printf '%s' '{"alg":"RS256","typ":"JWT"}' | b64)
claims=$(jq -cn --argjson now "$now" '{iss:"123",iat:($now - 60),exp:($now + 540)}' | b64)
sig=$(printf '%s' "$header.$claims" | openssl dgst -sha256 -sign "$state/app.key" | b64)
token=$("${curlLocal[@]}" -f -X POST -H "Authorization: Bearer $header.$claims.$sig" "$origin/app/installations/42/access_tokens" | jq -er .token)
api=("${curlLocal[@]}" -H "Authorization: Bearer $token")
# Closing a valid request during simulated GitHub latency must leave routing usable.
python3 - <<'PYCLIENT'
import socket
with socket.create_connection(('127.0.0.1', 20463)) as sock:
    sock.sendall(b'POST /app/installations/42/access_tokens HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n')
PYCLIENT

base="$origin/repos/SNodeC/Packages/actions"
workflow="$base/workflows/build.yml"
for n in 1 2 3 4 5; do
    json=$(jq -cn --arg id "arm.api-$n" '{ref:"main",return_run_details:true,inputs:{request_id:$id,target:"debian-trixie-armhf",attempt:"1",title:"Shared caption · attempt 1"}}')
    "${api[@]}" -f --json "$json" "$workflow/dispatches" | jq -e --argjson id "$n" '.workflow_run_id==$id' >/dev/null
done
url="$workflow/runs?per_page=2&event=workflow_dispatch&branch=main"
pages=0
until [[ -z $url ]]; do
    [[ $url == "$origin/"* ]]
    ((++pages <= 3))
    "${api[@]}" -f -D "$state/headers" "$url" > "$state/page"
    jq -e '.total_count==5 and (.workflow_runs|length>0 and length<=2)' "$state/page" >/dev/null
    jq -r '.workflow_runs[].id' "$state/page" >>"$state/ids"
    url=$(sed -nE 's/^[Ll]ink: <([^>]+)>; rel="next".*/\1/p' "$state/headers")
done
[[ $pages == 3 && $(paste -sd, "$state/ids") == 5,4,3,2,1 ]]
"${api[@]}" -f "$base/runs/1" | jq -e '.display_title=="Shared caption · attempt 1" and .run_attempt==1' >/dev/null
[[ $("${api[@]}" -X POST "$base/runs/1/cancel" -o /dev/null -w '%{http_code}') == 202 ]]
[[ $("${api[@]}" -X POST "$base/runs/1/cancel" -o /dev/null -w '%{http_code}') == 409 ]]
[[ $("${api[@]}" -X POST "$base/runs/1/rerun" -o /dev/null -w '%{http_code}') == 201 ]]
"${api[@]}" -f "$base/runs/1/attempts/1" | jq -e '.run_attempt==1 and .conclusion=="cancelled"' >/dev/null
"${api[@]}" -f "$base/runs/1/attempts/2" | jq -e '.run_attempt==2 and .status=="in_progress"' >/dev/null
[[ $("${api[@]}" "$base/runs/1/attempts/3" -o /dev/null -w '%{http_code}') == 404 ]]
echo 'Verified loopback checks, installation JWT, three pages, cancellation and attempt history'

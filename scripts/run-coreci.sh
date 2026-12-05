#!/usr/bin/env -S --default-signal=INT,TERM bash
set -euo pipefail
umask 077
root=$(cd "$(dirname "$0")/.." && pwd)
group=$(dirname "$root")
slots=20
base=9443
scenario=default
keep=false
trace=false
simulator=
daemon=
while (($#)); do
    case "$1" in
        --slots) slots=$2; shift 2 ;;
        --base-port) base=$2; shift 2 ;;
        --scenario) scenario=$2; shift 2 ;;
        --keep) keep=true; shift ;;
        --simulator) simulator=$2; shift 2 ;;
        --daemon) daemon=$2; shift 2 ;;
        --trace) trace=true; shift ;;
        *) echo "Unknown argument $1" >&2; exit 2 ;;
    esac
done
[[ $slots =~ ^[1-9][0-9]{0,2}$|^1000$ && $base =~ ^[1-9][0-9]{3,4}$ && $base -le 65532 ]] || exit 2
if [[ $scenario != */* ]]; then scenario="$root/scenarios/$scenario.conf"; fi
[[ -f $scenario ]] || { echo "Scenario file missing" >&2; exit 2; }
# Scenarios contain only the timing/failure options of the githubsim instance.
if rg -v '^([[:space:]]*|#.*|(deterministic|seed|api-min-ms|api-max-ms|job-min-ms|job-max-ms|phase-ms|phase-jitter|scale|publication-failure|fail-rate|fail-rules)=.*)$' "$scenario"; then
    echo "Invalid scenario option" >&2; exit 2
fi
simBuild="$group/build/codex/GitHubSim/contract-y"
ciBuild="$group/build/codex/core-ci/contract-y"
build(){
    local source=$1 build=$2 target=$3
    shift 3
    mkdir -p "$build/tmp"
    (
        flock 9
        export TMPDIR="$build/tmp"
        cmake -S "$source" -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release "$@"
        cmake --build "$build" --parallel 4 --target "$target"
    ) 9>"$build/.githubsim-build.lock"
}
if [[ -z $simulator ]]; then
    build "$root" "$simBuild" githubsim
    simulator="$simBuild/githubsim"
fi
if [[ -z $daemon ]]; then
    build "$group/core-ci" "$ciBuild" core-ci -DCORECI_WITH_SNODEC=ON
    daemon="$ciBuild/core-ci"
fi
pool=/tmp/codex/artifacts/GitHubSim/run
mkdir -p "$pool"
state=$(mktemp -d "$pool/XXXXXXXX")
echo "Run directory $state"
pids=()
cleanup(){
    trap - EXIT INT TERM
    for ((i=${#pids[@]}-1;i>=0;i--)); do
        kill -TERM "${pids[i]}" 2>/dev/null || true
        wait "${pids[i]}" 2>/dev/null || true
    done
    if ! $keep; then rm -rf -- "$state"; fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
mkdir "$state/home" "$state/tmp"
clean=(env -i "PATH=/usr/local/bin:/usr/bin:/bin:/usr/sbin" "HOME=$state/home" "TMPDIR=$state/tmp" "SSL_CERT_FILE=$state/test.crt" "LC_ALL=C")
acct=$(id -un)
"${clean[@]}" mariadb-install-db --no-defaults --datadir="$state/db" --tmpdir="$state/tmp" --auth-root-authentication-method=socket --auth-root-socket-user="$acct" --skip-test-db >"$state/db-init.log" 2>&1
"${clean[@]}" /usr/sbin/mariadbd --no-defaults --user="$acct" --datadir="$state/db" --tmpdir="$state/tmp" --skip-networking --socket="$state/db.sock" --pid-file="$state/db.pid" --innodb-buffer-pool-size=64M --innodb-log-file-size=16M >"$state/database.log" 2>&1 &
pids+=($!)
db=(mariadb --no-defaults --socket="$state/db.sock" -u "$acct")
i=0
until "${db[@]}" -e 'SELECT 1' >/dev/null 2>&1; do
    ((++i < 200)) || { cat "$state/database.log" >&2; exit 1; }
    sleep .1
done
"${db[@]}" -e "CREATE DATABASE simulation; CREATE USER 'simulator'@'localhost'; GRANT ALL ON simulation.* TO 'simulator'@'localhost'"
openssl req -x509 -newkey rsa:2048 -nodes -days 2 -subj '/CN=localhost' -addext 'subjectAltName=DNS:localhost,IP:127.0.0.1' -keyout "$state/test.key" -out "$state/test.crt" >"$state/cert.log" 2>&1
openssl pkey -in "$state/test.key" -pubout -out "$state/test.pub"
openssl rand -hex 32 >"$state/callback"
openssl rand -hex 32 >"$state/webhook"
sim="https://localhost:$base"
dashboard="https://localhost:$((base+1))"
cat >"$state/sim.conf" <<CONF
[githubsim]
profile="core-ci"
transport="tls"
checkouts="$group"
callback-url="$dashboard"
ca-cert-file="$state/test.crt"
test-key="$state/test.key"
callback-secret-file="$state/callback"
webhook-secret-file="$state/webhook"
event-log="$state/events.jsonl"
CONF
cat "$scenario" >>"$state/sim.conf"
cat >>"$state/sim.conf" <<CONF

[githubsim.local]
host="127.0.0.1"
port=$base
[githubsim.socket]
reuse-address=true
[githubsim.tls]
cert="$state/test.crt"
cert-key="$state/test.key"
CONF
cat >"$state/coreci.conf" <<CONF
[coreci]
github-app-id="123"
github-installation-id="42"
github-app-key-file="$state/test.key"
github-api-url="$sim"
github-ca-cert="$state/test.crt"
callback-base-url="$dashboard"
idp-base-url="$sim"
idp-client-id="coreci-test"
idp-public-key-path="$state/test.pub"
dashboard-users="simulator"
dashboard-assets="$group/core-ci/app/dashboard"
webhook-secret-file="$state/webhook"
callback-secret-file="$state/callback"
db-host="localhost"
db-socket="$state/db.sock"
db-user="simulator"
db-name="simulation"
github_slots="$slots"
batch-delay="1"
run-poll="2"
[coreci.local]
host="127.0.0.1"
port=$((base+1))
[coreci.tls]
cert="$state/test.crt"
cert-key="$state/test.key"
[coreci.socket]
reuse-address=true
[coreci.http.parser]
maximum-body-bytes=26214400
maximum-header-bytes=65536
maximum-header-fields=100
maximum-start-line-bytes=8192
[coreci-redirect.local]
host="127.0.0.1"
port=$((base+2))
CONF
start(){
    local name=$1; shift
    "${clean[@]}" "$@" >"$state/$name.log" 2>&1 &
    local pid=$!
    pids+=("$pid")
}
if $trace; then
    # Strace detaches into the tracer, preserving the tracee PID and signal handling.
    clean+=(strace -D -f -qq -e trace=connect -o "$state/simulator.connect")
fi
start simulator "$simulator" --config-file "$state/sim.conf" githubsim local tls socket
if $trace; then clean=(env -i "PATH=/usr/local/bin:/usr/bin:/bin:/usr/sbin" "HOME=$state/home" "TMPDIR=$state/tmp" "SSL_CERT_FILE=$state/test.crt" "LC_ALL=C" strace -D -f -qq -e trace=connect -o "$state/coreci.connect"); fi
i=0
until curl --noproxy '*' -s --cacert "$state/test.crt" "$sim/" >/dev/null; do
    ((++i < 200)) || { echo "Simulator readiness timed out" >&2; exit 1; }
    if ! kill -0 "${pids[1]}" 2>/dev/null; then cat "$state/simulator.log" >&2; exit 1; fi
    sleep .1
done
coreCommand=("$daemon" --log-component-level=coreci.scheduler=debug --config-file "$state/coreci.conf" coreci local tls socket http parser coreci-redirect local coreci)
start coreci "${coreCommand[@]}"
echo "$$" > "$state/launcher.pid"
echo "Dashboard $dashboard/   Login simulator (automatic local OAuth)"
restart=false
trap 'restart=true' USR1
while true; do
    wait -n "${pids[@]}" || true
    if ! $restart; then
        echo 'A service stopped. See the run logs.' >&2
        exit 1
    fi
    restart=false
    kill -KILL "${pids[-1]}"
    wait "${pids[-1]}" || true
    unset 'pids[-1]'
    mv "$state/coreci.log" "$state/coreci.$(date +%s%N).log"
    start coreci "${coreCommand[@]}"
done

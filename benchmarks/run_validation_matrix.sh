#!/usr/bin/env bash
set -euo pipefail

build_dir="${1:-build-resume-release}"
output_dir="${2:-validation-results/external}"
operations="${MEMKV_VALIDATION_OPERATIONS:-5000}"
port="${MEMKV_VALIDATION_PORT:-6397}"
seed="${MEMKV_VALIDATION_SEED:-1296388937}"

mkdir -p "$output_dir"
: >"$output_dir/matrix.log"
work_dir="$(mktemp -d /tmp/memkv-validation.XXXXXX)"
server_pid=""
cleanup() {
    if [[ -n "$server_pid" ]] && kill -0 "$server_pid" 2>/dev/null; then
        kill -TERM "$server_pid" 2>/dev/null || true
        wait "$server_pid" 2>/dev/null || true
    fi
    rm -rf -- "$work_dir"
}
trap cleanup EXIT

printf 'listen_port=%s\nmax_connections=1024\nsnapshot_enabled=false\n' "$port" \
    >"$work_dir/server.conf"
"$build_dir/memkv_server" --config "$work_dir/server.conf" \
    --data-dir "$work_dir/data" >"$output_dir/server.log" 2>&1 &
server_pid="$!"

ready=false
for _ in {1..100}; do
    if ! kill -0 "$server_pid" 2>/dev/null; then
        echo "server exited before becoming ready" >&2
        exit 1
    fi
    if (exec 3<>"/dev/tcp/127.0.0.1/$port") 2>/dev/null; then
        exec 3>&-
        ready=true
        break
    fi
    sleep 0.05
done
if [[ "$ready" != true ]]; then
    echo "server readiness deadline exceeded" >&2
    exit 1
fi

run_case() {
    local name="$1"
    local clients="$2"
    local get_percent="$3"
    local set_percent="$4"
    local delete_percent="$5"
    local distribution="$6"
    shift 6
    "$build_dir/memkv_benchmark" \
        --mode external --benchmark storage_mixed \
        --host 127.0.0.1 --port "$port" --server-pid "$server_pid" \
        --clients "$clients" --workers "$clients" --operations "$operations" \
        --warmup-ms 250 --cooldown-ms 0 --repetitions 1 \
        --keys 1000 --key-size 16 --value-size 128 \
        --get-percent "$get_percent" --set-percent "$set_percent" \
        --delete-percent "$delete_percent" --ttl-percent 0 \
        --distribution "$distribution" --seed "$seed" \
        --pipeline-depth 1 --connection-reuse true --timeout-ms 5000 \
        --verify true --output "$output_dir/${name}-c${clients}.json" \
        --format json --report "$output_dir/${name}-c${clients}.md" \
        --overwrite true "$@" >>"$output_dir/matrix.log" 2>&1
}

for clients in 1 10 50 100; do
    run_case read-heavy "$clients" 80 15 5 uniform
    run_case write-heavy "$clients" 20 70 10 uniform
    run_case hot-key "$clients" 80 15 5 hot-set \
        --hot-set-percent 1 --hot-set-access-percent 95
    run_case zipfian "$clients" 80 15 5 zipfian --zipfian-skew 0.99
done

kill -TERM "$server_pid"
wait "$server_pid"
server_pid=""
echo "external validation matrix complete: $output_dir"

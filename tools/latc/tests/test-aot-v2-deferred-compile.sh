#!/bin/bash
set -euo pipefail
export LATCD_SINGLE_GENERATION=0

if [ "$#" -ne 6 ]; then
    echo "usage: $0 LATCD LATC RUNNER RUNTIME_DIR GUEST WORKDIR" >&2
    exit 2
fi

latcd=$1
latc=$2
runner=$3
runtime_dir=$4
guest=$5
work=$6
server_pid=
guest_pids=

if [ "${AOT_DEFERRED_NAMESPACE_INSIDE:-}" != 1 ]; then
    exec env AOT_DEFERRED_NAMESPACE_INSIDE=1 \
      unshare -Urm /usr/bin/bash "$0" \
      "$(realpath "$latcd")" "$(realpath "$latc")" "$(realpath "$runner")" \
      "$(realpath "$runtime_dir")" "$(realpath "$guest")" \
      "$(realpath -m "$work")"
fi

mount --make-rprivate /
mount --bind "$runner" /usr/bin/latx-x86_64

rm -rf "$work"
mkdir -p "$work"
chmod 700 "$work"

cleanup()
{
    for child in ${guest_pids:-}; do
        kill -KILL -- "-$child" 2>/dev/null || true
        wait "$child" 2>/dev/null || true
    done
    if [ -n "$server_pid" ] && kill -0 "$server_pid" 2>/dev/null; then
        kill -TERM "$server_pid" 2>/dev/null || true
        wait "$server_pid" 2>/dev/null || true
    fi
}
trap cleanup EXIT HUP INT TERM

wait_stats()
{
    expression=$1
    n=0
    while :; do
        if [ -f "$stats" ] && python3 - "$stats" "$expression" 2>/dev/null <<'PY'
import json
import sys
stats = json.load(open(sys.argv[1]))
assert eval(sys.argv[2], {"__builtins__": {}}, {"s": stats})
PY
        then
            return
        fi
        n=$((n + 1))
        [ "$n" -lt 2400 ] || {
            echo "timed out waiting for deferred stats: $expression" >&2
            cat "$stats" 2>/dev/null || true
            return 1
        }
        sleep 0.05
    done
}

start_service()
{
    name=$1
    phase=$work/$name
    mkdir -m 700 -p "$phase"
    socket=$phase/latcd.sock
    cache=$phase/cache
    stats=$phase/stats.json
    "$latcd" --serve --socket "$socket" --cache-dir "$cache" \
      --latc "$latc" --runner "$runner" --runtime-dir "$runtime_dir" \
      --stats "$stats" --workers 2 --session-lease-ms 800 \
      --session-close-ms 300 >"$phase/server.stdout" \
      2>"$phase/server.stderr" &
    server_pid=$!
    for _ in $(seq 1 500); do
        [ -S "$socket" ] && return
        kill -0 "$server_pid" 2>/dev/null || break
        sleep 0.01
    done
    return 1
}

stop_service()
{
    kill -TERM "$server_pid"
    wait "$server_pid"
    server_pid=
}

run_guest()
{
    phase=$1
    mode=$2
    index=${3:-1}
    setsid env HOME="$phase/home-$index" LD_LIBRARY_PATH="$runtime_dir" \
      LATX_AOT=0 LATX_AOT_V2=1 LATX_AOT_V2_CACHE_DIR="$cache" \
      LATX_AOT_V2_LATCD_SOCKET="$socket" LATX_AOT_V2_REPORT=1 \
      LATX_AOT_V2_TRACE_SESSION=1 LATX_AOT_V2_SESSION_HEARTBEAT_MS=100 \
      "$runner" "$guest" "$mode" >"$phase/$mode-$index.stdout" \
      2>"$phase/$mode-$index.stderr" &
    guest_pid=$!
    guest_pids="$guest_pids $guest_pid"
}

start_service normal-close
run_guest "$work/normal-close" delayed-exit
wait_stats 's["sessions_active"] == 1 and s["deferred_sources"] == 1 and s["queued"] == 0 and s["active_jobs"] == 0 and s["compiled"] == 0 and s["source_snapshots"] == 1 and s["source_reuses"] <= 1'
wait "$guest_pid"
wait_stats 's["session_close_events"] == 1 and s["deferred_sources"] == 0 and s["queued"] == 1 and s["compiled"] == 1 and s["failed"] == 0 and s["active_jobs"] == 0 and s["session_heartbeats"] < 100'
guest_pids=
test "$(find "$cache" -maxdepth 1 -name '*.current' | wc -l)" -eq 1
stop_service

start_service sigkill
run_guest "$work/sigkill" hold
wait_stats 's["sessions_active"] == 1 and s["deferred_sources"] == 1 and s["queued"] == 0 and s["active_jobs"] == 0 and s["compiled"] == 0'
kill -KILL -- "-$guest_pid"
wait "$guest_pid" 2>/dev/null || true
wait_stats 's["session_leases_expired"] >= 1 and s["session_close_events"] == 1 and s["compiled"] == 1 and s["failed"] == 0 and s["active_jobs"] == 0'
guest_pids=
stop_service

start_service explicit-flush
run_guest "$work/explicit-flush" hold
wait_stats 's["sessions_active"] == 1 and s["deferred_sources"] == 1 and s["queued"] == 0 and s["active_jobs"] == 0 and s["compiled"] == 0'
"$latcd" --flush-all --socket "$socket" >"$work/explicit-flush/flush.client"
grep -q '^status=0$' "$work/explicit-flush/flush.client"
wait_stats 's["sessions_active"] == 1 and s["deferred_sources"] == 0 and s["queued"] == 1 and s["compiled"] == 1 and s["failed"] == 0 and s["active_jobs"] == 0'
kill -KILL -- "-$guest_pid"
wait "$guest_pid" 2>/dev/null || true
wait_stats 's["session_close_events"] == 1 and s["compiled"] == 1 and s["failed"] == 0'
guest_pids=
stop_service

start_service multiple-sessions
run_guest "$work/multiple-sessions" hold 1
first_guest=$guest_pid
run_guest "$work/multiple-sessions" hold 2
second_guest=$guest_pid
wait_stats 's["sessions_active"] == 2 and s["deferred_sources"] == 1 and s["queued"] == 0 and s["active_jobs"] == 0 and s["compiled"] == 0 and s["source_snapshots"] == 1 and s["source_reuses"] == 1'
kill -KILL -- "-$first_guest" "-$second_guest"
wait "$first_guest" 2>/dev/null || true
wait "$second_guest" 2>/dev/null || true
wait_stats 's["session_close_events"] == 2 and s["deferred_sources"] == 0 and s["compiled"] == 1 and s["failed"] == 0 and s["active_jobs"] == 0'
guest_pids=
stop_service

start_service daemon-restart
run_guest "$work/daemon-restart" restart
wait_stats 's["sessions_active"] == 1 and s["deferred_sources"] == 1 and s["compiled"] == 0'
stop_service
rm -f "$stats"
start_service daemon-restart
wait_stats '(s["session_attaches"] + s["session_heartbeats"]) >= 1 and s["sessions_active"] == 1'
for _ in $(seq 1 400); do
    grep -q '^SESSION_RESTART_PHASE_TWO ' \
      "$work/daemon-restart/restart-1.stdout" 2>/dev/null && break
    sleep 0.05
done
grep -q '^SESSION_RESTART_PHASE_TWO ' \
  "$work/daemon-restart/restart-1.stdout"
wait "$guest_pid"
wait_stats 's["session_close_events"] == 1 and s["deferred_sources"] == 0 and s["compiled"] == 1 and s["failed"] == 0 and s["active_jobs"] == 0'
guest_pids=
stop_service

echo "test-aot-v2-deferred-compile: PASS"

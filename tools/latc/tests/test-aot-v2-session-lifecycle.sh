#!/bin/sh
set -eu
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
guest_pid=

if [ "${LATX_SESSION_NAMESPACE_INSIDE:-}" != 1 ]; then
    exec env LATX_SESSION_NAMESPACE_INSIDE=1 \
      unshare -Urm /usr/bin/bash "$0" \
      "$(realpath "$latcd")" "$(realpath "$latc")" "$(realpath "$runner")" \
      "$(realpath "$runtime_dir")" "$(realpath "$guest")" "$(realpath -m "$work")"
fi

mount --make-rprivate /
mount --bind "$runner" /usr/bin/latx-x86_64
[ "$(sha256sum "$runner" | cut -d' ' -f1)" = \
  "$(sha256sum /usr/bin/latx-x86_64 | cut -d' ' -f1)" ]

rm -rf "$work"
mkdir -m 700 -p "$work"

cleanup()
{
    if [ -n "$guest_pid" ] && kill -0 "$guest_pid" 2>/dev/null; then
        kill -KILL -- "-$guest_pid" 2>/dev/null || true
    fi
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
        if [ -f "$stats" ] && \
           python3 - "$stats" "$expression" 2>/dev/null <<'PY'
import json
import sys
stats = json.load(open(sys.argv[1]))
assert eval(sys.argv[2], {"__builtins__": {}}, {"s": stats})
PY
        then
            return
        fi
        n=$((n + 1))
        [ "$n" -lt 300 ] || {
            echo "timed out waiting for session stats: $expression" >&2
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
      --stats "$stats" --workers 1 --session-lease-ms 800 \
      --session-close-ms 300 >"$phase/server.stdout" \
      2>"$phase/server.stderr" &
    server_pid=$!
    n=0
    while [ ! -S "$socket" ] && kill -0 "$server_pid" 2>/dev/null; do
        n=$((n + 1))
        [ "$n" -lt 500 ] || break
        sleep 0.01
    done
    [ -S "$socket" ]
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
    env HOME="$phase/home" LD_LIBRARY_PATH="$runtime_dir" LATX_AOT=0 \
      LATX_AOT_V2=1 LATX_AOT_V2_CACHE_DIR="$cache" \
      LATX_AOT_V2_LATCD_SOCKET="$socket" LATX_AOT_V2_REPORT=1 \
      LATX_AOT_V2_SESSION_HEARTBEAT_MS=100 LATX_AOT_V2_TRACE_SESSION=1 \
      LATX_AOT_V2_MAX_SUBMISSIONS=0 \
      setsid "$runner" "$guest" "$mode" >"$phase/$mode.stdout" \
      2>"$phase/$mode.stderr" &
    guest_pid=$!
}

start_service child-first
run_guest "$work/child-first" child-first
wait_stats 's["session_participants"] == 2 and s["session_close_events"] == 0'
wait_stats 's["session_participants"] == 1 and s["session_close_events"] == 0'
wait "$guest_pid"
wait_stats 's["session_close_events"] == 1 and s["sessions_active"] == 0'
guest_pid=
stop_service

start_service exec
run_guest "$work/exec" exec
wait "$guest_pid"
grep -q '^SESSION_EXEC_CHILD_READY$' "$work/exec/exec.stdout"
grep -q '^SESSION_EXEC_CHILD_EXIT$' "$work/exec/exec.stdout"
wait_stats 's["session_attaches"] >= 2 and s["session_close_events"] == 1'
guest_pid=
stop_service

start_service fork-exec
run_guest "$work/fork-exec" fork-exec
wait_stats 's["session_participants"] == 2 and s["session_attaches"] >= 2'
wait "$guest_pid"
grep -q '^SESSION_EXEC_CHILD_READY$' "$work/fork-exec/fork-exec.stdout"
grep -q '^SESSION_FORK_EXEC_PARENT_EXIT$' "$work/fork-exec/fork-exec.stdout"
wait_stats 's["session_attaches"] >= 3 and s["session_close_events"] == 1'
guest_pid=
stop_service

start_service parent-first
run_guest "$work/parent-first" parent-first
wait "$guest_pid"
wait_stats 's["session_participants"] == 1 and s["session_close_events"] == 0'
grep -q '^SESSION_ORPHAN_READY$' "$work/parent-first/parent-first.stdout"
wait_stats 's["session_close_events"] == 1 and s["sessions_active"] == 0'
grep -q '^SESSION_ORPHAN_EXIT$' "$work/parent-first/parent-first.stdout"
guest_pid=
stop_service

start_service sigkill
run_guest "$work/sigkill" hold
wait_stats 's["session_participants"] == 1 and s["session_heartbeats"] > 0'
kill -KILL -- "-$guest_pid"
wait "$guest_pid" 2>/dev/null || true
wait_stats 's["session_leases_expired"] >= 1 and s["session_close_events"] == 1'
guest_pid=
stop_service

start_service daemon-restart
run_guest "$work/daemon-restart" hold
wait_stats 's["session_participants"] == 1 and s["session_heartbeats"] > 0'
stop_service
rm -f "$stats"
start_service daemon-restart
wait_stats '(s["session_attaches"] + s["session_heartbeats"]) >= 1 and s["session_participants"] == 1'
kill -KILL -- "-$guest_pid"
wait "$guest_pid" 2>/dev/null || true
wait_stats 's["session_close_events"] == 1 and s["sessions_active"] == 0'
guest_pid=
stop_service

start_service multiple
run_guest "$work/multiple" hold
first_guest=$guest_pid
run_guest "$work/multiple" hold
second_guest=$guest_pid
wait_stats 's["sessions_active"] == 2 and s["session_participants"] == 2'
kill -KILL -- "-$first_guest" "-$second_guest"
wait "$first_guest" 2>/dev/null || true
wait "$second_guest" 2>/dev/null || true
wait_stats 's["session_close_events"] == 2 and s["sessions_active"] == 0'
guest_pid=
stop_service

echo "test-aot-v2-session-lifecycle: PASS"

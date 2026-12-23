#!/bin/sh
set -eu

if [ "$#" -ne 6 ]; then
    echo "usage: $0 LATCD LATC RUNNER RUNTIME_DIR X86_GUEST WORKDIR" >&2
    exit 2
fi

latcd=$1
latc=$2
export LATC_TEST_FILE_DIGEST="$latc"
export PYTHONPATH="$(dirname -- "$0")${PYTHONPATH:+:$PYTHONPATH}"
runner=$3
runtime_dir=$4
guest=$5
work=$6
script_dir=$(CDPATH= cd -- "$(dirname "$0")" && pwd)
export LATC_FAKE_REAL=$latc
rm -rf "$work"
mkdir -m 700 -p "$work"
translation_config=$work/translation-config
LD_LIBRARY_PATH="$runtime_dir" LATX_AOT=0 LATX_AOT_V2=1 LATX_AOT_V2_AUTOSTART=0 \
  timeout 30 "$runner" --latc-translation-config-aot-v2 \
  --latc-translation-config-out "$translation_config" "$guest" \
  >"$work/translation-config.stdout" 2>"$work/translation-config.stderr"

start_service()
{
    name=$1
    compiler=$2
    shift 2
    phase=$work/$name
    mkdir -m 700 "$phase"
    socket=$phase/latcd.sock
    cache=$phase/cache
    stats=$phase/stats.json
    "$latcd" --serve --socket "$socket" --cache-dir "$cache" \
      --latc "$compiler" --runner "$runner" --runtime-dir "$runtime_dir" \
      --stats "$stats" --workers 1 "$@" >"$phase/server.stdout" \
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
        [ "$n" -lt 1200 ] || {
            echo "timed out waiting for stats: $expression" >&2
            cat "$stats" 2>/dev/null || true
            return 1
        }
        sleep 0.05
    done
}

stop_service()
{
    kill -TERM "$server_pid"
    wait "$server_pid"
}

submit_source()
{
    submit_socket=$1
    submit_source_path=$2
    submit_output=$3
    shift 3
    submit_tbset=$(mktemp "$work/submit.XXXXXX.tbset")
    python3 "$script_dir/make-tbset.py" "$submit_source_path" "$submit_tbset"
    if "$latcd" --submit --socket "$submit_socket" --tbset "$submit_tbset" \
         --translation-config "$translation_config" \
         "$@" "$submit_source_path" >"$submit_output"; then
        rm -f "$submit_tbset"
        return 0
    else
        submit_status=$?
        rm -f "$submit_tbset"
        return "$submit_status"
    fi
}

owner_cache=$work/cache-owner
owner_phase=$work/cache-owner-primary
mkdir -m 700 "$owner_phase"
owner_socket=$owner_phase/latcd.sock
owner_stats=$owner_phase/stats.json
"$latcd" --serve --socket "$owner_socket" --cache-dir "$owner_cache" \
  --latc "$latc" --runner "$runner" --runtime-dir "$runtime_dir" \
  --stats "$owner_stats" >"$owner_phase/server.stdout" \
  2>"$owner_phase/server.stderr" &
owner_pid=$!
n=0
while [ ! -S "$owner_socket" ] && kill -0 "$owner_pid" 2>/dev/null; do
    n=$((n + 1))
    [ "$n" -lt 500 ] || break
    sleep 0.01
done
[ -S "$owner_socket" ]
test "$(stat -c %a "$owner_cache/.latcd.lock")" = 600
grep -q "^pid=$owner_pid$" "$owner_cache/.latcd.lock"

second_phase=$work/cache-owner-second
mkdir -m 700 "$second_phase"
if "$latcd" --serve --socket "$second_phase/latcd.sock" \
     --cache-dir "$owner_cache" --latc "$latc" --runner "$runner" \
     --runtime-dir "$runtime_dir" >"$second_phase/server.stdout" \
     2>"$second_phase/server.stderr"; then
    echo "second latcd acquired an owned cache" >&2
    exit 1
fi
grep -q 'cache is already owned by another latcd' \
  "$second_phase/server.stderr"
test ! -e "$second_phase/latcd.sock"
test -z "$(find "$owner_cache" -maxdepth 1 -type f \
  \( -name '*.so' -o -name '*.current' \) -print -quit)"

kill -TERM "$owner_pid"
wait "$owner_pid"
normal_phase=$work/cache-owner-normal-recovery
mkdir -m 700 "$normal_phase"
normal_socket=$normal_phase/latcd.sock
"$latcd" --serve --socket "$normal_socket" --cache-dir "$owner_cache" \
  --latc "$latc" --runner "$runner" --runtime-dir "$runtime_dir" \
  >"$normal_phase/server.stdout" 2>"$normal_phase/server.stderr" &
normal_pid=$!
n=0
while [ ! -S "$normal_socket" ] && kill -0 "$normal_pid" 2>/dev/null; do
    n=$((n + 1))
    [ "$n" -lt 500 ] || break
    sleep 0.01
done
[ -S "$normal_socket" ]
kill -KILL "$normal_pid"
wait "$normal_pid" 2>/dev/null || true

kill_phase=$work/cache-owner-kill-recovery
mkdir -m 700 "$kill_phase"
kill_socket=$kill_phase/latcd.sock
kill_stats=$kill_phase/stats.json
"$latcd" --serve --socket "$kill_socket" --cache-dir "$owner_cache" \
  --latc "$latc" --runner "$runner" --runtime-dir "$runtime_dir" \
  --stats "$kill_stats" >"$kill_phase/server.stdout" \
  2>"$kill_phase/server.stderr" &
kill_pid=$!
n=0
while [ ! -S "$kill_socket" ] && kill -0 "$kill_pid" 2>/dev/null; do
    n=$((n + 1))
    [ "$n" -lt 500 ] || break
    sleep 0.01
done
[ -S "$kill_socket" ]
submit_source "$kill_socket" "$guest" "$kill_phase/client"
stats=$kill_stats
wait_stats 's["compiled"] == 1 and s["active_jobs"] == 0 and s["cache_owner_pid"] > 0'
find "$owner_cache" -maxdepth 1 -type f \
  \( -name '*.so' -o -name '*.current' \) -print0 | sort -z | \
  xargs -0 "$latc" file-digest >"$kill_phase/cache.before"
test "$(wc -l <"$kill_phase/cache.before")" -ge 2
data_second=$work/cache-owner-second-with-data
mkdir -m 700 "$data_second"
if "$latcd" --serve --socket "$data_second/latcd.sock" \
     --cache-dir "$owner_cache" --latc "$latc" --runner "$runner" \
     --runtime-dir "$runtime_dir" >"$data_second/server.stdout" \
     2>"$data_second/server.stderr"; then
    echo "second latcd acquired an owned populated cache" >&2
    exit 1
fi
grep -q 'cache is already owned by another latcd' \
  "$data_second/server.stderr"
find "$owner_cache" -maxdepth 1 -type f \
  \( -name '*.so' -o -name '*.current' \) -print0 | sort -z | \
  xargs -0 "$latc" file-digest >"$kill_phase/cache.after"
cmp "$kill_phase/cache.before" "$kill_phase/cache.after"
kill -TERM "$kill_pid"
wait "$kill_pid"

start_service concurrent "$latc"
wait_stats 's["requests"] == 0 and s["compiled"] == 0 and s["failed"] == 0 and s["active_jobs"] == 0 and s["queue_depth"] == 0'
cp "$guest" "$work/same-bytes.elf"
client_pids=
n=1
while [ "$n" -le 20 ]; do
    if [ $((n % 2)) -eq 0 ]; then source=$work/same-bytes.elf; else source=$guest; fi
    submit_source "$socket" "$source" "$phase/client.$n" 2>&1 &
    client_pids="$client_pids $!"
    n=$((n + 1))
done
for client_pid in $client_pids; do wait "$client_pid"; done
wait_stats 's["compiled"] == 1 and s["active_jobs"] == 0'
python3 - "$stats" <<'PY'
import json
import sys
s = json.load(open(sys.argv[1]))
assert s["requests"] == 20, s
assert s["queued"] == 1, s
assert s["compiled"] == 1 and s["failed"] == 0, s
assert s["deduplicated"] + s["cache_hits"] == 19, s
PY
"$latcd" --flush-all --socket "$socket" >"$phase/flush-all.client"
grep -q '^status=0$' "$phase/flush-all.client"
python3 - "$phase/flush-all.client" <<'PY'
import sys
values = dict(line.rstrip().split("=", 1)
              for line in open(sys.argv[1]) if "=" in line)
assert int(values["accepted_sequence"]) > 0, values
assert values["accepted_sequence"] == values["published_sequence"], values
PY
stop_service

start_service flush-only "$latc" --flush-only
submit_source "$socket" "$guest" "$phase/client"
sleep 0.2
python3 - "$stats" <<'PY'
import json
import sys
s = json.load(open(sys.argv[1]))
assert s["compiled"] == 0, s
assert s["queue_depth"] == 1 and s["active_jobs"] == 1, s
PY
"$latcd" --flush-all --socket "$socket" >"$phase/flush-all.client"
grep -q '^status=0$' "$phase/flush-all.client"
wait_stats 's["compiled"] == 1 and s["active_jobs"] == 0'
stop_service

start_service workers "$script_dir/fake-latc-slow.sh" --workers 2
cp "$guest" "$work/workers-a.elf"
cp "$guest" "$work/workers-b.elf"
printf a >>"$work/workers-a.elf"
printf b >>"$work/workers-b.elf"
submit_source "$socket" "$work/workers-a.elf" "$phase/a.client" &
worker_client_a=$!
submit_source "$socket" "$work/workers-b.elf" "$phase/b.client" &
worker_client_b=$!
wait "$worker_client_a"
wait "$worker_client_b"
wait_stats 's["active_jobs"] == 2 and s["queue_depth"] == 0 and s["workers"] == 2'
"$latcd" --flush-all --socket "$socket" >"$phase/flush-all.client"
grep -q '^status=0$' "$phase/flush-all.client"
python3 - "$phase/flush-all.client" <<'PY'
import sys
values = dict(line.rstrip().split("=", 1) for line in open(sys.argv[1]) if "=" in line)
assert int(values["published_sequence"]) >= int(values["accepted_sequence"]), values
PY
wait_stats 's["compiled"] == 2 and s["active_jobs"] == 0'
stop_service

start_service same-source-workers "$script_dir/fake-latc-slow.sh" --workers 2
python3 - "$socket" "$guest" "$translation_config" "$script_dir" <<'PY'
from file_digest import file_hash
import array
import fcntl
import hashlib
import os
from pathlib import Path
import socket
import struct
import sys
import tempfile

socket_path, source_path, config_path, script_dir = sys.argv[1:]
sys.path.insert(0, script_dir)
from tb_key_set import write_key_set
config_data = Path(config_path).read_bytes()
config_fd = os.memfd_create("latcd-test-config",
                            os.MFD_CLOEXEC | os.MFD_ALLOW_SEALING)
assert os.write(config_fd, config_data) == len(config_data)
assert fcntl.fcntl(
    config_fd, fcntl.F_ADD_SEALS,
    fcntl.F_SEAL_WRITE | fcntl.F_SEAL_GROW |
    fcntl.F_SEAL_SHRINK | fcntl.F_SEAL_SEAL) == 0
source_sha = file_hash(open(source_path, "rb").read()).hex()
with open(source_path, "rb") as source:
    source.seek(24)
    entry = struct.unpack("<Q", source.read(8))[0]
    source.seek(32)
    phoff = struct.unpack("<Q", source.read(8))[0]
    source.seek(54)
    phentsize, phnum = struct.unpack("<HH", source.read(4))
    load_vaddrs = []
    for index in range(phnum):
        source.seek(phoff + index * phentsize)
        phdr = source.read(phentsize)
        if struct.unpack_from("<I", phdr)[0] == 1:  # PT_LOAD
            load_vaddrs.append(struct.unpack_from("<Q", phdr, 16)[0])
    assert load_vaddrs and entry >= min(load_vaddrs)
    entry_rva = entry - min(load_vaddrs)

for request_id, flags in ((101, 3), (102, 3)):
    if request_id == 102:
        import time
        time.sleep(0.2)
    tbset = tempfile.NamedTemporaryFile(delete=False)
    try:
        tbset.close()
        write_key_set(Path(source_path), Path(tbset.name),
                      [(entry_rva, flags)])
        source_fd = os.open(source_path, os.O_RDONLY)
        tbset_fd = os.open(tbset.name, os.O_RDONLY)
        connection = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        connection.connect(socket_path)
        request = struct.pack("=IHHIIQQ", 0x4c415444, 5, 32,
                              1, 100, request_id, request_id)
        connection.sendmsg(
            [request],
            [(socket.SOL_SOCKET, socket.SCM_RIGHTS,
              array.array("i", [source_fd, tbset_fd, config_fd]))])
        response = connection.recv(264)
        assert len(response) == 264
        assert struct.unpack_from("=i", response, 8)[0] == 0
        connection.close()
        os.close(source_fd)
        os.close(tbset_fd)
    finally:
        try:
            os.unlink(tbset.name)
        except FileNotFoundError:
            pass
os.close(config_fd)
PY
"$latcd" --flush-source --socket "$socket" "$guest" \
  >"$phase/flush-source.client"
grep -q '^status=0$' "$phase/flush-source.client"
python3 - "$phase/flush-source.client" <<'PY'
import sys
values = dict(line.rstrip().split("=", 1) for line in open(sys.argv[1]) if "=" in line)
assert int(values["accepted_sequence"]) > 0, values
assert values["accepted_sequence"] == values["published_sequence"], values
PY
wait_stats 's["compiled"] == 1 and s["active_jobs"] == 0 and s["running_sources"] == 0'
python3 - "$cache" "$guest" "$script_dir" <<'PY'
from file_digest import file_hash
import hashlib
import json
from pathlib import Path
import struct
import sys

cache = Path(sys.argv[1])
source = Path(sys.argv[2])
sys.path.insert(0, sys.argv[3])
from tb_key_set import read_key_set
source_sha = file_hash(source.read_bytes()).hex()
with source.open("rb") as elf:
    elf.seek(24)
    entry = struct.unpack("<Q", elf.read(8))[0]
    elf.seek(32)
    phoff = struct.unpack("<Q", elf.read(8))[0]
    elf.seek(54)
    phentsize, phnum = struct.unpack("<HH", elf.read(4))
    load_vaddrs = []
    for index in range(phnum):
        elf.seek(phoff + index * phentsize)
        phdr = elf.read(phentsize)
        if struct.unpack_from("<I", phdr)[0] == 1:
            load_vaddrs.append(struct.unpack_from("<Q", phdr, 16)[0])
entry_rva = entry - min(load_vaddrs)
tbset = cache / ".tbsets" / f"{source_sha}.tbset"
assert tbset.is_file(), tbset
digest, sequence, records = read_key_set(tbset)
assert digest.hex() == source_sha, digest.hex()
assert records == [(entry_rva, 3)], records
assert sequence >= 1, sequence
assert not (cache / f"{source_sha}.so").exists()
current = json.loads((cache / f"{source_sha}.current").read_text())
assert current["version"] == 8, current
assert len(current["config_sha256"]) == 64, current
int(current["config_sha256"], 16)
assert (cache / current["module"]).is_file(), current
assert (cache / current["native"]).is_file(), current
assert (cache / current["tbset"]).is_file(), current
assert len(list(cache.glob(f"{source_sha}-*.so"))) == 1
assert len(list(cache.glob(f"{source_sha}-*.native*"))) == 1
assert len(list(cache.glob(f"{source_sha}-*.tbset"))) == 1
stats = json.loads((cache.parent / "stats.json").read_text())
assert stats["requests"] == 2, stats
assert stats["queued"] == 1 and stats["deduplicated"] == 1, stats
assert stats["compiled"] == 1 and stats["failed"] == 0, stats
PY
set +e
LD_LIBRARY_PATH="$runtime_dir" LATX_AOT_V2_CACHE_DIR="$cache" \
LATX_AOT_V2_LATCD_SOCKET="$socket" LATX_AOT_V2_STRICT=1 \
LATX_AOT_V2_REPORT=1 LATC_DISABLE_PRETRANSLATE=1 LATC_STRICT_AOT=1 \
LATC_STATS_OUT="$phase/single-module.stats.json" \
  "$runner" "$guest" >"$phase/single-module.stdout" \
  2>"$phase/single-module.stderr"
strict_status=$?
set -e
test "$strict_status" -eq 0
python3 - "$phase/single-module.stats.json" <<'PY'
import json
import sys
stats = json.load(open(sys.argv[1]))
assert stats["runtime_file_tb_gen_calls"] == 0, stats
assert stats["runtime_file_tb_gen_attempts"] == 0, stats
PY
python3 - "$socket" "$guest" "$translation_config" "$script_dir" <<'PY'
import array
import fcntl
import os
from pathlib import Path
import socket
import struct
import sys
import tempfile

socket_path, source_path, config_path, script_dir = sys.argv[1:]
sys.path.insert(0, script_dir)
from tb_key_set import write_key_set
config_data = Path(config_path).read_bytes()
config_fd = os.memfd_create("latcd-test-config",
                            os.MFD_CLOEXEC | os.MFD_ALLOW_SEALING)
assert os.write(config_fd, config_data) == len(config_data)
assert fcntl.fcntl(
    config_fd, fcntl.F_ADD_SEALS,
    fcntl.F_SEAL_WRITE | fcntl.F_SEAL_GROW |
    fcntl.F_SEAL_SHRINK | fcntl.F_SEAL_SEAL) == 0
with open(source_path, "rb") as source:
    source.seek(24)
    entry = struct.unpack("<Q", source.read(8))[0]
    source.seek(32)
    phoff = struct.unpack("<Q", source.read(8))[0]
    source.seek(54)
    phentsize, phnum = struct.unpack("<HH", source.read(4))
    bases = []
    for index in range(phnum):
        source.seek(phoff + index * phentsize)
        phdr = source.read(phentsize)
        if struct.unpack_from("<I", phdr)[0] == 1:
            bases.append(struct.unpack_from("<Q", phdr, 16)[0])
entry_rva = entry - min(bases)
with tempfile.NamedTemporaryFile() as tbset:
    write_key_set(Path(source_path), Path(tbset.name), [(entry_rva + 5, 3)])
    source_fd = os.open(source_path, os.O_RDONLY)
    tbset_fd = os.open(tbset.name, os.O_RDONLY)
    connection = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    connection.connect(socket_path)
    request = struct.pack("=IHHIIQQ", 0x4c415444, 5, 32, 1, 100, 103, 103)
    connection.sendmsg([request], [(socket.SOL_SOCKET, socket.SCM_RIGHTS,
                                    array.array("i", [source_fd, tbset_fd, config_fd]))])
    response = connection.recv(264)
    assert len(response) == 264
    assert struct.unpack_from("=i", response, 8)[0] == 0
    connection.close()
    os.close(source_fd)
    os.close(tbset_fd)
    os.close(config_fd)
PY
"$latcd" --flush-source --socket "$socket" "$guest" \
  >"$phase/compact-flush.client"
grep -q '^status=0$' "$phase/compact-flush.client"
wait_stats 's["compiled"] == 2 and s["active_jobs"] == 0'
python3 - "$cache" "$guest" "$script_dir" <<'PY'
from file_digest import file_hash
import hashlib
import json
from pathlib import Path
import struct
import sys

cache, source = Path(sys.argv[1]), Path(sys.argv[2])
sys.path.insert(0, sys.argv[3])
from tb_key_set import read_key_set
source_sha = file_hash(source.read_bytes()).hex()
with source.open("rb") as elf:
    elf.seek(24)
    entry = struct.unpack("<Q", elf.read(8))[0]
    elf.seek(32)
    phoff = struct.unpack("<Q", elf.read(8))[0]
    elf.seek(54)
    phentsize, phnum = struct.unpack("<HH", elf.read(4))
    bases = []
    for index in range(phnum):
        elf.seek(phoff + index * phentsize)
        phdr = elf.read(phentsize)
        if struct.unpack_from("<I", phdr)[0] == 1:
            bases.append(struct.unpack_from("<Q", phdr, 16)[0])
entry_rva = entry - min(bases)
current = json.loads((cache / f"{source_sha}.current").read_text())
_, sequence, records = read_key_set(cache / current["tbset"])
assert sequence >= 2, sequence
assert records == [(entry_rva, 3), (entry_rva + 5, 3)], records
assert current["version"] == 8, current
assert len(current["config_sha256"]) == 64, current
int(current["config_sha256"], 16)
assert (cache / current["native"]).is_file(), current
assert len(list(cache.glob(f"{source_sha}-*.so"))) == 1
assert len(list(cache.glob(f"{source_sha}-*.native*"))) == 1
assert len(list(cache.glob(f"{source_sha}-*.tbset"))) == 1
PY
set +e
LD_LIBRARY_PATH="$runtime_dir" LATX_AOT_V2_CACHE_DIR="$cache" \
LATX_AOT_V2_LATCD_SOCKET="$socket" LATX_AOT_V2_STRICT=1 \
LATX_AOT_V2_REPORT=1 LATC_DISABLE_PRETRANSLATE=1 LATC_STRICT_AOT=1 \
LATC_STATS_OUT="$phase/incremented.stats.json" \
  "$runner" "$guest" >"$phase/incremented.stdout" \
  2>"$phase/incremented.stderr"
strict_status=$?
set -e
test "$strict_status" -eq 0
python3 - "$phase/incremented.stats.json" <<'PY'
import json
import sys
stats = json.load(open(sys.argv[1]))
assert stats["runtime_file_tb_gen_calls"] == 0, stats
assert stats["runtime_file_tb_gen_attempts"] == 0, stats
PY
stop_service

native_aware_counter=$work/native-aware-compiler.count
native_aware_trace=$work/native-aware-compiler.trace
native_aware_compiler=$work/native-aware-latc
printf '%s\n' '#!/bin/sh' 'set -eu' \
  "if [ \"\${1:-}\" = build-id ]; then exec $latc \"\$@\"; fi" \
  "if [ -n \"\${LATC_NATIVE_BASE:-}\" ]; then echo native-base >>$native_aware_trace; else echo full >>$native_aware_trace; fi" \
  "echo compile >>$native_aware_counter" \
  "exec $latc \"\$@\"" >"$native_aware_compiler"
chmod 755 "$native_aware_compiler"
start_service native-aware "$native_aware_compiler" --flush-only
submit_source "$socket" "$guest" "$phase/initial.client"
"$latcd" --flush-source --socket "$socket" "$guest" \
  >"$phase/initial-flush.client"
grep -q '^status=0$' "$phase/initial-flush.client"
test "$(wc -l <"$native_aware_counter")" -eq 1
test "$(sed -n '1p' "$native_aware_trace")" = full
native_source_sha=$("$latc" file-digest "$guest" | cut -d ' ' -f 1)
initial_module=$(python3 - "$cache/$native_source_sha.current" <<'PY'
import json
import sys
print(json.load(open(sys.argv[1]))["module"])
PY
)
"$latc" emit-module-tbset "$cache/$initial_module" \
  -o "$phase/initial-actual.tbset"
python3 - "$cache" "$guest" "$phase/initial-generation.json" \
  "$phase/initial-actual.tbset" "$script_dir" <<'PY'
from file_digest import file_hash
import json
from pathlib import Path
import sys

cache, source, output, actual_path = map(Path, sys.argv[1:5])
sys.path.insert(0, sys.argv[5])
from tb_key_set import read_key_set
sha = file_hash(source.read_bytes()).hex()
manifest = json.loads((cache / f"{sha}.current").read_text())
output.write_text(json.dumps(
    {name: manifest[name] for name in ("module", "native")}, sort_keys=True))
_, _, observed = read_key_set(cache / manifest["tbset"])
_, _, actual = read_key_set(actual_path)
assert actual and set(actual) == set(observed), (actual, observed)
PY
python3 - "$cache" "$guest" "$phase/delta.tbset" "$script_dir" <<'PY'
from file_digest import file_hash
import json
from pathlib import Path
import sys

cache, source, output = map(Path, sys.argv[1:4])
sys.path.insert(0, sys.argv[4])
from tb_key_set import read_key_set, write_key_set
sha = file_hash(source.read_bytes()).hex()
manifest = json.loads((cache / f"{sha}.current").read_text())
_, _, observed = read_key_set(cache / manifest["tbset"])
assert len(observed) == 1, observed
write_key_set(source, output,
              [(observed[0][0] + 5, observed[0][1])])
PY
"$latcd" --submit --socket "$socket" --tbset "$phase/delta.tbset" \
  --translation-config "$translation_config" "$guest" >"$phase/delta.client"
"$latcd" --flush-source --socket "$socket" "$guest" \
  >"$phase/delta-flush.client"
grep -q '^status=0$' "$phase/delta-flush.client"
test "$(wc -l <"$native_aware_counter")" -eq 2
test "$(wc -l <"$native_aware_trace")" -eq 2
test "$(sed -n '1p' "$native_aware_trace")" = full
test "$(sed -n '2p' "$native_aware_trace")" = native-base
new_module=$(python3 - "$cache/$native_source_sha.current" <<'PY'
import json
import sys
print(json.load(open(sys.argv[1]))["module"])
PY
)
"$latc" emit-module-tbset "$cache/$new_module" \
  -o "$phase/final-actual.tbset"
python3 - "$cache" "$guest" "$phase/initial-generation.json" \
  "$phase/delta.tbset" "$phase/initial-actual.tbset" \
  "$phase/final-actual.tbset" "$script_dir" <<'PY'
from file_digest import file_hash
import json
from pathlib import Path
import sys

cache, source = Path(sys.argv[1]), Path(sys.argv[2])
initial_path, delta_path, old_path, new_path = map(Path, sys.argv[3:7])
sys.path.insert(0, sys.argv[7])
from tb_key_set import read_key_set
sha = file_hash(source.read_bytes()).hex()
manifest = json.loads((cache / f"{sha}.current").read_text())
current = {name: manifest[name] for name in ("module", "native")}
assert current != json.loads(initial_path.read_text()), current
_, _, old = read_key_set(old_path)
_, _, delta = read_key_set(delta_path)
_, _, new = read_key_set(new_path)
assert set(old) | set(delta) <= set(new), (old, delta, new)
_, _, observed = read_key_set(cache / manifest["tbset"])
assert set(observed) == set(old) | set(delta), (observed, old, delta)
PY
stop_service

retained_marker=$work/retained-coverage.marker
retained_compiler=$work/retained-coverage-latc
retained_trace=$work/retained-coverage.trace
printf '%s\n' '#!/bin/sh' 'set -eu' \
  "if [ \"\${1:-}\" = build-id ]; then exec $latc \"\$@\"; fi" \
  "if [ -e $retained_marker ]; then" \
  "  if [ -n \"\${LATC_NATIVE_BASE:-}\" ]; then" \
  "    printf 'incremental-failure\\n' >>$retained_trace" \
  '    exit 1' \
  '  fi' \
  "  printf 'full-rebuild\\n' >>$retained_trace" \
  'fi' \
  "exec $latc \"\$@\"" >"$retained_compiler"
chmod 755 "$retained_compiler"
start_service retained-coverage "$retained_compiler" --flush-only
submit_source "$socket" "$guest" "$phase/initial.client"
"$latcd" --flush-source --socket "$socket" "$guest" \
  >"$phase/initial-flush.client"
retained_sha=$("$latc" file-digest "$guest" | cut -d ' ' -f 1)
retained_old_module=$(python3 - "$cache/$retained_sha.current" <<'PY'
import json
import sys
print(json.load(open(sys.argv[1]))["module"])
PY
)
"$latc" emit-module-tbset "$cache/$retained_old_module" \
  -o "$phase/old-actual.tbset"
python3 - "$cache" "$guest" "$phase" "$script_dir" <<'PY'
from file_digest import file_hash
import hashlib
import json
from pathlib import Path
import sys

cache, source, phase = map(Path, sys.argv[1:4])
sys.path.insert(0, sys.argv[4])
from tb_key_set import read_key_set, write_key_set
sha = file_hash(source.read_bytes()).hex()
manifest = json.loads((cache / f"{sha}.current").read_text())
_, _, observed = read_key_set(cache / manifest["tbset"])
_, _, actual = read_key_set(phase / "old-actual.tbset")
assert observed and set(actual) == set(observed), (actual, observed)
delta = (observed[0][0] + 5, 3)
assert delta not in actual, (delta, actual)
write_key_set(source, phase / "delta.tbset", [delta])
PY
touch "$retained_marker"
"$latcd" --submit --socket "$socket" --tbset "$phase/delta.tbset" \
  --translation-config "$translation_config" "$guest" >"$phase/delta.client"
"$latcd" --flush-source --socket "$socket" "$guest" \
  >"$phase/rebuilt-flush.client"
grep -q '^status=0$' "$phase/rebuilt-flush.client"
test "$(sed -n '1p' "$retained_trace")" = incremental-failure
test "$(sed -n '2p' "$retained_trace")" = full-rebuild
test "$(wc -l <"$retained_trace")" -eq 2
retained_new_module=$(python3 - "$cache/$retained_sha.current" <<'PY'
import json
import sys
print(json.load(open(sys.argv[1]))["module"])
PY
)
"$latc" emit-module-tbset "$cache/$retained_new_module" \
  -o "$phase/new-actual.tbset"
python3 - "$phase" "$script_dir" <<'PY'
from pathlib import Path
import sys

phase = Path(sys.argv[1])
sys.path.insert(0, sys.argv[2])
from tb_key_set import read_key_set
_, _, old = read_key_set(phase / "old-actual.tbset")
_, _, delta = read_key_set(phase / "delta.tbset")
_, _, new = read_key_set(phase / "new-actual.tbset")
assert set(old) | set(delta) <= set(new), (old, delta, new)
PY
stop_service

atomic_marker=$work/atomic-before-manifest.fail
export LATCD_TEST_FAIL_BEFORE_MANIFEST=$atomic_marker
start_service atomic "$latc" --flush-only --negative-ms 10
submit_source "$socket" "$guest" "$phase/initial.client"
"$latcd" --flush-source --socket "$socket" "$guest" \
  >"$phase/initial-flush.client"
grep -q '^status=0$' "$phase/initial-flush.client"
python3 - "$cache" "$guest" "$phase/published.json" <<'PY'
from file_digest import file_hash
import hashlib
import json
from pathlib import Path
import sys

cache, source, output = map(Path, sys.argv[1:])
source_sha = file_hash(source.read_bytes()).hex()
manifest_path = cache / f"{source_sha}.current"
manifest = json.loads(manifest_path.read_text())
paths = [manifest_path] + [cache / manifest[name]
                           for name in ("module", "native", "tbset")]
state = {path.name: file_hash(path.read_bytes()).hex()
         for path in paths}
output.write_text(json.dumps(state, sort_keys=True))
PY
python3 - "$cache" "$guest" "$phase/delta.tbset" "$script_dir" <<'PY'
from file_digest import file_hash
import hashlib
import json
from pathlib import Path
import sys

cache, source, output = map(Path, sys.argv[1:4])
sys.path.insert(0, sys.argv[4])
from tb_key_set import read_key_set, write_key_set
source_sha = file_hash(source.read_bytes()).hex()
manifest = json.loads((cache / f"{source_sha}.current").read_text())
_, _, records = read_key_set(cache / manifest["tbset"])
assert records
write_key_set(source, output, [(records[0][0] + 5, 3)])
PY
"$latcd" --submit --socket "$socket" --tbset "$phase/delta.tbset" \
  --translation-config "$translation_config" "$guest" >"$phase/delta.client"
touch "$atomic_marker"
set +e
"$latcd" --flush-source --socket "$socket" "$guest" \
  >"$phase/failed-flush.client"
atomic_status=$?
set -e
test "$atomic_status" -ne 0
python3 - "$cache" "$guest" "$phase/published.json" <<'PY'
from file_digest import file_hash
import hashlib
import json
from pathlib import Path
import sys

cache, source, snapshot = map(Path, sys.argv[1:])
source_sha = file_hash(source.read_bytes()).hex()
manifest_path = cache / f"{source_sha}.current"
manifest = json.loads(manifest_path.read_text())
paths = [manifest_path] + [cache / manifest[name]
                           for name in ("module", "native", "tbset")]
expected = json.loads(snapshot.read_text())
actual = {path.name: file_hash(path.read_bytes()).hex()
          for path in paths}
assert actual == expected, (actual, expected)
assert len(list(cache.glob(f"{source_sha}-*.so"))) == 1
assert len(list(cache.glob(f"{source_sha}-*.native*"))) == 1
assert len(list(cache.glob(f"{source_sha}-*.tbset"))) == 1
PY
sleep 0.05
"$latcd" --submit --socket "$socket" --tbset "$phase/delta.tbset" \
  --translation-config "$translation_config" "$guest" >"$phase/retry.client"
"$latcd" --flush-source --socket "$socket" "$guest" \
  >"$phase/retry-flush.client"
grep -q '^status=0$' "$phase/retry-flush.client"
python3 - "$cache" "$guest" "$script_dir" <<'PY'
from file_digest import file_hash
import hashlib
import json
from pathlib import Path
import sys

cache, source = map(Path, sys.argv[1:3])
sys.path.insert(0, sys.argv[3])
from tb_key_set import read_key_set
source_sha = file_hash(source.read_bytes()).hex()
manifest = json.loads((cache / f"{source_sha}.current").read_text())
_, _, records = read_key_set(cache / manifest["tbset"])
assert {flags for _, flags in records} == {3}, records
assert len(list(cache.glob(f"{source_sha}-*.so"))) == 1
assert len(list(cache.glob(f"{source_sha}-*.native*"))) == 1
assert len(list(cache.glob(f"{source_sha}-*.tbset"))) == 1
PY
stop_service
unset LATCD_TEST_FAIL_BEFORE_MANIFEST

start_service negative "$script_dir/fake-latc-fail.sh" --negative-ms 500
python3 - "$socket" <<'PY'
import socket
import struct
import sys
import time

connection = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
connection.connect(sys.argv[1])
time.sleep(1.2)
response = connection.recv(264)
assert len(response) == 264
assert struct.unpack_from("=i", response, 8)[0] == 1
connection.close()
PY
submit_source "$socket" "$guest" "$phase/first.client"
wait_stats 's["failed"] == 1 and s["active_jobs"] == 0'
if submit_source "$socket" "$guest" "$phase/second.client" 2>&1; then
    echo "negative cache accepted immediate retry" >&2
    exit 1
fi
grep -q '^status=7$' "$phase/second.client"
wait_stats 's["negative_hits"] == 1'
stop_service

start_service cpu-limit "$script_dir/fake-latc-cpu.sh" --cpu-seconds 1
submit_source "$socket" "$guest" "$phase/client"
wait_stats 's["failed"] == 1 and s["active_jobs"] == 0'
grep -q 'compiler terminated by signal' "$phase/server.stderr" || true
stop_service

cpu_hard=$(ulimit -Ht)
if [ "$cpu_hard" = "unlimited" ]; then
    cpu_expected=1200
else
    cpu_expected=$cpu_hard
    [ "$cpu_expected" -lt 1200 ] || cpu_expected=1200
fi
start_service cpu-default "$script_dir/fake-latc-cpu-report.sh"
submit_source "$socket" "$guest" "$phase/client"
wait_stats 's["failed"] == 1 and s["active_jobs"] == 0'
grep -q "^FAKE_CPU_SOFT=$cpu_expected$" "$phase/server.stderr"
stop_service

if [ "$cpu_hard" = "unlimited" ] || [ "$cpu_hard" -ge 60 ]; then
    (
        ulimit -t 60
        start_service cpu-clamped "$script_dir/fake-latc-cpu-report.sh"
        submit_source "$socket" "$guest" "$phase/client"
        wait_stats 's["failed"] == 1 and s["active_jobs"] == 0'
        grep -q '^FAKE_CPU_SOFT=60$' "$phase/server.stderr"
        grep -q 'CPU limit 1200 exceeds inherited hard limit 60' \
            "$phase/server.stderr"
        stop_service
    )
fi

cp "$guest" "$work/a.elf"
cp "$guest" "$work/b.elf"
cp "$guest" "$work/c.elf"
cp "$guest" "$work/d.elf"
printf a >>"$work/a.elf"
printf b >>"$work/b.elf"
printf c >>"$work/c.elf"
printf d >>"$work/d.elf"
start_service priority "$script_dir/fake-latc-slow.sh" --max-jobs 2
submit_source "$socket" "$work/a.elf" "$phase/a.client" --priority 0
wait_stats 's["active_jobs"] == 1 and s["queue_depth"] == 0'
submit_source "$socket" "$work/b.elf" "$phase/b.client" --priority 1
submit_source "$socket" "$work/c.elf" "$phase/c.client" --priority 200
wait_stats 's["queue_depth"] == 2'
if submit_source "$socket" "$work/d.elf" "$phase/d.client" --priority 1 \
     2>&1; then
    echo "full compiler queue accepted another request" >&2
    exit 1
fi
grep -q '^status=6$' "$phase/d.client"
wait_stats 's["compiled"] == 3 and s["active_jobs"] == 0'
b_sha=$("$latc" file-digest "$work/b.elf" | cut -d ' ' -f 1)
c_sha=$("$latc" file-digest "$work/c.elf" | cut -d ' ' -f 1)
python3 - "$cache" "$b_sha" "$c_sha" <<'PY'
import json
import os
from pathlib import Path
import sys
cache = Path(sys.argv[1])
b = json.loads((cache / f"{sys.argv[2]}.current").read_text())["module"]
c = json.loads((cache / f"{sys.argv[3]}.current").read_text())["module"]
assert os.stat(cache / c).st_mtime_ns < os.stat(cache / b).st_mtime_ns
PY
wait_stats 's["queue_full"] == 1 and s["compiled"] == 3'
stop_service

source_size=$(wc -c <"$work/b.elf")
start_service shutdown "$script_dir/fake-latc-cpu.sh" --cpu-seconds 60 \
  --max-jobs 10 --max-queue-bytes "$source_size"
submit_source "$socket" "$work/a.elf" "$phase/a.client"
wait_stats 's["active_jobs"] == 1 and s["queue_depth"] == 0'
submit_source "$socket" "$work/b.elf" "$phase/b.client"
wait_stats 's["queue_depth"] == 1 and s["queue_bytes"] > 0'
if submit_source "$socket" "$work/c.elf" "$phase/c.client" 2>&1; then
    echo "byte-limited compiler queue accepted another request" >&2
    exit 1
fi
grep -q '^status=6$' "$phase/c.client"
start=$(date +%s)
stop_service
elapsed=$(($(date +%s) - start))
[ "$elapsed" -lt 5 ]
grep -q '"queue_full":1' "$stats"
test -z "$(find "$cache/.tmp" -mindepth 1 -maxdepth 1 -print -quit)"

compile_failure_compiler=$work/compile-failure-latc
printf '%s\n' '#!/bin/sh' 'set -eu' \
  "if [ \"\${1:-}\" = build-id ]; then exec $latc \"\$@\"; fi" \
  'if [ -n "${LATC_NATIVE_BASE:-}" ]; then exit 1; fi' \
  "exec $latc \"\$@\"" >"$compile_failure_compiler"
chmod 755 "$compile_failure_compiler"
start_service compile-failure "$compile_failure_compiler"
submit_source "$socket" "$guest" "$phase/initial.client"
"$latcd" --flush-source --socket "$socket" "$guest" \
  >"$phase/initial-flush.client"
grep -q '^status=0$' "$phase/initial-flush.client"
python3 - "$cache" "$guest" "$phase/published.json" <<'PY'
from file_digest import file_hash
import hashlib
import json
from pathlib import Path
import sys

cache, source, output = map(Path, sys.argv[1:])
source_sha = file_hash(source.read_bytes()).hex()
manifest_path = cache / f"{source_sha}.current"
manifest = json.loads(manifest_path.read_text())
paths = [manifest_path] + [cache / manifest[name]
                           for name in ("module", "native", "tbset")]
output.write_text(json.dumps(
    {path.name: file_hash(path.read_bytes()).hex()
     for path in paths}, sort_keys=True))
PY
python3 - "$cache" "$guest" "$phase/delta.tbset" "$script_dir" <<'PY'
from file_digest import file_hash
import hashlib
import json
import sys
from pathlib import Path

cache, source, output = map(Path, sys.argv[1:4])
sys.path.insert(0, sys.argv[4])
from tb_key_set import read_key_set, write_key_set
source_sha = file_hash(source.read_bytes()).hex()
manifest = json.loads((cache / f"{source_sha}.current").read_text())
_, _, records = read_key_set(cache / manifest["tbset"])
candidate = records[0][0] + 5
assert candidate not in {rva for rva, _ in records}, records
write_key_set(source, output, [(candidate, 3)])
PY
"$latcd" --submit --socket "$socket" --tbset "$phase/delta.tbset" \
  --translation-config "$translation_config" "$guest" >"$phase/delta.client"
"$latcd" --flush-source --socket "$socket" "$guest" \
  >"$phase/fallback-flush.client"
grep -q '^status=0$' "$phase/fallback-flush.client"
grep -q 'incremental compile failed, retrying full compile' \
  "$phase/server.stderr"
wait_stats 's["compiled"] == 2 and s["failed"] == 0 and s["active_jobs"] == 0'
python3 - "$cache" "$guest" "$phase/published.json" <<'PY'
from file_digest import file_hash
import hashlib
import json
from pathlib import Path
import sys

cache, source, snapshot = map(Path, sys.argv[1:])
source_sha = file_hash(source.read_bytes()).hex()
manifest_path = cache / f"{source_sha}.current"
manifest = json.loads(manifest_path.read_text())
paths = [manifest_path] + [cache / manifest[name]
                           for name in ("module", "native", "tbset")]
expected = json.loads(snapshot.read_text())
actual = {path.name: file_hash(path.read_bytes()).hex()
          for path in paths}
assert actual != expected, (actual, expected)
print(cache / manifest["module"])
PY
module=$(python3 - "$cache" "$guest" <<'PY'
from file_digest import file_hash
import hashlib
import json
from pathlib import Path
import sys

cache, source = map(Path, sys.argv[1:])
source_sha = file_hash(source.read_bytes()).hex()
manifest = json.loads((cache / f"{source_sha}.current").read_text())
print(cache / manifest["module"])
PY
)
"$latc" inspect-module --json "$module" >"$phase/module.json"
stop_service

start_service capacity "$latc" --max-cache-bytes 4194304
submit_source "$socket" "$guest" "$phase/a.client"
"$latcd" --flush-source --socket "$socket" "$guest" \
  >"$phase/a-flush.client"
grep -q '^status=0$' "$phase/a-flush.client"
python3 - "$cache" "$guest" "$phase/published.json" <<'PY'
from file_digest import file_hash
import hashlib
import json
from pathlib import Path
import sys

cache, source, output = map(Path, sys.argv[1:])
source_sha = file_hash(source.read_bytes()).hex()
manifest_path = cache / f"{source_sha}.current"
manifest = json.loads(manifest_path.read_text())
paths = [manifest_path] + [cache / manifest[name]
                           for name in ("module", "native", "tbset")]
output.write_text(json.dumps(
    {path.name: file_hash(path.read_bytes()).hex()
     for path in paths}, sort_keys=True))
PY
orphan=$cache/0000000000000000000000000000000000000000000000000000000000000000-1111111111111111111111111111111111111111111111111111111111111111.native
truncate -s 4188160 "$orphan"
cp "$guest" "$work/capacity-b.elf"
printf z >>"$work/capacity-b.elf"
submit_source "$socket" "$work/capacity-b.elf" "$phase/b.client"
set +e
"$latcd" --flush-source --socket "$socket" "$work/capacity-b.elf" \
  >"$phase/b-flush.client"
capacity_status=$?
set -e
test "$capacity_status" -ne 0
wait_stats 's["failed"] == 1 and s["active_jobs"] == 0'
python3 - "$cache" "$guest" "$phase/published.json" <<'PY'
from file_digest import file_hash
import hashlib
import json
from pathlib import Path
import sys

cache, source, snapshot = map(Path, sys.argv[1:])
source_sha = file_hash(source.read_bytes()).hex()
manifest_path = cache / f"{source_sha}.current"
manifest = json.loads(manifest_path.read_text())
paths = [manifest_path] + [cache / manifest[name]
                           for name in ("module", "native", "tbset")]
expected = json.loads(snapshot.read_text())
actual = {path.name: file_hash(path.read_bytes()).hex()
          for path in paths}
assert actual == expected, (actual, expected)
PY
stop_service
echo "test-latcd-service: PASS"

#!/bin/sh
set -eu

if [ "$#" -ne 4 ]; then
    echo "usage: $0 INSTALL_PREFIX X86_ROOTFS X86_GUEST WORKDIR" >&2
    exit 2
fi

prefix=$1
rootfs=$2
guest=$3
work=$4
latc=$prefix/bin/latc
latcd=$prefix/bin/latcd
runner=$prefix/bin/latx-x86_64
runtime_dir=$prefix/lib
runtime=$runtime_dir/liblat-aot-runtime.so.2

for path in "$latc" "$latcd" "$runner" "$runtime"; do
    test -f "$path"
done

identity=$($latc build-id)
test "${#identity}" -eq 64
test "$(LD_LIBRARY_PATH="$runtime_dir" "$runner" --latc-build-id)" = \
     "$identity"
test "$($latcd --build-id)" = "$identity"

rm -rf "$work"
mkdir -m 700 -p "$work"
daemon_pid=
cleanup()
{
    if [ -n "$daemon_pid" ] && kill -0 "$daemon_pid" 2>/dev/null; then
        kill -TERM "$daemon_pid" 2>/dev/null || true
        wait "$daemon_pid" 2>/dev/null || true
    fi
}
trap cleanup EXIT HUP INT TERM

LD_LIBRARY_PATH="$runtime_dir" LATX_AOT=0 LATX_AOT_V2=0 \
LATC_DISABLE_PRETRANSLATE=1 timeout 120 "$runner" -L "$rootfs" "$guest" \
  >"$work/jit.stdout" 2>"$work/jit.stderr"

phase=$work/cold
mkdir -m 700 "$phase"
socket=$phase/latcd.sock
cache=$phase/cache
stats=$phase/stats.json
"$latcd" --serve --socket "$socket" --cache-dir "$cache" \
  --latc "$latc" --runner "$runner" --runtime-dir "$runtime_dir" \
  --stats "$stats" >"$phase/daemon.stdout" 2>"$phase/daemon.stderr" &
daemon_pid=$!
n=0
while [ ! -S "$socket" ] && kill -0 "$daemon_pid" 2>/dev/null; do
    n=$((n + 1))
    test "$n" -lt 500
    sleep 0.01
done
test -S "$socket"

LD_LIBRARY_PATH="$runtime_dir" LATX_AOT=0 \
LATX_AOT_V2_CACHE_DIR="$cache" LATX_AOT_V2_LATCD_SOCKET="$socket" \
LATX_AOT_V2_REPORT=1 LATC_DISABLE_PRETRANSLATE=1 \
  timeout 120 "$runner" -L "$rootfs" "$guest" \
  >"$phase/guest.stdout" 2>"$phase/guest.stderr"
cmp "$work/jit.stdout" "$phase/guest.stdout"
n=0
until python3 - "$stats" 2>/dev/null <<'PY'
import json
import sys
stats = json.load(open(sys.argv[1]))
assert stats["compiled"] > 0
assert stats["failed"] == 0
assert stats["active_jobs"] == 0
PY
do
    n=$((n + 1))
    test "$n" -lt 2400
    sleep 0.05
done
"$latcd" --flush-all --socket "$socket" >"$phase/flush.client"
grep -q '^status=0$' "$phase/flush.client"

source_sha=$("$latc" file-digest "$guest" | cut -d' ' -f 1)
python3 - "$cache/$source_sha.current" <<'PY'
import json
import sys
from pathlib import Path
manifest_path = Path(sys.argv[1])
manifest = json.loads(manifest_path.read_text())
assert manifest["version"] == 8, manifest
assert manifest["native_storage"] == "raw", manifest
assert manifest["native"].endswith(".native"), manifest
assert manifest["native_size"] > 0, manifest
assert manifest["native_file_size"] == manifest["native_size"], manifest
cache = manifest_path.parent
assert (cache / manifest["native"]).stat().st_size == manifest["native_size"], manifest
assert len(manifest["native_sha256"]) == 64, manifest
assert manifest["native_file_sha256"] == manifest["native_sha256"], manifest
print(manifest["module"])
PY

published_native=$(python3 - "$cache/$source_sha.current" <<'PY'
import json
import sys
print(json.load(open(sys.argv[1]))["native"])
PY
)
kill -TERM "$daemon_pid"
wait "$daemon_pid"
daemon_pid=
test -z "$(find "$cache/.tmp" -mindepth 1 -maxdepth 1 -print -quit)"
test -f "$cache/$published_native"

LD_LIBRARY_PATH="$runtime_dir" LATX_AOT=0 \
LATX_AOT_V2_CACHE_DIR="$cache" LATX_AOT_V2_LATCD_SOCKET="$work/missing.sock" \
LATX_AOT_V2_REPORT=1 LATC_DISABLE_PRETRANSLATE=1 \
  timeout 120 "$runner" -L "$rootfs" "$guest" \
  >"$phase/warm.stdout" 2>"$phase/warm.stderr"
cmp "$work/jit.stdout" "$phase/warm.stdout"
grep -q 'module=registered' "$phase/warm.stderr"
if grep -q 'TB set submitted' "$phase/warm.stderr" || \
   grep -q 'compiler_submission_failures=1' "$phase/warm.stderr"; then
    echo "warm native-cache execution submitted compilation" >&2
    exit 1
fi

echo "test-aot-v2-native-install: PASS identity=$identity"

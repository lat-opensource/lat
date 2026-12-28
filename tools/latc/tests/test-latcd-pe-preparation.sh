#!/bin/sh
set -eu
umask 077

if [ "$#" -ne 4 ]; then
    echo "usage: $0 INSTALL_PREFIX X86_PE_LAUNCHER PE_FILE NEW_WORKDIR" >&2
    exit 2
fi

prefix=$1 launcher=$2 source=$3 work=$4
latc=$prefix/bin/latc
latcd=$prefix/bin/latcd
runner=$prefix/bin/latx-x86_64
cache=$work/cache
socket=$work/cold.sock
pe=$work/source.exe
mkdir -m 700 "$work" "$cache" "$work/tmp"
cp "$source" "$pe"
chmod 0600 "$pe"
source_size=$(stat -c %s "$source")
if [ "$source_size" -lt 83886080 ]; then
    truncate -s 83886080 "$pe"
fi
export TMPDIR="$work/tmp" LATC_SCRIPT_DIR="$prefix/libexec/latc/scripts"
export LD_LIBRARY_PATH="$prefix/lib" LATX_AOT=0 LATX_AOT_V2=1
export LATX_AOT_V2_AUTOSTART=0 LATX_AOT_V2_REPORT=1 LATX_AOT_V2_CACHE_DIR="$cache"
unset LATX_AOT_V2_TRUSTED_CACHE_IDENTITIES LATCD_TRUSTED_CACHE_IDENTITIES
unset LATX_AOT_V2_SINGLE_GEN_READ_ONLY LATX_AOT_V2_DISABLE_EXEC
unset LAT_LD_PREFIX QEMU_LD_PREFIX
export LATX_AOT_V2_LATCD_SOCKET="$socket"
digest=$("$latc" file-digest "$pe")
digest=${digest%% *}

"$latcd" --serve --flush-only --workers 1 --socket "$socket" --cache-dir "$cache" \
    --latc "$latc" --runner "$runner" --runtime-dir "$prefix/lib" \
    --stats "$work/stats.json" >"$work/daemon.log" 2>&1 &
daemon=$!
trap 'kill "$daemon" 2>/dev/null || :; wait "$daemon" || :' EXIT
i=0
while [ ! -S "$socket" ]; do
    kill -0 "$daemon"
    i=$((i + 1))
    test "$i" -lt 200
    sleep .05
done
timeout -k 2 30 "$runner" "$launcher" "$pe" >"$work/cold.stdout" 2>"$work/cold.log"
grep -qx 'PE fixture returned 42 and 42' "$work/cold.stdout"
test ! -e "$cache/.identities"
cp "$work/stats.json" "$work/before-flush.json"
jq -e '.cold_path_marks > 0 and .requests == 0 and .queued == 0 and
       .compiled == 0 and .source_snapshots == 0' "$work/before-flush.json"
timeout -k 2 90 "$latcd" --flush-all --socket "$socket" >"$work/flush.log"
kill "$daemon"
wait "$daemon"
trap - EXIT
test -s "$cache/$digest.current"
set -- "$cache"/.identities/hint-*.blake3_256
test "$#" -eq 1
hint=$1
test "$(cat "$hint")" = "$digest"
test ! -e "$(dirname "$hint")/${hint##*/hint-}"
export LATX_AOT_V2_SINGLE_GEN_READ_ONLY=1

inventory() {
    find "$cache" -type f -printf '%p %i %s %T@ %C@\n' | LC_ALL=C sort
}

warm() {
    label=$1
    inventory >"$work/$label.before"
    timeout -k 2 30 "$runner" "$launcher" "$pe" >"$work/$label.stdout" 2>"$work/$label.log"
    inventory >"$work/$label.after"
    cmp "$work/$label.before" "$work/$label.after"
    cmp "$work/cold.stdout" "$work/$label.stdout"
    grep -Eq "source=$digest .*module=registered aot_lookups=[1-9]" "$work/$label.log"
    grep -Eq 'PE identity stats pid=[0-9]+ hashes=[1-9]' "$work/$label.log"
    if grep -Eq 'compiler_submissions=[1-9]|trusted PE source identity hits pid=[0-9]+ count=[1-9]' "$work/$label.log"; then
        return 1
    fi
}

warm hinted
grep -q 'PE module prepared early' "$work/hinted.log"
printf '%064d\n' 0 >"$hint"
warm wrong-hint
if grep -q 'PE module prepared early' "$work/wrong-hint.log"; then exit 1; fi
rm -- "$hint"
warm absent-hint
if grep -q 'PE module prepared early' "$work/absent-hint.log"; then exit 1; fi
echo 'test-latcd-pe-preparation: PASS cold publication, exact digest, wrong and absent hints'

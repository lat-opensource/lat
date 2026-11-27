#!/bin/sh
set -eu
umask 077

if [ "$#" -ne 6 ]; then
    echo "usage: $0 INSTALL_PREFIX X86_ROOTFS X86_PE_LAUNCHER PE_FILE PUBLISHED_CACHE NEW_WORKDIR" >&2
    exit 2
fi

prefix=$1 rootfs=$2 launcher=$3 source=$4 published=$5 work=$6
cache=$work/cache
pe=$work/source.exe
latcd=$prefix/bin/latcd
runner=$prefix/bin/latx-x86_64
digest=$(sha256sum "$source")
digest=${digest%% *}
current=$digest.current
module=$(sed -n 's/^module=//p' "$published/$current")
test -n "$module"
mkdir -m 700 "$work" "$cache"
cp -p "$published/$current" "$published/$module" "$cache/"
cp "$source" "$pe"
chmod 0444 "$pe"

warm()
(
    label=$1
    unset LATX_AOT_V2_TRUSTED_CACHE_IDENTITIES
    if [ "$#" -eq 2 ]; then
        export LATX_AOT_V2_TRUSTED_CACHE_IDENTITIES="$2"
    fi
    LD_LIBRARY_PATH="$prefix/lib" LATX_AOT=0 LATX_AOT_V2=1 LATX_AOT_V2_AUTOSTART=0 \
      LATX_AOT_V2_REPORT=1 LATX_AOT_V2_SINGLE_GEN_READ_ONLY=1 \
      LATX_AOT_V2_CACHE_DIR="$cache" LATX_AOT_V2_LATCD_SOCKET="$work/absent.sock" \
      timeout -k 2 20 "$runner" -L "$rootfs" "$launcher" "$pe" \
      >"$work/$label.stdout" 2>"$work/$label.log"
    grep -Eq "source=$digest .*module=registered aot_lookups=[1-9]" "$work/$label.log"
    cmp "$work/default.stdout" "$work/$label.stdout"
)

warm default
grep -Eq 'trusted PE source identity hits pid=[0-9]+ count=0$' "$work/default.log"
grep -Eq 'PE identity stats pid=[0-9]+ hashes=[1-9]' "$work/default.log"
chmod 0644 "$pe"
if "$latcd" --register-pe-source --cache-dir "$cache" "$pe" >"$work/writable.log" 2>&1; then
    echo 'registered a writable PE file' >&2
    exit 1
fi
chmod 0444 "$pe"
"$latcd" --register-pe-source --cache-dir "$cache" "$pe"
set -- "$cache"/.identities/*.sha256
test "$#" -eq 1
record=$1
test -f "$record"
test "$(cat "$record")" = "$digest"

warm disabled-with-record 0
if grep -q 'trusted PE source identity hits' "$work/disabled-with-record.log"; then exit 1; fi
warm trusted-default-hit
grep -Eq 'trusted PE source identity hits pid=[0-9]+ count=[1-9]' "$work/trusted-default-hit.log"
warm trusted-hit 1
grep -Eq 'trusted PE source identity hits pid=[0-9]+ count=[1-9]' "$work/trusted-hit.log"

printf '%064d\n' 0 >"$record"
warm unknown-current 1
grep -Eq 'trusted PE source identity hits pid=[0-9]+ count=0$' "$work/unknown-current.log"
grep -Eq 'PE identity stats pid=[0-9]+ hashes=[1-9]' "$work/unknown-current.log"
printf '%s\n' "$digest" >"$record"

cp -p "$pe" "$work/replacement.exe"
mv -f "$work/replacement.exe" "$pe"
warm new-inode 1
grep -Eq 'trusted PE source identity hits pid=[0-9]+ count=0$' "$work/new-inode.log"
grep -Eq 'PE identity stats pid=[0-9]+ hashes=[1-9]' "$work/new-inode.log"

echo 'test-latcd-trusted-pe: PASS default, registration, matching identity, and full-hash fallback'

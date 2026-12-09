#!/bin/sh
set -eu

if [ "$#" -ne 4 ]; then
    echo "usage: $0 INSTALL_PREFIX WINE_ELF PE_IMAGE WORK" >&2
    exit 2
fi
prefix=$(realpath "$1")
wine=$(realpath "$2")
guest=$(realpath "$3")
mkdir -m 700 "$4"
cd "$4"

latc=$prefix/bin/latc
runner=$prefix/bin/latx-x86_64
export LD_LIBRARY_PATH="$prefix/lib" LATX_AOT=0 LATX_AOT_V2=1 LATX_AOT_V2_AUTOSTART=0
"$runner" -latc-translation-config-single -latc-translation-config-out "$PWD/effective" "$wine"
"$latc" emit-static-tbset "$guest" -o "$PWD/requests" --translation-config "$PWD/effective"
export LATC_SINGLE_GEN_CONFIG_VERIFY="$PWD/effective"
export LATC_SINGLE_GEN_PUBLISH_REQUESTS="$PWD/requests"
export LATC_SINGLE_GEN_STATIC_REQUESTS=1 LATC_TBSET_SELECTION=exact-static
export LATC_TRUSTED_SOURCE_BLAKE3_256=$("$latc" file-digest "$guest" | cut -d ' ' -f 1)
export LATC_TBPLAN_BATCH_SIZE=256 LATC_COMPILE_TIMING=1
unset LATC_SINGLE_GEN_DIRECT_PACK LATC_REUSE_STAGE1_BUNDLE LATC_EXPERIMENT_SEALED_STAGE1 LATC_STAGE1_CFG_MODE
"$prefix/libexec/latc/scripts/compile-aot-v2-module.sh" "$latc" "$runner" \
    "$guest" "$prefix/lib" "$PWD/module.so" "$PWD/requests" >module.json 2>compile.log || {
    sed -n '1,120p' compile.log >&2
    exit 1
}
grep -Eq 'latc: direct pack shards=([2-9]|[1-9][0-9]+)$' compile.log
grep -q 'shard_merge_ms=0$' compile.log
readelf --dyn-syms --wide module.so | grep -q lat_aot_pe_config_v2
"$latc" validate-module-tbset module.so requests

python3 - <<'PY'
import struct
from pathlib import Path

fmt = struct.Struct('<8sII32sQQ')
original = Path('requests').read_bytes()
header = list(fmt.unpack_from(original))
flags = struct.unpack_from('<I', original, fmt.size + 8)[0]
header[4] += 1
Path('out-of-range').write_bytes(fmt.pack(*header) + struct.pack('<QII', 0, flags, 0)
                                + original[fmt.size:])
PY
if "$latc" validate-module-tbset module.so out-of-range 2>validate-reject.log; then
    echo 'accepted a module missing a requested key' >&2
    exit 1
fi
grep -q 'TB set is not fully covered' validate-reject.log
if "$prefix/libexec/latc/scripts/compile-aot-v2-module.sh" "$latc" "$runner" \
    "$guest" "$prefix/lib" "$PWD/rejected.so" "$PWD/out-of-range" 2>compile-reject.log; then
    echo 'compiled an out-of-range PE key' >&2
    exit 1
fi
test ! -e rejected.so
grep -q 'outside embedded executable ranges' compile-reject.log
echo 'PE direct pack: PASS'

#!/usr/bin/env bash
set -euo pipefail

root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
build="$root/build64"
service_user=
service_uid=
service_gid=
client_home=
client_group=
cache_dir=
registry=
client_uid=${LAT_AOT_CLIENT_UID:-${SUDO_UID:-$(stat -c %u "$root")}}
config_dir=/etc/lat-aot-v2
managed_config="$config_dir/managed.json"
previous_config="$config_dir/previous-managed.json"
client_env="$config_dir/client.env"
state_dir=/var/lib/lat-aot-v2
run_dir=/run/lat-aot-v2
unit_file=/etc/systemd/system/lat-aot-v2-latcd.service
dry_run=0
cache_leaf=live
cache_policy=D
deferred_option=' --auto-deferred-keys'
admission='post-exit local collection'
while [[ $# -gt 0 ]]; do
case $1 in
    --dry-run) [[ $dry_run == 0 ]] || exit 2; dry_run=1; shift ;;
    --streaming-keys)
        cache_leaf=streaming
        cache_policy=R
        deferred_option=
        admission='runtime submission, session-close compilation'
        shift ;;
    --cache-registry)
        [[ $# -ge 2 && -z $registry && -n $2 ]] || exit 2
        registry=$2
        shift 2 ;;
    --help|-h)
        printf 'Usage: sudo %s [--cache-registry PATH] [--streaming-keys]\n       %s --dry-run [--cache-registry PATH] [--streaming-keys]\nInstalls matching build64 products and enables exact, incremental AOT.\nBy default x86-64 ELF keys are collected locally and compiled after producers exit.\nUse --streaming-keys for the previous runtime submission mode (including PE), with a separate cache.\nThe default registry is the client home .cache/lat-aot-v2 directory. Existing domains are not moved.\nAfter a successful build-ID change, the entire previous build cache is deleted.\nWith the default deployment, set LATX_AOT_V2=1 in the client environment.\nFor a custom registry or --streaming-keys, source /etc/lat-aot-v2/client.env.\n' "$0" "$0"
        exit ;;
    *) printf 'Unknown argument: %s\n' "$1" >&2; exit 2 ;;
esac
done
[[ $dry_run == 1 || $EUID == 0 ]] || {
    printf 'Run with sudo, or use --dry-run.\n' >&2; exit 1;
}
options="$build/meson-info/intro-buildoptions.json"
[[ -f $options ]] || { printf 'Missing build64 configuration.\n' >&2; exit 1; }
[[ $client_uid =~ ^[1-9][0-9]*$ ]] || {
    printf 'A non-root client UID is required (SUDO_UID or LAT_AOT_CLIENT_UID).\n' >&2
    exit 1
}
client_record=$(getent passwd "$client_uid") || {
    printf 'Client UID does not exist: %s\n' "$client_uid" >&2
    exit 1
}
IFS=: read -r service_user _ _ _ _ client_home _ <<< "$client_record"
service_uid=$client_uid
service_gid=$(id -g "$service_user")
client_group=$(id -gn "$service_user")
[[ $client_home == /* ]] || {
    printf 'Client account has no absolute home directory: %s\n' "$service_user" >&2
    exit 1
}
registry=${registry:-"$client_home/.cache/lat-aot-v2"}
case "$registry/" in
    /usr/*)
        printf 'Cache registry must be outside /usr: %s\n' "$registry" >&2
        exit 1 ;;
esac
for name in latc latcd latx-x86_64; do
    [[ -x $build/$name ]] || { printf 'Missing build product: %s\n' "$build/$name" >&2; exit 1; }
done
build_id=$("$build/latc" build-id)
[[ $build_id =~ ^[0-9a-f]{64}$ ]] || {
    printf 'Invalid LATC build identity: %s\n' "$build_id" >&2
    exit 1
}
[[ $("$build/latx-x86_64" --latc-build-id) == "$build_id" &&
   $("$build/latcd" --build-id) == "$build_id" ]] || {
    printf 'Compiler, runner and daemon build identities must match.\n' >&2
    exit 1
}
source_build_id=$(python3 "$root/tools/latc/scripts/compute-aot-v2-build-id.py" \
    "$root" --config "$build/config-host.mak")
[[ $source_build_id == "$build_id" ]] || {
    printf 'Build products do not match current source/configuration; rebuild before deploying.\n' >&2
    exit 1
}
cache_dir="$registry/$build_id/$cache_leaf"
# Validate without creating anything during preflight/dry-run. Newly created
# components are private client-owned directories, never root-owned cache data.
prepare_cache() {
    python3 - "$service_uid" "$service_gid" "$1" "$2" "${3:-}" <<'PY'
import os
import pwd
import re
import stat
import sys

uid, gid = map(int, sys.argv[1:3])
path, create, expected_policy = sys.argv[3:]
protected = {"/", "/bin", "/boot", "/dev", "/etc", "/home", "/lib",
             "/lib64", "/media", "/mnt", "/opt", "/proc", "/root", "/run",
             "/sbin", "/srv", "/sys", "/tmp", "/usr", "/var"}
protected.update(entry.pw_dir for entry in pwd.getpwall())
if (not re.fullmatch(r"/[A-Za-z0-9_./-]+", path)
        or os.path.normpath(path) != path or path.startswith("//")
        or path in protected or path.startswith("/usr/")):
    sys.exit("Unsafe cache directory: " + path)
fd = os.open("/", os.O_RDONLY | os.O_DIRECTORY)
private = False
try:
    parts = path.strip("/").split("/")
    for index, part in enumerate(parts):
        try:
            child = os.open(part, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW,
                            dir_fd=fd)
        except FileNotFoundError:
            if create != "1":
                break
            os.mkdir(part, 0o700, dir_fd=fd)
            child = os.open(part, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW,
                            dir_fd=fd)
            os.fchown(child, uid, gid)
        os.close(fd)
        fd = child
        info = os.fstat(fd)
        readonly = os.fstatvfs(fd).f_flag & os.ST_RDONLY
        if not readonly and (info.st_uid not in (0, uid)
                             or (not private and info.st_mode & 0o022
                                 and not info.st_mode & stat.S_ISVTX)):
            sys.exit("Unsafe cache path component: " + "/".join(parts[:index + 1]))
        private |= info.st_uid == uid and stat.S_IMODE(info.st_mode) == 0o700
        if index == len(parts) - 1:
            if info.st_uid != uid or stat.S_IMODE(info.st_mode) != 0o700:
                sys.exit("Cache directory must be client-owned with mode 0700: " + path)
            if expected_policy:
                lock_name = ".latcd.lock"
                try:
                    with os.fdopen(os.open(lock_name, os.O_RDONLY | os.O_NOFOLLOW |
                                           os.O_NONBLOCK, dir_fd=fd), "rb") as lock:
                        owner = os.fstat(lock.fileno())
                        if (not stat.S_ISREG(owner.st_mode) or owner.st_uid != uid
                                or owner.st_nlink != 1):
                            sys.exit("Unsafe cache owner lock: " + path)
                        policy = lock.read(2)
                except FileNotFoundError:
                    policy = b""
                except OSError as error:
                    sys.exit(f"Cannot read cache owner lock in {path}: {error}")
                if (policy != (expected_policy + "\n").encode("ascii") and
                        (policy or any(name != lock_name for name in os.listdir(fd)))):
                    sys.exit("Incompatible cache publication mode: " + path +
                             "; use a fresh --cache-registry")
finally:
    os.close(fd)
PY
}
prepare_cache "$registry" 0
# Read the old config before installing the new one. Never infer targets by
# enumerating the registry: only the previously deployed build is removed.
old_config=$managed_config
[[ ! -e $previous_config ]] || old_config=$previous_config
previous_domain=
if [[ -e $old_config ]]; then
    previous_domain=$(python3 - "$old_config" "$build_id" "$service_uid" <<'PY'
import json
import re
import sys

path, new_build, uid = sys.argv[1:]
with open(path, encoding="ascii") as config:
    previous = json.load(config)
match = re.fullmatch(r"(/[A-Za-z0-9_./-]+/[0-9a-f]{64})/(?:live|streaming)", previous["cache"])
if not match:
    sys.exit("Previous managed cache is not a build domain")
domain = match[1]
if domain.rsplit("/", 1)[1] != new_build:
    if str(previous["service_uid"]) != uid:
        sys.exit("Previous managed cache belongs to a different service UID")
    print(domain)
PY
    )
    if [[ -n $previous_domain ]]; then
        prepare_cache "${previous_domain%/*}" 0
        [[ ! -L $previous_domain ]] || {
            printf 'Previous cache domain must not be a symlink: %s\n' "$previous_domain" >&2
            exit 1
        }
    fi
fi
prepare_cache "$registry/$build_id" 0
prepare_cache "$cache_dir" 0 "$cache_policy"
mapfile -t directories < <(python3 - "$options" <<'PY'
import json
from pathlib import PurePosixPath
import sys
options = {entry['name']: entry['value'] for entry in json.load(open(sys.argv[1]))}
prefix = PurePosixPath(options['prefix'])
for key in ('bindir', 'libdir', 'libexecdir'):
    path = PurePosixPath(options[key])
    path = path if path.is_absolute() else prefix / path
    expected = {'bindir': '/usr/bin', 'libdir': '/usr/lib',
                'libexecdir': '/usr/libexec'}
    if str(path) != expected[key]:
        raise ValueError('Rebuild with ./latxbuild/build64.sh -c: expected ' + expected[key])
    print(path)
PY
)
[[ ${#directories[@]} == 3 ]] || { printf 'Cannot read configured install paths.\n' >&2; exit 1; }
sources=()
destinations=()
modes=()
add() { sources+=("$1"); destinations+=("$2"); modes+=("$3"); }
for name in latc latcd latu-runtime-manager; do
    file="$build/$name"
    [[ $name == latu-runtime-manager ]] && file="$build/runtime/$name"
    add "$file" "/usr/bin/$name" 755
done
add "$build/latx-x86_64" /usr/libexec/latc/latx-x86_64 755
add "$build/latx-x86_64" /usr/bin/latx-x86_64 755
add "$build/liblat-aot-runtime.so.2" /usr/lib/liblat-aot-runtime.so.2 755
helper=/usr/libexec/latc
for name in compile-aot-v2-module.sh compile-native-image.sh compile-aot.sh link-aot-v2-module.sh; do
    add "$root/tools/latc/scripts/$name" "$helper/scripts/$name" 755
done
add "$root/tools/latc/aot-v2/include/lat-aot-v2.h" "$helper/aot-v2/include/lat-aot-v2.h" 644
add "$root/tools/latc/aot-v2/compiler/module.map" "$helper/aot-v2/compiler/module.map" 644
# Check all sources before copying anything.
for file in "${sources[@]}"; do
    [[ -f $file ]] || { printf 'Missing source: %s\n' "$file" >&2; exit 1; }
done
python3 - "$build/liblat-aot-runtime.so.2" "$build_id" <<'PY'
import ctypes
import sys

runtime = ctypes.CDLL(sys.argv[1])
runtime.lat_aot_runtime_build_id.restype = ctypes.c_char_p
if (runtime.lat_aot_runtime_build_id().decode("ascii") != sys.argv[2]
        or runtime.lat_aot_runtime_abi_version() != 2):
    sys.exit("AOT runtime build identity/ABI mismatch; rebuild before deploying.")
PY
if [[ $dry_run == 0 ]]; then
    prepare_cache "$cache_dir" 1 "$cache_policy"
    load_state=$(systemctl show --property=LoadState --value lat-aot-v2-latcd.service)
    if [[ $load_state != not-found ]]; then
        # An explicit stop discards restart-only descriptors from the old build.
        systemctl stop lat-aot-v2-latcd.service
    fi
fi
for i in "${!sources[@]}"; do
    printf '%s -> %s\n' "${sources[i]}" "${destinations[i]}"
    if [[ $dry_run == 0 ]]; then
        destination=${destinations[i]}
        install -d -m 755 "$(dirname "$destination")"
        temporary=$(mktemp "$(dirname "$destination")/.lat-copy.XXXXXXXX")
        trap 'rm -f -- "$temporary"' EXIT
        install -m "${modes[i]}" -o root -g root "${sources[i]}" "$temporary"
        mv -fT -- "$temporary" "$destination"
        trap - EXIT
    fi
done

if [[ $dry_run == 1 ]]; then
    printf 'Would run the latcd system service as: %s (UID %s)\n' "$service_user" "$service_uid"
    printf 'Would use cache registry: %s\n' "$registry"
    printf 'Would initialize managed cache: %s\n' "$cache_dir"
    printf 'Would use observed-key exact multi-generation AOT (ranges pack, %s).\n' "$admission"
    if [[ -n $previous_domain ]]; then
        printf 'Would delete previous build cache after deployment: %s\n' "$previous_domain"
    fi
    printf 'Would write managed config: %s\n' "$managed_config"
    printf 'Would write client environment: %s\n' "$client_env"
    printf 'Would install and enable: %s\n' "$unit_file"
    exit 0
fi

getent passwd "$client_uid" >/dev/null || {
    printf 'Client UID does not exist: %s\n' "$client_uid" >&2
    exit 1
}

install -d -m 755 -o root -g root "$config_dir"
install -d -m 755 -o root -g root "$state_dir"
[[ -d $cache_dir && $(stat -c %u:%a "$cache_dir") == "$service_uid:700" ]] || {
    printf 'Cache directory must be owned by UID %s with mode 0700: %s\n' "$service_uid" "$cache_dir" >&2
    exit 1
}
install -d -m 700 -o "$service_uid" -g "$service_gid" "$state_dir/tmp"
install -d -m 700 -o "$service_uid" -g "$service_gid" "$run_dir"

temporary_config=$(mktemp "$config_dir/.managed.XXXXXXXX")
temporary_env=$(mktemp "$config_dir/.client.XXXXXXXX")
temporary_unit=$(mktemp "/etc/systemd/system/.lat-aot-v2-latcd.XXXXXXXX")
temporary_previous=
trap 'rm -f -- "$temporary_config" "$temporary_env" "$temporary_unit" ${temporary_previous:+"$temporary_previous"}' EXIT
python3 - "$temporary_config" "$service_uid" "$client_uid" "$cache_dir" \
    "$run_dir/latcd.sock" <<'PY'
import json
import sys

path, service_uid, client_uid, cache, socket = sys.argv[1:]
config = {
    "service_uid": service_uid,
    "client_uid": client_uid,
    "cache": cache,
    "socket": socket,
    "compiler": "/usr/bin/latc",
    "runner": "/usr/libexec/latc/latx-x86_64",
    "runtime": "/usr/lib",
}
with open(path, "w", encoding="ascii") as output:
    json.dump(config, output, separators=(",", ":"), sort_keys=True)
    output.write("\n")
PY
printf '%s\n' \
    'export LATX_AOT=0' \
    'export LATX_AOT_V2=1' \
    'export LATX_AOT_V2_AUTOSTART=0' \
    "export LATX_AOT_V2_CACHE_DIR='$cache_dir'" \
    "export LATX_AOT_V2_LATCD_SOCKET='$run_dir/latcd.sock'" > "$temporary_env"
printf '%s\n' \
    '[Unit]' \
    'Description=LAT AOT v2 compiler daemon' \
    'After=local-fs.target' \
    'RequiresMountsFor=/usr' \
    "RequiresMountsFor=$cache_dir" \
    '' '[Service]' 'Type=simple' \
    "User=$service_user" "Group=$client_group" \
    'UMask=0077' \
    'RuntimeDirectory=lat-aot-v2' 'RuntimeDirectoryMode=0700' \
    "Environment=TMPDIR=$state_dir/tmp LATCD_COMPILE_TMPDIR=$state_dir/tmp" \
    'Environment=LATX_AOT=0 LATX_AOT_V2=0 LATX_AOT_V2_AUTOSTART=0' \
    'Environment=LATCD_SINGLE_GENERATION=0 LATC_TBSET_SELECTION=exact' \
    "ExecStart=/usr/bin/latcd --serve --flush-only --exact-pack-ranges$deferred_option --socket $run_dir/latcd.sock --cache-dir $cache_dir --latc /usr/bin/latc --runner /usr/libexec/latc/latx-x86_64 --runtime-dir /usr/lib --max-cache-bytes 18446744073709551615" \
    'Restart=on-failure' 'RestartSec=2' \
    '' '[Install]' 'WantedBy=multi-user.target' > "$temporary_unit"
if [[ -n $previous_domain && $old_config == "$managed_config" ]]; then
    # Keep the original target if startup or removal fails after config install.
    temporary_previous=$(mktemp "$config_dir/.previous.XXXXXXXX")
    install -m 444 -o root -g root "$managed_config" "$temporary_previous"
    mv -fT -- "$temporary_previous" "$previous_config"
fi
install -m 444 -o root -g root "$temporary_config" "$managed_config"
install -m 444 -o root -g root "$temporary_env" "$client_env"
install -m 644 -o root -g root "$temporary_unit" "$unit_file"
trap - EXIT
rm -f -- "$temporary_config" "$temporary_env" "$temporary_unit"

ldconfig
systemctl daemon-reload
systemctl enable lat-aot-v2-latcd.service >/dev/null
if ! systemctl restart lat-aot-v2-latcd.service; then
    journalctl -u lat-aot-v2-latcd.service -n 80 --no-pager >&2 || true
    exit 1
fi
if ! systemctl is-active --quiet lat-aot-v2-latcd.service; then
    journalctl -u lat-aot-v2-latcd.service -n 80 --no-pager >&2 || true
    exit 1
fi
for _ in $(seq 1 100); do
    [[ -S "$run_dir/latcd.sock" ]] && break
    sleep 0.05
done
[[ -S "$run_dir/latcd.sock" ]] || {
    journalctl -u lat-aot-v2-latcd.service -n 80 --no-pager >&2 || true
    printf 'Compiler socket did not appear: %s\n' "$run_dir/latcd.sock" >&2
    exit 1
}
if ! runuser -u "$service_user" -- timeout 120 /usr/bin/latcd \
        --flush-all --socket "$run_dir/latcd.sock"; then
    journalctl -u lat-aot-v2-latcd.service -n 80 --no-pager >&2 || true
    printf 'Compiler service readiness check failed; previous cache is retained.\n' >&2
    exit 1
fi
if [[ -n $previous_domain && -e $previous_domain ]]; then
    # Do not let a mounted filesystem turn removal into deletion outside the
    # old build directory. This is a path boundary, not a cache-retirement gate.
    mounts=$(findmnt --noheadings --raw --output TARGET)
    while IFS= read -r target; do
        if [[ $target == "$previous_domain" || $target == "$previous_domain/"* ]]; then
            printf 'Cannot delete previous build cache across mount: %s\n' "$target" >&2
            exit 1
        fi
    done <<< "$mounts"
    runuser -u "$service_user" -- sh -ec '
        cd -P -- "$1"
        test "$PWD" = "$1"
        rm -rf --one-file-system --preserve-root=all -- "$2"
    ' sh "${previous_domain%/*}" "${previous_domain##*/}"
    printf 'Deleted previous build cache: %s\n' "$previous_domain"
fi
rm -f -- "$previous_config"
printf 'Done. AOT v2 compiler daemon is enabled.\n'
printf 'Service user/client: %s (UID %s)\n' "$service_user" "$service_uid"
printf 'Registry: %s\n' "$registry"
printf 'Cache: %s\nManaged config: %s\n' "$cache_dir" "$managed_config"
if [[ $cache_policy == D && $registry == "$client_home/.cache/lat-aot-v2" ]]; then
    printf 'Client setup: export LATX_AOT_V2=1\n'
fi
printf 'Client setup with explicit cache/socket: source %s\n' "$client_env"

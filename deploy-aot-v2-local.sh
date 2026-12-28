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
prune_previous=0
cache_leaf=live
cache_policy=D
deferred_option=' --auto-deferred-keys'
admission='post-exit local collection'
while [[ $# -gt 0 ]]; do
case $1 in
    --dry-run) [[ $dry_run == 0 ]] || exit 2; dry_run=1; shift ;;
    --prune-previous-cache)
        [[ $prune_previous == 0 ]] || exit 2
        prune_previous=1
        shift ;;
    --streaming-keys)
        [[ $cache_policy == D ]] || exit 2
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
        printf 'Usage: %s [--dry-run] [--cache-registry PATH] [--streaming-keys]\n       %s [--dry-run] --prune-previous-cache\n' "$0" "$0"
        cat <<'HELP'
Deploys matching Linux x86-64 ELF AOT v2 components from build64.
The default policy collects TB keys locally and compiles after producers exit.
With --streaming-keys clients submit observed keys during execution and the
daemon compiles at session close. Each policy uses a separate cache.
The default registry is the client home .cache/lat-aot-v2 directory.
For both policies, source /etc/lat-aot-v2/client.env before launching clients.
Deployment retains the previous build cache. After checking cold publication
and a warm AOT hit, and stopping old clients, --prune-previous-cache removes
the last recorded previous build cache. Use sudo for operations without --dry-run.
HELP
        exit ;;
    *) printf 'Unknown argument: %s\n' "$1" >&2; exit 2 ;;
esac
done
if [[ $prune_previous == 1 && ( -n $registry || $cache_policy != D ) ]]; then
    printf '%s\n' '--prune-previous-cache only accepts --dry-run.' >&2
    exit 2
fi
[[ $dry_run == 1 || $EUID == 0 ]] || {
    printf 'Run with sudo, or use --dry-run.\n' >&2; exit 1;
}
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
managed_domain() {
    python3 - "$1" "$service_uid" <<'PY_DOMAIN'
import json
import os
import re
import sys

path, uid = sys.argv[1:]
with open(path, encoding="ascii") as config:
    current = json.load(config)
cache = current["cache"]
match = re.fullmatch(r"(/[A-Za-z0-9_./-]+/[0-9a-f]{64})/(?:live|streaming)", cache)
if not match or os.path.normpath(cache) != cache or cache.startswith("//"):
    sys.exit("Managed cache is not a build domain: " + path)
if str(current["service_uid"]) != uid:
    sys.exit("Managed cache belongs to a different service UID: " + path)
print(match[1])
PY_DOMAIN
}

lock_configuration() {
    exec {deployment_lock}< "$config_dir"
    flock --exclusive "$deployment_lock"
}

check_service_ready() {
    if ! systemctl is-active --quiet lat-aot-v2-latcd.service; then
        journalctl -u lat-aot-v2-latcd.service -n 80 --no-pager >&2 || true
        return 1
    fi
    for _ in $(seq 1 100); do
        [[ -S "$run_dir/latcd.sock" ]] && break
        sleep 0.05
    done
    if [[ ! -S "$run_dir/latcd.sock" ]]; then
        printf 'Compiler socket did not appear: %s\n' "$run_dir/latcd.sock" >&2
    elif runuser -u "$service_user" -- timeout 120 /usr/bin/latcd \
            --flush-all --socket "$run_dir/latcd.sock"; then
        return 0
    fi
    journalctl -u lat-aot-v2-latcd.service -n 80 --no-pager >&2 || true
    printf 'Compiler service readiness check failed.\n' >&2
    return 1
}

prune_previous_cache() {
    if [[ ! -d $config_dir ]]; then
        printf 'No previous build cache recorded.\n'
        return
    fi
    if [[ $dry_run == 0 ]]; then lock_configuration; fi
    if [[ ! -e $previous_config ]]; then
        printf 'No previous build cache recorded.\n'
        return
    fi
    local current_domain previous_domain mounts target
    current_domain=$(managed_domain "$managed_config")
    previous_domain=$(managed_domain "$previous_config")
    if [[ ${current_domain##*/} == "${previous_domain##*/}" ]]; then
        printf 'Refusing to prune the current build ID: %s\n' "$previous_domain" >&2
        return 1
    fi
    prepare_cache "$previous_domain" 0
    if [[ $dry_run == 1 ]]; then
        printf 'Would delete previous build cache: %s\n' "$previous_domain"
        return
    fi
    check_service_ready || return 1
    if [[ -e $previous_domain ]]; then
        mounts=$(findmnt --noheadings --raw --output TARGET)
        while IFS= read -r target; do
            if [[ $target == "$previous_domain" || $target == "$previous_domain/"* ]]; then
                printf 'Cannot delete previous build cache across mount: %s\n' "$target" >&2
                return 1
            fi
        done <<< "$mounts"
        # Hold both old cache owner locks during removal. Existing clients must
        # be stopped by the operator before invoking this maintenance action.
        runuser -u "$service_user" -- python3 - "$previous_domain" <<'PY_PRUNE'
import fcntl
import os
import stat
import subprocess
import sys

domain = sys.argv[1]
parent, build = os.path.split(domain)
os.chdir(parent)
if os.getcwd() != parent:
    sys.exit("Previous cache registry is not canonical: " + parent)
fds = []
directory = os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW
try:
    fds.append(os.open(build, directory))
    for leaf in ("live", "streaming"):
        try:
            leaf_fd = os.open(leaf, directory, dir_fd=fds[0])
        except FileNotFoundError:
            continue
        fds.append(leaf_fd)
        try:
            fd = os.open(".latcd.lock", os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK,
                         dir_fd=leaf_fd)
        except FileNotFoundError:
            continue
        fds.append(fd)
        info = os.fstat(fd)
        if (not stat.S_ISREG(info.st_mode) or info.st_uid != os.geteuid()
                or info.st_nlink != 1):
            sys.exit("Unsafe cache owner lock: " + domain + "/" + leaf)
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            sys.exit("Previous cache is still owned by latcd: " + domain + "/" + leaf)
    subprocess.run(["rm", "-rf", "--one-file-system", "--preserve-root=all",
                    "--", build], check=True)
finally:
    for fd in reversed(fds):
        os.close(fd)
PY_PRUNE
        printf 'Deleted previous build cache: %s\n' "$previous_domain"
    fi
    rm -f -- "$previous_config"
}

if [[ $prune_previous == 1 ]]; then
    prune_previous_cache
    exit
fi

options="$build/meson-info/intro-buildoptions.json"
[[ -f $options ]] || { printf 'Missing build64 configuration.\n' >&2; exit 1; }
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
prepare_cache "$registry" 0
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
    install -d -m 755 -o root -g root "$config_dir"
    lock_configuration
fi
previous_domain=
if [[ -e $managed_config ]]; then
    old_domain=$(managed_domain "$managed_config")
    if [[ ${old_domain##*/} != "$build_id" ]]; then
        previous_domain=$old_domain
    fi
fi
# Keep each replacement and its previous inode on the destination filesystem.
# The configuration lock covers preparation, publication and rollback.
targets=()
stages=()
switching=0
starting=0
was_active=0
undo_enable=0
service=lat-aot-v2-latcd.service

stage_file() {
    local target=$1 dir
    dir=$(mktemp -d "${target%/*}/.lat-install.XXXXXXXX")
    stages+=("$dir")
    targets+=("$target")
    if [[ -e $target || -L $target ]]; then
        ln -PT -- "$target" "$dir/old"
    fi
    temporary=$dir/new
}

finish_deployment() {
    local status=$? i dir failed=0
    trap - EXIT
    trap '' INT TERM HUP
    if (( switching )); then
        printf 'Deployment failed, restoring previous installation.\n' >&2
        if (( starting )); then
            systemctl stop "$service" || failed=1
        fi
        if (( undo_enable )); then
            systemctl disable "$service" || failed=1
        fi
        for i in "${!targets[@]}"; do
            dir=${stages[i]}
            # Only a successful rename consumes the staged file.
            [[ -e $dir/new ]] && continue
            if [[ -e $dir/old || -L $dir/old ]]; then
                mv -fT -- "$dir/old" "${targets[i]}" || failed=1
            else
                rm -f -- "${targets[i]}" || failed=1
            fi
        done
        ldconfig || failed=1
        systemctl daemon-reload || failed=1
        if (( was_active )); then
            systemctl restart "$service" && check_service_ready || failed=1
        fi
    fi
    if (( failed )); then
        printf 'Rollback incomplete. Inspect staging directories: %s\n' "${stages[*]}" >&2
        exit 1
    fi
    for dir in "${stages[@]}"; do
        rm -f -- "$dir/new" "$dir/old"
        rmdir -- "$dir"
    done
    exit "$status"
}

if [[ $dry_run == 0 ]]; then
    prepare_cache "$cache_dir" 1 "$cache_policy"
    trap finish_deployment EXIT
    trap 'exit 1' INT TERM HUP
fi
for i in "${!sources[@]}"; do
    printf '%s -> %s\n' "${sources[i]}" "${destinations[i]}"
    if [[ $dry_run == 0 ]]; then
        destination=${destinations[i]}
        install -d -m 755 "$(dirname "$destination")"
        stage_file "$destination"
        install -m "${modes[i]}" -o root -g root "${sources[i]}" "$temporary"
    fi
done

if [[ $dry_run == 1 ]]; then
    printf 'Would run the latcd system service as: %s (UID %s)\n' "$service_user" "$service_uid"
    printf 'Would use cache registry: %s\n' "$registry"
    printf 'Would initialize managed cache: %s\n' "$cache_dir"
    printf 'Would use observed-key exact multi-generation AOT (ranges pack, %s).\n' "$admission"
    if [[ -n $previous_domain ]]; then
        printf 'Would retain previous build cache: %s\n' "$previous_domain"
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

install -d -m 755 -o root -g root "$state_dir"
[[ -d $cache_dir && $(stat -c %u:%a "$cache_dir") == "$service_uid:700" ]] || {
    printf 'Cache directory must be owned by UID %s with mode 0700: %s\n' "$service_uid" "$cache_dir" >&2
    exit 1
}
install -d -m 700 -o "$service_uid" -g "$service_gid" "$state_dir/tmp"
install -d -m 700 -o "$service_uid" -g "$service_gid" "$run_dir"

stage_file "$managed_config"
temporary_config=$temporary
stage_file "$client_env"
temporary_env=$temporary
stage_file "$unit_file"
temporary_unit=$temporary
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
    "ExecStart=/usr/bin/latcd --serve --flush-only --exact-pack-ranges$deferred_option --socket $run_dir/latcd.sock --cache-dir $cache_dir --latc /usr/bin/latc --runner /usr/libexec/latc/latx-x86_64 --runtime-dir /usr/lib --max-cache-bytes 18446744073709551615" \
    'Restart=on-failure' 'RestartSec=2' \
    '' '[Install]' 'WantedBy=multi-user.target' > "$temporary_unit"
chmod 444 "$temporary_config" "$temporary_env"
chmod 644 "$temporary_unit"
if [[ -n $previous_domain ]]; then
    stage_file "$previous_config"
    install -m 444 -o root -g root "$managed_config" "$temporary"
fi

load_state=$(systemctl show --property=LoadState --value "$service")
if [[ $load_state != not-found ]] && systemctl is-active --quiet "$service"; then
    was_active=1
fi
switching=1
if [[ $load_state != not-found ]]; then
    # An explicit stop discards restart-only descriptors from the old build.
    systemctl stop "$service"
fi
for i in "${!targets[@]}"; do
    mv -fT -- "${stages[i]}/new" "${targets[i]}"
done
ldconfig
systemctl daemon-reload
starting=1
if ! systemctl restart "$service"; then
    journalctl -u "$service" -n 80 --no-pager >&2 || true
    exit 1
fi
check_service_ready || exit 1
if ! systemctl is-enabled --quiet "$service"; then
    undo_enable=1
    systemctl enable "$service" >/dev/null
fi
switching=0
if [[ -n $previous_domain ]]; then
    printf 'Retained previous build cache: %s\n' "$previous_domain"
elif [[ -e $previous_config ]]; then
    printf 'A previous build cache remains recorded in %s\n' "$previous_config"
fi
printf 'Done. AOT v2 compiler daemon is enabled.\n'
printf 'Service user/client: %s (UID %s)\n' "$service_user" "$service_uid"
printf 'Registry: %s\n' "$registry"
printf 'Cache: %s\nManaged config: %s\n' "$cache_dir" "$managed_config"
printf 'Client setup: source %s\n' "$client_env"

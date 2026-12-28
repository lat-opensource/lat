#!/usr/bin/env python3
"""Exercise deployment with real products and isolated system-command shims."""

import fcntl
import json
import os
from pathlib import Path
import re
import shlex
import signal
import subprocess
import sys
import time

from tb_key_set import read_key_set

SHIMS = ("install", "mv", "runuser", "ldconfig", "systemctl", "journalctl")


def shim():
    case = Path(os.environ["DEPLOY_TEST_CASE"])
    name = Path(sys.argv[0]).name
    args = sys.argv[1:]
    pidfile = case / "daemon.pid"
    enabled = case / "enabled"
    unit = case / "etc/systemd/system/lat-aot-v2-latcd.service"

    def fail_once(point):
        marker = case / "injected.log"
        if os.environ.get("DEPLOY_TEST_FAIL") == point and not marker.exists():
            marker.write_text(point)
            return True
        return False

    if name == "mv":
        assert args[-1].startswith(str(case) + "/"), args
        if args[-1].endswith("/usr/bin/latu-runtime-manager") and fail_once("copy"):
            return 1
        return subprocess.call(["/usr/bin/mv", *args])
    if name == "install":
        filtered = []
        while args:
            arg = args.pop(0)
            if arg in ("-o", "-g"):
                args.pop(0)
            else:
                filtered.append(arg)
        assert filtered[-1].startswith(str(case) + "/"), filtered
        return subprocess.call(["/usr/bin/install", *filtered])
    if name == "runuser":
        assert args[:3] == ["-u", os.environ["USER"], "--"], args
        args = [str(case) + arg if arg.startswith("/usr/") else arg
                for arg in args[3:]]
        if "--flush-all" in args and fail_once("ready"):
            return 1
        return subprocess.call(args)
    if name == "ldconfig":
        return 0
    if name == "journalctl":
        print((case / "daemon.log").read_text() if (case / "daemon.log").exists()
              else "No daemon was started")
        return 0
    assert name == "systemctl", name
    action = args[0]
    if action == "show":
        print("loaded" if unit.exists() else "not-found")
    elif action == "is-enabled":
        return 0 if enabled.exists() else 1
    elif action == "enable":
        enabled.touch()
    elif action == "disable":
        enabled.unlink(missing_ok=True)
    elif action in ("stop", "restart"):
        if pidfile.exists():
            pid = int(pidfile.read_text())
            try:
                os.kill(pid, signal.SIGTERM)
                for _ in range(500):
                    status = Path(f"/proc/{pid}/stat")
                    if not status.exists() or status.read_text().split()[2] == "Z":
                        break
                    time.sleep(0.01)
                else:
                    raise AssertionError("daemon did not stop")
            except ProcessLookupError:
                pass
            pidfile.unlink()
        if action == "restart":
            if fail_once("restart"):
                return 1
            command = next(line.removeprefix("ExecStart=")
                           for line in unit.read_text().splitlines()
                           if line.startswith("ExecStart="))
            command = [str(case) + arg if arg.startswith("/usr/") else arg
                       for arg in shlex.split(command)]
            # The real deployment uses the compiled-in /usr/libexec path.
            # In this shim all installed files live below the test case root.
            env = dict(os.environ, LD_LIBRARY_PATH=str(case / "usr/lib"),
                       LATC_SCRIPT_DIR=str(case / "usr/libexec/latc/scripts"),
                       TMPDIR=str(case / "var/lib/lat-aot-v2/tmp"),
                       LATX_AOT="0", LATX_AOT_V2="0", LATCD_COMPILE_TIMING="1")
            for line in unit.read_text().splitlines():
                if line.startswith("Environment="):
                    env.update(item.split("=", 1) for item in
                               shlex.split(line.removeprefix("Environment=")))
            with (case / "daemon.log").open("ab") as log:
                child = subprocess.Popen(command, env=env, stdin=subprocess.DEVNULL,
                                         stdout=log, stderr=log,
                                         start_new_session=True)
            pidfile.write_text(str(child.pid))
    elif action == "is-active":
        return 0 if pidfile.exists() else 1
    else:
        assert action == "daemon-reload", args
    return 0


def check_observed(case, cache, guest, settings):
    env = {os.fsdecode(k): os.fsdecode(v) for k, v in settings.items()}
    env.update(LD_LIBRARY_PATH=str(case / "usr/lib"), LATX_AOT_V2_REPORT="1")
    runner = case / "usr/bin/latx-x86_64"
    latc = case / "usr/bin/latc"
    previous = None
    for phase, count, arguments in (("cold", 3, []), ("delta", 4, ["extra"]),
                                    ("warm", 4, ["extra"])):
        result = subprocess.run([runner, guest, *arguments], env=env, timeout=20,
                                capture_output=True, text=True)
        (case / f"{phase}-guest.log").write_text(result.stdout + result.stderr)
        assert not result.returncode, result.stderr
        assert " compiler_submissions=0 " in result.stderr, result.stderr
        deadline = time.monotonic() + 30
        while True:
            manifests = list(cache.glob("*.current"))
            current = manifests[0].read_bytes() if len(manifests) == 1 else None
            if current and (current != previous or phase == "warm"):
                break
            assert time.monotonic() < deadline, (phase, case / "daemon.log")
            time.sleep(0.05)
        if phase == "warm":
            assert current == previous, current
            assert re.search(r"\baot_lookups=[1-9]\d*\b", result.stderr), result.stderr
        manifest = json.loads(current)
        assert manifest["native"].endswith(".native"), manifest
        tbset = case / f"{phase}-published.tbset"
        subprocess.run([latc, "emit-module-tbset", cache / manifest["module"],
                        "-o", tbset], env=env, check=True, timeout=20)
        assert len(read_key_set(tbset)[2]) == count, phase
        previous = current

    log = (case / "daemon.log").read_text()
    assert re.search(r"mode=ranges .*role=emit_aot_v2", log), log
    assert re.search(r"mode=incremental status=ok .*input_keys=4 delta_keys=1 ", log), log
    assert (cache / ".deferred-config").is_file()
    print("deployed runtime: automatic post-exit publication, exact delta and warm hit: PASS")


def main():
    if len(sys.argv) not in (3, 4):
        sys.exit(f"usage: {sys.argv[0]} REPOSITORY WORKDIR [OBSERVED_X86_GUEST]")
    assert os.geteuid() != 0, "run this isolated test as a non-root user"
    repo, work = (Path(arg).resolve() for arg in sys.argv[1:3])
    guest = Path(sys.argv[3]).resolve(strict=True) if len(sys.argv) == 4 else None
    work.mkdir(mode=0o700, parents=True, exist_ok=False)
    identity = subprocess.check_output([repo / "build64/latc", "build-id"],
                                       text=True).strip()
    old, other = "1" * 64, "2" * 64
    source = work / "source"
    source.mkdir()
    (source / "build64").symlink_to(repo / "build64", target_is_directory=True)
    scripts = source / "tools/latc/scripts"
    scripts.mkdir(parents=True)
    for name in ("compile-aot-v2-module.sh", "compile-native-image.sh",
                 "compile-aot.sh", "link-aot-v2-module.sh"):
        (scripts / name).symlink_to(repo / "tools/latc/scripts" / name)
    (source / "tools/latc/aot-v2").symlink_to(repo / "tools/latc/aot-v2",
                                            target_is_directory=True)
    (scripts / "compute-aot-v2-build-id.py").write_text(
        f'import os\nprint(os.environ.get("DEPLOY_TEST_SOURCE_ID", "{identity}"))\n')
    text = (repo / "deploy-aot-v2-local.sh").read_text()
    lines = text.splitlines()
    for index, line in enumerate(lines):
        if line.startswith("root="):
            lines[index] = f"root={shlex.quote(str(source))}"
        elif line.startswith(("config_dir=/", "state_dir=/", "run_dir=/", "unit_file=/")):
            key, value = line.split("=", 1)
            lines[index] = f'{key}="$DEPLOY_TEST_CASE{value}"'
    text = "\n".join(lines) + "\n"
    text = text.replace("$EUID == 0", "$EUID != 0")
    text = text.replace('destination=${destinations[i]}',
                        'destination=$DEPLOY_TEST_CASE${destinations[i]}')
    text = text.replace('mktemp "/etc/systemd/',
                        'mktemp "$DEPLOY_TEST_CASE/etc/systemd/')
    deploy = work / "deploy.sh"
    deploy.write_text(text)
    binpath = work / "bin"
    binpath.mkdir()
    for name in SHIMS:
        (binpath / name).symlink_to(Path(__file__).resolve())
    env = dict(os.environ, PATH=str(binpath) + ":" + os.environ["PATH"],
               LAT_AOT_CLIENT_UID=str(os.getuid()))

    def run(case, name, *args, expected=0, **extra):
        registry_args = ([] if "--prune-previous-cache" in args
                         else ["--cache-registry", str(case / "cache")])
        with (case / f"{name}.log").open("w") as log:
            result = subprocess.run(["bash", str(deploy), *registry_args, *args],
                                    env=dict(env, DEPLOY_TEST_CASE=str(case), **extra),
                                    stdout=log, stderr=subprocess.STDOUT)
        assert result.returncode == expected, (case, name, result.returncode)

    def snapshot(case):
        return {str(path.relative_to(case)): (path.lstat().st_mode,
                path.read_bytes() if path.is_file() else b"")
                for path in case.rglob("*") if path.suffix != ".log"}

    incompatible = {"single-cache": b"L\n", "cfg-cache": b"M\n", "runtime-cache": b"R\n",
                    "unmarked-cache": None}
    for scenario in ("copy", "ready", "fresh", "same", "changed", "failed", "dry-run", "streaming",
                     "stale", "unsafe", "removed-option", *incompatible):
        case = work / scenario
        case.mkdir(mode=0o700)
        envcase = dict(env, DEPLOY_TEST_CASE=str(case))
        try:
            registry = case / "cache"
            if scenario in ("same", "changed", "failed", "dry-run", *incompatible):
                registry.mkdir(mode=0o700)
                previous = identity if scenario == "same" or scenario in incompatible else old
                for build in {previous, other}:
                    cache = registry / build / "live"
                    cache.mkdir(mode=0o700, parents=True)
                    cache.parent.chmod(0o700)
                    (cache / "keep").write_text(build)
                if scenario == "same" or incompatible.get(scenario):
                    (registry / identity / "live/.latcd.lock").write_bytes(
                        incompatible.get(scenario, b"D\n"))
                config = case / "etc/lat-aot-v2"
                config.mkdir(parents=True)
                (config / "managed.json").write_text(json.dumps({
                    "cache": str(registry / previous / "live"),
                    "service_uid": str(os.getuid())}))
                (registry / previous / "foreign").symlink_to(registry / other,
                                                           target_is_directory=True)
            (case / "etc/systemd/system").mkdir(parents=True, exist_ok=True)
            before = snapshot(case)
            if scenario in ("copy", "ready"):
                run(case, "initial", "--streaming-keys")
                latc = case / "usr/bin/latc"
                latc.rename(latc.with_suffix(".old"))
                latc.symlink_to("latc.old")
                old_pid = (case / "daemon.pid").read_text()
                installed = snapshot(case / "usr")
                configuration = snapshot(case / "etc")
                run(case, "failed", expected=1, DEPLOY_TEST_FAIL=scenario)
                assert (case / "injected.log").read_text() == scenario
                assert snapshot(case / "usr") == installed and latc.is_symlink()
                assert snapshot(case / "etc") == configuration
                assert (case / "enabled").exists()
                pid = (case / "daemon.pid").read_text()
                assert pid != old_pid
                assert str(registry / identity / "streaming").encode() in (
                    Path(f"/proc/{pid}/cmdline").read_bytes().split(b"\0"))
                subprocess.run([case / "usr/bin/latcd", "--flush-all", "--socket",
                                case / "run/lat-aot-v2/latcd.sock"],
                               env=dict(envcase, LD_LIBRARY_PATH=str(case / "usr/lib")),
                               check=True, timeout=10)
                run(case, "retry")
            elif scenario in ("stale", "unsafe"):
                if scenario == "unsafe":
                    registry.symlink_to(work / "source", target_is_directory=True)
                    before = snapshot(case)
                run(case, "rejected", "--dry-run", expected=1,
                    **({"DEPLOY_TEST_SOURCE_ID": old} if scenario == "stale" else {}))
                assert snapshot(case) == before
            elif scenario == "dry-run":
                run(case, "dry-run", "--dry-run")
                log = (case / "dry-run.log").read_text()
                assert f"{source / 'build64/latc'} -> /usr/bin/latc" in log
                assert "post-exit local collection" in log
                assert "Would retain previous build cache" in log
                assert snapshot(case) == before
            elif scenario == "removed-option":
                run(case, "rejected", "--dry-run", "--build-dir", str(repo / "build64"),
                    expected=2)
                assert "Unknown argument: --build-dir" in (case / "rejected.log").read_text()
                run(case, "conflict", "--dry-run", "--prune-previous-cache",
                    "--streaming-keys", expected=2)
                assert snapshot(case) == before
            elif scenario == "streaming":
                run(case, "deploy", "--streaming-keys")
                assert (registry / identity / "streaming/.latcd.lock").read_bytes().startswith(b"R\n")
                unit = case / "etc/systemd/system/lat-aot-v2-latcd.service"
                assert "--auto-deferred-keys" not in unit.read_text()
                assert f"/{identity}/streaming" in (
                    case / "etc/lat-aot-v2/client.env").read_text()
                assert "Client setup: source" in (case / "deploy.log").read_text()
            elif scenario in incompatible:
                run(case, "rejected", expected=1)
                assert "Incompatible cache publication mode" in (case / "rejected.log").read_text()
                assert snapshot(case) == before
            else:
                if scenario == "failed":
                    run(case, "failed", expected=1, DEPLOY_TEST_FAIL="restart")
                    assert (registry / old / "live/keep").exists()
                    assert (case / "injected.log").read_text() == "restart"
                    assert not (case / "daemon.pid").exists()
                    assert not (case / "enabled").exists()
                    assert not (case / "etc/lat-aot-v2/previous-managed.json").exists()
                    assert json.loads((case / "etc/lat-aot-v2/managed.json").read_text())[
                        "cache"] == str(registry / old / "live")
                    assert not (case / "usr/bin/latc").exists()
                run(case, "deploy")
                assert (registry / identity / "live").stat().st_mode & 0o777 == 0o700
                assert (registry / identity / "live/.latcd.lock").read_bytes().startswith(b"D\n")
                unit = case / "etc/systemd/system/lat-aot-v2-latcd.service"
                assert "--auto-deferred-keys" in unit.read_text()
                assert (case / "run/lat-aot-v2").stat().st_mode & 0o777 == 0o700
                previous_record = case / "etc/lat-aot-v2/previous-managed.json"
                if scenario in ("changed", "failed"):
                    assert json.loads(previous_record.read_text())["cache"] == str(
                        registry / old / "live")
                    assert (registry / old / "live/keep").exists()
                    run(case, "repeat")
                    assert previous_record.exists() and (registry / old / "live/keep").exists()
                    before = snapshot(case)
                    run(case, "preview-prune", "--prune-previous-cache", "--dry-run")
                    assert "Would delete previous build cache" in (
                        case / "preview-prune.log").read_text()
                    assert snapshot(case) == before
                    old_record = previous_record.read_bytes()
                    current = case / "etc/lat-aot-v2/managed.json"
                    record_update = previous_record.with_suffix(".new")
                    record_update.write_bytes(current.read_bytes())
                    record_update.replace(previous_record)
                    run(case, "refuse-current", "--prune-previous-cache", expected=1)
                    assert "Refusing to prune the current build ID" in (
                        case / "refuse-current.log").read_text()
                    record_update.write_bytes(old_record)
                    record_update.replace(previous_record)
                    with (registry / old / "live/.latcd.lock").open("w") as lock:
                        fcntl.flock(lock, fcntl.LOCK_EX)
                        run(case, "refuse-busy", "--prune-previous-cache", expected=1)
                        assert "still owned by latcd" in (case / "refuse-busy.log").read_text()
                    assert previous_record.exists() and (registry / old / "live/keep").exists()
                    run(case, "prune", "--prune-previous-cache")
                    assert not previous_record.exists() and not (registry / old).exists()
                    assert (registry / identity / "live/.latcd.lock").exists()
                    run(case, "prune-repeat", "--prune-previous-cache")
                else:
                    assert not previous_record.exists() and not (registry / old).exists()
                assert "Client setup: source" in (case / "deploy.log").read_text()
                if scenario != "fresh":
                    assert (registry / other / "live/keep").exists()
                command = (f"source {shlex.quote(str(case / 'etc/lat-aot-v2/client.env'))}; "
                           "env -0")
                output = subprocess.check_output(["bash", "-c", command])
                settings = dict(item.split(b"=", 1) for item in output.split(b"\0") if item)
                assert settings[b"LATX_AOT_V2"] == b"1"
                assert b"LATX_AOT_V2_DEFERRED_KEYS" not in settings
                assert settings[b"LATX_AOT_V2_CACHE_DIR"] == str(registry / identity / "live").encode()
                assert settings[b"LATX_AOT_V2_LATCD_SOCKET"] == str(case / "run/lat-aot-v2/latcd.sock").encode()
                if scenario == "fresh":
                    if guest:
                        check_observed(case, registry / identity / "live", guest, settings)
                    run(case, "repeat")
            print(f"{scenario}: PASS", flush=True)
        finally:
            subprocess.run([str(binpath / "systemctl"), "stop"], env=envcase, check=True)
    print("test-deploy-aot-v2-local: PASS")


if __name__ == "__main__":
    if Path(sys.argv[0]).name in SHIMS:
        sys.exit(shim())
    main()

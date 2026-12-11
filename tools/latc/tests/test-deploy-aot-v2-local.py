#!/usr/bin/env python3
"""Exercise deployment with real products and isolated system-command shims."""

import json
import os
from pathlib import Path
import shlex
import signal
import subprocess
import sys
import time


def shim():
    case = Path(os.environ["DEPLOY_TEST_CASE"])
    name = Path(sys.argv[0]).name
    args = sys.argv[1:]
    pidfile = case / "daemon.pid"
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
        print("loaded" if pidfile.exists() else "not-found")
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
            if os.environ.get("DEPLOY_TEST_FAIL") == "1":
                return 1
            unit = case / "etc/systemd/system/lat-aot-v2-latcd.service"
            command = next(line.removeprefix("ExecStart=")
                           for line in unit.read_text().splitlines()
                           if line.startswith("ExecStart="))
            command = [str(case) + arg if arg.startswith("/usr/") else arg
                       for arg in shlex.split(command)]
            env = dict(os.environ, LD_LIBRARY_PATH=str(case / "usr/lib"),
                       TMPDIR=str(case / "var/lib/lat-aot-v2/tmp"),
                       LATX_AOT="0", LATX_AOT_V2="0")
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
        assert action in ("enable", "daemon-reload"), args
    return 0


def main():
    if len(sys.argv) != 3:
        sys.exit(f"usage: {sys.argv[0]} REPOSITORY WORKDIR")
    assert os.geteuid() != 0, "run this isolated test as a non-root user"
    repo, work = (Path(arg).resolve() for arg in sys.argv[1:])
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
    for name in ("install", "runuser", "ldconfig", "systemctl", "journalctl"):
        (binpath / name).symlink_to(Path(__file__).resolve())
    env = dict(os.environ, PATH=str(binpath) + ":" + os.environ["PATH"],
               LAT_AOT_CLIENT_UID=str(os.getuid()))

    def run(case, name, *args, expected=0, **extra):
        with (case / f"{name}.log").open("w") as log:
            result = subprocess.run(["bash", str(deploy), "--cache-registry",
                                     str(case / "cache"), *args],
                                    env=dict(env, DEPLOY_TEST_CASE=str(case), **extra),
                                    stdout=log, stderr=subprocess.STDOUT)
        assert result.returncode == expected, (case, name, result.returncode)

    def snapshot(case):
        return {str(path.relative_to(case)): (path.lstat().st_mode,
                path.read_bytes() if path.is_file() else b"")
                for path in case.rglob("*") if path.suffix != ".log"}

    for scenario in ("fresh", "same", "changed", "failed", "dry-run", "stale", "unsafe"):
        case = work / scenario
        case.mkdir(mode=0o700)
        envcase = dict(env, DEPLOY_TEST_CASE=str(case))
        try:
            registry = case / "cache"
            if scenario not in ("fresh", "stale", "unsafe"):
                registry.mkdir(mode=0o700)
                previous = identity if scenario == "same" else old
                for build in {previous, other, identity}:
                    cache = registry / build / "live"
                    cache.mkdir(mode=0o700, parents=True)
                    cache.parent.chmod(0o700)
                    (cache / "keep").write_text(build)
                config = case / "etc/lat-aot-v2"
                config.mkdir(parents=True)
                (config / "managed.json").write_text(json.dumps({
                    "cache": str(registry / previous / "live"),
                    "service_uid": str(os.getuid())}))
                (registry / previous / "foreign").symlink_to(registry / other,
                                                           target_is_directory=True)
            (case / "etc/systemd/system").mkdir(parents=True, exist_ok=True)
            before = snapshot(case)
            if scenario in ("stale", "unsafe"):
                if scenario == "unsafe":
                    registry.symlink_to(work / "source", target_is_directory=True)
                    before = snapshot(case)
                run(case, "rejected", "--dry-run", expected=1,
                    **({"DEPLOY_TEST_SOURCE_ID": old} if scenario == "stale" else {}))
                assert snapshot(case) == before
            elif scenario == "dry-run":
                run(case, "dry-run", "--dry-run")
                assert snapshot(case) == before
            else:
                if scenario == "failed":
                    run(case, "failed", expected=1, DEPLOY_TEST_FAIL="1")
                    assert (registry / old / "live/keep").exists()
                    assert (case / "etc/lat-aot-v2/previous-managed.json").exists()
                run(case, "deploy")
                assert (registry / identity / "live").stat().st_mode & 0o777 == 0o700
                assert (registry / identity / "live/.latcd.lock").read_bytes().startswith(b"L\n")
                assert (case / "run/lat-aot-v2").stat().st_mode & 0o777 == 0o700
                assert not (case / "etc/lat-aot-v2/previous-managed.json").exists()
                assert not (registry / old).exists()
                if scenario != "fresh":
                    assert (registry / other / "live/keep").exists()
                command = (f"source {shlex.quote(str(case / 'etc/lat-aot-v2/client.env'))}; "
                           "env -0")
                output = subprocess.check_output(["bash", "-c", command])
                settings = dict(item.split(b"=", 1) for item in output.split(b"\0") if item)
                assert settings[b"LATX_AOT_V2"] == b"1"
                assert settings[b"LATX_AOT_V2_CACHE_DIR"] == str(registry / identity / "live").encode()
                assert settings[b"LATX_AOT_V2_LATCD_SOCKET"] == str(case / "run/lat-aot-v2/latcd.sock").encode()
                if scenario == "fresh":
                    run(case, "repeat")
            print(f"{scenario}: PASS", flush=True)
        finally:
            subprocess.run([str(binpath / "systemctl"), "stop"], env=envcase, check=True)
    print("test-deploy-aot-v2-local: PASS")


if __name__ == "__main__":
    if Path(sys.argv[0]).name in ("install", "runuser", "ldconfig", "systemctl", "journalctl"):
        sys.exit(shim())
    main()

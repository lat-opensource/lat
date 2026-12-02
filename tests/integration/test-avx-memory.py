#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise masked AVX memory accesses and gather fault recovery."""
import argparse
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import tempfile
from unittest.mock import patch


def fixtures(guest_bits):
    for op, element, index64 in (
            ("vpgatherdd", 4, 0), ("vpgatherdq", 8, 0),
            ("vpgatherqd", 4, 1), ("vpgatherqq", 8, 1),
            ("vgatherdps", 4, 0), ("vgatherdpd", 8, 0),
            ("vgatherqps", 4, 1), ("vgatherqpd", 8, 1)):
        for wide in (0, 1):
            for scale in (1, 4):
                yield f"{op}-{wide}-{scale}", dict(
                    KIND=2, OP=op, ELEMENT=element, INDEX64=index64,
                    WIDE=wide, SCALE=scale), "vztrRph"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("emulator", type=Path)
    parser.add_argument("source", type=Path)
    parser.add_argument("--guest-bits", type=int, choices=(32, 64), required=True)
    parser.add_argument("--lsx", action="store_true")
    parser.add_argument("--aot", action="store_true")
    parser.add_argument("--filter", default="")
    args = parser.parse_args()
    required = ["nasm", "ld.lld"] + (["gdb"] if args.lsx else [])
    if not all(shutil.which(tool) for tool in required):
        print("SKIP: required tools:", ", ".join(required))
        return 77
    if args.lsx and args.aot:
        parser.error("forced LSX uses JIT, not an AOT cache")
    emulator = str(args.emulator.resolve())
    env = os.environ.copy()
    env.update(LATX_AOT="0", LATX_KZT="0", LATX_SOFTFPU="0",
               LATX_SOFTFPU_FAST="0")
    env.pop("LATX_TEST_AOT_LOAD_MARKER", None)
    failures = 0
    passed = 0
    with tempfile.TemporaryDirectory(prefix="latx-avx-memory-") as directory:
        work = Path(directory)
        fixture_count = 0
        for name, defines, cases in fixtures(args.guest_bits):
            if args.filter and args.filter not in name:
                continue
            fixture_count += 1
            guest = work / name
            obj = guest.with_suffix(".o")
            subprocess.run(["nasm", "-f", f"elf{args.guest_bits}",
                            *[f"-D{key}={value}" for key, value in defines.items()],
                            str(args.source), "-o", str(obj)], check=True)
            machine = "elf_i386" if args.guest_bits == 32 else "elf_x86_64"
            subprocess.run(["ld.lld", "-m", machine, "-static", "--build-id=none",
                            str(obj), "-o", str(guest)], check=True)
            if args.aot:
                # Reuse the existing runner's cold/hot cache-load sentinel.
                runner = runpy.run_path(str(Path(__file__).with_name(
                    "test-avx-regressions.py")))
                with tempfile.TemporaryDirectory(prefix="latx-memory-aot-") as aot:
                    with patch.dict(os.environ, env):
                        runner["run_case"](emulator, guest.with_suffix(".asm"),
                                           Path(aot), work, args.guest_bits)
                    passed += 3
                continue
            for mt, boundary in ((0, 16384), (1, 4096), (2, 4096)):
                if mt and os.sysconf("SC_PAGE_SIZE") != 16384:
                    continue
                env["LATX_MT"] = str(mt)
                for case in cases:
                    command = [emulator, str(guest), case, str(boundary)]
                    if args.lsx:
                        command = ["gdb", "-q", "-batch", "--return-child-result",
                                   "-ex", "handle SIGSEGV nostop noprint pass",
                                   "-ex", "handle SIGBUS nostop noprint pass",
                                   "-ex", "break tr_ir2_generate", "-ex", "run",
                                   "-ex", "set {int}&option_enable_lasx = 0",
                                   "-ex", 'printf "LATX_TEST_LSX_SELECTED\\n"',
                                   "-ex", "disable breakpoints", "-ex", "continue",
                                   "--args", *command]
                    result = subprocess.run(command, env=env, capture_output=True,
                                            text=True, timeout=30)
                    selected = not args.lsx or "LATX_TEST_LSX_SELECTED" in result.stdout
                    if result.returncode or not selected:
                        failures += 1
                        print(f"FAIL: {name} MT={mt} {case} "
                              f"status={result.returncode} selected={selected}",
                              flush=True)
                        print(result.stdout + result.stderr, flush=True)
                    else:
                        passed += 1
    if not fixture_count:
        parser.error("filter selected no fixtures")
    print(f"AVX memory: {passed} passed, {failures} failed", flush=True)
    return bool(failures)


if __name__ == "__main__":
    raise SystemExit(main())

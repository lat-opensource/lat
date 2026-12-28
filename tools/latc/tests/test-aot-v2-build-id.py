#!/usr/bin/env python3
"""Regression tests for the deterministic AOT v2 product identity."""

import importlib.util
import os
import subprocess
import sys
import tempfile
from pathlib import Path


SCRIPT = Path(__file__).parents[1] / "scripts/compute-aot-v2-build-id.py"
SPEC = importlib.util.spec_from_file_location("aot_v2_build_id", SCRIPT)
MODULE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MODULE)


with tempfile.TemporaryDirectory() as temporary:
    root = Path(temporary)
    (root / "linux-user").mkdir()
    (root / "tools/latc/aot-v2/runtime").mkdir(parents=True)
    (root / "linux-user/main.c").write_text("one\n")
    (root / "tools/latc/aot-v2/runtime/runtime.c").write_text("two\n")
    config = root / "config-host.mak"
    config.write_text("ARCH=loongarch\n")
    first = MODULE.compute(root, config)
    assert first == MODULE.compute(root, config)
    assert len(first) == 64

    (root / "linux-user/main.c").write_text("changed\n")
    assert MODULE.compute(root, config) != first
    changed = MODULE.compute(root, config)

    (root / "build-junk").mkdir()
    (root / "build-junk/generated.c").write_text("ignored\n")
    (root / "tools/latc/aot-v2/tests").mkdir()
    (root / "tools/latc/aot-v2/tests/fixture.c").write_text("ignored\n")
    for name in MODULE.GENERATED_SOURCE_PATHS:
        generated = root / name
        generated.parent.mkdir(parents=True, exist_ok=True)
        generated.write_text("configure output\n")
    assert MODULE.compute(root, config) == changed

    header = root / "identity.h"
    subprocess.run(
        [sys.executable, str(SCRIPT), "--config", str(config),
         "--header", str(header), str(root)],
        check=True,
    )
    assert f'#define LATC_BUILD_ID "{changed}"' in header.read_text()
    listed = subprocess.check_output(
        [sys.executable, str(SCRIPT), "--list", str(root)], text=True
    ).splitlines()
    assert listed == [
        "linux-user/main.c",
        "tools/latc/aot-v2/runtime/runtime.c",
    ]

    # Use the live Make rules with an isolated input tree. Changing a file
    # outside the object's includes must still refresh the embedded ID.
    tool = root / "tools/latc"
    (tool / "scripts").mkdir()
    (tool / "scripts" / SCRIPT.name).symlink_to(SCRIPT.resolve())
    (tool / "aot-v2/codegen-default.mak").write_text(config.read_text())
    (tool / "compiler").mkdir()
    (tool / "compiler/latc.c").write_text("const char identity[] = LATC_BUILD_ID;\n")
    obj = tool / "private/compiler/latc.o"
    make = ["make", "-s", "-f", str(SCRIPT.resolve().parents[1] / "Makefile"),
            "BUILD=private", "private/compiler/latc.o"]
    env = os.environ.copy()
    for name in ("MAKEFLAGS", "MAKEOVERRIDES", "AOT_V2_BUILD_ID"):
        env.pop(name, None)

    def build():
        subprocess.run(make, cwd=tool, env=env, check=True)
        assert MODULE.compute(root).encode() in obj.read_bytes()
        return obj.stat().st_mtime_ns

    initial = build()
    assert build() == initial
    (root / "linux-user/main.c").write_text("changed again\n")
    build()

print("aot-v2-build-id: PASS")

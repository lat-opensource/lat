#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later

import pathlib
import sys


def fail(message: str) -> None:
    raise SystemExit(f"FAIL: {message}")


def function_body(source: str, signature: str) -> str:
    start = source.index(signature)
    brace = source.index("{", start)
    depth = 0
    for index in range(brace, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[start:index + 1]
    raise SystemExit(f"FAIL: unterminated function {signature}")


myalign = pathlib.Path(sys.argv[1]).read_text(encoding="utf-8")

collect = function_body(
    myalign, "int kzt_collect_guest_tls_object(")
if "KZT_PUBLIC_LOADER_NOT_FOUND" not in collect:
    fail("a filtered snapshot may transiently miss the object (NOT_FOUND)")
if "KZT_GUEST_TLS_REFRESH_BUSY" not in collect:
    fail("transient filtered snapshots must be reported as busy to the caller")

relro = function_body(
    myalign, "void kzt_try_bind_before_guest_relro(")
if "tls_result == KZT_GUEST_TLS_REFRESH_BUSY" not in relro:
    fail("pre-RELRO TLS preparation must defer on a busy loader")
if "tls_result != 0" not in relro:
    fail("pre-RELRO TLS preparation must still reject hard failures")
if relro.index("tls_result == KZT_GUEST_TLS_REFRESH_BUSY") > \
        relro.index("_exit(EXIT_FAILURE)"):
    fail("busy loaders must be deferred before any fatal exit")

print("kzt Guest TLS preinit deferral checks: PASS")

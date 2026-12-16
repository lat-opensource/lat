#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later

import pathlib
import sys


def fail(message: str) -> None:
    raise SystemExit(f"FAIL: {message}")


def find(source: str, needle: str, message: str) -> int:
    position = source.find(needle)
    if position < 0:
        fail(message)
    return position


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
if "KZT_PUBLIC_LOADER_READ_ERROR" in collect:
    fail("READ_ERROR must remain a hard failure, not a transient busy view")

relro = function_body(
    myalign, "void kzt_try_bind_before_guest_relro(")
if "tls_result == KZT_GUEST_TLS_REFRESH_BUSY" not in relro:
    fail("pre-RELRO TLS preparation must defer on a busy loader")
if "tls_result != 0" not in relro:
    fail("pre-RELRO TLS preparation must still reject hard failures")
if relro.index("tls_result == KZT_GUEST_TLS_REFRESH_BUSY") > \
        relro.index("_exit(EXIT_FAILURE)"):
    fail("busy loaders must be deferred before any fatal exit")

callback = function_body(
    myalign, "static void kzt_dynamic_library_change_callback(")
refresh = find(callback, "kzt_guest_tls_refresh_local(env)",
               "dynamic-library callback must refresh local Guest TLS")
pending = find(callback,
               "kzt_guest_tls_static_confirmation_pending(env)",
               "constructor-time refresh must track deferred static TLS")
fatal = find(callback[refresh:], "_exit(EXIT_FAILURE)",
             "unconfirmed static TLS must fail before constructors") + refresh
if "tls_result == 0" not in callback[refresh:pending]:
    fail("constructor-time refresh must require a successful local refresh")
if pending > fatal:
    fail("constructor-time refresh must confirm pending state before return")
retry = " ".join(callback[refresh:pending].split())
if "if (tls_result == KZT_GUEST_TLS_REFRESH_BUSY) { " \
        "tls_result = kzt_guest_tls_refresh_local(env); }" not in retry:
    fail("only a busy local refresh should be retried before confirmation")
if retry.count("kzt_guest_tls_refresh_local(env)") != 2 or "return" in retry:
    fail("retry once and require confirmation before constructors")
if "g_usleep" in callback or "while (" in callback or "for (" in callback:
    fail("constructor-time confirmation must not spin under the loader lock")

tls = pathlib.Path(sys.argv[2]).read_text(encoding="utf-8")
preinit = function_body(
    tls, "int kzt_guest_tls_preinitialize_static(")
if "static_confirmation_pending, 1" not in preinit:
    fail("deferred static TLS must be recorded on the owning thread")
refresh = function_body(
    tls, "static int kzt_guest_tls_refresh_internal(")
if refresh.count("static_confirmation_pending, 0") < 2:
    fail("a complete local refresh must clear the deferred confirmation")

print("kzt Guest TLS preinit deferral checks: PASS")

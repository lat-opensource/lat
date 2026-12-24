#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later

import pathlib
import sys


def fail(message: str) -> None:
    raise SystemExit(f"FAIL: {message}")


guest_tls = pathlib.Path(sys.argv[1]).read_text(encoding="utf-8")
syscall = pathlib.Path(sys.argv[2]).read_text(encoding="utf-8")

if "kzt_guest_tls_rseq_mark_unregistered(" not in guest_tls:
    fail("KZT Guest TLS must mark the inherited rseq state as unregistered")
if "kzt_guest_tls_mark_rseq_unregistered(aligned_static, child_tp" \
        not in guest_tls:
    fail("Guest TLS construction must mark the new thread's rseq area")
if "guest_rseq_offset_resolved = 0" not in guest_tls:
    fail("Guest rseq lookup cache must reset with loader tracking")

if "case TARGET_NR_rseq:" not in syscall:
    fail("rseq must be handled explicitly in the syscall switch")
rseq_body = syscall.split("case TARGET_NR_rseq:", 1)[1]
boundaries = [
    rseq_body.find(marker)
    for marker in ("\n    case ", "\n    default:", "\n    }")
    if rseq_body.find(marker) != -1
]
if boundaries:
    rseq_body = rseq_body[:min(boundaries)]
if "-TARGET_ENOSYS" not in rseq_body:
    fail("Guest rseq must report ENOSYS, not pretend to register")

if "safe_rseq" in syscall or "__NR_rseq" in syscall:
    fail("Guest rseq must not be forwarded to the Host rseq slot")

print("kzt rseq registration checks: PASS")

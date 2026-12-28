"""Compute a LAT file digest via the compiler's streaming CLI."""

import os
from pathlib import Path
import subprocess


def file_hash(data: bytes) -> bytes:
    default = Path(__file__).resolve().parents[1] / "build" / "latc"
    latc = os.environ.get("LATC_TEST_FILE_DIGEST", default)
    result = subprocess.check_output([latc, "file-digest", "-"], input=data)
    return bytes.fromhex(result.split()[0].decode("ascii"))

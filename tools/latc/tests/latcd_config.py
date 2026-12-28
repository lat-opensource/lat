"""Helpers for capturing effective AOT v2 configuration in daemon tests."""

import fcntl
import os
from pathlib import Path
import subprocess


PROTOCOL_VERSION = 5


def capture_config(runner, guest, output, environment):
    capture_environment = dict(environment)
    capture_environment.pop("LATX_AOT", None)
    capture_environment.update({
        "LATX_AOT_V2": "1",
        "LATX_AOT_V2_AUTOSTART": "0",
    })
    command = [str(runner), "--latc-translation-config-aot-v2",
               "--latc-translation-config-out", str(output), str(guest)]
    result = subprocess.run(command, env=capture_environment,
                            capture_output=True, text=True, timeout=60)
    assert result.returncode == 0, (command, result.stderr)
    assert output.is_file() and output.stat().st_size > 0
    return output


def sealed_fd(path):
    data = Path(path).read_bytes()
    fd = os.memfd_create("latcd-test-config",
                         os.MFD_CLOEXEC | os.MFD_ALLOW_SEALING)
    try:
        offset = 0
        while offset < len(data):
            count = os.write(fd, data[offset:])
            assert count > 0
            offset += count
        seals = (fcntl.F_SEAL_WRITE | fcntl.F_SEAL_GROW |
                 fcntl.F_SEAL_SHRINK | fcntl.F_SEAL_SEAL)
        fcntl.fcntl(fd, fcntl.F_ADD_SEALS, seals)
    except BaseException:
        os.close(fd)
        raise
    return fd

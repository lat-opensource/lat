"""Validate mapping categories and process-image coverage snapshots."""
from pathlib import Path
import os
import subprocess
import sys


def main():
    prefix, guest, work = map(lambda p: Path(p).resolve(), sys.argv[1:])
    work.mkdir(mode=0o700)
    cache = work / 'cache'
    cache.mkdir(mode=0o700)
    env = {**os.environ, 'LD_LIBRARY_PATH': str(prefix / 'lib'),
           'LATX_AOT': '0', 'LATX_AOT_V2': '1', 'LATX_AOT_V2_REPORT': '1',
           'LATX_AOT_V2_TRACK_MISSES': '1',
           'LATX_AOT_V2_AUTOSTART': '0',
           'LATX_AOT_V2_CACHE_DIR': str(cache)}
    with (work / 'runner.stderr').open('w') as log:
        process = subprocess.Popen([prefix / 'bin/latx-x86_64', guest, work / 'code.bin'],
                                   env=env, stderr=log)
        assert process.wait(timeout=60) == 0
    latest, rows = {}, []
    lines = (work / 'runner.stderr').read_text().splitlines()
    ready = lines.index('COVERAGE_READY')
    for index, line in enumerate(lines):
        if not line.startswith('latx: AOT v2 coverage '):
            continue
        data = dict(token.split('=') for token in line.split()[4:])
        row = {key: int(val) if key != 'event' else val for key, val in data.items()}
        row['log_index'] = index
        identity = (row['pid'], row['image'])
        assert identity not in latest or latest[identity]['sequence'] < row['sequence']
        latest[identity] = row
        rows.append(row)
    assert len(rows) == 5 and len(latest) == 4, (rows, lines)
    parent, = [r for r in latest.values() if r['pid'] == process.pid]
    assert parent['event'] == 'exit' and parent['log_index'] > ready
    assert 0 < parent['unattributed_file_misses'] <= parent['file_misses'], parent
    assert parent['anonymous_misses'] > 0, parent
    pre_exec, = [r for r in latest.values() if r['event'] == 'exec-attempt']
    assert pre_exec['sequence'] == 2
    exec_exit, = [r for r in latest.values() if r['pid'] == pre_exec['pid'] and
                   r['event'] == 'exit']
    assert exec_exit['image'] != pre_exec['image'] and exec_exit['log_index'] < ready
    short_exit, = [r for r in latest.values() if r['pid'] not in (pre_exec['pid'], process.pid)]
    assert short_exit['event'] == 'exit' and short_exit['log_index'] < ready
    for child in (short_exit, exec_exit, pre_exec):
        assert child['unattributed_file_misses'] == 0, child
        assert child['anonymous_misses'] == 0, child
    print('test-aot-v2-coverage-processes: PASS')


if __name__ == '__main__':
    main()

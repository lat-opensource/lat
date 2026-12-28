#!/usr/bin/env python3
"""Check module wrapper argument flow and exact-key environment handling."""

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


def main():
    script = Path(sys.argv[1]).resolve()
    with tempfile.TemporaryDirectory(prefix='latc-module-environment-') as temp:
        work = Path(temp)
        shutil.copy2(script, work / script.name)
        native_helper = work / 'compile-native-image.sh'
        native_helper.write_text(
            '#!/bin/sh\nset -eu\n'
            'printf "native:%s\\n" "$*" >>"$ENV_LOG"\n'
            'shift\n'
            'if [ "$1" = --defer-inspect ]; then\n'
            '    printf "defer-inspect\\n" >>"$ENV_LOG"\n'
            '    shift\n'
            'fi\n'
            'printf "translate:%s:%s:%s\\n" "$3" "$4" "$5" >>"$ENV_LOG"\n'
            'printf native >"$4"\n')
        native_helper.chmod(0o700)
        link_helper = work / 'link-aot-v2-module.sh'
        link_helper.write_text(
            '#!/bin/sh\nset -eu\n'
            'printf "link:%s\\n" "$*" >>"$ENV_LOG"\n'
            'printf module >"$4"\n')
        link_helper.chmod(0o700)
        latc = work / 'latc'
        latc.write_text(
            '#!/bin/sh\n'
            'if [ "$1" = merge-native ]; then cp "$3" "$5"; fi\n'
            'exit 0\n')
        latc.chmod(0o700)
        native_paths = ('LATC_NATIVE_BASE', 'LATC_NATIVE_BASE_MODULE',
                        'LATC_NATIVE_OUTPUT')
        base_env = {key: value for key, value in os.environ.items()
                    if not key.startswith('LATC_')}
        for key in ('LATC_PACK_OBSERVED_TBSET',
                    *native_paths):
            base_env.pop(key, None)
        log = work / 'environment.log'
        base_env.update(TMPDIR=str(work), ENV_LOG=str(log),
                        LATC_SKIP_FINAL_INSPECT='1')
        command = ['sh', str(work / script.name), str(latc), 'runner',
                   'guest', 'runtime', str(work / 'module.so')]
        log.write_text('')
        subprocess.run([*command, 'input.tbset'], env=base_env, check=True)
        lines = log.read_text().splitlines()
        assert lines[0].startswith('native:--module '), lines
        assert lines[1] == 'defer-inspect', lines
        assert lines[2].startswith('translate:guest:'), lines
        assert lines[2].endswith('/module.latnative:input.tbset'), lines
        assert lines[3].startswith('link:' + str(latc) + ' '), lines
        assert '/module.latnative runtime ' + str(work / 'module.so') + \
            ' guest input.tbset' in lines[3], lines
        assert not list(work.glob('latc-aot-v2-compile.*'))
        for key in native_paths:
            log.write_text('')
            subprocess.run([*command, 'input.tbset'],
                           env={**base_env, key: str(work / 'other.native')},
                           check=True)
            lines = log.read_text().splitlines()
            assert lines[0].startswith('native:--module '), key
            assert 'defer-inspect' not in lines, key
            assert any(line.startswith('translate:guest:') for line in lines), key
        log.write_text('')
        subprocess.run([*command, 'delta.tbset'],
                       env={**base_env,
                            'LATC_NATIVE_BASE': str(work / 'base.native'),
                            'LATC_NATIVE_BASE_MODULE': str(work / 'base.so'),
                            'LATC_PACK_OBSERVED_TBSET': str(work / 'complete.tbset')},
                       check=True)
        lines = log.read_text().splitlines()
        assert lines[0].startswith('native:--module '), lines
        assert 'defer-inspect' not in lines, lines
        assert lines[1].startswith('translate:guest:'), lines
        assert lines[1].endswith('/module.latnative:delta.tbset'), lines
        assert lines[2].startswith('link:' + str(latc) + ' '), lines
        assert '/merged.latnative runtime ' + str(work / 'module.so') + \
            ' guest ' + str(work / 'complete.tbset') in lines[2], lines
        result = subprocess.run(command, env=base_env, capture_output=True)
        assert result.returncode == 2, result.returncode
    print('test-module-selection-environment: PASS')


if __name__ == '__main__':
    main()

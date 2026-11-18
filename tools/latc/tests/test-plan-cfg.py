#!/usr/bin/env python3
"""Exercise the complete, pre-discovery CFG artifact and private publication."""
import configparser
import hashlib
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


def run(args, env=None):
    return subprocess.run([str(arg) for arg in args], env=env,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE)


def success(args, env=None):
    result = run(args, env)
    assert result.returncode == 0, (args, result.stderr)
    return result


def main():
    latc, guest, probe = [Path(path).resolve() for path in sys.argv[1:4]]
    env = {**os.environ, 'LATC_WRITE_PLAN_CFG': '0'}
    with tempfile.TemporaryDirectory(prefix='latc-plan-cfg-') as temporary:
        root = Path(temporary)
        config = root / 'config'
        success([probe, 'make-config', config])
        input_set = root / 'input.tbset'
        success([latc, 'emit-static-tbset', guest, '-o', input_set])
        data = input_set.read_bytes()
        # Keep just the entry key so apply still has bounded/static work to do.
        elf = guest.read_bytes()
        entry, phoff = struct.unpack_from('<QQ', elf, 24)
        phsize, phnum = struct.unpack_from('<HH', elf, 54)
        base = min(struct.unpack_from('<Q', elf, phoff + i * phsize + 16)[0]
                   for i in range(phnum)
                   if struct.unpack_from('<I', elf, phoff + i * phsize)[0] == 1)
        input_set.write_bytes(data[:48] + struct.pack('<QQQII', 1, 17, entry - base, 3, 0))
        plan, baseline = root / 'plan', root / 'baseline'
        args = [latc, 'plan-tbset', guest, input_set]
        cfg_env = {**env, 'LATC_WRITE_PLAN_CFG': '1'}
        success(args + [baseline], env)
        success(args + [plan, '--translation-config', config], cfg_env)
        doc = configparser.ConfigParser()
        doc.read(plan / 'plan.ini')
        cfg = dict(doc['base-cfg'])
        assert cfg['name'] == 'base.cfg'
        del doc['base-cfg']
        prior = configparser.ConfigParser()
        prior.read(baseline / 'plan.ini')
        assert dict(doc) == dict(prior)
        for path in baseline.glob('*.tbset'):
            assert path.read_bytes() == (plan / path.name).read_bytes()
        assert not (baseline / 'base.cfg').exists()
        artifact = plan / 'base.cfg'
        payload = artifact.read_bytes()
        assert payload[:8] == b'LATPCFG\0' and artifact.stat().st_mode & 0o777 == 0o400
        assert len(payload) == int(cfg['bytes'])
        assert hashlib.sha256(payload[304:]).hexdigest() == cfg['payload-sha256']
        assert hashlib.sha256(input_set.read_bytes()).hexdigest() == cfg['input-sha256']
        bad_input = root / 'bad.tbset'
        bad_input.write_bytes(input_set.read_bytes()[:-1])
        command = [probe, guest, input_set]
        assert b'roundtrip and apply passed' in success(
            command + [artifact, config, 'equal', bad_input]).stdout
        assert b'identity or version mismatch' in success(
            [probe, guest, bad_input, artifact, config, 'reject']).stderr
        functions, tbs, edges, ranges, inbound = struct.unpack_from('<5Q', payload, 32)
        assert min(functions, tbs, edges, ranges, inbound) > 0
        first_tb = 304 + functions * 48
        first_edge = first_tb + tbs * 48
        first_inbound = first_edge + edges * 24 + ranges * 16
        mutations = {
            'version': (8, '<I', 2), 'build': (208, '<B', ord('x')),
            'source': (112, '<B', payload[112] ^ 1), 'tbset': (144, '<B', payload[144] ^ 1),
            'config': (176, '<B', payload[176] ^ 1), 'options': (16, '<I', 0),
            'count': (32 + 8, '<Q', (1 << 64) - 1),
            'function-index': (304 + 16, '<Q', tbs + 1),
            'tb-index': (first_tb + 24, '<Q', edges + 1),
            'edge-owner': (first_edge, '<Q', 0),
            'inbound-order': (first_inbound + 8, '<Q', (1 << 64) - 1),
            'name-index': (304 + 32, '<Q', len(payload)),
        }
        graph_errors = {'function-index', 'tb-index', 'edge-owner', 'inbound-order', 'name-index'}
        for name, (offset, fmt, value) in mutations.items():
            broken = bytearray(payload)
            struct.pack_into(fmt, broken, offset, value)
            if name in graph_errors:
                broken[272:304] = hashlib.sha256(broken[304:]).digest()
            path = root / ('bad-artifact-' + name)
            path.write_bytes(broken)
            path.chmod(0o400)
            result = success(command + [path, config, 'reject'])
            if name in graph_errors:
                assert b'graph records' in result.stderr, (name, result.stderr)
        for name, content in (('truncated', payload[:-1]),
                              ('same-length', payload[:-1] + bytes([payload[-1] ^ 1]))):
            path = root / name
            path.write_bytes(content)
            path.chmod(0o400)
            success(command + [path, config, 'reject'])
        for failed, keys in ((plan, input_set), (root / 'bad-plan', bad_input)):
            result = run([latc, 'plan-tbset', guest, keys, failed,
                          '--translation-config', config], cfg_env)
            assert result.returncode != 0 and not list(root.glob('*.staging.*'))
        assert not (root / 'bad-plan').exists() and payload == artifact.read_bytes()
        success([latc, 'list-tbplan', guest, plan], env)
    print('test-plan-cfg: PASS')


if __name__ == '__main__':
    main()

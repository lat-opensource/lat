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

KEY = struct.Struct('<QII')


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
        assert hashlib.sha256(payload[:304]).hexdigest() == cfg['header-sha256']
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
            'version': (8, '<I', 1), 'build': (208, '<B', ord('x')),
            'source': (112, '<B', payload[112] ^ 1), 'tbset': (144, '<B', payload[144] ^ 1),
            'config': (176, '<B', payload[176] ^ 1), 'options': (16, '<I', 0),
            'count': (32 + 8, '<Q', (1 << 64) - 1),
            'function-index': (304 + 16, '<Q', tbs + 1),
            'tb-index': (first_tb + 24, '<Q', edges + 1),
            'noreturn-on-noncall': (first_tb + 44, '<I', 0x400),
            'edge-owner': (first_edge, '<Q', 0),
            'inbound-order': (first_inbound + 8, '<Q', (1 << 64) - 1),
            'name-index': (304 + 32, '<Q', len(payload)),
        }
        graph_errors = {'function-index', 'tb-index', 'noreturn-on-noncall',
                        'edge-owner', 'inbound-order', 'name-index'}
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

        output = root / 'output'
        output.mkdir()

        def emit_rejected(keys, directory, message, config_path=config):
            result = run([latc, 'emit-aot-v2', root / 'not-native', output,
                          '--guest', guest, '--tbset', keys, '--plan-directory', directory,
                          '--translation-config', config_path],
                         {**env, 'LATC_COMPILE_TIMING': '1'})
            assert result.returncode == 1 and message in result.stderr, result.stderr
            assert b'cfg_analysis' not in result.stderr and not list(output.iterdir())

        other_key = next(key for key in KEY.iter_unpack(data[64:]) if key[0] != entry - base)
        other_input = root / 'other.tbset'
        other_input.write_bytes(input_set.read_bytes()[:64] + KEY.pack(*other_key))
        emit_rejected(other_input, plan, b'original TB set digest mismatch')
        emit_rejected(bad_input, plan, b'TB key set header is invalid')
        emit_rejected(input_set, baseline, b'base CFG artifact missing')
        shutil_plan = root / 'incomplete-artifact'
        shutil_plan.mkdir(mode=0o700)
        manifest = shutil_plan / 'plan.ini'
        manifest.write_bytes((plan / 'plan.ini').read_bytes())
        manifest.chmod(0o400)
        emit_rejected(input_set, shutil_plan, b'invalid private base CFG artifact file')
        broken = shutil_plan / 'base.cfg'
        broken.write_bytes(payload[:-1] + bytes([payload[-1] ^ 1]))
        broken.chmod(0o400)
        emit_rejected(input_set, shutil_plan, b'payload digest mismatch')
        broken.chmod(0o600)
        corrupted_header = bytearray(payload)
        corrupted_header[32 + 7 * 8] ^= 1  # Jump-table count is not a payload record.
        broken.write_bytes(corrupted_header)
        broken.chmod(0o400)
        emit_rejected(input_set, shutil_plan, b'header digest mismatch')
        other_config = root / 'other.config'
        config_bytes = config.read_bytes()
        other_config.write_bytes(config_bytes[:-1] + bytes([config_bytes[-1] ^ 1]))
        emit_rejected(input_set, plan, b'translation configuration mismatch', other_config)
    print('test-plan-cfg: PASS')


if __name__ == '__main__':
    main()

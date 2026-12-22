#!/usr/bin/env python3
"""Exercise the complete, pre-discovery CFG artifact and private publication."""
import configparser
from file_digest import file_hash
import os
from pathlib import Path
import select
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


def check_pe_static_discovery(latc, root, config):
    # PE32+ image with an executable section not named .text.
    data = bytearray(0x600)
    data[:2] = b'MZ'
    struct.pack_into('<I', data, 0x3c, 0x80)
    struct.pack_into('<4sHH12xHH', data, 0x80, b'PE\0\0', 0x8664, 2, 0xf0, 2)
    opt = 0x98
    base = 0x140000000
    struct.pack_into('<H', data, opt, 0x20b)
    struct.pack_into('<I', data, opt + 16, 0x1000)
    struct.pack_into('<Q', data, opt + 24, base)
    struct.pack_into('<II', data, opt + 56, 0x3000, 0x200)
    struct.pack_into('<I', data, opt + 108, 16)
    for index, rva, size in ((0, 0x2000, 0x80), (3, 0x2100, 12), (9, 0x2140, 40)):
        struct.pack_into('<II', data, opt + 112 + index * 8, rva, size)
    section = opt + 0xf0
    struct.pack_into('<8s4I12xI', data, section, b'.exec', 0x200, 0x1000,
                     0x200, 0x200, 0x60000020)
    struct.pack_into('<8s4I12xI', data, section + 40, b'.meta', 0x200, 0x2000,
                     0x200, 0x400, 0x40000040)
    data[0x200:0x20a] = bytes.fromhex('e84b000000 7502 c3 cc c3')
    for entry in (0x210, 0x220, 0x230, 0x240, 0x250):
        data[entry] = 0xc3
    struct.pack_into('<I4xI', data, 0x414, 3, 0x2028)
    struct.pack_into('<III', data, 0x428, 0x1010, 0x2050, 0x2190)
    struct.pack_into('<III', data, 0x500, 0x1020, 0x1021, 0x2190)
    struct.pack_into('<Q', data, 0x558, base + 0x2180)
    struct.pack_into('<Q', data, 0x580, base + 0x1030)
    image = root / 'static.exe'
    output = root / 'static-pe.tbset'
    image.write_bytes(data)
    args = [latc, 'emit-static-tbset', image, '-o', output]
    assert run(args).returncode and not output.exists()
    success(args + ['--translation-config', config])
    result = output.read_bytes()
    assert result[16:48] == file_hash(data)
    assert list(KEY.iter_unpack(result[64:])) == [
        (rva, 3, 0) for rva in (0x1000, 0x1005, 0x1007, 0x1009,
                                0x1010, 0x1020, 0x1030, 0x1050)]


def check_offline_worker(latc, guest, probe, root, config, config_env, raw_data):
    original_config = config.read_bytes()
    other_config = root / 'other-effective-config'
    success([probe, 'make-other-config', other_config])
    baseline = root / 'offline-baseline'
    canonical_data = raw_data[:56] + struct.pack('<Q', 1) + raw_data[64:]
    canonical = root / 'offline-canonical.tbset'
    canonical.write_bytes(canonical_data)
    success([latc, 'plan-tbset', guest, canonical, baseline,
             '--translation-config', config], config_env)
    for mode, expected in (
        ('grant', None),
        ('parallel', None),
        ('parallel-artifact', None),
        ('parallel-closure', None),
        ('cancel', b'cancelled before release'),
        ('invalid', b'cancelled before release'),
        ('invalid-budget', b'cancelled before release'),
        ('timeout', b'gate timed out'),
        ('source', b'source changed before release'),
        ('config', b'configuration changed before release'),
        ('uncanonical', b'requires a canonical TB set sequence'),
        ('parallel-artifact-uncanonical', b'requires a canonical TB set sequence'),
        ('parallel-closure-uncanonical', b'requires a canonical TB set sequence'),
    ):
        job = root / ('offline-' + mode)
        job.mkdir(mode=0o700)
        raw, canon, plan = [job / name for name in ('raw', 'canonical', 'plan')]
        source = guest
        if mode == 'source':
            source = job / 'guest'
            source.write_bytes(guest.read_bytes())
        args = [latc, 'plan-offline-tbset', source, canon, plan, raw,
                '--translation-config', config, '--gate-timeout-ms',
                500 if mode == 'timeout' else 10000]
        if mode == 'parallel':
            assert run(args + ['--cfg-workers', '5'], config_env).returncode == 2
            assert not raw.exists() and not plan.exists()
            args += ['--cfg-workers', '4']
        with subprocess.Popen([str(arg) for arg in args], env=config_env,
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE) as proc:
            try:
                assert select.select([proc.stdout], [], [], 15)[0], mode
                count, = struct.unpack_from('<Q', raw_data, 48)
                assert proc.stdout.readline() == b'static_tb_keys=%d\n' % count, mode
                assert raw.read_bytes() == raw_data
                assert not plan.exists() and not list(job.glob('plan.staging.*'))
                if mode not in ('timeout', 'cancel'):
                    canon.write_bytes(raw_data if mode.endswith('uncanonical') else canonical_data)
                    if mode == 'source':
                        source.write_bytes(source.read_bytes() + b'changed')
                    if mode == 'config':
                        config.write_bytes(other_config.read_bytes())
                    command = {'invalid': b'X', 'invalid-budget': b'5'}.get(mode, b'G')
                    if mode.startswith('parallel-artifact'):
                        command = b'P'
                    if mode.startswith('parallel-closure'):
                        command = b'4'
                    proc.stdin.write(command)
                    proc.stdin.flush()
                if mode != 'timeout':
                    proc.stdin.close()
                rc = proc.wait(timeout=15)
                stderr = proc.stderr.read()
                if expected is None:
                    assert rc == 0, stderr
                    assert sorted(p.name for p in plan.iterdir()) == sorted(
                        p.name for p in baseline.iterdir())
                    for reference in baseline.iterdir():
                        assert (plan / reference.name).read_bytes() == reference.read_bytes()
                else:
                    assert rc == 1 and expected in stderr, stderr
                    assert not plan.exists(), mode
                assert not list(job.glob('plan.staging.*')), mode
            finally:
                if proc.poll() is None:
                    proc.kill()
                config.write_bytes(original_config)


def main():
    latc, guest, probe = [Path(path).resolve() for path in sys.argv[1:4]]
    env = {**os.environ, 'LATC_WRITE_PLAN_CFG': '0'}
    with tempfile.TemporaryDirectory(prefix='latc-plan-cfg-') as temporary:
        root = Path(temporary)
        config = root / 'config'
        success([probe, 'make-config', config])
        check_pe_static_discovery(latc, root, config)
        input_set = root / 'input.tbset'
        success([latc, 'emit-static-tbset', guest, '-o', input_set])
        data = input_set.read_bytes()
        cfg_env = {**env, 'LATC_WRITE_PLAN_CFG': '1'}
        check_offline_worker(latc, guest, probe, root, config, cfg_env, data)
        source_input, source_plan = root / 'source.tbset', root / 'source-plan'
        source_args = [latc, 'plan-source-tbset', guest, source_input, source_plan,
                       '--translation-config', config, '--sequence']
        assert run(source_args + ['0'], cfg_env).returncode == 2
        assert not source_input.exists() and not source_plan.exists()
        success(source_args + ['17'], cfg_env)
        assert source_input.read_bytes() == data[:56] + struct.pack('<Q', 17) + data[64:]
        source_ref = root / 'source-ref'
        success([latc, 'plan-tbset', guest, source_input, source_ref,
                 '--translation-config', config], cfg_env)
        assert sorted(p.name for p in source_plan.iterdir()) == sorted(
            p.name for p in source_ref.iterdir())
        for reference in source_ref.iterdir():
            assert (source_plan / reference.name).read_bytes() == reference.read_bytes()
        assert run([latc, 'list-offline-tbplan', guest, input_set, source_plan,
                    config], cfg_env).returncode == 1
        success([latc, 'list-offline-tbplan', guest, source_input, source_plan,
                 config], cfg_env)
        assert run(source_args + ['18'], cfg_env).returncode == 1
        assert source_input.read_bytes() == data[:56] + struct.pack('<Q', 17) + data[64:]
        failed_input = root / 'failed.tbset'
        failed = run([latc, 'plan-source-tbset', guest, failed_input, source_plan,
                      '--translation-config', config, '--sequence', '17'], cfg_env)
        assert failed.returncode == 1 and not failed_input.exists()
        assert not list(root.glob('source-plan.staging.*'))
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
        assert file_hash(payload[304:]).hex() == cfg['payload-sha256']
        assert file_hash(payload[:304]).hex() == cfg['header-sha256']
        assert file_hash(input_set.read_bytes()).hex() == cfg['input-sha256']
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
                broken[272:304] = file_hash(broken[304:])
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

"""Local Work scheduling regression: skip group zero, restart, compute group one.

Uses public test keys, 4096 iterations and an isolated database. No load test.
"""
import argparse
import json
import os
from pathlib import Path
import socket
import struct
import subprocess
import time

FLAGS = subprocess.CREATE_NO_WINDOW if os.name == 'nt' else 0


def Require(condition, message):
    if not condition:
        raise AssertionError(message)


def Json(path, value):
    path.write_text(json.dumps(value, indent=2) + '\n', encoding='utf-8')


def Query(port, kind, raw=False):
    with socket.create_connection(('127.0.0.1', port), timeout=3) as connection:
        def Read(size):
            data = bytearray()
            while len(data) < size:
                part = connection.recv(size - len(data))
                if not part:
                    raise ConnectionError('Incomplete node response')
                data.extend(part)
            return bytes(data)
        connection.sendall(b'\x02' + struct.pack('<BI', kind, 0))
        response, size = struct.unpack('<BI', Read(5))
        Require(response == kind + 1 and size <= 2 * 1024 * 1024, 'Invalid RPC response')
        data = Read(size)
        return data if raw else json.loads(data)


def Main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bin', type=Path, required=True)
    parser.add_argument('--work', type=Path, required=True)
    args = parser.parse_args()
    binary = args.bin.resolve() / ('boost.exe' if os.name == 'nt' else 'boost')
    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=False)
    with socket.socket() as listener:
        listener.bind(('127.0.0.1', 0))
        port = listener.getsockname()[1]
    # RFC 8032's public test vector, used only in this fresh test chain.
    seed = '9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60'
    public = 'd75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a'
    identity = work / 'identity.seed'
    descriptor = os.open(identity, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(descriptor, 'w') as output:
        output.write(seed + '\n')
    config = {'enabled': True, 'producer_rotation': True, 'epoch_blocks': 40,
              'consecutive_blocks': 8, 'producer_timeout_slots': 8,
              'iterations': 4096, 'slot_ms': 20, 'start_time_ms': (int(time.time() * 1000) // 20 + 25) * 20,
              'fallback_slots': 20, 'future_slots': 2, 'producers': 5,
              'work_election': True, 'work_election_version': 1, 'work_proof_version': 2,
              'work_iterations': 4096, 'work_groups': 4, 'work_group_size': 16,
              'commit_start_slot': 0, 'commit_end_slot': 2, 'reveal_end_slot': 4,
              'ticket_end_slot': 20, 'proof_end_slot': 36, 'bootstrap_producers': [public]}
    Json(work / 'genesis.json', {'base_fee': 1, 'accounts': [{'public_key': public, 'balance': 1000000}], 'vdf': config})
    (work / 'config.yaml').write_text('node:\n  work_compute_percent: 20\n', encoding='utf-8')
    process, log, generation = None, None, 0
    deadline = time.monotonic() + 100
    report = {'config': config, 'checks': []}

    def Stats():
        Require(process.poll() is None, 'Test node exited')
        row = Query(port, 13)
        Require(not row['failed'], 'Test node failed')
        return row

    def Wait(predicate, label):
        while time.monotonic() < deadline:
            try:
                value = predicate()
                if value:
                    return value
            except (OSError, ConnectionError):
                pass
            time.sleep(.05)
        raise TimeoutError(label)

    def Start(percent):
        nonlocal process, log, generation
        generation += 1
        (work / 'stop.request').unlink(missing_ok=True)
        options = {'config': work / 'config.yaml', 'genesis': work / 'genesis.json', 'data': work / 'db',
                   'vdf-key': identity, 'bind': '127.0.0.1', 'port': port,
                   'work-compute-percent': percent, 'sync': 0, 'clock-sync': 0, 'produce': 1,
                   'stop-file': work / 'stop.request', 'metrics': work / f'final-{generation}.json',
                   'io-threads': 1, 'candidate-threads': 1, 'query-threads': 1, 'compute-threads': 2}
        command = [str(binary)]
        for name, value in options.items():
            command.extend(['--' + name, str(value)])
        log = (work / f'node-{generation}.log').open('w', encoding='utf-8')
        process = subprocess.Popen(command, cwd=work, stdout=log, stderr=log, creationflags=FLAGS)
        Wait(lambda: Stats()['vdf']['work_compute_percent'] == percent, 'CLI percent did not override YAML')

    def Stop():
        nonlocal process, log
        if process is None:
            return
        (work / 'stop.request').touch()
        try:
            process.wait(timeout=15)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait(timeout=5)
            raise RuntimeError('Work scheduling test required forced stop')
        finally:
            log.close()
        Require(process.returncode == 0, 'Node shutdown failed')
        process = None

    try:
        Start(0)
        first = Wait(lambda: (row if (row := Stats())['vdf']['work_mature_rounds'] >= 1 and
                            row['vdf']['work_groups_skipped'] > 0 else None), 'First group was not skipped')
        Require(first['vdf']['work_mature_rounds'] < 14, 'Test startup exceeded the first-group restart window')
        root = Query(port, 19, raw=True)[:32].hex()
        cache = work / 'db' / 'work-vdf' / root / public / '4096'
        decision = cache / 'compute-decisions' / '16' / '0.choice'
        saved = decision.read_bytes()
        magic, version, percent, draw, reserved, group = struct.unpack('<4sBBBBQ', saved)
        Require((magic, version, percent, reserved, group) == (b'WCMP', 1, 0, 0, 0) and draw < 100,
                'Skip decision was not saved before generation')
        Require(first['vdf']['work_computed'] == 0 and first['vdf']['work_stored'] == 0 and
                first['vdf']['work_ticket_collected'] == 0, '0% generated Work or published an unavailable ticket')
        report['before_restart'] = first
        report['checks'].append('0% saves a decision to skip a full 16-round group without generating Work')
        Stop()
        Start(100)
        second = Wait(lambda: (row if (row := Stats())['vdf']['work_stored'] >= 1 and
                             row['vdf']['work_mature_rounds'] >= 32 and row['vdf']['work_own_missing_groups'] > 0 else None),
                      'First selected group after a gap did not complete')
        Require(decision.read_bytes() == saved, 'Restart or changed percent rerolled an existing group')
        groups = list((cache / 'groups-v2').glob('*.group'))
        Require(any(path.name.startswith('1-') for path in groups) and not any(path.name.startswith('0-') for path in groups),
                'Skipped group was backfilled or selected group missing')
        Require(second['vdf']['work_ticket_collected'] == 0 and not second['vdf']['work_own_ticket_ready'],
                'Partial history bypassed the normal election samples')
        report['after_restart'] = second
        report['checks'].append('restart preserves skipped groups, computes the next selected group, and retains full-history sampling')
        Stop()
        report['status'] = 'passed'
    except BaseException as error:
        report.update(status='failed', error=repr(error))
        raise
    finally:
        try:
            Stop()
        finally:
            Json(work / 'result.json', report)
    print(json.dumps({'status': report['status'], 'checks': report['checks']}))


if __name__ == '__main__':
    Main()

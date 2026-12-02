"""Shared real history is immutable; every restored DB has only its own Work."""
import io
from contextlib import contextmanager
import json
import os
from pathlib import Path
import shutil
import struct
import sys
import tarfile
import tempfile
import unittest
from unittest import mock

from nacl.signing import SigningKey

sys.path.insert(0, str(Path(__file__).resolve().parents[1]/'scripts'))
sys.path.insert(0, str(Path(__file__).resolve().parents[2]/'Test'))
import work_snapshot as snapshot
from work_genesis import MakeGenesis
import ClusterWorker as worker


@contextmanager
def Temporary():
    root = Path(tempfile.mkdtemp()).resolve()
    try:
        yield str(root)
    finally:
        if not root.is_relative_to(Path(tempfile.gettempdir()).resolve()):
            raise ValueError('Temporary cleanup escaped its root')
        shutil.rmtree(snapshot.Native(root))


def Archive(path, files):
    with tarfile.open(path, 'w:gz') as target:
        for name, data in files.items():
            item = tarfile.TarInfo(name)
            item.size = len(data)
            target.addfile(item, io.BytesIO(data))


class WorkSnapshotTests(unittest.TestCase):
    def Fixture(self, root, height=None, proof_version=1, work_groups=4, work_group_size=8, election_version=1):
        if height is None:
            height = 1 + (work_groups * work_group_size + 1) * 160
        keys, files, identities = [], {}, []
        for n in range(5):
            key = SigningKey(bytes([n+1])*32)
            public = bytes(key.verify_key).hex()
            name = 'node'+str(n)
            path = root/(name+'.seed')
            path.write_text(bytes(key).hex())
            keys.append(public)
            files[name] = str(path)
            identities.append({'id': name, 'public_key': public})
        accounts = {'base_fee': 0, 'accounts': [{'public_key': keys[0], 'balance': 1000}]}
        genesis = MakeGenesis(accounts, identities, 200, work_proof_version=proof_version,
                              work_groups=work_groups, work_group_size=work_group_size,
                              work_election_version=election_version)
        genesis['vdf']['start_time_ms'] = 1234000
        genesis_path = root/'genesis.json'
        genesis_path.write_text(json.dumps(genesis))
        ledger = root/'ledger.tar.gz'
        Archive(ledger, {'db/CURRENT': b'MANIFEST-000001\n', 'db/MANIFEST-000001': b'database'})
        chain = 'ab'*32
        work_root = root/'cache'
        for public in keys:
            base = work_root/'work-vdf'/chain/public/'65536'
            directory = snapshot.Native(base/('proofs' if proof_version == 1 else 'outputs-v2'))
            directory.mkdir(parents=True)
            previous = bytes(100)
            records = []
            for n in range((height-1)//160):
                anchor, output = bytes([n % 256])*32, bytes([(n+1) % 256])*100
                data = ((b'WORK\x01\0' if proof_version == 1 else b'WOUT\x02\0')+
                        struct.pack('<Q', n)+anchor+previous+output)
                data += bytes(100) if proof_version == 1 else b''
                extension = '.work' if proof_version == 1 else '.output'
                (directory/(str(n)+'-'+anchor.hex()+extension)).write_bytes(data)
                records.append(data)
                previous = output
            if proof_version == 2:
                groups = snapshot.Native(base/'groups-v2')
                groups.mkdir()
                for g in range(len(records)//work_group_size):
                    rows = records[g*work_group_size:(g+1)*work_group_size]
                    data = (b'WGRP\x02\0'+struct.pack('<Q', g)+b''.join(row[14:46] for row in rows)+
                            rows[0][46:146]+b''.join(row[146:246] for row in rows)+bytes(100))
                    (groups/(str(g)+'-'+rows[-1][14:46].hex()+'.group')).write_bytes(data)
        record = {'schema': 1, 'genesis': str(genesis_path), 'genesis_sha256': snapshot.Digest(genesis_path),
                  'chain_id': chain, 'head': 'cd'*32, 'height': height, 'transactions': 0, 'proof_version': proof_version,
                  'work_groups': work_groups, 'work_group_size': work_group_size,
                  'ledger_archive': str(ledger), 'ledger_sha256': snapshot.Digest(ledger),
                  'work_directory': str(work_root), 'identity_files': files}
        anchors = root/'anchors.json'
        anchors.write_text(json.dumps({'chain_id': chain, 'height': height, 'head': record['head'], 'iterations': 65536,
            'proof_version': proof_version,
            'work_groups': work_groups, 'work_group_size': work_group_size,
            'anchors': [{'round': n, 'anchor': (bytes([n % 256])*32).hex()} for n in range((height-1)//160)]}))
        record.update(anchors_file=str(anchors), anchors_sha256=snapshot.Digest(anchors))
        path = root/'snapshot.json'
        path.write_text(json.dumps(record))
        plan = {'nodes': [{'id': item['id']} for item in identities]}
        output = root/'prepared'
        output.mkdir()
        return path, plan, accounts, output, record, keys

    def test_two_stage_snapshot_preserves_its_genesis(self):
        with Temporary() as temporary:
            path, plan, accounts, output, source, _ = self.Fixture(
                Path(temporary).resolve(), proof_version=2, work_group_size=16, election_version=2)
            original = json.loads(Path(source['genesis']).read_text())
            genesis, _, ready = snapshot.Prepare(path, plan, accounts, output)
            self.assertEqual(genesis, original)
            self.assertEqual(genesis['vdf']['work_election_version'], 2)
            self.assertEqual((ready['work_groups'], ready['work_group_size'], ready['rounds']), (4, 16, 65))

    def test_periodic_funding_reuses_old_history_with_new_wallets(self):
        with Temporary() as temporary:
            path, plan, accounts, output, source, _ = self.Fixture(
                Path(temporary).resolve(), proof_version=2, work_group_size=16, election_version=2)
            original = json.loads(Path(source['genesis']).read_text())
            accounts['accounts'] = [{'public_key': 'ef'*32, 'balance': 1000000000}]
            with self.assertRaisesRegex(ValueError, 'funded accounts differ'):
                snapshot.Prepare(path, plan, accounts, output)
            genesis, identities, ready = snapshot.Prepare(path, plan, accounts, output,
                test_funding={'interval_blocks': 160, 'amount': 1000000000})
            self.assertEqual(genesis, original)
            self.assertEqual(identities, source['identity_files'])
            self.assertEqual(ready['ledger_sha256'], source['ledger_sha256'])
            self.assertEqual(ready['test_funding']['chain_id'], ready['chain_id'])
            self.assertEqual(ready['test_funding']['start_height'], ready['height']+1)
            self.assertEqual(ready['test_funding']['accounts'], ['ef'*32])

    def test_v2_prepare_restore_keeps_fixed_groups_and_unfinished_outputs(self):
        with Temporary() as temporary:
            root = Path(temporary).resolve()
            path, plan, accounts, output, source, keys = self.Fixture(root, proof_version=2)
            genesis, identities, ready = snapshot.Prepare(path, plan, accounts, output)
            self.assertEqual(genesis['vdf']['work_proof_version'], 2)
            self.assertEqual(genesis['vdf']['start_time_ms'], 1234000)
            self.assertEqual(identities, source['identity_files'])
            self.assertEqual(ready['proof_version'], 2)
            own = ready['work_archives']['node0']
            with tarfile.open(own['archive']) as archive:
                names = archive.getnames()
                self.assertEqual(sum(name.endswith('.output') for name in names), 33)
                self.assertEqual(sum(name.endswith('.group') for name in names), 4)
                self.assertFalse(any('.work' in name or '.seed' in name for name in names))
            staging = root/'test'/'.work-snapshots'/'run2'
            staging.mkdir(parents=True)
            shutil.copyfile(ready['ledger_archive'], staging/'ledger.tar.gz')
            shutil.copyfile(own['archive'], staging/'node0.tar.gz')
            metadata = {'chain_id': ready['chain_id'], 'public_key': keys[0], 'rounds': 33, 'proof_version': 2,
                        'iterations': 65536, 'ledger_sha256': ready['ledger_sha256'], 'work_sha256': own['sha256']}
            restored = snapshot.Restore(root/'test', 'run2', 'node0', metadata)
            base = snapshot.Native(restored/'work-vdf'/source['chain_id']/keys[0]/'65536')
            self.assertEqual(len(list((base/'outputs-v2').iterdir())), 33)
            self.assertEqual(len(list((base/'groups-v2').iterdir())), 4)
            self.assertTrue((staging/'node0.tar.gz').is_file())

    def test_v2_configurable_groups_prepare_restore(self):
        for groups, size in ((3, 32), (4, 32), (1, 1), (4, 64)):
            with self.subTest(groups=groups, size=size), Temporary() as temporary:
                root = Path(temporary).resolve()
                path, plan, accounts, output, source, keys = self.Fixture(
                    root, proof_version=2, work_groups=groups, work_group_size=size)
                _, _, ready = snapshot.Prepare(path, plan, accounts, output)
                self.assertEqual((ready['work_groups'], ready['work_group_size']), (groups, size))
                own = ready['work_archives']['node0']
                rounds = groups * size + 1
                with tarfile.open(own['archive']) as archive:
                    files = [item for item in archive.getmembers() if item.name.endswith('.group')]
                    self.assertEqual(len(files), rounds // size)
                    self.assertTrue(all(item.size == 214 + 132 * size for item in files))
                staging = root/'test'/'.work-snapshots'/'custom'
                staging.mkdir(parents=True)
                shutil.copyfile(ready['ledger_archive'], staging/'ledger.tar.gz')
                shutil.copyfile(own['archive'], staging/'node0.tar.gz')
                metadata = {'chain_id': ready['chain_id'], 'public_key': keys[0], 'rounds': rounds,
                            'proof_version': 2, 'work_groups': groups, 'work_group_size': size,
                            'iterations': 65536, 'ledger_sha256': ready['ledger_sha256'], 'work_sha256': own['sha256']}
                restored = snapshot.Restore(root/'test', 'custom', 'node0', metadata)
                base = snapshot.Native(restored/'work-vdf'/source['chain_id']/keys[0]/'65536')
                self.assertEqual(len(list((base/'outputs-v2').iterdir())), rounds)
                self.assertEqual(len(list((base/'groups-v2').iterdir())), rounds // size)

    def test_group_parameters_must_match_genesis_and_anchors(self):
        for target in ('snapshot', 'anchors'):
            for parameter in ('work_groups', 'work_group_size'):
                with self.subTest(target=target, parameter=parameter), Temporary() as temporary:
                    path, plan, accounts, output, record, _ = self.Fixture(
                        Path(temporary).resolve(), proof_version=2, work_groups=3, work_group_size=32)
                    if target == 'snapshot':
                        record[parameter] += 1
                    else:
                        anchors = Path(record['anchors_file'])
                        value = json.loads(anchors.read_text())
                        value[parameter] += 1
                        anchors.write_text(json.dumps(value))
                        record['anchors_sha256'] = snapshot.Digest(anchors)
                    path.write_text(json.dumps(record))
                    with self.assertRaises(ValueError):
                        snapshot.Prepare(path, plan, accounts, output)

    def test_existing_eight_round_metadata_without_group_parameters(self):
        with Temporary() as temporary:
            path, plan, accounts, output, record, _ = self.Fixture(Path(temporary).resolve(), proof_version=2)
            anchors = Path(record['anchors_file'])
            value = json.loads(anchors.read_text())
            for key in ('work_groups', 'work_group_size'):
                record.pop(key)
                value.pop(key)
            anchors.write_text(json.dumps(value))
            record['anchors_sha256'] = snapshot.Digest(anchors)
            path.write_text(json.dumps(record))
            _, _, ready = snapshot.Prepare(path, plan, accounts, output)
            self.assertEqual((ready['work_groups'], ready['work_group_size']), (4, 8))

    def test_v2_missing_group_changed_group_or_output_rejected(self):
        for mode in ('missing', 'anchor', 'previous', 'output', 'index', 'tail', 'version'):
            with self.subTest(mode=mode), Temporary() as temporary:
                path, plan, accounts, output, record, keys = self.Fixture(Path(temporary).resolve(), proof_version=2)
                base = snapshot.Native(Path(record['work_directory'])/'work-vdf'/record['chain_id']/keys[0]/'65536')
                file = base/'groups-v2'/('0-'+'07'*32+'.group')
                if mode == 'tail':
                    file = base/'outputs-v2'/('32-'+'20'*32+'.output')
                if mode == 'missing':
                    file.unlink()
                elif mode == 'version':
                    record['proof_version'] = 1
                    path.write_text(json.dumps(record))
                else:
                    changed = bytearray(file.read_bytes())
                    offset = {'anchor': 14, 'previous': 270, 'output': 370, 'index': 6, 'tail': 46}[mode]
                    changed[offset] ^= 1
                    file.write_bytes(changed)
                with self.assertRaises(ValueError):
                    snapshot.Prepare(path, plan, accounts, output)

    def test_v2_anchors_require_matching_proof_version(self):
        with Temporary() as temporary:
            path, plan, accounts, output, record, keys = self.Fixture(Path(temporary).resolve(), proof_version=2)
            anchors = Path(record['anchors_file'])
            value = json.loads(anchors.read_text())
            value['proof_version'] = 1
            anchors.write_text(json.dumps(value))
            record['anchors_sha256'] = snapshot.Digest(anchors)
            path.write_text(json.dumps(record))
            with self.assertRaisesRegex(ValueError, 'anchors'):
                snapshot.Prepare(path, plan, accounts, output)

    def test_prepare_reuses_original_time_keys_and_packages_all_completed_rounds(self):
        with Temporary() as temporary:
            root = Path(temporary).resolve()
            path, plan, accounts, output, source, keys = self.Fixture(root, 5442)
            genesis, identities, ready = snapshot.Prepare(path, plan, accounts, output)
            self.assertEqual(genesis, json.loads(Path(source['genesis']).read_text()))
            self.assertEqual(genesis['vdf']['start_time_ms'], 1234000)
            self.assertEqual(identities, source['identity_files'])
            self.assertEqual(ready['rounds'], 34)
            for index, node in enumerate(plan['nodes']):
                archive = ready['work_archives'][node['id']]
                with tarfile.open(archive['archive']) as packaged:
                    names = packaged.getnames()
                    self.assertEqual(len(names), 34)
                    self.assertTrue(all('/'+keys[index]+'/' in name and name.endswith('.work') for name in names))
                    self.assertFalse(any('.seed' in name or '/secrets/' in name for name in names))

    def test_missing_work_or_changed_previous_output_rejected(self):
        for missing in (True, False):
            with self.subTest(missing=missing), Temporary() as temporary:
                path, plan, accounts, output, record, keys = self.Fixture(Path(temporary).resolve())
                directory = snapshot.Native(Path(record['work_directory'])/'work-vdf'/record['chain_id']/keys[0]/'65536'/'proofs')
                proof = directory/('1-'+'01'*32+'.work')
                if missing:
                    proof.unlink()
                else:
                    value = bytearray(proof.read_bytes())
                    value[46] ^= 1
                    proof.write_bytes(value)
                with self.assertRaises(ValueError):
                    snapshot.Prepare(path, plan, accounts, output)

    def test_consistent_work_file_from_another_branch_is_rejected(self):
        with Temporary() as temporary:
            path, plan, accounts, output, record, keys = self.Fixture(Path(temporary).resolve())
            directory = snapshot.Native(Path(record['work_directory'])/'work-vdf'/record['chain_id']/keys[0]/'65536'/'proofs')
            original = directory/('1-'+'01'*32+'.work')
            changed = bytearray(original.read_bytes())
            changed[14:46] = bytes.fromhex('ff'*32)
            original.unlink()
            (directory/('1-'+'ff'*32+'.work')).write_bytes(changed)
            with self.assertRaisesRegex(ValueError, 'snapshot'):
                snapshot.Prepare(path, plan, accounts, output)

    def test_restore_builds_independent_ledger_with_only_own_work_and_retains_sources(self):
        with Temporary() as temporary:
            root = Path(temporary).resolve()
            path, plan, accounts, output, record, keys = self.Fixture(root)
            _, _, ready = snapshot.Prepare(path, plan, accounts, output)
            staging = root/'test'/'.work-snapshots'/'run1'
            staging.mkdir(parents=True)
            own = ready['work_archives']['node0']
            shutil.copyfile(ready['ledger_archive'], staging/'ledger.tar.gz')
            shutil.copyfile(own['archive'], staging/'node0.tar.gz')
            metadata = {'chain_id': ready['chain_id'], 'public_key': own['public_key'], 'rounds': ready['rounds'],
                        'iterations': ready['iterations'], 'ledger_sha256': ready['ledger_sha256'], 'work_sha256': own['sha256']}
            restored = snapshot.Restore(root/'test', 'run1', 'node0', metadata)
            self.assertEqual((restored/'CURRENT').read_bytes(), b'MANIFEST-000001\n')
            self.assertEqual([item.name for item in (restored/'work-vdf'/record['chain_id']).iterdir()], [keys[0]])
            self.assertEqual(len(list(snapshot.Native(restored/'work-vdf'/record['chain_id']/keys[0]/'65536'/'proofs').glob('*.work'))), 33)
            self.assertTrue((staging/'ledger.tar.gz').is_file())
            with self.assertRaises(FileExistsError):
                snapshot.Restore(root/'test', 'run1', 'node0', metadata)

    def test_archive_rejects_path_traversal_private_files_links_and_hash_change(self):
        for name in ('../escape', 'db/../escape', '/escape', 'db/private.seed', 'db/process.json', 'db/work-vdf/0.work'):
            with self.subTest(name=name), Temporary() as temporary:
                root = Path(temporary).resolve()
                path = root/'archive.tar.gz'
                Archive(path, {name: b'bad'})
                with self.assertRaises(ValueError):
                    snapshot.Extract(path, snapshot.Digest(path), root/'db')
                self.assertFalse((root/'escape').exists())
        with Temporary() as temporary:
            root = Path(temporary).resolve()
            path = root/'link.tar.gz'
            with tarfile.open(path, 'w:gz') as target:
                item = tarfile.TarInfo('db/CURRENT')
                item.type, item.linkname = tarfile.SYMTYPE, '/etc/passwd'
                target.addfile(item)
            with self.assertRaisesRegex(ValueError, 'ordinary files'):
                snapshot.Extract(path, snapshot.Digest(path), root/'db')
            with self.assertRaisesRegex(ValueError, 'SHA256'):
                snapshot.Extract(path, 'ab'*32, root/'db')

    def test_worker_copies_only_into_fresh_case_and_copy_failure_leaves_source(self):
        with Temporary() as temporary:
            root = Path(temporary).resolve()
            source = root/'retained'
            source.mkdir()
            (source/'CURRENT').write_text('MANIFEST-000001\n')
            (source/'MANIFEST-000001').write_bytes(b'unchanged')
            deep = snapshot.Native(source/'work-vdf'/('ab'*32)/('cd'*32)/'65536'/'proofs'/('0-'+'ef'*32+'.work'))
            deep.parent.mkdir(parents=True)
            deep.write_bytes(b'deep-path fixture')
            binary = root/'boost'
            binary.write_bytes(b'executable fixture')
            request = {'root': str(root/'tests'), 'run': 'test1', 'node': 'node0', 'action': 'start',
                       'binary': str(binary), 'genesis': {}, 'arguments': [], 'prepared_database': str(source)}
            with mock.patch.object(worker.subprocess, 'Popen', return_value=mock.Mock(pid=12)) as popen, \
                 mock.patch.object(worker.psutil, 'Process', return_value=mock.Mock(create_time=lambda: 123)), \
                 mock.patch.object(worker.platform, 'platform', return_value='Test'):
                result = worker.Handle(request)
            destination = Path(result['directory'])/'db'
            (destination/'MANIFEST-000001').write_bytes(b'changed')
            self.assertEqual((source/'MANIFEST-000001').read_bytes(), b'unchanged')
            self.assertEqual(snapshot.Native(destination/'work-vdf'/('ab'*32)/('cd'*32)/'65536'/'proofs'/deep.name).read_bytes(), b'deep-path fixture')
            self.assertIn(str(destination), popen.call_args.args[0])
            with self.assertRaises(FileExistsError):
                worker.Handle(request)
            with self.assertRaisesRegex(ValueError, 'new experiment'):
                worker.Handle({**request, 'restart': True})
            failed = {**request, 'run': 'test2'}
            def FailedCopy(original, target):
                target.mkdir()
                (target/'partial').write_text('partial')
                raise OSError('copy failure')
            with mock.patch.object(worker.shutil, 'copytree', side_effect=FailedCopy):
                with self.assertRaisesRegex(OSError, 'copy failure'):
                    worker.Handle(failed)
            self.assertFalse(worker.CaseDirectory(failed).exists())
            self.assertTrue(source.is_dir())


if __name__ == '__main__':
    unittest.main()

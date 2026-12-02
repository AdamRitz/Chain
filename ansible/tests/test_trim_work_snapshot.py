import io
import json
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]/'scripts'))
from trim_work_snapshot import Export
from work_snapshot import Digest


class TrimWorkSnapshotTest(unittest.TestCase):
    def Fixture(self, root):
        genesis = root/'genesis.json'
        genesis.write_text(json.dumps({'vdf': {'epoch_blocks': 160, 'work_groups': 4, 'work_group_size': 16}}))
        anchors = root/'anchors.json'
        anchors.write_text(json.dumps({'chain_id': 'aa'*32, 'height': 10402, 'head': 'bb'*32,
            'anchors': [{'round': i, 'anchor': f'{i:064x}'} for i in range(65)]}))
        ledger = root/'ledger.tar.gz'
        with tarfile.open(ledger, 'w:gz') as archive:
            for name, data in {'CURRENT': b'MANIFEST-000001\n', 'MANIFEST-000001': b'original'}.items():
                info = tarfile.TarInfo('db/'+name);info.size = len(data);archive.addfile(info, io.BytesIO(data))
        binary = root/'snapshot_trim';binary.write_bytes(b'tested executable')
        record = {'schema': 1, 'height': 10402, 'head': 'bb'*32, 'chain_id': 'aa'*32, 'transactions': 0,
            'genesis': str(genesis), 'genesis_sha256': Digest(genesis),
            'anchors_file': str(anchors), 'anchors_sha256': Digest(anchors),
            'ledger_archive': str(ledger), 'ledger_sha256': Digest(ledger),
            'work_directory': '/original/work', 'identity_files': {'node001': '/original/node001.seed'}}
        snapshot = root/'snapshot.json';snapshot.write_text(json.dumps(record))
        return snapshot, binary, record

    def Invoke(self, args, **kwargs):
        source = Path(args[args.index('--source-db')+1])
        self.assertEqual((source/'MANIFEST-000001').read_bytes(), b'original')
        output = Path(args[args.index('--output-db')+1]);output.mkdir()
        (output/'CURRENT').write_text('MANIFEST-000002\n');(output/'MANIFEST-000002').write_bytes(b'trimmed')
        (output/'LOCK').write_bytes(b'');(output/'LOG').write_bytes(b'not part of snapshot')
        return subprocess.CompletedProcess(args, 0, json.dumps({'source_height': 10402, 'source_head': 'bb'*32,
            'height': 10401, 'head': 'cc'*32, 'rounds': 65, 'anchors_verified': 65, 'transactions': 0}))

    def test_exports_a_new_history_without_replacing_work_or_original_files(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory).resolve();snapshot, binary, old = self.Fixture(root)
            before = {path: Digest(path) for path in root.iterdir()}
            exported = Export(snapshot, root/'new', binary, self.Invoke)
            new = json.loads(exported.read_text())
            self.assertEqual(new['height'], 10401)
            self.assertEqual(new['head'], 'cc'*32)
            self.assertNotIn('rounds', new)
            for key in ('genesis', 'genesis_sha256', 'work_directory', 'identity_files', 'chain_id'):
                self.assertEqual(new[key], old[key])
            self.assertEqual(json.loads(Path(new['anchors_file']).read_text())['anchors'],
                             json.loads(Path(old['anchors_file']).read_text())['anchors'])
            self.assertEqual(before, {path: Digest(path) for path in before})
            with tarfile.open(new['ledger_archive']) as archive:
                self.assertEqual(set(archive.getnames()), {'db/CURRENT', 'db/MANIFEST-000002'})
            with self.assertRaises(ValueError):
                Export(snapshot, root/'new', binary, self.Invoke)

    def test_changed_original_archive_is_rejected_before_the_tool_runs(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory).resolve();snapshot, binary, old = self.Fixture(root)
            Path(old['ledger_archive']).write_bytes(b'changed')
            with self.assertRaisesRegex(ValueError, 'checksum'):
                Export(snapshot, root/'rejected', binary, self.Invoke)
            self.assertFalse((root/'rejected').exists())


if __name__ == '__main__':
    unittest.main()

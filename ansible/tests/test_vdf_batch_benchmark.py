"""Offline checks for source packaging and evidence collection; no VDF computation."""
import argparse
import io
import json
from pathlib import Path
import sys
import tarfile
import tempfile
import unittest
from unittest import mock

SCRIPTS = Path(__file__).resolve().parents[1]/'scripts'
sys.path.insert(0, str(SCRIPTS))
import vdf_batch_benchmark as bench


class BenchmarkDeploymentTest(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix='vdf-deploy-', dir=str(SCRIPTS.parents[1]))
        self.root = Path(self.temporary.name).resolve()
        self.repo = self.root/'repo'
        files = ['Crypto/VDF.cpp', 'Crypto/VDF.h', 'Crypto/WorkBatchVdf.h', 'Crypto/WorkElection.h',
                 'Crypto/VdfElection.h', 'Crypto/WorkProofVerifier.h', 'Test/WorkBatchVdfBenchmark.cpp',
                 'ThirdParty/chiavdf/LICENSE', 'ThirdParty/chiavdf/src/refcode/lzcnt.c',
                 'ThirdParty/chiavdf/src/include.h', 'ansible/scripts/vdf_batch_benchmark.py',
                 'ansible/scripts/vdf_build.py', 'ansible/scripts/stage_release.py', 'private.pem']
        for relative in files:
            path = self.repo/relative
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text('public source fixture\n', encoding='utf-8')

    def tearDown(self):
        self.temporary.cleanup()

    def Prepare(self):
        with mock.patch.object(bench.subprocess, 'run', return_value=argparse.Namespace(returncode=1, stdout='')):
            return bench.Prepare(argparse.Namespace(repo=self.repo, output=self.root/'prepared'))

    def test_only_module_sources_packaged_and_verified(self):
        result = self.Prepare()
        manifest = bench.Extract(Path(result['archive']), result['sha256'], self.root/'extracted')
        names = {row['path'] for row in manifest['files']}
        self.assertNotIn('private.pem', names)
        self.assertIn('Crypto/VDF.cpp', names)
        self.assertIn('CMakeLists.txt', names)
        self.assertEqual((self.root/'extracted/source/CMakeLists.txt').read_text(), bench.CMAKE)

    def test_preparation_does_not_overwrite(self):
        result = self.Prepare()
        with self.assertRaises(FileExistsError):
            self.Prepare()
        self.assertEqual(bench.Hash(Path(result['archive'])), result['sha256'])

    def test_wrong_archive_hash_rejected_before_extraction(self):
        result = self.Prepare()
        with self.assertRaises(ValueError):
            bench.Extract(Path(result['archive']), '0'*64, self.root/'extracted')
        self.assertFalse((self.root/'extracted').exists())

    def test_archive_traversal_rejected(self):
        archive = self.root/'traversal.tar.gz'
        with tarfile.open(archive, 'w:gz') as output:
            bench.AddBytes(output, '../escape', b'bad')
        with self.assertRaises(ValueError):
            bench.Extract(archive, bench.Hash(archive), self.root/'extracted')
        self.assertFalse((self.root/'escape').exists())

    def test_duplicate_member_rejected(self):
        archive = self.root/'duplicate.tar.gz'
        with tarfile.open(archive, 'w:gz') as output:
            bench.AddBytes(output, 'source/a.h', b'a')
            bench.AddBytes(output, 'source/a.h', b'b')
        with self.assertRaises(ValueError):
            bench.Extract(archive, bench.Hash(archive), self.root/'extracted')

    def test_status_does_not_confuse_reused_pid(self):
        directory = self.root/'run-1'; directory.mkdir()
        (directory/'state.json').write_text(json.dumps({'pid': 10, 'process_start': 'old', 'ok': False}))
        with mock.patch.object(bench, 'ProcessStart', return_value='new'):
            state = bench.Status(argparse.Namespace(root=self.root, run_id='run-1'))
        self.assertFalse(state['running'])

    def test_collect_preserves_result_and_excludes_build(self):
        directory = self.root/'run-1'; directory.mkdir()
        for name in ('results', 'logs', 'build'):
            (directory/name).mkdir()
            (directory/name/'example.txt').write_text(name)
        (directory/'completed.json').write_text(json.dumps({'ok': True, 'status': 'completed'}))
        args = argparse.Namespace(root=self.root, run_id='run-1', output=self.root/'evidence.tar.gz')
        result = bench.Collect(args)
        with tarfile.open(result['archive'], 'r:gz') as archive:
            names = archive.getnames()
        self.assertIn('results/example.txt', names)
        self.assertNotIn('build/example.txt', names)
        with self.assertRaises(FileExistsError):
            bench.Collect(args)

    def test_identifiers_and_cpu_selection(self):
        with self.assertRaises(ValueError):
            bench.Identifier('../escape')
        with mock.patch.object(bench.os, 'sched_getaffinity', create=True, return_value={0, 1, 2, 3}):
            self.assertEqual(bench.CpuList('0,2'), [0, 2])
            for value in ('0,0', '0,9', '0-1', '0'):
                with self.assertRaises(ValueError):
                    bench.CpuList(value)


if __name__ == '__main__':
    unittest.main()

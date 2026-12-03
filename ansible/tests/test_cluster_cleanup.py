"""Deletion tests use only fresh temporary directories and a fake /proc tree."""
import copy
import json
import os
from pathlib import Path
import sys
import tempfile
import time
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'scripts'))
import cluster_cleanup as cleanup


@unittest.skipUnless(os.name == 'posix', 'Linux cleanup tool')
class CleanupTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name) / 'chain-fixture'
        self.target = self.root / 'releases/old/build'
        self.target.mkdir(parents=True)
        (self.target / 'object.o').write_bytes(b'object')
        self.keep = self.root / 'releases/current'
        self.keep.mkdir()
        self.backup = self.root / 'backup.json'
        self.backup.write_text('{"saved":true}')
        self.plan = {'schema': 1, 'managed_roots': [str(self.root)], 'protected': [str(self.keep)],
            'backup_complete': True, 'backup_record': str(self.backup),
            'paths': [{'path': str(self.target), 'kind': 'build'}]}
        root_patch = mock.patch.object(cleanup, 'RootAllowed', side_effect=lambda path: path == self.root)
        root_patch.start()
        self.addCleanup(root_patch.stop)
        refs = mock.patch.object(cleanup, 'References', side_effect=lambda paths: {str(path): [] for path in paths})
        self.refs = refs.start()
        self.addCleanup(refs.stop)

    def test_audit_apply_and_repeated_apply_keep_current_release(self):
        audit = cleanup.Audit(self.plan)
        self.assertEqual(audit['paths'][0]['snapshot']['bytes'], 6)
        result = cleanup.Apply(audit)
        self.assertTrue(result['ok'])
        self.assertEqual(result['paths'][0]['status'], 'removed')
        self.assertTrue(self.keep.is_dir())
        self.assertEqual(cleanup.Apply(audit)['paths'][0]['status'], 'already_absent')
        self.assertIn(str(self.root), result['disk_before'])

    def test_audit_cli_reports_rejected_paths_with_nonzero_exit(self):
        plan_file = self.root / 'plan.json'
        plan_file.write_text(json.dumps(self.plan))
        for rejected in (False, True):
            with self.subTest(rejected=rejected):
                references = [{'pid': 77, 'source': 'maps'}] if rejected else []
                self.refs.side_effect = lambda paths: {str(path): references for path in paths}
                output = self.root / ('audit-' + str(rejected) + '.json')
                argv = ['cluster_cleanup.py', 'audit', '--plan', str(plan_file), '--output', str(output)]
                with mock.patch.object(sys, 'argv', argv), mock.patch('builtins.print') as printed:
                    self.assertEqual(cleanup.Main(), 1 if rejected else 0)
                self.assertEqual(cleanup.Read(output)['paths'][0]['eligible'], not rejected)
                self.assertEqual(json.loads(printed.call_args.args[0])['ok'], not rejected)
                self.assertTrue(self.target.exists())

    def test_rejects_root_traversal_and_symlink_ancestors(self):
        self.assertTrue(REAL_ROOT_ALLOWED(Path('/opt/chain-fixture')))
        self.assertTrue(REAL_ROOT_ALLOWED(Path('/opt/fisco-fixture')))
        self.assertFalse(REAL_ROOT_ALLOWED(Path('/opt/other')))
        self.assertFalse(REAL_ROOT_ALLOWED(Path('/tmp/chain-fixture')))
        for value in ('/', str(self.root), str(self.target.parent / '../old/build')):
            with self.subTest(value=value):
                plan = copy.deepcopy(self.plan)
                plan['paths'][0]['path'] = value
                with self.assertRaises(ValueError):
                    cleanup.Audit(plan)
        link = self.root / 'linked'
        link.symlink_to(self.target.parent, target_is_directory=True)
        self.plan['paths'][0]['path'] = str(link / 'build')
        with self.assertRaises(ValueError):
            cleanup.Audit(self.plan)

    def test_internal_venv_links_are_unlinked_without_following(self):
        venv = self.root / 'releases/old/venv'
        (venv / 'bin').mkdir(parents=True)
        outside = self.root / 'system-python'
        outside.write_bytes(b'keep')
        (venv / 'bin/python').symlink_to(outside)
        (venv / 'lib').mkdir()
        (venv / 'lib64').symlink_to('lib', target_is_directory=True)
        self.plan['paths'] = [{'path': str(venv), 'kind': 'venv'}]
        audit = cleanup.Audit(self.plan)
        self.assertEqual(audit['paths'][0]['snapshot']['links'], 2)
        self.assertTrue(cleanup.Apply(audit)['ok'])
        self.assertEqual(outside.read_bytes(), b'keep')

    def test_protected_intersection_and_overlapping_candidates(self):
        for protected in (self.target / 'keep', self.target.parent):
            plan = copy.deepcopy(self.plan)
            plan['protected'].append(str(protected))
            with self.assertRaises(ValueError):
                cleanup.Audit(plan)
        self.plan['paths'].append({'path': str(self.target / 'CMakeFiles'), 'kind': 'build'})
        with self.assertRaises(ValueError):
            cleanup.Audit(self.plan)

    def test_preserved_names_and_private_seed_are_never_removed(self):
        for name in ('source', 'history-v2-001', 'work-vdf', 'dataset', 'results', 'identity.seed'):
            member = self.target / name
            member.write_bytes(b'keep')
            audit = cleanup.Audit(self.plan)
            self.assertFalse(audit['paths'][0]['eligible'], name)
            self.assertEqual(cleanup.Apply(audit)['paths'][0]['status'], 'skipped')
            self.assertTrue(member.exists())
            member.unlink()

    def test_only_old_release_bin_and_lib_are_allowed(self):
        for name in ('bin', 'lib'):
            path = self.root / 'local-releases/old' / name
            path.mkdir(parents=True)
            plan = copy.deepcopy(self.plan)
            plan['paths'] = [{'path': str(path), 'kind': 'old_release'}]
            self.assertTrue(cleanup.Audit(plan)['paths'][0]['eligible'])
        self.plan['paths'] = [{'path': str(self.target.parent), 'kind': 'old_release'}]
        with self.assertRaises(ValueError):
            cleanup.Audit(self.plan)

    def test_changes_after_audit_are_skipped(self):
        audit = cleanup.Audit(self.plan)
        (self.target / 'object.o').write_bytes(b'change')
        result = cleanup.Apply(audit)
        self.assertEqual(result['paths'][0]['status'], 'skipped')
        self.assertTrue(self.target.exists())
        audit = cleanup.Audit(self.plan)
        (self.target / 'new.o').write_bytes(b'new')
        self.assertEqual(cleanup.Apply(audit)['paths'][0]['status'], 'skipped')

    def test_active_process_at_audit_or_apply_prevents_deletion(self):
        refs = {str(self.target): [{'pid': 77, 'source': 'maps'}]}
        self.refs.side_effect = lambda paths: refs
        audit = cleanup.Audit(self.plan)
        self.assertFalse(audit['paths'][0]['eligible'])
        self.assertEqual(cleanup.Apply(audit)['paths'][0]['status'], 'skipped')
        self.refs.side_effect = lambda paths: {str(path): [] for path in paths}
        audit = cleanup.Audit(self.plan)
        self.refs.side_effect = lambda paths: refs
        self.assertEqual(cleanup.Apply(audit)['paths'][0]['status'], 'skipped')

    def test_backup_and_audit_changes_are_rejected(self):
        audit = cleanup.Audit(self.plan)
        changed = copy.deepcopy(audit)
        changed['paths'][0]['snapshot']['bytes'] = 999
        with self.assertRaises(ValueError):
            cleanup.Apply(changed)
        self.backup.write_text('{"changed":true}')
        with self.assertRaises(ValueError):
            cleanup.Apply(audit)
        self.plan['backup_complete'] = False
        with self.assertRaises(ValueError):
            cleanup.Apply(cleanup.Audit(self.plan))

    def test_large_files_are_hashed_and_changed_files_are_detected(self):
        big = self.target / 'big.o'
        with big.open('wb') as output:
            output.truncate(1024 * 1024 + 1)
        audit = cleanup.Audit(self.plan)
        self.assertEqual(audit['paths'][0]['snapshot']['content_hash'], 'sha256')
        with big.open('r+b') as output:
            output.write(b'changed')
        self.assertEqual(cleanup.Apply(audit)['paths'][0]['status'], 'skipped')

    def test_apply_reads_contents_once_and_does_not_repeat_before_removal(self):
        audit = cleanup.Audit(self.plan)
        original = cleanup.FileHash
        with mock.patch.object(cleanup, 'FileHash', wraps=original) as hashed:
            self.assertTrue(cleanup.Apply(audit)['ok'])
        self.assertEqual([call.args[0] for call in hashed.call_args_list], [self.backup, self.target/'object.o'])

    def test_same_size_content_change_is_detected_when_timestamps_match(self):
        audit = cleanup.Audit(self.plan)
        (self.target/'object.o').write_bytes(b'change')
        # Model coarse filesystem timestamps: the metadata digest can match,
        # but the content digest must still prevent removal.
        current = cleanup.Snapshot(self.target)
        audit['paths'][0]['snapshot']['metadata_sha256'] = current['metadata_sha256']
        audit['audit_sha256'] = cleanup.Digest({k:v for k,v in audit.items() if k != 'audit_sha256'})
        self.assertEqual(cleanup.Apply(audit)['paths'][0]['status'], 'skipped')
        self.assertTrue(self.target.exists())

    def test_write_with_restored_size_and_mtime_is_detected(self):
        member = self.target / 'object.o'
        info = member.stat()
        audit = cleanup.Audit(self.plan)
        time.sleep(0.01)
        member.write_bytes(b'change')
        os.utime(member, ns=(info.st_atime_ns, info.st_mtime_ns))
        self.assertEqual(cleanup.Apply(audit)['paths'][0]['status'], 'skipped')
        self.assertTrue(member.exists())

    def test_old_audit_without_metadata_hash_still_works(self):
        audit = cleanup.Audit(self.plan)
        audit['paths'][0]['snapshot'].pop('metadata_sha256')
        audit['audit_sha256'] = cleanup.Digest({k:v for k,v in audit.items() if k != 'audit_sha256'})
        self.assertTrue(cleanup.Apply(audit)['ok'])

    def test_proc_scanner_checks_all_sources_without_logging_secrets(self):
        proc = self.root / 'proc'
        process = proc / '123'
        (process / 'fd').mkdir(parents=True)
        (process / 'exe').symlink_to(self.target / 'program')
        (process / 'cwd').symlink_to(self.target, target_is_directory=True)
        (process / 'fd/4').symlink_to(self.target / 'object.o')
        (process / 'maps').write_text('1-2 r-xp 0 0:0 0 ' + str(self.target / 'lib.so') + '\n')
        (process / 'cmdline').write_bytes(b'python\0--secret=do-not-log\0--data=' + str(self.target).encode() + b'\0')
        original = self.refs.side_effect
        self.refs.side_effect = None
        # Access the actual function saved before mock installation.
        result = REAL_REFERENCES([self.target], proc)
        self.assertEqual({row['source'] for row in result[str(self.target)]}, {'exe', 'cwd', 'fd', 'maps', 'cmdline'})
        self.assertNotIn('do-not-log', json.dumps(result))
        self.refs.side_effect = original

    def test_missing_roots_and_candidates_are_idempotent_without_backup(self):
        absent = self.root.parent / 'chain-absent'
        plan = {'schema': 1, 'managed_roots': [str(absent)], 'protected': [str(absent / 'current')],
                'paths': [{'path': str(absent / 'old/build'), 'kind': 'build'}]}
        with mock.patch.object(cleanup, 'RootAllowed', return_value=True):
            audit = cleanup.Audit(plan)
            self.assertEqual(audit['paths'][0]['snapshot']['state'], 'absent')
            self.assertEqual(cleanup.Apply(audit)['paths'][0]['status'], 'already_absent')
        self.refs.assert_not_called()

    def test_package_cache_requires_exact_location_and_regular_archives(self):
        package = self.root / 'tools/vdf/packages'
        package.mkdir(parents=True)
        (package / 'old.tar.gz').write_bytes(b'archive')
        self.plan['paths'] = [{'path': str(package), 'kind': 'package_cache'}]
        audit = cleanup.Audit(self.plan)
        link = package / 'link.tar.gz'
        link.symlink_to(self.backup)
        with self.assertRaises(ValueError):
            cleanup.Apply(audit)
        link.unlink()
        directory = package / 'nested.tar.gz'
        directory.mkdir()
        with self.assertRaises(ValueError):
            cleanup.Audit(self.plan)
        directory.rmdir()
        self.assertTrue(cleanup.Apply(cleanup.Audit(self.plan))['ok'])
        self.plan['paths'][0]['path'] = str(self.root / 'arbitrary/packages')
        with self.assertRaises(ValueError):
            cleanup.Audit(self.plan)


REAL_REFERENCES = cleanup.References
REAL_ROOT_ALLOWED = cleanup.RootAllowed

if __name__ == '__main__':
    unittest.main()

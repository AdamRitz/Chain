"""Run the Bash entry point against offline controller fixtures."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


ENTRYPOINT = Path(__file__).resolve().parents[1] / 'run_work_100_v2.sh'


@unittest.skipUnless(os.name == 'posix' and shutil.which('bash'), 'Linux Bash entry point')
class WorkEntrypointTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        base = Path(self.temporary.name)
        self.root, self.profile = base / 'work root', base / 'profile root'
        scripts = self.root / 'controller-tools' / 'ansible' / 'scripts'
        scripts.mkdir(parents=True)
        self.profile.mkdir()
        self.record = base / 'invoked.json'
        self.environment = dict(os.environ, CHAIN_WORK_ROOT=str(self.root),
            CHAIN_WORK_PROFILE=str(self.profile), CHAIN_WORK_RELEASE='work-group16-f9f6de8',
            CHAIN_WORK_PYTHON=sys.executable, CHAIN_WORK_ANSIBLE='/bin/true',
            CHAIN_SSH_PASSWORD='offline-fixture', WORK_TEST_RECORD=str(self.record))
        self.environment.pop('CHAIN_WORK_RATES', None)
        self.environment.pop('CHAIN_WORK_DURATION', None)
        self.Save(self.root / 'work-parameters.json', {'confirmed_by_user': True,
            'work_iterations': 3000000, 'work_groups': 4, 'work_group_size': 16,
            'work_election_version': 2})
        self.Save(self.profile / 'plan.json', {'nodes': [{'id': str(n)} for n in range(100)],
                                              'injectors': [0, 1, 2, 3]})
        (scripts / 'cluster_quick.py').write_text(
            'import json, os, pathlib, sys\n'
            'pathlib.Path(os.environ["WORK_TEST_RECORD"]).write_text(json.dumps(sys.argv[1:]))\n')

    def Save(self, path, value):
        path.write_text(json.dumps(value))

    def Run(self, mode, overrides=None):
        environment = dict(self.environment, **(overrides or {}))
        return subprocess.run(['bash', str(ENTRYPOINT), mode, 'offline-check'],
            env=environment, text=True, capture_output=True, timeout=20)

    def test_prepare_preserves_parameters_and_quoted_paths(self):
        result = self.Run('prepare')
        self.assertEqual(result.returncode, 0, result.stderr)
        args = json.loads(self.record.read_text())
        self.assertEqual(args[0], 'prepare')
        for option, value in [('--plan', self.profile / 'plan.json'),
                ('--output', self.root / 'prepared' / 'offline-check'),
                ('--work-iterations', '3000000'), ('--work-groups', '4'),
                ('--work-group-size', '16'), ('--work-election-version', '2'),
                ('--duration', '70'), ('--warmup', '2'), ('--drain-seconds', '5')]:
            self.assertEqual(args[args.index(option) + 1], str(value))
        self.assertEqual(args[args.index('--rates') + 1:args.index('--duration')], ['10000', '11000'])

    def test_rate_and_duration_overrides_are_separate_arguments(self):
        result = self.Run('prepare', {'CHAIN_WORK_RATES': ' 9000  10000\t12000 ',
                                      'CHAIN_WORK_DURATION': '64.5'})
        self.assertEqual(result.returncode, 0, result.stderr)
        args = json.loads(self.record.read_text())
        self.assertEqual(args[args.index('--rates') + 1:args.index('--duration')],
                         ['9000', '10000', '12000'])
        self.assertEqual(args[args.index('--duration') + 1], '64.5')

    def test_invalid_rates_or_duration_stop_before_dispatch(self):
        overrides = ([{'CHAIN_WORK_RATES': value} for value in
                      [' ', '0', '-1', '10000 10000', '1.5', '1;true', '10000001',
                       ' '.join(str(n) for n in range(1, 22))]] +
                     [{'CHAIN_WORK_DURATION': value} for value in
                      ['0', '0.09', '3601', 'nan', 'inf', 'abc']] +
                     [{'CHAIN_WORK_RATES': '10000000', 'CHAIN_WORK_DURATION': '70'}])
        for override in overrides:
            with self.subTest(override=override):
                result = self.Run('prepare', override)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn('CHAIN_WORK_RATES requires', result.stderr)
                self.assertFalse(self.record.exists())

    def test_invalid_directory_or_release_stops_before_dispatch(self):
        for override in [{'CHAIN_WORK_ROOT': 'relative'}, {'CHAIN_WORK_ROOT': '/'},
                {'CHAIN_WORK_ROOT': '/tmp/../other'}, {'CHAIN_WORK_PROFILE': 'relative'},
                {'CHAIN_WORK_RELEASE': '../other'}, {'CHAIN_WORK_RELEASE': 'bad/name'}]:
            with self.subTest(override=override):
                result = self.Run('prepare', override)
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertFalse(self.record.exists())

    def test_wrong_iterations_stop_before_dispatch(self):
        path = self.root / 'work-parameters.json'
        value = json.loads(path.read_text())
        value['work_iterations'] = 65536
        self.Save(path, value)
        result = self.Run('prepare')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('confirmed Work T=3000000', result.stderr)
        self.assertFalse(self.record.exists())

    def test_test_mode_uses_selected_release_package_and_sender(self):
        history = self.root / 'history-v2-001'
        history.mkdir()
        parameters = json.loads((self.root / 'work-parameters.json').read_text())
        self.Save(history / 'genesis.json', {'vdf': parameters})
        self.Save(history / 'snapshot.json', {'genesis': str(history / 'genesis.json'),
            'proof_version': 2, 'work_groups': 4, 'work_group_size': 16})
        self.Save(self.root / 'build-completed.json', {'ok': True})
        self.Save(self.root / 'package.json', {'sha256': 'a' * 64})
        release = self.environment['CHAIN_WORK_RELEASE']
        package = self.root / (release + '.tar.gz')
        package.write_bytes(b'offline package fixture')
        stage = self.root / 'controller-tools' / 'ansible' / 'scripts' / 'stage_release.py'
        stage.write_text('import pathlib, sys\n'
            'p = pathlib.Path(sys.argv[sys.argv.index("--archive") + 1])\n'
            'assert p.is_file()\n')
        self.Save(self.profile / 'connection-env.json', {})
        (self.profile / 'sync-clock.sh').write_text('#!/bin/bash\nexit 0\n')
        result = self.Run('test')
        self.assertEqual(result.returncode, 0, result.stderr)
        args = json.loads(self.record.read_text())
        self.assertEqual(args[0], 'test')
        for option, value in [('--release-id', release), ('--package', package),
                ('--sender', self.root / 'controller' / release / 'bin' / 'sender'),
                ('--work-snapshot', history / 'snapshot.json')]:
            self.assertEqual(args[args.index(option) + 1], str(value))


if __name__ == '__main__':
    unittest.main()

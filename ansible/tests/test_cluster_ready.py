"""Readiness command and per-host failure reporting; no servers are contacted."""
import json
from pathlib import Path
import sys
import tempfile
import time
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'scripts'))
import cluster_ready as ready


class ReadyTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        inventory = self.root/'inventory.json'
        inventory.write_text('{}')
        self.config = {'clock_inventory': str(inventory), 'dataset': '/missing/dataset.bin'}
        self.output = self.root/'result'

    def test_check_does_not_need_dataset_or_cleanup_plan(self):
        command, variables = ready.Command(self.config, 'check', self.output)
        self.assertFalse(variables['chain_ready_cleanup'])
        self.assertEqual(variables['chain_ready_minimum_free_bytes'], 19515981824)
        self.assertEqual(command[command.index('--forks')+1], '32')
        self.assertNotIn('--limit', command)

    def test_two_hour_space_check_includes_all_transactions(self):
        _, variables = ready.Command(self.config, 'check', self.output, duration=7200)
        self.assertEqual(variables['chain_ready_minimum_free_bytes'], 37947981824)

    def test_clean_requires_explicit_plan_and_supports_host_backup_files(self):
        with self.assertRaisesRegex(ValueError, 'explicit cleanup plan'):
            ready.Command(self.config, 'clean', self.output)
        self.assertFalse(self.output.exists())
        self.config.update(cleanup_plan='/plan.json', cleanup_backup_record_files={'node001':'/backup.json'})
        command, variables = ready.Command(self.config, 'clean', self.output, duration=600, limit='node001')
        self.assertTrue(variables['chain_ready_cleanup'])
        self.assertEqual(variables['chain_cleanup_backup_record_files'], {'node001':'/backup.json'})
        self.assertEqual(command[-2:], ['--limit', 'node001'])
        self.assertEqual(variables['chain_ready_minimum_free_bytes'], 10000*602*512+2**30)

    def test_invalid_configuration_does_not_create_results(self):
        for changed in ({'clock_inventory': '/absent/inventory'}, {'database_bytes_per_tx': 0}):
            with self.subTest(changed=changed), self.assertRaises(ValueError):
                ready.Command(dict(self.config, **changed), 'check', self.output)
            self.assertFalse(self.output.exists())

    def Record(self, host, connected=True, free=30*2**30, cleanup=None):
        directory = self.output/host
        directory.mkdir()
        (directory/'connection.json').write_text(json.dumps({'host':host, 'connected':connected}))
        if connected:
            (directory/'space.json').write_text(json.dumps({'capacity':{'free_bytes':free}}))
        if cleanup is not None:
            variables = json.loads((self.output/'variables.json').read_text())
            directory = self.output/'cleanup'/host/variables['chain_cleanup_run_id']
            directory.mkdir(parents=True)
            (directory/'result.json').write_text(json.dumps(cleanup))

    def test_summary_reports_offline_and_insufficient_space(self):
        ready.Command(self.config, 'check', self.output)
        self.Record('node001')
        self.Record('node002', connected=False)
        self.Record('node003', free=1)
        result = ready.Summary(self.output, 2, time.monotonic())
        self.assertFalse(result['ok'])
        self.assertEqual(result['ready_nodes'], 1)
        self.assertEqual(result['failed_nodes'], ['node002', 'node003'])
        self.assertFalse(result['nodes_started'])

    def test_cleanup_failures_and_missing_cleanup_result_block_start(self):
        self.config['cleanup_plan'] = '/plan.json'
        ready.Command(self.config, 'clean', self.output)
        self.Record('node001', cleanup={'ok':True, 'paths':[{'status':'removed'},{'status':'already_absent'}]})
        self.Record('node002', cleanup={'ok':False, 'paths':[{'status':'skipped'}]})
        self.Record('node003')
        result = ready.Summary(self.output, 0, time.monotonic())
        self.assertFalse(result['ok'])
        self.assertEqual(result['failed_nodes'], ['node002','node003'])
        self.assertEqual(result['rows'][0]['removed'], 1)

    def test_no_hosts_or_ansible_failure_cannot_report_success(self):
        ready.Command(self.config, 'check', self.output)
        self.assertFalse(ready.Summary(self.output, 0, time.monotonic())['ok'])
        self.Record('node001')
        self.assertFalse(ready.Summary(self.output, 2, time.monotonic())['ok'])
        self.assertTrue(ready.Summary(self.output, 0, time.monotonic())['ok'])


if __name__ == '__main__':
    unittest.main()

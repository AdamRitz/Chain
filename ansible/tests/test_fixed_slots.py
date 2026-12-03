import hashlib
import json
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]/'scripts'))
from cluster_benchmark import ResolveFixedSchedule, ValidateRuntimeSettings, RuntimeSettingsError, ProcessGuardSeconds
from test_funding import FixedNetworkId
from fixed_slots_test import Arguments
from cluster_quick import RequiredTransactions


class FixedSlotsTest(unittest.TestCase):
    def test_ten_minute_entry_keeps_work_parameters_and_reuses_material(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            values = {'genesis': {'vdf': {'epoch_blocks': 160}},
                'snapshot': {'height': 10401, 'genesis': str(root/'genesis.json')},
                'package': {'package': str(root/'release.tar.gz'), 'sha256': 'a'*64},
                'matrix': {'nodes': 100},
                'settings': {'work-deferred-start-round': 66, 'work-verify-threads': 1}}
            for name, value in values.items():
                (root/(name+'.json')).write_text(json.dumps(value))
            config = {'matrix': str(root/'matrix.json'), 'package_manifest': str(root/'package.json'),
                'work_snapshot': str(root/'snapshot.json'), 'release_id': 'fixed-test',
                'sender': '/bin/sender', 'dataset': '/data/transactions.bin',
                'dataset_genesis': '/data/accounts.json', 'dataset_manifest': '/data/dataset.json'}
            original = ['test', '--node-settings', str(root/'settings.json'), '--duration', '300',
                        '--consensus-timeout', '180', '--batch', '128', '--staged']
            with patch('fixed_slots_test.cluster_matrix.QuickArguments', return_value=list(original)):
                command = Arguments(config, 'test', root/'run')
            self.assertEqual(command[command.index('--duration')+1], '600')
            self.assertNotIn('--staged', command)
            self.assertIn('--test-funding', command)
            settings = json.loads(Path(command[command.index('--node-settings')+1]).read_text())
            self.assertEqual(settings['work-fixed-start-round'], 65)
            self.assertEqual(settings['work-fixed-start-slot'], 'auto')
            self.assertEqual(settings['work-deferred-start-round'], 66)
            self.assertEqual(settings['committee-tx-relay'], 0)
            self.assertEqual(json.loads((root/'settings.json').read_text()), values['settings'])
            with patch('fixed_slots_test.cluster_matrix.QuickArguments', return_value=list(original)):
                batched = Arguments({**config, 'batch': 1024}, 'test', root/'batched', duration=1800)
            self.assertEqual(batched[batched.index('--batch')+1], '1024')
            self.assertEqual(batched[batched.index('--duration')+1], '1800')
            self.assertEqual(command[command.index('--batch')+1], '1000')
            self.assertEqual(float(command[command.index('--send-window-ms')+1]), 50)
            with patch('fixed_slots_test.cluster_matrix.QuickArguments', return_value=list(original)):
                hour = Arguments(config, 'test', root/'hour', duration=3600)
            self.assertEqual(hour[hour.index('--duration')+1], '3600')
            self.assertEqual(hour[hour.index('--read-buffer-mib')+1], '4096')
            self.assertEqual(hour[hour.index('--read-prefill-mib')+1], '4096')
            self.assertEqual(hour[hour.index('--drain-seconds')+1], '120')
            with patch('fixed_slots_test.cluster_matrix.QuickArguments', return_value=list(original)):
                two_hours = Arguments(config, 'test', root/'two-hours', duration=7200)
            self.assertEqual(two_hours[two_hours.index('--duration')+1], '7200')
            with patch('fixed_slots_test.cluster_matrix.QuickArguments', return_value=list(original)):
                timed = Arguments({**config, 'batch_ms': 100}, 'test', root/'timed', rate=12000)
            self.assertEqual(timed[timed.index('--batch')+1], '1200')
            self.assertEqual(float(timed[timed.index('--send-window-ms')+1]), 50)
            with patch('fixed_slots_test.cluster_matrix.QuickArguments', return_value=list(original)):
                uniform = Arguments({**config, 'send_window_ms': 0}, 'test', root/'uniform')
            self.assertEqual(float(uniform[uniform.index('--send-window-ms')+1]), 0)
            for invalid in (-1, 101, True, '50', float('nan'), float('inf')):
                with self.assertRaisesRegex(ValueError, 'send_window_ms'):
                    Arguments({**config, 'send_window_ms': invalid}, 'prepare', root/'bad-window')
            for invalid in (True, 0, 10001, 1.5):
                with self.assertRaisesRegex(ValueError, 'Batch'):
                    Arguments({**config, 'batch': invalid}, 'test', root/'invalid')
            values['snapshot']['height'] = 10402
            (root/'snapshot.json').write_text(json.dumps(values['snapshot']))
            with patch('fixed_slots_test.cluster_matrix.QuickArguments', return_value=list(original)):
                with self.assertRaisesRegex(ValueError, 'complete old round'):
                    Arguments(config, 'prepare', root/'rejected')

    def test_reused_plan_gets_one_fresh_shared_activation(self):
        context = {'node_settings': {'work-fixed-start-round': 65, 'work-fixed-start-slot': 'auto'},
                   'snapshot': {'height': 10401}}
        genesis = {'vdf': {'work_election': True, 'epoch_blocks': 160, 'slot_ms': 200}}
        first = ResolveFixedSchedule(context, genesis, now_ms=200000)
        second = ResolveFixedSchedule(context, genesis, now_ms=400000)
        self.assertEqual(first['node_settings']['work-fixed-start-slot'], 1150)
        self.assertEqual(second['node_settings']['work-fixed-start-slot'], 2150)
        self.assertEqual(context['node_settings']['work-fixed-start-slot'], 'auto')
        context['snapshot']['height'] += 1
        with self.assertRaises(ValueError):
            ResolveFixedSchedule(context, genesis, now_ms=200000)

    def test_hour_process_guard_includes_prefill_warmup_delivery_and_drain(self):
        context = {'rate': 10000, 'warmup': 2, 'duration': 3600, 'drain_seconds': 120,
                   'readiness_timeout': 300, 'consensus_timeout': 240}
        self.assertEqual(ProcessGuardSeconds(context), 4897)
        self.assertEqual(ProcessGuardSeconds({**context, 'duration': 600}), 3600)
        self.assertEqual(ProcessGuardSeconds({**context, 'duration': 7200}), 8497)
        self.assertEqual(ProcessGuardSeconds({**context, 'duration':7200, 'readiness_timeout':180}), 8377)
        self.assertEqual(RequiredTransactions(10000, 2, 7200), 72020000)

    def test_network_identity_binds_round_and_slot(self):
        base = '12'*32
        settings = {'work-fixed-start-round': 65, 'work-fixed-start-slot': 12345}
        expected = hashlib.blake2b(b'Chain/FixedSlotNetwork/v1'+bytes.fromhex(base)+
                                  struct.pack('<QQ', 65, 12345), digest_size=32).hexdigest()
        self.assertEqual(FixedNetworkId(base, settings), expected)
        self.assertEqual(FixedNetworkId(base), base)
        self.assertNotEqual(FixedNetworkId(base, {**settings, 'work-fixed-start-slot': 12346}), expected)

    def test_old_binary_and_wal_are_rejected_before_load(self):
        settings = {'work-fixed-start-round': 65, 'work-fixed-start-slot': 12345}
        row = {'vdf': {'work_fixed_start_round': 65, 'work_fixed_start_slot': 12345}, 'db_wal_enabled': False}
        ValidateRuntimeSettings(settings, [row])
        with self.assertRaises(RuntimeSettingsError):
            ValidateRuntimeSettings(settings, [{**row, 'db_wal_enabled': True}])
        with self.assertRaises(RuntimeSettingsError):
            ValidateRuntimeSettings(settings, [{'vdf': {}}])


if __name__ == '__main__':
    unittest.main()

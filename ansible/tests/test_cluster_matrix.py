"""Thread/network comparisons preserve committee behavior, history and measurements."""
import json
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'scripts'))
import cluster_matrix as matrix
import cluster_quick as quick
from cluster_plan import Graph
from cluster_benchmark import ValidateRuntimeSettings
from stage_release import Digest


class MatrixTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.nodes = [{'id': f'node{i:03}', 'host': f'192.0.2.{i + 1}'} for i in range(100)]
        self.config = self.root / 'matrix'
        self.value = matrix.Prepare(self.nodes, self.config)

    def test_all_fifteen_cases_and_fixed_committee_policy(self):
        self.assertEqual(len(self.value['cases']), 15)
        for name in self.value['cases']:
            _, case, plan, settings = matrix.LoadCase(self.config / 'matrix.json', name)
            options = matrix.Read(settings)
            self.assertEqual(options['committee-tx-relay'], 0)
            self.assertEqual(options['tx-postprocess-threads'], 1)
            self.assertEqual(options['compute-threads'], 2)
            self.assertEqual(options['work-verify-threads'], matrix.THREADS[case['thread']])
            self.assertEqual(matrix.Read(plan)['graph']['min_degree'], case['degree'])
        self.assertEqual(self.value['cases']['A-N0']['plan'], self.value['cases']['C-N1']['plan'])

    def test_deferred_upgrade_reuses_original_genesis_and_fixes_runtime_round(self):
        root = self.root / 'deferred'
        prepared = matrix.Prepare(self.nodes, root, deferred_start_round=66)
        self.assertEqual(prepared['consensus'], matrix.CONSENSUS)
        _, _, _, settings = matrix.LoadCase(root / 'matrix.json', 'B-N0')
        self.assertEqual(matrix.Read(settings)['work-deferred-start-round'], 66)
        row = {'vdf': {'epoch': 65, 'work_election_version': 2, 'work_deferred_start_round': 66}}
        ValidateRuntimeSettings({'work-deferred-start-round': 66}, [row])
        row['vdf'].update(epoch=66, work_election_version=3)
        ValidateRuntimeSettings({'work-deferred-start-round': 66}, [row])
        row['vdf']['work_deferred_start_round'] = 67
        with self.assertRaises(ValueError):
            ValidateRuntimeSettings({'work-deferred-start-round': 66}, [row])
        with self.assertRaises(ValueError):
            matrix.Prepare(self.nodes, self.root / 'invalid', deferred_start_round=0)

    def test_increasing_degree_preserves_every_old_connection(self):
        for count in (100, 1000, 1024):
            graphs = [Graph(count, degree, 1, 'nested-v1') for degree in (8, 12, 16)]
            self.assertEqual(graphs[0], Graph(count, 8, 1))
            for a, b, c in zip(*graphs):
                self.assertTrue(a < b < c)
                self.assertEqual((len(a), len(b), len(c)), (8, 12, 16))

    def test_changed_settings_rejected_even_with_updated_checksum(self):
        path = self.config / 'B-N0.json'
        value = matrix.Read(path)
        value['committee-tx-relay'] = 1
        quick.Save(path, value)
        self.value['cases']['B-N0']['settings_sha256'] = Digest(path)
        quick.Save(self.config / 'matrix.json', self.value)
        with self.assertRaises(ValueError):
            matrix.LoadCase(self.config / 'matrix.json', 'B-N0')

    def Snapshot(self):
        genesis = self.root / 'genesis.json'
        # Values from the retained 100-node genesis, independent of the
        # comparison defaults so changing a default cannot hide incompatibility.
        quick.Save(genesis, {'vdf': {
            'work_iterations': 3000000, 'work_groups': 4, 'work_group_size': 16,
            'work_proof_version': 2, 'work_election_version': 2, 'slot_ms': 200,
            'consecutive_blocks': 32, 'epoch_blocks': 160, 'producer_timeout_slots': 2}})
        snapshot = self.root / 'snapshot.json'
        quick.Save(snapshot, {'height': 10401, 'genesis': str(genesis)})
        return snapshot

    def Arguments(self, phase='screen', case='B-N3'):
        return matrix.Parser().parse_args(['run', '--matrix', str(self.config / 'matrix.json'),
            '--case', case, '--phase', phase, '--output', str(self.root / 'result'),
            '--release-id', 'threads-test', '--package', str(self.root / 'package.tar.gz'),
            '--package-sha256', 'a' * 64, '--work-snapshot', str(self.Snapshot()),
            '--sender', str(self.root / 'sender'), '--dataset', str(self.root / 'transactions.bin'),
            '--dataset-genesis', str(self.root / 'accounts.json'),
            '--dataset-manifest', str(self.root / 'dataset.json')])

    def test_runner_reuses_inputs_and_measures_seventy_or_three_hundred_seconds(self):
        for phase, seconds in (('screen', 70), ('final', 300)):
            args = self.Arguments(phase)
            parsed = quick.Parser().parse_args(matrix.QuickArguments(args))
            self.assertEqual(parsed.duration, seconds)
            self.assertTrue(parsed.staged and parsed.ingress_exclude_committee)
            self.assertEqual(parsed.committee_tx_relay, 0)
            self.assertEqual(parsed.work_snapshot, args.work_snapshot)
            self.assertEqual(parsed.dataset, args.dataset)
            self.assertEqual(parsed.node_settings.name, 'B-N3.json')
            self.assertEqual(parsed.early_stop_windows, 2)

    def test_different_work_difficulty_or_short_history_is_rejected(self):
        args = self.Arguments()
        genesis = self.root / 'genesis.json'
        value = matrix.Read(genesis)
        value['vdf']['work_iterations'] = 65536
        quick.Save(genesis, value)
        with self.assertRaises(ValueError):
            matrix.QuickArguments(args)
        snapshot = self.Snapshot()
        value = matrix.Read(snapshot)
        value['height'] = 100
        quick.Save(snapshot, value)
        with self.assertRaises(ValueError):
            matrix.QuickArguments(args)

    def test_retained_two_slot_timeout_is_required(self):
        path = self.Snapshot()
        matrix.CheckSnapshot(path)
        genesis = self.root / 'genesis.json'
        value = matrix.Read(genesis)
        value['vdf']['producer_timeout_slots'] = 8
        quick.Save(genesis, value)
        with self.assertRaises(ValueError):
            matrix.CheckSnapshot(path)

    def test_under_ten_thousand_or_short_or_backlogged_cannot_pass(self):
        args = self.Arguments('final')
        directory = args.output / 'benchmark'
        directory.mkdir(parents=True)
        valid = {'drained': True, 'unresolved_samples': 0, 'early_stop': None,
                 'common_commit_tps': 10001, 'p50_ms': 700, 'sustainable': True, 'measurement_seconds': 299.8}
        for changes in ({'common_commit_tps': 9999}, {'measurement_seconds': 70},
                        {'early_stop': {'reason': 'low_tps'}}, {'sustainable': False}, {'p50_ms': 1001}):
            quick.Save(directory / 'result.json', {'ok': True, 'metrics': {**valid, **changes}})
            self.assertFalse(matrix.Result(args, 0)['five_minutes_passed'])
        quick.Save(directory / 'result.json', {'ok': True, 'metrics': valid})
        self.assertTrue(matrix.Result(args, 0)['five_minutes_passed'])
        self.assertFalse(matrix.Result(args, 1)['five_minutes_passed'])

    def test_live_settings_reject_old_binary_or_changed_policy(self):
        for thread in matrix.THREADS:
            settings = matrix.Settings(thread, 'N1')
            row = {'shared_compute': True, 'compute_threads': 2,
                   'work_verify_separate': thread != 'A',
                   'work_verify_pool': {'threads': matrix.THREADS[thread] or 2},
                   'tx_postprocess_threads': 1, 'committee_tx_relay': False, 'tx_push_peers': 4}
            ValidateRuntimeSettings(settings, [row])
            for changed in ({'committee_tx_relay': True}, {'tx_push_peers': 3},
                            {'tx_postprocess_threads': 0}, {'work_verify_pool': {}}):
                with self.assertRaises(ValueError):
                    ValidateRuntimeSettings(settings, [{**row, **changed}])


if __name__ == '__main__':
    unittest.main()

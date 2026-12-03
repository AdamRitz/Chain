"""Deterministic tests for benchmark sampling and five-minute metric accumulation."""
import threading
from types import SimpleNamespace
import unittest
from unittest.mock import patch

from Experiments import CheckSamples, LoadMetrics, NodeResources


def Stats(raw_us, cpu=0, reorgs=0, network=0, **changes):
    return {'clock': {'raw_us': raw_us}, 'process_cpu_seconds': cpu,
            'reorganizations': reorgs, 'network_bytes': network,
            'network_sent_bytes': network * 2, 'process_write_bytes': network * 3,
            'db_write_ms': network / 10, 'resident_bytes': 1000,
            'invalid': 0, 'rejected': 0, 'max_reorg_depth': 0,
            'pool': 2, 'pending': 3, 'pending_tx_verify': 1,
            'pending_block_verify': 4, 'pending_metadata': 5, **changes}


class FakeClient:
    def __init__(self, resolved):
        self.resolved, self.requests = resolved, []

    def Query(self, kind, payload):
        if kind != 31 or len(payload) % 32 or len(payload) > 128 * 32:
            raise AssertionError('Invalid sample query')
        indices = [int.from_bytes(payload[start:start + 32], 'little')
                   for start in range(0, len(payload), 32)]
        self.requests.append(indices)
        return [self.resolved(index) for index in indices]


class FakeCluster:
    def __init__(self, *resolved):
        self.clients = [FakeClient(function) for function in resolved]
        self.offline = set()

    def All(self, function):
        return [function(index) for index in range(len(self.clients))]


def Samples(count):
    return SimpleNamespace(samples=[{'hash': index.to_bytes(32, 'little').hex(), 'included_at': None}
                                    for index in range(count)], sample_cursor=0, lock=threading.Lock())


class ExperimentMetricsTest(unittest.TestCase):
    def test_confirmation_uses_commit_time_instead_of_delayed_query(self):
        cluster = FakeCluster(lambda index: {'height': 2, 'block': 'same', 'committed_at_us': 1_000_200_000},
                              lambda index: {'height': 2, 'block': 'same', 'committed_at_us': 1_000_700_000})
        cluster.commit_clock_offsets_us = [100_000, 200_000]
        load = Samples(1)
        load.started, load.started_wall_us = 10, 1_000_000_000
        load.samples[0]['sent_at'] = 10
        with patch('Experiments.time.perf_counter', return_value=20):
            self.assertEqual(CheckSamples(cluster, load), 1)
        sample = load.samples[0]
        self.assertEqual(sample['included_at'], 10.5)
        self.assertEqual(sample['observed_at'], 20)
        self.assertEqual(sample['confirmation_time_source'], 'node_commit')
        self.assertEqual(sample['block'], {'height': 2, 'block': 'same'})

    def test_missing_commit_time_keeps_explicit_query_measurement(self):
        cluster = FakeCluster(lambda index: {'block': 'same', 'committed_at_us': 1_000_200_000},
                              lambda index: {'block': 'same'})
        load = Samples(1)
        load.started, load.started_wall_us = 10, 1_000_000_000
        load.samples[0]['sent_at'] = 10
        with patch('Experiments.time.perf_counter', return_value=20):
            self.assertEqual(CheckSamples(cluster, load), 1)
        self.assertEqual(load.samples[0]['included_at'], 20)
        self.assertEqual(load.samples[0]['confirmation_time_source'], 'rpc_observed')

    def test_old_commit_time_is_recorded_as_invalid_and_never_clipped(self):
        cluster = FakeCluster(lambda index: {'block': 'same', 'committed_at_us': 999_000_000})
        load = Samples(1)
        load.started, load.started_wall_us = 10, 1_000_000_000
        load.samples[0]['sent_at'] = 10
        with patch('Experiments.time.perf_counter', return_value=20):
            self.assertEqual(CheckSamples(cluster, load), 1)
        self.assertEqual(load.samples[0]['included_at'], 20)
        self.assertEqual(load.samples[0]['node_committed_at_us'], [999_000_000])
        self.assertEqual(load.samples[0]['confirmation_time_source'], 'rpc_observed_invalid_commit_time')

    def test_pool_statistics_use_deltas_and_shared_work_is_not_counted_twice(self):
        tracker = NodeResources()
        for seconds in (1, 3):
            pool = {'threads': 2, 'transaction': {'tasks': seconds * 4, 'wait_ms': seconds * 8,
                                                'run_ms': seconds * 10, 'pending': seconds}}
            tracker.Add(seconds, Stats(seconds * 1_000_000, cpu=seconds,
                compute_pool=pool, work_verify_pool=pool, work_verify_separate=False))
        pools = tracker.Summary('one')['execution_pools']
        self.assertEqual(pools['work_verify_pool'], {'shared_with': 'compute_pool'})
        self.assertEqual(pools['compute_pool']['queues']['transaction']['tasks'], {'delta': 8, 'per_second': 4})
        self.assertEqual(pools['compute_pool']['queues']['transaction']['run_ms']['per_second'], 10)
        self.assertEqual(pools['compute_pool']['peak_pending']['transaction'], 3)
        self.assertIsNone(pools['tx_postprocess_pool']['queues']['block']['run_ms']['delta'])

    def test_cached_statistics_use_node_time(self):
        tracker = NodeResources()
        first = Stats(10_000_000, cpu=10, reorgs=20, network=100)
        tracker.Add(2, first)
        for seconds in (3, 4, 5, 6):
            tracker.Add(seconds, first)
        tracker.Add(7, Stats(12_000_000, cpu=13, reorgs=23, network=700))
        result = tracker.Summary('one')
        self.assertEqual(result['cpu_core_equivalents'], 1.5)
        self.assertEqual(result['received_bytes_per_second'], 300)
        self.assertEqual(result['statistics_seconds'], 2)
        self.assertEqual(result['statistics_intervals'], 1)
        self.assertEqual(result['measurement_reorganizations'], 3)
        self.assertEqual(result['statistics_time_sources'], ['node_raw_us'])

    def test_process_restart_excludes_counter_reset_interval(self):
        tracker = NodeResources()
        for seconds, cpu, reorgs in [(1, 10, 100), (2, 12, 103), (3, 1, 0), (4, 3, 2)]:
            tracker.Add(seconds, Stats(seconds * 1_000_000, cpu=cpu, reorgs=reorgs))
        result = tracker.Summary('one')
        self.assertEqual(result['cpu_core_equivalents'], 2)
        self.assertEqual(result['statistics_seconds'], 2)
        self.assertEqual(result['measurement_reorganizations'], 5)
        self.assertEqual(result['statistics_resets'], 1)

    def test_legacy_statistics_use_controller_time(self):
        tracker = NodeResources()
        for seconds, cpu in [(2, 10), (6, 12)]:
            row = Stats(0, cpu=cpu)
            del row['clock']
            tracker.Add(seconds, row)
        result = tracker.Summary('legacy')
        self.assertEqual(result['cpu_core_equivalents'], .5)
        self.assertEqual(result['statistics_time_sources'], ['controller'])

    def test_missing_resource_counter_is_not_reported_as_zero(self):
        tracker = NodeResources()
        for seconds in (1, 2):
            row = Stats(seconds * 1_000_000, cpu=seconds)
            del row['process_write_bytes']
            tracker.Add(seconds, row)
        self.assertIsNone(tracker.Summary('one')['process_write_bytes_per_second'])

    def test_clock_step_does_not_create_negative_rates(self):
        tracker = NodeResources()
        for elapsed, raw, cpu in [(1, 10, 10), (2, 9, 11), (3, 10, 12)]:
            tracker.Add(elapsed, Stats(raw * 1_000_000, cpu=cpu))
        self.assertEqual(tracker.Summary('one')['cpu_core_equivalents'], 1)

    def test_measurement_delta_excludes_warmup_and_drain(self):
        metrics = LoadMetrics(2, 300, ['one', 'two'])
        for seconds, count in [(1, 50), (2, 100), (302, 107), (303, 200)]:
            metrics.Add({'seconds': seconds, 'sent': seconds * 10,
                         'common': {'transactions': seconds * 10 - 1},
                         'nodes': [Stats(seconds * 1_000_000, cpu=seconds, reorgs=count),
                                   Stats(seconds * 1_000_000, cpu=seconds, reorgs=count + 10)]})
        self.assertEqual(len(metrics.measured), 2)
        self.assertEqual(sum(node.reorganizations for node in metrics.nodes), 14)
        self.assertEqual(metrics.reorganizations_sum, 410)
        self.assertEqual(metrics.measured[0]['backlog'], 10)
        self.assertEqual(metrics.measured[0]['tx_backlog'], 6)

    def test_full_statistics_are_not_retained_in_memory(self):
        metrics = LoadMetrics(0, 300, ['one'])
        row = Stats(1_000_000, large_detail='x' * 100_000)
        metrics.Add({'seconds': 1, 'sent': 1, 'common': {'transactions': 0}, 'nodes': [row]})
        self.assertNotIn('nodes', metrics.measured[0])
        self.assertNotIn('large_detail', metrics.nodes[0].previous)
        self.assertNotIn('large_detail', metrics.measured[0])

    def test_unresolved_first_page_does_not_starve_later_samples(self):
        cluster = FakeCluster(lambda index: None if index < 128 else {'block': 'same'})
        load = Samples(300)
        self.assertEqual(CheckSamples(cluster, load), 0)
        self.assertEqual(CheckSamples(cluster, load), 128)
        self.assertEqual(CheckSamples(cluster, load), 44)
        self.assertEqual(sum(sample['included_at'] is not None for sample in load.samples), 172)
        self.assertEqual(cluster.clients[0].requests[1], list(range(128, 256)))

    def test_flush_visits_every_pending_sample_even_when_first_page_unresolved(self):
        cluster = FakeCluster(lambda index: None if index < 128 else {'block': 'same'})
        load = Samples(400)
        self.assertEqual(CheckSamples(cluster, load, flush=True), 272)
        self.assertEqual(len(cluster.clients[0].requests), 4)
        self.assertEqual(sorted(index for page in cluster.clients[0].requests for index in page), list(range(400)))

    def test_confirmation_requires_every_node_to_match(self):
        cluster = FakeCluster(lambda index: 'a', lambda index: 'a' if index == 0 else 'b')
        load = Samples(2)
        self.assertEqual(CheckSamples(cluster, load, flush=True), 1)
        self.assertIsNone(load.samples[1]['included_at'])

    def test_offline_or_empty_samples_do_not_query(self):
        cluster = FakeCluster(lambda index: 'a')
        self.assertEqual(CheckSamples(cluster, Samples(0), flush=True), 0)
        cluster.offline.add(0)
        self.assertEqual(CheckSamples(cluster, Samples(300), flush=True), 0)
        self.assertEqual(cluster.clients[0].requests, [])

    def test_new_samples_after_cursor_wrap_are_queried(self):
        cluster = FakeCluster(lambda index: 'same')
        load = Samples(1)
        self.assertEqual(CheckSamples(cluster, load), 1)
        load.samples.extend(Samples(3).samples[1:])
        self.assertEqual(CheckSamples(cluster, load), 2)

    def test_confirmed_history_is_not_scanned_on_every_poll(self):
        class CountingSamples(list):
            reads = 0
            def __getitem__(self, index):
                self.reads += 1
                return super().__getitem__(index)
        load = Samples(100000)
        for sample in load.samples:
            sample['included_at'] = 1
        load.samples = CountingSamples(load.samples)
        cluster = FakeCluster(lambda index: 'same')
        self.assertEqual(CheckSamples(cluster, load), 0)
        load.samples.reads = 0
        load.samples.extend(Samples(100001).samples[-1:])
        self.assertEqual(CheckSamples(cluster, load), 1)
        self.assertLessEqual(load.samples.reads, 2)
        CheckSamples(cluster, load)
        self.assertFalse(load.sample_pending)

    def test_unsent_samples_and_query_errors_remain_pending(self):
        load = Samples(2)
        load.samples[0]['sent_at'] = None
        cluster = FakeCluster(lambda index: 'same')
        with patch.object(cluster, 'All', side_effect=OSError('temporary query failure')):
            with self.assertRaises(OSError):
                CheckSamples(cluster, load)
        self.assertEqual(CheckSamples(cluster, load), 1)
        load.samples[0]['sent_at'] = 1
        self.assertEqual(CheckSamples(cluster, load), 1)


if __name__ == '__main__':
    unittest.main()

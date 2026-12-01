"""Keep ordinary transaction ingress fresh while querying a long fork."""
from pathlib import Path
import struct
import sys
from types import SimpleNamespace
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'scripts'))
import cluster_benchmark as benchmark
from TransactionIngress import OrdinaryIngress


class CommitteeRefreshTests(unittest.TestCase):
    def RunQuery(self, common_height, refresh=True):
        now = [0.0]
        keys = [f'{index + 1:064x}' for index in range(3)]
        nodes = [{'id': f'n{index}', 'neighbors': [f'n{other}' for other in range(3) if other != index]}
                 for index in range(3)]
        cluster = benchmark.SparseCluster.__new__(benchmark.SparseCluster)
        cluster.nodes, cluster.offline = nodes, set()
        cluster.last_stats, cluster.metrics_period = 0.0, 100.0
        ingress = OrdinaryIngress(nodes, ['n1'], clock=lambda: now[0])
        cluster.ordinary_ingress = ingress
        def Stats():
            member = keys[1] if now[0] >= 5 else keys[0]
            return [{'height': 1024, 'vdf': {'enabled': True, 'public_key': key,
                     'producers': [member], 'epoch': 1}} for key in keys]
        cluster.cached_stats = Stats()
        ingress.Update(cluster.cached_stats)
        queried = []
        def Query(index, kind, payload):
            self.assertEqual(kind, 29)
            now[0] += .4
            ingress.Targets()
            height, = struct.unpack('<Q', payload)
            queried.append(height)
            return {'height': height, 'transactions': height,
                    'hash': f'{height:064x}' if height <= common_height else keys[index]}
        cluster.clients = [SimpleNamespace(Query=lambda kind, payload, i=i: Query(i, kind, payload))
                           for i in range(3)]
        cluster.All = lambda function: [function(index) for index in range(3)]
        with mock.patch.object(benchmark.time, 'monotonic', side_effect=lambda: now[0]), \
                mock.patch.object(benchmark.ExistingCluster.Cluster, 'Stats', side_effect=Stats) as stats:
            if refresh:
                value = cluster.Common(cluster.cached_stats)
            else:
                value = benchmark.ExistingCluster.Cluster.Common(cluster, cluster.cached_stats)
            return value, stats.call_count, now[0], ingress, queried

    def test_long_fork_refreshes_committee_and_keeps_exact_common_block(self):
        value, calls, elapsed, ingress, queried = self.RunQuery(1020)
        self.assertEqual(value['height'], 1020)
        self.assertGreater(elapsed, 5)
        self.assertGreaterEqual(calls, 2)
        self.assertIn(1024, queried)
        self.assertNotIn(1, ingress.Targets())

    def test_original_query_reproduces_the_stale_committee_failure(self):
        with self.assertRaisesRegex(RuntimeError, 'Committee statistics are too old'):
            self.RunQuery(1020, refresh=False)

    def test_matching_heads_do_not_add_a_statistics_query(self):
        value, calls, _, _, _ = self.RunQuery(1024)
        self.assertEqual(value['height'], 1024)
        self.assertEqual(calls, 0)


if __name__ == '__main__':
    unittest.main()

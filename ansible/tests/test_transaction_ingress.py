"""Committee changes, stable account routing and ordinary-node retries."""
from pathlib import Path
import hashlib
import json
import struct
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'Test'))
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'scripts'))
from TransactionIngress import OrdinaryIngress
from Experiments import Load
from test_transaction_sender import AdmissionPeer


def Nodes(count=12):
    names = [f'n{index}' for index in range(count)]
    return [{'id': name, 'host': 'unused', 'port': index+10000,
             'neighbors': [peer for peer in names if peer != name]} for index, name in enumerate(names)]


def Rows(committee=range(5), following=(), frozen=False, count=12, epoch=1):
    keys = [f'{index+1:064x}' for index in range(count)]
    return [{'vdf': {'enabled': True, 'public_key': key, 'epoch': epoch,
                     'producers': [keys[index] for index in committee],
                     'next_producers': [keys[index] for index in following], 'election_frozen': frozen}}
            for key in keys]


class IngressTests(unittest.TestCase):
    def test_offline_prepare_exports_both_switches_and_keeps_compute_settings(self):
        import cluster_quick as quick
        from nacl.signing import SigningKey
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            keys = [SigningKey(bytes([value])*32) for value in (1, 2)]
            dataset = root/'tx.bin'
            body = bytes(keys[0].verify_key)+bytes(keys[1].verify_key)+struct.pack('<QQ', 1, 1)
            digest = hashlib.blake2b(body, digest_size=32).digest()
            dataset.write_bytes(body+digest+keys[0].sign(digest).signature)
            Path(str(dataset)+'.genesis.json').write_text(json.dumps({'base_fee': 0, 'accounts': [
                {'public_key': bytes(key.verify_key).hex(), 'balance': 1000} for key in keys]}))
            nodes = root/'nodes.json'
            nodes.write_text(json.dumps([{'id': f'n{i}', 'host': f'10.0.0.{i+1}'} for i in range(12)]))
            settings = root/'settings.json';settings.write_text(json.dumps({'compute-threads': 2, 'work-pause-while-producing': 1}))
            output = root/'prepare'
            args = quick.Parser().parse_args(['prepare', '--nodes', str(nodes), '--dataset', str(dataset),
                '--wallets', '2', '--rate', '1', '--warmup', '0', '--duration', '1', '--output', str(output),
                '--committee-tx-relay', '0', '--ingress-exclude-committee', '--node-settings', str(settings)])
            invoke = mock.Mock(side_effect=AssertionError('Offline preparation contacted servers'))
            self.assertEqual(quick.Execute(args, invoke), 0)
            invoke.assert_not_called()
            variables = json.loads((output/'variables.json').read_text())
            self.assertTrue(variables['chain_cluster_ingress_exclude_committee'])
            self.assertEqual(variables['chain_cluster_node_settings'],
                             {'committee-tx-relay': 0, 'compute-threads': 2, 'work-pause-while-producing': 1})
            plan = json.loads((output/'test-plan.json').read_text())
            self.assertTrue(plan['ingress_exclude_committee'])
            self.assertEqual(plan['committee_tx_relay'], 0)

    def test_100_and_1024_node_plans_keep_ordinary_propagation_connected(self):
        from cluster_plan import MakePlan
        for count in (100, 1024):
            nodes = [{'id': f'n{i}', 'host': f'10.20.{i//254}.{i%254+1}'} for i in range(count)]
            plan = MakePlan(nodes, 'ordinary-test', degree=8)
            router = OrdinaryIngress(plan['nodes'], plan['injectors'])
            for committee in (range(5), range(20, 25), (1, 17, 43, 77, 89)):
                router.Update(Rows(committee, count=count))
                self.assertTrue(set(router.Targets()).isdisjoint(committee))

    def test_rotation_avoids_current_and_frozen_next_and_preserves_other_targets(self):
        router = OrdinaryIngress(Nodes(), ['n0', 'n5', 'n6', 'n7'])
        router.Update(Rows())
        self.assertEqual(router.Targets(), (5, 6, 7, 8))
        router.Update(Rows(following=range(3, 8), frozen=False))
        self.assertEqual(router.Targets(), (5, 6, 7, 8))
        router.Update(Rows(following=range(3, 8), frozen=True))
        self.assertEqual(set(router.Targets()), {8, 9, 10, 11})
        router.Update(Rows(range(3, 8), epoch=2))
        self.assertEqual(set(router.Targets()), {8, 9, 10, 11})
        self.assertEqual(len(router.Describe()['history']), 3)

    def test_partial_statistics_sweep_excludes_both_observed_committees(self):
        rows = Rows()
        rows[-1] = Rows(range(1, 6), epoch=2)[-1]
        router = OrdinaryIngress(Nodes(), ['n0', 'n1', 'n2', 'n3'])
        router.Update(rows)
        self.assertTrue(set(router.Targets()).isdisjoint(range(6)))

    def test_stale_unknown_identity_and_no_ordinary_nodes_stop_submission(self):
        clock = [100]
        router = OrdinaryIngress(Nodes(), ['n5'], clock=lambda: clock[0])
        router.Update(Rows())
        clock[0] += 6
        with self.assertRaisesRegex(RuntimeError, 'too old'):
            router.Targets()
        rows = Rows();rows[0]['vdf']['producers'] = ['ff'*32]
        with self.assertRaisesRegex(ValueError, 'missing'):
            router.Update(rows)
        with self.assertRaisesRegex(RuntimeError, 'No ordinary'):
            OrdinaryIngress(Nodes(5), ['n0']).Update(Rows(count=5))

    def test_disconnected_ordinary_graph_rejected_before_sending(self):
        nodes = Nodes(8)
        for index, node in enumerate(nodes):
            node['neighbors'] = [f'n{(index-1)%8}', f'n{(index+1)%8}']
        router = OrdinaryIngress(nodes, ['n1'])
        with self.assertRaisesRegex(RuntimeError, 'disconnected'):
            router.Update(Rows((0, 2, 4, 6, 7), count=8))

    def test_failed_target_replaced_and_recovery_keeps_other_targets(self):
        clock = [100]
        router = OrdinaryIngress(Nodes(), ['n5', 'n6'], clock=lambda: clock[0])
        router.Update(Rows())
        router.Failed(5)
        self.assertEqual(router.Targets(), (7, 6))
        clock[0] += 5
        router.Update(Rows())
        self.assertEqual(router.Targets(), (7, 6))

    def test_repeated_rotations_keep_wallets_in_their_original_position(self):
        count = 100
        router = OrdinaryIngress(Nodes(count), ['n5', 'n6', 'n7', 'n8'])
        router.Update(Rows(count=count))
        previous = router.Targets()
        wallets = [index.to_bytes(32, 'little') for index in range(1024)]
        for replaced in (5, 6, 7, 8, 4, 5, 6, 7):
            committee = (0, 1, 2, 3, replaced)
            router.Update(Rows(committee, count=count))
            active = router.Targets()
            for position, old in enumerate(previous):
                if old not in committee:
                    self.assertEqual(active[position], old)
            owners = [active[int.from_bytes(wallet[:8], 'little') % len(active)] for wallet in wallets]
            self.assertEqual([owners.count(index) for index in active], [256]*4)
            previous = active

    def test_retry_uses_same_signed_bytes_and_counts_unique_transactions_once(self):
        router = OrdinaryIngress(Nodes(), ['n5', 'n6'])
        router.Update(Rows())
        def Fail(peer, connection, number):
            peer.Read(connection)
        with AdmissionPeer(Fail) as old, AdmissionPeer() as new, tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary)/'tx.bin'
            # Account 0 keeps position 0 when failed node 5 is replaced by node 7.
            record = bytes(32)+bytes(144)
            path.write_bytes(record*2)
            view = SimpleNamespace(nodes=Nodes(), offline=set(), select_ingress=router.Targets,
                                   failed_ingress=router.Failed, ingress_workers=2)
            view.nodes[5].update(host=old.host, port=old.port)
            view.nodes[7].update(host=new.host, port=new.port)
            load = Load(view, path, 100000, .00002, 'steady', 'shard', 100000, batch=2, parallel_ingress=True)
            load.Run()
            self.assertIsNone(load.error)
            self.assertEqual((load.sent, load.wire_transactions, load.retry_batches), (2, 2, 1))
            self.assertEqual(old.requests, new.requests)
            self.assertEqual(load.ingress_transactions, {'n7': 2})


if __name__ == '__main__':
    unittest.main()

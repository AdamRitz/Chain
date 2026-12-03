"""Check bounded statistics replies without launching blockchain nodes."""
import json
from pathlib import Path
import struct
import sys
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'scripts'))
import cluster_benchmark as benchmark

Cluster = benchmark.ExistingCluster
NODE = {'id': 'fixture', 'host': '127.0.0.1', 'port': 18089}


class ReplySocket:
    def __init__(self, kind, payload=b'', announced_size=None):
        size = len(payload) if announced_size is None else announced_size
        self.data = bytearray(struct.pack('<BI', kind, size) + payload)
        self.received = 0
        self.closed = False

    def recv(self, count):
        chunk = bytes(self.data[:min(count, 137)])
        del self.data[:len(chunk)]
        self.received += len(chunk)
        return chunk

    def setsockopt(self, *args):
        pass

    def settimeout(self, *args):
        pass

    def sendall(self, *args):
        pass

    def close(self):
        self.closed = True

    def __enter__(self):
        return self

    def __exit__(self, *args):
        self.close()


class StatsResponseTests(unittest.TestCase):
    def test_query_reconnects_once_after_cached_socket_eof(self):
        expired = ReplySocket(14)
        expired.data.clear()
        replacement = ReplySocket(14, b'{"failed": false}')
        client = Cluster.NodeClient(NODE)
        client.socket = expired
        self.addCleanup(client.Close)
        with mock.patch.object(Cluster.socket, 'create_connection', return_value=replacement) as connect:
            self.assertEqual(client.Query(13), {'failed': False})
        self.assertTrue(expired.closed)
        connect.assert_called_once()

    def test_query_reconnect_preserves_raw_head_response(self):
        expired = ReplySocket(20)
        expired.data.clear()
        replacement = ReplySocket(20, bytes(range(88)))
        client = Cluster.NodeClient(NODE)
        client.socket = expired
        self.addCleanup(client.Close)
        with mock.patch.object(Cluster.socket, 'create_connection', return_value=replacement):
            self.assertEqual(client.Query(19, b'\x01', raw=True), bytes(range(88)))

    def test_query_stops_after_replacement_connection_fails(self):
        expired, replacement = ReplySocket(14), ReplySocket(14)
        expired.data.clear()
        replacement.data.clear()
        client = Cluster.NodeClient(NODE)
        client.socket = expired
        with mock.patch.object(Cluster.socket, 'create_connection', return_value=replacement) as connect:
            with self.assertRaisesRegex(ConnectionError, 'Unexpected end of frame'):
                client.Query(13)
        connect.assert_called_once()
        self.assertTrue(replacement.closed)
        self.assertIsNone(client.socket)

    def test_invalid_cached_reply_is_not_retried(self):
        invalid = ReplySocket(14, announced_size=Cluster.MAX_STATS_RESPONSE_BYTES+1)
        client = Cluster.NodeClient(NODE)
        client.socket = invalid
        with mock.patch.object(Cluster.socket, 'create_connection') as connect:
            with self.assertRaisesRegex(ValueError, 'Invalid measurement response'):
                client.Query(13)
        connect.assert_not_called()
        self.assertTrue(invalid.closed)

    def StatsPayload(self, size):
        payload = json.dumps({'failed': False, 'vdf': 'x' * (size - 28)}).encode()
        self.assertEqual(len(payload), size)
        return payload

    def test_query_accepts_stats_above_old_limit_and_at_new_limit(self):
        for size in (20 * 1024, Cluster.MAX_STATS_RESPONSE_BYTES):
            with self.subTest(size=size):
                reply = ReplySocket(14, self.StatsPayload(size))
                client = Cluster.NodeClient(NODE)
                self.addCleanup(client.Close)
                with mock.patch.object(Cluster.socket, 'create_connection', return_value=reply):
                    stats = client.Query(13)
                self.assertIs(stats['failed'], False)
                self.assertEqual(reply.received, size + 5)

    def test_query_rejects_stats_above_limit_before_reading_body(self):
        reply = ReplySocket(14, announced_size=Cluster.MAX_STATS_RESPONSE_BYTES + 1)
        client = Cluster.NodeClient(NODE)
        with mock.patch.object(Cluster.socket, 'create_connection', return_value=reply):
            with self.assertRaisesRegex(ValueError, 'Invalid measurement response'):
                client.Query(13)
        self.assertEqual(reply.received, 5)
        self.assertTrue(reply.closed)
        self.assertIsNone(client.socket)

    def test_other_queries_keep_16k_limit(self):
        reply = ReplySocket(16, announced_size=16385)
        client = Cluster.NodeClient(NODE)
        with mock.patch.object(Cluster.socket, 'create_connection', return_value=reply):
            with self.assertRaisesRegex(ValueError, 'Invalid measurement response'):
                client.Query(15)
        self.assertEqual(reply.received, 5)
        self.assertTrue(reply.closed)

    def test_sample_positions_accept_large_heights_and_reject_oversize_frames(self):
        positions = [{'height': 2**64-1, 'block': 'a'*64, 'committed_at_us': 2**63-1}]*128
        payload = json.dumps(positions, separators=(',', ':')).encode()
        self.assertGreater(len(payload), 16384)
        reply = ReplySocket(32, payload)
        client = Cluster.NodeClient(NODE)
        self.addCleanup(client.Close)
        with mock.patch.object(Cluster.socket, 'create_connection', return_value=reply):
            self.assertEqual(client.Query(31, bytes(128*32)), positions)
        client.Close()
        reply = ReplySocket(32, announced_size=Cluster.MAX_POSITION_RESPONSE_BYTES+1)
        with mock.patch.object(Cluster.socket, 'create_connection', return_value=reply):
            with self.assertRaisesRegex(ValueError, 'Invalid measurement response'):
                client.Query(31, bytes(128*32))
        self.assertEqual(reply.received, 5)
        self.assertTrue(reply.closed)

    def test_state_query_accepts_funding_wallets_above_16k(self):
        state = {'state_hash': 'a'*64, 'transactions': 2916608,
                 'test_funding': {'enabled': True, 'chain_id': 'b'*64,
                     'start_height': 10403, 'interval_blocks': 160,
                     'amount': 1000000000, 'accounts': [f'{i:064x}' for i in range(1024)]}}
        payload = json.dumps(state).encode()
        self.assertGreater(len(payload), 16384)
        reply = ReplySocket(36, payload)
        client = Cluster.NodeClient(NODE)
        self.addCleanup(client.Close)
        with mock.patch.object(Cluster.socket, 'create_connection', return_value=reply):
            self.assertEqual(client.Query(35), state)
        self.assertEqual(reply.received, len(payload)+5)

    def test_state_query_rejects_oversize_or_wrong_type_before_body(self):
        for kind, size in ((36, Cluster.MAX_STATE_RESPONSE_BYTES+1), (14, 70000)):
            with self.subTest(kind=kind, size=size):
                reply = ReplySocket(kind, announced_size=size)
                client = Cluster.NodeClient(NODE)
                with mock.patch.object(Cluster.socket, 'create_connection', return_value=reply):
                    with self.assertRaisesRegex(ValueError, 'Invalid measurement response'):
                        client.Query(35)
                self.assertEqual(reply.received, 5)
                self.assertTrue(reply.closed)
                self.assertIsNone(client.socket)

    def test_readiness_accepts_large_stats(self):
        payload = self.StatsPayload(20 * 1024)
        reply = ReplySocket(14, payload)
        with mock.patch.object(benchmark.socket, 'create_connection', return_value=reply):
            stats = benchmark.ProbeReady(NODE, 5)
        self.assertIs(stats['failed'], False)
        self.assertEqual(reply.received, len(payload) + 5)
        self.assertTrue(reply.closed)

    def test_readiness_rejects_stats_above_limit_before_reading_body(self):
        reply = ReplySocket(14, announced_size=Cluster.MAX_STATS_RESPONSE_BYTES + 1)
        with mock.patch.object(benchmark.socket, 'create_connection', return_value=reply):
            with self.assertRaisesRegex(ValueError, 'Invalid node readiness response'):
                benchmark.ProbeReady(NODE, 5)
        self.assertEqual(reply.received, 5)
        self.assertTrue(reply.closed)


if __name__ == '__main__':
    unittest.main()

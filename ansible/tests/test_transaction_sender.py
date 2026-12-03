"""Admission replay, nonce continuity, pipelining and committee rotation over TCP."""
from pathlib import Path
import socket
import struct
import sys
import tempfile
import threading
import time
from types import SimpleNamespace
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'Test'))
from Experiments import Load
from NetworkTest import Frame, ReadAll
from TransactionSender import TransactionSender


def Transaction(nonce):
    return bytes(64)+struct.pack('<QQ', 1, nonce)+nonce.to_bytes(32, 'little')+bytes(64)


class AdmissionPeer:
    def __init__(self, handler=None):
        self.listener = socket.socket()
        self.listener.bind(('127.0.0.1', 0))
        self.listener.listen()
        self.listener.settimeout(.1)
        self.host, self.port = self.listener.getsockname()
        self.handler = handler or self.Accept
        self.stop = threading.Event()
        self.connections, self.threads, self.errors, self.requests = [], [], [], []
        self.seen = set()
        self.thread = threading.Thread(target=self.Run, daemon=True)

    def __enter__(self):
        self.thread.start()
        return self

    def __exit__(self, *args):
        self.stop.set()
        self.thread.join(2)
        for connection in self.connections:
            try:
                connection.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            connection.close()
        self.listener.close()
        for thread in self.threads:
            thread.join(2)
        if self.errors and not args[0]:
            raise AssertionError(self.errors)

    def Run(self):
        while not self.stop.is_set():
            try:
                connection, _ = self.listener.accept()
            except socket.timeout:
                continue
            connection.settimeout(2)
            self.connections.append(connection)
            thread = threading.Thread(target=self.Handle, args=(connection, len(self.connections)), daemon=True)
            self.threads.append(thread)
            thread.start()

    def Handle(self, connection, number):
        try:
            if ReadAll(connection, 1) != b'\x02':
                raise AssertionError('Unexpected handshake')
            self.handler(self, connection, number)
        except (OSError, ConnectionError):
            pass
        except Exception as error:
            self.errors.append(str(error))
        finally:
            connection.close()

    def Read(self, connection):
        kind, size = struct.unpack('<BI', ReadAll(connection, 5))
        if kind != 44 or not size or size % 176:
            raise AssertionError(f'Unexpected request: {kind}, {size}')
        payload = ReadAll(connection, size)
        self.requests.append(payload)
        return payload

    def Reply(self, connection, payload):
        statuses = bytearray()
        for offset in range(0, len(payload), 176):
            record = payload[offset:offset+176]
            statuses.append(1 if record in self.seen else 0)
            self.seen.add(record)
        connection.sendall(Frame(45, statuses))

    @staticmethod
    def Accept(peer, connection, number):
        while not peer.stop.is_set():
            peer.Reply(connection, peer.Read(connection))

    def Cluster(self):
        return SimpleNamespace(nodes=[{'id': 'node', 'host': self.host, 'port': self.port}], offline=set())


class SenderTests(unittest.TestCase):
    def test_four_pending_batches_replayed_after_silent_loss_and_lost_receipts(self):
        records = [Transaction(nonce) for nonce in range(1, 7)]
        first = []
        def Handler(peer, connection, number):
            if number == 1:
                # Accept three requests, lose nonce 2, then lose every response.
                # No replies until four frames arrive also checks real pipelining.
                first.extend(peer.Read(connection) for _ in range(4))
                peer.seen.update(record for record in first if record != records[1])
                return
            peer.Accept(peer, connection, number)
        with AdmissionPeer(Handler) as peer:
            sender = TransactionSender(peer.Cluster(), parallel=True, timeout=.5)
            try:
                for record in records:
                    sender.Submit({0: record})
                sender.Flush()
                stats = sender.Stats()
                self.assertEqual(first, records[:4])
                self.assertEqual(peer.seen, set(records))
                self.assertEqual((stats['submitted_transactions'], stats['acknowledged_transactions'], stats['pending_transactions']), (6, 6, 0))
                self.assertEqual((stats['accepted'], stats['known'], stats['retry_transactions']), (3, 3, 4))
                self.assertEqual(peer.requests[:8], records[:4]*2)
            finally:
                sender.Close()

    def test_partial_reply_replays_complete_request(self):
        record = Transaction(1)
        def Handler(peer, connection, number):
            if number == 1:
                peer.seen.add(peer.Read(connection))
                connection.sendall(b'\x2d\x01')
                return
            peer.Accept(peer, connection, number)
        with AdmissionPeer(Handler) as peer:
            sender = TransactionSender(peer.Cluster(), timeout=.5)
            try:
                sender.Submit({0: record})
                sender.Flush()
                self.assertEqual(peer.requests, [record, record])
                self.assertEqual(sender.Stats()['known'], 1)
            finally:
                sender.Close()

    def test_receipt_timeout_reconnects_and_replays(self):
        def Handler(peer, connection, number):
            if number == 1:
                peer.Read(connection)
                time.sleep(.15)
                return
            peer.Accept(peer, connection, number)
        with AdmissionPeer(Handler) as peer:
            sender = TransactionSender(peer.Cluster(), timeout=.05)
            try:
                sender.Submit({0: Transaction(1)})
                sender.Flush()
                self.assertEqual(sender.Stats()['transport_failures'], 1)
                self.assertEqual(sender.Stats()['pending_transactions'], 0)
            finally:
                sender.Close()

    def test_only_busy_transactions_are_retried(self):
        records = [Transaction(nonce) for nonce in (1, 2, 3)]
        def Handler(peer, connection, number):
            peer.Read(connection)
            connection.sendall(Frame(45, bytes([0, 1, 2])))
            peer.Accept(peer, connection, number)
        with AdmissionPeer(Handler) as peer:
            sender = TransactionSender(peer.Cluster())
            try:
                sender.Submit({0: b''.join(records)})
                sender.Flush()
                self.assertEqual(peer.requests, [b''.join(records), records[2]])
                stats = sender.Stats()
                self.assertEqual((stats['accepted'], stats['known'], stats['busy_responses']), (2, 1, 1))
                self.assertEqual((stats['retry_transactions'], stats['pending_transactions']), (1, 0))
            finally:
                sender.Close()

    def test_malformed_or_rejected_reply_fails_without_acknowledging(self):
        for response in (Frame(14, b'\x00'), Frame(45, b'\x00\x00'), Frame(45, b'\x03'), Frame(45, b'\x04'), Frame(45, b'\x05'), Frame(45, b'\xff')):
            with self.subTest(response=response):
                def Handler(peer, connection, number):
                    peer.Read(connection)
                    connection.sendall(response)
                with AdmissionPeer(Handler) as peer:
                    sender = TransactionSender(peer.Cluster())
                    try:
                        sender.Submit({0: Transaction(1)})
                        with self.assertRaises(ValueError):
                            sender.Flush()
                        self.assertEqual(sender.Stats().get('acknowledged_transactions', 0), 0)
                    finally:
                        sender.Close()

    def test_busy_and_transport_retries_are_bounded(self):
        def Busy(peer, connection, number):
            while True:
                payload = peer.Read(connection)
                connection.sendall(Frame(45, bytes([2])*(len(payload)//176)))
        with AdmissionPeer(Busy) as peer:
            sender = TransactionSender(peer.Cluster(), delivery_seconds=.05)
            try:
                sender.Submit({0: Transaction(1)})
                with self.assertRaisesRegex(RuntimeError, 'deadline exceeded'):
                    sender.Flush()
                self.assertEqual(sender.Stats()['pending_transactions'], 1)
            finally:
                sender.Close()
        with AdmissionPeer(lambda peer, connection, number: peer.Read(connection)) as peer:
            sender = TransactionSender(peer.Cluster())
            try:
                sender.Submit({0: Transaction(1)})
                with self.assertRaisesRegex(RuntimeError, 'delivery failed'):
                    sender.Flush()
                self.assertEqual(sender.Stats()['transport_failures'], 3)
            finally:
                sender.Close()

    def test_idle_connection_is_reopened_before_server_timeout(self):
        with AdmissionPeer() as peer:
            sender = TransactionSender(peer.Cluster())
            try:
                sender.Submit({0: Transaction(1)})
                sender.Flush()
                sender.connections[0].last_write = time.monotonic()-21
                sender.Submit({0: Transaction(2)})
                sender.Flush()
                self.assertEqual(sender.Stats()['idle_reconnects'], 1)
                self.assertEqual(sender.Stats()['connections'], 2)
            finally:
                sender.Close()

    def test_committee_rotation_replays_pending_only_to_new_ordinary_node(self):
        active, received = [0], threading.Event()
        def Unanswered(peer, connection, number):
            peer.Read(connection)
            received.set()
            ReadAll(connection, 1)
        with AdmissionPeer(Unanswered) as old, AdmissionPeer() as new:
            view = SimpleNamespace(nodes=[old.Cluster().nodes[0], new.Cluster().nodes[0]], offline=set(),
                                   select_ingress=lambda: tuple(active), failed_ingress=mock.Mock())
            sender = TransactionSender(view, parallel=True)
            try:
                sender.Submit({0: Transaction(1)})
                self.assertTrue(received.wait(1))
                active[:] = [1]
                sender.Submit({1: Transaction(2)})
                sender.Flush()
                self.assertEqual(old.requests, [Transaction(1)])
                self.assertEqual(new.requests, [Transaction(1), Transaction(2)])
                self.assertNotIn(0, sender.connections)
                view.failed_ingress.assert_not_called()
            finally:
                sender.Close()

    def test_load_stop_drains_and_keeps_original_sample_times(self):
        with AdmissionPeer() as peer, tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary)/'tx.bin'
            path.write_bytes(b''.join(Transaction(nonce) for nonce in range(1, 5)))
            load = Load(peer.Cluster(), path, 100000, .00004, 'steady', 'shard', 100000, batch=2)
            with mock.patch.object(load.stop, 'wait', side_effect=[False, True]):
                load.Run()
            self.assertIsNone(load.error)
            self.assertEqual((load.sent, load.wire_transactions), (2, 2))
            self.assertEqual(load.admission['acknowledged_transactions'], 2)
            self.assertEqual(load.admission['pending_transactions'], 0)
            self.assertEqual(len(load.samples), 2)
            self.assertLessEqual(load.samples[0]['sent_at'], load.finished)
            self.assertEqual([row['scheduled'] for row in load.samples], [load.started, load.started+.00001])


if __name__ == '__main__':
    unittest.main()

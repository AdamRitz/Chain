"""Admission replay, nonce continuity, pipelining and committee rotation over TCP."""
from pathlib import Path
from contextlib import ExitStack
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
from TransactionSender import PendingBatch, TransactionConnection, TransactionSender, SendRate, ValidateSendWindow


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
    def test_four_async_connections_send_batches_in_fifty_ms_every_hundred_ms(self):
        with ExitStack() as stack:
            peers = [stack.enter_context(AdmissionPeer()) for _ in range(4)]
            view = SimpleNamespace(nodes=[peer.Cluster().nodes[0] for peer in peers], offline=set())
            sender = TransactionSender(view, rate=20000, burst=1000)
            starts, completions = [], [[], [], []]
            try:
                base = time.perf_counter()+.1
                for batch in range(3):
                    start = base+batch*.1
                    starts.append(start)
                    packages = {index: b''.join(Transaction(batch*1000+index*250+n+1) for n in range(250))
                                for index in range(4)}
                    sender.Submit(packages, not_before=start, send_window=.05, released=True,
                        on_sent=lambda index, sent_at, batch=batch: completions[batch].append((index, sent_at)))
                sender.Flush()
                for start, completed in zip(starts, completions):
                    self.assertEqual(len(completed), 4)
                    for index, sent_at in completed:
                        self.assertGreaterEqual(sent_at, start+index*.0125)
                        self.assertLess(sent_at, start+.05)
                self.assertEqual(sender.Stats()['sent_transactions'], 3000)
                self.assertEqual(sum(len(payload)//176 for peer in peers for payload in peer.requests), 3000)
            finally:
                sender.Close()

    def test_load_records_completed_windows_and_keeps_absolute_batch_starts(self):
        with AdmissionPeer() as peer, tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary)/'tx.bin'
            path.write_bytes(b''.join(Transaction(nonce) for nonce in range(1, 3001)))
            load = Load(peer.Cluster(), path, 10000, .3, 'steady', 'shard', 100,
                        batch=1000, send_window_ms=50)
            submit = TransactionSender.Submit
            scheduled = []
            def Observe(sender, packages, **options):
                scheduled.append((options['not_before'], options['send_window'], options['interval'], sender.pacer.rate))
                return submit(sender, packages, **options)
            with mock.patch.object(TransactionSender, 'Submit', Observe):
                load.Run()
            self.assertIsNone(load.error)
            self.assertEqual(load.sent, 3000)
            self.assertEqual(load.admission['send_windows'], 3)
            self.assertEqual(load.admission['send_window_late_batches'], 0)
            self.assertEqual(load.admission['pending_transactions'], 0)
            self.assertEqual(len(scheduled), 3)
            for number, (start, window, interval, rate) in enumerate(scheduled):
                self.assertAlmostEqual(start-load.started, (number+1)*.1-.0001)
                self.assertAlmostEqual(window, .05)
                self.assertAlmostEqual(interval, .1 if number else .0999)
                self.assertEqual(rate, 20000)

    def test_send_window_validation(self):
        for value in (0, 50, 100):
            ValidateSendWindow(value, 10000, 1000)
        for value in (-1, 100.1, True, '50', float('nan'), float('inf')):
            with self.assertRaises(ValueError):
                ValidateSendWindow(value, 10000, 1000)

    def test_partial_busy_retry_uses_proportional_interval(self):
        class Socket:
            def recv(self, size): return Frame(45, bytes([0]*249+[2]))
            def close(self): pass
        sender = TransactionSender(SimpleNamespace(nodes=[{'id': 'node'}], offline=set()))
        stream = TransactionConnection(sender, 0)
        stream.index, stream.connection = 0, Socket()
        payload = b''.join(Transaction(i) for i in range(250))
        stream.pending.append(PendingBatch(payload, 200, .1, sent_at=99, released=True))
        try:
            with mock.patch('TransactionSender.time.perf_counter', return_value=100):
                stream.ReadReplies()
            self.assertEqual(stream.waiting[0].payload, Transaction(249))
            self.assertAlmostEqual(stream.waiting[0].interval, .1/250)
            self.assertAlmostEqual(stream.next_write, 100.002)
            self.assertTrue(stream.recovering)
        finally:
            stream.CloseSocket()
            stream.wake_read.close()
            stream.wake_write.close()

    def test_released_batch_does_not_wait_for_second_rate_limit(self):
        with AdmissionPeer() as peer:
            sender = TransactionSender(peer.Cluster())
            try:
                sender.Submit({0: Transaction(1)}, interval=1)
                sender.Flush()
                started = time.perf_counter()
                sender.Submit({0: Transaction(2)}, interval=1, released=True)
                sender.Flush()
                self.assertLess(time.perf_counter()-started, .3)
                self.assertEqual(sender.Stats()['sent_transactions'], 2)
            finally:
                sender.Close()

    def test_connection_timer_jitter_does_not_accumulate(self):
        clock, sent = [100.0], []
        class Socket:
            def send(self, data):
                sent.append(clock[0])
                return len(data)
            def close(self): pass
        sender = TransactionSender(SimpleNamespace(nodes=[], offline=set()))
        stream = TransactionConnection(sender, 0)
        stream.connection = Socket()
        stream.next_write = clock[0]
        try:
            with mock.patch('TransactionSender.time.perf_counter', side_effect=lambda: clock[0]):
                for nonce in range(20):
                    clock[0] = max(clock[0], stream.next_write)+.002
                    stream.Enqueue(PendingBatch(Transaction(nonce), 200, .0128))
                    stream.Write()
                    stream.pending.clear()
            self.assertAlmostEqual(sent[-1]-sent[0], 19*.0128, places=6)
        finally:
            stream.CloseSocket()
            stream.wake_read.close()
            stream.wake_write.close()

    def test_slow_partial_receipt_does_not_stop_other_connection(self):
        received, release, fast_done = threading.Event(), threading.Event(), threading.Event()
        def Slow(peer, connection, number):
            payload = peer.Read(connection)
            reply = Frame(45, bytes(len(payload)//176))
            connection.sendall(reply[:2])
            received.set()
            release.wait(2)
            connection.sendall(reply[2:])
            peer.Accept(peer, connection, number)
        def Fast(peer, connection, number):
            for _ in range(4):
                peer.Reply(connection, peer.Read(connection))
            fast_done.set()
            peer.Accept(peer, connection, number)
        with AdmissionPeer(Slow) as slow, AdmissionPeer(Fast) as fast:
            view = SimpleNamespace(nodes=[slow.Cluster().nodes[0], fast.Cluster().nodes[0]], offline=set())
            sender = TransactionSender(view, window=1)
            try:
                sender.Submit({0: Transaction(1)})
                self.assertTrue(received.wait(1))
                for nonce in range(2, 6):
                    sender.Submit({0: Transaction(nonce), 1: Transaction(nonce)})
                self.assertTrue(fast_done.wait(1), 'Healthy connection waited for the slow receipt')
                self.assertEqual(len(slow.requests), 1)
                self.assertFalse(release.is_set())
                release.set()
                sender.Flush()
                self.assertEqual(sender.Stats()['acknowledged_transactions'], 9)
            finally:
                release.set()
                sender.Close()

    def test_partial_receipt_does_not_block_next_request_on_same_connection(self):
        def Handler(peer, connection, number):
            first = peer.Read(connection)
            reply = Frame(45, bytes(len(first)//176))
            connection.sendall(reply[:2])
            second = peer.Read(connection)
            connection.sendall(reply[2:])
            peer.Reply(connection, second)
            peer.Accept(peer, connection, number)
        with AdmissionPeer(Handler) as peer:
            sender = TransactionSender(peer.Cluster(), window=2, timeout=.5)
            try:
                sender.Submit({0: Transaction(1)})
                sender.Submit({0: Transaction(2)}, interval=.01)
                sender.Flush()
                self.assertEqual(peer.requests, [Transaction(1), Transaction(2)])
                self.assertEqual(sender.Stats().get('transport_failures', 0), 0)
            finally:
                sender.Close()

    def test_recovery_keeps_rate_instead_of_flushing_a_burst(self):
        received, release = threading.Event(), threading.Event()
        arrivals = []
        def Handler(peer, connection, number):
            payload = peer.Read(connection)
            received.set()
            release.wait(2)
            peer.Reply(connection, payload)
            for _ in range(4):
                payload = peer.Read(connection)
                arrivals.append(time.monotonic())
                peer.Reply(connection, payload)
            peer.Accept(peer, connection, number)
        with AdmissionPeer(Handler) as peer:
            sender = TransactionSender(peer.Cluster(), window=1)
            try:
                for nonce in range(1, 6):
                    sender.Submit({0: Transaction(nonce)}, interval=.04)
                self.assertTrue(received.wait(1))
                time.sleep(.16)
                release.set()
                sender.Flush()
                self.assertEqual(len(arrivals), 4)
                self.assertTrue(all(b-a >= .025 for a, b in zip(arrivals, arrivals[1:])), arrivals)
                self.assertEqual(sender.Stats()['sent_transactions'], 5)
            finally:
                release.set()
                sender.Close()

    def test_unacknowledged_buffer_is_bounded_without_dropping_old_transactions(self):
        received, release = threading.Event(), threading.Event()
        def Handler(peer, connection, number):
            payload = peer.Read(connection)
            received.set()
            release.wait(2)
            peer.Reply(connection, payload)
            peer.Accept(peer, connection, number)
        with AdmissionPeer(Handler) as peer:
            sender = TransactionSender(peer.Cluster(), max_buffered_bytes=176)
            try:
                sender.Submit({0: Transaction(1)})
                self.assertTrue(received.wait(1))
                with self.assertRaises(BufferError):
                    sender.Submit({0: Transaction(2)})
                self.assertEqual(sender.Stats()['submitted_transactions'], 1)
                release.set()
                sender.Flush()
                self.assertEqual(peer.requests, [Transaction(1)])
            finally:
                release.set()
                sender.Close()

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
            sender = TransactionSender(peer.Cluster(), parallel=True, window=4, timeout=.5)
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

    def test_partial_write_and_retry_preserve_bytes_and_send_count(self):
        connect, notified = socket.create_connection, []
        class PartialSocket:
            def __init__(self, connection):
                self.connection, self.bytes, self.calls = connection, 0, 0
            def __getattr__(self, name): return getattr(self.connection, name)
            def send(self, data):
                self.calls += 1
                if self.bytes > 40:
                    raise ConnectionResetError('Interrupted request body')
                if self.calls % 2 == 0:
                    raise BlockingIOError()
                count = self.connection.send(data[:17])
                self.bytes += count
                return count
        def Connect(*args, **kwargs):
            connection = connect(*args, **kwargs)
            if not sockets:
                connection = PartialSocket(connection)
            sockets.append(connection)
            return connection
        sockets = []
        with AdmissionPeer() as peer:
            sender = TransactionSender(peer.Cluster())
            try:
                with mock.patch('TransactionSender.socket.create_connection', side_effect=Connect):
                    sender.Submit({0: Transaction(1)}, on_sent=lambda *args: notified.append(args))
                    sender.Flush()
                self.assertEqual(peer.requests, [Transaction(1)])
                self.assertEqual(len(notified), 1)
                stats = sender.Stats()
                self.assertEqual((stats['sent_transactions'], stats['acknowledged_transactions'], stats['retry_transactions']), (1, 1, 1))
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
                sender.streams[0].last_write = time.monotonic()-21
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
                self.assertEqual(sender.streams[0].index, 1)
                view.failed_ingress.assert_not_called()
            finally:
                sender.Close()

    def test_load_stop_drains_and_keeps_original_sample_times(self):
        with AdmissionPeer() as peer, tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary)/'tx.bin'
            path.write_bytes(b''.join(Transaction(nonce) for nonce in range(1, 5)))
            load = Load(peer.Cluster(), path, 100000, .00004, 'steady', 'shard', 100000, batch=2)
            with mock.patch.object(TransactionSender, 'WaitCapacity', side_effect=[True, False]):
                load.Run()
            self.assertIsNone(load.error)
            self.assertEqual((load.sent, load.wire_transactions), (2, 2))
            self.assertEqual(load.admission['acknowledged_transactions'], 2)
            self.assertEqual(load.admission['pending_transactions'], 0)
            self.assertEqual(len(load.samples), 2)
            self.assertLessEqual(load.samples[0]['sent_at'], load.finished)
            self.assertEqual([row['scheduled'] for row in load.samples], [load.started, load.started+.00001])

    def test_broadcast_counts_wallet_transactions_once_and_each_wire_copy(self):
        with AdmissionPeer() as first, AdmissionPeer() as second, tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary)/'tx.bin'
            path.write_bytes(Transaction(1)+Transaction(2))
            view = SimpleNamespace(nodes=[first.Cluster().nodes[0], second.Cluster().nodes[0]], offline=set())
            load = Load(view, path, 100000, .00002, 'steady', 'broadcast', 100000, batch=2)
            load.Run()
            self.assertIsNone(load.error)
            self.assertEqual((load.sent, load.wire_transactions), (2, 4))
            self.assertEqual(load.admission['acknowledged_transactions'], 4)
            self.assertEqual(first.requests, second.requests)
            self.assertTrue(all(row['sent_at'] is not None for row in load.samples))

    def test_global_rate_drops_time_debt_after_a_pause(self):
        clock = [100.0]
        with mock.patch('TransactionSender.time.perf_counter', side_effect=lambda: clock[0]):
            pacer = SendRate(10000, 1000)
            clock[0] += 30
            self.assertTrue(pacer.Take(1000))
            self.assertFalse(pacer.Take(1))
            self.assertAlmostEqual(pacer.Delay(1000), .1)
            clock[0] += .1
            self.assertTrue(pacer.Take(1000))

    def test_global_rate_accounts_for_timer_jitter_without_cumulative_slowdown(self):
        clock, sent = [100.0], []
        with mock.patch('TransactionSender.time.perf_counter', side_effect=lambda: clock[0]):
            pacer = SendRate(10000, 1000)
            for _ in range(100):
                clock[0] += pacer.Delay(250)+.002
                self.assertTrue(pacer.Take(250))
                sent.append(clock[0])
            self.assertAlmostEqual(sent[-1]-sent[0], 99*.025, places=6)

    def test_connections_and_retries_share_one_send_rate(self):
        def BusyOnce(peer, connection, number):
            payload = peer.Read(connection)
            if number == 1:
                connection.sendall(Frame(45, bytes([2])*(len(payload)//176)))
            else:
                peer.Reply(connection, payload)
            peer.Accept(peer, connection, number)
        with AdmissionPeer(BusyOnce) as first, AdmissionPeer() as second:
            view = SimpleNamespace(nodes=[first.Cluster().nodes[0], second.Cluster().nodes[0]], offline=set())
            sender = TransactionSender(view, rate=200, burst=20)
            started = time.perf_counter()
            try:
                for begin in range(0, 100, 10):
                    payload = b''.join(Transaction(i) for i in range(begin+1, begin+11))
                    sender.Submit({0: payload, 1: payload})
                sender.Flush()
                elapsed = time.perf_counter()-started
                stats = sender.Stats()
                self.assertEqual(stats['sent_transactions'], 200)
                self.assertEqual(stats['attempted_transactions'], 210)
                self.assertGreaterEqual(elapsed, 1.04)
                self.assertLess(elapsed, 1.4)
                self.assertEqual(stats['pending_transactions'], 0)
            finally:
                sender.Close()


if __name__ == '__main__':
    unittest.main()

"""Process isolation, measurement updates and shutdown with real TCP receipts."""
import json
import multiprocessing
from pathlib import Path
import sys
import tempfile
import threading
import time
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[2]/'Test'))
from LoadProcess import ProcessLoad, RunLoad
from TransactionIngress import IngressStatisticsExpired
from test_transaction_sender import AdmissionPeer, Transaction


class LoadProcessTests(unittest.TestCase):
    def test_child_receives_batch_window_and_returns_its_counters(self):
        with AdmissionPeer() as peer, tempfile.TemporaryDirectory() as temporary:
            load = self.MakeLoad(peer, Path(temporary), 40, 100)
            load.send_window_ms = 20
            thread = self.Start(load)
            try:
                thread.join(5)
                self.assertFalse(thread.is_alive())
                self.assertIsNone(load.error)
                self.assertEqual(load.sent, 40)
                self.assertEqual(load.admission['send_windows'], 10)
                self.assertEqual(load.admission['acknowledged_transactions'], 40)
            finally:
                self.Finish(load, thread)

    def test_expired_committee_statistics_wait_before_measurement_and_resume(self):
        with AdmissionPeer() as peer, tempfile.TemporaryDirectory() as temporary:
            load = self.MakeLoad(peer, Path(temporary), 100, 100)
            expired = threading.Event()
            expired.set()
            def Targets():
                if expired.is_set():
                    raise IngressStatisticsExpired('Committee statistics are too old')
                return (0,)
            load.cluster.select_ingress = Targets
            thread = threading.Thread(target=load.Run)
            thread.start()
            try:
                time.sleep(.5)
                self.assertEqual(load.sent, 0)
                self.assertEqual(load.started, 0)
                self.assertTrue(thread.is_alive())
                self.assertIsNone(load.error)
                expired.clear()
                thread.join(6)
                self.assertFalse(thread.is_alive())
                self.assertIsNone(load.error)
                self.assertEqual(load.sent, 100)
                self.assertEqual(load.admission['acknowledged_transactions'], 100)
            finally:
                self.Finish(load, thread)

    def test_child_exit_during_control_update_keeps_final_statistics(self):
        class FakeProcess:
            exitcode = 0
            active = True
            def start(self): pass
            def is_alive(self): return self.active
            def join(self, *args): self.active = False
            def close(self): pass
        class Pipe:
            def send(self, value): raise BrokenPipeError('child already finished')
            def poll(self, *args): return True
            def recv(self):
                return {'started':0, 'started_wall_us':None, 'sent':0, 'wire_transactions':0,
                    'retry_batches':0, 'retry_transactions':0, 'ingress_transactions':{}, 'admission':{},
                    'sender_process':{}, 'file_read':{}, 'feed_finished':None,
                    'error':'missing.bin', 'samples':[], 'late_ms':[], 'refresh':0,
                    'failed_ingress':[], 'done':True, 'finished':1}
            def close(self): pass
        context = mock.Mock()
        context.Pipe.return_value = (Pipe(), Pipe())
        context.Process.return_value = FakeProcess()
        with AdmissionPeer() as peer, tempfile.TemporaryDirectory() as temporary:
            load = self.MakeLoad(peer, Path(temporary))
            with mock.patch('LoadProcess.multiprocessing.get_context', return_value=context):
                load.Run()
            self.assertEqual(load.error, 'missing.bin')
            self.assertTrue(load.process_done)
            context.Process.return_value.active = True
            context.Pipe.return_value[0].poll = lambda *args: False
            context.Pipe.return_value[0].send = lambda value: None
            clock = iter([100, 100, 131])
            with mock.patch('LoadProcess.multiprocessing.get_context', return_value=context), \
                 mock.patch('LoadProcess.time.perf_counter', side_effect=lambda: next(clock, 131)):
                unresponsive = self.MakeLoad(peer, Path(temporary))
                unresponsive.Run()
            self.assertIn('no statistics for 30 seconds', unresponsive.error)
            self.assertTrue(unresponsive.process_done)

    def test_full_statistics_pipe_keeps_receiving_stop_controls(self):
        # A large progress message blocks until the parent reads it. The stop
        # instruction must still reach Load while that write is blocked.
        sent, stopped = threading.Event(), threading.Event()
        class FakeLoad:
            def __init__(self, view, **options):
                self.lock, self.stop = threading.Lock(), threading.Event()
                self.samples, self.late_ms = [], []
                self.started = self.sent = self.wire_transactions = self.retry_batches = self.retry_transactions = 0
                self.ingress_transactions, self.admission = {}, {'large':bytes(2*1024*1024)}
                self.error = self.feed_finished = None
            def Run(self):
                self.started = time.perf_counter()
                if self.stop.wait(5):
                    stopped.set()
                self.finished = time.perf_counter()
            def FileStats(self): return {}
        class ObservedPipe:
            def __init__(self, pipe): self.pipe = pipe
            def poll(self, *args): return self.pipe.poll(*args)
            def recv(self): return self.pipe.recv()
            def close(self): self.pipe.close()
            def send(self, value):
                sent.set()
                self.pipe.send(value)
        parent, child = multiprocessing.Pipe()
        parent.send({'targets': [0], 'offline': [], 'refresh': 0})
        with mock.patch('LoadProcess.Load', FakeLoad):
            thread = threading.Thread(target=RunLoad, args=(ObservedPipe(child),
                {'nodes':[{'id':'node'}], 'count':1, 'sample_every':1}), daemon=True)
            thread.start()
            try:
                self.assertTrue(sent.wait(2))
                parent.send({'targets':[0], 'offline':[], 'stop':True, 'refresh':1})
                self.assertTrue(stopped.wait(1), 'Stop control was blocked by a full statistics pipe')
                while thread.is_alive():
                    if parent.poll(.1):
                        row = parent.recv()
                        if row['done']: break
                thread.join(2)
                self.assertFalse(thread.is_alive())
            finally:
                parent.close()
                thread.join(2)

    def MakeLoad(self, peer, root, count=200, rate=100):
        dataset = root/'transactions.bin'
        dataset.write_bytes(b''.join(Transaction(n) for n in range(1, count+1)))
        return ProcessLoad(peer.Cluster(), dataset, rate, count/rate, 'steady', 'shard', 20, batch=4)

    def Start(self, load):
        thread = threading.Thread(target=load.Run)
        thread.start()
        deadline = time.perf_counter()+10
        while not load.started and thread.is_alive() and time.perf_counter() < deadline:
            time.sleep(.01)
        self.assertTrue(load.started or load.error)
        return thread

    def Finish(self, load, thread):
        load.stop.set()
        thread.join(10)
        self.assertFalse(thread.is_alive())
        self.assertFalse(any(p.name == 'transaction-load' for p in multiprocessing.active_children()))

    def test_parent_json_processing_does_not_delay_transactions_and_samples_survive_updates(self):
        with AdmissionPeer() as peer, tempfile.TemporaryDirectory() as temporary:
            load = self.MakeLoad(peer, Path(temporary), 400, 200)
            thread = self.Start(load)
            try:
                fixture = [{'value': '0'*64, 'rows': list(range(200))}]*2000
                deadline = time.perf_counter()+.8
                while time.perf_counter() < deadline:
                    json.dumps(fixture)
                load.Refresh()
                self.assertGreater(load.sent, 100)
                self.assertTrue(load.samples)
                load.samples[0]['included_at'] = 123
                load.Refresh()
                self.assertEqual(load.samples[0]['included_at'], 123)
                thread.join(5)
                self.assertIsNone(load.error)
                self.assertEqual(load.sent, 400)
                self.assertEqual(load.admission['acknowledged_transactions'], 400)
                self.assertEqual(load.admission['pending_transactions'], 0)
                self.assertEqual(len(load.samples), 40)
                self.assertTrue(all(sample['sent_at'] is not None for sample in load.samples))
                self.assertLess(load.finished-load.started, 2.3)
            finally:
                self.Finish(load, thread)

    def test_stop_drains_every_submitted_transaction_and_keeps_statistics(self):
        with AdmissionPeer() as peer, tempfile.TemporaryDirectory() as temporary:
            load = self.MakeLoad(peer, Path(temporary), 2000, 500)
            thread = self.Start(load)
            try:
                time.sleep(.15)
                self.Finish(load, thread)
                self.assertIsNone(load.error)
                self.assertGreater(load.sent, 0)
                self.assertLess(load.sent, 2000)
                self.assertEqual(load.admission['submitted_transactions'], load.sent)
                self.assertEqual(load.admission['acknowledged_transactions'], load.sent)
                self.assertEqual(sum(len(body)//176 for body in peer.requests), load.sent)
            finally:
                self.Finish(load, thread)

    def test_ingress_failure_stops_and_retains_delivery_results(self):
        with AdmissionPeer() as peer, tempfile.TemporaryDirectory() as temporary:
            load = self.MakeLoad(peer, Path(temporary), 2000, 500)
            failed = threading.Event()
            def Targets():
                if failed.is_set():
                    raise RuntimeError('Committee information expired')
                return (0,)
            load.cluster.select_ingress = Targets
            thread = self.Start(load)
            try:
                time.sleep(.1)
                failed.set()
                thread.join(5)
                self.assertIn('Committee information expired', load.error)
                self.assertEqual(load.sent, load.admission['acknowledged_transactions'])
                self.assertGreater(load.sent, 0)
            finally:
                self.Finish(load, thread)

    def test_missing_dataset_reports_error_without_leaving_process(self):
        with AdmissionPeer() as peer, tempfile.TemporaryDirectory() as temporary:
            load = self.MakeLoad(peer, Path(temporary))
            load.dataset = Path(temporary)/'missing.bin'
            thread = threading.Thread(target=load.Run)
            thread.start()
            try:
                thread.join(15)
                self.assertFalse(thread.is_alive())
                self.assertTrue(load.error)
                self.assertIn('missing.bin', load.error)
                self.assertEqual(load.sent, 0)
            finally:
                self.Finish(load, thread)


if __name__ == '__main__':
    unittest.main()

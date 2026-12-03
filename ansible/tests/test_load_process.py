"""Process isolation, measurement updates and shutdown with real TCP receipts."""
import json
import multiprocessing
from pathlib import Path
import sys
import tempfile
import threading
import time
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2]/'Test'))
from LoadProcess import ProcessLoad
from test_transaction_sender import AdmissionPeer, Transaction


class LoadProcessTests(unittest.TestCase):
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
            thread = self.Start(load)
            try:
                thread.join(5)
                self.assertTrue(load.error)
                self.assertIn('missing.bin', load.error)
                self.assertEqual(load.sent, 0)
            finally:
                self.Finish(load, thread)


if __name__ == '__main__':
    unittest.main()

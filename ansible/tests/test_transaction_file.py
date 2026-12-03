"""File buffer boundaries, sequential data, cancellation and delayed reads."""
from pathlib import Path
import sys
import tempfile
import threading
import time
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2]/'Test'))
from TransactionFile import TransactionFile, ValidateReadOptions


class TransactionFileTests(unittest.TestCase):
    def test_cross_chunk_reads_preserve_bytes_and_enforce_allocated_memory_limit(self):
        with tempfile.TemporaryDirectory() as directory:
            data = b''.join(i.to_bytes(176, 'little') for i in range(303))
            path = Path(directory)/'transactions.bin'
            path.write_bytes(data)
            reader = TransactionFile(path, 3, 300, capacity=176*7, chunk_bytes=176*7)
            try:
                self.assertTrue(reader.Start())
                actual = b''.join(reader.Read(176*3) for _ in range(100))
                self.assertEqual(actual, data[3*176:])
                self.assertLessEqual(reader.Stats()['peak_buffer_bytes'], 176*7)
                self.assertEqual(reader.Stats()['consumed_bytes'], 300*176)
            finally:
                reader.Close()
            self.assertFalse(reader.thread.is_alive())

    def test_slow_read_does_not_hold_buffer_lock_or_block_sending_prefetched_data(self):
        blocked, release = threading.Event(), threading.Event()
        def Delay(offset, size):
            if offset == 176*8:
                blocked.set()
                release.wait(2)
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)/'transactions.bin'
            path.write_bytes(b''.join(i.to_bytes(176, 'little') for i in range(16)))
            reader = TransactionFile(path, 0, 16, capacity=176*8, chunk_bytes=176*4, read_hook=Delay)
            try:
                reader.Start()
                reader.Read(176*4)
                self.assertTrue(blocked.wait(1))
                started = time.perf_counter()
                self.assertEqual(reader.Read(176*4)[:176], (4).to_bytes(176, 'little'))
                self.assertEqual(reader.Stats()['consumed_bytes'], 176*8)
                self.assertLess(time.perf_counter()-started, .1)
                release.set()
                reader.Read(176*8)
            finally:
                release.set(); reader.Close()

    def test_missing_short_files_and_read_errors_propagate(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)/'transactions.bin'
            for contents in (None, bytes(176)):
                if contents is not None: path.write_bytes(contents)
                reader = TransactionFile(path, 0, 2)
                try:
                    with self.assertRaises((FileNotFoundError, ValueError)):
                        reader.Start()
                finally:
                    reader.Close()
            path.write_bytes(bytes(176*8))
            def Broken(offset, size): raise OSError('injected read failure')
            reader = TransactionFile(path, 0, 8, read_hook=Broken)
            try:
                with self.assertRaisesRegex(OSError, 'injected'):
                    reader.Start()
            finally:
                reader.Close()

    def test_cancel_releases_producer_waiting_for_capacity(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)/'transactions.bin'
            path.write_bytes(bytes(176*30))
            reader = TransactionFile(path, 0, 30, capacity=176*3)
            reader.Start()
            reader.Close()
            self.assertFalse(reader.thread.is_alive())
            self.assertEqual(reader.Stats()['allocated_bytes'], 0)

    def test_read_parameters_reject_invalid_or_oversized_values(self):
        ValidateReadOptions(4096, 4096)
        for capacity, prefill in [(0, 0), (4097, 10), (16, 32), (True, 1), (4, 0)]:
            with self.assertRaises(ValueError):
                ValidateReadOptions(capacity, prefill)


if __name__ == '__main__':
    unittest.main()

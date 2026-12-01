"""Process exit races must not stop cleanup or authorize signaling a different process."""
from pathlib import Path
import sys
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'Test'))
import ClusterWorker as worker


class ProcessIdentityTests(unittest.TestCase):
    def test_exited_process_with_empty_executable_is_stopped(self):
        record = {'pid': 123, 'created': 100, 'binary': sys.executable}
        for state in (worker.psutil.STATUS_ZOMBIE, worker.psutil.STATUS_DEAD):
            with self.subTest(state=state), mock.patch.object(worker.psutil, 'Process') as factory:
                process = factory.return_value
                process.create_time.return_value = 100
                process.exe.return_value = ''
                process.status.return_value = state
                self.assertIsNone(worker.FindProcess(record))

    def test_changed_live_executable_is_still_rejected(self):
        record = {'pid': 123, 'created': 100, 'binary': sys.executable}
        with mock.patch.object(worker.psutil, 'Process') as factory:
            process = factory.return_value
            process.create_time.return_value = 100
            process.status.return_value = worker.psutil.STATUS_RUNNING
            for executable in ('', str(Path(sys.executable).with_name('different-binary'))):
                process.exe.return_value = executable
                with self.assertRaisesRegex(RuntimeError, 'PID executable changed'):
                    worker.FindProcess(record)
            process.create_time.return_value = 200
            self.assertIsNone(worker.FindProcess(record))
            process.create_time.return_value = 100
            process.exe.return_value = sys.executable
            self.assertIs(worker.FindProcess(record), process)


if __name__ == '__main__':
    unittest.main()

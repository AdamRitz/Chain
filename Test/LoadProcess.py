"""Keep transaction pacing independent of query parsing and report encoding."""
import multiprocessing
import os
import queue
from pathlib import Path
from types import SimpleNamespace
import threading
import time

import psutil

from Experiments import Load


def RunLoad(pipe, options):
    targets, offline, refreshed = (), set(), time.perf_counter()
    failed = queue.SimpleQueue()

    def Targets():
        if time.perf_counter()-refreshed > 5:
            raise RuntimeError('Transaction ingress update expired')
        return targets

    view = SimpleNamespace(nodes=options.pop('nodes'), offline=offline,
                           select_ingress=Targets, failed_ingress=failed.put)
    initial = pipe.recv()
    targets, refreshed = tuple(initial['targets']), time.perf_counter()
    offline.update(initial['offline'])
    count, sample_every = options.pop('count'), options.pop('sample_every')
    load = Load(view, **options)
    load.count, load.every = count, sample_every
    if initial.get('stop'):
        load.stop.set()
    revision = initial.get('refresh', 0)
    thread = threading.Thread(target=load.Run, name='transaction-load', daemon=True)
    published = late_cursor = 0
    unsent = set()
    process = psutil.Process()
    cpu_start = sum(process.cpu_times()[:2])
    peak_memory = 0
    thread.start()
    try:
        next_update = 0
        while True:
            if pipe.poll(.02):
                message = pipe.recv()
                if message.get('refresh', 0) != revision:
                    revision = message['refresh']
                    next_update = 0
                if message.get('stop'):
                    load.stop.set()
                targets, refreshed = tuple(message['targets']), time.perf_counter()
                view.offline = frozenset(message['offline'])
            done = not thread.is_alive()
            now = time.perf_counter()
            if not done and now < next_update:
                continue
            next_update = now+.1
            with load.lock:
                updates = []
                for index in sorted(unsent | set(range(published, len(load.samples)))):
                    sample = load.samples[index]
                    updates.append((index, dict(sample)))
                    if sample['sent_at'] is None:
                        unsent.add(index)
                    else:
                        unsent.discard(index)
                published = len(load.samples)
                late = load.late_ms[late_cursor:]
                late_cursor = len(load.late_ms)
                progress = {name: getattr(load, name) for name in (
                    'started', 'sent', 'wire_transactions', 'retry_batches', 'retry_transactions',
                    'ingress_transactions', 'admission', 'error')}
                progress['started_wall_us'] = getattr(load, 'started_wall_us', None)
            peak_memory = max(peak_memory, process.memory_info().rss)
            failures = []
            while True:
                try: failures.append(failed.get_nowait())
                except queue.Empty: break
            progress.update(samples=updates, late_ms=late, failed_ingress=failures, done=done, refresh=revision,
                finished=getattr(load, 'finished', None),
                file_read=load.FileStats(), feed_finished=load.feed_finished,
                sender_process={'pid': os.getpid(), 'cpu_seconds': sum(process.cpu_times()[:2])-cpu_start,
                                'peak_resident_bytes': peak_memory})
            pipe.send(progress)
            if done:
                break
    except (EOFError, BrokenPipeError, OSError):
        load.stop.set()
    finally:
        load.stop.set()
        thread.join(35)
        pipe.close()


class ProcessLoad(Load):
    """The parent retains measurements; the child owns all transaction sockets."""
    def __init__(self, *args, **kwargs):
        super().__init__(*args, **kwargs)
        self.requested_refresh = self.received_refresh = 0
        self.process_done = False
        self.updated = threading.Event()
        self.sender_process = {}

    def Refresh(self):
        # Read counters after block queries so an older IPC snapshot cannot
        # make confirmed transactions appear ahead of sent transactions.
        with self.lock:
            self.requested_refresh += 1
            wanted = self.requested_refresh
        deadline = time.perf_counter()+5
        while True:
            with self.lock:
                if self.error:
                    raise RuntimeError(self.error)
                if self.received_refresh >= wanted or self.process_done:
                    return
            if time.perf_counter() >= deadline:
                raise TimeoutError('Transaction process statistics timed out')
            self.updated.wait(.02); self.updated.clear()

    def Run(self):
        context = multiprocessing.get_context('spawn')
        parent, child = context.Pipe()
        options = {name: getattr(self, name) for name in ('rate', 'pattern', 'ingress', 'batch',
                   'parallel_ingress', 'dataset_offset', 'read_buffer_mib', 'read_prefill_mib', 'read_hook')}
        options.update(nodes=self.cluster.nodes, dataset=str(Path(self.dataset).resolve()),
                       total_seconds=self.count/self.rate, sample_hz=self.rate/self.every,
                       count=self.count, sample_every=self.every)
        process = context.Process(target=RunLoad, args=(child, options), name='transaction-load')
        started = False
        last_targets = None
        try:
            process.start(); started = True
            child.close()
            last_targets, next_refresh, stopped_at = None, 0, None
            done = False
            while not done:
                now = time.perf_counter()
                selector = getattr(self.cluster, 'select_ingress', None)
                try:
                    targets = tuple(selector() if selector else range(len(self.cluster.nodes)))
                except Exception as error:
                    self.error = self.error or str(error)
                    self.stop.set()
                    targets = last_targets[0] if last_targets else ()
                offline = tuple(sorted(self.cluster.offline))
                current = (targets, offline, self.stop.is_set(), self.requested_refresh)
                if current != last_targets or now >= next_refresh:
                    parent.send({'targets': targets, 'offline': offline, 'stop': current[2], 'refresh': current[3]})
                    last_targets, next_refresh = current, now+.1
                if current[2] and stopped_at is None:
                    stopped_at = now
                if stopped_at is not None and now-stopped_at > 35:
                    raise TimeoutError('Transaction process did not finish delivery')
                if parent.poll(.02):
                    row = parent.recv()
                    with self.lock:
                        for key in ('started', 'started_wall_us', 'sent', 'wire_transactions', 'retry_batches',
                                    'retry_transactions', 'ingress_transactions', 'admission', 'sender_process', 'file_read', 'feed_finished'):
                            setattr(self, key, row[key])
                        self.error = self.error or row['error']
                        for index, sample in row['samples']:
                            if index == len(self.samples):
                                self.samples.append(sample)
                            else:
                                # Confirmation fields belong to the query process.
                                self.samples[index]['sent_at'] = sample['sent_at']
                        self.late_ms.extend(row['late_ms'])
                        self.received_refresh = row['refresh']
                    self.updated.set()
                    handler = getattr(self.cluster, 'failed_ingress', None)
                    if handler:
                        for index in row['failed_ingress']:
                            handler(index)
                    done = row['done']
                    if done:
                        self.finished = row['finished']
                elif not process.is_alive():
                    raise RuntimeError(f'Transaction process exited without final statistics ({process.exitcode})')
        except Exception as error:
            self.error = str(error)
        finally:
            if started:
                if process.is_alive():
                    try:
                        parent.send({'targets': last_targets[0] if last_targets else (),
                                     'offline': tuple(self.cluster.offline), 'stop': True})
                    except (OSError, BrokenPipeError):
                        pass
                process.join(35)
                if process.is_alive():
                    process.terminate(); process.join(5)
                    self.error = self.error or 'Transaction process did not stop'
                if process.exitcode:
                    self.error = self.error or f'Transaction process failed ({process.exitcode})'
                process.close()
            parent.close(); child.close()
            if not hasattr(self, 'finished'):
                self.finished = time.perf_counter()
            self.process_done = True
            self.updated.set()

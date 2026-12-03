"""Sequential file reads on a dedicated thread, with a bounded byte buffer."""
from collections import deque
from pathlib import Path
import threading
import time


RECORD_BYTES = 176


def ValidateReadOptions(buffer_mib, prefill_mib):
    if type(buffer_mib) is not int or not 1 <= buffer_mib <= 4096:
        raise ValueError('read_buffer_mib must be an integer in 1..4096')
    if type(prefill_mib) is not int or not 1 <= prefill_mib <= buffer_mib:
        raise ValueError('read_prefill_mib must be an integer in 1..read_buffer_mib')


class TransactionFile:
    def __init__(self, path, offset, count, *, capacity=64*1024*1024,
                 prefill=None, chunk_bytes=4*1024*1024, cancel=None, read_hook=None):
        if min(capacity, chunk_bytes) < RECORD_BYTES or offset < 0 or count < 0:
            raise ValueError('Invalid transaction file buffer limits')
        self.path, self.offset, self.total = Path(path), offset*RECORD_BYTES, count*RECORD_BYTES
        self.capacity = capacity//RECORD_BYTES*RECORD_BYTES
        self.chunk_bytes = min(chunk_bytes//RECORD_BYTES*RECORD_BYTES, self.capacity)
        self.prefill = min(self.capacity, self.total, prefill if prefill is not None else self.capacity)
        self.cancel, self.read_hook = cancel or threading.Event(), read_hook
        self.stop, self.condition = threading.Event(), threading.Condition()
        self.chunks, self.cursor = deque(), 0
        self.buffered = self.allocated = self.reserved = 0
        self.read_bytes = self.consumed_bytes = self.peak_bytes = 0
        self.read_ms = self.max_read_ms = self.wait_ms = self.prefill_ms = 0.0
        self.waits, self.error, self.done = 0, None, False
        self.thread = threading.Thread(target=self.Run, name='transaction-file-reader', daemon=True)

    def Run(self):
        try:
            with self.path.open('rb', buffering=0) as source:
                if self.path.stat().st_size < self.offset+self.total:
                    raise ValueError('Dataset is smaller than offered load')
                source.seek(self.offset)
                while self.read_bytes < self.total:
                    with self.condition:
                        while self.allocated+self.reserved >= self.capacity and not self.stop.is_set() and not self.cancel.is_set():
                            self.condition.wait(.1)
                        if self.stop.is_set() or self.cancel.is_set():
                            return
                        size = min(self.chunk_bytes, self.capacity-self.allocated, self.total-self.read_bytes)
                        self.reserved = size
                        self.peak_bytes = max(self.peak_bytes, self.allocated+size)
                    started = time.perf_counter()
                    if self.read_hook:
                        self.read_hook(self.read_bytes, size)
                    data, position = bytearray(size), 0
                    view = memoryview(data)
                    while position < size:
                        received = source.readinto(view[position:])
                        if not received:
                            raise EOFError('Transaction file ended before the requested count')
                        position += received
                    elapsed = (time.perf_counter()-started)*1000
                    with self.condition:
                        self.chunks.append(data)
                        self.allocated += size
                        self.buffered += size
                        self.reserved = 0
                        self.read_bytes += size
                        self.read_ms += elapsed
                        self.max_read_ms = max(self.max_read_ms, elapsed)
                        self.condition.notify_all()
                    # Drop local references so consumed chunks are actually freed.
                    del data, view
        except Exception as error:
            with self.condition:
                self.error = error
        finally:
            with self.condition:
                self.reserved = 0
                self.done = True
                self.condition.notify_all()

    def Start(self):
        started = time.perf_counter()
        self.thread.start()
        with self.condition:
            while self.buffered < self.prefill and not self.done and not self.cancel.is_set():
                if time.perf_counter()-started > 300:
                    raise TimeoutError('Transaction file prefill exceeded 300 seconds')
                self.condition.wait(.1)
            self.prefill_ms = (time.perf_counter()-started)*1000
            if self.error:
                raise self.error
        return not self.cancel.is_set()

    def Read(self, size):
        if size < 1 or size % RECORD_BYTES or size > self.capacity or self.consumed_bytes+size > self.total:
            raise ValueError('Invalid transaction file read size')
        with self.condition:
            result, left = bytearray(size), size
            while left:
                waiting = None
                while not self.chunks and not self.done and not self.cancel.is_set():
                    if waiting is None:
                        waiting = time.perf_counter()
                        self.waits += 1
                    self.condition.wait(.1)
                if waiting is not None:
                    self.wait_ms += (time.perf_counter()-waiting)*1000
                if self.error:
                    raise self.error
                if self.cancel.is_set():
                    return None
                if not self.chunks:
                    raise EOFError('Transaction reader did not supply the requested count')
                chunk = self.chunks[0]
                take = min(left, len(chunk)-self.cursor)
                result[size-left:size-left+take] = memoryview(chunk)[self.cursor:self.cursor+take]
                self.cursor += take
                left -= take
                self.buffered -= take
                self.consumed_bytes += take
                if self.cursor == len(chunk):
                    self.chunks.popleft()
                    self.allocated -= len(chunk)
                    self.cursor = 0
                del chunk
                self.condition.notify_all()
            return result

    def Stats(self):
        with self.condition:
            return {'capacity_bytes': self.capacity, 'prefill_bytes': self.prefill,
                    'buffered_bytes': self.buffered, 'allocated_bytes': self.allocated+self.reserved,
                    'peak_buffer_bytes': self.peak_bytes, 'read_bytes': self.read_bytes,
                    'consumed_bytes': self.consumed_bytes, 'read_ms': self.read_ms,
                    'max_read_ms': self.max_read_ms, 'empty_waits': self.waits,
                    'empty_wait_ms': self.wait_ms, 'prefill_ms': self.prefill_ms}

    def Close(self):
        self.stop.set()
        with self.condition:
            self.condition.notify_all()
        if self.thread.ident is not None:
            self.thread.join(5)
            if self.thread.is_alive():
                raise TimeoutError('Transaction file reader did not stop')
        with self.condition:
            self.chunks.clear()
            self.buffered = self.allocated = 0

"""Independent asynchronous transaction streams with ordered admission replies."""
from collections import Counter, deque
from dataclasses import dataclass, replace
import math
import select
import socket
import struct
import sys
import threading
import time

from NetworkTest import Frame


def ValidateSendWindow(milliseconds, rate, batch):
    if (isinstance(milliseconds, bool) or not isinstance(milliseconds, (int, float)) or
            not math.isfinite(milliseconds) or milliseconds < 0 or
            rate <= 0 or batch < 1 or milliseconds > batch*1000/rate):
        raise ValueError('send_window_ms must be between zero and the batch interval')


class SendRate:
    """One token bucket for every connection, including retransmissions."""
    def __init__(self, rate, burst):
        if rate <= 0 or burst < 1:
            raise ValueError('Invalid sender rate or burst')
        self.rate, self.burst = rate, burst
        self.tokens, self.updated = 0.0, time.perf_counter()
        self.lock = threading.Lock()

    def Available(self):
        now = time.perf_counter()
        self.tokens = min(self.burst, self.tokens+(now-self.updated)*self.rate)
        self.updated = now

    def Delay(self, count):
        with self.lock:
            self.Available()
            return max(0.0, (count-self.tokens)/self.rate)

    def Take(self, count):
        with self.lock:
            self.Available()
            if self.tokens+1e-7 < count:
                return False
            self.tokens = max(0.0, self.tokens-count)
            return True


@dataclass
class PendingBatch:
    payload: bytes
    deadline: float
    interval: float = 0
    on_sent: object = None
    attempts: int = 0
    failures: int = 0
    notified: bool = False
    sent_at: float = 0
    released: bool = False
    not_before: float = 0


class TransactionConnection:
    """One stable ingress position with independent, nonblocking socket IO."""
    def __init__(self, sender, slot):
        self.sender, self.slot, self.index = sender, slot, None
        self.connection = None
        self.pending, self.waiting = deque(), deque()
        self.lock = threading.Lock()
        self.incoming = bytearray()
        self.outgoing, self.writing = memoryview(b''), None
        self.last_write = self.next_write = 0
        self.recovering = False
        self.wake_read, self.wake_write = socket.socketpair()
        self.wake_read.setblocking(False)
        self.wake_write.setblocking(False)
        self.thread = threading.Thread(target=self.Run, name=f'transaction-ingress-{slot}', daemon=True)

    def Wake(self):
        try:
            self.wake_write.send(b'\x00')
        except (BlockingIOError, OSError):
            pass

    def Enqueue(self, batch):
        with self.lock:
            self.waiting.append(batch)
        self.Wake()

    def CloseSocket(self):
        if self.connection is not None:
            self.connection.close()
            self.connection = None
        self.incoming.clear()
        self.outgoing, self.writing = memoryview(b''), None

    def CheckDeadline(self, batch):
        remaining = batch.deadline - time.perf_counter()
        if remaining <= 0:
            raise RuntimeError('Transaction admission deadline exceeded; hash=' + batch.payload[80:112].hex())
        return min(self.sender.timeout, remaining)

    def Reconnect(self, failed=False):
        self.CloseSocket()
        self.recovering = True
        # Retain whole requests after partial writes/replies. Retries precede
        # unsent requests, including when the committee changes.
        with self.lock:
            batches = list(self.pending)
            self.pending.clear()
            if failed:
                for batch in batches or list(self.waiting)[:1]:
                    batch.failures += 1
                    if batch.failures >= 3:
                        raise RuntimeError('Transaction delivery failed; hash=' + batch.payload[80:112].hex())
            self.waiting.extendleft(reversed(batches))

    def ReadReplies(self):
        try:
            data = self.connection.recv(65536)
        except BlockingIOError:
            return
        if not data:
            raise ConnectionError('Unexpected end of admission reply')
        self.incoming.extend(data)
        while len(self.incoming) >= 5:
            if not self.pending:
                raise ValueError('Unexpected transaction admission reply')
            batch = self.pending[0]
            kind, size = struct.unpack_from('<BI', self.incoming)
            if kind != 45 or size != len(batch.payload)//176:
                raise ValueError(f'Invalid transaction admission reply: type={kind}, size={size}')
            if len(self.incoming) < 5+size:
                return
            statuses = bytes(self.incoming[5:5+size])
            for position, status in enumerate(statuses):
                if status not in (0, 1, 2):
                    digest = batch.payload[position*176+80:position*176+112].hex()
                    raise ValueError(f'Transaction rejected: status={status}, hash={digest}')
            del self.incoming[:5+size]
            self.pending.popleft()
            self.sender.RecordReply(self.index, statuses, time.perf_counter()-batch.sent_at)
            busy = b''.join(batch.payload[i*176:(i+1)*176] for i, status in enumerate(statuses) if status == 2)
            if busy:
                self.recovering = True
                retry_interval = batch.interval*len(busy)/len(batch.payload)
                with self.lock:
                    self.waiting.appendleft(replace(batch, payload=busy, interval=retry_interval))
                self.next_write = max(self.next_write, time.perf_counter()+max(.002, retry_interval))

    def Write(self):
        if not self.outgoing:
            with self.lock:
                if not self.waiting or len(self.pending) >= self.sender.window:
                    return
                if time.perf_counter() < self.waiting[0].not_before:
                    return
                if self.sender.pacer and not self.sender.pacer.Take(len(self.waiting[0].payload)//176):
                    return
                batch = self.waiting.popleft()
            self.CheckDeadline(batch)
            if batch.attempts:
                self.sender.Record(retry_batches=1, retry_transactions=len(batch.payload)//176)
            batch.attempts += 1
            batch.sent_at = time.perf_counter()
            self.pending.append(batch)
            self.writing, self.outgoing = batch, memoryview(Frame(44, batch.payload))
            self.sender.Record(attempted_transactions=len(batch.payload)//176)
        try:
            count = self.connection.send(self.outgoing)
        except BlockingIOError:
            return
        if not count:
            raise ConnectionError('Transaction socket stopped accepting data')
        self.outgoing = self.outgoing[count:]
        if not self.outgoing:
            self.last_write = time.perf_counter()
            if self.writing:
                batch, self.writing = self.writing, None
                # Small scheduling delays must not lower the configured rate.
                # A missed interval resets the schedule instead of accumulating
                # requests to send immediately after a long pause.
                if self.last_write-batch.sent_at >= max(.1, batch.interval*4):
                    self.recovering = True
                if not self.sender.pacer and (not batch.released or self.recovering):
                    reference = self.last_write if self.last_write-self.next_write >= batch.interval else self.next_write
                    self.next_write = reference+batch.interval
                if not batch.notified:
                    batch.notified = True
                    if batch.on_sent:
                        batch.on_sent(self.last_write)
                    self.sender.Record(sent_transactions=len(batch.payload)//176)
                    self.sender.Progress()

    def Run(self):
        try:
            while not self.sender.stop.is_set():
                targets = self.sender.Targets()
                index = targets[self.slot % len(targets)]
                if index != self.index:
                    if self.index is not None:
                        self.Reconnect()
                        self.sender.Record(retired_connections=1)
                    self.index = index
                with self.lock:
                    first = self.waiting[0] if self.waiting else None
                if first is None and not self.outgoing and not self.pending:
                    self.recovering = False
                if first:
                    self.CheckDeadline(first)
                    queued = time.perf_counter()-(first.deadline-self.sender.delivery_seconds)
                    if len(self.pending) >= self.sender.window or queued >= max(.1, first.interval*4):
                        self.recovering = True
                if self.pending:
                    self.CheckDeadline(self.pending[0])
                try:
                    now = time.perf_counter()
                    if self.pending and now-self.pending[0].sent_at >= self.sender.timeout:
                        raise TimeoutError('Transaction admission reply timed out')
                    if first and self.connection is not None and not self.pending and now-self.last_write >= self.sender.idle_seconds:
                        self.CloseSocket()
                        self.sender.Record(idle_reconnects=1)
                    if first and self.connection is None:
                        node = self.sender.cluster.nodes[self.index]
                        self.connection = socket.create_connection((node['host'], node['port']), timeout=self.CheckDeadline(first))
                        self.connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                        self.connection.setblocking(False)
                        self.outgoing = memoryview(b'\x02')
                        self.sender.Record(connections=1)
                    # Connect may take time. Recheck membership before writing.
                    targets = self.sender.Targets()
                    if self.sender.stop.is_set():
                        break
                    if targets[self.slot % len(targets)] != self.index:
                        continue
                    now = time.perf_counter()
                    # Load already releases normal batches at their scheduled
                    # time. Pace here only for direct callers or recovery.
                    paced = first and not self.sender.pacer and (not first.released or self.recovering)
                    rate_delay = self.sender.pacer.Delay(len(first.payload)//176) if first and self.sender.pacer else 0
                    if first:
                        rate_delay = max(rate_delay, first.not_before-now)
                    can_write = self.connection is not None and (self.outgoing or
                        (first and len(self.pending) < self.sender.window and rate_delay <= 0 and (not paced or now >= self.next_write)))
                    timeout = .02
                    if rate_delay > 0 and len(self.pending) < self.sender.window:
                        timeout = min(timeout, rate_delay)
                    if paced and len(self.pending) < self.sender.window and self.next_write > now:
                        timeout = min(timeout, self.next_write-now)
                    readers = [self.wake_read]+([self.connection] if self.connection is not None else [])
                    # Windows select rounds sub-tick timeouts. Its high-resolution
                    # sleep keeps pacing precise while replies are polled each ms.
                    precise = sys.platform == 'win32' and rate_delay > 0 and not self.outgoing
                    readable, writable, _ = select.select(readers, [self.connection] if can_write else [], [], 0 if precise else timeout)
                    if precise and not readable and not writable:
                        time.sleep(min(.001, timeout))
                    if self.wake_read in readable:
                        self.wake_read.recv(65536)
                    targets = self.sender.Targets()
                    if targets[self.slot % len(targets)] != self.index:
                        continue
                    if self.connection in writable:
                        self.Write()
                    if self.connection in readable:
                        self.ReadReplies()
                except OSError:
                    self.sender.Record(transport_failures=1)
                    self.Reconnect(failed=True)
                    if self.sender.selector:
                        self.sender.cluster.failed_ingress(self.index)
        except Exception as error:
            self.sender.Fail(error)
        finally:
            self.CloseSocket()

    def Close(self):
        self.Wake()
        self.thread.join()
        self.wake_read.close()
        self.wake_write.close()


class TransactionSender:
    """Submit queues work; only Flush waits for all admission replies."""
    def __init__(self, cluster, parallel=False, window=32, timeout=5, delivery_seconds=30,
                 idle_seconds=20, max_buffered_bytes=64*1024*1024, on_progress=None, rate=None, burst=1000):
        if window < 1 or window > 64 or min(timeout, delivery_seconds, idle_seconds, max_buffered_bytes) <= 0:
            raise ValueError('Invalid transaction sender limits')
        self.cluster, self.window, self.timeout = cluster, window, timeout
        self.delivery_seconds, self.idle_seconds = delivery_seconds, idle_seconds
        self.max_buffered_bytes, self.on_progress = max_buffered_bytes, on_progress
        self.selector = getattr(cluster, 'select_ingress', None)
        self.streams = {}
        self.condition = threading.Condition()
        self.counters, self.ingress, self.receipts = Counter(), Counter(), {}
        self.stop, self.error, self.closed = threading.Event(), None, False
        self.pacer = SendRate(rate, burst) if rate is not None else None
        # parallel remains accepted for old callers. Streams always use
        # independent asynchronous IO, including when that old switch is false.

    def Targets(self):
        targets = self.selector() if self.selector else range(len(self.cluster.nodes))
        active = tuple(index for index in targets if index not in self.cluster.offline)
        if not active:
            raise RuntimeError('No live ordinary ingress nodes')
        return active

    def Record(self, **values):
        with self.condition:
            self.counters.update(values)

    def Progress(self):
        if self.on_progress:
            self.on_progress()

    def RecordWindow(self, started, finished, seconds):
        completion = (finished-started)*1000
        lateness = max(0.0, completion-seconds*1000)
        with self.condition:
            self.counters['send_windows'] += 1
            self.counters['send_window_late_batches'] += int(lateness > 0)
            self.counters['send_window_max_completion_ms'] = max(
                self.counters['send_window_max_completion_ms'], completion)
            self.counters['send_window_max_lateness_ms'] = max(
                self.counters['send_window_max_lateness_ms'], lateness)

    def RecordReply(self, index, statuses, elapsed):
        accepted, known, busy = statuses.count(0), statuses.count(1), statuses.count(2)
        with self.condition:
            self.counters.update(accepted=accepted, known=known, busy_responses=busy,
                                 acknowledged_transactions=accepted+known)
            name = self.cluster.nodes[index].get('id', str(index))
            self.ingress[name] += accepted+known
            item = self.receipts.setdefault(name, {'batches': 0, 'total_ms': 0.0, 'max_ms': 0.0})
            item['batches'] += 1
            item['total_ms'] += elapsed*1000
            item['max_ms'] = max(item['max_ms'], elapsed*1000)
            self.condition.notify_all()
        self.Progress()

    def Stats(self):
        with self.condition:
            result = dict(self.counters)
            submitted = result.get('submitted_transactions', 0)
            result['pending_transactions'] = submitted-result.get('acknowledged_transactions', 0)
            result['queued_transactions'] = submitted-result.get('sent_transactions', 0)
            result['ingress_transactions'] = dict(self.ingress)
            result['receipt_latency'] = {key: dict(value) for key, value in self.receipts.items()}
            return result

    def Fail(self, error):
        with self.condition:
            self.error = self.error or error
            self.stop.set()
            self.condition.notify_all()

    def Check(self):
        if self.error:
            raise self.error
        if self.closed:
            raise RuntimeError('Transaction sender is closed')

    def Submit(self, packages, *, targets=None, interval=0, on_sent=None, released=False, not_before=0,
               send_window=0):
        if interval < 0:
            raise ValueError('Negative transaction batch interval')
        if not math.isfinite(send_window) or send_window < 0:
            raise ValueError('Invalid transaction send window')
        active = tuple(targets) if targets is not None else self.Targets()
        if not active:
            raise RuntimeError('No live ordinary ingress nodes')
        batches, now = [], time.perf_counter()
        size = sum(len(payload) for payload in packages.values())
        offset = 0
        start = not_before or now
        for index, payload in packages.items():
            if not payload or len(payload) % 176:
                raise ValueError('Transaction payload must contain complete 176-byte records')
            if self.pacer and len(payload)//176 > self.pacer.burst:
                raise ValueError('Transaction request exceeds the global rate burst limit')
            slot = active.index(index) if index in active else int.from_bytes(payload[:8], 'little') % len(active)
            callback = (lambda sent_at, index=index: on_sent(index, sent_at)) if on_sent else None
            # Spread peer requests across the active part of this batch. The
            # absolute start of the next batch does not depend on these writes.
            release = start+send_window*offset/size if send_window else not_before
            batches.append((slot, PendingBatch(bytes(payload), now+self.delivery_seconds, interval, callback,
                                              released=released, not_before=release)))
            offset += len(payload)
        with self.condition:
            self.Check()
            outstanding = self.counters['submitted_transactions']-self.counters['acknowledged_transactions']
            if outstanding*176+size > self.max_buffered_bytes:
                raise BufferError('Unacknowledged transaction buffer is full')
            self.counters['submitted_transactions'] += size//176
            for slot, batch in batches:
                stream = self.streams.get(slot)
                if stream is None:
                    stream = self.streams[slot] = TransactionConnection(self, slot)
                    stream.Enqueue(batch)
                    stream.thread.start()
                else:
                    stream.Enqueue(batch)
        self.Progress()

    def WaitCapacity(self, size, stop, deadline, limit):
        """Keep only a few batches queued; disk read-ahead has its own buffer."""
        started = time.perf_counter()
        with self.condition:
            while True:
                self.Check()
                if stop.is_set() or time.perf_counter() >= deadline:
                    return False
                outstanding = self.counters['submitted_transactions']-self.counters['acknowledged_transactions']
                if outstanding*176+size <= limit:
                    self.counters['queue_wait_ms'] += (time.perf_counter()-started)*1000
                    return True
                self.condition.wait(min(.05, max(0, deadline-time.perf_counter())))

    def Flush(self):
        with self.condition:
            while True:
                self.Check()
                if self.counters['submitted_transactions'] == self.counters['acknowledged_transactions']:
                    break
                self.condition.wait(.1)
        self.Progress()

    def Close(self):
        if self.closed:
            return
        self.closed = True
        self.stop.set()
        for stream in self.streams.values():
            stream.Wake()
        for stream in self.streams.values():
            stream.Close()

"""Pipelined native transactions with ordered admission replies (44/45)."""
from collections import Counter, deque
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass, replace
import select
import socket
import struct
import threading
import time

from NetworkTest import Frame


@dataclass
class PendingBatch:
    payload: bytes
    deadline: float
    attempts: int = 0
    failures: int = 0


class IngressChanged(Exception):
    pass


class TransactionConnection:
    def __init__(self, sender, index):
        self.sender, self.index = sender, index
        self.connection = None
        self.pending, self.waiting = deque(), deque()
        self.last_write = 0

    def Close(self):
        if self.connection is not None:
            self.connection.close()
            self.connection = None

    def TakePending(self):
        batches = list(self.pending) + list(self.waiting)
        self.pending.clear()
        self.waiting.clear()
        self.Close()
        return batches

    def CheckDeadline(self, batch):
        remaining = batch.deadline - time.monotonic()
        if remaining <= 0:
            raise RuntimeError('Transaction admission deadline exceeded; hash=' + batch.payload[80:112].hex())
        return min(self.sender.timeout, remaining)

    def Read(self, batch, size):
        data = bytearray()
        while len(data) < size:
            self.connection.settimeout(self.CheckDeadline(batch))
            part = self.connection.recv(size-len(data))
            if not part:
                raise ConnectionError('Unexpected end of admission reply')
            data.extend(part)
        return bytes(data)

    def ReadReply(self):
        batch = self.pending[0]
        kind, size = struct.unpack('<BI', self.Read(batch, 5))
        if kind != 45 or size != len(batch.payload)//176:
            raise ValueError(f'Invalid transaction admission reply: type={kind}, size={size}')
        statuses = self.Read(batch, size)
        for position, status in enumerate(statuses):
            if status not in (0, 1, 2):
                digest = batch.payload[position*176+80:position*176+112].hex()
                raise ValueError(f'Transaction rejected: status={status}, hash={digest}')
        # Keep the complete request until the entire reply has been read and checked.
        self.pending.popleft()
        self.sender.RecordReply(self.index, statuses)
        busy = b''.join(batch.payload[i*176:(i+1)*176] for i, status in enumerate(statuses) if status == 2)
        if busy:
            self.waiting.appendleft(replace(batch, payload=busy))
            time.sleep(.002)

    def Pump(self):
        while self.waiting:
            if len(self.pending) >= self.sender.window:
                self.ReadReply()
                continue
            batch = self.waiting[0]
            timeout = self.CheckDeadline(batch)
            if self.index not in self.sender.Targets():
                raise IngressChanged()
            if self.connection is not None and not self.pending and time.monotonic()-self.last_write >= self.sender.idle_seconds:
                self.Close()
                self.sender.Record(idle_reconnects=1)
            if self.connection is None:
                node = self.sender.cluster.nodes[self.index]
                self.connection = socket.create_connection((node['host'], node['port']), timeout=timeout)
                self.connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                self.connection.settimeout(self.CheckDeadline(batch))
                self.connection.sendall(b'\x02')
                self.sender.Record(connections=1)
            self.connection.settimeout(self.CheckDeadline(batch))
            if self.index not in self.sender.Targets():
                raise IngressChanged()
            self.waiting.popleft()
            # Even a failed sendall may have delivered the request. Retain it for replay.
            self.pending.append(batch)
            count = len(batch.payload)//176
            if batch.attempts:
                self.sender.Record(retry_batches=1, retry_transactions=count)
            batch.attempts += 1
            self.sender.Record(attempted_transactions=count)
            self.connection.sendall(Frame(44, batch.payload))
            self.last_write = time.monotonic()

    def Poll(self):
        while self.pending:
            self.CheckDeadline(self.pending[0])
            if not select.select([self.connection], [], [], 0)[0]:
                break
            self.ReadReply()
        self.Pump()

    def Flush(self):
        while self.waiting or self.pending:
            self.Pump()
            if self.pending:
                self.ReadReply()


class TransactionSender:
    """One ordered stream per ingress; callers submit one batch of work at a time."""
    def __init__(self, cluster, parallel=False, window=4, timeout=5, delivery_seconds=30, idle_seconds=20):
        if window < 1 or timeout <= 0 or delivery_seconds <= 0 or idle_seconds <= 0:
            raise ValueError('Invalid transaction sender limits')
        self.cluster, self.window, self.timeout = cluster, window, timeout
        self.delivery_seconds, self.idle_seconds = delivery_seconds, idle_seconds
        self.selector = getattr(cluster, 'select_ingress', None)
        self.connections = {}
        self.lock, self.counters, self.ingress = threading.Lock(), Counter(), Counter()
        self.workers = ThreadPoolExecutor(getattr(cluster, 'ingress_workers', len(cluster.nodes))) if parallel else None

    def Targets(self):
        targets = self.selector() if self.selector else range(len(self.cluster.nodes))
        active = tuple(index for index in targets if index not in self.cluster.offline)
        if not active:
            raise RuntimeError('No live ordinary ingress nodes')
        return active

    def Record(self, **values):
        with self.lock:
            self.counters.update(values)

    def RecordReply(self, index, statuses):
        accepted, known, busy = statuses.count(0), statuses.count(1), statuses.count(2)
        with self.lock:
            self.counters.update(accepted=accepted, known=known, busy_responses=busy,
                                 acknowledged_transactions=accepted+known)
            name = self.cluster.nodes[index].get('id', str(index))
            self.ingress[name] += accepted+known

    def Stats(self):
        with self.lock:
            result = dict(self.counters)
            result['pending_transactions'] = result.get('submitted_transactions', 0)-result.get('acknowledged_transactions', 0)
            result['ingress_transactions'] = dict(self.ingress)
            return result

    def Operate(self, index, batches=(), flush=False):
        connection = self.connections[index]
        connection.waiting.extend(batches)
        try:
            if index not in self.Targets():
                raise IngressChanged()
            if flush:
                connection.Flush()
            else:
                connection.Poll()
            return []
        except (OSError, IngressChanged) as error:
            pending = connection.TakePending()
            if isinstance(error, OSError):
                self.Record(transport_failures=1)
                if self.selector:
                    self.cluster.failed_ingress(index)
                for batch in pending:
                    batch.failures += 1
            else:
                self.Record(retired_connections=1)
            return [(index, batch) for batch in pending]

    def Dispatch(self, groups, flush=False):
        for index in groups:
            self.connections.setdefault(index, TransactionConnection(self, index))
        if self.workers:
            futures = [self.workers.submit(self.Operate, index, batches, flush) for index, batches in groups.items()]
            # All operations must finish before any failed connection is used again.
            results, error = [], None
            for future in futures:
                try:
                    results.extend(future.result())
                except Exception as caught:
                    error = error or caught
            if error:
                raise error
            return results
        return [pending for index, batches in groups.items() for pending in self.Operate(index, batches, flush)]

    def Retry(self, pending):
        while pending:
            active, groups = self.Targets(), {}
            for index, batch in pending:
                if batch.failures >= 3 or time.monotonic() >= batch.deadline:
                    raise RuntimeError('Transaction delivery failed; hash=' + batch.payload[80:112].hex())
                target = index if index in active else active[0]
                groups.setdefault(target, []).append(batch)
            pending = self.Dispatch(groups)

    def Maintain(self):
        active, pending = self.Targets(), []
        for index, connection in list(self.connections.items()):
            if index not in active:
                pending.extend((index, batch) for batch in connection.TakePending())
                del self.connections[index]
                self.Record(retired_connections=1)
        pending.extend(self.Dispatch({index: () for index in self.connections}))
        self.Retry(pending)

    def Submit(self, packages):
        self.Maintain()
        active, groups = self.Targets(), {}
        for index, payload in packages.items():
            if not payload or len(payload) % 176:
                raise ValueError('Transaction payload must contain complete 176-byte records')
            target = index if index in active else active[0]
            groups.setdefault(target, []).append(PendingBatch(bytes(payload), time.monotonic()+self.delivery_seconds))
            self.Record(submitted_transactions=len(payload)//176)
        self.Retry(self.Dispatch(groups))

    def Flush(self):
        while any(connection.pending or connection.waiting for connection in self.connections.values()):
            self.Maintain()
            self.Retry(self.Dispatch({index: () for index in self.connections}, flush=True))

    def Close(self):
        if self.workers:
            self.workers.shutdown(wait=True)
        for connection in self.connections.values():
            connection.Close()

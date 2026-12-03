"""Exercise the real load generator and 100-node polling over local TCP.

The server models admission, nonce gaps and 200 ms commits. It does not run
consensus or signature verification; reported TPS measures the sender.
"""
import argparse
import array
import asyncio
import concurrent.futures
import json
import multiprocessing
from pathlib import Path
import statistics
import struct
import sys
import threading
import time

import psutil

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'ansible' / 'scripts'))
from cluster_benchmark import SparseCluster
from Cluster import Cluster
from Experiments import CheckSamples, Load, OpenTimeline, Percentile
from LoadProcess import ProcessLoad


class ReadDelay:
    def __init__(self, after_bytes, seconds):
        self.after, self.seconds, self.next = after_bytes, seconds, after_bytes

    def __call__(self, offset, size):
        if offset >= self.next:
            time.sleep(self.seconds)
            self.next = offset+8*1024*1024


def PrepareDataset(path, count, wallets):
    with path.open('wb') as output:
        for begin in range(0, count, 8192):
            records = bytearray()
            for index in range(begin, min(begin+8192, count)):
                sender = index % wallets
                records.extend(sender.to_bytes(32, 'little'))
                records.extend((sender+wallets).to_bytes(32, 'little'))
                records.extend(struct.pack('<QQ', 1, index//wallets+1))
                records.extend((index+1).to_bytes(32, 'little'))
                records.extend(bytes(64))
            output.write(records)


async def Serve(pipe, count, wallets, nodes, template, faults):
    accepted = bytearray(count+1)
    applied = [0]*wallets
    positions = array.array('I', [0])*(count+1)
    commit_times = array.array('d', [0])*(count+1)
    totals = {'accepted': 0, 'duplicates': 0, 'committed': 0, 'busy': 0,
              'disconnections': 0, 'queries': 0, 'requests': 0}
    started = time.perf_counter()
    blocks = {1: 0}
    height = 1
    stop = asyncio.Event()
    connections = set()

    async def Commit():
        nonlocal height
        while not stop.is_set():
            await asyncio.sleep(.2)
            height += 1
            now = time.time_ns()/1000
            for sender in range(wallets):
                index = applied[sender]*wallets+sender+1
                while index <= count and accepted[index] == 1:
                    applied[sender] += 1
                    positions[index], commit_times[index] = height, now
                    totals['committed'] += 1
                    index += wallets
            blocks[height] = totals['committed']

    def Anchor(number):
        return {'hash': number.to_bytes(32, 'little').hex(), 'height': number,
                'transactions': blocks[number]} if number in blocks else None

    async def Handle(reader, writer, node):
        connections.add(writer)
        try:
            if await reader.readexactly(1) != b'\x02':
                raise ValueError('Invalid handshake')
            while not stop.is_set():
                kind, size = struct.unpack('<BI', await reader.readexactly(5))
                body = await reader.readexactly(size)
                if kind == 44:
                    if not size or size % 176:
                        raise ValueError('Invalid transaction frame')
                    totals['requests'] += 1
                    statuses = bytearray()
                    for offset in range(0, size, 176):
                        index = int.from_bytes(body[offset+80:offset+112], 'little')
                        sender = int.from_bytes(body[offset:offset+32], 'little')
                        nonce = struct.unpack_from('<Q', body, offset+72)[0]
                        if not 1 <= index <= count or sender != (index-1) % wallets or nonce != (index-1)//wallets+1:
                            raise ValueError('Transaction bytes changed')
                        if faults and index % 997 == 0 and accepted[index] == 0:
                            accepted[index] = 2
                            statuses.append(2)
                            totals['busy'] += 1
                        elif accepted[index] == 1:
                            statuses.append(1)
                            totals['duplicates'] += 1
                        else:
                            accepted[index] = 1
                            statuses.append(0)
                            totals['accepted'] += 1
                    if faults and totals['requests'] % 701 == 0:
                        totals['disconnections'] += 1
                        break  # Accepted, but the receipt was lost.
                    await asyncio.sleep(.04 if faults and node == 0 and totals['requests'] % 53 == 0 else .005)
                    reply = struct.pack('<BI', 45, len(statuses))+statuses
                    if faults and totals['requests'] % 127 == 0:
                        writer.write(reply[:2]); await writer.drain()
                        await asyncio.sleep(.01)
                        reply = reply[2:]
                else:
                    totals['queries'] += 1
                    await asyncio.sleep(.001)
                    if kind == 13:
                        row = {**template, 'height': height, 'head': Anchor(height)['hash'],
                               'chain_transactions': totals['committed'], 'failed': False,
                               'pool': totals['accepted']-totals['committed']}
                        reply = json.dumps(row).encode()
                    elif kind == 19:
                        reply = bytes(32)+height.to_bytes(32, 'little')+struct.pack('<QQQ', height, totals['committed'], time.time_ns()//1000)
                    elif kind == 29:
                        reply = json.dumps(Anchor(struct.unpack('<Q', body)[0])).encode()
                    elif kind == 31:
                        rows = []
                        for offset in range(0, size, 32):
                            index = int.from_bytes(body[offset:offset+32], 'little')
                            rows.append({'height': positions[index], 'index': index,
                                         'committed_at_us': commit_times[index]} if positions[index] else None)
                        reply = json.dumps(rows).encode()
                    else:
                        raise ValueError(f'Unexpected query {kind}')
                    reply = struct.pack('<BI', kind+1, len(reply))+reply
                writer.write(reply)
                await writer.drain()
        except (asyncio.IncompleteReadError, ConnectionError, OSError):
            pass
        finally:
            connections.discard(writer)
            writer.close()

    servers = [await asyncio.start_server(lambda r, w, n=n: Handle(r, w, n), '127.0.0.1', 0)
               for n in range(nodes)]
    pipe.send([server.sockets[0].getsockname()[1] for server in servers])
    commits = asyncio.create_task(Commit())
    try:
        while not pipe.poll():
            await asyncio.sleep(.05)
        pipe.recv()
        pipe.send({**totals, 'seconds': time.perf_counter()-started})
    finally:
        stop.set()
        commits.cancel()
        for writer in list(connections):
            writer.close()
        for server in servers:
            server.close()
        await asyncio.gather(*(server.wait_closed() for server in servers))


def Server(pipe, *args):
    asyncio.run(Serve(pipe, *args))


def Run(args):
    output = Path(args.output).resolve()
    output.mkdir(parents=True, exist_ok=False)
    count, wallets = int(args.rate*args.duration), 1024
    dataset = output/'transactions.bin'
    PrepareDataset(dataset, count, wallets)
    template = json.loads(Path(args.stats_fixture).read_text(encoding='utf-8')) if args.stats_fixture else {
        **{f'counter_{i}': i for i in range(350)}, 'reorganizations': 0, 'invalid': 0,
        'rejected': 0, 'max_reorg_depth': 0, 'pending': 0, 'failed': False}
    context = multiprocessing.get_context('spawn')
    parent, child = context.Pipe()
    server = context.Process(target=Server, args=(child, count, wallets, args.nodes, template, args.faults))
    server.start()
    if not parent.poll(20):
        raise TimeoutError('Simulation server did not start')
    ports = parent.recv()
    cluster = SparseCluster.__new__(SparseCluster)
    nodes = [{'id': f'node{i+1:03}', 'host': '127.0.0.1', 'port': port} for i, port in enumerate(ports)]
    Cluster.__init__(cluster, nodes, 'sender-simulation', {}, {}, output)
    cluster.query_sweeps = []
    cluster.metrics_period, cluster.cached_stats, cluster.last_stats = 1, None, 0
    cluster.ordinary_ingress = cluster.ingress_monitor = None
    active = [0, 1, 2, 3]
    cluster.select_ingress = lambda: tuple(active)
    cluster.failed_ingress = lambda index: None
    load_type = ProcessLoad if args.isolated else Load
    load = load_type(cluster, dataset, args.rate, args.duration, 'steady', 'shard', 20, batch=args.batch,
        send_window_ms=args.send_window_ms,
        read_buffer_mib=args.read_buffer_mib, read_prefill_mib=args.read_prefill_mib,
        read_hook=ReadDelay(args.read_prefill_mib*1024*1024, args.read_stall_seconds) if args.read_stall_seconds else None)
    thread = threading.Thread(target=load.Run, daemon=True)
    samples, encode_ms = [], []
    process = psutil.Process()
    if args.cores:
        process.cpu_affinity(process.cpu_affinity()[:args.cores])
    cpu = process.cpu_times()
    thread.start()
    while not load.started and thread.is_alive():
        time.sleep(.001)
    try:
        with OpenTimeline(output, 'gzip') as timeline:
            while thread.is_alive() or time.perf_counter()-load.started < args.duration:
                if args.faults and args.nodes > 4:
                    active[0] = 0 if int((time.perf_counter()-load.started)/3) % 2 == 0 else 4
                if args.monitor:
                    rows = cluster.Stats()
                    common = cluster.Common(rows)
                    if args.isolated:
                        load.Refresh()
                    point = {'seconds': time.perf_counter()-load.started, 'sent': load.sent,
                             'transaction_admission': load.admission, 'transaction_file': load.FileStats(),
                             'common': common, 'nodes': rows}
                    start = time.perf_counter()
                    encoded = json.dumps(point)+'\n'
                    timeline.write(encoded); timeline.flush()
                    (output/'latest-timeline.json').write_text(encoded, encoding='utf-8')
                    encode_ms.append((time.perf_counter()-start)*1000)
                    CheckSamples(cluster, load)
                else:
                    point = {'seconds': time.perf_counter()-load.started, 'sent': load.sent,
                             'transaction_admission': load.admission}
                samples.append({k: v for k, v in point.items() if k != 'nodes'})
                if load.error or time.perf_counter()-load.started > args.duration+35:
                    break
                time.sleep(.1)
        load.stop.set(); thread.join(35)
        if thread.is_alive():
            raise TimeoutError('Load did not stop')
        time.sleep(.25)
        parent.send('stop')
        if not parent.poll(10):
            raise TimeoutError('Simulation summary missing')
        totals = parent.recv()
        elapsed = load.finished-load.started
        actual = load.sent/elapsed
        tail = [row for row in samples if 2 <= row['seconds'] <= args.duration]
        slope = statistics.linear_regression([row['seconds'] for row in tail],
                    [row['transaction_admission'].get('queued_transactions', 0) for row in tail]).slope if len(tail)>1 else None
        result = {'ok': not load.error and totals['committed'] == load.sent == count and
                         (args.faults or actual >= .98*args.rate),
                  'scope': 'sender simulation; no consensus or signature verification',
                  'target_tps': args.rate, 'actual_send_tps': actual, 'seconds': elapsed,
                  'configured_seconds': args.duration, 'batch': args.batch, 'nodes': args.nodes,
                  'batch_interval_ms': args.batch*1000/args.rate, 'send_window_ms': args.send_window_ms,
                  'monitor': args.monitor, 'faults': args.faults, 'isolated': args.isolated, 'error': load.error,
                  'sender_process': getattr(load, 'sender_process', None),
                  'transaction_file': load.FileStats(), 'read_stall_seconds': args.read_stall_seconds,
                  'queued_growth_per_second': slope, 'admission': load.admission, 'server': totals,
                  'json_write_ms_p50': Percentile(encode_ms, .5), 'json_write_ms_max': max(encode_ms, default=0),
                  'controller_cpu_seconds': sum(process.cpu_times()[:2])-sum(cpu[:2])}
        (output/'result.json').write_text(json.dumps(result, indent=2), encoding='utf-8')
        (output/'sender-timeline.json').write_text(json.dumps(samples), encoding='utf-8')
        print(json.dumps(result, indent=2), flush=True)
        return 0 if result['ok'] else 1
    finally:
        load.stop.set()
        thread.join(40)
        for client in cluster.clients:
            client.Close()
        cluster.pool.shutdown(wait=True)
        if server.is_alive():
            try: parent.send('stop')
            except (BrokenPipeError, OSError): pass
        server.join(5)
        if server.is_alive():
            server.terminate(); server.join()
        parent.close(); child.close()


def Main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', required=True)
    parser.add_argument('--duration', type=float, default=30)
    parser.add_argument('--rate', type=int, default=10000)
    parser.add_argument('--batch', type=int, default=128)
    parser.add_argument('--send-window-ms', type=float, default=0,
                        help='Spread each batch within this many milliseconds; 0 keeps uniform pacing')
    parser.add_argument('--nodes', type=int, default=100)
    parser.add_argument('--stats-fixture')
    parser.add_argument('--monitor', type=int, choices=(0, 1), default=1)
    parser.add_argument('--isolated', type=int, choices=(0, 1), default=1)
    parser.add_argument('--faults', action='store_true')
    parser.add_argument('--cores', type=int, default=4)
    parser.add_argument('--read-buffer-mib', type=int, default=64)
    parser.add_argument('--read-prefill-mib', type=int, default=32)
    parser.add_argument('--read-stall-seconds', type=float, default=0,
                        help='Delay each 8 MiB read after prefill, exercising concurrent sending')
    args = parser.parse_args()
    if args.nodes < 4 or min(args.duration, args.rate, args.batch) <= 0:
        parser.error('Use at least four nodes and positive duration/rate/batch')
    return Run(args)


if __name__ == '__main__':
    multiprocessing.freeze_support()
    raise SystemExit(Main())

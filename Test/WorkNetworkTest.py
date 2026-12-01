"""Four-node Work election regression with four real historical proof groups.

The test keeps 200 ms slots and uses a 30-block v1 round or a 40-block v2 round,
four groups of historical Work, and 4096 iterations. Nodes 0 and 1 form the initial committee. Node 3
computes Work and joins by sending its ticket; node 2 only verifies the chain.
Nodes collect tickets before ticket_end_slot, then verify them in score order
and include at most five successful tickets together in a block.
Every run uses a new directory, loopback ports and public test identities.
"""
import argparse
import json
import os
from pathlib import Path
import socket
import struct
import subprocess
import time
import traceback

from nacl.signing import SigningKey, VerifyKey

from NetworkTest import ExeName, FLAGS, SendFrame, Frame, ReadAll
from VdfNetworkTest import Case, Hash, Json, Merkle, Query, Require, Transaction


def Ticket(data):
    Require(len(data) >= 234 and data[:4] == b'WTKT', 'Work ticket header')
    version, = struct.unpack_from('<H', data, 4)
    Require(version in (1, 2), 'Work ticket protocol version')
    epoch, = struct.unpack_from('<Q', data, 38)
    mature, iterations, groups, group_size = struct.unpack_from('<QQII', data, 110)
    public = data[134:166]
    count, = struct.unpack_from('<I', data, 166)
    Require(1 <= groups <= 32 and 1 <= group_size <= 64 and groups * group_size <= 256,
            'Work ticket group parameters')
    record_size = 208 + 132 * group_size if version == 2 else 340
    Require(0 < count <= (32 if version == 2 else 256) and len(data) == 234 + count * record_size,
            'Work ticket exact length')
    VerifyKey(public).verify(Hash(b'Chain/WorkElection/TicketSignature/v1' + data[:-64]), data[-64:])
    works = []
    for index in range(count):
        offset = 170 + index * record_size
        round_number, = struct.unpack_from('<Q', data, offset)
        if version == 2:
            for member in range(group_size):
                at = offset + 8 + member * 32
                works.append({'round': round_number * group_size + member, 'anchor': data[at:at + 32].hex()})
        else:
            works.append({'round': round_number, 'anchor': data[offset + 8:offset + 40].hex()})
    score = Hash(b'Chain/WorkElection/Ticket/v1' + data[6:38] + data[38:46] + data[78:110] + public)
    return {'chain': data[6:38].hex(), 'epoch': epoch, 'anchor': data[46:78].hex(),
            'seed': data[78:110].hex(), 'mature': mature, 'iterations': iterations,
            'groups': groups, 'group_size': group_size, 'public_key': public.hex(),
            'score': score.hex(), 'works': works, 'proof_version': version, 'proof_count': count}


def Delta(data):
    Require(len(data) >= 5 and data[0] in (1, 2, 3), 'Work delta version')
    version = data[0]
    commits, reveals, tickets, final = data[1:5]
    # Historical blocks can contain ten tickets; Audit checks the new producer policy.
    Require(commits <= 5 and reveals <= 5 and tickets <= 10 and final <= 1, 'Work delta counts')
    offset, records, announcements = 5, [], []
    announced_count = 0
    if version >= 2:
        Require(len(data) >= 9, 'Work announcement count available')
        announced_count, = struct.unpack_from('<I', data, offset)
        Require(announced_count <= 2048, 'Work announcement limit')
        offset += 4
    for kind, count in (('commit', commits), ('reveal', reveals), ('announcement', announced_count), ('ticket', tickets)):
        for _ in range(count):
            if kind == 'announcement':
                Require(offset + 128 <= len(data), 'Complete signed Work announcement')
                public, digest, signature = data[offset:offset + 32], data[offset + 32:offset + 64], data[offset + 64:offset + 128]
                # Announcement signatures include the round context. The node's
                # consensus verifier checks them using its parent block state.
                announcements.append({'public_key': public.hex(), 'ticket_hash': digest.hex(), 'signature': signature.hex()})
                offset += 128
                continue
            Require(offset + 4 <= len(data), 'Work record length available')
            length, = struct.unpack_from('<I', data, offset)
            offset += 4
            Require(offset + length <= len(data), 'Complete Work record')
            record = data[offset:offset + length]
            offset += length
            if kind == 'ticket':
                records.append(Ticket(record))
            else:
                Require(len(record) == 206, 'Beacon record exact length')
                domain = b'Chain/WorkElection/' + (b'CommitSignature/v1' if kind == 'commit' else b'RevealSignature/v1')
                VerifyKey(record[78:110]).verify(Hash(domain + record[:-64]), record[-64:])
    result = {'version': version, 'commits': commits, 'reveals': reveals, 'announcements': announcements,
              'tickets': records, 'finalization': None}
    if final:
        Require(offset + 34 <= len(data), 'Complete finalization header')
        seed = data[offset:offset + 32].hex()
        missing, values = data[offset + 32:offset + 34]
        Require(1 <= values <= 5 and missing < (1 << values), 'Finalization reveal count')
        offset += 34 + values * 32
        Require(offset < len(data), 'Finalization committee count available')
        members = data[offset]
        offset += 1
        Require((0 if version == 3 else 1) <= members <= 5 and offset + members * 32 <= len(data), 'Finalization committee size')
        committee = [data[offset + i * 32:offset + (i + 1) * 32].hex() for i in range(members)]
        offset += members * 32
        result['finalization'] = {'seed': seed, 'committee': committee, 'missing': missing}
    Require(offset == len(data), 'No trailing Work delta bytes')
    return result


def Block(data):
    Require(len(data) >= 112 and data[80:112] == Hash(data[:80]), 'Block header hash')
    height, count = struct.unpack_from('<QQ', data, 64)
    offset = 112 + count * 176
    Require(offset <= len(data), 'Complete native transfers')
    transactions = [data[112 + i * 176:112 + (i + 1) * 176] for i in range(count)]
    for transaction in transactions:
        Require(Hash(transaction[:80]) == transaction[80:112], 'Transfer hash')
        VerifyKey(transaction[:32]).verify(transaction[80:112], transaction[112:])
    result = {'height': height, 'hash': data[80:112].hex(), 'parent': data[:32].hex(),
              'transactions': transactions, 'root': data[32:64]}
    if height == 1:
        Require(count == 0 and offset == len(data), 'Genesis has no Work extension')
        return result
    tail = data[offset:]
    Require(len(tail) >= 136 and tail[:4] == b'VDB1', 'Work extension boundary')
    size, version, slot = struct.unpack_from('<IHQ', tail, 4)
    Require(size == len(tail) - 8 and version == 3 and tail[50:52] == b'\x00\x00', 'Work extension header')
    delta_size, = struct.unpack_from('<I', tail, 68)
    Require(len(tail) == 136 + delta_size, 'Work extension exact length')
    public = tail[18:50]
    VerifyKey(public).verify(data[80:112], tail[-64:])
    Require(Hash(b'Chain/VdfConsensus/BlockRoot/v1' + Merkle(transactions) + tail[8:-64]) == data[32:64],
            'Work extension bound to block root')
    number, completed = struct.unpack_from('<QQ', tail, 52)
    result.update(slot=slot, producer=public.hex(), turn_number=number, turn_blocks=completed,
                  delta=Delta(tail[72:-64]))
    return result


class WorkCase(Case):
    def __init__(self, binary, work, timeout, deadline, proof_version=1, work_verify_threads=0):
        self.work_verify_threads = work_verify_threads
        self.binary, self.work, self.timeout, self.deadline = binary, work, timeout, deadline
        self.config = {'enabled': True, 'producer_rotation': True, 'epoch_blocks': 30,
                       'consecutive_blocks': 6, 'producer_timeout_slots': 8,
                       'iterations': 4096, 'slot_ms': 200,
                       'start_time_ms': (int(time.time() * 1000) // 200 + 15) * 200,
                       'fallback_slots': 20, 'future_slots': 2, 'producers': 5,
                       'work_election': True, 'work_election_version': 1, 'work_iterations': 4096, 'work_groups': 4,
                       'work_group_size': 1, 'commit_start_slot': 2, 'commit_end_slot': 5,
                       'reveal_end_slot': 8, 'ticket_end_slot': 20, 'proof_end_slot': 26}
        if proof_version == 2:
            self.config.update(work_proof_version=2, work_group_size=8, epoch_blocks=40,
                               consecutive_blocks=8, commit_start_slot=0, commit_end_slot=2,
                               reveal_end_slot=4, ticket_end_slot=16, proof_end_slot=36)
            # All scores are broadcast during collection. Reserve separate time
            # after collection for full proof verification and block inclusion.
            # Three four-group tickets must all finish before the v1 election
            # includes the batch. The former 1.4 seconds was insufficient when
            # other CPU work ran concurrently; use the production four seconds.
            Require(self.config['ticket_end_slot'] - self.config['reveal_end_slot'] >= 10 and
                    (self.config['proof_end_slot'] - self.config['ticket_end_slot']) * self.config['slot_ms'] >= 4000,
                    'Work v2 test allows ticket collection and four seconds for verification')
        self.keys = [SigningKey(Hash(f'Chain/WorkNetwork/test-only/{i}'.encode())) for i in range(4)]
        self.public = [bytes(key.verify_key).hex() for key in self.keys]
        self.config['bootstrap_producers'] = self.public[:2]
        self.genesis = {'base_fee': 1, 'accounts': [{'public_key': key, 'balance': 1000000}
                                                  for key in self.public], 'vdf': self.config}
        Json(work / 'genesis.json', self.genesis)
        self.nodes, self.generations = {}, [0] * len(self.keys)
        self.report = {'case': 'work-network', 'status': 'running', 'process_count': len(self.keys),
                       'config': self.config, 'public_keys': self.public, 'checks': [],
                       'starts': [], 'stops': [], 'snapshots': {}}
        sockets = [socket.socket() for _ in self.keys]
        try:
            for sock in sockets:
                sock.bind(('127.0.0.1', 0))
            self.ports = [sock.getsockname()[1] for sock in sockets]
        finally:
            for sock in sockets:
                sock.close()
        for index, key in enumerate(self.keys):
            directory = work / f'node{index}'
            directory.mkdir()
            descriptor = os.open(directory / 'identity.seed', os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
            with os.fdopen(descriptor, 'w', encoding='ascii') as output:
                output.write(bytes(key).hex() + '\n')

    def Start(self, producers=(0, 1, 3)):
        for index in range(len(self.keys)):
            self.Budget()
            Require(index not in self.nodes, 'Only one process may open a node database')
            generation = self.generations[index]
            self.generations[index] += 1
            directory = self.work / f'node{index}'
            config = directory / f'config-{generation}.yaml'
            peers = [f'127.0.0.1:{self.ports[other]}' for other in range(len(self.keys)) if other != index]
            config.write_text('node: ' + json.dumps({'peers': peers}) + '\n', encoding='utf-8')
            stop = directory / f'stop-{generation}'
            metrics = directory / f'final-{generation}.json'
            options = {'config': config, 'data': directory / 'db', 'genesis': self.work / 'genesis.json',
                       'vdf-key': directory / 'identity.seed', 'bind': '127.0.0.1', 'port': self.ports[index],
                       'produce': int(index in producers), 'sync': 1, 'io-threads': 1, 'verify-threads': 1,
                       'candidate-threads': 1, 'block-verify-threads': 1, 'query-threads': 1,
                       'max-block-txs': 64, 'max-peers': 16, 'relay-transactions': 1,
                       'clock-sync': 0, 'run-seconds': max(30, int(self.deadline - time.monotonic()) + 30),
                       'experiment-index': 1,
                       'work-verify-threads': self.work_verify_threads, 'tx-postprocess-threads': 1,
                       'committee-tx-relay': 0,
                       'stop-file': stop, 'metrics': metrics}
            command = [str(self.binary / ExeName('boost'))]
            for key, value in options.items():
                command.extend(['--' + key, str(value)])
            log = (directory / f'node-{generation}.log').open('w', encoding='utf-8')
            try:
                process = subprocess.Popen(command, cwd=directory, stdout=log, stderr=log, creationflags=FLAGS)
            except BaseException:
                log.close()
                raise
            self.nodes[index] = {'process': process, 'log': log, 'stop': stop, 'metrics': metrics}
            self.report['starts'].append({'index': index, 'generation': generation, 'pid': process.pid,
                                          'produces': index in producers, 'peers': peers})
        self.Wait(lambda: all(self.Stats(i)['vdf']['work_election'] for i in range(len(self.keys))), 'Work node startup')

    def Stop(self, indices=None):
        indices = list(self.nodes if indices is None else indices)
        for index in indices:
            self.nodes[index]['stop'].touch()
        end, errors = time.monotonic() + 15, []
        for index in indices:
            node = self.nodes[index]
            try:
                result = node['process'].wait(timeout=max(.01, end - time.monotonic()))
            except subprocess.TimeoutExpired:
                node['process'].kill()
                node['process'].wait(timeout=5)
                result = node['process'].returncode
                errors.append(f'node{index} required kill')
            node['log'].close()
            del self.nodes[index]
            metrics = json.loads(node['metrics'].read_text(encoding='utf-8')) if node['metrics'].is_file() else None
            self.report['stops'].append({'index': index, 'exit_code': result, 'metrics': metrics})
            if result != 0 or not metrics or metrics.get('failed'):
                errors.append(f'node{index} did not exit successfully with metrics')
            elif any(metrics['vdf'][key] != 0 for key in ('pending_proofs', 'pending_beacons', 'pending_bytes')):
                errors.append(f'node{index} retained queued Work messages after stopping')
        if errors:
            raise RuntimeError('; '.join(errors))

    def Chain(self):
        row = self.Stats(2)
        directory = self.work / 'canonical'
        directory.mkdir()
        blocks = []
        for height in range(1, row['height'] + 1):
            self.Budget()
            raw = Query(self.ports[2], 6, struct.pack('<Q', height), raw=True)
            block = Block(raw)
            Require(block['height'] == height, 'Returned block height')
            if blocks:
                Require(block['parent'] == blocks[-1]['hash'], 'Canonical parent continuity')
            blocks.append(block)
            (directory / f'{height:06d}.bin').write_bytes(raw)
        Require(blocks[-1]['hash'] == row['head'], 'Stable chain during evidence collection')
        return blocks


def Audit(case, blocks):
    size, chain = case.config['epoch_blocks'], blocks[0]['root']
    committee = case.public[:2]
    pool, active_epoch, finalization, ticket_blocks = {}, -1, None, 0
    tickets, full_groups, elections, adopted = 0, 0, 0, 0
    first_nonbootstrap_ticket = None
    for parent, block in zip(blocks, blocks[1:]):
        epoch = (block['height'] - 2) // size
        Require(block['slot'] > parent.get('slot', 0), 'Canonical slots increase')
        if epoch != active_epoch:
            if finalization:
                committee = finalization['committee']
                adopted += 1
            pool, finalization, active_epoch, ticket_blocks = {}, None, epoch, 0
        Require(block['producer'] in committee, 'Block signed by the active elected committee')
        if block['delta']['tickets']:
            phase = block['slot'] - blocks[1 + epoch * size]['slot']
            Require(case.config['ticket_end_slot'] <= phase < case.config['proof_end_slot'],
                    'Tickets enter the chain after collection and before finalization')
            ticket_blocks += 1
            Require(ticket_blocks == 1, 'Each round includes its selected tickets together in one block')
        for ticket in block['delta']['tickets']:
            Require(ticket['chain'] == chain.hex() and ticket['epoch'] == epoch + 1,
                    'Ticket binds chain and target round')
            Require(ticket['anchor'] == blocks[epoch * size]['hash'], 'Ticket binds current round parent')
            version = case.config.get('work_proof_version', 1)
            Require(ticket['iterations'] == 4096 and ticket['groups'] == 4 and
                    ticket['group_size'] == case.config['work_group_size'] and ticket['proof_version'] == version,
                    'Ticket uses test Work parameters')
            Require(ticket['mature'] == epoch - 1 and ticket['public_key'] not in pool,
                    'Ticket historical range and distinct identity')
            sample_count = min(4, ticket['mature'] // 8) * 8 if version == 2 else min(4, ticket['mature'])
            Require(len(ticket['works']) == sample_count, 'Expected number of historical proof groups')
            rounds = [work['round'] for work in ticket['works']]
            Require(rounds == sorted(set(rounds)), 'Distinct sampled rounds')
            if version == 2:
                Require(ticket['proof_count'] * 8 == sample_count and all(
                    rounds[start] % 8 == 0 and rounds[start:start + 8] == list(range(rounds[start], rounds[start] + 8))
                    for start in range(0, sample_count, 8)), 'Fixed eight-round groups have distinct aligned indices')
            for work in ticket['works']:
                round_number = work['round']
                Require(round_number < ticket['mature'], 'Work comes from a mature round')
                history = blocks[1 + round_number * size:1 + (round_number + 1) * size]
                anchor = Hash(b'Chain/VdfConsensus/Anchor/v1' + chain + struct.pack('<QQ', round_number, size)
                              + b''.join(bytes.fromhex(item['hash']) for item in history)).hex()
                Require(len(history) == size and work['anchor'] == anchor, 'Proof historical anchor matches the chain')
            pool[ticket['public_key']] = ticket
            Require(len(pool) <= 5, 'A round includes at most five verified tickets')
            tickets += 1
            full_groups += len(ticket['works']) == 4 * case.config['work_group_size']
            if ticket['public_key'] == case.public[3] and first_nonbootstrap_ticket is None:
                Require(ticket['public_key'] not in committee and block['producer'] != ticket['public_key'],
                        'Joining node sends its first ticket before it can produce a block')
                first_nonbootstrap_ticket = {'height': block['height'], 'hash': block['hash'],
                    'epoch': epoch, 'target_epoch': ticket['epoch'], 'producer': block['producer'],
                    'public_key': ticket['public_key'], 'committee': list(committee)}
        record = block['delta']['finalization']
        if record:
            Require(finalization is None, 'One finalization per round')
            ranked = sorted(pool.values(), key=lambda ticket: (ticket['score'], ticket['public_key']))[:5]
            expected = [ticket['public_key'] for ticket in ranked] or committee
            Require(record['committee'] == expected, 'Finalization uses the lowest verified ticket scores')
            Require(all(ticket['seed'] == record['seed'] for ticket in pool.values()), 'One public seed per election')
            finalization = record
            elections += bool(ranked)
    Require(tickets >= 2 and full_groups >= 1 and elections >= 1 and adopted >= 1,
            'Historical tickets, four-group proof, election and following committee are present')
    Require(first_nonbootstrap_ticket is not None,
            'Current committee includes the first ticket received from the joining node')
    return {'tickets': tickets, 'four_group_tickets': full_groups, 'elections_with_tickets': elections,
            'adopted_committees': adopted, 'blocks': len(blocks),
            'first_nonbootstrap_ticket': first_nonbootstrap_ticket}


def FullGroupElection(case, rows):
    # Stats preview the next round and ticket caches also contain tickets that
    # never entered a block. Wait for actual signed records on the common chain.
    size = case.config['epoch_blocks']
    samples = case.config['work_groups'] * case.config['work_group_size']
    first = (samples + 1) * size + 2
    height = min(row['height'] for row in rows)
    if height < first + size:
        return None
    payload = struct.pack('<Q', height)
    heads = [Query(port, 29, payload) for port in case.ports]
    if not heads[0] or any(head != heads[0] for head in heads):
        return None
    tickets, elections, previous, evidence = {}, {}, None, None
    for number in range(first, height + 1):
        case.Budget()
        raw = Query(case.ports[2], 6, struct.pack('<Q', number), raw=True)
        if not raw:
            return None
        block = Block(raw)
        if block['height'] != number or (previous and block['parent'] != previous['hash']):
            return None
        epoch = (number - 2) // size
        adopted = elections.get(epoch)
        if adopted and block['producer'] in adopted['committee'] and evidence is None:
            evidence = {**adopted, 'adopted_height': number, 'adopted_hash': block['hash']}
        for ticket in block['delta']['tickets']:
            if len(ticket['works']) == samples:
                tickets.setdefault(epoch, {})[ticket['public_key']] = {
                    'ticket_height': number, 'ticket_hash': block['hash'],
                    'ticket_public_key': ticket['public_key'], 'sample_count': samples}
        record = block['delta']['finalization']
        if record:
            included = tickets.get(epoch, {})
            winner = next((included[key] for key in record['committee'] if key in included), None)
            if winner:
                elections[epoch + 1] = {**winner, 'election_epoch': epoch,
                    'election_height': number, 'election_hash': block['hash'], 'committee': record['committee']}
        previous = block
    if previous['hash'] != heads[0]['hash'] or not evidence:
        return None
    # Recheck after reading the blocks in case a reorganization occurred.
    if any(Query(port, 29, payload) != heads[0] for port in case.ports):
        return None
    return {**evidence, 'common_height': height, 'common_hash': heads[0]['hash']}


def LegacyWorkTickets(port):
    """A peer without the capability must continue receiving type 62 bodies."""
    tickets = []
    with socket.create_connection(('127.0.0.1', port), timeout=3) as connection:
        connection.sendall(b'\x02' + Frame(50) + Frame(35))
        while True:
            kind, size = struct.unpack('<BI', ReadAll(connection, 5))
            Require(size <= 2 * 1024 * 1024, 'Bounded legacy Work response')
            data = ReadAll(connection, size)
            if kind == 36:
                break
            Require(kind in (60, 61, 62), 'Legacy peer receives no inventory protocol frames')
            if kind == 62:
                tickets.append(Ticket(data))
    return tickets


def Exercise(case):
    case.Start()
    for index in range(2):
        SendFrame(case.ports[index], 1, Transaction(case.keys[index], bytes(case.keys[2].verify_key), 7 + index))

    collection_previous, collection_checks = {}, 0
    legacy_tickets = []

    def elected():
        nonlocal collection_checks, legacy_tickets
        rows = [case.Stats(i) for i in range(len(case.keys))]
        for index, row in enumerate(rows):
            current = row['vdf']
            Require(current['work_collection_capacity'] == 2048 and current['work_selection_size'] == 5,
                    'Collect up to 2048 tickets and select five valid tickets')
            phase = current['phase']
            if (not legacy_tickets and current['work_priority_pending'] and
                    case.config['reveal_end_slot'] + 1 <= phase < case.config['ticket_end_slot'] - 2):
                legacy_tickets = LegacyWorkTickets(case.ports[index])
            if case.config['reveal_end_slot'] + 2 <= phase < case.config['ticket_end_slot'] - 2:
                previous = collection_previous.get(index)
                if previous and previous['epoch'] == current['epoch'] and previous['slot'] < current['slot']:
                    Require(previous['work_ticket_verify_attempts'] == current['work_ticket_verify_attempts'],
                            'Ticket proof verification does not run during collection')
                    collection_checks += 1
                collection_previous[index] = current
            else:
                collection_previous.pop(index, None)
        observer = rows[2]['vdf']
        # A ticket can be verified in a block before its separate message arrives.
        # Audit proves the joining node sent its first ticket to another producer.
        minimum_epoch = 34 if case.config.get('work_proof_version') == 2 else 6
        if not (all(row['vdf']['epoch'] >= minimum_epoch and row['chain_transactions'] == 2 for row in rows)
                and observer['work_ticket_cache_size'] >= 2 and case.public[3] in observer['producers']):
            return False
        evidence = FullGroupElection(case, rows)
        if not evidence:
            return False
        case.report['full_group_election'] = evidence
        return rows

    rows = case.Wait(elected, 'network proof verification, four-group history and elected next round')
    Require(collection_checks > 0, 'Observed collection without ticket proof verification')
    case.report['collection_checks'] = collection_checks
    Require(legacy_tickets, 'Legacy type 50 request returns full Work tickets')
    case.report['legacy_ticket_count'] = len(legacy_tickets)
    for counter in ('work_inventory_sent', 'work_inventory_received', 'work_ticket_requests_sent', 'work_ticket_bodies_sent'):
        Require(sum(row[counter] for row in rows) > 0, 'Work inventory protocol exercised: ' + counter)
    Require(all(row['work_ticket_inventory'] == 1 for row in rows), 'Work inventory capability advertised')
    Require(all(row['vdf']['work_verify_threads'] == (case.work_verify_threads or 2) and
                row['vdf']['work_verify_separate'] == bool(case.work_verify_threads) and
                row['tx_postprocess_threads'] == 1 and not row['committee_tx_relay'] for row in rows),
            'Configured proof executor, transaction postprocessing and committee relay settings')
    Require(rows[2]['vdf']['work_computed'] == 0, 'Observer only verifies received Work tickets')
    case.report['snapshots']['before_stop'] = {str(i): row for i, row in enumerate(rows)}
    case.Check('observer verifies historical tickets and the joining node enters the committee')
    case.Stop()
    if case.config.get('work_proof_version') == 2:
        expected = {i: rows[i]['vdf']['work_completed'] for i in (0, 1, 3)}
        Require(all(value >= 32 and value % 8 == 0 for value in expected.values()),
                'Producers completed four fixed Work groups before restart')
        case.Start()
        def restored():
            current = {i: case.Stats(i)['vdf'] for i in expected}
            return current if all(value['work_proof_version'] == 2 and value['work_completed'] >= expected[i] and
                                  value['work_disk_hits'] >= expected[i] for i, value in current.items()) else False
        recovered = case.Wait(restored, 'verify saved Work groups and resume after restart', timeout=20)
        Require(all(value['work_computed'] <= 7 for value in recovered.values()),
                'Restart recomputed more than the unfinished eight-round group')
        case.report['work_restored'] = recovered
        case.Check('restart verifies complete Work groups and recomputes at most seven tail outputs')
        case.Stop()
    case.Start(producers=())
    case.Wait(case.Converged, 'four persistent nodes converge after production stops', timeout=20)
    blocks = case.Chain()
    case.report['audit'] = Audit(case, blocks)
    case.report['accounts'] = case.AuditState(blocks, range(len(case.keys)))
    case.Check('a current committee member first includes the joining node ticket received over the network')
    case.Check('four historical proof groups are written in signed blocks and elect the following committee')
    case.Check('four restarted nodes share the canonical chain, balances and nonces')


def Main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bin', type=Path, required=True)
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('--timeout', type=float, default=90)
    parser.add_argument('--budget', type=float, default=120)
    parser.add_argument('--proof-version', type=int, choices=(1, 2), default=1)
    parser.add_argument('--work-verify-threads', type=int, choices=(0, 1, 2), default=0)
    args = parser.parse_args()
    if args.timeout <= 0 or args.budget <= 0:
        parser.error('--timeout and --budget must be positive')
    binary, work = args.bin.resolve(), args.work.resolve()
    Require((binary / ExeName('boost')).is_file(), 'Node binary missing')
    work.mkdir(parents=True, exist_ok=False)
    started = time.monotonic()
    case = WorkCase(binary, work, args.timeout, started + args.budget, args.proof_version, args.work_verify_threads)
    try:
        Exercise(case)
        case.report['status'] = 'passed'
    except BaseException as error:
        case.report.update(status='failed', error=repr(error), traceback=traceback.format_exc())
        raise
    finally:
        case.report['elapsed_seconds'] = time.monotonic() - started
        try:
            case.Finish()
        except BaseException as error:
            case.report.update(status='failed', cleanup_error=repr(error))
            Json(case.work / 'result.json', case.report)
            raise
    print(json.dumps({'status': case.report['status'], 'result': str(case.work / 'result.json'),
                      'elapsed_seconds': case.report['elapsed_seconds'], 'audit': case.report['audit']}))


if __name__ == '__main__':
    Main()

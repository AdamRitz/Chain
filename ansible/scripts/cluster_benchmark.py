"""Run fixed-data native-transfer tests on an Ansible-managed sparse graph."""
import argparse
import collections
import concurrent.futures
import hashlib
import json
import math
from pathlib import Path
import re
import socket
import statistics
import subprocess
import struct
import sys
import threading
import time
import traceback
from types import SimpleNamespace

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'Test'))
import Cluster as ExistingCluster
import Experiments as Experiments
from TransactionIngress import OrdinaryIngress
from cluster_plan import MakePlan


def Save(path, value):
    path.write_text(json.dumps(value, indent=2) + '\n', encoding='utf-8')


def Digest(path):
    value = hashlib.sha256()
    with Path(path).open('rb') as source:
        for chunk in iter(lambda: source.read(1024 * 1024), b''):
            value.update(chunk)
    return value.hexdigest()


def ProbeReady(node, timeout):
    """One absolute deadline covers connect, frame header and complete response."""
    deadline = time.monotonic() + timeout
    with socket.create_connection((node['host'], node['port']), timeout=timeout) as connection:
        def Read(count):
            data = bytearray()
            while len(data) < count:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise TimeoutError('Node readiness query timed out')
                connection.settimeout(remaining)
                chunk = connection.recv(count - len(data))
                if not chunk:
                    raise ConnectionError('Node readiness response ended early')
                data.extend(chunk)
            return bytes(data)
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError('Node readiness connection timed out')
        connection.settimeout(remaining)
        connection.sendall(b'\x02' + struct.pack('<BI', 13, 0))
        kind, size = struct.unpack('<BI', Read(5))
        if kind != 14 or size > ExistingCluster.MAX_STATS_RESPONSE_BYTES:
            raise ValueError('Invalid node readiness response')
        stats = json.loads(Read(size))
        if stats.get('failed') is not False:
            raise RuntimeError('Node reported an execution failure')
        return stats


def AnsibleErrors(stdout, stderr):
    """Classify failures without retaining raw output or credential values."""
    text = (stdout or '') + '\n' + (stderr or '')
    patterns = [('Permission denied', 'SSH authentication failed; check the inventory credentials'),
                ('Host key verification failed', 'SSH host key check failed; update the verified known_hosts entry'),
                ('UNREACHABLE!', 'Ansible could not reach one or more inventory hosts'),
                ('Connection timed out', 'SSH connection timed out'),
                ('undefined variable', 'An Ansible variable is missing'),
                ("couldn't resolve module", 'An Ansible module is unavailable in the controller environment'),
                ('Syntax Error', 'Ansible could not parse a playbook or variable file')]
    return [message for pattern, message in patterns if pattern.lower() in text.lower()]


def ValidateSettings(settings):
    if not isinstance(settings, dict):
        raise ValueError('node_settings must be an object')
    forbidden = {'data', 'genesis', 'metrics', 'config', 'port', 'bind', 'seed', 'seeds-file',
                 'peer-discovery', 'max-peers', 'max-connections', 'target-peers', 'backup-seed',
                 'relay-transactions', 'run-seconds', 'stop-file', 'vdf-key', 'vdf-bootstrap-produce', 'block-tx-step', 'test-funding'}
    if any(not isinstance(key, str) or not re.fullmatch(r'[a-z][a-z0-9-]+', key) or key in forbidden or
           not isinstance(value, (str, int, float, bool)) for key, value in settings.items()):
        raise ValueError('Node settings cannot replace lifecycle, topology or identity arguments')


class RuntimeSettingsError(ValueError):
    pass


def ValidateRuntimeSettings(settings, rows):
    """Reject an old binary or a different executor/relay configuration before sending load."""
    if 'work-fixed-start-round' in settings:
        for index, row in enumerate(rows):
            work = row.get('vdf', {})
            if (work.get('work_fixed_start_round') != settings['work-fixed-start-round'] or
                    work.get('work_fixed_start_slot') != settings['work-fixed-start-slot'] or
                    row.get('db_wal_enabled') is not False):
                raise RuntimeSettingsError(f'Node {index} fixed schedule or WAL setting differs')
    if 'work-deferred-start-round' in settings:
        start = settings['work-deferred-start-round']
        for index, row in enumerate(rows):
            work = row.get('vdf', {})
            epoch = work.get('epoch')
            expected_version = 3 if isinstance(epoch, int) and epoch >= start else 2
            if work.get('work_deferred_start_round') != start or work.get('work_election_version') != expected_version:
                raise RuntimeSettingsError(f'Node {index} has a different Work upgrade round or protocol')
    if 'work-verify-threads' not in settings:
        return
    requested = settings['work-verify-threads']
    threads = settings.get('compute-threads', 2)
    expected = {'shared_compute': bool(settings.get('shared-compute', 1)), 'compute_threads': threads,
                'work_verify_separate': requested != 0,
                'tx_postprocess_threads': settings.get('tx-postprocess-threads', 1)}
    for option, field in (('committee-tx-relay', 'committee_tx_relay'), ('tx-push-peers', 'tx_push_peers')):
        if option in settings:
            expected[field] = settings[option]
    for index, row in enumerate(rows):
        if any(row.get(key) != value for key, value in expected.items()) or row.get('work_verify_pool', {}).get('threads') != (requested or threads):
            raise RuntimeSettingsError(f'Node {index} executor or transaction relay settings differ from this test')


class LowTpsStop:
    """Stop when low TPS and increasing backlog persist for at least two minutes."""
    def __init__(self, rate, warmup, *, ratio=.7, start=30, window=15, windows=3, slow_seconds=120):
        if not math.isfinite(slow_seconds) or slow_seconds < 120:
            raise ValueError('early_stop_slow_seconds must be at least 120 seconds')
        self.rate, self.warmup, self.ratio = rate, warmup, ratio
        self.start, self.window, self.windows = start, window, windows
        self.slow_seconds = slow_seconds
        self.previous, self.slow = None, []

    def __call__(self, point):
        if not point.get('common') or point['seconds'] < self.warmup + self.start:
            return None
        current = {'seconds': point['seconds'], 'transactions': point['common']['transactions'],
                   'backlog': point['sent'] - point['common']['transactions']}
        nodes = point.get('nodes', [])
        if nodes and all(isinstance(row.get('head_sampled_at_us'), (int, float)) and
                math.isfinite(row['head_sampled_at_us']) and isinstance(row.get('chain_transactions'), int)
                for row in nodes):
            current['nodes'] = [(row['head_sampled_at_us']/1e6, row['chain_transactions']) for row in nodes]
        if self.previous is None:
            self.previous = current
            return None
        elapsed = current['seconds'] - self.previous['seconds']
        if elapsed < self.window:
            return None
        duration = elapsed
        common_throughput = (current['transactions'] - self.previous['transactions']) / elapsed
        throughput = common_throughput
        rates = None
        if 'nodes' in current or 'nodes' in self.previous:
            if len(current.get('nodes', [])) != len(self.previous.get('nodes', [])):
                self.previous, self.slow = current, []
                return None
            differences = [(now[0]-before[0], now[1]-before[1])
                           for now, before in zip(current['nodes'], self.previous['nodes'])]
            if any(seconds < 0 or count < 0 for seconds, count in differences):
                self.previous, self.slow = current, []
                return None
            # Cached rows do not create new intervals. The controller may have
            # spent seconds finding a common block after these heads were read.
            if any(seconds < self.window for seconds, count in differences):
                return None
            rates = [count/seconds for seconds, count in differences]
            throughput = min(rates)
            duration = min(duration, min(seconds for seconds, count in differences))
        growth = current['backlog'] - self.previous['backlog']
        record = {'begin_seconds': self.previous['seconds'], 'end_seconds': current['seconds'],
                  'tps': throughput, 'common_tps': common_throughput, 'backlog_growth': growth,
                  'duration_seconds': duration}
        if rates is not None:
            record.update(node_median_tps=statistics.median(rates), slowest_node_index=rates.index(throughput),
                          time_source='node_head_sample')
        self.previous = current
        if throughput < self.rate * self.ratio and growth > 0:
            self.slow.append(record)
        else:
            self.slow.clear()
        slow_duration = sum(row['duration_seconds'] for row in self.slow)
        if len(self.slow) < self.windows or slow_duration < self.slow_seconds:
            return None
        return {'reason': 'TPS below threshold and transaction backlog increased in consecutive windows',
                'threshold_tps': self.rate * self.ratio, 'slow_seconds': slow_duration,
                'required_slow_seconds': self.slow_seconds, 'windows': list(self.slow)}


def ProcessGuardSeconds(context):
    rates = context.get('rates') or [context['rate']]
    # 300 s file prefill plus 300 s for state checks and cleanup. Each load
    # may spend 35 s finishing socket delivery after its measurement window.
    budget = len(rates)*(context['warmup']+context['duration']+context['drain_seconds']+35+300)
    budget += context.get('readiness_timeout', 300)+context.get('consensus_timeout', 300)+300
    return max(3600, math.ceil(budget))


def Validate(context):
    for key in ('inventory', 'plan', 'dataset', 'genesis', 'output', 'ansible_dir', 'ansible_playbook'):
        if not isinstance(context.get(key), str) or not Path(context[key]).is_absolute():
            raise ValueError(key + ' must be an absolute path')
    if not isinstance(context.get('inventories', [context['inventory']]), list) or not context.get('inventories', [context['inventory']]) or any(
            not isinstance(path, str) or not Path(path).is_absolute() for path in context.get('inventories', [context['inventory']])):
        raise ValueError('Inventory sources must be a nonempty list of absolute paths')
    for key in ('run', 'release_id'):
        if not re.fullmatch(r'[A-Za-z0-9_-]{1,60}', context.get(key, '')):
            raise ValueError('Invalid ' + key)
    if not re.fullmatch(r'[0-9a-f]{32}', context.get('owner', '')):
        raise ValueError('A run ownership token is required')
    for key in ('dataset', 'genesis'):
        if Digest(context[key]) != context.get(key + '_sha256'):
            raise ValueError(key + ' SHA256 mismatch')
    if not re.fullmatch(r'[0-9a-f]{64}', context.get('binary_sha256', '')):
        raise ValueError('A pinned binary SHA256 is required')
    for key, lower, upper in (('rate', 1, 10000000), ('wallets', 1, 100000), ('forks', 1, 128),
                              ('query_workers', 1, 128), ('batch', 1, 10000)):
        if type(context.get(key)) is not int or not lower <= context[key] <= upper:
            raise ValueError('Invalid ' + key)
    for key, lower, upper in (('duration', .1, 7200), ('warmup', 0, 600), ('drain_seconds', .1, 600),
                              ('poll_seconds', .01, 60), ('sample_hz', .1, 128), ('metrics_period', .1, 60)):
        value = context.get(key)
        if isinstance(value, bool) or not isinstance(value, (int, float)) or not math.isfinite(value) or not lower <= value <= upper:
            raise ValueError('Invalid ' + key)
    if context.get('timeline_compression', 'none') not in ('none', 'gzip'):
        raise ValueError('Invalid timeline_compression')
    Experiments.ValidateReadOptions(context.get('read_buffer_mib', 64), context.get('read_prefill_mib', 32))
    allowance = context.get('database_bytes_per_tx', 1024)
    if type(allowance) is not int or not 176 <= allowance <= 4096:
        raise ValueError('Invalid database_bytes_per_tx')
    readiness = context.get('readiness_timeout', 300)
    if isinstance(readiness, bool) or not isinstance(readiness, (int, float)) or not math.isfinite(readiness) or not 1 <= readiness <= 600:
        raise ValueError('Invalid readiness_timeout')
    consensus_timeout = context.get('consensus_timeout', readiness)
    if (isinstance(consensus_timeout, bool) or not isinstance(consensus_timeout, (int, float)) or
            not math.isfinite(consensus_timeout) or not 1 <= consensus_timeout <= 2400):
        raise ValueError('Invalid consensus_timeout')
    rates = context.get('rates') or [context['rate']]
    if (not isinstance(rates, list) or not 1 <= len(rates) <= 20 or len(set(rates)) != len(rates) or
            any(type(rate) is not int or not 1 <= rate <= 10000000 for rate in rates)):
        raise ValueError('Use 1..20 distinct rates in 1..10000000')
    for rate in rates:
        Experiments.ValidateSendWindow(context.get('send_window_ms', 0), rate, context['batch'])
    if type(context.get('bootstrap_producers', 1)) is not int or not 0 <= context.get('bootstrap_producers', 1) <= 64:
        raise ValueError('Invalid bootstrap_producers')
    if type(context.get('early_stop_enabled', True)) is not bool:
        raise ValueError('Invalid early_stop_enabled')
    if type(context.get('ingress_exclude_committee', False)) is not bool:
        raise ValueError('Invalid ingress_exclude_committee')
    for key, default, lower, upper in (('early_stop_ratio', .7, .01, .99),
            ('early_stop_start_seconds', 30, 0, 600), ('early_stop_window_seconds', 15, .1, 600),
            ('early_stop_slow_seconds', 120, 120, 3600),
            ('max_backlog_growth', 10, 0, 10000000)):
        value = context.get(key, default)
        if isinstance(value, bool) or not isinstance(value, (int, float)) or not math.isfinite(value) or not lower <= value <= upper:
            raise ValueError('Invalid ' + key)
    if type(context.get('early_stop_windows', 3)) is not int or not 1 <= context.get('early_stop_windows', 3) <= 20:
        raise ValueError('Invalid early_stop_windows')
    if ProcessGuardSeconds(context) > 14400:
        raise ValueError('Load, file prefill and cleanup exceed the four-hour process guard')
    count = sum(math.ceil(rate*(context['warmup'] + context['duration'])) for rate in rates)
    if count < 1 or Path(context['dataset']).stat().st_size % 176 or Path(context['dataset']).stat().st_size < count * 176:
        raise ValueError('Prepared dataset is too small')
    plan = json.loads(Path(context['plan']).read_text(encoding='utf-8'))
    keys = {'id', 'host', 'ansible_host', 'ansible_user', 'ansible_port', 'port', 'bind', 'query_host'}
    rebuilt = MakePlan([{key: value for key, value in node.items() if key in keys} for node in plan['nodes']],
                       plan['cluster'], plan['requested_degree'], plan['seed'], len(plan['injectors']), plan.get('graph_family'))
    if rebuilt != plan:
        raise ValueError('Plan does not match its deterministic graph')
    if len({node['port'] for node in plan['nodes']}) != 1 or plan['nodes'][0]['port'] == 8089:
        raise ValueError('Benchmark nodes must share one isolated test port other than 8089')
    if context.get('node_ids') != [node['id'] for node in plan['nodes']]:
        raise ValueError('Inventory host order/identities must match the generated plan')
    genesis = json.loads(Path(context['genesis']).read_text(encoding='utf-8'))
    if context.get('ingress_exclude_committee') and (len(plan['nodes']) <= 5 or not genesis.get('vdf', {}).get('enabled', False)):
        raise ValueError('Ordinary ingress requires more than five nodes and VDF consensus')
    funding = context.get('snapshot', {}).get('test_funding')
    if funding:
        from test_funding import Canonical
        funding = Canonical(funding)
        snapshot = context['snapshot']
        if funding['chain_id'] != snapshot['chain_id'] or funding['start_height'] != snapshot['height']+1 or len(funding['accounts']) != context['wallets']:
            raise ValueError('Test funding differs from the snapshot or dataset wallet count')
    if (not funding and len(genesis.get('accounts', [])) != context['wallets']) or type(genesis.get('base_fee')) is not int:
        raise ValueError('Use a sender --prepare genesis with the declared wallet count')
    if genesis.get('vdf', {}).get('work_election'):
        identities = context.get('identity_files', {})
        if set(identities) != set(context['node_ids']) or any(
                not isinstance(path, str) or not Path(path).is_absolute() or not Path(path).is_file()
                for path in identities.values()):
            raise ValueError('Every Work node requires its own prepared identity file')
        from nacl.signing import SigningKey
        keys = [bytes(SigningKey(bytes.fromhex(Path(identities[node]).read_text().strip())).verify_key).hex()
                for node in context['node_ids']]
        if len(set(keys)) != len(keys) or keys[:5] != genesis['vdf'].get('bootstrap_producers'):
            raise ValueError('Work identities must be distinct and match the bootstrap committee')
        snapshot = context.get('snapshot', {})
        if snapshot:
            from work_snapshot import File, Hash, WorkParameters
            minimum_height = 1+(1+genesis['vdf']['work_groups']*genesis['vdf']['work_group_size'])*160
            if (snapshot.get('schema') != 1 or snapshot.get('transactions') != 0 or
                    type(snapshot.get('height')) is not int or snapshot['height'] < minimum_height or
                    snapshot.get('rounds') != (snapshot['height']-1)//160 or
                    snapshot.get('iterations') != genesis['vdf']['work_iterations'] or
                    snapshot.get('proof_version', 1) != genesis['vdf'].get('work_proof_version', 1) or
                    WorkParameters(snapshot) != WorkParameters(genesis['vdf']) or
                    set(snapshot.get('work_archives', {})) != set(context['node_ids'])):
                raise ValueError('Invalid prepared Work snapshot metadata')
            Hash(snapshot['chain_id']); Hash(snapshot['head'])
            if Digest(File(snapshot['ledger_archive'])) != Hash(snapshot['ledger_sha256']):
                raise ValueError('Prepared ledger archive changed')
            for node, key in zip(context['node_ids'], keys):
                work = snapshot['work_archives'][node]
                if work.get('public_key') != key or Digest(File(work['archive'])) != Hash(work['sha256']):
                    raise ValueError('Prepared Work archive changed or belongs to another identity')
    ValidateSettings(context.get('node_settings', {}))
    return plan, genesis


def Arguments(plan, settings, producer_ids=None):
    ValidateSettings(settings)
    result = {}
    for node in plan['nodes']:
        values = {'io-threads': 1, 'verify-threads': 1, 'candidate-threads': 1,
                  'block-verify-threads': 1, 'query-threads': 1, 'sync': 1, 'produce': 1,
                  'experiment-index': 1, 'block-ms': 200, 'max-block-txs': 6000,
                  'clock-sync': 0, **settings, 'port': node['port'], 'bind': node['bind'],
                  'peer-discovery': 0, 'max-peers': len(node['neighbors']) + 4, 'target-peers': len(node['neighbors']),
                  'max-connections': len(node['neighbors']) + 36, 'relay-transactions': 1}
        if producer_ids is not None:
            # Every node keeps its identity and VDF calculation thread. Only the
            # first two epochs restrict which local node creates blocks.
            values['produce'] = 1
            values['vdf-bootstrap-produce'] = int(node['id'] in producer_ids)
        arguments = [part for key, value in values.items() for part in
                     ('--' + key, str(int(value) if isinstance(value, bool) else value))]
        for peer in node['seeds']:
            arguments += ['--seed', peer]
        for peer in node['backup_seeds']:
            arguments += ['--backup-seed', peer]
        result[node['id']] = arguments
    return result


def ConsensusReady(rows, genesis, settings=None):
    """Accept a statistics sweep crossing an epoch boundary, but never bootstrap."""
    config = genesis.get('vdf', {})
    if not config.get('enabled', bool(config)):
        return True
    expected = min(5, len(rows))
    identities = {row.get('vdf', {}).get('public_key') for row in rows}
    committees = {}
    for row in rows:
        state = row.get('vdf', {})
        epoch, producers = state.get('epoch', -1), state.get('producers', [])
        if (not state.get('enabled') or epoch < 2 or len(producers) != expected or
                len(set(producers)) != expected or not set(producers).issubset(identities)):
            return False
        if config.get('producer_rotation') and state.get('producer_rotation') is not True:
            return False
        if config.get('consecutive_blocks', 0) > 0 and (
                state.get('consecutive_blocks') != config['consecutive_blocks'] or
                state.get('producer_timeout_slots') != config.get('producer_timeout_slots', 8)):
            return False
        if config.get('work_election'):
            version = config.get('work_election_version', 1)
            upgrade = (settings or {}).get('work-deferred-start-round')
            if upgrade is not None and epoch >= upgrade:
                version = 3
            samples = config.get('work_groups', 4)*config.get('work_group_size', 8)
            if (not state.get('work_election') or state.get('work_sample_count', 0) != samples or
                    state.get('work_mature_rounds', 0) < samples or state.get('work_completed', 0) < samples or
                    state.get('work_iterations') != config.get('work_iterations', 65536) or
                    state.get('work_proof_version', 1) != config.get('work_proof_version', 1) or
                    state.get('work_election_version', 1) != version or
                    state.get('work_groups') != config.get('work_groups', 4) or
                    state.get('work_group_size') != config.get('work_group_size', 8)):
                return False
        committee = tuple(producers)
        if epoch in committees and committees[epoch] != committee:
            return False
        committees[epoch] = committee
    return True


def MatureElection(rows):
    states = [row.get('vdf', {}) for row in rows]
    if not states or len({row.get('epoch') for row in states}) != 1:
        return None
    first = states[0]
    committee = first.get('next_producers', [])
    if len(committee) != min(5, len(rows)) or len(set(committee)) != len(committee):
        return None
    if first.get('work_election_version', 1) >= 3:
        if not all(row.get('work_election_version') == 3 and row.get('work_next_committee_verified') and
                   row.get('work_next_committee_valid_tickets') == 5 and row.get('next_producers') == committee for row in states):
            return None
        return {'election_epoch': first['epoch'], 'source_epoch': first['epoch'] - 1,
                'committee': committee, 'sample_count': first['work_sample_count']}
    if not all(row.get('election_frozen') and len(row.get('candidates', [])) >= len(committee) and
               row.get('next_producers') == committee for row in states):
        return None
    return {'election_epoch': first['epoch'], 'committee': committee,
            'sample_count': first['work_sample_count']}


def ElectionAdopted(rows, election):
    return bool(election and all(row.get('vdf', {}).get('epoch') == election['election_epoch']+1 and
                                row['vdf'].get('producers') == election['committee'] for row in rows))


class Workers:
    def __init__(self, context, plan):
        self.context, self.plan, self.sequence = context, plan, 0

    def Call(self, action, genesis=None, arguments=None):
        self.sequence += 1
        output = Path(self.context['output']) / f'{self.sequence:02}-{action}'
        output.mkdir()
        variables = dict(self.context.get('extra_vars', {}))
        variables.update(chain_worker_action=action, chain_worker_release_id=self.context['release_id'],
                         chain_run_id=self.context['run'], chain_run_group=self.context['run'],
                         chain_run_owner=self.context['owner'], chain_worker_results_dir=str(output),
                         chain_worker_genesis=genesis or {}, chain_worker_arguments_by_node=arguments or {},
                         chain_guard_seconds=ProcessGuardSeconds(self.context), chain_test_port=self.plan['nodes'][0]['port'])
        if action == 'start' and self.context.get('identity_files'):
            count = sum(math.ceil(rate*(self.context['warmup']+self.context['duration']))
                        for rate in (self.context.get('rates') or [self.context['rate']]))
            variables.update(chain_worker_identity_files=self.context['identity_files'],
                             chain_worker_minimum_free_bytes=1024**3+count*self.context.get('database_bytes_per_tx', 1024))
            if self.context.get('snapshot'):
                variables['chain_worker_snapshot'] = self.context['snapshot']
                variables['chain_worker_test_funding'] = self.context['snapshot'].get('test_funding', {})
        request = output / 'request.json'
        Save(request, variables)
        command = [self.context['ansible_playbook']]
        for inventory in self.context.get('inventories') or [self.context['inventory']]:
            command += ['-i', inventory]
        command += [str(Path(self.context['ansible_dir']) / 'workers.yml'), '--forks', str(self.context['forks'])]
        if self.context.get('extra_vars_file'):
            command += ['-e', '@' + self.context['extra_vars_file']]
        command += ['-e', '@' + str(request)]
        try:
            process = subprocess.run(command, cwd=self.context['ansible_dir'], capture_output=True,
                                     text=True, encoding='utf-8', errors='replace', timeout=3300)
        except subprocess.TimeoutExpired:
            Save(output / 'operation.json', {'returncode': None, 'error': 'Ansible exceeded the 3300 second lifecycle timeout'})
            raise RuntimeError(f'{action}: Ansible timed out; partial starts will be recovered; inspect {output}') from None
        # Structured worker artifacts contain no credentials. Raw Ansible output may.
        result, errors = {}, []
        for node in self.plan['nodes']:
            path = output / (node['id'] + '.json')
            try:
                value = json.loads(path.read_text(encoding='utf-8'))
                if not value.get('ok'):
                    raise RuntimeError(value.get('error', 'worker failed'))
                result[node['id']] = value['result']
            except Exception as error:
                errors.append({'node': node['id'], 'error': str(error)})
        diagnostics = AnsibleErrors(process.stdout, process.stderr) if process.returncode else []
        Save(output / 'operation.json', {'returncode': process.returncode, 'errors': errors, 'diagnostics': diagnostics})
        if errors or process.returncode:
            hint = '; '.join(diagnostics) or 'inspect the per-node worker results and inventory configuration'
            raise RuntimeError(f'{action} failed: {hint}; inspect {output}')
        return result


class CommitteeMonitor:
    """Refresh ingress membership independently of measurement RPCs."""
    def __init__(self, nodes, ingress, workers, interval=1.0):
        self.ingress, self.interval = ingress, interval
        self.clients = [ExistingCluster.NodeClient(node) for node in nodes]
        self.pool = concurrent.futures.ThreadPoolExecutor(max_workers=min(workers, len(nodes)))
        self.stop = threading.Event()
        self.thread = None
        self.updates, self.errors, self.last_error, self.max_refresh_seconds = 0, 0, '', 0.0

    def Refresh(self):
        started = time.monotonic()
        futures = [self.pool.submit(client.Query, 13) for client in self.clients]
        # Finish all queries before the next sweep, including a failed sweep.
        concurrent.futures.wait(futures)
        try:
            rows = [future.result() for future in futures]
            self.ingress.Update(rows)
            self.updates += 1
        finally:
            self.max_refresh_seconds = max(self.max_refresh_seconds, time.monotonic() - started)

    def Run(self):
        while not self.stop.wait(self.interval):
            try:
                self.Refresh()
            except Exception as error:
                self.errors += 1
                self.last_error = str(error)

    def Start(self):
        self.Refresh()
        self.thread = threading.Thread(target=self.Run, name='committee-monitor', daemon=True)
        self.thread.start()

    def Close(self):
        self.stop.set()
        if self.thread:
            self.thread.join()
        self.pool.shutdown(wait=True)
        for client in self.clients:
            client.Close()

    def Describe(self):
        return {'updates': self.updates, 'errors': self.errors, 'last_error': self.last_error,
                'max_refresh_seconds': self.max_refresh_seconds, 'interval_seconds': self.interval,
                'separate_connections': True}


class SparseCluster(ExistingCluster.Cluster):
    def __init__(self, context, plan, genesis):
        nodes = [{'id': node['id'], 'host': node['query_host'], 'port': node['port']} for node in plan['nodes']]
        super().__init__(nodes, context['run'], genesis, context.get('node_settings', {}), context['output'])
        self.test_funding = context.get('snapshot', {}).get('test_funding')
        if self.test_funding:
            from test_funding import Canonical
            self.test_funding = Canonical(self.test_funding)
        self.pool.shutdown(wait=True)
        from concurrent.futures import ThreadPoolExecutor
        self.query_workers = min(context['query_workers'], len(nodes))
        self.pool = ThreadPoolExecutor(max_workers=self.query_workers)
        self.workers, self.plan = Workers(context, plan), plan
        self.touched = False
        self.query_sweeps = []
        self.metrics_period = context['metrics_period']
        self.cached_stats, self.last_stats = None, 0
        self.ordinary_ingress = None
        self.ingress_monitor = None

    def All(self, function, indices=None):
        started = time.monotonic()
        try:
            return super().All(function, indices)
        finally:
            self.query_sweeps.append({'started': started, 'seconds': time.monotonic() - started})

    def RefreshStats(self):
        self.cached_stats = super().Stats()
        self.last_stats = time.monotonic()
        if self.ordinary_ingress and not self.ingress_monitor:
            self.ordinary_ingress.Update(self.cached_stats)
        return self.cached_stats

    def Stats(self):
        if self.cached_stats is None or time.monotonic() - self.last_stats >= self.metrics_period:
            return self.RefreshStats()
        # Full counters are several KB per node. Poll only the 80-byte published
        # head between counter collections; common-prefix and sample checks stay exact.
        def Head(index):
            payload = self.clients[index].Query(19, b'\x01', raw=True)
            if len(payload) != 88:
                raise ValueError('Invalid published-head length')
            height, transactions, sampled_at = struct.unpack_from('<QQQ', payload, 64)
            return {**self.cached_stats[index], 'head': payload[32:64].hex(),
                    'height': height, 'chain_transactions': transactions, 'head_sampled_at_us': sampled_at}
        return self.All(Head)

    def Common(self, stats=None):
        def RefreshCommittee():
            # Finding a common block can require several slow RPC sweeps during
            # a fork. Keep ingress selection current between those sweeps.
            if self.ordinary_ingress and not self.ingress_monitor and time.monotonic() - self.last_stats >= self.ordinary_ingress.max_age / 2:
                self.RefreshStats()
        return super().Common(stats, before_probe=RefreshCommittee)

    def WaitReady(self, indices, timeout=180, probe=ProbeReady):
        waiting = set(indices)
        queue = collections.deque((index, 0) for index in sorted(waiting))
        pending, errors = {}, {}
        deadline = time.monotonic() + timeout
        def ProbeOne(index):
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError('Readiness deadline reached before querying the node')
            return probe(self.nodes[index], min(2.0, remaining))
        try:
            while waiting and time.monotonic() < deadline:
                now = time.monotonic()
                while queue and len(pending) < self.query_workers and queue[0][1] <= now:
                    index, _ = queue.popleft()
                    remaining = deadline - time.monotonic()
                    if remaining <= 0:
                        break
                    future = self.pool.submit(ProbeOne, index)
                    pending[future] = index
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    break
                wake = min(remaining, max(.001, queue[0][1] - time.monotonic())) if queue and len(pending) < self.query_workers else remaining
                if pending:
                    done, _ = concurrent.futures.wait(pending, timeout=wake,
                                                      return_when=concurrent.futures.FIRST_COMPLETED)
                    for future in done:
                        index = pending.pop(future)
                        try:
                            future.result()
                            waiting.remove(index)
                            errors.pop(self.nodes[index]['id'], None)
                        except Exception as error:
                            errors[self.nodes[index]['id']] = f'{type(error).__name__}: {error}'
                            queue.append((index, time.monotonic() + .25))
                else:
                    time.sleep(wake)
        finally:
            for future in pending:
                future.cancel()
        if waiting:
            names = [self.nodes[index]['id'] for index in sorted(waiting)]
            Save(self.output / 'readiness-errors.json', {'timeout_seconds': timeout, 'nodes': names, 'errors': errors})
            raise TimeoutError(f'{len(names)} nodes did not become ready within {timeout}s: {names[:8]}; inspect readiness-errors.json')

    def WaitConnected(self, name):
        timeout = self.workers.context.get('consensus_timeout', self.workers.context.get('readiness_timeout', 300))
        deadline = time.monotonic() + timeout
        error, rows, common, mature_election = '', [], None, None
        snapshot = self.workers.context.get('snapshot', {})
        minimum_election = (snapshot['height']-2)//160+1 if snapshot else 0
        settings = self.workers.context.get('node_settings', {})
        upgrade = settings.get('work-deferred-start-round')
        fixed = settings.get('work-fixed-start-round')
        if upgrade is not None:
            minimum_election = max(minimum_election, upgrade + 1)
        if fixed is not None:
            minimum_election = max(minimum_election, fixed + 1)
        while True:
            try:
                # Force fresh counters here: cached head-only replies retain old VDF lists.
                rows = super().Stats()
                ValidateRuntimeSettings(self.workers.context.get('node_settings', {}), rows)
                if self.test_funding:
                    from test_funding import NetworkId
                    network_id = NetworkId(self.test_funding, settings)
                    if any(row.get('test_funding_enabled') is not True or row.get('network_chain_id') != network_id for row in rows):
                        raise RuntimeSettingsError('Node test funding differs from this run')
                peers_ready = all(not row['failed'] and row['peers'] >= len(node['neighbors'])
                                  for node, row in zip(self.plan['nodes'], rows))
                if self.test_funding:
                    peers_ready = peers_ready and all(row.get('test_funding_issued', 0) > 0 for row in rows)
                if peers_ready and ConsensusReady(rows, self.genesis, settings):
                    common = self.Common(rows)
                    config = self.genesis.get('vdf', {})
                    required = 1 + 2 * int(config.get('epoch_blocks', 32)) if config.get('enabled', bool(config)) else 1
                    if config.get('work_election'):
                        required = 1+(1+config['work_groups']*config['work_group_size'])*config['epoch_blocks']
                        if not ElectionAdopted(rows, mature_election):
                            candidate = MatureElection(rows)
                            if candidate and candidate['election_epoch'] >= minimum_election:
                                mature_election = candidate
                    election_ready = not config.get('work_election') or ElectionAdopted(rows, mature_election)
                    if fixed is not None:
                        # Actual block height no longer counts 160 blocks per round.
                        required = snapshot.get('height', 1) + 1
                    elif upgrade is not None and mature_election:
                        required = max(required, 2 + (mature_election['election_epoch'] + 1) * config['epoch_blocks'])
                    if common and common['height'] >= required and election_ready:
                        Save(self.output / name, {'nodes': rows, 'common': common, 'mature_election': mature_election})
                        self.cached_stats, self.last_stats = None, 0
                        return rows
            except RuntimeSettingsError:
                raise
            except (OSError, ValueError, RuntimeError, ConnectionError) as failure:
                error = str(failure)
            if time.monotonic() >= deadline:
                Save(self.output / 'consensus-readiness-errors.json',
                     {'nodes': rows, 'common': common, 'error': error, 'timeout_seconds': timeout})
                raise TimeoutError('Peer graph and common VDF producer list did not become ready; inspect consensus-readiness-errors.json')
            time.sleep(.5)

    def CheckClock(self):
        samples = [[] for _ in self.nodes]
        for _ in range(3):
            def Probe(index):
                wall, tick = time.time_ns()/1000, time.monotonic_ns()
                token, begin, end = struct.unpack('<QQQ', self.clients[index].Query(27, struct.pack('<Q', tick), raw=True))
                elapsed = (time.monotonic_ns()-tick)/1000
                if token != tick:
                    raise ValueError('Clock probe token mismatch')
                return {'offset_ms': ((begin+end)/2-(wall+elapsed/2))/1000,
                        'round_trip_ms': max(0, elapsed-(end-begin))/1000}
            for group, row in zip(samples, self.All(Probe)):
                group.append(row)
        rows = [min(group, key=lambda row: row['round_trip_ms']) for group in samples]
        self.commit_clock_offsets_us = [row['offset_ms']*1000 for row in rows]
        spread = max(row['offset_ms'] for row in rows)-min(row['offset_ms'] for row in rows)
        Save(self.output/'clock-preflight.json', {'spread_ms': spread, 'limit_ms': 20,
             'nodes': {node['id']: row for node, row in zip(self.nodes, rows)}})
        if spread > 20:
            raise RuntimeError('Node clocks differ by more than 20 ms; synchronize clocks before the next test')

    def Start(self):
        self.touched = True
        config = self.genesis.get('vdf', {})
        count = self.workers.context.get('bootstrap_producers', 1)
        bootstrap = bool(not config.get('work_election') and config.get('producer_rotation') and 0 < count < len(self.nodes))
        producers = {node['id'] for node in self.plan['nodes'][:count]} if bootstrap else None
        machines = self.workers.Call('start', self.genesis, Arguments(self.plan, self.settings, producers))
        if {row['binary_sha256'] for row in machines.values()} != {self.workers.context['binary_sha256']}:
            raise ValueError('Cluster binaries differ from the pinned release')
        Save(self.output / 'machines.json', machines)
        self.WaitReady(range(len(self.nodes)), timeout=self.workers.context.get('readiness_timeout', 300))
        snapshot = self.workers.context.get('snapshot', {})
        if snapshot:
            def CheckSnapshot(index):
                head = self.clients[index].Query(19, raw=True)
                anchor = self.clients[index].Query(29, struct.pack('<Q', snapshot['height']))
                from test_funding import NetworkId, FixedNetworkId
                network_id = NetworkId(self.test_funding, self.settings) if self.test_funding else FixedNetworkId(snapshot['chain_id'], self.settings)
                if (len(head) != 80 or head[:32].hex() != network_id or not isinstance(anchor, dict) or anchor.get('hash') != snapshot['head'] or
                        anchor.get('transactions') != 0):
                    raise ValueError('Restored chain differs from the prepared empty ledger')
                return anchor
            Save(self.output/'snapshot-restored.json', {'nodes': self.All(CheckSnapshot), 'height': snapshot['height']})
        if config.get('work_election'):
            self.CheckClock()
        self.WaitConnected('readiness.json')

    def Close(self):
        if self.ingress_monitor:
            self.ingress_monitor.Close()
        for client in self.clients:
            client.Close()
        self.pool.shutdown(wait=True)
        if self.touched:
            for action in ('stop', 'collect'):
                try:
                    self.workers.Call(action)
                except Exception as error:
                    self.cleanup_errors.append(str(error))
        # cluster_benchmark.yml always runs cleanup-group, including partial starts.


def ResolveFixedSchedule(context, genesis, now_ms=None):
    # Resolve once after package distribution, immediately before all workers
    # restore/start. Prepared plans can be retained overnight without stale time.
    context = dict(context)
    settings = dict(context.get('node_settings', {}))
    if settings.get('work-fixed-start-slot') == 'auto':
        config = genesis['vdf']
        now_ms = int(time.time()*1000) if now_ms is None else now_ms
        settings['work-fixed-start-slot'] = now_ms//config['slot_ms'] + (30000+config['slot_ms']-1)//config['slot_ms']
    if 'work-fixed-start-round' in settings or 'work-fixed-start-slot' in settings:
        start, slot = settings.get('work-fixed-start-round'), settings.get('work-fixed-start-slot')
        config = genesis['vdf']
        if (not config.get('work_election') or type(start) is not int or start < 0 or
                type(slot) is not int or slot <= 0):
            raise ValueError('Fixed schedule requires a valid round and shared start slot')
        snapshot = context.get('snapshot', {})
        if snapshot and (snapshot['height'] != 1+start*config['epoch_blocks']):
            raise ValueError('Activate fixed slots immediately after the retained complete rounds')
        context['node_settings'] = settings
    return context


def Run(context):
    plan, genesis = Validate(context)
    context = ResolveFixedSchedule(context, genesis)
    output = Path(context['output'])
    output.mkdir(parents=True, exist_ok=False)
    Save(output / 'context.json', context)
    cluster = SparseCluster(context, plan, genesis)
    cluster.ordinary_ingress = None
    original = Experiments.Load
    indices = [index for index, node in enumerate(plan['nodes']) if node['id'] in plan['injectors']]

    class InjectorLoad(original):
        def __init__(self, full_cluster, *arguments, **kwargs):
            if full_cluster.ordinary_ingress:
                view = SimpleNamespace(nodes=full_cluster.nodes, offline=full_cluster.offline,
                    select_ingress=full_cluster.ordinary_ingress.Targets,
                    failed_ingress=full_cluster.ordinary_ingress.Failed, ingress_workers=len(indices))
            else:
                view = SimpleNamespace(nodes=[full_cluster.nodes[index] for index in indices], offline=set())
            super().__init__(view, *arguments, **kwargs)

    Experiments.Load = InjectorLoad
    result = {'ok': False, 'status': 'failed', 'nodes': len(plan['nodes']), 'injectors': plan['injectors'], 'graph': plan['graph']}
    phase = 'start'
    try:
        cluster.Start()
        if context.get('ingress_exclude_committee'):
            cluster.ordinary_ingress = OrdinaryIngress(plan['nodes'], plan['injectors'],
                max_age=max(5, 3*context['metrics_period']))
            cluster.ingress_monitor = CommitteeMonitor(cluster.nodes, cluster.ordinary_ingress, cluster.query_workers)
            cluster.ingress_monitor.Start()
        phase = 'benchmark'
        parameters = {key: context[key] for key in ('warmup', 'duration', 'drain_seconds', 'poll_seconds', 'sample_hz', 'batch', 'wallets')}
        parameters.update(ingress='shard', deadline_ms=1000, max_backlog_growth=context.get('max_backlog_growth', 10),
                          read_buffer_mib=context.get('read_buffer_mib', 64), read_prefill_mib=context.get('read_prefill_mib', 32),
                          send_window_ms=context.get('send_window_ms', 0),
                          parallel_ingress=True, timeline_compression=context.get('timeline_compression', 'none'))
        offset, cases = 0, []
        rates = context.get('rates') or [context['rate']]
        for index, rate in enumerate(rates):
            case_output = output / f'{index+1:02}-{rate}' if context.get('rates') else output
            case_output.mkdir(exist_ok=True)
            parameters['dataset_offset'] = offset
            if context.get('early_stop_enabled', True):
                parameters['stop_when'] = LowTpsStop(rate, context['warmup'],
                    ratio=context.get('early_stop_ratio', .7), start=context.get('early_stop_start_seconds', 30),
                    window=context.get('early_stop_window_seconds', 15), windows=context.get('early_stop_windows', 3),
                    slow_seconds=context.get('early_stop_slow_seconds', 120))
            cluster.cached_stats = None
            metrics = Experiments.LoadCase(cluster, {'rate': rate, 'suite': 'throughput'},
                                           parameters, context['dataset'], genesis, case_output)
            result['metrics'] = metrics
            finished = bool(metrics['drained'] and not metrics['unresolved_samples'] and not metrics.get('early_stop'))
            passed = finished and metrics.get('sustainable', False) and metrics.get('p50_ms') is not None and metrics['p50_ms'] <= 1000
            cases.append({'rate': rate, 'dataset_offset': offset, 'completed': finished,
                          'passed': passed, 'metrics': metrics})
            if context.get('rates'):
                Save(case_output/'result.json', cases[-1])
                result['cases'] = cases
                Save(output/'series.json', cases)
            offset += metrics.get('sent_unique', 0)
            result['ok'] = passed if context.get('rates') else finished
            result['status'] = 'stopped_early' if metrics.get('early_stop') else ('complete' if result['ok'] else 'failed')
            if not result['ok']:
                break
        if context.get('rates'):
            result['completed_rates'] = len(cases)
            result['requested_rates'] = rates
            result['cumulative_sent_unique'] = offset
    except Exception as error:
        result.update(error=str(error), phase=phase, error_type=type(error).__name__,
                      error_location=[{'file': Path(frame.filename).name, 'function': frame.name, 'line': frame.lineno}
                                      for frame in traceback.extract_tb(error.__traceback__)])
    finally:
        Experiments.Load = original
        cluster.Close()
        if cluster.ordinary_ingress:
            result['transaction_ingress'] = cluster.ordinary_ingress.Describe()
            result['committee_monitor'] = cluster.ingress_monitor.Describe()
        sweeps = [row['seconds'] for row in cluster.query_sweeps]
        result['query_sweep_seconds'] = {'count': len(sweeps), 'p50': Experiments.Percentile(sweeps, .5),
                                        'p95': Experiments.Percentile(sweeps, .95), 'max': max(sweeps, default=None)}
        result['metrics_period_seconds'] = context['metrics_period']
        Save(output / 'query-sweeps.json', cluster.query_sweeps)
        if cluster.cleanup_errors:
            result.update(ok=False, status='failed', cleanup_errors=cluster.cleanup_errors)
        Save(output / 'result.json', result)
    return result


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--context', type=Path, required=True)
    args = parser.parse_args()
    outcome = Run(json.loads(args.context.read_text(encoding='utf-8')))
    print(json.dumps(outcome))
    raise SystemExit(0 if outcome['ok'] else 1)

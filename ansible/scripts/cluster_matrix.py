"""Prepare A/B/C x N0..N4; explicitly stage once and run one selected case."""
import argparse
import json
from pathlib import Path
import sys

sys.dont_write_bytecode = True
import cluster_quick as quick
from cluster_plan import Inventory, MakePlan
from stage_release import Digest

THREADS = {'A': 0, 'B': 1, 'C': 2}
NETWORKS = {'N0': (8, 3), 'N1': (8, 4), 'N2': (12, 3), 'N3': (12, 4), 'N4': (16, 4)}
COMMON = {'shared-compute': 1, 'compute-threads': 2, 'tx-postprocess-threads': 1,
          'committee-tx-relay': 0, 'work-compute-percent': 100, 'work-pause-while-producing': 1,
          'candidate-threads': 1, 'io-threads': 2, 'query-threads': 1,
          'block-ms': 200, 'max-block-txs': 6000, 'clock-sync': 0}
CONSENSUS = {'work_iterations': 3000000, 'work_groups': 4, 'work_group_size': 16,
             'work_proof_version': 2, 'work_election_version': 2, 'slot_ms': 200,
             'consecutive_blocks': 32, 'epoch_blocks': 160, 'producer_timeout_slots': 2}
NODE_KEYS = {'id', 'host', 'ansible_host', 'ansible_user', 'ansible_port', 'port', 'bind', 'query_host'}


def Read(path):
    return json.loads(Path(path).read_text(encoding='utf-8'))


def Settings(thread, network):
    return {**COMMON, 'work-verify-threads': THREADS[thread], 'tx-push-peers': NETWORKS[network][1]}


def Prepare(nodes, output, cluster='thread-network', seed=1, port=28089, deferred_start_round=None):
    if deferred_start_round is not None and (type(deferred_start_round) is not int or not 1 <= deferred_start_round <= 2**64 - 3):
        raise ValueError('Invalid Work upgrade round')
    rows = [{**row, 'port': port} for row in nodes]
    if len(rows) < 17:
        raise ValueError('N4 requires at least 17 distinct nodes')
    plans = {degree: MakePlan(rows, cluster, degree, seed, 4, 'nested-v1') for degree in (8, 12, 16)}
    output = Path(output).resolve()
    output.mkdir(parents=True, exist_ok=False)
    cases = {}
    for degree, plan in plans.items():
        quick.Save(output / f'plan-{degree}.json', plan)
        quick.Save(output / f'inventory-{degree}.json', Inventory(plan))
    for thread in THREADS:
        for network, (degree, push) in NETWORKS.items():
            name = f'{thread}-{network}'
            settings = output / f'{name}.json'
            options = Settings(thread, network)
            if deferred_start_round is not None:
                options['work-deferred-start-round'] = deferred_start_round
            quick.Save(settings, options)
            plan = output / f'plan-{degree}.json'
            cases[name] = {'thread': thread, 'network': network, 'degree': degree, 'push': push,
                           'settings': settings.name, 'settings_sha256': Digest(settings),
                           'plan': plan.name, 'plan_sha256': Digest(plan)}
    value = {'schema': 1, 'nodes': len(rows), 'consensus': CONSENSUS, 'cases': cases,
             'screen_seconds': 70, 'final_seconds': 300, 'target_tps': 10000,
             'recommended_order': ['A-N0', 'B-N0', 'C-N0', 'B-N1', 'B-N2', 'B-N3', 'B-N4']}
    if deferred_start_round is not None:
        value['deferred_start_round'] = deferred_start_round
    quick.Save(output / 'matrix.json', value)
    return value


def LoadCase(path, name):
    path = Path(path).resolve(strict=True)
    matrix = Read(path)
    if matrix.get('schema') != 1 or matrix.get('consensus') != CONSENSUS:
        raise ValueError('Matrix consensus parameters differ')
    if name not in matrix['cases']:
        raise ValueError('Unknown test case: ' + name)
    case = matrix['cases'][name]
    if name != case['thread'] + '-' + case['network']:
        raise ValueError('Case name differs from its settings')
    def File(key):
        result = (path.parent / case[key]).resolve(strict=True)
        if result.parent != path.parent or Digest(result) != case[key + '_sha256']:
            raise ValueError('Changed matrix file: ' + key)
        return result
    settings, plan = File('settings'), File('plan')
    expected_settings = Settings(case['thread'], case['network'])
    if 'deferred_start_round' in matrix:
        start = matrix['deferred_start_round']
        if type(start) is not int or not 1 <= start <= 2**64 - 3:
            raise ValueError('Invalid Work upgrade round')
        expected_settings['work-deferred-start-round'] = start
    if Read(settings) != expected_settings:
        raise ValueError('Thread, relay or block settings differ from the comparison')
    graph = Read(plan)
    degree, push = NETWORKS[case['network']]
    rows = [{k: v for k, v in node.items() if k in NODE_KEYS} for node in graph['nodes']]
    expected = MakePlan(rows, graph['cluster'], degree, graph['seed'], 4, 'nested-v1')
    if graph != expected or len(rows) != matrix['nodes'] or (case['degree'], case['push']) != (degree, push):
        raise ValueError('Graph differs from its deterministic configuration')
    return matrix, case, plan, settings


def CheckSnapshot(path, deferred_start_round=None):
    snapshot = Read(path)
    genesis = Path(snapshot['genesis'])
    # Snapshot manifests already used by cluster_quick contain absolute paths.
    if not genesis.is_absolute():
        raise ValueError('Snapshot genesis path must be absolute')
    config = Read(genesis).get('vdf', {})
    if any(config.get(key) != value for key, value in CONSENSUS.items()):
        raise ValueError('Snapshot must use Work T=3000000, four groups of 16 and the existing block schedule')
    if deferred_start_round is not None and deferred_start_round <= (snapshot['height'] - 2) // config['epoch_blocks']:
        raise ValueError('Work upgrade must follow the retained history')
    if snapshot.get('height', 0) < 10401:
        raise ValueError('Use the prepared 65-round Work history')


def QuickArguments(args):
    matrix, case, plan, settings = LoadCase(args.matrix, args.case)
    command = ['stage' if args.action == 'stage' else 'test', '--plan', str(plan),
               '--output', str(args.output), '--release-id', args.release_id,
               '--package', str(args.package), '--package-sha256', args.package_sha256,
               '--forks', '32', '--query-workers', '32', '--python', args.python,
               '--ansible-playbook', args.ansible_playbook]
    for inventory in args.inventory:
        command += ['--inventory', str(inventory)]
    if args.extra_vars_file:
        command += ['--extra-vars-file', str(args.extra_vars_file)]
    if args.action == 'stage':
        return command
    if not all((args.work_snapshot, args.sender, args.dataset, args.dataset_genesis, args.dataset_manifest)):
        raise ValueError('Run requires the retained Work snapshot, signed dataset, account genesis, dataset manifest and release sender')
    CheckSnapshot(args.work_snapshot, matrix.get('deferred_start_round'))
    duration = 300 if args.phase == 'final' else 70
    command += ['--staged', '--sender', str(args.sender), '--dataset', str(args.dataset),
                '--dataset-genesis', str(args.dataset_genesis), '--dataset-manifest', str(args.dataset_manifest),
                '--work-snapshot', str(args.work_snapshot), '--node-settings', str(settings),
                '--committee-tx-relay', '0', '--ingress-exclude-committee',
                '--rate', str(args.rate), '--duration', str(duration), '--warmup', '2', '--drain-seconds', '5',
                '--wallets', '1024', '--batch', '128', '--readiness-timeout', '180', '--consensus-timeout', '180',
                '--early-stop-ratio', '.95', '--early-stop-start-seconds', '15',
                '--early-stop-window-seconds', '15', '--early-stop-windows', '2']
    return command


def Result(args, returncode):
    file = args.output / 'benchmark' / 'result.json'
    if not file.is_file():
        return {'case': args.case, 'phase': args.phase, 'passed': False,
                'error': 'Benchmark result missing', 'returncode': returncode}
    raw = Read(file)
    metrics = raw.get('metrics', {})
    duration = 300 if args.phase == 'final' else 70
    tps, p50 = metrics.get('common_commit_tps'), metrics.get('p50_ms')
    complete = (returncode == 0 and raw.get('ok', False) and metrics.get('drained', False)
                and not metrics.get('unresolved_samples') and not metrics.get('early_stop')
                and metrics.get('measurement_seconds', 0) >= duration - 1)
    passed = bool(complete and metrics.get('sustainable', False) and tps is not None and tps >= 10000
                  and p50 is not None and p50 <= 1000)
    return {'case': args.case, 'phase': args.phase, 'requested_seconds': duration,
            'target_rate': args.rate, 'tps': tps, 'p50_ms': p50,
            'measurement_seconds': metrics.get('measurement_seconds'),
            'backlog_growth_per_second': metrics.get('logical_backlog_growth_per_second'),
            'reorganizations': metrics.get('measurement_reorganizations_sum'),
            'passed': passed, 'five_minutes_passed': passed and args.phase == 'final',
            'completed': bool(complete), 'early_stop': metrics.get('early_stop'),
            'sustainable': metrics.get('sustainable'), 'result': str(file), 'returncode': returncode}


def Parser():
    parser = argparse.ArgumentParser(description=__doc__)
    actions = parser.add_subparsers(dest='action', required=True)
    prepare = actions.add_parser('prepare', help='Write 15 configurations; no SSH or nodes are started')
    prepare.add_argument('--nodes', type=Path, required=True)
    prepare.add_argument('--output', type=Path, required=True)
    prepare.add_argument('--cluster', default='thread-network')
    prepare.add_argument('--seed', type=int, default=1)
    prepare.add_argument('--port', type=int, default=28089)
    prepare.add_argument('--deferred-start-round', type=int, help='Activate i+2 elections at this future round while reusing the existing history')
    for action in ('stage', 'run'):
        item = actions.add_parser(action)
        item.add_argument('--matrix', type=Path, required=True)
        item.add_argument('--case', default='B-N0', choices=[f'{t}-{n}' for t in THREADS for n in NETWORKS])
        item.add_argument('--output', type=Path, required=True)
        item.add_argument('--release-id', required=True)
        item.add_argument('--package', type=Path, required=True)
        item.add_argument('--package-sha256', required=True)
        item.add_argument('--inventory', type=Path, action='append', default=[])
        item.add_argument('--extra-vars-file', type=Path)
        item.add_argument('--ansible-playbook', default='ansible-playbook')
        item.add_argument('--python', default='/usr/bin/python3')
        if action == 'run':
            item.add_argument('--phase', choices=('screen', 'final'), default='screen')
            item.add_argument('--rate', type=int, default=10000)
            for name in ('work-snapshot', 'sender', 'dataset', 'dataset-genesis', 'dataset-manifest'):
                item.add_argument('--' + name, type=Path, required=True)
    return parser


def Main():
    args = Parser().parse_args()
    if args.action == 'prepare':
        result = Prepare(Read(args.nodes), args.output, args.cluster, args.seed, args.port, args.deferred_start_round)
        print(json.dumps({'nodes': result['nodes'], 'cases': len(result['cases']),
                          'matrix': str(args.output / 'matrix.json')}))
        return 0
    command = QuickArguments(args)
    import fcntl  # Ansible runs on Linux; preparing configurations also works on Windows.
    with (args.matrix.resolve().parent / 'run.lock').open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        result = quick.Execute(quick.Parser().parse_args(command))
        if args.action == 'run':
            quick.Save(args.output / 'matrix-case.json', {'case': args.case, 'phase': args.phase, 'arguments': command})
            summary = Result(args, result)
            quick.Save(args.output / 'matrix-result.json', summary)
            print(json.dumps(summary))
            return 0 if summary['passed'] else 1
        return result


if __name__ == '__main__':
    raise SystemExit(Main())

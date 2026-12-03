"""Check SSH, optionally clean declared old files, and check space in one run."""
import argparse
import datetime
import json
from pathlib import Path
import subprocess
import time
import uuid


def Command(config, action, output, *, duration=3600, rate=10000, forks=32, limit=None):
    if action not in ('check', 'clean') or not 1 <= duration <= 7200 or not 1 <= rate <= 100000:
        raise ValueError('Invalid readiness action, duration or rate')
    if not 1 <= forks <= 256:
        raise ValueError('Forks must be between 1 and 256')
    inventory = config.get('ready_inventory', config.get('clock_inventory'))
    inventory = [inventory] if isinstance(inventory, str) else inventory
    if not inventory or not all(isinstance(p, str) and Path(p).is_absolute() and Path(p).is_file() for p in inventory):
        raise ValueError('Supply an existing complete ready_inventory or clock_inventory')
    clean = action == 'clean'
    if clean and not (config.get('cleanup_plan') or config.get('cleanup_plan_files')):
        raise ValueError('Clean requires the explicit cleanup plan')
    cost = config.get('database_bytes_per_tx', 512)
    if type(cost) is not int or not 1 <= cost <= 65536:
        raise ValueError('Invalid database_bytes_per_tx')
    output = Path(output).resolve()
    output.mkdir(parents=True, exist_ok=False)
    run_id = 'ready-'+datetime.datetime.now(datetime.timezone.utc).strftime('%Y%m%d-%H%M%S')+'-'+uuid.uuid4().hex[:8]
    variables = {'chain_ready_result_dir': str(output), 'chain_cleanup_run_id': run_id,
        'chain_ready_cleanup': clean, 'chain_python': config.get('python', '/usr/bin/python3'),
        'chain_ready_minimum_free_bytes': rate*(duration+2)*cost+2**30}
    for source, target in [('cleanup_plan', 'chain_cleanup_plan'),
                           ('cleanup_plan_files', 'chain_cleanup_plan_files'),
                           ('cleanup_backup_record', 'chain_cleanup_backup_record_local'),
                           ('cleanup_backup_record_files', 'chain_cleanup_backup_record_files')]:
        if config.get(source):
            variables[target] = config[source]
    path = output/'variables.json'
    path.write_text(json.dumps(variables, indent=2)+'\n', encoding='utf-8')
    command = [config.get('ansible_playbook', 'ansible-playbook')]
    for path in inventory:
        command += ['-i', path]
    command += [str(Path(__file__).resolve().parents[1]/'cluster_ready.yml'), '--forks', str(forks),
                '-e', '@'+str(output/'variables.json')]
    if config.get('extra_vars_file'):
        command += ['-e', '@'+config['extra_vars_file']]
    if limit:
        command += ['--limit', limit]
    return command, variables


def Summary(output, returncode, started):
    output = Path(output)
    variables = json.loads((output/'variables.json').read_text())
    rows = []
    for path in sorted(output.glob('*/connection.json')):
        row = json.loads(path.read_text())
        capacity = path.with_name('space.json')
        if capacity.is_file():
            row.update(json.loads(capacity.read_text())['capacity'])
        cleanup = output/'cleanup'/row['host']/variables['chain_cleanup_run_id']/'result.json'
        if cleanup.is_file():
            result = json.loads(cleanup.read_text())
            row.update(cleanup_ok=result['ok'], removed=sum(p['status']=='removed' for p in result['paths']),
                       already_absent=sum(p['status']=='already_absent' for p in result['paths']))
        row['ready'] = (row['connected'] and row.get('free_bytes', -1) >= variables['chain_ready_minimum_free_bytes']
                        and (not variables['chain_ready_cleanup'] or row.get('cleanup_ok', False)))
        rows.append(row)
    result = {'ok': returncode == 0 and bool(rows) and all(r['ready'] for r in rows),
              'returncode': returncode, 'elapsed_seconds': time.monotonic()-started,
              'nodes': len(rows), 'ready_nodes': sum(r['ready'] for r in rows),
              'failed_nodes': [r['host'] for r in rows if not r['ready']], 'rows': rows,
              'nodes_started': False}
    (output/'summary.json').write_text(json.dumps(result, indent=2)+'\n', encoding='utf-8')
    return result


def Main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('action', choices=['check', 'clean'])
    parser.add_argument('--config', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--duration', type=int, default=3600)
    parser.add_argument('--rate', type=int, default=10000)
    parser.add_argument('--forks', type=int, default=32)
    parser.add_argument('--limit')
    args = parser.parse_args()
    config = json.loads(args.config.read_text(encoding='utf-8'))
    command, _ = Command(config, args.action, args.output, duration=args.duration,
                         rate=args.rate, forks=args.forks, limit=args.limit)
    started = time.monotonic()
    with (args.output/'ansible.log').open('x', encoding='utf-8') as log:
        code = subprocess.run(command, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT).returncode
    result = Summary(args.output, code, started)
    print(json.dumps({k:v for k,v in result.items() if k != 'rows'}))
    return 0 if result['ok'] else 1


if __name__ == '__main__':
    raise SystemExit(Main())

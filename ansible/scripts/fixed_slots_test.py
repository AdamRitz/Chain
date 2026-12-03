"""Prepare, distribute, or run the retained 100-node fixed-slot benchmark."""
import argparse
import json
from pathlib import Path
import sys

import cluster_matrix
import cluster_quick


def Arguments(config, action, output, *, duration=600, rate=10000, staged=False):
    if not 1 <= duration <= 7200 or not 1 <= rate <= 100000:
        raise ValueError('Duration must be 1..7200 seconds and rate 1..100000')
    if 'batch' in config and (type(config['batch']) is not int or not 1 <= config['batch'] <= 10000):
        raise ValueError('Batch must be an integer between 1 and 10000')
    if 'batch' in config and 'batch_ms' in config:
        raise ValueError('Set either batch or batch_ms')
    batch_ms = config.get('batch_ms', 100)
    if type(batch_ms) is not int or not 1 <= batch_ms <= 1000:
        raise ValueError('batch_ms must be an integer between 1 and 1000')
    batch = config.get('batch', max(1, round(rate*batch_ms/1000)))
    if batch > 10000:
        raise ValueError('Batch interval exceeds 10000 transactions at this rate')
    send_window_ms = config.get('send_window_ms', batch*500/rate)
    cluster_quick.ValidateSendWindow(send_window_ms, rate, batch)
    snapshot = json.loads(Path(config['work_snapshot']).read_text(encoding='utf-8'))
    package = json.loads(Path(config['package_manifest']).read_text(encoding='utf-8'))
    matrix = json.loads(Path(config['matrix']).read_text(encoding='utf-8'))
    if matrix.get('nodes') != 100:
        raise ValueError('This entry point requires the complete 100-node inventory')
    values = argparse.Namespace(action='stage' if action == 'stage' else 'run', phase='final',
        rate=rate, matrix=Path(config['matrix']), case='B-N0', output=output,
        release_id=config['release_id'], package=Path(package['package']), package_sha256=package['sha256'],
        inventory=[Path(path) for path in config.get('inventory', [])],
        extra_vars_file=Path(config['extra_vars_file']) if config.get('extra_vars_file') else None,
        ansible_playbook=config.get('ansible_playbook', 'ansible-playbook'), python=config.get('python', '/usr/bin/python3'),
        work_snapshot=Path(config['work_snapshot']), sender=Path(config['sender']),
        dataset=Path(config['dataset']), dataset_genesis=Path(config['dataset_genesis']),
        dataset_manifest=Path(config['dataset_manifest']))
    command = cluster_matrix.QuickArguments(values)
    if action == 'stage':
        return command
    config_genesis = json.loads(Path(snapshot['genesis']).read_text(encoding='utf-8'))['vdf']
    rounds, remainder = divmod(snapshot['height']-1, config_genesis['epoch_blocks'])
    if remainder:
        raise ValueError('The retained history must end on a complete old round')
    index = command.index('--node-settings')+1
    settings = json.loads(Path(command[index]).read_text(encoding='utf-8'))
    settings.update({'work-fixed-start-round': rounds, 'work-fixed-start-slot': 'auto',
                     'db-profile': 1, 'sync': 0, 'committee-tx-relay': 0, 'tx-postprocess-threads': 1})
    # The benchmark resolves auto after distribution, once for the whole cluster.
    settings_file = output.parent/(output.name+'-settings.json')
    settings_file.parent.mkdir(parents=True, exist_ok=True)
    with settings_file.open('x', encoding='utf-8') as file:
        json.dump(settings, file, indent=2)
        file.write('\n')
    command[index] = str(settings_file)
    command[command.index('--duration')+1] = str(duration)
    command[command.index('--batch')+1] = str(batch)
    command[command.index('--consensus-timeout')+1] = '240'
    command += ['--timeline-compression', 'gzip', '--test-funding']
    command += ['--send-window-ms', str(send_window_ms)]
    for option, default in [('read-buffer-mib', 4096), ('read-prefill-mib', 4096), ('drain-seconds', 120),
                            ('database-bytes-per-tx', 512)]:
        value = str(config.get(option.replace('-', '_'), default))
        if '--'+option in command:
            command[command.index('--'+option)+1] = value
        else:
            command += ['--'+option, value]
    if action == 'prepare':
        command[0] = 'prepare'
    if action == 'prepare' or not staged:
        command.remove('--staged')
    return command


def Main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('action', choices=('prepare', 'stage', 'test'))
    parser.add_argument('--config', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--duration', type=int, default=600)
    parser.add_argument('--rate', type=int, default=10000)
    parser.add_argument('--batch-ms', type=int, help='Send one batch per this many milliseconds; default 100')
    parser.add_argument('--send-window-ms', type=float,
                        help='Send each batch within this window; default half of the batch interval, 0 uses uniform pacing')
    parser.add_argument('--read-buffer-mib', type=int, help='Transaction read buffer; default 4096 MiB')
    parser.add_argument('--read-prefill-mib', type=int, help='Fill this much before measurement; default 4096 MiB')
    parser.add_argument('--staged', action='store_true')
    args = parser.parse_args()
    config = json.loads(args.config.read_text(encoding='utf-8'))
    if args.batch_ms is not None:
        config.pop('batch', None)
        config['batch_ms'] = args.batch_ms
    for key in ('read_buffer_mib', 'read_prefill_mib', 'send_window_ms'):
        if getattr(args, key) is not None:
            config[key] = getattr(args, key)
    command = Arguments(config, args.action,
        args.output.resolve(), duration=args.duration, rate=args.rate, staged=args.staged)
    return cluster_quick.Execute(cluster_quick.Parser().parse_args(command))


if __name__ == '__main__':
    raise SystemExit(Main())

"""Package and run the independent VDF comparison through the existing SSH/Ansible channel."""
import argparse
import io
import json
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys
import tarfile
import time

from stage_release import Relative
from vdf_build import ExecutablePath, Hash, SafePath, Save


CMAKE = '''cmake_minimum_required(VERSION 3.16)
project(ChainVdfComparison LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
find_package(Threads REQUIRED)
find_path(GMP_INCLUDE gmp.h REQUIRED)
find_path(GMPXX_INCLUDE gmpxx.h REQUIRED)
find_path(SODIUM_INCLUDE sodium.h REQUIRED)
find_path(JSON_INCLUDE nlohmann/json.hpp REQUIRED)
find_library(GMP_LIBRARY NAMES gmp REQUIRED)
find_library(GMPXX_LIBRARY NAMES gmpxx REQUIRED)
find_library(SODIUM_LIBRARY NAMES sodium REQUIRED)
add_library(chain_vdf STATIC Crypto/VDF.cpp ThirdParty/chiavdf/src/refcode/lzcnt.c)
target_compile_definitions(chain_vdf PRIVATE VDF_MODE=0 FAST_MACHINE=1)
target_include_directories(chain_vdf PRIVATE ThirdParty/chiavdf/src)
target_include_directories(chain_vdf SYSTEM PRIVATE "${GMP_INCLUDE}" "${GMPXX_INCLUDE}")
target_link_libraries(chain_vdf PUBLIC "${GMPXX_LIBRARY}" "${GMP_LIBRARY}" Threads::Threads)
add_executable(work_batch_vdf_benchmark Test/WorkBatchVdfBenchmark.cpp)
target_include_directories(work_batch_vdf_benchmark SYSTEM PRIVATE "${SODIUM_INCLUDE}" "${JSON_INCLUDE}")
target_link_libraries(work_batch_vdf_benchmark PRIVATE chain_vdf "${SODIUM_LIBRARY}" Threads::Threads)
'''


def Identifier(value):
    if not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9_-]{0,79}', value):
        raise ValueError('Use a run ID containing 1..80 letters, digits, underscore or hyphen')
    return value


def Digest(value):
    if not re.fullmatch(r'[0-9a-f]{64}', value):
        raise ValueError('A lowercase SHA256 is required')
    return value


def AddBytes(archive, name, data):
    member = tarfile.TarInfo(name)
    member.size, member.mode, member.mtime = len(data), 0o644, 0
    archive.addfile(member, io.BytesIO(data))


def Prepare(args):
    repo, output = SafePath(args.repo), SafePath(args.output)
    source_commit = getattr(args, 'source_commit', None)
    if source_commit:
        # Snapshot an explicit committed prototype while node integration proceeds in the worktree.
        if not re.fullmatch(r'[0-9a-fA-F]{7,40}', source_commit):
            raise ValueError('source-commit must be a commit hash')
        commit_result = subprocess.run(['git', '-C', str(repo), 'rev-parse', '--verify', source_commit+'^{commit}'],
                                       capture_output=True, text=True, check=True)
        source_commit = commit_result.stdout.strip()
    required = ['Crypto/VDF.cpp', 'Crypto/VDF.h', 'Crypto/WorkBatchVdf.h',
                'Crypto/WorkElection.h', 'Crypto/VdfElection.h', 'Crypto/WorkProofVerifier.h',
                'Test/WorkBatchVdfBenchmark.cpp', 'ThirdParty/chiavdf/LICENSE',
                'ansible/scripts/vdf_batch_benchmark.py', 'ansible/scripts/vdf_build.py',
                'ansible/scripts/stage_release.py']
    if source_commit:
        listing = subprocess.run(['git', '-C', str(repo), 'ls-tree', '-r', '--name-only', source_commit,
                                  'ThirdParty/chiavdf/src'], capture_output=True, text=True, check=True)
        required.extend(listing.stdout.splitlines())
    else:
        third_party = SafePath(repo/'ThirdParty/chiavdf/src')
        for path in sorted(third_party.rglob('*')):
            if path.is_symlink() or not (path.is_dir() or path.is_file()):
                raise ValueError('Unexpected chiavdf source member')
            if path.is_file():
                if path.suffix.lower() in ('.o', '.a', '.so', '.dll', '.exe', '.pyc'):
                    raise ValueError('Compiled file found in chiavdf sources')
                required.append(path.relative_to(repo).as_posix())
    files = {}
    for relative in required:
        if source_commit and not relative.startswith('ansible/scripts/'):
            files[relative] = subprocess.run(['git', '-C', str(repo), 'show', source_commit+':'+relative],
                                            capture_output=True, check=True).stdout
            continue
        path = SafePath(repo/relative)
        if not path.is_file():
            raise ValueError('Required source is missing: '+relative)
        files[relative] = path.read_bytes()
    files['CMakeLists.txt'] = CMAKE.encode()
    # Only public source bytes enter the archive; inventories and identity files are excluded.
    import hashlib
    manifest = {'schema': 1, 'kind': 'independent-vdf-benchmark', 'files': [
        {'path': name, 'bytes': len(data), 'sha256': hashlib.sha256(data).hexdigest()}
        for name, data in sorted(files.items())]}
    commit = subprocess.run(['git', '-C', str(repo), 'rev-parse', 'HEAD'], capture_output=True, text=True)
    manifest['source_commit'] = source_commit or (commit.stdout.strip() if commit.returncode == 0 else None)
    manifest['committed_module_sources'] = bool(source_commit)
    manifest['controller_files_from_worktree'] = True
    output.mkdir(parents=True)  # Existing preparation is retained; choose a new output directory.
    archive = output/'source.tar.gz'
    with tarfile.open(archive, 'x:gz') as target:
        AddBytes(target, 'source-manifest.json', (json.dumps(manifest, indent=2)+'\n').encode())
        for name, data in sorted(files.items()):
            AddBytes(target, 'source/'+name, data)
    result = {'ok': True, 'archive': str(archive), 'sha256': Hash(archive), 'bytes': archive.stat().st_size,
              'source_files': len(files), 'source_commit': manifest['source_commit']}
    Save(output/'package.json', result)
    return result


def Extract(archive, expected, destination):
    archive, destination = SafePath(archive), SafePath(destination)
    if Hash(archive) != Digest(expected):
        raise ValueError('Source archive SHA256 mismatch')
    destination.mkdir()
    names, total = set(), 0
    with tarfile.open(archive, 'r:gz') as package:
        for member in package:
            relative = Relative(member.name)
            if not member.isfile() or member.name in names or member.size > 32*1024**2:
                raise ValueError('Source archive contains a non-regular, repeated or oversized member')
            if member.name != 'source-manifest.json' and relative.parts[0] != 'source':
                raise ValueError('Unexpected source archive member')
            names.add(member.name)
            total += member.size
            if len(names) > 1000 or total > 128*1024**2:
                raise ValueError('Source archive exceeds module limits')
            path = destination/str(relative)
            path.parent.mkdir(parents=True, exist_ok=True)
            with path.open('xb') as output:
                shutil.copyfileobj(package.extractfile(member), output)
    manifest = json.loads((destination/'source-manifest.json').read_text(encoding='utf-8'))
    if manifest.get('schema') != 1 or manifest.get('kind') != 'independent-vdf-benchmark':
        raise ValueError('Unexpected source manifest')
    declared = {'source-manifest.json'}
    for row in manifest['files']:
        name = 'source/'+str(Relative(row['path']))
        path = destination/name
        if name in declared or path.stat().st_size != row['bytes'] or Hash(path) != Digest(row['sha256']):
            raise ValueError('Source member differs from manifest: '+name)
        declared.add(name)
    if names != declared:
        raise ValueError('Source archive differs from manifest')
    if (destination/'source/CMakeLists.txt').read_text(encoding='utf-8') != CMAKE:
        raise ValueError('Source bundle uses a different standalone build definition')
    return manifest


def ProcessStart(pid):
    try:
        text = Path('/proc')/str(pid)/'stat'
        return text.read_text().rsplit(')', 1)[1].split()[19]
    except (OSError, IndexError):
        return None


def RunPath(root, run):
    return SafePath(SafePath(root)/Identifier(run))


def Status(args):
    directory = RunPath(args.root, args.run_id)
    if not directory.is_dir():
        return {'ok': False, 'status': 'absent', 'run_id': args.run_id}
    completed = directory/'completed.json'
    if completed.is_file():
        return json.loads(completed.read_text(encoding='utf-8'))
    state = json.loads((directory/'state.json').read_text(encoding='utf-8'))
    state['running'] = ProcessStart(state['pid']) == state['process_start'] and state['process_start'] is not None
    return state


def CpuList(text):
    allowed = sorted(os.sched_getaffinity(0))
    if text:
        if not re.fullmatch(r'\d+(,\d+)*', text):
            raise ValueError('Use comma-separated CPU numbers')
        chosen = [int(value) for value in text.split(',')]
        if len(chosen) != 2 or len(set(chosen)) != 2 or not set(chosen).issubset(allowed):
            raise ValueError('Select two distinct CPUs allowed for this process')
    else:
        # Prefer different physical cores when sysfs topology is available.
        chosen, cores = [], set()
        for cpu in allowed:
            topology = Path('/sys/devices/system/cpu')/('cpu'+str(cpu))/'topology'
            try:
                core = ((topology/'physical_package_id').read_text().strip(),
                        (topology/'core_id').read_text().strip())
            except OSError:
                core = ('unknown', str(cpu))
            if core not in cores:
                chosen.append(cpu)
                cores.add(core)
            if len(chosen) == 2:
                break
        if len(chosen) != 2:
            chosen = allowed[:2]
        if len(chosen) != 2:
            raise ValueError('The comparison requires two available CPUs')
    return chosen


def Command(command, path, environment, timeout, required=True):
    with path.open('x', encoding='utf-8') as output:
        output.write(json.dumps([str(value) for value in command])+'\n')
        output.flush()
        result = subprocess.run([str(value) for value in command], stdout=output, stderr=subprocess.STDOUT,
                                env=environment, timeout=timeout, check=False)
    if required and result.returncode:
        raise RuntimeError('Command returned %d; see %s' % (result.returncode, path))
    return result.returncode


def Run(args):
    if sys.platform != 'linux':
        raise ValueError('run is executed on the Linux benchmark host')
    root, directory = SafePath(args.root), RunPath(args.root, args.run_id)
    archive, cc, cxx = SafePath(args.archive), ExecutablePath(args.cc), ExecutablePath(args.cxx)
    cpus = CpuList(args.cpus)
    request = {'archive_sha256': Digest(args.archive_sha256), 'cc': str(cc), 'cxx': str(cxx),
               'cpus': cpus, 'iterations': args.iterations, 'rounds': args.rounds, 'verify_repeats': args.verify_repeats,
               'include_dirs': [str(SafePath(path)) for path in args.include_dir],
               'library_dirs': [str(SafePath(path)) for path in args.library_dir],
               'library_path': args.library_path, 'jobs': args.jobs, 'timeout_seconds': args.timeout_seconds}
    if directory.exists():
        existing = json.loads((directory/'request.json').read_text(encoding='utf-8'))
        if existing != request:
            raise ValueError('Run ID already belongs to a different request; use a new run ID')
        return Status(args)
    root.mkdir(parents=True, exist_ok=True)
    directory.mkdir()
    Save(directory/'request.json', request)
    (directory/'logs').mkdir()
    (directory/'results').mkdir()
    state = {'ok': False, 'run_id': args.run_id, 'pid': os.getpid(), 'process_start': ProcessStart(os.getpid()),
             'started_unix': time.time(), 'status': 'preparing'}
    Save(directory/'state.json', state)
    environment = dict(os.environ, PYTHONDONTWRITEBYTECODE='1', LC_ALL='C')
    if args.library_path:
        environment['LD_LIBRARY_PATH'] = args.library_path
    else:
        environment.pop('LD_LIBRARY_PATH', None)
    result = dict(state)
    try:
        manifest = Extract(archive, args.archive_sha256, directory/'package')
        Save(directory/'source-manifest.json', manifest)
        facts = {'platform': platform.platform(), 'machine': platform.machine(), 'python': sys.version,
                 'logical_cpus': os.cpu_count(), 'allowed_cpus': sorted(os.sched_getaffinity(0)), 'selected_cpus': cpus,
                 'disk_free_bytes': shutil.disk_usage(directory).free,
                 'compiler_sha256': Hash(cxx), 'c_compiler_sha256': Hash(cc)}
        Save(directory/'machine.json', facts)
        for name, command in [('cpu', ['lscpu']), ('compiler', [cxx, '--version']), ('cmake', ['cmake', '--version'])]:
            Command(command, directory/'logs'/(name+'.log'), environment, 30)
        source, build = directory/'package/source', directory/'build'
        configure = ['cmake', '-S', source, '-B', build, '-G', 'Unix Makefiles', '-DCMAKE_BUILD_TYPE=Release',
                     '-DCMAKE_C_COMPILER='+str(cc), '-DCMAKE_CXX_COMPILER='+str(cxx),
                     '-DCMAKE_C_FLAGS_RELEASE=-O2 -DNDEBUG', '-DCMAKE_CXX_FLAGS_RELEASE=-O2 -DNDEBUG']
        if request['include_dirs']:
            configure += ['-DCMAKE_INCLUDE_PATH='+';'.join(request['include_dirs'])]
        if request['library_dirs']:
            configure += ['-DCMAKE_LIBRARY_PATH='+';'.join(request['library_dirs'])]
        state['status'] = 'building'; Save(directory/'state.json', state)
        Command(configure, directory/'logs/configure.log', environment, args.timeout_seconds)
        Command(['cmake', '--build', build, '--target', 'work_batch_vdf_benchmark', '-j', str(args.jobs)],
                directory/'logs/build.log', environment, args.timeout_seconds)
        binary = build/'work_batch_vdf_benchmark'
        result['binary_sha256'] = Hash(binary)
        Command(['ldd', binary], directory/'logs/libraries.log', environment, 30)
        prefix = ['taskset', '-c', ','.join(str(cpu) for cpu in cpus), binary]
        state['status'] = 'self-test'; Save(directory/'state.json', state)
        Command(prefix+['--self-test', '--output', directory/'results/self-test.json'],
                directory/'logs/self-test.log', environment, args.timeout_seconds)
        state['status'] = 'benchmark'; Save(directory/'state.json', state)
        output = directory/'results/benchmark.json'
        Command(prefix+['--grouping', 'fixed', '--iterations', str(args.iterations), '--rounds', str(args.rounds),
                        '--verify-repeats', str(args.verify_repeats), '--output', output],
                directory/'logs/benchmark.log', environment, args.timeout_seconds)
        report = json.loads(output.read_text(encoding='utf-8'))
        config = report.get('config', {})
        if (report.get('valid') is not True or config.get('grouping') != 'fixed' or
                config.get('iterations') != args.iterations or config.get('rounds') != args.rounds or
                config.get('verify_repeats') != args.verify_repeats or len(report.get('C_windows', [])) != args.rounds//8):
            raise ValueError('Benchmark result does not match requested parameters')
        result.update(ok=True, status='completed', benchmark_sha256=Hash(output), config=config)
    except Exception as error:
        result.update(ok=False, status='failed', error=str(error))
    finally:
        result['finished_unix'] = time.time()
        result['elapsed_seconds'] = result['finished_unix']-result['started_unix']
        Save(directory/'completed.json', result)
    return result


def Collect(args):
    directory, output = RunPath(args.root, args.run_id), SafePath(args.output)
    status = Status(args)
    if status.get('status') not in ('completed', 'failed'):
        raise ValueError('The run is still active or has not completed')
    files = [path for name in ('logs', 'results') for path in (directory/name).rglob('*') if path.is_file()]
    files += [path for path in directory.glob('*.json') if path.is_file()]
    if any(path.is_symlink() for path in files):
        raise ValueError('Linked evidence file')
    output.parent.mkdir(parents=True, exist_ok=True)
    with tarfile.open(output, 'x:gz') as archive:
        for path in sorted(files):
            AddBytes(archive, path.relative_to(directory).as_posix(), path.read_bytes())
    return {'ok': True, 'run_ok': status['ok'], 'archive': str(output), 'sha256': Hash(output),
            'bytes': output.stat().st_size, 'files': len(files)}


def Main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest='action', required=True)
    prepare = commands.add_parser('prepare')
    prepare.add_argument('--repo', type=Path, default=Path(__file__).resolve().parents[2])
    prepare.add_argument('--output', type=Path, required=True)
    prepare.add_argument('--source-commit', help='Freeze module sources from this commit; controller scripts use the working tree')
    run = commands.add_parser('run')
    run.add_argument('--archive', type=Path, required=True)
    run.add_argument('--archive-sha256', required=True)
    run.add_argument('--cc', type=Path, default=Path('/usr/bin/gcc'))
    run.add_argument('--cxx', type=Path, default=Path('/usr/bin/g++'))
    run.add_argument('--include-dir', type=Path, action='append', default=[])
    run.add_argument('--library-dir', type=Path, action='append', default=[])
    run.add_argument('--library-path', default='')
    run.add_argument('--cpus', help='Two CPU numbers; defaults to two different cores when available')
    run.add_argument('--iterations', type=int, default=65536)
    run.add_argument('--rounds', type=int, default=100)
    run.add_argument('--verify-repeats', type=int, default=5)
    run.add_argument('--jobs', type=int, default=2)
    run.add_argument('--timeout-seconds', type=int, default=1800)
    status = commands.add_parser('status')
    collect = commands.add_parser('collect')
    collect.add_argument('--output', type=Path, required=True)
    for command in (run, status, collect):
        command.add_argument('--root', type=Path, required=True)
        command.add_argument('--run-id', required=True)
    args = parser.parse_args()
    if args.action == 'run' and not (1 <= args.iterations <= 100000000 and 32 <= args.rounds <= 10000 and
                                     1 <= args.verify_repeats <= 1000 and 1 <= args.jobs <= 64 and
                                     30 <= args.timeout_seconds <= 86400):
        parser.error('Invalid benchmark iterations, rounds, repeats, jobs or timeout')
    try:
        result = {'prepare': Prepare, 'run': Run, 'status': Status, 'collect': Collect}[args.action](args)
        print(json.dumps(result))
        return 0 if result.get('ok') or result.get('running') else 1
    except Exception as error:
        print(json.dumps({'ok': False, 'error': str(error)}))
        return 1


if __name__ == '__main__':
    raise SystemExit(Main())

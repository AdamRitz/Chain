"""Audit explicit rebuildable directories; apply only an unchanged saved audit."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import stat
import time


KINDS = {'build', 'venv', 'test_db', 'old_release', 'package_cache'}
KEEP_NAMES = {'source', 'history', 'work-cache', 'work-vdf', 'private', 'keys',
              'dataset', 'datasets', 'results', 'reports', '.git', '.ssh'}


def Digest(value):
    return hashlib.sha256(json.dumps(value, sort_keys=True, separators=(',', ':')).encode()).hexdigest()


def FileHash(path):
    value = hashlib.sha256()
    with path.open('rb') as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b''):
            value.update(chunk)
    return value.hexdigest()


def Read(path):
    with Path(path).open(encoding='utf-8') as source:
        return json.load(source)


def Save(path, value):
    path = Ordinary(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    # Audit and result files are evidence. Never replace a previous run.
    with path.open('x', encoding='utf-8') as output:
        json.dump(value, output, sort_keys=True, indent=2)
        output.write('\n')


def Ordinary(value):
    raw = str(value)
    path = Path(raw)
    if not path.is_absolute() or '..' in raw.split('/') or path == Path('/'):
        raise ValueError('Use an absolute non-root path without ..: ' + raw)
    for parent in (*reversed(path.parents), path):
        if parent.is_symlink():
            raise ValueError('Symbolic links are not allowed: ' + str(parent))
    if path.resolve(strict=False) != path:
        raise ValueError('Path is not canonical: ' + raw)
    return path


def RootAllowed(path):
    return path.parent == Path('/opt') and bool(re.fullmatch(r'(chain|fisco)-[A-Za-z0-9_.-]+', path.name))


def Intersects(left, right):
    return left == right or left in right.parents or right in left.parents


def Keep(name):
    lower = name.lower()
    return (lower in KEEP_NAMES or lower.startswith(('history-', 'history_')) or
            lower.endswith(('.seed', '.key')) or lower in ('id_rsa', 'id_ed25519', 'id_ecdsa') or
            'private-key' in lower or 'private_key' in lower)


def CheckPlan(plan):
    if plan.get('schema') != 1 or not isinstance(plan.get('paths'), list) or not plan['paths']:
        raise ValueError('Plan requires schema=1 and an explicit nonempty paths list')
    roots = [Ordinary(value) for value in plan.get('managed_roots', [])]
    if not roots or len(set(roots)) != len(roots) or any(not RootAllowed(root) or root.exists() and not root.is_dir() for root in roots):
        raise ValueError('Managed roots must be /opt/chain-* or /opt/fisco-* directories')
    protected = [Ordinary(value) for value in plan.get('protected', [])]
    if not protected:
        raise ValueError('Declare the current release and required files in protected')
    paths = []
    for row in plan['paths']:
        if not isinstance(row, dict) or set(row) != {'path', 'kind'} or row['kind'] not in KINDS:
            raise ValueError('Each path requires only path and a supported kind')
        path, kind = Ordinary(row['path']), row['kind']
        if not any(root in path.parents for root in roots):
            raise ValueError('Candidate must be below an explicit managed root: ' + str(path))
        if any(Intersects(path, kept) for kept in protected):
            raise ValueError('Candidate intersects a protected path: ' + str(path))
        if any(Keep(part) for part in path.parts):
            raise ValueError('Candidate contains a preserved directory name: ' + str(path))
        valid = ((kind == 'build' and (path.name == 'build' or path.name == 'CMakeFiles' and path.parent.name == 'build')) or
                 (kind == 'venv' and path.name == 'venv') or
                 (kind == 'test_db' and path.name in ('db', 'database') and
                  any(part in ('test-data', 'tests', 'cases') for part in path.parts)) or
                 (kind == 'old_release' and path.name in ('bin', 'lib') and
                  any(part in ('releases', 'controller', 'local-releases') for part in path.parts[:-2])) or
                 (kind == 'package_cache' and any(path == root / relative for root in roots
                  for relative in ('tools/packages', 'ansible-tools/packages', 'tools/vdf/packages'))))
        if not valid:
            raise ValueError('Path does not match its rebuildable kind: ' + str(path))
        if path.exists() and not path.is_dir():
            raise ValueError('Candidate is not a directory: ' + str(path))
        if kind == 'package_cache' and path.exists():
            for child in path.iterdir():
                if not child.name.endswith('.tar.gz') or not stat.S_ISREG(child.lstat().st_mode):
                    raise ValueError('Package cache may contain only regular *.tar.gz files: ' + str(child))
        if any(Intersects(path, prior) for prior in paths):
            raise ValueError('Candidates overlap: ' + str(path))
        paths.append(path)
    backup = plan.get('backup_record')
    if backup:
        backup = Ordinary(backup)
        if backup.exists() and not backup.is_file() or any(Intersects(backup, path) for path in paths):
            raise ValueError('Backup record must be a file outside removal paths')
    return roots, paths, backup


def Snapshot(path, *, contents=True):
    """Hash regular file contents and inode/type/size/time metadata."""
    path = Ordinary(path)
    if not path.exists():
        return {'state': 'absent', 'real_path': str(path)}
    entries, metadata, total, files, directories, links = [], [], 0, 0, 0, 0

    def Walk(current):
        nonlocal total, files, directories, links
        info = current.lstat()
        relative = current.relative_to(path).as_posix()
        if current != path and Keep(current.name):
            raise ValueError('Candidate contains preserved data: ' + str(current))
        record = [relative, info.st_mode, info.st_dev, info.st_ino, info.st_nlink,
                  info.st_size, info.st_mtime_ns, info.st_ctime_ns]
        if stat.S_ISLNK(info.st_mode):
            # venv/bin/python and venv/lib64 are normal links. Record their
            # spelling; recursive removal unlinks them without following.
            links += 1
            record.append(os.readlink(current))
            metadata.append(list(record))
            entries.append(record)
        elif stat.S_ISDIR(info.st_mode):
            directories += 1
            metadata.append(list(record))
            entries.append(record)
            for child in sorted(current.iterdir()):
                Walk(child)
        elif stat.S_ISREG(info.st_mode):
            files += 1
            total += info.st_size
            metadata.append(list(record))
            if contents:
                record.append(FileHash(current))
            # Catch replacement or writes while reading this member.
            after = current.lstat()
            if (info.st_dev, info.st_ino, info.st_size, info.st_mtime_ns, info.st_ctime_ns) != (
                    after.st_dev, after.st_ino, after.st_size, after.st_mtime_ns, after.st_ctime_ns):
                raise ValueError('Candidate changed during audit: ' + str(current))
            entries.append(record)
        else:
            raise ValueError('Candidate contains a special file: ' + str(current))
        after = current.lstat()
        if (info.st_mode, info.st_dev, info.st_ino, info.st_size, info.st_mtime_ns, info.st_ctime_ns) != (
                after.st_mode, after.st_dev, after.st_ino, after.st_size, after.st_mtime_ns, after.st_ctime_ns):
            raise ValueError('Candidate changed during audit: ' + str(current))

    Walk(path)
    return {'state': 'present', 'real_path': str(path.resolve()), 'files': files, 'directories': directories,
            'bytes': total, 'links': links, 'tree_sha256': Digest(entries),
            'metadata_sha256': Digest(metadata), 'content_hash': 'sha256' if contents else 'metadata',
            'root_inode': path.stat().st_ino}


def Unchanged(path, previous, *, contents=True):
    # Some filesystems give two rapid same-sized writes the same timestamps.
    # Check contents once during apply, then metadata immediately before removal.
    if not contents and previous and previous.get('metadata_sha256'):
        current = Snapshot(path, contents=False)
        return current.get('metadata_sha256') == previous['metadata_sha256']
    current = Snapshot(path)
    if previous and 'metadata_sha256' not in previous:
        current.pop('metadata_sha256', None)
    return current == previous


def References(paths, proc=Path('/proc')):
    """Return only PID, reference kind and candidate path; never log command lines."""
    found = {str(path): [] for path in paths}
    if not proc.is_dir():
        raise RuntimeError('/proc is required to check running processes')

    def Match(pid, source, value, command=False):
        value = value.removesuffix(' (deleted)')
        for path in paths:
            target = str(path)
            matches = bool(re.search(re.escape(target) + r'(?=$|[/\s\x00\"\x27])', value)) if command else (
                value == target or value.startswith(target + '/'))
            if matches:
                record = {'pid': int(pid), 'source': source}
                if record not in found[target]:
                    found[target].append(record)

    def ReadLink(path):
        try:
            return os.readlink(path)
        except (FileNotFoundError, ProcessLookupError):
            return None

    for process in sorted(proc.iterdir()):
        if not process.name.isdigit():
            continue
        try:
            for source in ('exe', 'cwd'):
                value = ReadLink(process / source)
                if value is not None:
                    Match(process.name, source, value)
            try:
                command = (process / 'cmdline').read_bytes().decode(errors='replace')
                Match(process.name, 'cmdline', command, True)
            except (FileNotFoundError, ProcessLookupError):
                pass
            try:
                for descriptor in (process / 'fd').iterdir():
                    value = ReadLink(descriptor)
                    if value is not None:
                        Match(process.name, 'fd', value)
            except (FileNotFoundError, ProcessLookupError):
                pass
            try:
                with (process / 'maps').open(errors='replace') as stream:
                    for line in stream:
                        parts = line.rstrip('\n').split(None, 5)
                        if len(parts) == 6:
                            Match(process.name, 'maps', parts[5].replace('\\040', ' '))
            except (FileNotFoundError, ProcessLookupError):
                pass
        except (FileNotFoundError, ProcessLookupError):
            continue
        except PermissionError as error:
            raise RuntimeError('Cannot inspect process ' + process.name + '; run as root') from error
    return found


def Disk(roots):
    result = {}
    for root in roots:
        existing = root
        while not existing.exists():
            existing = existing.parent
        result[str(root)] = dict(zip(('total', 'used', 'free'), shutil.disk_usage(existing)))
        result[str(root)]['filesystem_path'] = str(existing)
    return result


def Audit(plan):
    roots, paths, backup = CheckPlan(plan)
    present = [path for path in paths if path.exists()]
    references = References(present) if present else {}
    rows = []
    for declared, path in zip(plan['paths'], paths):
        row = dict(declared, process_references=references.get(str(path), []))
        try:
            row['snapshot'] = Snapshot(path)
            row['eligible'] = not row['process_references']
        except (OSError, ValueError) as error:
            row.update(eligible=False, error=str(error))
        rows.append(row)
    result = {'schema': 1, 'action': 'audit', 'created_unix': time.time(), 'plan': plan,
              'backup_sha256': FileHash(backup) if backup and backup.is_file() else None, 'disk': Disk(roots), 'paths': rows}
    result['audit_sha256'] = Digest(result)
    return result


def Apply(audit):
    expected = audit.get('audit_sha256')
    if audit.get('schema') != 1 or audit.get('action') != 'audit' or expected != Digest(
            {key: value for key, value in audit.items() if key != 'audit_sha256'}):
        raise ValueError('Invalid or changed audit file')
    plan = audit['plan']
    roots, paths, backup = CheckPlan(plan)
    if any(path.exists() for path in paths) and (plan.get('backup_complete') is not True or
            not backup or not backup.is_file() or FileHash(backup) != audit['backup_sha256']):
        raise ValueError('A completed unchanged backup record is required before removal')
    if len(audit['paths']) != len(paths):
        raise ValueError('Audit path list differs from plan')
    report = {'schema': 1, 'action': 'apply', 'audit_sha256': expected, 'started_unix': time.time(),
              'disk_before': Disk(roots), 'paths': []}
    present = [path for path in paths if path.exists()]
    references = References(present) if present else {}
    for declared, previous, path in zip(plan['paths'], audit['paths'], paths):
        row = dict(declared)
        try:
            if any(previous.get(key) != value for key, value in declared.items()):
                raise ValueError('Audit row differs from plan')
            Ordinary(path)
            if not path.exists():
                row['status'] = 'already_absent'
            elif not previous.get('eligible'):
                row.update(status='skipped', reason='Audit rejected this path',
                           process_references=previous.get('process_references', []))
            elif not Unchanged(path, previous.get('snapshot')):
                row.update(status='skipped', reason='Directory changed after audit')
            else:
                active = references.get(str(path), [])
                if active:
                    row.update(status='skipped', reason='Running process references this directory', process_references=active)
                else:
                    # Recheck ancestors immediately before fd-based recursive removal.
                    Ordinary(path)
                    if not Unchanged(path, previous['snapshot'], contents=False):
                        row.update(status='skipped', reason='Directory changed during process inspection')
                        report['paths'].append(row)
                        continue
                    if not shutil.rmtree.avoids_symlink_attacks:
                        raise RuntimeError('This Python lacks fd-based safe recursive removal')
                    shutil.rmtree(path)
                    row.update(status='removed', bytes=previous['snapshot']['bytes'], files=previous['snapshot']['files'])
        except (OSError, ValueError, RuntimeError) as error:
            row.update(status='failed', error=str(error))
        report['paths'].append(row)
    report.update(finished_unix=time.time(), disk_after=Disk(roots))
    report['ok'] = all(row['status'] in ('removed', 'already_absent') for row in report['paths'])
    return report


def Main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('action', choices=('audit', 'apply'))
    parser.add_argument('--plan', type=Path)
    parser.add_argument('--audit', type=Path)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    if os.name != 'posix':
        parser.error('Run on the Linux target')
    if args.output.exists() or args.output.is_symlink():
        parser.error('Use a new audit/result output path')
    if args.action == 'audit':
        if not args.plan or args.audit:
            parser.error('audit requires --plan only')
        result = Audit(Read(Ordinary(args.plan)))
    else:
        if not args.audit or args.plan:
            parser.error('apply requires --audit only')
        result = Apply(Read(Ordinary(args.audit)))
    Save(args.output, result)
    ok = result['ok'] if args.action == 'apply' else all(row['eligible'] for row in result['paths'])
    print(json.dumps({'action': args.action, 'output': str(args.output), 'ok': ok,
                      'changed': args.action == 'apply' and any(row['status'] == 'removed' for row in result['paths'])}))
    return 0 if ok else 1


if __name__ == '__main__':
    raise SystemExit(Main())

"""Validate and restore a stopped Work test ledger and per-identity proofs."""
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import struct
import tarfile
import tempfile


def Native(path):
    value = str(path)
    if os.name == 'nt' and not value.startswith('\\\\?\\'):
        value = '\\\\?\\' + str(Path(path).absolute())
    return Path(value)


def Digest(path):
    value = hashlib.sha256()
    with Path(path).open('rb') as source:
        for chunk in iter(lambda: source.read(1024*1024), b''):
            value.update(chunk)
    return value.hexdigest()


def Hash(value):
    if not isinstance(value, str) or not re.fullmatch('[0-9a-f]{64}', value):
        raise ValueError('Snapshot requires a 256-bit hexadecimal hash')
    return value


def File(path):
    path = Path(path)
    if not path.is_absolute() or path.is_symlink() or not path.is_file():
        raise ValueError('Snapshot input must be an absolute ordinary file')
    return path.resolve(strict=True)


def CheckProof(data, round_number, anchor, previous):
    if (len(data) != 346 or data[:6] != b'WORK\x01\x00' or
            struct.unpack_from('<Q', data, 6)[0] != round_number or
            data[14:46] != bytes.fromhex(anchor) or data[46:146] != previous):
        raise ValueError('Work file has incorrect encoding, round, anchor or previous output')
    return data[146:246]


def ProofVersion(value):
    if type(value) is not int or value not in (1, 2):
        raise ValueError('Unsupported Work proof version')
    return value


def WorkParameters(config):
    groups, size = config.get('work_groups', 4), config.get('work_group_size', 8)
    if (type(groups) is not int or not 1 <= groups <= 32 or
            type(size) is not int or not 1 <= size <= 64 or groups * size > 256):
        raise ValueError('Work requires 1..32 groups, 1..64 rounds per group and at most 256 sampled rounds')
    return groups, size


def RecordName(name, version, group_size=8):
    path = PurePosixPath(name)
    kinds = {'proofs': ('work', 346)} if version == 1 else {
        'outputs-v2': ('output', 246), 'groups-v2': ('group', 214 + 132 * group_size)}
    if len(path.parts) != 2 or path.parts[0] not in kinds:
        raise ValueError('Unexpected Work record directory')
    extension, size = kinds[path.parts[0]]
    match = re.fullmatch(r'([0-9]+)-([0-9a-f]{64})\.' + extension, path.name)
    if not match or str(int(match[1])) != match[1]:
        raise ValueError('Invalid Work record file name')
    return path.parts[0], int(match[1]), match[2], size


def CheckRecords(records, rounds, version, expected_anchors=None, *, group_size=8):
    """Check disk encoding and history links; work_prepare/node verify the VDF equations."""
    ProofVersion(version)
    WorkParameters({'work_groups': 1, 'work_group_size': group_size})
    outputs, groups = {}, {}
    for name, data in records.items():
        kind, number, anchor, size = RecordName(name, version, group_size)
        target = groups if kind == 'groups-v2' else outputs
        if len(data) != size or number in target:
            raise ValueError('Invalid or duplicate Work record')
        target[number] = (anchor, data)
    if set(outputs) != set(range(rounds)) or set(groups) != (set(range(rounds//group_size)) if version == 2 else set()):
        raise ValueError('Every identity must have all completed Work rounds and groups')
    previous = bytes(100)
    for number in range(rounds):
        anchor, data = outputs[number]
        if expected_anchors is not None and anchor != expected_anchors[number]:
            raise ValueError('Work record anchor differs from the snapshot')
        if version == 1:
            previous = CheckProof(data, number, anchor, previous)
        else:
            if (data[:6] != b'WOUT\x02\x00' or struct.unpack_from('<Q', data, 6)[0] != number or
                    data[14:46] != bytes.fromhex(anchor) or data[46:146] != previous):
                raise ValueError('Work output has incorrect encoding, round, anchor or previous output')
            previous = data[146:246]
    for index, (anchor, data) in groups.items():
        first = index*group_size
        expected = [outputs[number] for number in range(first, first+group_size)]
        anchors_end = 14 + 32 * group_size
        previous_end = anchors_end + 100
        outputs_end = previous_end + 100 * group_size
        if (data[:6] != b'WGRP\x02\x00' or struct.unpack_from('<Q', data, 6)[0] != index or
                anchor != expected[-1][0] or data[14:anchors_end] != b''.join(bytes.fromhex(row[0]) for row in expected) or
                data[anchors_end:previous_end] != expected[0][1][46:146] or
                data[previous_end:outputs_end] != b''.join(row[1][146:246] for row in expected)):
            raise ValueError('Work group differs from its output records')


def Prepare(path, plan, accounts, output, *, test_funding=None):
    """Reuse the original genesis/keys and package only each node's own public proofs."""
    from nacl.signing import SigningKey
    source = File(path)
    record = json.loads(source.read_text(encoding='utf-8'))
    if record.get('schema') != 1 or record.get('transactions') != 0:
        raise ValueError('Use a schema 1 snapshot with zero account transactions')
    chain, head = Hash(record.get('chain_id')), Hash(record.get('head'))
    height = record.get('height')
    genesis_path, ledger = File(record['genesis']), File(record['ledger_archive'])
    if Digest(genesis_path) != Hash(record['genesis_sha256']) or Digest(ledger) != Hash(record['ledger_sha256']):
        raise ValueError('Snapshot genesis or ledger SHA256 mismatch')
    genesis = json.loads(genesis_path.read_text(encoding='utf-8'))
    config = genesis.get('vdf', {})
    version = ProofVersion(config.get('work_proof_version', 1))
    groups, group_size = WorkParameters(config)
    if ProofVersion(record.get('proof_version', 1)) != version or WorkParameters(record) != (groups, group_size):
        raise ValueError('Snapshot Work parameters differ from genesis')
    sample_count = groups * group_size
    if (not config.get('work_election') or config.get('epoch_blocks') != 160 or
            type(height) is not int or height < 1+(sample_count+1)*160):
        raise ValueError('Snapshot lacks a complete mature Work history')
    if genesis.get('base_fee') != accounts.get('base_fee') or (test_funding is None and genesis.get('accounts') != accounts.get('accounts')):
        raise ValueError('Snapshot funded accounts differ from the signed dataset')
    funding = None
    if test_funding is not None:
        from test_funding import Canonical
        funding = Canonical({'enabled': True, 'chain_id': chain, 'start_height': height+1,
                             'interval_blocks': test_funding['interval_blocks'], 'amount': test_funding['amount'],
                             'accounts': [row['public_key'] for row in accounts['accounts']]})
        if sum(row['balance'] for row in genesis['accounts'])+len(funding['accounts'])*funding['amount'] > 2**64-1:
            raise ValueError('Test funding supply overflow')
    rounds = (height-1)//160
    anchors_path = File(record['anchors_file'])
    if Digest(anchors_path) != Hash(record['anchors_sha256']):
        raise ValueError('Snapshot historical anchor SHA256 mismatch')
    anchors_record = json.loads(anchors_path.read_text(encoding='utf-8'))
    anchors = anchors_record.get('anchors', [])
    if (anchors_record.get('chain_id') != chain or anchors_record.get('height') != height or
            anchors_record.get('head') != head or anchors_record.get('iterations') != config['work_iterations'] or
            ProofVersion(anchors_record.get('proof_version', 1)) != version or
            WorkParameters(anchors_record) != (groups, group_size) or
            len(anchors) != rounds or any(row.get('round') != number for number, row in enumerate(anchors))):
        raise ValueError('Snapshot historical anchors do not match the stopped ledger')
    expected_anchors = [Hash(row['anchor']) for row in anchors]
    ids = [node['id'] for node in plan['nodes']]
    identities = record.get('identity_files', {})
    if set(identities) != set(ids):
        raise ValueError('Snapshot identity set differs from the selected nodes')
    root = Path(record['work_directory'])
    if not root.is_absolute() or root.is_symlink() or not root.is_dir():
        raise ValueError('Work proof directory is missing')
    archive_dir = output/'snapshot-work'
    archive_dir.mkdir()
    work_archives, public = {}, []
    for node in ids:
        seed_file = File(identities[node])
        if seed_file.stat().st_size > 128:
            raise ValueError('Invalid Work identity seed file')
        key = bytes(SigningKey(bytes.fromhex(seed_file.read_text().strip())).verify_key).hex()
        public.append(key)
        prefix = PurePosixPath('work-vdf')/chain/key/str(config['work_iterations'])
        records, files = {}, {}
        for kind in (('proofs',) if version == 1 else ('outputs-v2', 'groups-v2')):
            directory = root/Path(str(prefix/kind))
            if directory.resolve() != directory or not Native(directory).is_dir():
                raise ValueError('Missing Work records for node '+node)
            for proof in Native(directory).iterdir():
                name = str(PurePosixPath(kind)/proof.name)
                _, _, _, size = RecordName(name, version, group_size)
                if proof.is_symlink() or not proof.is_file() or proof.stat().st_size != size:
                    raise ValueError('Unexpected Work record directory entry')
                records[name], files[name] = proof.read_bytes(), proof
        CheckRecords(records, rounds, version, expected_anchors, group_size=group_size)
        archive = archive_dir/(node+'.tar.gz')
        with tarfile.open(archive, 'w:gz') as target:
            for name, proof in sorted(files.items()):
                target.add(proof, arcname=str(prefix/name), recursive=False)
        work_archives[node] = {'archive': str(archive), 'sha256': Digest(archive), 'public_key': key}
    if len(set(public)) != len(public) or public[:5] != config.get('bootstrap_producers'):
        raise ValueError('Snapshot identities do not match its original bootstrap committee')
    snapshot = {'schema': 1, 'chain_id': chain, 'head': head, 'height': height, 'rounds': rounds,
                'proof_version': version, 'work_groups': groups, 'work_group_size': group_size,
                'transactions': 0, 'iterations': config['work_iterations'],
                'ledger_archive': str(ledger), 'ledger_sha256': record['ledger_sha256'],
                'work_archives': work_archives}
    if funding is not None:
        snapshot['test_funding'] = funding
    return genesis, {node: str(File(identities[node])) for node in ids}, snapshot


def Extract(archive, expected, destination, *, work_prefix=None, rounds=0, proof_version=1, group_size=8):
    """Read only regular archive files, with explicit paths and byte limits."""
    archive = File(archive)
    if Digest(archive) != Hash(expected):
        raise ValueError('Snapshot archive SHA256 mismatch')
    total, names, records = 0, set(), {}
    version = ProofVersion(proof_version)
    WorkParameters({'work_groups': 1, 'work_group_size': group_size})
    # Accept the existing v1 call shape ending in /proofs.
    base = PurePosixPath(work_prefix) if work_prefix else None
    if base and version == 1 and base.name == 'proofs':
        base = base.parent
    entry_limit = max(100000, rounds+(rounds//group_size if version == 2 else 0)+16) if base else 100000
    with tarfile.open(archive, 'r:gz') as source:
        for member in source:
            path = PurePosixPath(member.name)
            if path.is_absolute() or '..' in path.parts or '\\' in member.name or member.name in names:
                raise ValueError('Unsafe or repeated snapshot archive path')
            names.add(member.name)
            if len(names) > entry_limit:
                raise ValueError('Snapshot archive has too many entries')
            if member.isdir():
                if path != PurePosixPath('db') and not work_prefix:
                    raise ValueError('Unexpected ledger directory')
                continue
            if not member.isfile() or member.size < 0:
                raise ValueError('Snapshot archives may contain only ordinary files')
            total += member.size
            if total > 512*1024*1024:
                raise ValueError('Empty-ledger snapshot exceeds size limits')
            if work_prefix:
                if not path.is_relative_to(base):
                    raise ValueError('Work archive belongs to a different identity')
                name = str(path.relative_to(base))
                _, _, _, size = RecordName(name, version, group_size)
                if member.size != size:
                    raise ValueError('Invalid or duplicate Work archive record')
                records[name] = path
                target = destination/Path(str(path))
            else:
                if (len(path.parts) != 2 or path.parts[0] != 'db' or not re.fullmatch(
                        r'CURRENT|MANIFEST-\d+|OPTIONS-\d+|\d+\.(?:sst|ldb|log|blob)', path.name)):
                    raise ValueError('Ledger archive must contain only db/RocksDB files')
                if path.name.lower().endswith(('.seed', '.work')) or path.name in ('process.json', 'genesis.json'):
                    raise ValueError('Ledger archive contains identity or process data')
                target = destination/path.name
            target = Native(target)
            target.parent.mkdir(parents=True, exist_ok=True)
            with source.extractfile(member) as incoming, target.open('xb') as output:
                shutil.copyfileobj(incoming, output)
    if work_prefix:
        CheckRecords({name: Native(destination/Path(str(path))).read_bytes() for name, path in records.items()},
                     rounds, version, group_size=group_size)
    elif not (destination/'CURRENT').is_file() or not any(destination.glob('MANIFEST-*')):
        raise ValueError('Ledger archive lacks RocksDB metadata')


def Restore(root, run, node, metadata):
    """Build a retained source DB outside the disposable experiment case."""
    root = Path(root).resolve()
    directory = root/'.work-snapshots'/run
    if directory.resolve() != directory or directory.is_symlink():
        raise ValueError('Snapshot staging directory contains a link')
    chain, key = Hash(metadata['chain_id']), Hash(metadata['public_key'])
    rounds, iterations = metadata['rounds'], metadata['iterations']
    version = ProofVersion(metadata.get('proof_version', 1))
    groups, group_size = WorkParameters(metadata)
    if type(rounds) is not int or not 1 <= rounds <= 100000 or type(iterations) is not int or not 4096 <= iterations <= 100000000:
        raise ValueError('Invalid restored Work parameters')
    destination = directory/(node+'-db')
    if destination.exists():
        raise FileExistsError('Restored database source already exists')
    directory.mkdir(parents=True, exist_ok=True)
    temporary = Path(tempfile.mkdtemp(prefix='.restore-', dir=directory))
    try:
        Extract(directory/'ledger.tar.gz', metadata['ledger_sha256'], temporary)
        prefix = PurePosixPath('work-vdf')/chain/key/str(iterations)
        Extract(directory/(node+'.tar.gz'), metadata['work_sha256'], temporary,
                work_prefix=str(prefix), rounds=rounds, proof_version=version, group_size=group_size)
        temporary.rename(destination)
    finally:
        if temporary.exists():
            shutil.rmtree(Native(temporary))
    return destination

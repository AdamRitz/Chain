"""Extend signed benchmark transfers using the retained wallet keys and nonces."""
import argparse
from concurrent.futures import ProcessPoolExecutor, as_completed
import hashlib
import json
import multiprocessing
import os
from pathlib import Path
import shutil
import struct
import time

from nacl.signing import SigningKey


KEYS = PUBLIC = None


def Digest(path):
    value = hashlib.sha256()
    with Path(path).open('rb') as stream:
        for data in iter(lambda: stream.read(4*1024*1024), b''):
            value.update(data)
    return value.hexdigest()


def Save(path, value):
    temporary = path.with_suffix('.tmp')
    temporary.write_text(json.dumps(value, indent=2)+'\n', encoding='utf-8')
    temporary.replace(path)


def Initialize(private):
    global KEYS, PUBLIC
    rows = json.loads(Path(private).read_text(encoding='utf-8'))['wallets']
    KEYS = [SigningKey(bytes.fromhex(row['seed'])) for row in rows]
    PUBLIC = [bytes(key.verify_key) for key in KEYS]
    if [key.hex() for key in PUBLIC] != [row['public_key'] for row in rows]:
        raise ValueError('Wallet public keys do not match retained seeds')


def Segment(job):
    start, end, destination = job
    digest = hashlib.sha256()
    with Path(destination).open('xb') as output:
        buffer = bytearray()
        for index in range(start, end):
            wallet = index % len(KEYS)
            unsigned = PUBLIC[wallet]+PUBLIC[(wallet+1) % len(KEYS)]+struct.pack('<QQ', 1, index//len(KEYS)+1)
            tx_hash = hashlib.blake2b(unsigned, digest_size=32).digest()
            signature = KEYS[wallet].sign(tx_hash).signature
            KEYS[wallet].verify_key.verify(tx_hash, signature)
            buffer.extend(unsigned+tx_hash+signature)
            if len(buffer) >= 176*4096:
                output.write(buffer); digest.update(buffer); buffer.clear()
        output.write(buffer); digest.update(buffer)
    return {'start': start, 'end': end, 'file': str(destination),
            'sha256': digest.hexdigest(), 'bytes': (end-start)*176}


def Extend(source, output, count, workers=16):
    source, output = Path(source).resolve(strict=True), Path(output).resolve()
    manifest = json.loads((source/'dataset.json').read_text(encoding='utf-8'))
    old_count = manifest['count']
    if type(count) is not int or not old_count < count <= 100000000 or not 1 <= workers <= 64:
        raise ValueError('Use a larger count up to 100 million and 1..64 workers')
    if output.exists():
        raise FileExistsError(output)
    dataset, genesis, private = source/'transactions.bin', source/'transactions.bin.genesis.json', source/'private/wallets.json'
    if (dataset.stat().st_size != old_count*176 or Digest(dataset) != manifest['dataset_sha256'] or
            Digest(genesis) != manifest['genesis_sha256']):
        raise ValueError('Source dataset or genesis checksum differs')
    Initialize(private)
    accounts = json.loads(genesis.read_text(encoding='utf-8'))['accounts']
    if manifest['wallets'] != len(KEYS) or [row['public_key'] for row in accounts] != [key.hex() for key in PUBLIC]:
        raise ValueError('Dataset wallet order differs from retained keys')
    # Check signed records at both ends; the complete source checksum was checked above.
    with dataset.open('rb') as stream:
        for index in sorted(set(range(min(old_count, len(KEYS)))) | {old_count-1}):
            stream.seek(index*176)
            record = stream.read(176)
            wallet = index % len(KEYS)
            expected = PUBLIC[wallet]+PUBLIC[(wallet+1) % len(KEYS)]+struct.pack('<QQ', 1, index//len(KEYS)+1)
            if record[:80] != expected or hashlib.blake2b(record[:80], digest_size=32).digest() != record[80:112]:
                raise ValueError('Source transaction order or nonce differs')
            KEYS[wallet].verify_key.verify(record[80:112], record[112:])
    if shutil.disk_usage(output.parent).free < (2*count-old_count)*176+1024**3:
        raise OSError('Insufficient disk space for the output and temporary signed parts')
    output.mkdir(mode=0o700)
    (output/'private').mkdir(mode=0o700)
    key_copy = output/'private/wallets.json'
    shutil.copyfile(private, key_copy)
    key_copy.chmod(0o600)
    shutil.copyfile(genesis, output/genesis.name)
    started, parts = time.time(), []
    jobs = [(start, min(start+250000, count), str(output/f'part-{start:09d}.bin'))
            for start in range(old_count, count, 250000)]
    with ProcessPoolExecutor(max_workers=workers, initializer=Initialize, initargs=(str(key_copy),),
                             mp_context=multiprocessing.get_context('spawn')) as pool:
        for future in as_completed([pool.submit(Segment, job) for job in jobs]):
            parts.append(future.result())
            Save(output/'progress.json', {'stage': 'signing_and_verifying', 'reused': old_count,
                 'generated': sum(part['end']-part['start'] for part in parts), 'count': count,
                 'workers': workers, 'elapsed_seconds': time.time()-started})
    parts.sort(key=lambda part: part['start'])
    Save(output/'progress.json', {'stage': 'assembling', 'count': count})
    target = output/'transactions.bin'
    digest = hashlib.sha256()
    with target.open('xb') as destination:
        for path, expected in [(dataset, manifest['dataset_sha256'])]+[(Path(p['file']), p['sha256']) for p in parts]:
            part_hash = hashlib.sha256()
            with path.open('rb') as stream:
                for data in iter(lambda: stream.read(4*1024*1024), b''):
                    destination.write(data); digest.update(data); part_hash.update(data)
            if part_hash.hexdigest() != expected:
                raise ValueError('Dataset changed during assembly')
    if target.stat().st_size != count*176:
        raise ValueError('Assembled dataset size differs')
    result = {**manifest, 'count': count, 'bytes': count*176, 'dataset_sha256': digest.hexdigest(),
              'verified_signatures': manifest.get('verified_signatures', 0)+count-old_count}
    Save(output/'dataset.json', result)
    Save(output/'generation.json', {'ok': True, 'source': str(source), 'reused_transactions': old_count,
         'generated_transactions': count-old_count, 'count': count, 'workers': workers,
         'private_wallets': str(key_copy), 'new_genesis_required': False,
         'elapsed_seconds': time.time()-started, 'parts': parts})
    for part in parts:
        path = Path(part['file']).resolve(strict=True)
        if path.parent != output or not path.name.startswith('part-'):
            raise ValueError('Unexpected temporary part path')
        path.unlink()
    Save(output/'progress.json', {'stage': 'complete', 'count': count, 'elapsed_seconds': time.time()-started})
    return result


def Main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--count', type=int, default=36020000)
    parser.add_argument('--workers', type=int, default=min(16, os.cpu_count() or 1))
    args = parser.parse_args()
    print(json.dumps(Extend(args.source, args.output, args.count, args.workers)), flush=True)


if __name__ == '__main__':
    Main()

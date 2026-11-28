"""Small offline Work preparation checks; no node processes or private keys."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess


def Require(condition, message):
    if not condition:
        raise AssertionError(message)


def Json(path, value):
    path.write_text(json.dumps(value, indent=2) + '\n', encoding='utf-8')


def NativePath(path):
    text = str(path.resolve())
    if os.name == 'nt' and not text.startswith('\\\\?\\'):
        text = '\\\\?\\UNC\\' + text[2:] if text.startswith('\\\\') else '\\\\?\\' + text
    return Path(text)


def Main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bin', type=Path, required=True)
    parser.add_argument('--work', type=Path, required=True)
    args = parser.parse_args()
    binary, directory = args.bin.resolve(), args.work.resolve()
    Require(binary.is_file(), 'work_prepare binary missing')
    directory.mkdir(parents=True, exist_ok=False)
    digest = lambda label: hashlib.blake2b(label.encode(), digest_size=32).hexdigest()
    anchors = {'chain_id': digest('WorkPrepare public fixture chain'), 'iterations': 4096,
               'anchors': [{'round': i, 'anchor': digest(f'WorkPrepare public fixture round {i}')} for i in range(3)]}
    identities = [{'id': f'node-{i}', 'public_key': digest(f'WorkPrepare public fixture identity {i}'),
                   'seed_file': 'must-not-be-opened', 'private_key': 'must-not-be-printed'} for i in range(2)]
    manifest, keys, output = directory / 'anchors.json', directory / 'identities.json', directory / 'prepared'
    proof_output = NativePath(output)
    Json(manifest, anchors)
    Json(keys, identities)
    command = [str(binary), '--anchors', str(manifest), '--identities', str(keys), '--out', str(output)]
    results = []

    def Run(arguments=(), success=True):
        result = subprocess.run(command + list(arguments), capture_output=True, text=True,
                                encoding='utf-8', errors='replace', timeout=90)
        Require('must-not-be-' not in result.stdout + result.stderr, 'Unrelated private identity fields leaked')
        Require((result.returncode == 0) == success, f'Unexpected exit {result.returncode}: {result.stderr}')
        return json.loads(result.stdout.strip()) if success else result

    first = Run()
    Require(first['generated'] == 6 and first['reused'] == 0 and first['threads'] == 2, 'Initial generation counts')
    records = []
    for identity in identities:
        previous = bytes(100)
        for entry in anchors['anchors']:
            path = proof_output / 'work-vdf' / anchors['chain_id'] / identity['public_key'] / '4096' / 'proofs' / f"{entry['round']}-{entry['anchor']}.work"
            raw = path.read_bytes()
            Require(len(raw) == 346 and raw[:6] == b'WORK\x01\x00', 'Node-compatible Work length and header')
            Require(struct.unpack_from('<Q', raw, 6)[0] == entry['round'], 'Stored round')
            Require(raw[14:46].hex() == entry['anchor'] and raw[46:146] == previous, 'Historical anchor and sequential output')
            previous = raw[146:246]
            records.append((path, raw))
    Require(not list(proof_output.rglob('*.tmp-*')), 'Temporary files retained after success')
    results.append('six real sequential Work records generated with node-compatible encoding')

    second = Run()
    Require(second['generated'] == 0 and second['reused'] == 6, 'Full resume did not reuse valid records')
    Require(all(path.read_bytes() == raw for path, raw in records), 'Resume changed valid proof bytes')
    results.append('resume verifies and reuses every existing proof')
    missing, saved = records[1]
    missing.unlink()
    resumed = Run()
    Require(resumed['generated'] == 1 and resumed['reused'] == 5 and missing.read_bytes() == saved,
            'Missing middle record was not recreated consistently')
    results.append('missing middle record regenerated and following records reused')

    damaged, original = records[0]
    altered = bytearray(original)
    altered[246] ^= 1
    damaged.write_bytes(altered)
    failed = Run(success=False)
    Require('verification' in failed.stderr and damaged.read_bytes() == altered, 'Invalid existing proof overwritten or accepted')
    damaged.write_bytes(original)
    results.append('invalid existing mathematical proof rejected without replacement')

    changed = dict(anchors, anchors=[dict(anchors['anchors'][0], round=1)])
    Json(manifest, changed)
    Run(success=False)
    Json(manifest, anchors)
    Json(keys, identities + identities[:1])
    Run(success=False)
    Json(keys, identities)
    Run(['--threads', '0'], success=False)
    results.append('nonconsecutive history, duplicate public keys and invalid thread count rejected')

    embedded = dict(anchors, identities=identities)
    Json(manifest, embedded)
    direct = subprocess.run([str(binary), '--anchors', str(manifest), '--out', str(output), '--threads', '1'],
                            capture_output=True, text=True, encoding='utf-8', timeout=90)
    Require(direct.returncode == 0 and json.loads(direct.stdout)['reused'] == 6, 'Embedded public identities unsupported')
    Require('must-not-be-' not in direct.stdout + direct.stderr, 'Private fields leaked from embedded identities')
    results.append('embedded public identities and a single worker supported')

    # One complete fixed group and one unproved tail output. Every complete
    # group must be verified before any of its output records can be reused.
    batch = dict(anchors, proof_version=2,
                 anchors=[{'round': i, 'anchor': digest(f'WorkPrepare v2 round {i}')} for i in range(9)])
    Json(manifest, batch)
    Json(keys, identities[:1])
    batch_first = Run()
    Require(batch_first['proof_version'] == 2 and batch_first['files'] == 10 and
            batch_first['output_records'] == 9 and batch_first['group_proofs'] == 1 and
            batch_first['generated_outputs'] == 9 and batch_first['generated_groups'] == 1,
            'Fixed-group generation counts')
    base = proof_output / 'work-vdf' / batch['chain_id'] / identities[0]['public_key'] / '4096'
    outputs, previous = [], bytes(100)
    for entry in batch['anchors']:
        path = base / 'outputs-v2' / f"{entry['round']}-{entry['anchor']}.output"
        raw = path.read_bytes()
        Require(len(raw) == 246 and raw[:6] == b'WOUT\x02\x00', 'V2 output header and length')
        Require(struct.unpack_from('<Q', raw, 6)[0] == entry['round'] and
                raw[14:46].hex() == entry['anchor'] and raw[46:146] == previous,
                'V2 output binds round, anchor and previous output')
        previous = raw[146:246]
        outputs.append((path, raw))
    group_path = base / 'groups-v2' / f"0-{batch['anchors'][7]['anchor']}.group"
    group_bytes = group_path.read_bytes()
    Require(len(group_bytes) == 1270 and group_bytes[:6] == b'WGRP\x02\x00' and
            struct.unpack_from('<Q', group_bytes, 6)[0] == 0, 'Fixed group header and index')
    Require(group_bytes[14:270] == b''.join(bytes.fromhex(row['anchor']) for row in batch['anchors'][:8]) and
            group_bytes[270:370] == bytes(100) and group_bytes[370:1170] == b''.join(raw[146:246] for _, raw in outputs[:8]),
            'Group contains eight canonical inputs and outputs')
    batch_resume = Run()
    Require(batch_resume['generated'] == 0 and batch_resume['reused'] == 10 and
            batch_resume['reused_outputs'] == 8 and batch_resume['generated_outputs'] == 1 and
            batch_resume['reused_groups'] == 1 and batch_resume['generated_groups'] == 0 and
            batch_resume['tail_rounds'] == 1, 'Resume verifies a group and recomputes only its tail')
    Require(group_path.read_bytes() == group_bytes and all(path.read_bytes() == raw for path, raw in outputs),
            'V2 resume changed deterministic proof or output bytes')
    results.append('fixed eight-round group is verified on resume; one unproved tail round is recomputed')

    missing_output, original_output = outputs[3]
    missing_output.unlink()
    repaired = Run()
    Require(repaired['generated'] == 1 and repaired['reused_outputs'] == 8 and
            repaired['generated_outputs'] == 1 and missing_output.read_bytes() == original_output,
            'Output missing from a verified group was unnecessarily recomputed')
    results.append('missing output restored from a verified group without evaluating that round')
    altered_group = bytearray(group_bytes)
    altered_group[-1] ^= 1
    group_path.write_bytes(altered_group)
    failed = Run(success=False)
    Require('verification' in failed.stderr and group_path.read_bytes() == altered_group,
            'Corrupt group accepted or overwritten')
    group_path.write_bytes(group_bytes)
    tail_path, tail_bytes = outputs[-1]
    altered_tail = bytearray(tail_bytes)
    altered_tail[-1] ^= 1
    tail_path.write_bytes(altered_tail)
    failed = Run(success=False)
    Require('output differs' in failed.stderr and tail_path.read_bytes() == altered_tail,
            'Unproved tail trusted or overwritten without detecting its changed output')
    tail_path.write_bytes(tail_bytes)
    results.append('corrupted group proof and unproved tail output are rejected and preserved')

    changed = dict(batch, anchors=batch['anchors'][:8] + [{'round': 8, 'anchor': digest('WorkPrepare v2 changed tail')}])
    Json(manifest, changed)
    fork = Run()
    Require(fork['reused_groups'] == 1 and fork['generated_outputs'] == 1 and fork['generated'] == 1,
            'Changed historical tail did not retain the previous complete group')
    Require(tail_path.read_bytes() == tail_bytes, 'Branch change discarded previous branch output')
    Json(manifest, dict(batch, proof_version=3))
    Run(success=False)
    Json(manifest, batch)
    results.append('changed tail anchor selects a separate output file; unsupported proof versions rejected')
    report = {'status': 'passed', 'checks': results, 'initial': first, 'resume': second,
              'v2_initial': batch_first, 'v2_resume': batch_resume}
    Json(directory / 'result.json', report)
    print(json.dumps(report))


if __name__ == '__main__':
    Main()

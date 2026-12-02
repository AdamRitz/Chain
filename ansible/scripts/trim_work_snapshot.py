"""Export an independent snapshot at the last complete old Work round."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import tarfile
import tempfile

from work_snapshot import Digest, Extract, File


def Export(snapshot, output, binary, invoke=subprocess.run):
    source = File(snapshot)
    record = json.loads(source.read_text(encoding='utf-8'))
    genesis_file, anchors_file, ledger = (File(record[key]) for key in ('genesis', 'anchors_file', 'ledger_archive'))
    for path, key in ((genesis_file, 'genesis_sha256'), (anchors_file, 'anchors_sha256'), (ledger, 'ledger_sha256')):
        if Digest(path) != record[key]:
            raise ValueError('Original snapshot checksum differs: ' + key)
    genesis = json.loads(genesis_file.read_text(encoding='utf-8'))
    anchors = json.loads(anchors_file.read_text(encoding='utf-8'))
    height, config = record['height'], genesis['vdf']
    if record.get('schema') != 1 or record.get('transactions') != 0 or config.get('epoch_blocks') != 160:
        raise ValueError('Use an empty schema 1 snapshot with 160-block old rounds')
    rounds = (height-1)//160
    target = 1+160*rounds
    if (target == height or rounds < config['work_groups']*config['work_group_size']+1 or
            anchors.get('chain_id') != record['chain_id'] or anchors.get('height') != height or
            anchors.get('head') != record['head'] or len(anchors.get('anchors', [])) != rounds):
        raise ValueError('Snapshot must contain complete mature Work rounds and a partial final round')
    output = Path(output).absolute()
    if output.exists() or output.is_symlink() or output.parent.resolve() != output.parent:
        raise ValueError('Export requires a new directory under an ordinary absolute parent')
    binary = File(binary)
    output.mkdir(parents=True)
    environment = dict(os.environ)
    library = binary.parent.parent/'lib'
    if library.is_dir():
        environment['LD_LIBRARY_PATH'] = str(library)+(os.pathsep+environment['LD_LIBRARY_PATH'] if environment.get('LD_LIBRARY_PATH') else '')
    with tempfile.TemporaryDirectory(prefix='.trim-', dir=output) as temporary:
        temporary = Path(temporary)
        original, trimmed = temporary/'original', temporary/'trimmed'
        Extract(ledger, record['ledger_sha256'], original)
        result = invoke([str(binary), '--source-db', str(original), '--output-db', str(trimmed),
                         '--anchors', str(anchors_file), '--target-height', str(target)],
                        check=True, capture_output=True, text=True, env=environment)
        proof = json.loads(result.stdout)
        if (proof.get('source_height') != height or proof.get('source_head') != record['head'] or
                proof.get('height') != target or proof.get('rounds') != rounds or
                proof.get('anchors_verified') != rounds or proof.get('transactions') != 0 or
                not re.fullmatch('[0-9a-f]{64}', proof.get('head', ''))):
            raise ValueError('Snapshot trim result differs from the requested history')
        exported_ledger = output/'ledger.tar.gz'
        with tarfile.open(exported_ledger, 'x:gz') as archive:
            for path in sorted(trimmed.iterdir()):
                if re.fullmatch(r'CURRENT|MANIFEST-\d+|OPTIONS-\d+|\d+\.(?:sst|ldb|log|blob)', path.name):
                    if path.is_symlink() or not path.is_file():
                        raise ValueError('Trimmed ledger contains a linked or special file')
                    archive.add(path, arcname='db/'+path.name, recursive=False)
        anchors = {**anchors, 'height': target, 'head': proof['head']}
        exported_anchors = output/'anchors.json'
        exported_anchors.write_text(json.dumps(anchors, indent=2)+'\n', encoding='utf-8')
        exported = {**record, 'height': target, 'head': proof['head'],
                    'ledger_archive': str(exported_ledger), 'ledger_sha256': Digest(exported_ledger),
                    'anchors_file': str(exported_anchors), 'anchors_sha256': Digest(exported_anchors)}
        if 'rounds' in exported:
            exported['rounds'] = rounds
        (output/'export-proof.json').write_text(json.dumps({**proof, 'source_snapshot': str(source),
            'source_snapshot_sha256': Digest(source), 'tool_sha256': Digest(binary)}, indent=2)+'\n', encoding='utf-8')
        (output/'snapshot.json').write_text(json.dumps(exported, indent=2)+'\n', encoding='utf-8')
    return output/'snapshot.json'


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--snapshot', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--bin', type=Path, required=True)
    args = parser.parse_args()
    print(Export(args.snapshot, args.output, args.bin))

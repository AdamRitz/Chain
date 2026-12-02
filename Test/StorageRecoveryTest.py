import argparse
from pathlib import Path
import subprocess
import tempfile

parser=argparse.ArgumentParser()
parser.add_argument('--bin',required=True)
parser.add_argument('--work',required=True)
args=parser.parse_args()
root=Path(args.work).resolve()
root.mkdir(parents=True,exist_ok=True)
with tempfile.TemporaryDirectory(prefix='no-wal-',dir=root) as directory:
    for mode in ['seed','crash','recover']:
        subprocess.run([str(Path(args.bin).resolve()),directory,mode],check=True,timeout=30)
print('No-WAL process exit restores the flushed state and accepts replay')

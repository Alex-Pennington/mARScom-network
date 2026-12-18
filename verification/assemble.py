"""Materialize network sources only in a Phase 4 scratch fixture."""
from pathlib import Path
import json
import subprocess
import sys

repo = Path(__file__).resolve().parents[1]
root = Path(sys.argv[1]).resolve()
p = root/'pair/P'
core = p/'src/appliance-core'


def git(*args):
    return subprocess.check_output(['git', '-C', p, *args], text=True).strip()


if (git('remote') or git('write-tree') != '15e7a2a38473d3587dd30d782e9dcd9aaf82bc53'
        or git('diff', '--name-only')):
    sys.exit('Expected a clean remote-free Phase 4 assembly')
updates = {}
for item in (repo/'verification/files.txt').read_text().splitlines():
    source = repo/item
    target = core/item.removeprefix('host/')
    if not target.is_file() or target.is_symlink() or target in updates:
        sys.exit(f'Unexpected input {source}')
    updates[target] = source.read_bytes()
for name, sections in json.loads((repo/'host/regions.json').read_text()).items():
    target = core/'src'/name
    lines = target.read_bytes().splitlines(True)
    boundary = len(lines)+1
    for start, end, part in reversed(sections):
        if not 1 <= start <= end < boundary:
            sys.exit('Invalid or overlapping section')
        lines[start-1:end] = [(repo/'host'/f'{part}.inc').read_bytes()]
        boundary = start
    updates[target] = b''.join(lines)
for path, data in updates.items():
    path.write_bytes(data)
subprocess.run([sys.executable, '-B', root/'mARScom-contracts/check.py', root/'pair/G', p], check=True)

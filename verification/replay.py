"""Replay or verify the network subset of the Phase 1 profile."""
import csv
import hashlib
import io
import json
import math
import os
from pathlib import Path
import platform
import sys
import uuid

from jsonschema import Draft202012Validator

root, audit, out = [Path(x).resolve() for x in sys.argv[1:4]]
sys.path.insert(0, str(audit))
import pairs
import report
from report import read, require, stats

report.CONTRACTS = root/'contracts'
baseline = report.verify(audit/'baseline')
base = read(audit/'baseline/manifest.json')
profile = read(audit/'profile.json')
samples = out/'samples.jsonl'
manifest = out/'manifest.json'
summary = out/'comparison.csv'
validator = Draft202012Validator(read(report.CONTRACTS/'observation.schema.json'))
stages = {'status', 'enqueue', 'inbox', 'frame_ack', 'sis_inbox', 'sis_ack', 'arq'}
groups = {k: [] for k in baseline if k[0] in stages}
sha = lambda data: hashlib.sha256(data).hexdigest()
collect = sys.argv[4:] == ['--collect']

if collect:
    out.mkdir(parents=True, exist_ok=False)
    run = uuid.uuid4().hex
    cpus = sorted(os.sched_getaffinity(0))[:2]
    require(len(cpus) == 2, 'Need two CPUs')
    os.sched_setaffinity(0, cpus)
    fixture = root/'P/src/appliance-core/tests/fixtures/services/mars.json'
    require(sha(fixture.read_bytes()) == base['service_fixture'], 'Different service table')
    require(sha(json.dumps(pairs.request, sort_keys=True).encode()) == base['request_template'],
            'Different request')
    binaries = {b: sha((root/b).read_bytes()) for b in
                ('bG/s5066-channel', 'bG/s5066-node', 'bP/appliance-core')}
    sim = pairs.setup(root)
    with samples.open('x') as stream:
        def record(scenario, mode, trial, elapsed, ok, **extra):
            row = dict(version=1, run_id=run, scenario=scenario, mode=mode, trial=trial,
                       duration_ms=round(elapsed*1000, 6), result='pass' if ok else 'fail', **extra)
            print(json.dumps(row, allow_nan=False), file=stream, flush=True)

        pairs.phoenix(root, sim, False, record, profile['per_precedence'])
        pairs.phoenix(root, sim, True, record, profile['linked_messages'])
        pairs.arq(sim, record, profile['per_loss'])
    manifest.write_text(json.dumps(dict(run_id=run, binaries=binaries, cpus=cpus,
                                        machine=platform.machine(), samples=sha(samples.read_bytes())),
                                   indent=2)+'\n')

meta = read(manifest)
require(sha(samples.read_bytes()) == meta['samples'], 'Damaged sample file')
for line in samples.read_text().splitlines():
    row = json.loads(line)
    validator.validate(row)
    require(row['run_id'] == meta['run_id'] and 0 < row['duration_ms'] < math.inf, 'Invalid sample')
    groups[row['scenario'], row['mode']].append(row)


def outcomes(rows):
    return [{k: v for k, v in r.items() if k not in ('run_id', 'duration_ms')} for r in rows]


buf = io.StringIO()
writer = csv.writer(buf, lineterminator='\n')
writer.writerow('scenario mode passed failed baseline_ms median_ms delta_pct baseline_p95_ms p95_ms'.split())
for key, rows in sorted(groups.items()):
    require(outcomes(rows) == outcomes(baseline[key]), f'Outcome drift in {key}')
    _, _, old, old95, *_ = stats(baseline[key])
    passed, failed, median, p95, *_ = stats(rows)
    writer.writerow([*key, passed, failed, old, median, round(100*(median/old-1), 2), old95, p95])
for prec in 'ZOPR':
    for trial in zip(*(groups[s, 'ACP127-'+prec] for s in ('enqueue', 'inbox', 'frame_ack'))):
        t = [r['duration_ms'] for r in trial]
        require(t == sorted(t), 'Invalid loopback timing order')
for x, y in zip(groups['sis_inbox', 'ACP127-R'], groups['sis_ack', 'ACP127-R']):
    require(x['duration_ms'] <= y['duration_ms'], 'Invalid SIS timing order')
if collect:
    summary.write_text(buf.getvalue())
require(summary.read_text() == buf.getvalue(), 'Stale summary')
print(f'{sum(map(len, groups.values()))} outcomes matched in {len(groups)} profiles')

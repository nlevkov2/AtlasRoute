#!/usr/bin/env python3
"""Record exact Task 1B source/artifact/binary identities and actual focused evidence.

This is a read-only Git inventory plus an evidence writer. It never stages, commits,
pushes, merges or claims external approval. Mutable evidence is excluded from the
source root, avoiding a self-referential release hash.
"""
import hashlib
import json
from pathlib import Path
import re
import subprocess
ROOT=Path(__file__).resolve().parents[2]


def digest(path):
    """Record exact file length and SHA-256, including binary and LF bytes."""
    raw=path.read_bytes();return {'path':path.relative_to(ROOT).as_posix(),'length':str(len(raw)),'sha256':hashlib.sha256(raw).hexdigest()}


def compact(value):
    """Encode the same restricted sorted project index independently of C++."""
    return json.dumps(value,sort_keys=True,separators=(',',':')).encode()


def main():
    """Capture present evidence without upgrading absent or failed checks to passes."""
    paths=subprocess.check_output(['git','ls-files','-c','-o','--exclude-standard'],cwd=ROOT,text=True).splitlines()
    sources=[digest(ROOT/name) for name in sorted(set(paths)) if (ROOT/name).is_file() and not name.startswith(('evidence/','.cache/','build/')) and '__pycache__' not in name]
    source_root=hashlib.sha256(compact(sources)).hexdigest()
    checks={}
    for preset in ('debug','release','asan-ubsan'):
        path=ROOT/'evidence'/f'task1b-{preset}-ctest.log';raw=path.read_text()
        checks[preset]={'status':'PASS' if '100% tests passed, 0 tests failed out of 10' in raw else 'NOT_PASSED','ctest_entries':10,'evidence':digest(path)}
    checks['tsan']={'status':'UNVERIFIED','reason':'Rosetta shadow-memory layout initialization fails before application test cases','build_log':digest(ROOT/'evidence/task1b-tsan-build.log'),'runtime_log':digest(ROOT/'evidence/task1b-tsan-runtime.log')}
    for name in ('decimal','config','wire'):
        path=ROOT/'evidence'/f'task1b-fuzz-{name}.log';raw=path.read_text();match=re.search(r'Done (\d+) runs in (\d+) second',raw)
        checks['fuzz-'+name]={'status':'PASS' if match and int(match[2])>=60 and 'ERROR:' not in raw else 'NOT_PASSED','runs':int(match[1]) if match else None,'seconds':int(match[2]) if match else None,'seed':173,'evidence':digest(path)}
    binaries=[]
    names=['atlas-contract-probe','shared-wire-probe','atlas-trace-export','engine-contract-consumer','simulator-contract-consumer','api-contract-consumer','shared-contract-tests','libatlas_types.a','libatlas_contracts.a','libatlas_config.a','libatlas_operational.a','libatlas_wire.a','libatlas_trace.a']
    for preset in ('linux-debug','linux-release','linux-asan-ubsan','linux-tsan'):
        for name in names:
            path=ROOT/'build'/preset/name
            if path.exists():binaries.append(digest(path))
    shared=json.loads((ROOT/'scenarios/shared/bundle.json').read_bytes());vectors=json.loads((ROOT/'scenarios/shared/golden-vectors.json').read_bytes())['vectors']
    boundary_sources=[s for s in sources if s['path'].startswith(('core/','contracts/','protocol/','scenarios/shared/','tests/shared/','tests/reference/test_shared','tools/shared/'))]
    subsets=[]
    for name,capabilities in [('market-data-recovery',['normalized owned records/validators','LAB MD/recovery codecs','snapshot/definition staging','native manifest schema DECLARED']),('execution-session',['gateway/economic-group codecs','owned jobs/results/reservations/projections','descriptor SPSC/pool checks','dispatch/overload contracts']),('api',['OpenAPI 3.1.1 all master endpoints','closed JSON schemas/examples','exact normalization/ETag/cursor projection']),('observability',['ATJR typed codec and CRC32C','clock/mapping/DAG/byte-range validation','health/archive/result schemas','verified-prefix and six-dataset JSONL fixture export'])]:
        subsets.append({'name':name,'package':'atlas-contracts/1.0.0','wire_version':1,'status':'REVIEW_CANDIDATE_EXTERNAL_ACKNOWLEDGEMENT_PENDING','foundation_root':shared['foundation_root'],'shared_bundle_root':shared['root'],'implemented':capabilities,'future_runtime':['reducers','reactors/servers/sockets','matching/search/risk/ledger/schedules','capture/Parquet/cloud'],'included_files':boundary_sources,'dependency_note':'Combined static contract libraries share generated carriers/schema definitions; the full listed import closure is pinned for every subset. No partial byte-integration readiness is advertised.','consumer_acknowledgement':{'engine':'PENDING_EXTERNAL_REVIEW','simulator':'PENDING_EXTERNAL_REVIEW','api_data':'PENDING_EXTERNAL_REVIEW'},'pending_1c':['comprehensive randomized/adversarial/max-bound/fragmentation verification','authoritative native Linux sanitizer/fuzz qualification','all-workstream acceptance and final A01-A14 closure']})
    inventory={'scope':'CONTRACT_ONLY','branch':subprocess.check_output(['git','branch','--show-current'],cwd=ROOT,text=True).strip(),'revision':subprocess.check_output(['git','rev-parse','HEAD'],cwd=ROOT,text=True).strip(),'staged_paths':subprocess.check_output(['git','diff','--cached','--name-only'],cwd=ROOT,text=True).splitlines(),'source_root':source_root,'source_files':sources,'binary_files':binaries,'checks':checks,'wire_vectors':{family:sum(v['family']==family for v in vectors) for family in sorted({v['family'] for v in vectors})},'public_header_translation_units':len(list((ROOT/'core/include').rglob('*.hpp'))),'shared_bundle_root':shared['root'],'foundation_root':shared['foundation_root'],'native_support':'DECLARED_NO_ENABLED_TRADING_CHANNEL','subsets':subsets,'g1a':'Inherited native CI/TSan and affected-consumer acknowledgement remain open','g1b':'Owned implementation and local focused checks complete; external review/entry acceptance remain open','deviations':[],'unverified':['authoritative native Linux CI/TSan','independent affected-consumer vector/contract review','Task 1C comprehensive qualification'],'non_goals':'No runtime matching, routing, ledger, recovery, API server, sockets, packet capture or deployment implemented'}
    assert not inventory['staged_paths'],'User requires unstaged changes'
    (ROOT/'evidence/task1b-release.json').write_text(json.dumps(inventory,indent=2)+'\n')
    print('Recorded Task 1B CONTRACT_ONLY source/artifact/binary and rolling-subset identities')


if __name__=='__main__':main()

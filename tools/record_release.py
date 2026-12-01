#!/usr/bin/env python3
"""Seal the reviewed Task 1A source/artifact subset and actual verification evidence.

This local record does not commit, publish externally, grant consumer approval or
promote contract-only metadata to trading readiness. Mutable evidence is excluded
from the immutable source index to avoid a self-referential release hash.
"""
import argparse
import hashlib
import json
import pathlib
import re
import subprocess


def measured(path,root):
    """Return deterministic relative identity of complete immutable file bytes."""
    return {'path':path.relative_to(root).as_posix(),'length':str(path.stat().st_size),'sha256':hashlib.file_digest(path.open('rb'),'sha256').hexdigest()}


def main():
    """Record passed logs and explicit unverified gates alongside exact source/binary hashes."""
    parser=argparse.ArgumentParser()
    parser.add_argument('--tsan-status',choices=['unverified','passed'],default='unverified')
    args=parser.parse_args()
    root=pathlib.Path(__file__).resolve().parent.parent
    sources=[]
    for folder in ('core','contracts','cmake','dev','tools','tests','docs','scenarios','marketlab','.github'):
        sources.extend(p for p in (root/folder).rglob('*') if p.is_file() and '__pycache__' not in p.parts)
    sources.extend(root/p for p in ('CMakeLists.txt','CMakePresets.json','dependencies.lock.json','README.md','.gitignore','.clang-format','.dockerignore'))
    index=[measured(p,root) for p in sorted(set(sources),key=lambda p:p.relative_to(root).as_posix().encode())]
    canonical=json.dumps(index,sort_keys=True,separators=(',',':'),ensure_ascii=False).encode()
    checks={}
    for name in ('linux-debug','linux-release','linux-asan-ubsan'):
        log=root/'evidence'/(name+'-test.log')
        if '100% tests passed, 0 tests failed out of 6' not in log.read_text():
            raise SystemExit('INCOMPLETE_TEST_EVIDENCE:'+name)
        checks[name]={'status':'passed','evidence':measured(log,root)}
    for name in ('decimal','config'):
        log=root/'evidence'/('fuzz-'+name+'.log')
        duration=re.search(r'Done \d+ runs in (\d+) second',log.read_text())
        if not duration or int(duration.group(1))<60:
            raise SystemExit('INCOMPLETE_FUZZ_EVIDENCE:'+name)
        checks['fuzz-'+name]={'status':'passed','seed':173,'minimum_seconds':60,'evidence':measured(log,root)}
    checks['linux-tsan']={'status':args.tsan_status,'reason':'Docker/Rosetta shadow-memory incompatibility; native x86-64 CI required' if args.tsan_status=='unverified' else 'see recorded native test evidence'}
    binaries=[]
    for preset in ('linux-debug','linux-release','linux-asan-ubsan','linux-tsan','linux-fuzz'):
        folder=root/'build'/preset
        for p in sorted(folder.glob('*')):
            if p.is_file() and (p.name.startswith('libatlas_') or p.name in ('atlas-contract-probe','engine-foundation-consumer','simulator-foundation-consumer','api_data-foundation-consumer','numeric-probe','foundation-tests','fuzz-decimal','fuzz-config')):
                binaries.append(measured(p,root))
    logs=[measured(p,root) for p in sorted((root/'evidence').glob('*.log'))]
    bundle=json.loads((root/'scenarios/foundations/bundle.json').read_bytes())
    data={'subset':'Task 1A','contract_version':'atlas-contracts/1.0.0','scope':'CONTRACT_ONLY','revision':subprocess.check_output(['git','rev-parse','HEAD'],cwd=root,text=True).strip(),'source_snapshot_sha256':hashlib.sha256(canonical).hexdigest(),'source_files':index,'fixture_root_sha256':bundle['root'],'artifacts':binaries,'verification':checks,'logs':logs,'g1a':'AWAITING_AFFECTED_CONSUMER_REVIEW_AND_NATIVE_LINUX_CI','consumer_acknowledgements':{'execution':'PENDING','simulator':'PENDING','api_data_analytics':'PENDING'},'outstanding_1c':['combined A01-A14 qualification','complete boundary/randomized/adversarial matrix','all operational codec/schema/queue tests after 1B','native x86-64 TSan and authoritative CI','affected-consumer acceptance and compatibility freeze'],'git_changes':'unstaged and uncommitted; no push or merge performed'}
    (root/'evidence/task1a-release.json').write_text(json.dumps(data,indent=2)+'\n')
    print(data['source_snapshot_sha256'])


if __name__=='__main__':
    main()

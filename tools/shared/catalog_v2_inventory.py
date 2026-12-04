#!/usr/bin/env python3
"""Record exact source, build-recipe, corpus and frozen legacy review identities.

This inventory binds the review tree without staging it or promoting a capability. It
records old committed bytes and current source bytes, preserving the user's
specification as an input. Missing release artifacts are listed as outstanding,
never represented by invented hashes. Running this tool does not stage files.
"""
import hashlib
import json
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[2]
OUTPUT = 'evidence/catalog-contract-v2-identities.json'


def git(*arguments):
    """Read Git identity/state without mutating the index or worktree."""
    return subprocess.check_output(['git', *arguments], cwd=ROOT)


def identity(data):
    """Describe exact bytes with the existing canonical length/hash conventions."""
    return dict(length=str(len(data)), sha256=hashlib.sha256(data).hexdigest())


def source_identity():
    """Hash the complete first-party source/schema/build inputs, excluding outputs.

    Generated corpus, binaries and evidence are separately hash-bound artifacts,
    so no configuration recursively hashes its own software identity field.
    """
    paths=git('ls-files','-c','-o','--exclude-standard','-z').decode().split('\0')
    rows=[]
    for name in sorted(set(paths)):
        path=ROOT/name
        if not path.is_file():continue
        if name not in ('CMakeLists.txt','CMakePresets.json') and not (name.startswith(('core/','marketlab/','tools/','tests/','cmake/','contracts/')) and path.suffix in ('.cpp','.hpp','.inc','.py','.json','.cmake','.txt') or name in ('tools/check_contracts','tools/bootstrap')):continue
        rows.append(dict(path=name,**identity(path.read_bytes())))
    return identity(json.dumps(rows,sort_keys=True,separators=(',',':')).encode())['sha256'],rows


def main():
    """Write the exact review inventory and prove frozen tracked fixture bytes stayed intact."""
    changed = set(git('diff', '--name-only').decode().splitlines())
    changed.update(git('ls-files', '--others', '--exclude-standard').decode().splitlines())
    tracked = set(git('ls-files').decode().splitlines())
    rows = []
    for name in sorted(changed):
        if name == OUTPUT or name.startswith(('evidence/', 'docs/specs/')):
            continue
        path = ROOT / name
        if not path.is_file():
            continue
        old = identity(git('show', 'HEAD:' + name)) if name in tracked else None
        rows.append(dict(path=name, role='SCHEMA' if name.endswith('.schema.json') else 'SOURCE',
                         old=old, new=identity(path.read_bytes()), reason='V2 publisher/contract implementation'))
    frozen = []
    for name in sorted(tracked):
        if name.startswith(('scenarios/foundations/', 'scenarios/shared/foundation/', 'contracts/baselines/')):
            current = (ROOT / name).read_bytes()
            assert current == git('show', 'HEAD:' + name), 'legacy bytes changed: ' + name
            frozen.append(dict(path=name, **identity(current)))
    index = [dict(path=row['path'], **row['new']) for row in rows]
    digest = identity(json.dumps(index, sort_keys=True, separators=(',', ':')).encode())['sha256']
    result = dict(inventory_version=1, release_complete=False,
        source_revision=git('rev-parse', 'HEAD').decode().strip(),
        branch=git('branch', '--show-current').decode().strip(),
        changed_source_index_sha256=digest, artifacts=rows, frozen_legacy_artifacts=frozen,
        specification=dict(path='docs/specs/catalog-contract-integration-update.md',
            **identity((ROOT/'docs/specs/catalog-contract-integration-update.md').read_bytes())),
        software_source_index_sha256=source_identity()[0],
        outstanding=json.loads((ROOT/'evidence/catalog-contract-v2/status.json').read_bytes()).get('blockers',[]))
    (ROOT / OUTPUT).write_text(json.dumps(result, indent=2, sort_keys=True)+'\n')


if __name__ == '__main__':
    main()

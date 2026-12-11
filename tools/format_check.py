#!/usr/bin/env python3
"""Run the provisioned Clang 18 formatter over every first-party C++ file."""
import pathlib
import subprocess
import sys


def main():
    """Fail on any formatting difference, without rewriting the working tree."""
    files = sorted(str(p) for d in ('core', 'tools', 'tests', 'marketlab', 'market_data', 'implied', 'execution', 'engine_io', 'planner', 'engine') for p in pathlib.Path(d).rglob('*') if p.suffix in ('.cpp', '.hpp'))
    options = ['-i'] if len(sys.argv)>2 and sys.argv[2]=='--fix' else ['--dry-run', '--Werror']
    subprocess.run([sys.argv[1], *options, *files], check=True)


if __name__ == '__main__':
    main()

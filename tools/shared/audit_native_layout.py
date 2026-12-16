#!/usr/bin/env python3
"""Audit an exact retained CME XML against its pinned descriptor without promotion.

This command is deliberately separate from acquisition and socket/vector tests.
It never edits capability metadata or treats descriptor presence as source proof.
"""
import argparse
import json
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from shared.native_v2 import audit_source


def main():
    """Require exact retained source bytes and emit a reviewable audit result."""
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source',type=Path,required=True)
    parser.add_argument('--descriptor',type=Path,default=Path('marketlab/cme-mdp3-v13.json'))
    args=parser.parse_args()
    if not args.source.is_file():raise SystemExit('NATIVE_SOURCE_MISSING:'+str(args.source))
    if args.source.stat().st_size!=146935:raise SystemExit('NATIVE_SOURCE_IDENTITY:length')
    print(json.dumps(audit_source(args.source.read_bytes(),args.descriptor.read_bytes()),sort_keys=True))


if __name__=='__main__':main()

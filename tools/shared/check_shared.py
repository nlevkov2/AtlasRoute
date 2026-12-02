#!/usr/bin/env python3
"""Focused shared-contract checks used by the single tools/check_contracts entry point."""
import argparse
import os
from pathlib import Path
import subprocess


def main():
    """Execute independent schema/vector/evidence checks against the selected build."""
    parser=argparse.ArgumentParser();parser.add_argument('--build',type=Path,required=True);args=parser.parse_args()
    root=Path(__file__).resolve().parents[2];environment=dict(os.environ,ATLAS_BUILD=str(args.build.resolve()))
    subprocess.run(['python3.12','-m','unittest','discover','-s','tests/reference','-p','test_shared_contracts.py','-v'],cwd=root,env=environment,check=True)
    print('PASS Task 1B CONTRACT_ONLY focused schemas/bytes/bindings/evidence; PENDING 1C comprehensive qualification and external review')


if __name__=='__main__':main()

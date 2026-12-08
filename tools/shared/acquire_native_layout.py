#!/usr/bin/env python3
"""Acquire one concrete native schema source without claiming layout conformance.

The operator must provide an immutable expected SHA-256 and concrete HTTPS URL.
A changing directory is never followed implicitly. Acquisition errors are failures;
LAB fixtures remain available and all native capabilities stay DECLARED until audit.
"""
import argparse
import datetime
import hashlib
import json
from pathlib import Path
import re
import urllib.parse
import urllib.request


def main():
    """Download bounded source bytes, verify their expected hash, and retain provenance."""
    parser=argparse.ArgumentParser();parser.add_argument('--url',required=True);parser.add_argument('--expected-sha256',required=True);parser.add_argument('--output',type=Path,required=True);parser.add_argument('--max-bytes',type=int,default=8388608);args=parser.parse_args()
    url=urllib.parse.urlparse(args.url)
    if url.scheme!='https' or not url.netloc or not url.path or url.path.endswith('/') or not re.fullmatch('[0-9a-f]{64}',args.expected_sha256) or args.max_bytes<=0:raise SystemExit('ACQUISITION_ARGUMENT: concrete HTTPS file URL and expected SHA-256 required')
    if args.output.exists() or args.output.with_suffix(args.output.suffix+'.provenance.json').exists():raise SystemExit('IMMUTABLE_OUTPUT_EXISTS')
    with urllib.request.urlopen(args.url,timeout=30) as response:
        data=response.read(args.max_bytes+1);final_url=response.url
    if len(data)>args.max_bytes:raise SystemExit('SOURCE_SIZE_LIMIT')
    digest=hashlib.sha256(data).hexdigest()
    if digest!=args.expected_sha256:raise SystemExit('SOURCE_HASH_MISMATCH')
    args.output.parent.mkdir(parents=True,exist_ok=True)
    args.output.write_bytes(data)
    metadata={'source_url':args.url,'resolved_url':final_url,'retrieval_utc':datetime.datetime.now(datetime.timezone.utc).isoformat(),'sha256':digest,'length':str(len(data)),'capability':'DECLARED','audit_status':'ACQUIRED_UNAUDITED','format':'NATIVE_SCHEMA_SOURCE','rights_reference':args.url}
    args.output.with_suffix(args.output.suffix+'.provenance.json').write_text(json.dumps(metadata,indent=2)+'\n')
    print('ACQUIRED_UNAUDITED '+digest+'; native integration still requires exact-layout and independent-byte audit')


if __name__=='__main__':main()

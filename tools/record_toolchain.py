#!/usr/bin/env python3
"""Record measured provisioned binaries and library identities, never guessed digests.

Run inside the fixed Linux image after provisioning. The caller supplies the image
manifest digest observed through Docker; binary hashes are measured independently.
"""
import argparse
import hashlib
import json
import pathlib
import platform
import subprocess


def digest(path):
    """Measure the complete bytes of a resolved tool or standard-library object."""
    target=pathlib.Path(path).resolve()
    return {'path':str(target),'sha256':hashlib.file_digest(target.open('rb'),'sha256').hexdigest(),'length':str(target.stat().st_size)}


def main():
    """Write exact compiler/linker/stdlib/image evidence for the provisioned baseline."""
    parser=argparse.ArgumentParser()
    parser.add_argument('--image-digest',required=True)
    parser.add_argument('--execution-context',required=True)
    args=parser.parse_args()
    root=pathlib.Path(__file__).resolve().parent.parent
    tools={name:digest(path) for name,path in {'clang':'/opt/atlas/llvm/bin/clang++','lld':'/opt/atlas/llvm/bin/ld.lld','clang-format':'/opt/atlas/llvm/bin/clang-format','cmake':'/opt/atlas/cmake/bin/cmake','ninja':'/opt/atlas/ninja/ninja','python':'/opt/atlas/python/bin/python3.12','libstdc++':'/usr/lib/x86_64-linux-gnu/libstdc++.so.6'}.items()}
    packages=subprocess.check_output(['dpkg-query','-W','-f=${Package}\t${Version}\n'],text=True)
    data={'base_image':json.loads((root/'dev/ubuntu.lock.json').read_text()),'local_image_manifest_digest':args.image_digest,'execution_context':args.execution_context,'uname':platform.uname()._asdict(),'compiler':subprocess.check_output(['/opt/atlas/llvm/bin/clang++','--version'],text=True).strip(),'linker':subprocess.check_output(['/opt/atlas/llvm/bin/ld.lld','--version'],text=True).strip(),'standard_library_headers_package':'libstdc++-13-dev','installed_packages_sha256':hashlib.sha256(packages.encode()).hexdigest(),'tools':tools}
    (root/'dev/toolchain.lock.json').write_text(json.dumps(data,indent=2)+'\n')
    (root/'evidence/system-packages.tsv').write_text(packages)


if __name__=='__main__':
    main()

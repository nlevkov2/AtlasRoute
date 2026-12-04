#!/usr/bin/env python3
"""Build the supplemental financial probe against the reviewed Debug libraries.

Reuse the generated test link recipe, replacing only its test object and executable
destination. No production source, expected baseline or Git state is modified.
Run inside the pinned Linux image from the repository root after its Debug build.
"""
import json
from pathlib import Path
import shlex
import subprocess
import tempfile


def main():
    """Compile the independent acceptance input and retain actual command/output evidence."""
    root=Path.cwd();base=root/'evidence/catalog-contract-v2';build=root/'build/linux-debug'
    recipe=subprocess.check_output(['ninja','-C',str(build),'-t','commands','marketlab/catalog_v2_test'],text=True).splitlines()[-1]
    arguments=shlex.split(recipe)
    if arguments[:2]==[':','&&']:arguments=arguments[2:]
    if arguments[-2:]==['&&',':']:arguments=arguments[:-2]
    with tempfile.TemporaryDirectory(prefix='atlas-broker-probe-') as temporary:
        folder=Path(temporary);object_path=folder/'probe.o';binary=folder/'probe'
        compiler=arguments[0]
        compile_command=[compiler,'-std=c++23','-I'+str(root/'core/include'),'-I'+str(root/'marketlab/include'),
            '-isystem','/opt/atlas/boost','-c',str(base/'broker-reservation-probe.cpp'),'-o',str(object_path)]
        subprocess.run(compile_command,check=True)
        object_index=next(i for i,arg in enumerate(arguments) if arg.endswith('/tests/catalog_v2_test.cpp.o'))
        arguments[object_index]=str(object_path)
        arguments[arguments.index('-o')+1]=str(binary)
        subprocess.run(arguments,cwd=build,check=True)
        result=subprocess.run([str(binary)],cwd=root,capture_output=True,text=True)
        (base/'broker-probe.log').write_text(result.stdout+result.stderr)
        (base/'broker-probe.exit').write_text(str(result.returncode)+'\n')
        (base/'broker-probe-commands.json').write_text(json.dumps(dict(compile=compile_command,link=arguments),indent=2)+'\n')
        result.check_returncode()
        output=json.loads(result.stdout)
        assert output['result']=='PASS'
        (base/'broker-reservation-result.json').write_text(json.dumps(output,indent=2)+'\n')
        print(result.stdout.strip())


if __name__=='__main__':main()

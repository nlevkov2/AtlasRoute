#!/usr/bin/env python3
"""Run bounded, reproducible parser fuzz smoke without hiding any finding.

Each production parser library is coverage-instrumented in linux-fuzz. A fixed seed,
checked-in corpus and per-target duration are recorded alongside libFuzzer's output.
"""
import argparse
import pathlib
import shutil
import subprocess


def main():
    """Copy immutable seeds to owned build corpora and execute every implemented fuzzer."""
    parser=argparse.ArgumentParser()
    parser.add_argument('--build',type=pathlib.Path,default=pathlib.Path('build/linux-fuzz'))
    parser.add_argument('--seconds',type=int,default=60)
    parser.add_argument('--seed',type=int,default=173)
    parser.add_argument('--log-prefix',default='')
    arguments=parser.parse_args()
    if arguments.seconds<60:
        raise SystemExit('FUZZ_DURATION: at least 60 seconds is required')
    root=pathlib.Path(__file__).resolve().parent.parent
    logs=root/'evidence'
    logs.mkdir(exist_ok=True)
    # The receiver's two untrusted boundaries are smoked alongside the committed
    # parsers, so a regression on either is caught by the same fixed-seed run.
    for name in ('decimal','config','wire','native','recovery-aggregate'):
        corpus=arguments.build/'corpus'/name
        corpus.mkdir(parents=True,exist_ok=True)
        for source in (root/'tests/fuzz/corpus'/name).iterdir():
            shutil.copyfile(source,corpus/source.name)
        # The native decoder accepts a datagram up to the receive sentinel, so its
        # inputs are allowed to reach that width rather than the default cap.
        longest='1421' if name=='native' else '4096'
        command=[str((arguments.build/('fuzz-'+name)).resolve()),str(corpus.resolve()),'-max_total_time='+str(arguments.seconds),'-seed='+str(arguments.seed),'-max_len='+longest,'-timeout=5','-rss_limit_mb=1024','-artifact_prefix='+str(arguments.build.resolve())+'/']
        with (logs/(arguments.log_prefix+'fuzz-'+name+'.log')).open('w') as output:
            output.write('COMMAND: '+' '.join(command)+'\n')
            output.flush()
            subprocess.run(command,stdout=output,stderr=subprocess.STDOUT,check=True)
        print('PASS '+name+' fixed-seed smoke',flush=True)


if __name__=='__main__':
    main()

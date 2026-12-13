#!/usr/bin/env python3
"""Run one engine-demo scenario with the engine and the exchange on different hosts.

This is scenarios/engine-demo/run_demo.py, unchanged, with one substitution: the
atlas-marketlab process it starts is launched on the market host over SSH (through
remote-marketlab.sh) instead of locally. Everything else (receiver companion binding,
engine start, connect/wait-ready, scenario steps, stop, checks, journal replay) is the
team's own code, and the checks are evaluated exactly as for a single-host run.

Run it on the execution host, from a checkout laid out identically on both hosts (same
absolute path), with the lab bundle written by make_lab_bundle.py:

  run_3host.py --market-host root@192.0.2.20 --scenario two-segment \
      --build build/linux-release --run-dir runs/two-segment

The bundle defaults to deploy/lab/bundles/<the scenario's bundle>. The market host's
marketlab journal, result and truth log (when asked for) are copied back into the run directory before the checks.
"""
import argparse
import importlib.util
import signal
import subprocess
import sys
import types
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
REMOTE = Path(__file__).resolve().parent / 'remote-marketlab.sh'
SSH = ['ssh', '-o', 'BatchMode=yes', '-o', 'ConnectTimeout=10']


def load_run_demo():
    spec = importlib.util.spec_from_file_location('run_demo',
                                                  ROOT / 'scenarios/engine-demo/run_demo.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class RemoteMarket:
    """A Popen-like handle on marketlab running on the market host over SSH."""

    def __init__(self, host, argv, **kwargs):
        self.host = host
        self.argv = argv
        self.run_dir = Path(argv[argv.index('--journal') + 1]).parent
        kwargs['stdin'] = subprocess.PIPE
        self.proc = subprocess.Popen(SSH + [host, str(REMOTE), str(self.run_dir)] + argv,
                                     **kwargs)
        self.stdout, self.stderr = self.proc.stdout, self.proc.stderr
        self.fetched = False

    def send_signal(self, sig):
        if sig != signal.SIGINT:
            return self.proc.send_signal(sig)
        try:  # remote-marketlab.sh turns this line (or EOF) into SIGINT for marketlab
            self.proc.stdin.write('stop\n')
            self.proc.stdin.close()
        except (BrokenPipeError, ValueError):
            pass

    def wait(self, timeout=None):
        status = self.proc.wait(timeout=timeout)
        self.fetch()
        return status

    def kill(self):
        subprocess.run(SSH + [self.host, 'pkill -INT -x atlas-marketlab'], check=False)
        self.proc.kill()
        self.fetch()

    def poll(self):
        return self.proc.poll()

    @property
    def returncode(self):
        return self.proc.returncode

    def fetch(self):
        """Copy the market host's journal and run result into the local run directory."""
        if self.fetched:
            return
        self.fetched = True
        for flag in ('--journal', '--result', '--truth'):  # --truth only in fault scenarios
            if flag not in self.argv:
                continue
            path = self.argv[self.argv.index(flag) + 1]
            subprocess.run(['scp', '-q', '-o', 'BatchMode=yes', f'{self.host}:{path}', path],
                           check=False)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--market-host', required=True, help='SSH target, e.g. root@192.0.2.20')
    known, rest = parser.parse_known_args()
    run_demo = load_run_demo()

    if '--bundle' not in rest and '--recheck' not in rest:
        scenario = rest[rest.index('--scenario') + 1] if '--scenario' in rest else 'first-trade'
        spec = run_demo.scenarios()[scenario]
        name = spec['bundle'] or 'publisher'
        bundle = ROOT / 'deploy/lab/bundles' / name
        if not (bundle / 'LAB.json').is_file():
            raise SystemExit(f'{bundle} missing: generate it with deploy/lab/make_lab_bundle.py')
        rest += ['--bundle', str(bundle)]

    real = subprocess

    def popen(argv, *args, **kwargs):
        if Path(str(argv[0])).name == 'atlas-marketlab':
            return RemoteMarket(known.market_host, [str(a) for a in argv], **kwargs)
        return real.Popen(argv, *args, **kwargs)

    # Only the module's own view of `subprocess` changes; nothing else is patched.
    shim = types.SimpleNamespace(**{k: getattr(real, k) for k in dir(real) if not k.startswith('__')})
    shim.Popen = popen
    run_demo.subprocess = shim
    sys.argv = [str(ROOT / 'scenarios/engine-demo/run_demo.py')] + rest
    return run_demo.main()


if __name__ == '__main__':
    sys.exit(main())

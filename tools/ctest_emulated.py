#!/usr/bin/env python3
"""Optional Docker/Rosetta CTest workaround; native Linux CI runs CTest directly.

Rosetta may fail to deliver SIGCHLD while libuv waits for a finished child (libuv
issue 4279). Periodic SIGCHLD and brief STOP/CONT wakes that wait without changing child exit status,
executed tests or assertions. All CTest arguments and its actual return code survive.
This helper is local diagnostic tooling, not authoritative native-host qualification.
"""
import os
import signal
import subprocess
import sys


def main():
    """Run unmodified CTest and wake its signal loop while retaining its real exit status."""
    child=subprocess.Popen(['ctest',*sys.argv[1:]])
    elapsed=0
    while True:
        try:
            return child.wait(timeout=1)
        except subprocess.TimeoutExpired:
            try:
                os.kill(child.pid,signal.SIGCHLD)
                elapsed+=1
                if elapsed%10==0:
                    os.kill(child.pid,signal.SIGSTOP)
                    os.kill(child.pid,signal.SIGCONT)
            except ProcessLookupError:
                pass


if __name__=='__main__':
    raise SystemExit(main())

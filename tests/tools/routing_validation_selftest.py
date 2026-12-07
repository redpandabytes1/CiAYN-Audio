#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Self-test of tools/routing_validation.py's process safety (no PipeWire use).

Usage: routing_validation_selftest.py <path to routing_validation.py>

Checks, with throw-away `sleep` processes only:
  1. a child started with child_setup() is killed when its parent dies hard;
  2. the parent-death race: a child whose parent is already gone when the
     death signal is armed terminates itself before exec;
  3. the Guardian runs its cleanup when its parent is SIGKILLed, and does not
     run it when dismissed.
Needs numpy (imported by routing_validation.py); not part of CTest.
"""

import importlib.machinery
import importlib.util
import os
import signal
import subprocess
import sys
import tempfile
import time

FAILURES = []


def check(ok, name):
    print(("[PASS] " if ok else "[FAIL] ") + name, flush=True)
    if not ok:
        FAILURES.append(name)


def load(path):
    loader = importlib.machinery.SourceFileLoader("routing_validation", path)
    spec = importlib.util.spec_from_loader("routing_validation", loader)
    module = importlib.util.module_from_spec(spec)
    loader.exec_module(module)
    return module


def gone(pid, timeout=3.0):
    """True once pid no longer runs (absent, or a zombie awaiting its reaper)."""
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            with open(f"/proc/{pid}/stat") as f:
                if f.read().split(")")[-1].split()[0] == "Z":
                    return True
        except FileNotFoundError:
            return True
        time.sleep(0.05)
    return False


def in_hard_dying_child(body):
    """Runs body(write_fd) in a forked child that then dies with SIGKILL.
    Returns what the child wrote to the pipe."""
    r, w = os.pipe()
    pid = os.fork()
    if pid == 0:
        os.close(r)
        try:
            body(w)
        finally:
            os.kill(os.getpid(), signal.SIGKILL)
    os.close(w)
    data = b""
    while chunk := os.read(r, 4096):
        data += chunk
    os.close(r)
    os.waitpid(pid, 0)
    return data.decode()


def main():
    rv = load(sys.argv[1])

    # 1. Normal path: PDEATHSIG armed, the parent is SIGKILLed.
    def spawn_and_die(w):
        p = subprocess.Popen(["sleep", "60"], preexec_fn=rv.child_setup())
        time.sleep(0.2)
        os.write(w, str(p.pid).encode())
        os.close(w)
    pid = int(in_hard_dying_child(spawn_and_die))
    check(gone(pid), f"child (pid {pid}) dies when the validation process is SIGKILLed")

    # 2. Race path: arm in a process whose recorded parent is already gone.
    setup = rv.child_setup()                       # records THIS process as parent

    def race(w):
        # Forked child: its children see getppid() != the recorded parent,
        # exactly as after the parent died before prctl().
        p = subprocess.Popen(["sleep", "60"], preexec_fn=setup)
        rc = p.wait(timeout=5)
        os.write(w, str(rc).encode())
        os.close(w)
    rc = int(in_hard_dying_child(race))
    check(rc == -signal.SIGKILL,
          f"parent-death race: a child whose parent is already gone kills itself before exec "
          f"(exit {rc})")

    # 3. Guardian cleanup on hard kill, and no cleanup when dismissed.
    with tempfile.TemporaryDirectory() as tmp:
        marker = os.path.join(tmp, "cleaned")

        def guarded(w):
            g = rv.Guardian([["touch", marker]])
            time.sleep(0.5)
            os.write(w, str(g.proc.pid).encode())
            os.close(w)
        gpid = int(in_hard_dying_child(guarded))
        deadline = time.monotonic() + 5
        while not os.path.exists(marker) and time.monotonic() < deadline:
            time.sleep(0.05)
        check(os.path.exists(marker) and gone(gpid),
              "Guardian runs its cleanup commands when the validation process is SIGKILLed")

        marker2 = os.path.join(tmp, "not-cleaned")
        g = rv.Guardian([["touch", marker2]])
        time.sleep(0.5)
        g.dismiss()
        time.sleep(0.5)
        check(not os.path.exists(marker2) and g.proc.returncode == 0,
              "a dismissed Guardian exits without running its cleanup")

    if FAILURES:
        print(f"\n{len(FAILURES)} self-test(s) failed.")
        return 1
    print("\nAll routing_validation self-tests passed.")
    return 0


if __name__ == "__main__":
    sys.exit(main())

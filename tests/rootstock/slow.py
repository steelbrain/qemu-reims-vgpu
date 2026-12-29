"""
A disk that does not answer costs a VM that is ended 3 seconds, not all of the
wait: slow.py QEMU ARGS..., where the stand-in monitor writes to its file all
the time. The disk is one thread of QEMU's that a debugger holds.

SPDX-License-Identifier: GPL-2.0-or-later
"""
import ctypes
import glob
import json
import os
import subprocess
import sys
import time

import child

SEIZE, INTERRUPT, WALL = 0x4206, 0x4207, 0x40000000
libc = ctypes.CDLL(None, use_errno=True)
libc.ptrace.argtypes = [ctypes.c_long, ctypes.c_long, ctypes.c_void_p,
                        ctypes.c_void_p]


def hold(pid, name):
    """Stops the one thread of @pid that has this @name."""
    for task in glob.glob(f"/proc/{pid}/task/*"):
        with open(f"{task}/comm", encoding="ascii") as comm:
            if comm.read().strip() != name:
                continue
        thread = int(os.path.basename(task))
        if (libc.ptrace(SEIZE, thread, None, None) or
                libc.ptrace(INTERRUPT, thread, None, None)):
            raise OSError(ctypes.get_errno(), "ptrace")
        os.waitpid(thread, WALL)
        return
    raise LookupError(name)


def end(held):
    """How long QEMU takes from `quit` to its end, and what it says"""
    with subprocess.Popen(sys.argv[1:] + ["-qmp", "stdio", "-monitor", "none"],
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True,
                          preexec_fn=child.goes_with_us) as qemu:
        for line in qemu.stderr:
            if "rootstock: writes" in line:
                break
        time.sleep(0.5)
        if held:
            hold(qemu.pid, held)
            # It may have had nothing to do just then: until there is something.
            time.sleep(0.5)
        begin = time.monotonic()
        for command in "qmp_capabilities", "quit":
            qemu.stdin.write(json.dumps({"execute": command}) + "\n")
        qemu.stdin.flush()
        said = qemu.stderr.read()
        # A held thread has an end of its own to be waited for.
        while True:
            pid, status = os.waitpid(-1, WALL)
            if pid == qemu.pid:
                break
        qemu.returncode = status
        return time.monotonic() - begin, said


took, words = end(None)
assert took < 2 and "too slow" not in words, (took, words)
print(f"ended after {took * 1000:.0f} ms, the last write with it")
# The kernel cuts the thread's name to 15 characters.
took, words = end("rootstock-store"[:15])
# Without the limit it would not end at all. A busy host may add seconds.
assert 2.9 < took < 20 and "too slow to wait for" in words, (took, words)
print(f"ended after {took * 1000:.0f} ms with a disk that does not answer")

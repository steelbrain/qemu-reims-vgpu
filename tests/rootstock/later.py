#!/usr/bin/env python3
"""A QEMU that may use as many CPUs as the guest has vCPUs, and more of them
later, as when somebody widens its control group: at the machine's next reset the
monitor gets a vCPU of its own, and that one runs. The stand-in monitor resets
the machine behind its first tests, and waits for all vCPUs at each start.

  later.py QEMU'S COMMAND, with -smp 4, on a host with more CPUs than that

SPDX-License-Identifier: GPL-2.0-or-later
"""

import os
import re
import subprocess
import sys
import threading

import child

VCPUS = 4                       # as -smp says


def main():
    cpus = sorted(os.sched_getaffinity(0))
    assert len(cpus) > VCPUS, "it takes more CPUs than the guest has"

    def few():
        child.goes_with_us()
        os.sched_setaffinity(0, cpus[:VCPUS])

    qemu = subprocess.Popen(
        sys.argv[1:] + ["-monitor", "none"], stdin=subprocess.DEVNULL,
        stderr=subprocess.PIPE, text=True, preexec_fn=few)
    limit = threading.Timer(60, qemu.kill)
    limit.start()
    starts = []
    passed = False
    for line in qemu.stderr:
        print(line, end="", flush=True)
        if found := re.search(r"start (\d+), (\d+) vCPUs of the monitor's own",
                              line):
            starts.append((int(found[1]), int(found[2])))
            if len(starts) == 1:
                for thread in os.listdir(f"/proc/{qemu.pid}/task"):
                    try:
                        os.sched_setaffinity(int(thread), cpus)
                    except ProcessLookupError:
                        pass    # it has ended meanwhile
        passed |= "all tests passed" in line
    limit.cancel()
    qemu.kill()
    qemu.wait()
    assert passed and starts == [(1, 0), (2, 1)], \
        f"starts, and how many vCPUs of the monitor's own each had: {starts}"


main()

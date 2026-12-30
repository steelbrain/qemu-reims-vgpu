#!/usr/bin/env python3
"""The guest's counter while the host sleeps, without a host that does.

  sleep.py SLEPT.SO QEMU'S COMMAND, with x-x0=1

QEMU is stopped, which has its vCPUs come out of KVM_RUN as before a sleep, and
SLEPT.SO gives it clocks that stood still meanwhile. The CPU's own counter went
on, as in suspend to idle; or the vCPUs' offsets are moved back by as much, as
KVM does where the counter begins anew. Two vCPUs look at it all the time, and
tell of a step, one back, and a timer that is lost: monitor.c.

SPDX-License-Identifier: GPL-2.0-or-later
"""

import json
import os
import re
import signal
import struct
import subprocess
import sys
import threading
import time

import child


HOLD = 16                       # in what SLEPT.SO has of the host
VCPUS = 4                       # as -smp says


class Slow(Exception):
    """The host took so long that what the counter did shows nothing"""


class Machine:
    qemu = None

    def __init__(self, preload, command):
        # In memory, so that QEMU's clocks never wait for a disk
        self.file = os.memfd_create("slept")
        self.slept = 0
        self.began = time.monotonic()
        os.write(self.file, bytes(32))
        Machine.qemu = self.qemu = subprocess.Popen(
            command + ["-monitor", "none", "-qmp", "stdio"],
            env={**os.environ, "LD_PRELOAD": preload,
                 "SLEPT": f"/proc/self/fd/{self.file}"},
            stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.PIPE, text=True,
            pass_fds=[self.file], preexec_fn=child.goes_with_us)
        self.ready = threading.Event()
        self.said = []
        self.told = []          # when, by the host's clock
        threading.Thread(target=self.log, daemon=True).start()
        limit = threading.Timer(120, self.qemu.kill)
        limit.daemon = True
        limit.start()
        self.ask("qmp_capabilities")
        assert self.ready.wait(20), "the monitor is not ready"

    def log(self):
        for line in self.qemu.stderr:
            now = time.monotonic()
            print(f"{now - self.began:7.3f} {line}", end="", flush=True)
            self.said.append(line)
            self.told.append(now)
            if "look now" in line:
                self.ready.set()

    def ask(self, command, **arguments):
        json.dump({"execute": command, "arguments": arguments},
                  self.qemu.stdin)
        self.qemu.stdin.flush()
        for line in self.qemu.stdout:
            answer = json.loads(line)
            assert "error" not in answer, answer
            if "return" in answer:
                return answer["return"]
        raise AssertionError("QEMU has ended")

    def sleep(self, seconds, anew):
        self.stopped = time.monotonic()
        os.kill(self.qemu.pid, signal.SIGSTOP)
        os.waitid(os.P_PID, self.qemu.pid, os.WSTOPPED | os.WNOWAIT)
        time.sleep(0.05)        # its other threads stop a little later
        began = time.monotonic_ns()
        time.sleep(seconds)
        took = time.monotonic_ns() - began
        self.slept += took
        self.stood = took / 1e9
        os.pwrite(self.file, struct.pack("<qq", self.slept, anew * took), 0)
        os.kill(self.qemu.pid, signal.SIGCONT)
        time.sleep(1.5)

    def sleep_at_the_door(self, seconds):
        """All vCPUs have looked for a sleep, and are about to go in. In truth
        one may be, but then others look soon and get it out."""
        self.ask("stop")
        os.pwrite(self.file, struct.pack("<q", 1), HOLD)
        self.ask("cont")
        end = time.monotonic() + 20
        while struct.unpack("<q", os.pread(self.file, 8, HOLD + 8))[0] < VCPUS:
            assert time.monotonic() < end, "not all vCPUs go in"
            time.sleep(0.01)
        os.kill(self.qemu.pid, signal.SIGSTOP)
        os.waitid(os.P_PID, self.qemu.pid, os.WSTOPPED | os.WNOWAIT)
        time.sleep(0.05)
        os.pwrite(self.file, bytes(8), HOLD)
        self.sleep(seconds, False)

    def stop(self, seconds):
        self.stopped = time.monotonic()
        self.ask("stop")
        began = time.monotonic()
        time.sleep(seconds)
        self.stood = time.monotonic() - began
        self.ask("cont")
        time.sleep(1.5)

    def stands(self, stands):
        self.ask("qom-set", path="/machine/rootstock",
                 property="x-counter-stands", value=stands)

    def stepped(self, what, steps):
        """Whether @what has the guest's counter step once, or not at all: by no
        less than QEMU stood still for, and no more than went by on the host
        until a vCPU told of it. A busy host takes seconds to stop QEMU, or to
        let it go on, and the counter is right to have them: those alone where
        it is not to step."""
        before = len(self.said)
        began = time.monotonic()
        what()
        slow = time.monotonic() - began - self.stood - 1.5
        limit = time.monotonic() + 20
        while True:
            # Each of the two vCPUs may be the first to see it, or both.
            seen = [(int(found[1]) / 1000, told - self.stopped)
                    for line, told in zip(self.said[before:],
                                          self.told[before:])
                    if (found := re.search(r"the counter stepped by (\d+) ms",
                                           line))]
            if len(seen) >= steps or time.monotonic() > limit:
                break
            time.sleep(0.1)
        print(f"{time.monotonic() - self.began:7.3f} stood for "
              f"{self.stood:.3f} s, wants {steps} steps:",
              ", ".join(f"{step:.3f} s of the {host:.3f} until it was told"
                        for step, host in seen) or "none", flush=True)
        # It is told in whole milliseconds, and a vCPU of a busy host may have
        # looked last some time before QEMU was stopped.
        least = self.stood - 0.002
        if not steps:
            right = all(step < min(least, host - self.stood + 0.1)
                        for step, host in seen)
        else:
            # What it did not see before that is in its step too, so the step
            # may be longer than the stop. One that counts twice is longer by
            # all of it.
            right = bool(seen) and all(
                least < step < host + self.stood / 2 for step, host in seen)
        # Then the step has in it what the vCPUs lost before the stop as well,
        # and nobody knows how much that was. A whole one takes 0.1 s at most.
        slow = max([slow] + [host - self.stood for _, host in seen])
        if not right and slow > 1:
            raise Slow(f"the host took {slow:.1f} s to stop it or let it go on")
        return right

    def wrong(self):
        return [line for line in self.said if "the counter went back" in line or
                "a timer" in line]

    def end(self):
        self.ask("quit")
        assert self.qemu.wait(10) == 0


def steps(machine):
    """What each sleep would have made of the counter, as QEMU found it"""
    return [float(found[1]) for line in machine.said
            if (found := re.search(r"counter was (-?[\d.]+) s further", line))]


def main():
    preload, command = sys.argv[1], sys.argv[2:]

    machine = Machine(preload, command)
    stood = []
    for anew in False, True, False:
        assert machine.stepped(lambda: machine.sleep(3, anew), 0)
        stood.append(0 if anew else machine.stood)

    # Nor does a sleep count twice in which the machine was stopped anyway.
    def sleep_in_a_stop():
        machine.ask("stop")
        machine.sleep(3, False)
        machine.ask("cont")
        time.sleep(1.5)         # a vCPU that is late tells of it by then

    assert machine.stepped(sleep_in_a_stop, 0)
    assert machine.stepped(lambda: machine.stop(3), 0)
    for _ in range(3):
        assert machine.stepped(lambda: machine.sleep_at_the_door(3), 0)
        stood.append(machine.stood)
    assert not machine.wrong(), machine.wrong()
    found = steps(machine)
    assert len(found) == 6, found
    assert all(abs(f - s) < 0.1 for f, s in zip(found, stood)), (found, stood)
    machine.end()

    # As it is without: a step by each of these, but where the CPU's counter
    # begins anew. It can be had while the machine runs, and given back.
    machine = Machine(preload, [
        word.replace(",x-counter-stands=on", "") for word in command])
    assert machine.stepped(lambda: machine.stop(3), 1)
    assert machine.stepped(lambda: machine.sleep(3, False), 1)
    assert machine.stepped(lambda: machine.sleep(3, True), 0)
    machine.stands(True)
    assert machine.stepped(lambda: machine.sleep(3, False), 0)
    assert machine.stepped(lambda: machine.stop(3), 0)
    machine.stands(False)
    assert machine.stepped(lambda: machine.stop(3), 1)
    assert machine.stepped(lambda: machine.sleep(3, False), 1)
    # A guest that is no longer the one that had it, behind the same stop:
    # nothing is taken off, or the counter would go back.
    machine.stands(True)
    machine.sleep(3, False)
    machine.ask("stop")
    machine.stands(False)
    assert machine.stepped(lambda: machine.stop(3), 1)
    machine.stands(True)
    machine.sleep(3, False)
    machine.ask("stop")
    machine.ready.clear()
    machine.ask("system_reset")
    machine.sleep(3, False)
    machine.stands(False)
    machine.ask("cont")
    assert machine.ready.wait(20), "the monitor is not ready"
    assert machine.stepped(lambda: machine.sleep(3, False), 1)
    assert not any("went back" in line for line in machine.said)
    machine.end()


for tries in range(3):
    try:
        main()
        break
    except Slow as why:
        Machine.qemu.kill()
        print(f"sleep: once more, as {why}", flush=True)
else:
    sys.exit("sleep: not on such a host")

#!/usr/bin/env python3
"""A vCPU that hangs is in the log, with the place where it does, and none that
works, sleeps or stands still with its machine. QEMU answers meanwhile, and
saves nothing of such a machine. One whose vCPU is only slow is saved whole,
or not at all.

  alive.py STUCK.SO MONITOR QEMU'S COMMAND, with x-x0= at the end of -accel's

SPDX-License-Identifier: GPL-2.0-or-later
"""

import hashlib
import json
import os
import queue
import re
import subprocess
import sys
import tempfile
import threading
import time

import child

HANG, MISPLACED, SLOW = 9, 10, 11
INTERRUPTS = 1 << 9
# QEMU waits 2 seconds for a vCPU that does not stop, where it would otherwise
# wait for good. A busy host may add seconds.
IN_TIME = 10


class Machine:
    """QEMU with the stand-in monitor, and what it says"""

    def __init__(self, x0, *more, env=None, cpus=None):
        command = [a + str(x0) if a.endswith("x-x0=") else a
                   for a in sys.argv[3:]]
        self.qemu = subprocess.Popen(
            command + ["-monitor", "none", "-qmp", "stdio", *more],
            env={**os.environ, **(env or {})}, stdin=subprocess.PIPE,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
            preexec_fn=child.goes_with_us)
        if cpus:
            os.sched_setaffinity(self.qemu.pid, cpus)
        self.lines, self.answers = queue.Queue(), queue.Queue()
        self.said = []
        for pipe, to in ((self.qemu.stderr, self.lines),
                         (self.qemu.stdout, self.answers)):
            threading.Thread(target=self.read, args=(pipe, to),
                             daemon=True).start()

    @staticmethod
    def read(pipe, to):
        for line in pipe:
            to.put(line)

    def do(self, command, **arguments):
        """Its answer, and how long that took"""
        # A saved machine goes on once the disk has it, which may be busy.
        limit = 180 if command == "cont" else 20
        begin = time.monotonic()
        self.qemu.stdin.write(json.dumps(
            {"execute": command, "arguments": arguments}) + "\n")
        self.qemu.stdin.flush()
        while True:
            try:
                answer = json.loads(self.answers.get(timeout=limit))
            except queue.Empty:
                self.until("all that it said", 0.1)
                sys.exit(f"QEMU does not answer to {command}:\n"
                         + "".join(self.said))
            assert "error" not in answer, answer
            if "return" in answer:
                return answer["return"], time.monotonic() - begin

    def until(self, words, seconds):
        """The first line with these @words, or None"""
        end = time.monotonic() + seconds
        while (left := end - time.monotonic()) > 0:
            try:
                line = self.lines.get(timeout=left)
            except queue.Empty:
                break
            self.said.append(line)
            if words in line:
                return line
        return None

    def report(self, seconds):
        """The vCPUs that hang, with what is said of each"""
        first = self.until("vCPUs hang", seconds)
        assert first, "".join(self.said)
        count, all_of_them = map(int, re.findall(r"(\d+) of (\d+)", first)[0])
        found = {}
        for _ in range(count):
            line = self.until("rootstock: vCPU", 1)
            assert line, "".join(self.said)
            found[int(re.search(r"vCPU (\d+), for \d+ s:", line)[1])] = line
        return found, all_of_them

    def end(self):
        self.qemu.kill()
        self.qemu.wait()


def stop_late(machine):
    """A stop that comes back without one vCPU"""
    _, took = machine.do("stop")
    assert 1.9 < took < IN_TIME, took


def save(machine, path, status):
    machine.do("migrate", uri=f"file:{path}")
    end = time.monotonic() + 20
    now = {"status": "setup"}
    while now["status"] not in ("completed", "failed"):
        assert time.monotonic() < end, now
        time.sleep(0.02)
        now, _ = machine.do("query-migrate")
    assert now["status"] == status, now
    return now


def load(path):
    """What a save that failed has left does not go on as a machine."""
    if os.path.exists(path):
        left = Machine(HANG, "-incoming", f"file:{path}")
        status = left.qemu.wait(20)
        assert not left.until("rootstock: start", 1), "".join(left.said)
        assert status == 1, (status, left.said)
        print("hangs: what is left of the save:", "".join(left.said[-2:]))


def slow_machine():
    """One of its vCPUs takes no interrupts for 3 s from the next stop on."""
    machine = Machine(SLOW)
    machine.do("qmp_capabilities")
    assert machine.until("vCPU 1 is slow", 20), "".join(machine.said)
    if not any("save now" in line for line in machine.said):
        assert machine.until("save now", 1), "".join(machine.said)
    return machine


def parks(machine):
    """How often the first vCPU has parked, as it says in X0"""
    text, _ = machine.do("human-monitor-command",
                         **{"command-line": "info registers"})
    return int(re.search(r"X00=(\w+)", text)[1], 16)


def slow_once():
    """Behind a good stop its registers are looked at again."""
    machine = slow_machine()
    machine.do("stop")
    machine.do("cont")
    assert machine.until("vCPU 1 is no longer slow", 20), "".join(machine.said)
    _, took = machine.do("stop")
    assert took < 1, took
    was = parks(machine)
    machine.do("cont")
    now = parks(machine)
    assert now > was, (was, now)
    machine.do("quit")
    machine.qemu.wait(5)
    print("slow: once it is not, nobody sees old registers")


def goes_on(path):
    """What was saved there does."""
    machine = Machine(SLOW, "-incoming", f"file:{path}")
    machine.do("qmp_capabilities")
    end = time.monotonic() + 20
    while machine.do("query-status")[0]["status"] != "paused":
        assert time.monotonic() < end, "it is still being loaded"
        time.sleep(0.02)
    machine.do("cont")
    assert machine.until("all tests passed", 20), "".join(machine.said)
    assert machine.qemu.wait(20) == 0


def slow():
    """It is too late for a stop: the save fails, and the next one does not."""
    with tempfile.TemporaryDirectory() as place:
        path = os.path.join(place, "saved")
        machine = slow_machine()
        stop_late(machine)
        now = save(machine, path + "-not", "failed")
        assert "has not come to a stop" in now["error-desc"], now
        # Memory that it changes behind the save of that would be lost.
        assert not machine.until("no longer slow", 4), "".join(machine.said)
        machine.do("cont")
        assert machine.until("no longer slow", 20), "".join(machine.said)
        machine.do("stop")
        save(machine, path, "completed")
        machine.do("quit")
        machine.qemu.wait(5)
        goes_on(path)
    print("slow: a VM is not saved without a vCPU that was late, and is later")


def looked_at():
    """Between a stop that it was too late for and the save somebody looks at
    the registers. That asks it again, if 30 s are over."""
    with tempfile.TemporaryDirectory() as place:
        path = os.path.join(place, "saved")
        machine = slow_machine()
        stop_late(machine)
        time.sleep(31)
        machine.do("human-monitor-command",
                   **{"command-line": "info registers -a"})
        save(machine, path, "completed")
        machine.do("quit")
        machine.qemu.wait(5)
        goes_on(path)
    print("slow: once it has stopped for somebody else, the VM is saved")


def main():
    slow()
    looked_at()
    slow_once()
    machine = Machine(HANG)
    machine.do("qmp_capabilities")
    with open(sys.argv[2], "rb") as monitor:
        name = hashlib.sha256(monitor.read()).hexdigest()[:16]
    assert machine.until(f"monitor's file begins with {name}", 20), machine.said
    places = {}
    # The monitor's own vCPU is there only where the host has one to spare.
    while line := machine.until("hangs at", 5 if not places else 1):
        vcpu, at = re.search(r"vCPU (\d+) hangs at 0x(\w+)", line).groups()
        places[int(vcpu)] = int(at, 16)
    assert 1 in places, "".join(machine.said)
    machine.do("stop")
    assert not machine.until("vCPUs hang", 6), "".join(machine.said)
    machine.do("cont")
    begin = time.monotonic()
    found, _ = machine.report(20)
    took = time.monotonic() - begin
    assert took > 2.5, took
    assert found.keys() == places.keys(), "".join(machine.said)
    for vcpu, line in found.items():
        looks = re.findall(r"rip (\w+) rsp (\w+) flags (\w+)", line)
        assert len(looks) == 3 and "host" not in line, line
        for rip, rsp, flags in looks:
            assert int(rip, 16) == places[vcpu], (line, places)
            assert int(rsp, 16) and not int(flags, 16) & INTERRUPTS, line
    # Whoever asks a machine that hangs gets answers, and an end.
    for limit in IN_TIME, 1, 1:
        text, took_it = machine.do("human-monitor-command",
                                   **{"command-line": "info registers -a"})
        assert took_it < limit and text.count("CPU#") == 4, (took_it, text)
    # Once a minute is enough.
    assert not machine.until("vCPUs hang", 8), "".join(machine.said)
    with tempfile.TemporaryDirectory() as place:
        path = os.path.join(place, "saved")
        stop_late(machine)
        now = save(machine, path, "failed")
        assert "has not come to a stop" in now["error-desc"], now
        assert machine.do("query-status")[0]["status"] == "paused"
        print("hangs: a save of it fails:", now["error-desc"])
        for command in "cont", "stop", "quit":
            _, took_it = machine.do(command)
            assert took_it < IN_TIME, (command, took_it)
        machine.qemu.wait(5)
        load(path)
    print(f"hangs: vCPUs {sorted(found)} are in the log after {took:.1f} s, "
          "each with its place")

    # Half a CPU at best is left for it.
    machine = Machine(HANG, cpus={min(os.sched_getaffinity(0))})
    machine.do("qmp_capabilities")
    found, _ = machine.report(30)
    assert "rip" in found[1], "".join(machine.said)
    machine.end()
    print("hangs: one is found on a busy host too")

    machine = Machine(HANG, env={"LD_PRELOAD": sys.argv[1],
                                 "STUCK": "CPU 2/RS"})
    machine.do("qmp_capabilities")
    found, _ = machine.report(20)
    assert "does not come out of the guest" in found[2], "".join(machine.said)
    assert "rip" not in found[2] and "host" not in found[1], found
    machine.end()
    print("hangs: one that does so in the host is told apart")

    # Nobody who reads the log is to look for what isn't there.
    for role, name in ("OPENS", "CPU 1/RS"), ("SELDOM", "CPU 1/RS"), (
            "STARVED", "CPU 2/RS"):
        machine = Machine(HANG, env={"LD_PRELOAD": sys.argv[1], role: name})
        machine.do("qmp_capabilities")
        assert machine.until("vCPU 1 hangs at", 20), "".join(machine.said)
        machine.until("nobody says this", 10)
        for line in machine.said:
            assert f"rootstock: v{name[:5]}, for" not in line, (role, line)
        machine.end()
    print("hangs: not one that takes interrupts again, nor one without a CPU")

    machine = Machine(MISPLACED)
    machine.do("qmp_capabilities")
    misplaced = "which is not in its memory"
    assert machine.until(misplaced, 20), "".join(machine.said)
    assert not machine.until(misplaced, 3)
    assert not any("vCPUs hang" in line for line in machine.said)
    machine.end()
    print("hangs: numbers out of the monitor's memory are not looked at")


main()

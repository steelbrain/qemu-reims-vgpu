#!/usr/bin/env python3
"""QEMU answers while a vCPU hangs, and saves nothing of such a machine. One
whose vCPU is only slow is saved whole, or not at all.

  alive.py QEMU'S COMMAND, with x-x0= at the end of -accel's

SPDX-License-Identifier: GPL-2.0-or-later
"""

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

HANG, SLOW = 9, 11


class Machine:
    """QEMU with the stand-in monitor, and what it says"""

    def __init__(self, x0, *more):
        command = [a + str(x0) if a.endswith("x-x0=") else a
                   for a in sys.argv[1:]]
        self.qemu = subprocess.Popen(
            command + ["-monitor", "none", "-qmp", "stdio", *more],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
            preexec_fn=child.goes_with_us)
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
        begin = time.monotonic()
        self.qemu.stdin.write(json.dumps(
            {"execute": command, "arguments": arguments}) + "\n")
        self.qemu.stdin.flush()
        while True:
            try:
                answer = json.loads(self.answers.get(timeout=20))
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


def stop_late(machine):
    """A stop that comes back without one vCPU"""
    _, took = machine.do("stop")
    assert 1.5 < took < 3.5, took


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
    """One of its vCPUs takes no interrupts for 3 s from now on."""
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
    assert machine.until("vCPU 1 hangs", 20), "".join(machine.said)
    # Only the first of them waits for the vCPU that hangs.
    for limit in 3.5, 1, 1:
        text, took = machine.do("human-monitor-command",
                                **{"command-line": "info registers -a"})
        assert took < limit and text.count("CPU#") == 4, (took, text)
    with tempfile.TemporaryDirectory() as place:
        path = os.path.join(place, "saved")
        stop_late(machine)
        now = save(machine, path, "failed")
        assert "has not come to a stop" in now["error-desc"], now
        assert machine.do("query-status")[0]["status"] == "paused"
        print("hangs: a save of it fails:", now["error-desc"])
        for command in "cont", "stop", "quit":
            _, took = machine.do(command)
            assert took < 3.5, (command, took)
        machine.qemu.wait(5)
        load(path)
    print("hangs: whoever asks such a machine gets answers, and an end")


main()

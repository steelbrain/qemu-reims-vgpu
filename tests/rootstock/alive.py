#!/usr/bin/env python3
"""QEMU answers while a vCPU hangs, and saves nothing of such a machine.

  alive.py QEMU'S COMMAND, with x-x0= at the end of -accel's

SPDX-License-Identifier: GPL-2.0-or-later
"""

import json
import os
import queue
import subprocess
import sys
import tempfile
import threading
import time

import child

HANG = 9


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


def save(machine, path):
    """A stop and a save at once behind registers that were not to be had"""
    _, took = machine.do("stop")
    assert took < 3.5, took
    machine.do("migrate", uri=f"file:{path}")
    end = time.monotonic() + 20
    while (now := machine.do("query-migrate")[0])["status"] != "failed":
        assert now["status"] != "completed", "a vCPU that hangs was saved"
        assert time.monotonic() < end, now
        time.sleep(0.02)
    assert "has not come to a stop" in now["error-desc"], now
    assert machine.do("query-status")[0]["status"] == "paused"
    print("hangs: a save of it fails:", now["error-desc"])


def load(path):
    """What a save that failed has left does not go on as a machine."""
    if os.path.exists(path):
        left = Machine(HANG, "-incoming", f"file:{path}")
        status = left.qemu.wait(20)
        assert not left.until("rootstock: start", 1), "".join(left.said)
        assert status == 1, (status, left.said)
        print("hangs: what is left of the save:", "".join(left.said[-2:]))


def main():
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
        save(machine, path)
        for command in "cont", "stop", "quit":
            _, took = machine.do(command)
            assert took < 3.5, (command, took)
        machine.qemu.wait(5)
        load(path)
    print("hangs: whoever asks such a machine gets answers, and an end")


main()

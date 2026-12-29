#!/usr/bin/env python3
"""Looks at the ARM registers that the stand-in monitor shows, and at memory
through its ARM page tables, as a user and as gdb would.

  debug.py QEMU'S COMMAND, with -gdb unix:PATH

SPDX-License-Identifier: GPL-2.0-or-later
"""

import json
import re
import socket
import subprocess
import sys
import threading
import time

import child
import clock

VA = 0x123456784010
MARK = 0x1122334455667788
CPUS = 4


class Machine:
    def __init__(self, command):
        self.qemu = subprocess.Popen(
            command + ["-monitor", "none", "-qmp", "stdio"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.PIPE, text=True,
            preexec_fn=child.goes_with_us)
        self.ready = threading.Semaphore(0)
        self.said = []
        threading.Thread(target=self.log, daemon=True).start()
        limit = threading.Timer(60, self.qemu.kill)
        limit.daemon = True     # or the end of this script waits for it
        limit.start()
        self.ask("qmp_capabilities")

    def log(self):
        for line in self.qemu.stderr:
            print(line, end="", flush=True)
            self.said.append(line)
            if "look now" in line:
                self.ready.release()

    def wait(self):
        assert self.ready.acquire(timeout=20), "the monitor is not ready"

    def ask(self, command, **arguments):
        json.dump({"execute": command, "arguments": arguments},
                  self.qemu.stdin)
        self.qemu.stdin.flush()
        for line in self.qemu.stdout:
            answer = json.loads(line)
            if "error" in answer:
                raise AssertionError(answer)
            if "return" in answer:
                return answer["return"]
        raise AssertionError("QEMU has ended")

    def say(self, line):
        text = self.ask("human-monitor-command", **{"command-line": line})
        return text.replace("\r", "")

    def registers(self):
        """Each vCPU's X0, after a check of the others."""
        text = self.say("info registers -a")
        found = re.split(r"CPU#\d+\n", text)[1:]
        assert len(found) == CPUS, text
        counts = []
        for cpu, text in enumerate(found[:3]):
            values = {name: int(value, 16) for name, value in
                      re.findall(r"\b(PC|X\d\d|SP|PSTATE)=([0-9a-f]+)", text)}
            for n in range(1, 31):
                assert values[f"X{n:02}"] == cpu << 32 | n, text
            assert values["PC"] == 0xfffffe0000004000 + cpu * 4, text
            assert values["SP"] == 0x2000 + cpu, text
            assert values["PSTATE"] == 0x600003c5, text
            counts.append(values["X00"])
        return counts


def gdb(path, asked):
    """gdb's answers to packets."""
    answers = []
    with socket.socket(socket.AF_UNIX) as s:
        s.settimeout(10)
        s.connect(path)
        for text in asked:
            s.sendall(f"${text}#{sum(text.encode()) % 256:02x}".encode())
            got = ""
            while not re.search(r"\$[^#]*#..", got):
                got += s.recv(65536).decode()
            answers.append(re.search(r"\$([^#]*)#", got)[1])
            s.sendall(b"+")
    return answers


def main():
    command = sys.argv[1:]
    machine = Machine(command)
    machine.wait()

    # While the machine runs: it goes on behind each look.
    begin = time.monotonic()
    first = machine.registers()
    took = time.monotonic() - begin
    second = machine.registers()
    assert all(a < b for a, b in zip(first, second)), (first, second)
    for half in (0, 0xffff800000000000):
        text = machine.say(f"x /1gx {VA | half:#x}")
        assert f"{MARK:#018x}" in text, text
    text = machine.say(f"x /1gx {VA + 0x4000:#x}")
    assert "Cannot access memory" in text, text

    # What KVM counts of the VM and of each vCPU.
    for target, count in ("vm", 1), ("vcpu", CPUS):
        found = machine.ask("query-stats", target=target)
        assert len(found) == count, found
    assert all(stat["value"] > 0 for vcpu in found for stat in vcpu["stats"]
               if stat["name"] == "exits"), found

    # While it is stopped nothing moves.
    machine.ask("stop")
    third = machine.registers()
    assert machine.registers() == third
    clock.look(machine.ask)
    # Nor does the guest's counter, but the machine's clock goes on. The
    # stand-in tells of a step and of a timer that is lost.
    time.sleep(3)
    machine.ask("cont")
    clock.look(machine.ask)
    assert all(a < b for a, b in zip(third, machine.registers()))
    time.sleep(1)
    wrong = [line for line in machine.said if "the counter" in line or
             "a timer" in line]
    assert not wrong, wrong

    path = re.search(r"unix:([^,]*)", command[command.index("-gdb") + 1])[1]
    stop, registers, memory, step, _ = gdb(
        path, ["?", "g", f"m{VA:x},8", "Z0,1000,4", "D"])
    assert stop.startswith("T"), stop
    x5 = int.from_bytes(bytes.fromhex(registers)[40:48], "little")
    assert x5 == 5, registers
    assert int.from_bytes(bytes.fromhex(memory), "little") == MARK, memory
    assert step != "OK", step

    machine.ask("system_reset")
    machine.wait()
    machine.registers()
    machine.ask("quit")
    assert machine.qemu.wait(10) == 0
    print(f"a debugger's look at {CPUS} vCPUs: {took * 1000:.1f} ms")


main()

#!/usr/bin/env python3
"""A kernel with 48 bits of address in each half under a real monitor, on virt.

    tests/rootstock/wide.py QEMU MONITOR KERNEL OTHER INITRAMFS

KERNEL has 48 bits and OTHER, with pages of 16 KiB, 47. INITRAMFS gives a shell
on the serial port and says "guest: shell" before. The machine begins with
KERNEL, is reset to OTHER and back, and is saved and loaded while it is a wide
one. After each of these its shell has to answer.

SPDX-License-Identifier: GPL-2.0-or-later
"""

import atexit
import json
import os
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

WIDE = "goes on as a wide one"
COUNT = 0x7ff00000              # behind what Linux uses, by `mem=`
MIB = 1 << 20


def by_turns(kernels):
    """An image that begins with the kernels by turns, one at each reset."""
    places, at = [], 2 * MIB
    for kernel in kernels:
        places.append(at)
        size = max(len(kernel), struct.unpack_from("<Q", kernel, 16)[0])
        at += (size + 2 * MIB - 1) // (2 * MIB) * 2 * MIB
    first, second = (place >> 16 for place in places)
    code = [
        0xd2a00009 | COUNT >> 16 << 5,  # movz x9, #COUNT >> 16, lsl #16
        0xb940012a,                     # ldr w10, [x9]
        0x1100054b,                     # add w11, w10, #1
        0xb900012b,                     # str w11, [x9]
        0x9000000c,                     # adrp x12, this page
        0xd2a0000d | first << 5,        # movz x13, #first, lsl #16
        0x3600004a,                     # tbz w10, #0, the next but one
        0xd2a0000d | second << 5,       # movz x13, #second, lsl #16
        0x8b0d018c,                     # add x12, x12, x13
        0xd61f0180,                     # br x12
    ]
    image = bytearray(places[1] + len(kernels[1]))
    struct.pack_into("<IIQQQ", image, 0, 0x14000010, 0, 0, at, 0xa)
    image[56:60] = b"ARM\x64"
    struct.pack_into(f"<{len(code)}I", image, 64, *code)
    for place, kernel in zip(places, kernels):
        image[place:place + len(kernel)] = kernel
    return bytes(image)


class Machine:
    """A QEMU with its serial port, its log and its QMP."""

    def __init__(self, command, directory, *more):
        self.serial = self.log = ""
        self.seen = 0
        # Not a pair of sockets that is handed on: Windows can't do that.
        wait = [socket.create_server(("127.0.0.1", 0)) for _ in range(2)]
        qmp, serial = (f"tcp:127.0.0.1:{s.getsockname()[1]}" for s in wait)
        self.qemu = subprocess.Popen(
            [*command, "-qmp", qmp, "-serial", serial, *more],
            stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, cwd=directory)
        atexit.register(self.qemu.kill)
        for server in wait:
            server.settimeout(60)
        connections = [server.accept()[0] for server in wait]
        for connection in connections:
            connection.settimeout(None)
        self.qmp, self.line = connections[0].makefile("rw"), connections[1]
        threading.Thread(target=self.read_serial, daemon=True).start()
        threading.Thread(target=self.read_log, daemon=True).start()
        self.qmp.readline()
        self.ask("qmp_capabilities")

    def read_serial(self):
        while got := self.line.recv(4096):
            self.serial += got.decode(errors="replace")

    def read_log(self):
        for got in self.qemu.stderr:
            self.log += got.decode(errors="replace")

    def ask(self, what, **how):
        self.qmp.write(json.dumps({"execute": what, "arguments": how}) + "\n")
        self.qmp.flush()
        while True:
            answer = json.loads(self.qmp.readline())
            assert "error" not in answer, answer
            if "return" in answer:
                return answer["return"]

    def wait(self, words):
        """Until the serial port has said that, behind the last such wait."""
        end = time.monotonic() + 120
        while (at := self.serial.find(words, self.seen)) < 0:
            if time.monotonic() > end or self.qemu.poll() is not None:
                sys.exit(f"no {words!r}:\n{self.serial[-3000:]}\n{self.log}")
            time.sleep(0.05)
        self.seen = at + len(words)

    def page_size(self):
        """The shell answers, and says of how many KiB the pages are."""
        time.sleep(1)
        for part in "grep -m1 ", "KernelP ", "/proc/se", "lf/smaps", "\n":
            self.line.sendall(part.encode())
            time.sleep(0.2)
        self.wait("KernelPageSize:")
        self.wait("kB")
        return int(self.serial[:self.seen].split()[-2])

    def wides(self):
        time.sleep(0.5)
        return self.log.count(WIDE)

    def end(self):
        try:
            self.ask("quit")
        except (ConnectionError, json.JSONDecodeError):
            pass                # It may be gone before its answer is read.
        assert self.qemu.wait(30) == 0, self.log


def main():
    if len(sys.argv) != 6:
        sys.exit(__doc__)
    qemu, monitor, *kernels, initramfs = map(os.path.abspath, sys.argv[1:])
    kernels = [open(kernel, "rb").read() for kernel in kernels]

    with tempfile.TemporaryDirectory() as directory:
        with open(f"{directory}/image", "wb") as file:
            file.write(by_turns(kernels))
        command = [
            qemu, "-M", "virt", "-smp", "4", "-m", "1G", "-display", "none",
            "-nodefaults", "-kernel", "image", "-initrd", initramfs, "-append",
            "console=ttyAMA0 panic=-1 mem=960M guest.shell", "-accel",
            f"rootstock,monitor={monitor},store={directory}/store"]
        machine = Machine(command, directory)
        for pages, wides in (4, 1), (16, 1), (4, 2):
            machine.wait("guest: shell")
            assert machine.page_size() == pages
            assert machine.wides() == wides, machine.log
            print(f"pages of {pages} KiB, wide {wides} times", flush=True)
            if (pages, wides) != (4, 2):
                machine.ask("system_reset")

        # Saved as a wide one: it asks for that anew where it goes on.
        machine.ask("stop")
        machine.ask("migrate", uri="file:state")
        while (state := machine.ask("query-migrate")["status"]) != "completed":
            assert state != "failed", machine.log
            time.sleep(0.1)
        machine.end()
        machine = Machine(command, directory, "-incoming", "file:state", "-S")
        while machine.ask("query-status")["status"] == "inmigrate":
            time.sleep(0.1)
        machine.ask("cont")
        assert machine.page_size() == 4
        # Each of its vCPUs may ask.
        assert machine.wides() >= 1, machine.log
        machine.end()
        print("saved, loaded, and wide again")


main()

"""
The host's list of name servers can be on a busy disk. A guest that asks for a
name waits for that, and nothing else does: names.py QEMU NAMES_SO, where the
latter is names.c.

SPDX-License-Identifier: GPL-2.0-or-later
"""
import json
import os
import select
import socket
import struct
import subprocess
import sys
import tempfile
import time

import child

GUEST, HOST = bytes.fromhex("525400123456"), bytes.fromhex("525500000202")
IP = {name: socket.inet_aton(f"10.0.2.{last}")
      for name, last in (("host", 2), ("names", 3), ("guest", 15))}


def checksum(data):
    """The internet's checksum of @data"""
    data += b"\0" * (len(data) % 2)
    total = sum(struct.unpack(f"!{len(data) // 2}H", data))
    while total >> 16:
        total = (total & 0xffff) + (total >> 16)
    return ~total & 0xffff


def arp():
    """Asks who has the host's address."""
    return (b"\xff" * 6 + GUEST + struct.pack("!HHHBBH", 0x806, 1, 0x800, 6, 4, 1)
            + GUEST + IP["guest"] + bytes(6) + IP["host"])


def question(number):
    """The guest's question to its name server"""
    udp = struct.pack("!HHHH", 5000 + number, 53, 8 + 17, 0)
    dns = struct.pack("!HHHHHHBHH", number, 0x100, 1, 0, 0, 0, 0, 1, 1)
    ip = struct.pack("!BBHHHBBH", 0x45, 0, 20 + 25, number, 0, 64, 17, 0)
    ip += IP["guest"] + IP["names"]
    ip = ip[:10] + struct.pack("!H", checksum(ip)) + ip[12:]
    return HOST + GUEST + b"\x08\0" + ip + udp + dns


def question6(number):
    """The same by IPv6"""
    dns = struct.pack("!HHHHHHBHH", number, 0x100, 1, 0, 0, 0, 0, 1, 1)
    ends = (socket.inet_pton(socket.AF_INET6, "fec0::15") +
            socket.inet_pton(socket.AF_INET6, "fec0::3"))
    udp = struct.pack("!HHHH", 5000 + number, 53, 8 + 17, 0) + dns
    udp = (udp[:6] + struct.pack("!H", checksum(
        ends + struct.pack("!II", len(udp), 17) + udp)) + udp[8:])
    return (HOST + GUEST + b"\x86\xdd" +
            struct.pack("!IHBB", 6 << 28, len(udp), 17, 64) + ends + udp)


class Machine:
    """QEMU without a guest: this is what sits at its network."""

    def __init__(self, folder):
        self.file = os.path.join(folder, "names")
        self.servers = []
        for last in 1, 2:
            server = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            port = self.servers[0].getsockname()[1] if self.servers else 0
            server.bind((f"127.0.0.{last}", port))
            self.servers.append(server)
        self.net = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        ends = [os.path.join(folder, end) for end in ("here", "there")]
        self.net.bind(ends[0])
        self.serve(1)
        env = dict(os.environ, LD_PRELOAD=sys.argv[2], NAMES_FILE=self.file,
                   NAMES_PORT=str(self.servers[0].getsockname()[1]))
        self.qemu = subprocess.Popen(
            [sys.argv[1], "-M", "none", "-nodefaults", "-display", "none",
             "-accel", "rootstock,monitor=" + sys.argv[3],
             "-qmp", "stdio", "-netdev", "user,id=user",
             "-netdev", "dgram,id=here,local.type=unix,local.path=" + ends[1] +
             ",remote.type=unix,remote.path=" + ends[0],
             "-netdev", "hubport,id=a,hubid=0,netdev=user",
             "-netdev", "hubport,id=b,hubid=0,netdev=here"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, env=env,
            preexec_fn=child.goes_with_us)
        self.qemu.stdout.readline()
        self.command("qmp_capabilities")
        self.net.connect(ends[1])
        self.net.send(arp())

    def serve(self, last):
        """Names the server 127.0.0.@last in the host's file, as a VPN does."""
        with open(self.file + ".new", "w", encoding="ascii") as new:
            new.write(f"nameserver 127.0.0.{last}\n")
        os.rename(self.file + ".new", self.file)

    def command(self, name):
        """Has QEMU do it, which takes its main lock."""
        self.qemu.stdin.write(json.dumps({"execute": name}).encode() + b"\n")
        self.qemu.stdin.flush()
        while b'"return"' not in self.qemu.stdout.readline():
            pass

    def ask(self, number, limit=5):
        """
        Asks for a name. After how long the answer came, from which server, and
        the longest that QEMU and the rest of the network took meanwhile
        """
        begin = time.monotonic()
        self.net.send(question(number))
        longest = 0
        while time.monotonic() - begin < limit:
            asked = time.monotonic()
            self.net.send(arp())
            self.command("query-status")
            heard = False
            while not heard:
                ready, _, _ = select.select([self.net] + self.servers, [], [], 5)
                assert ready, "the network says nothing"
                for one in ready:
                    data, sender = one.recvfrom(2048)
                    if one is not self.net:
                        mark = bytes([self.servers.index(one) + 1])
                        one.sendto(data[:2] + b"\x81\x80" + data[4:] + mark,
                                   sender)
                    elif data[12:14] == b"\x08\x06":
                        heard = heard or data[20:22] == b"\0\x02"
                    elif data[42:44] == struct.pack("!H", number):
                        return (time.monotonic() - begin, data[-1],
                                max(longest, time.monotonic() - asked))
            longest = max(longest, time.monotonic() - asked)
            time.sleep(0.02)
        raise TimeoutError("no answer")


def cases():
    """The cases, one after the other"""
    with tempfile.TemporaryDirectory() as folder:
        machine = Machine(folder)
        time.sleep(1)
        took, server, longest = machine.ask(1)
        print(f"a name's answer came after {took:.2f} s, "
              f"and all else within {longest * 1000:.0f} ms")
        assert took > 0.9 and server == 1 and longest < 0.5, server
        took, server, longest = machine.ask(2)
        assert took < 0.5 and server == 1 and longest < 0.5, (took, server)
        # The host is in another network now.
        machine.serve(2)
        time.sleep(1.5)
        took, server, longest = machine.ask(3)
        print(f"the new server's answer came after {took:.2f} s")
        assert took > 0.9 and server == 2 and longest < 0.5, (server, longest)
        time.sleep(1.5)
        begin = time.monotonic()
        machine.net.send(question6(4))
        for _ in range(20):
            machine.command("query-status")
            time.sleep(0.02)
        took = time.monotonic() - begin
        assert took < 0.9, took
        # It ends amid a look.
        time.sleep(2)
        machine.net.send(question(5))
        time.sleep(0.2)
        machine.command("quit")
        assert machine.qemu.wait(10) == 0
    print("names: all as it should be")


def main():
    """A busy disk can stop this program itself for over half a second. What
    QEMU waits for it waits for each time."""
    for time_left in 2, 1, 0:
        try:
            return cases()
        except AssertionError as error:
            if not time_left:
                raise
            print("names: too late, and tried again:", error)


main()

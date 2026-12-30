#!/usr/bin/env python3
"""Saves a machine that runs the stand-in monitor, and goes on with it.

  save.py FILE OLDER MARKS QEMU'S COMMAND, with an x-x0= that has no number yet

OLDER is a monitor that can't look before it goes on, and MARKS is marks.c.

SPDX-License-Identifier: GPL-2.0-or-later
"""

import hashlib
import json
import os
import resource
import struct
import subprocess
import sys
import threading
import time

import child
import clock

SAVE = 4
REFUSE = 5
WIDEN = 13


class Machine:
    def __init__(self, command, mode, *more, env=None):
        command = [a + str(mode) if a.endswith("x-x0=") else a
                   for a in command]
        self.qemu = subprocess.Popen(
            command + ["-monitor", "none", "-qmp", "stdio", *more],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.PIPE, text=True,
            env=env and {**os.environ, **env},
            # A file at its limit is an error then, and no signal.
            restore_signals=False, preexec_fn=child.goes_with_us)
        self.said = []
        self.more = threading.Condition()
        self.reader = threading.Thread(target=self.log, daemon=True)
        self.reader.start()
        # A saved machine goes on once the disk has it, which may be busy.
        end = threading.Timer(180, self.qemu.kill)
        end.daemon = True
        end.start()

    def log(self):
        for line in self.qemu.stderr:
            print(line, end="", flush=True)
            with self.more:
                self.said.append(line)
                self.more.notify()

    def wait(self, words, times=1):
        with self.more:
            assert self.more.wait_for(
                lambda: sum(words in line for line in self.said) >= times,
                20), f"no '{words}'"

    def ask(self, command, wrong=False, **arguments):
        json.dump({"execute": command, "arguments": arguments},
                  self.qemu.stdin)
        try:
            self.qemu.stdin.flush()
        except BrokenPipeError:
            pass
        for line in self.qemu.stdout:
            answer = json.loads(line)
            if "error" in answer:
                assert wrong, answer
                return answer["error"]["desc"]
            if "return" in answer:
                assert not wrong, answer
                return answer["return"]
        self.reader.join()
        raise AssertionError(f"QEMU has ended: {self.qemu.wait(20)}")

    def save(self, path):
        self.ask("migrate", uri=f"file:{path}")
        end = time.monotonic() + 30
        while time.monotonic() < end:
            now = self.ask("query-migrate")
            if now["status"] in ("completed", "failed"):
                return now
            time.sleep(0.02)
        raise AssertionError(now)

    def go_on(self):
        """It was saved while it stood still, and so it does once loaded."""
        self.ask("qmp_capabilities")
        end = time.monotonic() + 30
        while self.ask("query-status")["status"] != "paused":
            assert time.monotonic() < end, "it is still being loaded"
            time.sleep(0.02)
        clock.look(self.ask)
        self.ask("cont")
        return self

    def end(self, status):
        """What it said until it ended."""
        self.qemu.stdout.read()
        self.reader.join()
        assert self.qemu.wait(20) == status, "".join(self.said)
        return "".join(self.said)


def overlay(base, path):
    """An empty qcow2 file over a new raw one of 1 MiB."""
    with open(base, "wb") as f:
        f.truncate(1 << 20)
    name, kind, k = base.encode(), b"raw", 1 << 16
    more = struct.pack(">II8sII", 0xe2792aca, len(kind), kind, 0, 0)
    head = struct.pack(">4sIQIIQIIQQIIQ", b"QFI\xfb", 2, 72 + len(more),
                       len(name), 16, 1 << 20, 0, 1, 3 * k, k, 1, 0, 0)
    with open(path, "wb") as f:
        for part in (head + more + name, struct.pack(">Q", 2 * k),
                     struct.pack(">4H", 1, 1, 1, 1), b""):
            f.write(part.ljust(k, b"\0"))


def disks_of(command):
    """The files of its disks, each with the one behind it."""
    files = [a.split("file=")[1] for a in command
             if a.startswith("if=") and "file=" in a]
    return files + [f + "-base" for f in files if os.path.exists(f + "-base")]


def widens(command):
    """The monitor asks for a machine with 48 bits of address, and another one
    goes on from its state. That one asks for the second way, and a third goes
    on. A stop may come before that or behind it."""
    for pause in None, 0, 0, 0.001, 0.002, 0.004, 0.01:
        machine = Machine(command, WIDEN)
        machine.ask("qmp_capabilities")
        machine.wait("wants 48 bits")
        if pause is not None:
            time.sleep(pause)
            try:
                machine.ask("stop")
                machine.ask("cont")
            except AssertionError as error:
                assert "QEMU has ended: 0" in str(error), error
        went = machine.end(0)
        assert "all tests passed" in went, went
        assert "wants 48 bits in way 2" in went, went
        assert "wants 48 bits in way 1" in went, went


def main():
    path, older, marks, command = *sys.argv[1:4], sys.argv[4:]

    # An overlay that nothing uses is a disk all the same.
    over = path + "-over"
    overlay(over + "-base", over)
    command += ["-drive", f"if=none,id=over,format=qcow2,file={over}"]
    disks = disks_of(command)

    widens(command)
    machine = Machine(command, SAVE)
    machine.ask("qmp_capabilities")
    machine.wait("save now")
    # Who asks before the stop hears of nothing against a save. A save while
    # it runs is refused, and it runs on.
    before = machine.ask("query-migrate")
    assert "blocked-reasons" not in before, before
    now = machine.save(path)
    assert now["status"] == "failed", now
    assert "stop it first" in now["error-desc"], now
    assert machine.ask("query-status")["running"]

    # The host's disk is full: that save fails, and nothing else.
    machine.ask("stop")
    limits = resource.prlimit(machine.qemu.pid, resource.RLIMIT_FSIZE)
    resource.prlimit(machine.qemu.pid, resource.RLIMIT_FSIZE,
                     (1 << 20, limits[1]))
    now = machine.save(path + "-full")
    assert now["status"] == "failed", now
    print("a full disk:", now["error-desc"])
    resource.prlimit(machine.qemu.pid, resource.RLIMIT_FSIZE, limits)
    machine.ask("cont")
    machine.wait("it goes on")

    # It is saved twice, and runs in between and behind.
    for times in 2, 3:
        machine.wait("save now", times)
        machine.ask("stop")
        begin = time.monotonic()
        now = machine.save(path)
        assert now["status"] == "completed", now
        print(f"saved in {time.monotonic() - begin:.2f} s, "
              f"{os.stat(path).st_blocks // 2048} MiB")
        times_then = {d: os.stat(d) for d in disks}
        if times == 2:
            machine.ask("cont")
            machine.wait("it goes on", times)
            for d in disks:
                changed = os.stat(d).st_mtime_ns != times_then[d].st_mtime_ns
                assert changed != d.endswith("-base"), d
    machine.ask("quit")
    machine.end(0)

    def as_then():
        for d, was in times_then.items():
            os.utime(d, ns=(was.st_atime_ns, was.st_mtime_ns))

    # One that has never run has nothing to save.
    machine = Machine(command, SAVE, "-S")
    machine.ask("qmp_capabilities")
    now = machine.save(path + "-none")
    assert now["status"] == "failed", now
    assert "only just been started" in now["error-desc"], now
    machine.ask("quit")
    machine.end(0)

    # What was cut off does not go on, and has done nothing to the disks. The
    # last bytes only describe the rest.
    whole = os.stat(path).st_size
    with open(path, "rb") as f:
        mark = f.read().index(b"rootstock/whole")
    print(f"{whole} bytes, the last mark at {mark}")
    for end in 0, whole // 4, whole // 2, whole - 65536, mark, mark + 23:
        for zeros in False, True:
            cut = path + "-cut"
            with open(path, "rb") as f, open(cut, "wb") as t:
                t.write(f.read(end))
                t.truncate(whole if zeros else end)
            as_then()
            machine = Machine(command, SAVE, "-incoming", f"file:{cut}")
            try:
                machine.go_on()
            except AssertionError as error:
                assert "QEMU has ended: 1" in str(error), error
            went = machine.end(1)
            assert "rootstock: start " not in went, went
            print(f"cut at {end}{' with zeros' if zeros else ''}: "
                  f"{went.strip().splitlines()[-2:]}")
            for d, was in times_then.items():
                assert os.stat(d).st_mtime_ns == was.st_mtime_ns, d
    os.unlink(cut)

    as_then()
    store = path + "-store"
    with open(store, "wb") as f:
        f.write(b"code" * 1024)
        f.truncate(1 << 20)
    accel = next(i for i, a in enumerate(command) if a.startswith("rootstock,"))

    def with_accel(*options, old=None):
        """The command with these options of the accelerator, or OLDER."""
        changed = list(command)
        parts = changed[accel].split(",")
        if old:
            parts = [f"monitor={old}" if p.startswith("monitor=") else p
                     for p in parts]
        changed[accel] = ",".join([*parts[:-1], *options, parts[-1]])
        return changed

    def looks():
        """All that belongs to the saved machine, byte for byte."""
        now = {}
        for name in path, store, *disks:
            with open(name, "rb") as f:
                now[name] = (hashlib.sha256(f.read()).digest(),
                             name == store or os.stat(name).st_mtime_ns)
        return now

    def refused(words, command, saved=path, mode=SAVE):
        """It says so while it is loaded, and has changed nothing."""
        before = looks()
        machine = Machine(command, mode, "-incoming", "defer")
        machine.ask("qmp_capabilities")
        machine.ask("migrate-incoming", uri=f"file:{saved}",
                    **{"exit-on-error": False})
        end = time.monotonic() + 30
        while True:
            now = machine.ask("query-migrate")
            if now.get("status") == "failed":
                break
            assert now.get("status") != "completed", f"it fits: {words}"
            assert time.monotonic() < end, now
            time.sleep(0.02)
        assert words in now["error-desc"], now
        print("refused as it was loaded:", now["error-desc"])
        # It is no other machine for that, and still waits for a saved one.
        assert machine.ask("query-status")["status"] == "inmigrate"
        machine.ask("quit")
        went = machine.end(0)
        assert "rootstock: start 2" not in went, went
        assert looks() == before
        return went

    # Every reason comes while it is loaded. First what QEMU knows.
    kept = with_accel(f"store={store},store-size=1M")
    other = list(kept)
    other[other.index("-smp") + 1] = "2"
    refused("saved with 4 vCPUs", other)
    more = path + "-more"
    with open(more, "wb") as f:
        f.truncate(1 << 20)
    refused("disks in", kept + ["-drive", f"if=none,format=raw,file={more}"])
    # Then what only the monitor does, in its own words.
    refused("not this one", kept, mode=REFUSE)
    with open(path, "rb") as f:
        wrong = bytearray(f.read())
    state = wrong.index(bytes(i * 7 & 255 for i in range(5000)))
    wrong[state + 4000] ^= 1
    with open(path + "-wrong", "wb") as f:
        f.write(wrong)
    went = refused("byte 4000 of the state", kept, path + "-wrong")
    assert "the monitor has stopped" in went
    os.unlink(path + "-wrong")

    # One that can't look says it when it is to run, as ever.
    old = with_accel(old=older)
    went = Machine(old, REFUSE, "-incoming", f"file:{path}").go_on().end(1)
    assert "cannot go on with this saved machine" in went
    as_then()

    # A disk that can't be marked ends it, and all have their times again.
    before = looks()
    marked = sum(not d.endswith("-base") for d in disks)
    for fails in range(1, marked + 1):
        machine = Machine(command, SAVE, "-incoming", f"file:{path}",
                          env={"LD_PRELOAD": marks, "MARKS_FAIL": str(fails)})
        try:
            machine.go_on()
        except AssertionError as error:
            assert "QEMU has ended: 1" in str(error), error
        went = machine.end(1)
        assert "cannot be marked as changed" in went, went
        assert "is lost" not in went and "rootstock: start " not in went, went
        assert looks() == before

    # So it still goes on, once.
    machine = Machine(kept, SAVE, "-incoming", f"file:{path}")
    went = machine.go_on().end(0)
    assert "all tests passed" in went
    assert "the monitor can go on with the saved VM" in went
    refused("has changed since the VM was saved", kept)

    as_then()
    went = Machine(old, SAVE, "-incoming", f"file:{path}").go_on().end(0)
    assert "all tests passed" in went

    # The name of the CPUs is none of the state's: the monitor has it in its own.
    as_then()
    named = command + ["-cpu", "max,midr=0x410fd490"]
    went = Machine(named, SAVE, "-incoming", f"file:{path}").go_on().end(0)
    assert "all tests passed" in went
    assert "name is to be 0x410fd490" in went, went

    # One that was saved under TCG is refused with a sentence.
    if "tcg" in subprocess.run([command[0], "-accel", "help"], text=True,
                               stdout=subprocess.PIPE).stdout.split():
        as_then()
        emulated = command + ["-cpu", "max", "-S"]
        emulated[emulated.index("-accel") + 1] = "tcg"
        machine = Machine(emulated, SAVE)
        machine.ask("qmp_capabilities")
        now = machine.save(path + "-tcg")
        assert now["status"] == "completed", now
        machine.ask("quit")
        machine.end(0)
        machine = Machine(command, SAVE, "-incoming", f"file:{path}-tcg")
        try:
            machine.go_on()
        except AssertionError as error:
            assert "QEMU has ended: 1" in str(error), error
        went = machine.end(1)
        assert "start 1" not in went, went
        print(f"saved under TCG: {went.strip().splitlines()}")
        os.unlink(path + "-tcg")

    # A disk that has changed is not the one that the memory knows, whatever
    # the clock says, and neither is one whose backing file has.
    for d in disks:
        for hours in -1, 1:
            as_then()
            then = times_then[d].st_mtime_ns + hours * 3600 * 10 ** 9
            os.utime(d, ns=(then, then))
            went = Machine(command, SAVE, "-incoming", f"file:{path}").end(1)
            assert f"'{d}' has changed since the VM was saved" in went, d
    print(f"saved, and went on, with {len(disks)} files of disks")


main()

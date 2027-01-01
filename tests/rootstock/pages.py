#!/usr/bin/env python3
"""Nobody else is to wait for a large page: the accelerator takes some for the
monitor's heap at the start, and never has the kernel move what is in use. Nor
does it hold the lock of the process's memory while the kernel looks for one, as
MADV_POPULATE_WRITE does: one write takes it.

  pages.py PAGES.SO FOLDER QEMU'S COMMAND

Where memory is advised to be in large pages, the host's kernel looks for one at
the first write, for up to 0.1 s on a host that is short of them, and that write is
a vCPU's. On a host set to look for one at any write, large pages are
forbidden for what isn't taken yet.

What is taken at the start is to be the end of the monitor's heap, also where
QEMU gets a limit on its memory only then, and before that the kernel's code, 96
MiB before the end of the monitor's memory as start.S says, or where another
monitor says so, if there is room for all of it.

SPDX-License-Identifier: GPL-2.0-or-later
"""

import os
import re
import subprocess
import sys
import threading

import child

MINCORE = 0                     # as a line of pages.c: 1 if all is there
DONTFORK, HUGEPAGE, NOHUGEPAGE, POPULATE_WRITE, COLLAPSE = 10, 14, 15, 23, 25
BLOCK = 2 << 20
LOW = 0xfe000000                # all of the monitor's memory
KERNELS = 24                    # blocks for the kernel's code
KERNELS_AT = 22                 # where a monitor's file has its place, 16 bits
LEFT = 64                       # and as many have to be free beside them


def asked(preload, command, taken=None, defrag=None, limit=None, pieces=None):
    """What QEMU asked for the monitor's memory until all tests had passed:
    (advice, from, size, answer). From: of that memory. And all that it said"""
    env = {**os.environ, "LD_PRELOAD": preload}
    env.update({"TAKEN": str(taken)} if taken is not None else {})
    env.update({"DEFRAG": defrag} if defrag else {})
    env.update({"LIMIT": limit} if limit else {})
    env.update({"BUDDYINFO_FIRST": pieces} if pieces else {})
    qemu = subprocess.Popen(
        command + ["-monitor", "none"], env=env, stdin=subprocess.DEVNULL,
        stderr=subprocess.PIPE, text=True, preexec_fn=child.goes_with_us)
    limit = threading.Timer(30, qemu.kill)
    limit.start()
    asks, said, ran = [], [], False
    for line in qemu.stderr:
        said.append(line)
        if found := re.match(r"(?:madvise (\d+)|mincore) 0x(\w+) 0x(\w+) \d+: "
                             r"(-?\d+)", line):
            asks.append((int(found[1] or MINCORE), int(found[2], 16),
                         int(found[3], 16), int(found[4])))
        ran |= "all tests passed" in line
    limit.cancel()
    qemu.kill()
    qemu.wait()
    assert ran, "".join(said[-20:])
    # The guest's RAM and the devices' have their own rules.
    begin = next(a[1] for a in asks if a[::2] == (DONTFORK, LOW))
    return ([(a[0], a[1] - begin) + a[2:] for a in asks
             if begin <= a[1] < begin + LOW], "".join(said))


def monitor_that_says(command, file, place):
    """@command with a copy of its monitor, @file, for which the kernel's code
    begins @place MiB before the end"""
    at = next(i for i, a in enumerate(command) if "monitor=" in a)
    name = re.search("monitor=([^,]+)", command[at])[1]
    with open(name, "rb") as f:
        image = bytearray(f.read())
    image[KERNELS_AT:KERNELS_AT + 2] = place.to_bytes(2, "little")
    with open(file, "wb") as f:
        f.write(image)
    return (command[:at] + [command[at].replace(name, file)] +
            command[at + 1:])


def free_blocks():
    """How many pieces of 2 MiB this host has free, above the lowest 16 MiB"""
    with open("/proc/buddyinfo") as f:
        zones = [line.split("zone")[1].split() for line in f]
    return sum(int(n) << order for zone in zones if zone[0] != "DMA"
               for order, n in enumerate(zone[10:]))


def main():
    preload, folder, command = sys.argv[1], sys.argv[2], sys.argv[3:]

    for taken in 3, 0, None:
        before = free_blocks()
        asks, _ = asked(preload, command, taken)
        done = 0
        for ask, then in zip(asks, asks[1:] + [(0, 0, 0, 0)]):
            assert ask[0] not in (COLLAPSE, POPULATE_WRITE), ask
            if ask[0] == HUGEPAGE and ask[2] == BLOCK:
                assert then[:3] == (MINCORE,) + ask[1:3], (ask, then)
                done += then[3]
        # Some of them the kernel keeps for itself, up to a hundredth of its
        # memory, and another program may take all for a while.
        if not done and taken != 0 and min(before, free_blocks()) < 1024:
            print("large pages: not tried with this host's own, it has hardly "
                  "any free piece of 2 MiB")
            continue
        assert done == taken if taken is not None else done > 0, done
        print(f"large pages: {done} blocks taken, and nothing moved")

    with open(f"{folder}/defrag", "w") as f:
        f.write("[always] defer defer+madvise madvise never\n")
    asks, _ = asked(preload, command, 3, f"{folder}/defrag")
    assert any(a[::2] == (NOHUGEPAGE, LOW) for a in asks), asks
    print("large pages: forbidden for the rest where any write looks for one")

    enough = KERNELS + LEFT
    for limit, pieces, place in (
            ("max", None, 96), (5 << 30, None, 96), ("max", enough, 96),
            ("max", enough - 1, 96), ("max", LEFT, 96), ("max", LEFT - 1, 96),
            ("max", enough, KERNELS * 2),
            ("max", enough, KERNELS * 2 - 2), ("max", enough, 97),
            ("max", enough, 0xfffe)):
        with open(f"{folder}/limit", "w") as f:
            f.write(f"{limit}\n")
        with open(f"{folder}/pieces", "w") as f:
            f.write(f"Node 0, zone   Normal{'   9' * 9}   {pieces}   0\n")
        before = free_blocks()
        asks, said = asked(preload, monitor_that_says(
                               command, f"{folder}/says.bin", place),
                           KERNELS + 3, limit=f"{folder}/limit",
                           pieces=f"{folder}/pieces" if pieces else None)
        size = int(re.search(r"the monitor may use (\d+) MiB", said)[1])
        end = -(-((size // 2 + 16) << 20) // BLOCK) * BLOCK
        taken = [a[1] for a in asks if a[::2] == (HUGEPAGE, BLOCK)]
        code = [(size - place << 20) + BLOCK * i for i in range(KERNELS)]
        kernels = [at for at in taken if at in code]
        # Only out of what is free, where the code has eight times as much, and
        # never past the end.
        assert kernels == taken[:len(kernels)] == code[:len(kernels)], taken
        fits = ((size << 20) - end >= 8 * place << 20 and
                (pieces or enough) >= enough and
                place >= KERNELS * 2 and place % 2 == 0)
        if not fits or min(before, free_blocks()) >= 1024:
            assert len(kernels) == (KERNELS if fits else 0), (size, taken)
        # Where the host has few, none is asked for at the start, and else no
        # more than one that it doesn't have. And where it has few or is slow,
        # the thread that looks ahead takes others, far below.
        first = int(re.search(r"It has (\d+) MiB from the start", said)[1])
        if pieces and pieces < LEFT:
            assert not first, first
        else:
            assert first or min(before, free_blocks()) < 1024, before
        ends = [end - BLOCK * i for i in (1, 2, 3)]
        taken = [a for a in taken[len(kernels):] if a >= end // 2][:3]
        assert not first or taken and taken == ends[:len(taken)], (size, taken)
        print(f"large pages: {len(kernels)} blocks for the kernel's code, of a "
              f"monitor with {size} MiB, where the host has "
              f"{pieces or 'its own'} free, {place} MiB before the end")
    print("large pages: at the end of the monitor's heap whatever the limit is "
          "later")


main()

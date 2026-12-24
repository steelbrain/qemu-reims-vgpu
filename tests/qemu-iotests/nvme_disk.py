# A driver for an NVMe disk, over qtest, for tests of the disk alone.
#
# SPDX-License-Identifier: GPL-2.0-or-later

import struct
import time

import iotests

# The device's place on the pc machine, and what the driver puts in the guest's
# memory; a test's own data goes to DATA.
SLOT = 5
BAR = 0xe0000000
ASQ, ACQ, SQ, CQ, DATA = (0x100000 + 0x1000 * i for i in range(5))
ENTRIES = 16

# Admin commands
CREATE_SQ = 0x01
CREATE_CQ = 0x05


class Queue:
    """A pair of queues of one id, of which no entry is used twice."""
    def __init__(self, qid: int, sq: int, cq: int) -> None:
        self.qid, self.sq, self.cq, self.used = qid, sq, cq, 0

    def run(self, vm: iotests.VM, opcode: int, nsid: int = 0, prp1: int = 0,
            cdw10: int = 0, cdw11: int = 0, cdw12: int = 0) -> None:
        i = self.used
        self.used += 1
        assert self.used < ENTRIES
        command = struct.pack('<BBHIQQQQIIIIII', opcode, 0, i, nsid, 0, 0,
                              prp1, 0, cdw10, cdw11, cdw12, 0, 0, 0)
        poke(vm, self.sq + 64 * i, command)
        vm.qtest(f'writel {BAR + 0x1000 + 8 * self.qid:#x} {self.used:#x}')

        for _ in range(500):
            answer = vm.qtest(f'readw {self.cq + 16 * i + 14:#x}')
            status = int(answer.split()[1], 16)
            if status & 1:
                assert status == 1, f'command {opcode:#x}: {status >> 1:#x}'
                return
            time.sleep(0.01)
        raise AssertionError(f'command {opcode:#x} did not complete')


def poke(vm: iotests.VM, addr: int, data: bytes) -> None:
    vm.qtest(f'write {addr:#x} {len(data):#x} 0x{data.hex()}')


def config(vm: iotests.VM, offset: int, value: int) -> None:
    vm.qtest(f'outl 0xcf8 {0x80000000 | SLOT << 11 | offset:#x}')
    vm.qtest(f'outl 0xcfc {value:#x}')


def start_disk(vm: iotests.VM) -> Queue:
    """Starts the controller, as a driver does; returns the disk's queues."""
    config(vm, 0x10, BAR)
    config(vm, 0x14, 0)
    config(vm, 0x04, 0x6)

    vm.qtest(f'writel {BAR + 0x24:#x} {(ENTRIES - 1) << 16 | ENTRIES - 1:#x}')
    vm.qtest(f'writeq {BAR + 0x28:#x} {ASQ:#x}')
    vm.qtest(f'writeq {BAR + 0x30:#x} {ACQ:#x}')
    vm.qtest(f'writel {BAR + 0x14:#x} {4 << 20 | 6 << 16 | 1:#x}')
    ready = int(vm.qtest(f'readl {BAR + 0x1c:#x}').split()[1], 16)
    assert ready & 3 == 1, f'the controller did not start: {ready:#x}'

    admin = Queue(0, ASQ, ACQ)
    size_and_id = (ENTRIES - 1) << 16 | 1
    admin.run(vm, CREATE_CQ, prp1=CQ, cdw10=size_and_id, cdw11=1)
    admin.run(vm, CREATE_SQ, prp1=SQ, cdw10=size_and_id, cdw11=1 << 16 | 1)
    return Queue(1, SQ, CQ)

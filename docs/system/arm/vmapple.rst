.. SPDX-License-Identifier: GPL-2.0-or-later

VMApple machine emulation
========================================================================================

VMApple is the device model that the macOS built-in hypervisor called "Virtualization.framework"
exposes to Apple Silicon macOS guests. The "vmapple" machine model in QEMU implements the same
device model, but does not use any code from Virtualization.Framework.

Prerequisites
-------------

To run the vmapple machine model, you need to

 * Run on Apple Silicon, on macOS 12.0 or above, for HVF; or on any host
   under TCG (see `Under TCG`_)
 * Have an already installed copy of a Virtualization.Framework macOS 12 or
   later virtual machine. I will assume that you installed it using the
   `macosvm <https://github.com/s-u/macosvm>`__ CLI.
 * Have a firmware for the machine, such as Ambrosia.
   Virtualization.framework's own, AVPBooter, does not boot on it (see
   `Guest firmware`_).
 * Build QEMU with a crypto library (gnutls, nettle or libgcrypt), whose AES
   ciphers the machine's AES engine runs on. Without one, the engine fails to
   realize and QEMU exits at start.

First, we need to extract the UUID from the virtual machine that you installed. You can do this
by running the shell script in contrib/vmapple/uuid.sh on the macosvm.json file.

.. code-block:: bash
  :caption: uuid.sh script to extract the UUID from a macosvm.json file

  $ contrib/vmapple/uuid.sh "path/to/macosvm.json"

Now we also need to trim the aux partition. It contains metadata that we can just discard:

.. code-block:: bash
  :caption: Command to trim the aux file

  $ dd if="aux.img" of="aux.img.trimmed" bs=$(( 0x4000 )) skip=1

How to run
----------

Then, we can launch QEMU with the firmware and the readily installed target disk images. I
recommend to port forward the VM's ssh and vnc ports to the host to get better interactive access
into the target system:

.. code-block:: bash
  :caption: Example execution command line

  $ UUID="$(contrib/vmapple/uuid.sh 'macosvm.json')"
  $ FIRMWARE="ambrosia.bin"
  $ AUX="aux.img.trimmed"
  $ DISK="disk.img"
  $ qemu-system-aarch64 \
       -serial mon:stdio \
       -m 4G \
       -accel hvf \
       -M vmapple,uuid="$UUID" \
       -bios "$FIRMWARE" \
       -drive file="$AUX",if=pflash,format=raw \
       -drive file="$DISK",if=pflash,format=raw \
       -drive file="$AUX",if=none,id=aux,format=raw \
       -drive file="$DISK",if=none,id=root,format=raw \
       -device vmapple-virtio-blk-pci,variant=aux,drive=aux \
       -device vmapple-virtio-blk-pci,variant=root,drive=root \
       -netdev user,id=net0,ipv6=off,hostfwd=tcp::2222-:22,hostfwd=tcp::5901-:5900 \
       -device virtio-net-pci,netdev=net0

The machine offers virtio-net devices without a control queue: macOS's
driver can miss the completion of its first control command, and its
interface then never comes up. Without the queue the device stays
promiscuous and passes the guest every frame its backend delivers.

The root disk
-------------

macOS reads more than a GiB of its disk until it shows the desktop, mostly in
small pieces, one after the other. Two options on the root disk's device
shorten its waits:

 * ``iothread=ID``, with ``-object iothread,id=ID``, serves the disk on a
   thread of its own instead of the main loop.
 * ``read-ahead=FILE`` keeps a list of what the guest read in the minute after
   its first read. The next start reads that into the host's page cache ahead
   of the guest. It helps where the host has none of the disk in its memory,
   as after the host's own start. FILE need not exist; one that belongs to
   another disk has no effect. With ``cache=none`` or ``cache=directsync`` on
   the drive nothing is read ahead. On a slow disk it gives way to the guest's
   own reads, and it ends early where the host has less than 1 GiB of memory to
   give.

.. code-block:: bash
  :caption: The root disk with both

       -object iothread,id=disk \
       -drive file="$DISK",if=none,id=root,format=raw \
       -device vmapple-virtio-blk-pci,variant=root,drive=root,iothread=disk,read-ahead="$DISK.starts" \

Under TCG
---------

The machine also runs under TCG, on any host, with ``-accel tcg`` in place of
``-accel hvf``. Its CPU type defaults to ``max`` under both; under HVF,
``max`` is the host's CPU. Under TCG, the machine's generic timer counts at
24 MHz, the frequency of Apple silicon's system counter, which HVF passes
through. Ambrosia before 0.1.4 gives every CPU a 24 MHz timebase whatever
the timer's frequency; later versions give the timer's own. The
``max`` CPU has no SME by default under TCG: macOS 14 sizes each thread's
SME state from the longest streaming vector, and with TCG's 2048-bit
vectors it panics as it starts. ``-cpu max,sme=on`` turns SME back on.

The pointer authentication calls of `Guest firmware`_ reach QEMU under TCG,
whose PSCI code answers each of them as not supported, as
Hypervisor.framework does, so a guest needs the same firmware under both.

As it starts, macOS's platform driver asks Virtualization.framework's machine
for a configuration register by writing the physical address of a request to
0x004ffff8. The machine leaves the request unanswered, as HVF leaves an
access to an address with no device, and the driver goes on without the
register; ``-d unimp`` logs the write. Under TCG any other access to an
address with no device is an external abort, which the kernel does not
survive. So the firmware's device tree must not list a device that the
machine lacks and macOS probes, such as Virtualization.framework's CTRR
device at 0x30260000.

Guest firmware
--------------

The machine's RAM starts at 4 GiB, and below it the PCIe MMIO window runs
from 0x50000000 up to RAM. macOS places every PCI BAR below 4 GiB, aligned
to its size, so a device with a 1 GiB BAR needs a free, 1 GiB-aligned
gigabyte there. Virtualization.framework's machine has its RAM at
0x70000000, and its firmware, AVPBooter, keeps its stack there, so AVPBooter
does not boot on this machine. A firmware for it gives macOS this layout in
the device tree; Ambrosia is one.

Under HVF the machine asks for 40 bits of guest physical address, or for the
most the host gives where that is fewer, where HVF's default is 36 bits:
macOS's kernel maps physical addresses of up to 40 bits. HVF gives the guest
that size as its ``ID_AA64MMFR0_EL1.PARange``. RAM must end within it.

The machine places nothing past RAM. From the end of RAM, rounded up to
1 GiB, to the end of the guest's physical addresses, in whole GiB, is room
that a device may map memory into once the guest runs; the read-only machine
properties ``x-pool-room-base`` and ``x-pool-room-size`` give it, and
``reims-graphics-pci`` puts its Shared pool there. Under KVM and TCG its end
is the CPU's ``PARange``, at most 40 bits.

The firmware also makes one change that macOS needs on this machine before
it enters the kernel. The machine makes no change to the guest itself.

A vmapple guest kernel asks the hypervisor to manage its pointer
authentication keys through paravirtualized hypercalls: ``hvc #0`` with
SMCCC function IDs 0xC1000000 to 0xC10000FF. Hypervisor.framework answers
these calls itself, without an exit to QEMU, and for a VM created through
its public API it answers each of them as not supported. The macOS 12 and
13 kernels carry on with the keys the firmware set up, which all processes
then share. From macOS 14 on, the kernel checks the result of every one of
these calls and loops forever when one fails, with ``hvc #0; cbnz x0, .``.
Hypervisor.framework implements the calls only for VMs created with a
private ISA setting, which needs an entitlement that only Apple-signed
binaries can hold. QEMU does not use it. So the firmware replaces each of
those loops with a ``nop``.

All CPUs must hold the same keys. Ambrosia 0.1.4 and later has each CPU set
the boot CPU's at the kernel's reset vector. A firmware that sets them on
the boot CPU only needs ``-global arm-cpu.cpu-on-copies-pauth-keys=on``,
which starts each CPU with the keys of the CPU that powers it on. Under KVM
the machine always sets it, and has KVM pass the guest's ``CPU_ON`` calls to
QEMU for it.

Under TCG each signing and each check of a pointer is a call and a hash, and
macOS makes both at almost every function call. ``-cpu max,pauth-null=on``
makes them a move instead, and leaves the guest without that protection (see
:doc:`cpu-features`).

Clock
-----

Beside its PL031 at 0x20050000, the machine has Virtualization.framework's
second clock at 0x30240000, which macOS's device tree lists as ``avp-rtc``.
macOS keeps the offset from it to calendar time in NVRAM, on the aux drive,
and its timed daemon reads that offset to tell whether the clock was reset.
macOS's PL031 driver keeps no offset: with the PL031 alone, timed takes the
clock for reset on every boot, and sets it back to the last write to the
guest's disk until it reaches a time server. Both clocks count QEMU's RTC
clock from the Unix epoch, so ``-rtc base=`` and ``-rtc clock=`` apply to
both. The firmware's device tree gives the guest one of the two. macOS 14
and later drive ``avp-rtc``; the device trees of earlier releases list only
the PL031.

Display
-------

The machine gives the guest no display. Virtualization.framework's
paravirtualized display, which macOS drives with a driver of its own, is not
in this tree. A guest has a display only from a PCI display device given with
``-device`` that the guest has a driver for. Without one, reach the guest
through the serial console, or through ``ssh`` on host port 2222, which the
example forwards to the guest's port 22.

Input
-----

The machine gives the guest a USB keyboard and a USB pointing device,
``usb-vmapple-tablet``.

``usb-vmapple-tablet`` is the pointing device Virtualization.framework gives
its macOS guests: an absolute pointer with three buttons, a wheel and a
horizontal wheel, whose reports also carry smooth scrolling, that is, the
distance scrolled with the phases of the gesture it belongs to and of the
momentum scrolling after it. macOS drives it with a driver of its own
(AppleVirtualPlatformHIDEventDriver in macOS 13.6), and scrolls as it does
with a trackpad: smooth scroll events, such as a window's under ``-display
none`` or the ``scroll`` events of ``input-send-event``, scroll the guest
point by point, both ways, with the momentum the host gave the gesture. A
wheel's notch scrolls a fixed 20 pixels there. Other guests see a HID mouse
with an absolute pointer and two wheels.

The guest has each move of the pointer with its next read, 1000 times a second
from a fast mouse, and macOS works through each in several processes. Where the
guest's CPUs are emulated, that costs it frames.
``-global usb-vmapple-tablet.move-hold-us=4000`` holds a move that has nothing
behind it until 4 ms after the guest's last read, and the moves that come
meanwhile join it. Presses, releases and scrolling are never held. By default,
0, nothing is.

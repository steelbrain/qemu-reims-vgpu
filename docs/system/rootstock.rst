Rootstock
=========

Rootstock runs arm64 guests on x86-64 hosts. KVM runs a virtual machine
whose one program is Rootstock's *monitor*. The monitor translates the guest's
code to x86-64, and is the guest's MMU, interrupt controller, timers and PSCI.
QEMU keeps the machine and its devices. The machines are ``virt`` and
``vmapple``.

Building
--------

The accelerator is off unless ``configure`` is told otherwise::

  configure --target-list=aarch64-softmmu --enable-rootstock

That build takes no more libraries than one without it, and no Rust. Of
Rootstock's repository it has one file, ``accel/rootstock/monitor_abi.h``, a C
header that is copied here and is ``GPL-2.0-or-later OR LGPL-3.0-or-later``. No
code of the monitor is linked into QEMU.

The monitor is a file of its own, ``rootstock.bin``, which QEMU reads as it
starts. It is built from Rootstock's repository, with Rust. QEMU looks for it
beside its firmware, or takes the one that ``monitor=`` names.

The host
--------

It needs KVM, a CPU with virtualization, AVX2, AES, FMA, BMI2 and SMAP, and Linux
has to keep time by the CPU's time-stamp counter. This says in one sentence
whether that is so::

  qemu-system-aarch64 -machine none -accel rootstock,check=on

It ends with 0 if the host can run it, with 1 if it cannot, and with 2 if that
cannot be told. A CPU that nobody has tried gets a test of one second or two, or
of up to 8 where its cores are of three kinds. Once it has passed, a file in
``cpus`` beside the translation files says so, and this test is not repeated.
With a version of macOS in place of ``on``, as in ``check=27.3``, it ends with 2
too if nobody has tried that one. macOS 14, 15, 26 and 27 have been tried, 14
and 15 on AMD's Zen 4 and not on Intel yet.
``check=abi`` only compares the monitor's file with this QEMU, and needs no KVM.

On Windows
----------

The Windows Hypervisor Platform is in KVM's place there. It is a feature of
Windows that has to be on. QEMU is built in MSYS2, with the same option of
``configure``, and the monitor is the same file.

What differs: ``store=`` names the translation file, and without it there is
none, so that each start translates anew. The file needs a disk with NTFS. That
a CPU has passed its test stands in ``rootstock\cpus`` in the user's local
application data. Windows counts what memory a program could use, and not what
it does. So the monitor's is asked for as it is used, in pieces of 2 MiB, up to
a quarter of what Windows has left at the start. Where there is none left later,
the machine stands still until other programs give some back. It takes Windows
10, version 20H2, by Microsoft's documentation. On AMD's CPUs the platform gives
a virtual machine no TSC deadline timer. The monitor then uses the APIC's other
timer, which takes Rootstock 0.1.0-beta.6 or later. A machine can't be saved.
While it is paused its clock stands if the guest sets its time of day itself as
it goes on, as macOS does with ``reims-graphics-pci``, and otherwise it goes on.
All this has run on one PC, with Windows 11 and an Intel Core of the 8th
generation. On AMD's CPUs one PC has been tried, with a Zen 4 and Windows 11:
macOS 27 came to its desktop there, and pausing it wasn't tried.

A guest
-------

::

  qemu-system-aarch64 -M virt -accel rootstock -smp 4 -m 1G -nographic \
    -kernel Image -append console=ttyAMA0

A Linux kernel for 48 bits of address, as most distributions have, starts like
any other: once it asks for them, the machine goes on in a monitor that is laid
out for that. A monitor that is too old for it refuses such a kernel. The CPU is
the monitor's own: of ``-cpu`` only the name counts, the number that a guest reads
in ``MIDR_EL1``, and what the CPU can do stays the same.

The monitor's memory is not the guest's. It takes up to half of what the host has
beside the guest's RAM, at least 1 GiB and at most 4 GiB, as it needs it.

Translated code is kept in a file from one start to the next. ``store=`` names
it, and :doc:`the option -accel <invocation>` tells where it is without. It may
be deleted while the machine is off: it is made anew.

A machine can be saved and loaded. A state goes on with the QEMU and the
monitor's file that saved it, while the files of its disks are as they were. Of
others it may be refused as it is loaded, with the reason and before anything has
changed. Once the machine goes on its disks are marked as changed, so a state is
good for one time. TCG cannot load a state of Rootstock's, nor Rootstock one of
TCG's.

Versions
--------

QEMU and the monitor share memory whose layout has a version,
``MONITOR_VERSION``. QEMU ends as it starts if the two are not the same::

  the monitor 'rootstock.bin' speaks version 7 of the interface, and this QEMU version 8: take both from the same time

or if there is no monitor::

  the monitor 'rootstock.bin' was not found

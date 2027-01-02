#!/bin/sh
# Builds the stand-in monitor and runs it on the machine $MACHINE: vmapple, as
# it is without a choice, or virt.
#   tests/rootstock/run.sh QEMU [QEMU'S OPTIONS]
# SPDX-License-Identifier: GPL-2.0-or-later
set -eu
here=$(cd "$(dirname "$0")" && pwd)
qemu=$1
shift
dir=$(mktemp -d)
trap 'rm -r "$dir"' EXIT
# What this host doesn't let us try. The end says so.
left=
# --emit-relocs shows an absolute address, which would be wrong where it runs.
build() {
${CC:-cc} -DFINDS_KVM=$1 -DLOOKS=${2:-1} -DNUMBERS=${3:-1} \
    -DNAMES=${4:-1} -std=gnu11 -O2 -Wall -Wextra \
    -Wno-unused-parameter -ffreestanding \
    -fpie -fcf-protection=none -fno-stack-protector \
    -fno-asynchronous-unwind-tables -fno-jump-tables -mno-red-zone \
    -mgeneral-regs-only -nostdlib -static \
    -Wl,--build-id=none,--emit-relocs,-z,noexecstack \
    -Wl,--no-warn-rwx-segments \
    -Wl,-T,"$here/monitor.ld" -I"$here/../../accel/rootstock" \
    "$here/start.S" "$here/monitor.c" -o "$dir/monitor.elf"
if readelf -r "$dir/monitor.elf" | grep -v image_memory |
    grep "R_X86_64_\(64\|32\)"; then
    exit 1
fi
objcopy -O binary "$dir/monitor.elf" "$dir/monitor.bin"
}
build 0
# The firmware is ARM code, which the stand-in does not run.
head -c 65536 /dev/zero > "$dir/firmware.bin"
machine=${MACHINE:-vmapple}
if [ "$machine" = vmapple ]; then
    # It does not start without these two, and the stand-in reads neither.
    truncate -s 1M "$dir/aux" "$dir/root"
    set -- -drive if=pflash,index=0,format=raw,file="$dir/aux" \
        -drive if=pflash,index=1,format=raw,file="$dir/root" "$@"
fi
# A monitor that crashed leaves the machine stopped: hence the limit.
limit=
run() {
    timeout 60 "$qemu" -M "$machine" \
        -accel rootstock,monitor="$dir/monitor.bin",store="$dir/store$limit" \
        -m 4G -smp 4 -bios "$dir/firmware.bin" -display none \
        -serial "file:$dir/serial" "$@" 2>&1 | tee "$dir/log"
}
# Nothing that QEMU does may make the guest wait for the time of day.
if [ "$machine" = vmapple ]; then
    ${CC:-cc} -O2 -Wall -Wextra -shared -fPIC "$here/unlocked.c" \
        -o "$dir/unlocked.so" -ldl
    export LD_PRELOAD="$dir/unlocked.so"
    run -monitor none "$@"
    unset LD_PRELOAD
    grep -q "all tests passed" "$dir/log"
    grep "the time of day 20000 times without a lock" "$dir/log"
    rm -f "$dir/store"
fi
# A monitor that doesn't look for KVM's leaves in two places finds them in the
# one, and others have Hyper-V's call from Linux 5.17 on.
run -monitor none "$@"
grep -q "all tests passed" "$dir/log"
if grep "vCPUs hang\|not in its memory" "$dir/log"; then
    exit 1
fi
if grep "the TLB of one that waits\|a flush by call" "$dir/log"; then
    exit 1
fi
build 1
rm -f "$dir/store"
run -monitor none "$@"
grep -q "all tests passed" "$dir/log"
if [ "$(printf '5.17\n%s\n' "$(uname -r)" | sort -V | head -1)" = 5.17 ]; then
    grep -q "a flush by call" "$dir/log"
else
    left="$left; a flush by call"
fi
# The monitor is told at each start and reset whether mwait leaves the machine.
told() {
    grep -q "start 2, " "$dir/log"
    test $(grep -c "mwait leaves the machine: $1" "$dir/log") = \
        $(grep -c "mwait leaves the machine: " "$dir/log")
}
if grep -q "MWAIT waits in the CPU" "$dir/log"; then
    told 0
    ${CC:-cc} -O2 -Wall -Wextra -shared -fPIC "$here/leaves.c" \
        -o "$dir/leaves.so" -ldl
    cp "$dir/log" "$dir/log.waits"
    rm -f "$dir/store"
    export LD_PRELOAD="$dir/leaves.so"
    run -monitor none "$@"
    unset LD_PRELOAD
    grep -q "all tests passed" "$dir/log"
    grep -q "MWAIT leaves the virtual machine" "$dir/log"
    told 1
    mv "$dir/log.waits" "$dir/log"
else
    told 1
fi
# Whether the host's CPU may send interrupts without KVM is said each time.
grep -q "send.* interrupts by itself" "$dir/log"
# The monitor gets half of what the host has beside the guest's 4 GiB, and a
# control group with a limit counts as the host.
have=$(awk '/^MemTotal:/ { print int($2 / 1024) }' /proc/meminfo)
group=/sys/fs/cgroup$(sed -n 's/^0:://p' /proc/self/cgroup)
while [ "${group%/}" != /sys/fs/cgroup ]; do
    max=$(cat "$group/memory.max" 2>/dev/null || echo max)
    if [ "$max" != max ] && [ $((max >> 20)) -lt "$have" ]; then
        have=$((max >> 20))
    fi
    group=${group%/*}
done
want=$(((have - 4096) / 4 * 2))
[ $want -ge 1024 ] || want=1024
[ $want -le 4064 ] || want=4064
grep -q "the monitor may use $want MiB" "$dir/log"
# It has the first part of its heap before the guest has any memory: 512 MiB, or
# what the host finds in 300 ms.
if grep -q "It has 0 MiB from the start" "$dir/log" &&
    [ "$(awk '/zone/ && !/DMA / { for (i = 14; i <= NF; i++) n += $i }
              END { print n + 0 }' /proc/buddyinfo)" -lt 64 ]; then
    left="$left; large pages at the start: the host has hardly any free piece of 2 MiB"
else
    grep -q "It has [1-9][0-9]* MiB from the start" "$dir/log"
fi
# None of the thousands that were asked for is forgotten.
grep "MiB of the translation file ahead.* 0 asks were too many" "$dir/log"
# The end of each run of data in the file is looked for once, however many
# pieces are asked for: here all of it at once, then thousands of 4 KiB in
# up to two passes.
${CC:-cc} -O2 -Wall -Wextra -shared -fPIC "$here/looks.c" -o "$dir/looks.so" -ldl
cp "$dir/log" "$dir/log.looks"
rm -f "$dir/store"
export LD_PRELOAD="$dir/looks.so"
run -monitor none "$@"
unset LD_PRELOAD
grep -q "all tests passed" "$dir/log"
runs=$(python3 -c 'import os, sys
file = os.open(sys.argv[1], os.O_RDONLY)
at = runs = 0
while True:
    try:
        at = os.lseek(file, os.lseek(file, at, os.SEEK_DATA), os.SEEK_HOLE)
    except OSError:
        break
    runs += 1
print(runs)' "$dir/store")
looks=$(sed -n 's/^looks: \([0-9]*\) for the end of data$/\1/p' "$dir/log")
echo "$looks looks for the end of $runs runs of data"
test "$looks" -ge 1
test "$looks" -le $((runs * 3))
mv "$dir/log.looks" "$dir/log"
# As QEMU counts them. nproc also takes a limit of the control group for fewer.
cpus=$(python3 -c 'import os; print(len(os.sched_getaffinity(0)))')
own=0
[ "$cpus" -le 4 ] || own=1
grep -q "start 2, $own vCPUs of the monitor's own" "$dir/log"
if [ "$machine" = vmapple ]; then
    grep -q "AES engine at 0x0*30220000, SPI 18, 3 keys" "$dir/log"
else
    grep -q "AES engine at 0x0*, SPI 0, 0 keys" "$dir/log"
fi
# It is long and takes little of the disk.
test "$(stat -c %a "$dir/store")" = 600
test "$(stat -c %s "$dir/store")" -ge 67108864
test "$(stat -c %b "$dir/store")" -le 8192
test "$(tr -d '\0' < "$dir/serial" | wc -c)" -ge 8000

# The file's pages are gone while a vCPU reads them, as from a failed disk.
: > "$dir/log"
(
    n=0
    until grep -q "empty the translation file now" "$dir/log"; do
        n=$((n + 1))
        test $n -lt 200
        sleep 0.1
    done
    : > "$dir/store"
) &
run -monitor none "$@"
wait $!
grep -q "all tests passed" "$dir/log"
grep -q "translation file .* could not be read" "$dir/log"

# Saving, migrating and loading a VM, also with a monitor that can't say
# beforehand whether it would go on with one
build 1 0
mv "$dir/monitor.bin" "$dir/older.bin"
build 1
${CC:-cc} -O2 -Wall -Wextra -shared -fPIC "$here/marks.c" -o "$dir/marks.so" -ldl
python3 "$here/save.py" "$dir/saved" "$dir/older.bin" "$dir/marks.so" \
    "$qemu" -M "$machine" \
    -accel rootstock,monitor="$dir/monitor.bin",x-x0= \
    -m 1G -smp 4 -bios "$dir/firmware.bin" -display none -serial none "$@"

limit=,store-size=16M
# A file gets its length, and is never cut.
for size in 0 15M 20M; do
    rm "$dir/store"
    truncate -s $size "$dir/store"
    echo '{"execute": "qmp_capabilities"} {"execute": "quit"}' |
        run -S -monitor none -qmp stdio "$@"
    want=16777216
    [ $size != 20M ] || want=20971520
    test "$(stat -c %s "$dir/store")" = $want
done

# Nobody reads the log for a while: the vCPUs go on, and lines are lost.
mkfifo "$dir/slow"
{ sleep 3; cat; } < "$dir/slow" > "$dir/log" &
timeout 60 "$qemu" -M "$machine" \
    -accel rootstock,monitor="$dir/monitor.bin",x-x0=3 \
    -m 4G -smp 4 -bios "$dir/firmware.bin" -display none -serial none \
    -monitor none "$@" 2> "$dir/slow"
wait $!
grep "lines of the log are lost" "$dir/log"
grep -q "all tests passed" "$dir/log"

# The monitor's own vCPU runs also if the host has a CPU for it only later.
if [ "$own" = 1 ]; then
    rm -f "$dir/store"
    python3 "$here/later.py" "$qemu" -M "$machine" \
        -accel rootstock,monitor="$dir/monitor.bin",store="$dir/store" \
        -m 4G -smp 4 -bios "$dir/firmware.bin" -display none -serial none "$@"
else
    left="$left; a vCPU of the monitor's own from a reset on"
fi

# A debugger sees the ARM registers and memory.
rm "$dir/store"
python3 "$here/debug.py" "$qemu" -M "$machine" \
    -accel rootstock,monitor="$dir/monitor.bin",x-x0=1,x-counter-stands=on \
    -m 4G -smp 4 -bios "$dir/firmware.bin" -display none -serial none \
    -gdb "unix:$dir/gdb,server=on,wait=off" "$@"

# No vCPU is to wait for a large page that nobody took.
${CC:-cc} -O2 -Wall -Wextra -shared -fPIC "$here/pages.c" -o "$dir/pages.so" -ldl
python3 "$here/pages.py" "$dir/pages.so" "$dir" "$qemu" -M "$machine" \
    -accel rootstock,monitor="$dir/monitor.bin" \
    -m 4G -smp 4 -bios "$dir/firmware.bin" -display none -serial none "$@"

# A vCPU that takes no interrupts and works is one that hangs.
${CC:-cc} -O2 -Wall -Wextra -shared -fPIC "$here/stuck.c" \
    -o "$dir/stuck.so" -ldl
python3 "$here/alive.py" "$dir/stuck.so" "$dir/monitor.bin" "$qemu" \
    -M "$machine" -accel rootstock,monitor="$dir/monitor.bin",x-x0= \
    -m 4G -smp 4 -bios "$dir/firmware.bin" -display none -serial none "$@"

# The guest's counter stands still while the host sleeps.
${CC:-cc} -O2 -Wall -Wextra -shared -fPIC "$here/slept.c" -o "$dir/slept.so" -ldl
python3 "$here/sleep.py" "$dir/slept.so" "$qemu" -M "$machine" \
    -accel rootstock,monitor="$dir/monitor.bin",x-x0=1,x-counter-stands=on \
    -m 4G -smp 4 -bios "$dir/firmware.bin" -display none -serial none "$@"

# The same while the host loses the file's pages all the time: what is not
# in memory is a thread's to read. A tmpfs keeps them.
rm -f "$dir/store"
limit=
python3 - "$dir/store" <<'EOF' &
import os
import sys
import time

begin = time.monotonic()
while not os.path.exists(sys.argv[1]) and time.monotonic() < begin + 20:
    time.sleep(0.01)
fd = os.open(sys.argv[1], os.O_RDONLY)
while os.path.exists(sys.argv[1]) and time.monotonic() < begin + 60:
    os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)
    time.sleep(0.0005)
EOF
: > "$dir/log"
${CC:-cc} -O2 -Wall -Wextra -shared -fPIC "$here/around.c" \
    -o "$dir/around.so" -ldl
export LD_PRELOAD="$dir/around.so"
run -monitor none "$@"
unset LD_PRELOAD
mv "$dir/store" "$dir/read"
wait $!
grep -q "all tests passed" "$dir/log"
grep "asks for a read of the translation file" "$dir/log"
grep "reads of the translation file\|came too early\|longest call" "$dir/log"
# What was read before and is missing again gets less than a whole block.
if ! grep -q "5000 of 5000 reads were done by the first" "$dir/log"; then
    grep "read around: [1-9][0-9]* whole blocks and [1-9]" "$dir/log"
fi
# Where a file system can't read without waiting, but all is in memory, a vCPU
# still reads it at once. And none waits for what isn't: here that is half a
# second, first on such a file system, then on one whose way to read without
# waiting does wait where a page isn't there. What was written can only be lost
# once the disk has it.
${CC:-cc} -O2 -Wall -Wextra -shared -fPIC "$here/late.c" -o "$dir/late.so" -ldl
for LATE in there blind any ahead; do
    export LATE
    rm -f "$dir/store"
    python3 - "$dir/store" <<'EOF' &
import os
import sys
import time

begin = time.monotonic()
while not os.path.exists(sys.argv[1]) and time.monotonic() < begin + 20:
    time.sleep(0.01)
fd = os.open(sys.argv[1], os.O_RDONLY)
while os.path.exists(sys.argv[1]) and time.monotonic() < begin + 60:
    os.fdatasync(fd)
    time.sleep(0.01)
EOF
    export LD_PRELOAD="$dir/late.so"
    run -monitor none "$@"
    unset LD_PRELOAD
    rm -f "$dir/store"
    wait $!
    grep -q "all tests passed" "$dir/log"
    longest=$(sed -n 's/.*the longest call for reads took \([0-9]*\) ns.*/\1/p' \
        "$dir/log" | sort -n | tail -n 1)
    echo "$longest ns at most for a call, with reads that wait: $LATE"
    test "$longest" -lt 250000000
    first=$(sed -n \
        's/.* \([0-9]*\) of 5000 reads were done by the first.*/\1/p' "$dir/log")
    echo "$first of 5000 reads were done by the first call"
    if [ "$LATE" = there ]; then
        test "$first" -ge 4750
    fi
done
# Not each host has such a file system.
if grep -q "file are tried without waiting" "$dir/log"; then
    grep "of 5000 reads were done by the first" "$dir/log"
    if grep "5000 of 5000 reads were done by the first" "$dir/log"; then
        exit 1
    fi
fi
# A call for a place that has no read stops the machine.
limit=,x-x0=7
{
    echo '{"execute": "qmp_capabilities"}'
    # A busy host may take seconds to come to it.
    for _ in $(seq 60); do
        sleep 0.5
        if grep -q "for the translation file cannot be" "$dir/log"; then
            break
        fi
    done
    sleep 0.5
    echo '{"execute": "query-status"} {"execute": "quit"}'
} | run -monitor none -qmp stdio "$@"
grep -q "for the translation file cannot be" "$dir/log"
grep -q '"status": "internal-error"' "$dir/log"
# A guest that the monitor can't run: QEMU ends, and its last word is a sentence.
limit=,x-x0=8
if timeout 60 "$qemu" -M "$machine" -m 4G -smp 4 -display none -serial none \
    -accel rootstock,monitor="$dir/monitor.bin$limit" -monitor none \
    -bios "$dir/firmware.bin" "$@" > "$dir/log" 2>&1; then
    exit 1
fi
grep "this kernel wants what there is not" "$dir/log"
tail -n 1 "$dir/log" | grep "rootstock: this machine can't run that system"
limit=
rm "$dir/store"

# The monitor hears how the CPUs are numbered. That matters for more than 16, and
# one that doesn't know it gets no machine that numbers them in a row.
row=0
[ "$machine" = virt ] || row=1
for of in "16 1 in way 0" "17 1 in way $row" "16 0 in way 0" "17 0 "; do
    cpus=${of%% *} said=${of#* } knows=${said%% *} said=${said#* }
    build 1 1 "$knows"
    if [ -z "$said" ]; then
        said="in way 0"
        [ "$row" = 0 ] || said="too old for more than 16 vCPUs"
    fi
    if timeout 60 "$qemu" -M "$machine" -m 4G -smp "$cpus" -display none \
        -accel rootstock,monitor="$dir/monitor.bin",x-x0=8 -monitor none \
        -serial none -bios "$dir/firmware.bin" "$@" > "$dir/log" 2>&1; then
        exit 1
    fi
    grep "$said" "$dir/log"
done

# And it hears what MIDR_EL1 is to read: 0 where nobody has said it, for its own.
# One that doesn't know it runs all the same.
name=0x0
[ "$machine" = virt ] || name=0x610f0000
for of in "1 $name max" "1 0x410fd490 max,midr=0x410fd490" "0 0x41 max,midr=65"
do
    knows=${of%% *} cpu=${of##* } said=${of#* }
    build 1 1 1 "$knows"
    if timeout 60 "$qemu" -M "$machine" -m 4G -smp 4 -display none -cpu "$cpu" \
        -accel rootstock,monitor="$dir/monitor.bin",x-x0=8 -monitor none \
        -serial none -bios "$dir/firmware.bin" "$@" > "$dir/log" 2>&1; then
        exit 1
    fi
    grep "name is to be ${said% *}\$" "$dir/log"
    test $(grep -c "gives the guest a CPU number" "$dir/log") = $((1 - knows))
done
build 1

# A host that has given up the CPU's counter is refused, by its name for time.
# Not everyone may stand in for that file.
clock=/sys/devices/system/clocksource/clocksource0/current_clocksource
if unshare -rm mount --bind "$dir/log" "$clock" 2>/dev/null; then
    for source in hpet kvm-clock; do
        echo "$source" > "$dir/clock"
        unshare -rm sh -c "mount --bind '$dir/clock' $clock; exec \"\$@\"" - \
            "$qemu" -M "$machine" -accel rootstock,monitor="$dir/monitor.bin" \
            -display none -bios "$dir/firmware.bin" -S -monitor stdio "$@" \
            > "$dir/$source" 2>&1 <<'EOF' || test "$source" = hpet
quit
EOF
    done
    grep -q "keeps time by \`hpet\`" "$dir/hpet"
    if grep "keeps time by" "$dir/kvm-clock"; then
        exit 1
    fi
else
    left="$left; the refusal of a bad clock"
fi

# Reads of the translation file store no time of access, and somebody else's
# file, of which the host refuses that, is read as ever.
flags_of_store() {
    "$qemu" -M "$machine" -display none -serial none -monitor none -S \
        -accel rootstock,monitor="$dir/monitor.bin",store="$dir/time" \
        -bios "$dir/firmware.bin" "$@" > "$dir/log" 2>&1 &
    flags=
    for i in $(seq 100); do
        for fd in /proc/$!/fd/*; do
            if [ "$(readlink "$fd")" = "$dir/time" ]; then
                flags=$(sed -n 's/^flags:[^0-9]*//p' "/proc/$!/fdinfo/${fd##*/}")
            fi
        done
        # The flag comes a moment after the file is open.
        if [ $((${flags:-0} & 01000000)) != 0 ] ||
            grep -q "store the time of access" "$dir/log"; then
            break
        fi
        sleep 0.1
    done
    kill $!
    wait $! || true
}
flags_of_store "$@"
test $((flags & 01000000)) != 0
rm "$dir/time"
: > "$dir/time"
chmod 666 "$dir/time"
if unshare --map-auto --map-root-user chown 1:1 "$dir/time" 2>/dev/null; then
    flags_of_store "$@"
    grep "store the time of access" "$dir/log"
    test $((flags & 01000000)) = 0
    test "$(stat -c %s "$dir/time")" -gt 0
else
    left="$left; the translation file of somebody else"
fi
rm "$dir/time"

# Who asks a QEMU without a machine whether it runs with this accelerator, as
# reims-ctl does, is told so.
echo '{"execute": "qmp_capabilities"} {"execute": "query-accelerators"}
    {"execute": "quit"}' | timeout 60 "$qemu" -machine none -nodefaults \
    -display none -qmp stdio -accel rootstock,monitor="$dir/monitor.bin" \
    > "$dir/answers"
grep -q '"enabled": "rootstock"' "$dir/answers"

# Whether this host can run it, by a sentence and a code, for a program to ask.
checked() {
    code=0
    said=$(timeout 60 "$qemu" -machine none -nodefaults -display none \
        -accel "rootstock,check=${2:-on},monitor=$1" 2> /dev/null) || code=$?
    echo "check ${2:-on}: $code: $said"
    test "$(echo "$said" | wc -l)" = 1
}
checked "$dir/monitor.bin"
case $code in 0|2) ;; *) exit 1 ;; esac
was=$code
for macos in 14.6.1 15.6.1 26.6 27.3; do
    checked "$dir/monitor.bin" "$macos"
    test $code = $was
done
checked "$dir/monitor.bin" 13.7
test $code = 2
checked "$dir/monitor.bin" abi
test $code = 0
checked "$dir/nothing.bin"
test $code = 1
echo "$said" | grep -q "can't run here: the monitor '.*nothing.bin' was not found"
checked "$dir/firmware.bin"
test $code = 1
echo "$said" | grep -q "is not a Rootstock monitor"
cp "$dir/monitor.bin" "$dir/older.bin"
printf '\007' | dd of="$dir/older.bin" bs=1 seek=16 conv=notrunc 2> /dev/null
checked "$dir/older.bin"
test $code = 1
echo "$said" | grep -q "speaks version 7 of the interface, and this QEMU version 8"
checked "$dir/older.bin" abi
test $code = 1

# Without `store` the file has the machine's uuid for a name. Only a machine
# without one has no file, and a place that can't be had stops nothing.
placed() {
    timeout 60 "$qemu" -accel rootstock,monitor="$dir/monitor.bin" \
        -m 4G -smp 4 -bios "$dir/firmware.bin" -display none -serial none \
        -monitor none "$@" 2>&1 | tee "$dir/log"
}
id=11111111-2222-3333-4444-555555555555
mkdir "$dir/stores"
truncate -s 8M "$dir/stores/gone"
touch -d "70 days ago" "$dir/stores/gone"
export ROOTSTOCK_STORE="$dir/stores"
placed -M "$machine" -uuid $id "$@"
grep -q "all tests passed" "$dir/log"
test "$(stat -c %a "$dir/stores/$id")" = 600
grep "stores/gone' takes 0 MiB and has not been used for 70 days" "$dir/log"
touch -d "70 days ago" "$dir/stores/$id"
placed -M "$machine" -uuid $id "$@"
if grep "stores/$id' takes" "$dir/log"; then
    exit 1
fi
if [ "$machine" = vmapple ]; then
    placed -M vmapple,uuid=0x7 "$@"
    test -s "$dir/stores/0x0000000000000007"
fi
ls "$dir/stores" > "$dir/before"
placed -M "$machine" "$@"
ls "$dir/stores" | cmp - "$dir/before"
unset ROOTSTOCK_STORE
XDG_CACHE_HOME="$dir/cache" placed -M "$machine" -uuid $id "$@"
test -s "$dir/cache/rootstock/$id"
ROOTSTOCK_STORE="$dir/firmware.bin/no" placed -M "$machine" -uuid $id "$@"
grep "no translation file" "$dir/log"
grep "the firmware\|halted\|passed" "$dir/log" || true

# A disk that does not answer holds the end up for 3 seconds at most.
python3 "$here/slow.py" "$qemu" -M "$machine" \
    -accel rootstock,monitor="$dir/monitor.bin",store="$dir/store",x-x0=6 \
    -m 4G -smp 4 -bios "$dir/firmware.bin" -display none -serial none "$@"

# The list of the host's name servers on a busy disk holds up nothing but names.
if [ "$machine" = virt ] && "$qemu" -M none -netdev help | grep -qx user; then
    ${CC:-cc} -O2 -Wall -Wextra -shared -fPIC "$here/names.c" \
        -o "$dir/names.so" -ldl
    python3 "$here/names.py" "$qemu" "$dir/names.so" "$dir/monitor.bin"
fi

# Doorbells, and memory that comes and goes. The stand-in knows virt's PCI bus.
if [ "$machine" = virt ]; then
    : > "$dir/log"
    timeout 60 "$qemu" -M virt,highmem-ecam=off -m 1G -smp 4 -display none \
        -accel rootstock,monitor="$dir/monitor.bin",x-x0=2 \
        -bios "$dir/firmware.bin" -nodefaults -monitor none -serial none \
        -device pci-testdev,addr=2 \
        -object memory-backend-memfd,id=memory,size=16M,share=on \
        -device ivshmem-plain,memdev=memory,addr=3 "$@" 2>&1 | tee "$dir/log"
    grep -q "all tests passed" "$dir/log"
fi
echo "all that was tried in tests/rootstock passed"
[ -z "$left" ] || echo "not tried: ${left#; }"
echo "not tried: tests/unit/test-rootstock-*, which a build with --enable-tests has"

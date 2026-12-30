/*
 * A stand-in for Rootstock's monitor, to try QEMU's side by itself
 *
 * It holds the accelerator to monitor_abi.h: every vCPU starts, a device
 * answers, its interrupt arrives on the vCPU asked for, timers and halts work,
 * a reset starts it again and keeps the heap, and it can switch the machine
 * off. On the way it times what a monitor does all the time. No ARM code runs.
 * With LOOK in the first vCPU's x0 it waits for a debugger instead: debug.py.
 * With PCI it tries doorbells and memory that comes and goes: run.sh.
 * With TALK it logs more than the host keeps: run.sh.
 * With FILL it writes to the translation file until it is ended: slow.py.
 * With MISTAKE it calls for a read that there is none of, and with FOREIGN it
 * says that it can't run the guest: run.sh.
 * With HANG two vCPUs take no interrupts any more, and with MISPLACED their
 * numbers are where nothing may be. With SLOW one takes none for 3 s, in a
 * machine that can be saved: alive.py.
 * With SAVE it is a machine to be saved, or goes on as one: save.py. With
 * REFUSE it does not go on.
 * FINDS_KVM is 1 where it looks for KVM's leaves of CPUID in both places, and
 * LOOKS where it tells before it runs whether it would go on, and NUMBERS where
 * it is to hear how the CPUs are numbered, NAMES what their MIDR_EL1 reads.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "monitor_abi.h"

typedef uint64_t u64;
typedef uint32_t u32;
typedef uint8_t u8;

/* The compiler counts on these two even where there is no library. */
void *memset(void *to, int byte, size_t n)
{
    void *p = to;

    asm volatile("rep stosb" : "+D"(p), "+c"(n) : "a"(byte) : "memory");
    return to;
}
void *memcpy(void *to, const void *from, size_t n)
{
    void *p = to;

    asm volatile("rep movsb" : "+D"(p), "+S"(from), "+c"(n) : : "memory");
    return to;
}

#define SPI      MONITOR_VECTOR
#define TIMER    0xe1
#define PING     0xe2
#define TEST_AT  (1ULL << 46)   /* where the page faults are taken */
#define PAGES    512
#define LOOK     1
#define PCI      2
#define TALK     3
#define SAVE     4
#define REFUSE   5
#define FILL     6
#define MISTAKE  7
#define FOREIGN  8
#define HANG     9
#define MISPLACED 10
#define SLOW     11
#define WIDEN    13
#define STATE_LEN 5000

struct frame { u64 rip, cs, flags, rsp, ss; };

unsigned char stacks[MONITOR_MAX_CPUS][16384] __attribute__((aligned(16)));
static struct { u64 low, high; } idt[256];
static u64 gdt[3] = { 0, 0x00af9b000000ffffULL, 0x00cf93000000ffffULL };
static MonitorBoot *boot;
static MonitorShared *shared;
static u64 heap_next;
static volatile u32 ready, log_lock;
static volatile u64 fired, pings, spi_at, spi_words, spi_level, spi_cpu, falls;
static volatile u32 halt[MONITOR_MAX_CPUS];
static volatile u64 *volatile watched, watches;
static volatile u64 *volatile looked_at, looks, looked;
static MonitorRegisters *registers;
static volatile u64 arm_tables;   /* interrupts and the other vCPUs read it */
static uint8_t *state;             /* STATE_LEN bytes */
static volatile u64 parks;         /* that are over */
static volatile u32 keeps;         /* the interrupts stay untaken */
static u64 *test_table, test_pages, faults;
static volatile u64 *alive;        /* MONITOR_ALIVE_STEP apart */
static volatile u32 hangs, slow;

static inline u64 now(void)
{
    u32 a, d;
    asm volatile("lfence; rdtsc; lfence" : "=a"(a), "=d"(d));
    return a | (u64)d << 32;
}
static inline u64 rdmsr(u32 n)
{
    u32 a, d;
    asm volatile("rdmsr" : "=a"(a), "=d"(d) : "c"(n));
    return a | (u64)d << 32;
}
static inline void wrmsr(u32 n, u64 v)
{
    asm volatile("wrmsr" :: "c"(n), "a"((u32)v), "d"((u32)(v >> 32)));
}
static inline void call(u32 n)
{
    asm volatile("outl %0, %w1" :: "a"(n), "d"(MONITOR_PORT) : "memory");
}
static inline u64 cr3(void)
{
    u64 v;
    asm volatile("mov %%cr3, %0" : "=r"(v));
    return v;
}
static inline void set_cr3(u64 v)
{
    asm volatile("mov %0, %%cr3" :: "r"(v) : "memory");
}
static u32 self(void)
{
    return rdmsr(0x802);
}

/* ---- the log ---- */

static void put(char c)
{
    u64 at = shared->log_end;

    ((uint8_t *)shared->log)[at % MONITOR_LOG_LEN] = c;
    __atomic_store_n(&shared->log_end, at + 1, __ATOMIC_RELEASE);
}
static void text(const char *s)
{
    while (*s) {
        put(*s++);
    }
}
static void number(u64 v, u32 base)
{
    char b[24];
    int n = 0;

    do {
        b[n++] = "0123456789abcdef"[v % base];
        v /= base;
    } while (v);
    while (n) {
        put(b[--n]);
    }
}
/* % is the next number, # the next in hexadecimal. One line. */
static void say(const char *s, u64 a, u64 b, u64 c)
{
    u64 v[3] = { a, b, c };
    int n = 0;

    while (__atomic_exchange_n(&log_lock, 1, __ATOMIC_ACQUIRE)) {
        asm volatile("pause");
    }
    for (; *s; s++) {
        if (*s == '%') {
            number(v[n++], 10);
        } else if (*s == '#') {
            text("0x");
            number(v[n++], 16);
        } else {
            put(*s);
        }
    }
    put('\n');
    __atomic_store_n(&log_lock, 0, __ATOMIC_RELEASE);
    call(MONITOR_CALL_LOG);
}
static void __attribute__((noreturn)) crash(const char *s, u64 a, u64 b, u64 c)
{
    say(s, a, b, c);
    call(MONITOR_CALL_CRASH);
    for (;;) {
        asm volatile("cli; hlt");
    }
}
/* QEMU stops the machine a moment after the call. */
static void __attribute__((noreturn)) leave(u32 n)
{
    call(n);
    for (;;) {
        asm volatile("hlt");
    }
}
static u64 ns(u64 ticks)
{
    return ticks * 1000 / (boot->tsc_hz / 1000000);
}

/* More than the host keeps of the log. A vCPU must not wait for its printing. */
static void talk(void)
{
    u64 begin = now(), i;

    for (i = 0; i < 8000; i++) {
        say("line %, which is to fill what the host keeps of the log", i, 0, 0);
    }
    if (now() - begin > boot->tsc_hz) {
        crash("8000 lines took % ms", ns(now() - begin) / 1000000, 0, 0);
    }
}

/* ---- faults and interrupts ---- */

/* Each handler does so once, and nobody else writes this vCPU's number. */
static void count(void)
{
    if (alive) {
        alive[self() * (MONITOR_ALIVE_STEP / 8)]++;
    }
}
static void eoi(void)
{
    count();
    wrmsr(0x80b, 0);
}

#define FAULT(n) \
static __attribute__((interrupt)) void fault##n(struct frame *f) \
{ crash("exception " #n " at #", f->rip, 0, 0); }
#define FAULT_CODE(n) \
static __attribute__((interrupt)) void fault##n(struct frame *f, u64 code) \
{ crash("exception " #n " at #, code #", f->rip, code, 0); }
FAULT(0) FAULT(3) FAULT(6) FAULT_CODE(8) FAULT_CODE(12) FAULT_CODE(13)

static __attribute__((interrupt)) void page_fault(struct frame *f, u64 code)
{
    u64 at;

    asm volatile("mov %%cr2, %0" : "=r"(at));
    if (at - TEST_AT >= PAGES * 4096) {
        crash("page fault at #, code #, for #", f->rip, code, at);
    }
    at = (at - TEST_AT) / 4096;
    test_table[at] = (test_pages + at * 4096) | 3;
    faults++;
}
static u64 stopped;                 /* a park's number, and how many have */

/* Registers that debug.py knows, but for X0: how often this vCPU has parked. */
static void park(void)
{
    u32 cpu = self();
    MonitorRegisters *r = &registers[cpu];
    int i;

    if (cpu >= boot->cpus) {
        r->parked = __atomic_load_n(&shared->park, __ATOMIC_ACQUIRE);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        call(MONITOR_CALL_PARKED);
        return;
    }
    for (i = 1; i < 31; i++) {
        r->x[i] = (u64)cpu << 32 | i;
    }
    r->x[0]++;
    for (i = 0; i < 32; i++) {
        r->v[i][0] = (u64)cpu << 32 | i;
        r->v[i][1] = ~(u64)i;
    }
    r->sp_el0 = 0x1000;
    r->sp_el1 = 0x2000 + cpu;
    r->pc = 0xfffffe0000004000 + cpu * 4;
    r->pstate = 0x600003c5;                 /* Z and C, masked, EL1h */
    r->sctlr = 0x30d00999;                  /* the MMU is on */
    /* 47 bits and 16 KiB pages in both halves, 40 physical bits */
    r->tcr = 17 | 2 << 14 | 17 << 16 | 1 << 30 | 2ULL << 32;
    r->ttbr0 = r->ttbr1 = arm_tables;
    r->on = cpu != 3;
    u32 number = __atomic_load_n(&shared->park, __ATOMIC_ACQUIRE);

    /* As one that is late for the last park: that is none. */
    if (cpu == 1) {
        r->parked = number - 1;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        call(MONITOR_CALL_PARKED);
        if (__atomic_load_n(&shared->park, __ATOMIC_ACQUIRE) != number) {
            crash("parked by the last park's number", 0, 0, 0);
        }
    }
    /*
     * As the real one's, the state is whole once all have parked by one number,
     * and wrong before.
     */
    if (state) {
        u64 was = __atomic_load_n(&stopped, __ATOMIC_ACQUIRE), is;

        __atomic_store_n(&state[1], 0, __ATOMIC_RELEASE);
        do {
            is = was >> 32 == number ? was + 1 : (u64)number << 32 | 1;
        } while (!__atomic_compare_exchange_n(&stopped, &was, is, 0,
                                              __ATOMIC_ACQ_REL,
                                              __ATOMIC_ACQUIRE));
        if ((u32)is == boot->cpus) {
            for (i = 0; i < STATE_LEN; i++) {
                state[i] = i * 7;
            }
        }
    }
    r->parked = number;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    call(MONITOR_CALL_PARKED);
    if (cpu == 0) {
        __atomic_add_fetch(&parks, 1, __ATOMIC_RELEASE);
    }
}
static __attribute__((interrupt)) void on_spi(struct frame *f)
{
    u64 at = now(), any = 0;
    int i;

    if (__atomic_load_n(&shared->park, __ATOMIC_ACQUIRE)) {
        park();
    }
    if (keeps) {
        eoi();
        return;
    }

    for (i = 0; i < 16; i++) {
        u64 w = __atomic_exchange_n(&shared->raised[i], 0, __ATOMIC_ACQ_REL);

        any |= w;
        if (w) {
            spi_words = w;
            spi_level = __atomic_load_n(&shared->level[i], __ATOMIC_ACQUIRE);
            spi_cpu = self();
            __atomic_store_n(&spi_at, at, __ATOMIC_RELEASE);
        }
    }
    if (!any) {
        __atomic_add_fetch(&falls, 1, __ATOMIC_RELEASE);
    }
    eoi();
}
static __attribute__((interrupt)) void on_timer(struct frame *f)
{
    fired = now();
    eoi();
}
static __attribute__((interrupt)) void on_ping(struct frame *f)
{
    __atomic_add_fetch(&pings, 1, __ATOMIC_RELEASE);
    eoi();
}
static __attribute__((interrupt)) void on_other(struct frame *f)
{
    count();
}

/* Where it is now, which the linker and the compiler's constants don't know */
static u64 here(void *p)
{
    asm("" : "+r"(p));
    return (u64)p;
}
static void gate(int n, void *to)
{
    u64 at = here(to);

    idt[n].low = (at & 0xffff) | 8 << 16 | 0x8eULL << 40 |
                 (at >> 16 & 0xffff) << 48;
    idt[n].high = at >> 32;
}
static void set_up_cpu(void)
{
    struct { uint16_t len; u64 at; } __attribute__((packed))
        g = { sizeof(gdt) - 1, here(gdt) }, i = { sizeof(idt) - 1, here(idt) };

    asm volatile("lgdt %0; lidt %1" :: "m"(g), "m"(i));
    wrmsr(0x1b, rdmsr(0x1b) | 0xc00);       /* x2APIC */
    wrmsr(0x80f, 0x1ff);                    /* on, spurious vector 0xff */
    wrmsr(0x832, 2 << 17 | TIMER);          /* the timer in deadline mode */
    wrmsr(0x808, 0);
}

/* ---- memory ---- */

static u64 *page(void)
{
    u64 *p = (u64 *)heap_next, i;

    heap_next += 4096;
    for (i = 0; i < 512; i++) {
        p[i] = 0;
    }
    return p;
}
static u64 *below(u64 *table, u64 at, int shift)
{
    u64 *e = &table[at >> shift & 511];

    if (!*e) {
        *e = (u64)page() | 3;
    }
    return (u64 *)(*e & ~4095ULL);
}
/* Ordinary memory at @arm, an ARM address or one behind the ARM machine */
static u64 map_ram(u64 arm, u64 size)
{
    u64 *top = (u64 *)(cr3() & ~4095ULL), at = arm, end;

    at += arm < 1ULL << 32 ? boot->low_base : 0;
    for (end = at + size; at < end; at += 2 << 20) {
        below(below(top, at, 39), at, 30)[at >> 21 & 511] = at | 0x83;
        asm volatile("invlpg (%0)" :: "r"(at));
    }
    return end - size;
}

static void map_devices(void)
{
    u64 *top = (u64 *)(cr3() & ~4095ULL), at;

    for (at = boot->low_base; at < boot->low_base + (5ULL << 30);
         at += 2 << 20) {
        below(below(top, at, 39), at, 30)[at >> 21 & 511] = at | 0x9b;
    }
    test_table = below(below(below(top, TEST_AT, 39), TEST_AT, 30),
                       TEST_AT, 21);
    test_pages = heap_next;
    heap_next += PAGES * 4096;
}
static u32 dev_read(u64 arm)
{
    u32 v;
    asm volatile("movl (%1), %0" : "=r"(v)
                 : "r"(arm + boot->low_base) : "memory");
    return v;
}
static void dev_write(u64 arm, u32 v)
{
    asm volatile("movl %0, (%1)" :: "r"(v), "r"(arm + boot->low_base)
                 : "memory");
}

/* ---- the tests ---- */

#define COST(what, n, body) do { \
    u64 least = ~0ULL, all = now(), t, k; \
    for (k = 0; k < (n); k++) { \
        t = now(); body; t = now() - t; least = t < least ? t : least; \
    } \
    all = now() - all; \
    say(what ": % ns, at least %", ns(all / (n)), ns(least), 0); \
} while (0)

static void wait_long(volatile u64 *p, u64 old, const char *what, u64 seconds)
{
    u64 end = now() + seconds * boot->tsc_hz;

    while (__atomic_load_n(p, __ATOMIC_ACQUIRE) == old) {
        if (now() > end) {
            crash(what, *p, old, 0);
        }
        asm volatile("pause");
    }
}
static void wait_for(volatile u64 *p, u64 old, const char *what)
{
    wait_long(p, old, what, 1);
}
static void ping(u32 cpu)
{
    u64 old = pings;

    wrmsr(0x830, (u64)cpu << 32 | PING);
    wait_for(&pings, old, "an interrupt between vCPUs did not arrive");
}

/* Of the vmapple machine, or of virt; both have it at the same line. */
#define UART (boot->gicd == 0x08000000 ? 0x09000000ULL : 0x20010000ULL)
#define UART_SPI 1

/* The vmapple machine's time of day, in microseconds */
static u64 time_of_day(void)
{
    u64 v;
    asm volatile("movq (%1), %0" : "=r"(v)
                 : "r"(0x30240000ULL + boot->low_base) : "memory");
    return v;
}

static void uart_spi(u32 cpu, const char *what)
{
    u64 least = ~0ULL, all = 0, t, i;

    __atomic_store_n(&shared->irq_cpu, cpu, __ATOMIC_RELEASE);
    for (i = 0; i < 2000; i++) {
        u64 high = __atomic_load_n(&shared->level[0], __ATOMIC_ACQUIRE)
                   & 1 << UART_SPI, old = falls;

        dev_write(UART + 0x44, 0x7ff);      /* clear all */
        if (high) {
            wait_for(&falls, old, "nothing told that the line fell");
        }
        spi_at = 0;
        if (__atomic_load_n(&shared->level[0], __ATOMIC_ACQUIRE)
            & 1 << UART_SPI) {
            crash("the serial port's line did not fall", 0, 0, 0);
        }
        if (i % 16 == 0) {                  /* let the target fall asleep */
            t = now() + boot->tsc_hz / 20000;
            while (now() < t) {
            }
        }
        t = now();
        dev_write(UART, '.');
        wait_for(&spi_at, 0, "the serial port's interrupt did not arrive");
        if (spi_words != 1 << UART_SPI || spi_level != spi_words ||
            spi_cpu != cpu) {
            crash("a wrong interrupt: lines #, levels #, vCPU %", spi_words,
                  spi_level, spi_cpu);
        }
        t = spi_at - t;
        all += t;
        least = t < least ? t : least;
    }
    dev_write(UART + 0x44, 0x7ff);
    say(what, ns(all / 2000), ns(least), 0);
}

static void timer(u64 us, const char *what)
{
    u64 late = 0, most = 0, i;

    for (i = 0; i < 200; i++) {
        u64 at = now() + us * boot->tsc_hz / 1000000;

        asm volatile("cli");
        fired = 0;
        wrmsr(0x6e0, at);
        while (!fired) {
            asm volatile("sti; hlt; cli");
        }
        asm volatile("sti");
        if (fired < at) {
            crash("a timer was early by % ticks", at - fired, 0, 0);
        }
        late += fired - at;
        most = fired - at > most ? fired - at : most;
    }
    say(what, ns(late / 200), ns(most), 0);
}

/*
 * The file is no memory: a vCPU calls for reads of it into the heap. What is
 * not in the host's memory it calls for again.
 */
#define FILE_LEN (boot->store_len)
#define READS ((MonitorItem *)(heap_next + (4 << 20)))
#define READ_TO (heap_next + (6 << 20))
static u64 again;               /* how often it was not there */
static u64 longest;             /* call, for which its vCPU stood still */

/* The @n reads from @place on */
static void call_for(u64 place, u64 n)
{
    u64 t = now();

    __atomic_store_n(&shared->reads_at, (u64)READS, __ATOMIC_RELEASE);
    call(MONITOR_CALL_READ | place << 8 | n << 16);
    t = now() - t;
    longest = t > longest ? t : longest;
}
/* What came of the read in this place */
static u32 read_done(u64 place)
{
    volatile u32 *done = &READS[place].done;
    u64 end = now() + boot->tsc_hz * 20, t;

    while (*done == 3) {
        if (now() > end) {
            crash("the read in place % was not done", place, 0, 0);
        }
        again++;
        for (t = now() + boot->tsc_hz / 20000; now() < t; ) {
            asm volatile("pause");
        }
        call_for(place, 1);
    }
    return *done;
}
static u32 read_file(u64 to, u64 at, u64 len)
{
    READS[0] = (MonitorItem) { MONITOR_DO_READ, 0, to, at, len };
    call_for(0, 1);
    return read_done(0);
}
/* What the file has at @at, at most 1 MiB */
static u64 *seen(u64 at, u64 size)
{
    memset((void *)READ_TO, 0x5a, size);
    if (read_file(READ_TO, at, size) != 1) {
        crash("# bytes at # of the file were not read", size, at, 0);
    }
    return (u64 *)READ_TO;
}

static void check_batch(u64 at, u64 n, u64 size)
{
    u64 *p = seen(at, size), i;

    for (i = 0; i < size / 8; i++) {
        if (p[i] != (n << 32 | i)) {
            crash("batch % differs at word %: #", n, i, p[i]);
        }
    }
}
#define BATCH2 (1 << 20)

static void give(MonitorItem *list, u64 n)
{
    shared->save_len = n;
    __atomic_store_n(&shared->save_at, (u64)list, __ATOMIC_RELEASE);
    __atomic_store_n(&shared->given, shared->given + 1, __ATOMIC_RELEASE);
}

/* A list of @n items, whose results are @done, a digit for each */
static void ask(MonitorItem *list, u64 n, const char *done)
{
    u64 before = shared->saved, i;

    give(list, n);
    call(MONITOR_CALL_SAVE);
    wait_long(&shared->saved, before, "a list was not done", 20);
    for (i = 0; i < n; i++) {
        if (list[i].done != done[i] - '0') {
            crash("item % has the result %", i, list[i].done, 0);
        }
    }
}
/* @size bytes at @p that say they are batch @n, for @to in the file */
static MonitorItem to_write(u64 *p, u64 n, u64 size, u64 to)
{
    for (u64 i = 0; i < size / 8; i++) {
        p[i] = n << 32 | i;
    }
    return (MonitorItem) { MONITOR_DO_WRITE, 0, (u64)p, to, size };
}
static void check_empty(u64 at, u64 size)
{
    u64 *p = seen(at, size), i;

    for (i = 0; i < size / 8; i++) {
        if (p[i]) {
            crash("word % at # of the file is #", i, at, p[i]);
        }
    }
}

#define FAR (FILE_LEN - BATCH2)

/* As from other vCPUs: @n pieces that nobody comes back for, 1024 in all */
static void others(u64 first, u64 n)
{
    static u64 next;
    u64 i;

    for (i = first; i < first + n; i++, next++) {
        READS[i] = (MonitorItem) { MONITOR_DO_READ, 0, READ_TO + (i << 12),
                                    FAR + 32768 + next % 1024 * 512, 512 };
    }
}

static void call_for_others(u64 n)
{
    others(2, n);
    call_for(2, n);
}

static void wait_ms(u64 ms)
{
    u64 end = now() + boot->tsc_hz / 1000 * ms;

    while (now() < end) {
        asm volatile("pause");
    }
}

static MonitorItem part_of_pair(u64 pair, u64 part)
{
    return (MonitorItem) { MONITOR_DO_READ, 0, READ_TO + part * 4096,
                           FAR + pair * 8192 + part * 4096, 4096 };
}

/*
 * What the monitor wants can lie in two parts of the file, and it uses neither
 * without the other: it calls for both until one call brings both. Here the
 * first is there before the second is asked for. From then on it has to come by
 * each call, though others ask for new pieces in between while all places are
 * taken. Were it gone it would be read again for the next call, and that has
 * the other one, and so on.
 *
 * A call that finds the lock held says of a piece that is there that it isn't.
 * So it is tried with four pairs, and one that comes is enough.
 */
static void two_parts(void)
{
    u64 end = now() + boot->tsc_hz * 20, pair, i;

    /*
     * All 128 places. One by one, as a call that finds the lock held asks for
     * nothing more, and the threads hold it right after each ask.
     */
    for (i = 0; i < 300; i++) {
        call_for_others(1);
        wait_ms(1);
    }
    for (pair = 0; pair < 4; pair++) {
        READS[0] = part_of_pair(pair, 0);
        do {
            if (now() > end) {
                crash("no two parts of the file in 20 s", 0, 0, 0);
            }
            wait_ms(10);
            /* With something new, as a call that brings all uses it up */
            others(1, 1);
            call_for(0, 2);
        } while (READS[0].done != 1);
        READS[1] = part_of_pair(pair, 1);
        call_for(0, 2);
        while (READS[0].done == 1 && READS[1].done != 1 && now() < end) {
            call_for_others(16);
            wait_ms(10);
            call_for(0, 2);
        }
        if (READS[0].done == 1 && READS[1].done == 1) {
            say("two parts of the file came by one call, pair %", pair, 0, 0);
            return;
        }
    }
    crash("what one call had taken was gone for the next, % times", pair, 0, 0);
}

/* The file has batch 1 at FAR, and the rest is as it is. */
static void reads(void)
{
    u64 len = FILE_LEN, t, i, j, k, most = 0, at_once = 0, sum = 0;
    const struct { u64 to, at, len; } bad[] = {
        { READ_TO, len, 4096 },
        { READ_TO, len - 4096, 4097 },
        { READ_TO, -4096ULL, 8192 },
        { READ_TO, 0, (1 << 20) + 1 },
        { READ_TO, 0, 0 },
        { boot->shared.at, 0, 4096 },
        { boot->cache.at + boot->cache.len - 4096, 0, 4097 },
        { -4096ULL, 0, 8192 },
    };

    for (i = 0; i < sizeof(bad) / sizeof(*bad); i++) {
        k = read_file(bad[i].to, bad[i].at, bad[i].len);
        if (k != 2) {
            crash("a read that cannot be, %, has the result %", i, k, 0);
        }
    }
    two_parts();
    /* Any place and length, and not a byte beside them */
    for (i = 0; i < 5000; i++) {
        u64 at = i * 1237 % (BATCH2 - 8192), n = i * 7 % 64;
        u64 size = i * 613 % 8191 + 1;
        u8 *p = (u8 *)READ_TO + i * 11 % 4096;

        p[-1] = p[size] = 0xa5;
        t = now();
        READS[n] = (MonitorItem) { MONITOR_DO_READ, 0, (u64)p, FAR + at,
                                    size };
        call_for(n, 1);
        at_once += READS[n].done == 1;
        if (read_done(n) != 1 || p[-1] != 0xa5 || p[size] != 0xa5) {
            crash("read % has the result %, or wrote beside its place", i,
                  READS[n].done, 0);
        }
        t = now() - t;
        sum += t;
        most = t > most ? t : most;
        for (j = 0; j < size; j += j < 8 || j + 9 > size ? 1 : size - j - 8) {
            u64 word = 1ULL << 32 | (at + j) / 8;

            if (p[j] != (u8)(word >> (at + j) % 8 * 8)) {
                crash("byte % of read % is #", j, i, p[j]);
            }
        }
    }
    say("% of 5000 reads were done by the first call, one took % ns, the "
        "longest %", at_once, ns(sum / 5000), ns(most));
    sum = 0;
    /* All places at once, in two calls */
    for (k = 0; k < 20; k++) {
        for (i = 0; i < MONITOR_ITEMS; i++) {
            READS[i] = (MonitorItem) { MONITOR_DO_READ, 0,
                                        READ_TO + (i << 20), FAR + i * 4096,
                                        (i % 16 + 1) * 4096 };
        }
        t = now();
        call_for(0, MONITOR_ITEMS / 2 + k);
        call_for(MONITOR_ITEMS / 2 + k, MONITOR_ITEMS / 2 - k);
        /* What is still missing together, as the monitor asks */
        for (u64 left = 1, end = now() + boot->tsc_hz * 20; left; ) {
            u64 then = now() + boot->tsc_hz / 20000;

            for (i = left = 0; i < MONITOR_ITEMS; i++) {
                left += READS[i].done == 3;
            }
            if (!left) {
                break;
            }
            if (now() > end) {
                crash("% of many reads were not done", left, 0, 0);
            }
            again += left;
            while (now() < then) {
                asm volatile("pause");
            }
            for (i = 0; i < MONITOR_ITEMS; i++) {
                if (READS[i].done == 3) {
                    call_for(i, 1);
                }
            }
        }
        t = now() - t;
        most = !k || t < most ? t : most;
        for (i = 0; i < MONITOR_ITEMS; i++) {
            u64 *p = (u64 *)(READ_TO + (i << 20)), word = i * 512;
            u64 last = (i % 16 + 1) * 512 - 1;

            if (read_done(i) != 1 || p[0] != (1ULL << 32 | word) ||
                p[last] != (1ULL << 32 | (word + last))) {
                crash("read % of many brought # and #", i, p[0], p[last]);
            }
        }
        sum += t;
    }
    say("% reads together took % ns, and % at the quickest", MONITOR_ITEMS,
        ns(sum / 20), ns(most));
    say("% calls for reads so far came too early", again, 0, 0);
    say("the longest call for reads took % ns", ns(longest), 0, 0);
}

/*
 * A read that was called for before the file is written there, and is not taken
 * until it is: what a thread has read then is from before.
 */
static void read_around_writes(MonitorItem *list, u64 *p)
{
    u64 at = BATCH2 * 3, i;

    for (i = 0; i < 500; i++) {
        READS[1] = (MonitorItem) { MONITOR_DO_READ, 0, READ_TO, at, 8192 };
        call_for(1, 1);
        for (u64 t = now() + i % 50 * boot->tsc_hz / 100000; now() < t; ) {
            asm volatile("pause");
        }
        list[0] = to_write(p, i + 7, 4096, at + 4096);
        ask(list, 1, "1");
        call_for(1, 1);
        if (read_done(1) != 1 ||
            ((u64 *)READ_TO)[512] != (i + 7) << 32) {
            crash("read % behind a write brought #", i,
                  ((u64 *)READ_TO)[512], 0);
        }
    }
    list[0] = (MonitorItem) { MONITOR_DO_GIVE_BACK, 0, 0, at, 8192 };
    ask(list, 1, "1");
    check_empty(at, 8192);
}

/* Any place of the file, and what it has is seen at once */
static void items(u64 starts)
{
    MonitorItem *list = (MonitorItem *)heap_next;
    u64 *p = (u64 *)(heap_next + 4096), *q = p + BATCH2 / 8;
    u64 len = FILE_LEN, t;

    if (!len) {
        say("no translation file", 0, 0, 0);
        return;
    }
    if (len % 4096 || len < 16 * BATCH2) {
        crash("the translation file has % bytes", len, 0, 0);
    }
    if (starts == 1) {
        check_empty(0, BATCH2);
        check_empty(FAR, BATCH2);
        t = now();
        list[0] = to_write(p, 1, BATCH2, FAR);
        list[1] = to_write(q, 2, 16384, 8192);
        list[2] = (MonitorItem) { MONITOR_DO_READ_AHEAD, 0, 0, 0, len };
        ask(list, 3, "111");
        say("% bytes were written % ns after they were asked for",
            BATCH2 + 16384, ns(now() - t), 0);
        check_batch(FAR, 1, BATCH2);
        check_batch(8192, 2, 16384);
        check_empty(0, 8192);
        /* In their order: what is written behind a gift stays */
        list[0] = (MonitorItem) { MONITOR_DO_GIVE_BACK, 0, 0, 0, 64 * 4096 };
        list[1] = to_write(p, 3, 4096, 4096);
        list[2] = (MonitorItem) { MONITOR_DO_WRITE, 0, (u64)p, 0, 0 };
        ask(list, 3, "111");
        check_empty(0, 4096);
        check_batch(4096, 3, 4096);
        check_empty(8192, 62 * 4096);
        /* Outside of the file or of the monitor's memory, or no such thing */
        list[0] = (MonitorItem) { MONITOR_DO_WRITE, 0, (u64)p, len, 4096 };
        list[1] = (MonitorItem) { MONITOR_DO_WRITE, 0, (u64)p, len - 4096,
                                  8192 };
        list[2] = (MonitorItem) { MONITOR_DO_WRITE, 0, (u64)p, -4096ULL, 8192 };
        list[3] = (MonitorItem) { MONITOR_DO_WRITE, 0, (u64)p, 0, 4095 };
        list[4] = (MonitorItem) { MONITOR_DO_WRITE, 0, (u64)p, 8, 4096 };
        list[5] = (MonitorItem) { MONITOR_DO_WRITE, 0, 0, 0, 4096 };
        list[6] = (MonitorItem) { MONITOR_DO_WRITE, 0,
                                  boot->cache.at + boot->cache.len - 4096, 0,
                                  8192 };
        list[7] = (MonitorItem) { MONITOR_DO_GIVE_BACK, 0, 0, len, 4096 };
        list[8] = (MonitorItem) { MONITOR_DO_READ_AHEAD, 0, 0, 0, len + 4096 };
        list[9] = (MonitorItem) { 0, 0, (u64)p, 0, 4096 };
        list[10] = (MonitorItem) { 4, 0, (u64)p, 0, 4096 };
        list[11] = to_write(p, 4, 4096, 0);
        ask(list, 12, "222222222221");
        check_batch(0, 4, 4096);
        /* As many as there can be, and one for what a reset waits for */
        for (u64 i = 0; i < MONITOR_ITEMS; i++) {
            list[i] = (MonitorItem) { MONITOR_DO_WRITE, 0, (u64)p,
                                      (i + 16) * BATCH2 / 8, 4096 };
        }
        ask(list, MONITOR_ITEMS, "1111111111111111111111111111111111111111"
            "111111111111111111111111");
        list[0] = to_write(p, 6, BATCH2, 12 * BATCH2);
        ask(list, 1, "1");
        /* A start wants thousands of pieces ahead, faster than a disk reads */
        for (u64 n = 0; n < 128; n++) {
            for (u64 i = 0; i < MONITOR_ITEMS; i++) {
                list[i] = (MonitorItem) { MONITOR_DO_READ_AHEAD, 0, 0,
                                          (n * MONITOR_ITEMS + i) * 4096 %
                                          len, 4096 };
            }
            ask(list, MONITOR_ITEMS, "1111111111111111111111111111111111111111"
                "111111111111111111111111");
        }
        reads();
        read_around_writes(list, p);
        list[0] = to_write(p, 5, BATCH2, BATCH2);
        give(list, 1);
        /* A reset does it even without the call. */
        return;
    }
    check_batch(0, 4, 4096);
    check_batch(4096, 3, 4096);
    check_batch(BATCH2, 5, BATCH2);
    check_batch(FAR, 1, BATCH2);
    say("the translation file is as it was written", 0, 0, 0);
}

/*
 * run.sh empties the file of the start before while this one reads it. The
 * vCPU must go on without what is gone.
 */
static void lose_store(void)
{
    MonitorItem *list = (MonitorItem *)heap_next;
    u64 end = now() + boot->tsc_hz * 20;

    items(2);
    say("empty the translation file now", 0, 0, 0);
    while (read_file(READ_TO, 0, 4096) == 1) {
        if (now() > end) {
            crash("the translation file is still there", 0, 0, 0);
        }
    }
    /* The rest of it is as good as before. */
    list[0] = to_write((u64 *)(heap_next + 4096), 6, 4096, 0);
    ask(list, 1, "1");
    check_batch(0, 6, 4096);
    say("the vCPU went on without what the file had", 0, 0, 0);
}

/*
 * A wait for a store ends at its time or with the CPU's next interrupt, not at
 * once as when it is an exit: most waits take longer than a few exits. How long
 * is the host's to say. The CPU that has a network card's interrupts can have
 * its timer's every 20 us beside them, as Linux's r8169 asks for (its
 * gro_flush_timeout), and then all but a few waits end by then.
 */
static void wait_in_cpu(void)
{
    enum { EXITS = 5 };          /* a wait that is one leaves twice */
    u32 a = 0, b, c, d;
    u64 t, all = 0, leave = ~0ULL, ticks = boot->tsc_hz / 10000;
    int i, long_ones = 0, waits = 0;

    asm volatile("cpuid" : "+a"(a), "=b"(b), "=c"(c), "=d"(d));
    if (b != 0x68747541) {
        say("no mwaitx: not one of AMD's CPUs", 0, 0, 0);
        return;
    }
    for (i = 0; i < 100; i++) {
        a = 0;
        t = now();
        asm volatile("cpuid" : "+a"(a), "=b"(b), "=c"(c), "=d"(d));
        t = now() - t;
        leave = t < leave ? t : leave;
    }
    for (i = 0; i < 100; i++) {
        t = now();
        asm volatile(".byte 0x0f, 0x01, 0xfa" /* monitorx */
                     : : "a"(&watches), "c"(0), "d"(0));
        asm volatile(".byte 0x0f, 0x01, 0xfb" /* mwaitx */
                     : : "a"(0xf0), "b"((u32)ticks), "c"(2) : "memory");
        t = now() - t;
        all += t;
        long_ones += t > ticks / 2;
        waits += t > EXITS * leave;
    }
    say("a wait of 100000 ns by mwaitx: % ns, % of 100 more than half of it",
        ns(all / 100), long_ones, 0);
    if (waits < 50 && !boot->mwait_leaves) {
        crash("mwaitx does not wait: % of 100 took longer than % exits of "
              "% ns", waits, EXITS, ns(leave));
    }
}

static u64 cpuid(u32 leaf, char *name)
{
    u32 a = leaf, b, c = 0, d;

    asm volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    ((u32 *)name)[0] = b;
    ((u32 *)name)[1] = c;
    ((u32 *)name)[2] = d;
    return a;
}

/* Hyper-V's @call, whose parameters are at @at: 0 in the low 16 bits is done */
static u64 hv_call(u64 call, u64 at)
{
    register u64 out asm("r8") = 0;
    static char maker[12] __attribute__((aligned(4)));
    u64 is = ~0ULL;

    if (!maker[0]) {
        cpuid(0, maker);
    }
    if (*(u32 *)maker == 0x756e6547) {
        asm volatile("vmcall" : "+a"(is) : "c"(call), "d"(at), "r"(out)
                     : "memory");
    } else {
        asm volatile("vmmcall" : "+a"(is) : "c"(call), "d"(at), "r"(out)
                     : "memory");
    }
    return is;
}

/*
 * vCPU 1 looks at a page over and over, with interrupts off, and another takes
 * the page's place. Behind the call it sees that one, whatever its TLB had.
 */
static void flush_by_call(void)
{
    enum { GUEST_OS_ID = 0x40000000, FLUSH_SPACE = 2, FLUSH_LIST = 3 };
    char name[12] __attribute__((aligned(4)));
    volatile u64 *is = (u64 *)test_pages;
    u32 hv = cpuid(0x40000001, name) == 0x31237648;
    u64 i, old, *to, stale = 0;

    cpuid(0x40000000 + 0x100 * hv, name);
    if (*(u32 *)name != 0x4b4d564b) {
        crash("KVM's leaves are not at #", 0x40000000 + 0x100 * hv, 0, 0);
    }
    if (!hv || !(cpuid(0x40000004, name) & 4)) {
        say("no call for a flush", 0, 0, 0);
        return;
    }
    to = page();
    to[1] = 2;                              /* in all address spaces */
    to[2] = 1 << 1;                         /* vCPU 1 */
    to[3] = TEST_AT;
    if ((int64_t)hv_call(FLUSH_SPACE, (u64)to) != -1000) {
        crash("a call before the calls are on", 0, 0, 0);
    }
    is[0] = 1;
    is[512] = 2;
    test_table[0] = test_pages | 3;
    looked_at = (u64 *)TEST_AT;
    wrmsr(GUEST_OS_ID, 1);
    for (i = 0; i < 2000; i++) {
        old = looks;
        wait_for(&looks, old, "vCPU 1 does not look");
        test_table[0] = (test_pages + (i % 2 ? 0 : 4096)) | 3;
        old = looks;
        wait_for(&looks, old, "vCPU 1 does not look");
        stale += looked == 1 + i % 2;
        if (hv_call(i % 4 < 2 ? FLUSH_SPACE : FLUSH_LIST | 1ULL << 32,
                    (u64)to) & 0xffff) {
            crash("KVM did not take the call", 0, 0, 0);
        }
        /* The first may have begun before the call's end. */
        old = looks + 1;
        while (looks <= old) {
            asm volatile("pause");
        }
        if (looked != 2 - i % 2) {
            crash("% in round %, behind a flush", looked, i, 0);
        }
    }
    say("a flush by call: of % rounds % had the old page until then", i, stale,
        0);
    COST("a flush by call of a running vCPU", 20000,
         hv_call(FLUSH_SPACE, (u64)to));
    looked_at = 0;
    if (boot->cpus > 2) {
        to[2] = 1 << 2;
        COST("a flush by call of a halted vCPU", 20000,
             hv_call(FLUSH_SPACE, (u64)to));
    }
    wrmsr(GUEST_OS_ID, 0);
    if ((int64_t)hv_call(FLUSH_SPACE, (u64)to) != -1000) {
        crash("a call when the calls are off again", 0, 0, 0);
    }
    test_table[0] = 0;
    set_cr3(cr3());
}

static void tests(void)
{
    volatile char *p = (char *)TEST_AT;
    volatile char *q = (char *)test_pages;
    u64 i, all = 0, t;

    say("% vCPUs, counter % kHz, ARM addresses of % bits", boot->cpus,
        boot->tsc_hz / 1000, boot->pa_bits);
    say("first ARM instruction at #, x0 #, RAM at #", boot->arm_entry,
        boot->arm_x0, boot->ram.at);
    say("RAM of % MiB, GIC at # and #", boot->ram.len >> 20, boot->gicd,
        boot->gicr);
    say("firmware of % KiB at #", boot->firmware.len >> 10, boot->firmware.at,
        0);
    say("AES engine at #, SPI %, % keys", boot->engine.at, boot->engine.spi,
        boot->engine.keys);
    for (i = 0; i < boot->engine.keys; i++) {
        if (boot->engine.key[i].name != i + 1 ||
            boot->engine.key[i].bits != 256 ||
            boot->engine.key[i].key[0] != i + 1) {
            crash("the engine's key % is wrong", i, 0, 0);
        }
    }
    if (boot->arm_entry - boot->firmware.at >= boot->firmware.len ||
        ((boot->firmware.at | boot->firmware.len) & 4095)) {
        crash("the first instruction is not in it", 0, 0, 0);
    }
    if (dev_read(UART + 0xfe0) != 0x11) {
        crash("the serial port says # for its identity",
              dev_read(UART + 0xfe0), 0, 0);
    }
    dev_write(UART + 0x38, 0x20);           /* interrupt when empty */
    dev_write(UART + 0x30, 0x301);

    COST("a call to QEMU", 20000, call(MONITOR_CALL_LOG));
    COST("a device read", 20000, dev_read(UART + 0x18));
    if (UART == 0x20010000ULL) {
        i = time_of_day();
        t = now();
        COST("a read of the time of day", 20000, time_of_day());
        t = ns(now() - t) / 1000;
        i = time_of_day() - i;
        if (i + 1000 < t || i > t + 1000000) {
            crash("the time of day went on by % us in % us", i, t, 0);
        }
    }
    COST("a CR3 load", 100000, set_cr3(cr3()));
    COST("an INVLPG", 100000, asm volatile("invlpg (%0)" :: "r"(p)));
    for (i = 0; i < PAGES; i++) {
        q[i * 4096] = 1;
    }
    for (t = 0; t < 100; t++) {
        for (i = 0; i < PAGES; i++) {
            test_table[i] = 0;
        }
        set_cr3(cr3());
        i = now();
        for (u64 k = 0; k < PAGES; k++) {
            (void)p[k * 4096];
        }
        all += now() - i;
    }
    if (faults != 100 * PAGES) {
        crash("% page faults, not %", faults, 100 * PAGES, 0);
    }
    say("a page fault that maps its page: % ns", ns(all / faults), 0, 0);
    wait_in_cpu();
    timer(100, "a timer after 0.1 ms, from a halt: % ns late, at most %");
    timer(5000, "a timer after 5 ms, from a halt: % ns late, at most %");
    COST("an interrupt to itself", 20000, ping(0));
    uart_spi(0, "a device's write and interrupt, same vCPU: % ns, at least %");
    if (boot->cpus > 1) {
        COST("to a running vCPU", 20000, ping(1));
        uart_spi(1, "a device's, to a running vCPU: % ns, at least %");
        halt[1] = 1;
        ping(1);
        COST("to a halted vCPU", 5000, ping(1));
        uart_spi(1, "a device's, to a halted vCPU: % ns, at least %");
        halt[1] = 0;
        ping(1);
        flush_by_call();
    }
    if (boot->own_cpus) {
        COST("to the monitor's own vCPU, which sleeps", 5000,
             ping(boot->cpus));
    }
}

/* The RAM, but for its first 2 MiB, and the PCI bus of the machine virt. */
#define RAM_LOOK   (256ULL << 20)
#define CONFIG(device, reg) (0x3f000000ULL | (device) << 15 | (reg))
#define DOORBELLS  0x10000000ULL    /* pci-testdev's registers */
#define PLACE(n)   (0x20000000ULL + ((n) << 25))
#define PLACES     4
#define MARK       0x5a5a1234

static u64 read_pages(u64 at, u64 size)
{
    u64 t = now(), end;

    for (end = at + size; at < end; at += 4096) {
        (void)*(volatile u64 *)at;
    }
    return ns(now() - t);
}
static void write_byte(u64 arm, uint8_t v)
{
    asm volatile("movb %0, (%1)" :: "q"(v), "r"(arm + boot->low_base)
                 : "memory");
}
/*
 * Test @test of pci-testdev is on. It counts the writes that QEMU's CPU threads
 * bring; one that rings a doorbell is not among them.
 */
static u32 doorbell(u32 test, uint8_t v, const char *what)
{
    u32 at, count, i;
    u64 t;

    write_byte(DOORBELLS, test);
    at = dev_read(DOORBELLS + 4);
    t = now();
    for (i = 0; i < 20000; i++) {
        write_byte(DOORBELLS + at, v);
    }
    say(what, ns(now() - t) / 20000, 0, 0);
    count = dev_read(DOORBELLS + 12);
    write_byte(DOORBELLS, 0xff);
    return count;
}
/* Doorbells, and memory that comes and goes as a graphics device's does. */
static void pci(void)
{
    u64 ram = map_ram(boot->ram.at + (2 << 20), RAM_LOOK);
    u64 before, after, seen, i;

    if (dev_read(CONFIG(2, 0)) != 0x00051b36 ||
        dev_read(CONFIG(3, 0)) != 0x11101af4) {
        crash("the devices are # and #", dev_read(CONFIG(2, 0)),
              dev_read(CONFIG(3, 0)), 0);
    }
    dev_write(CONFIG(2, 0x10), DOORBELLS);
    dev_write(CONFIG(2, 4), 2);
    if (doorbell(0, 0xfa, "a write to a device: % ns") != 20000) {
        crash("writes to a device were lost", 0, 0, 0);
    }
    if (doorbell(1, 0x11, "a doorbell for any value: % ns") ||
        doorbell(2, 0xfa, "a doorbell for one value: % ns")) {
        crash("a doorbell went to QEMU's CPU thread", 0, 0, 0);
    }

    /* The other vCPU reads this all the while. */
    *(volatile u64 *)ram = MARK;
    watched = (volatile u64 *)ram;
    wait_for(&watches, 0, "nobody looks");
    read_pages(ram, RAM_LOOK);
    before = read_pages(ram, RAM_LOOK);
    dev_write(CONFIG(3, 0x1c), 0);
    for (i = 0; i < 400; i++) {
        u64 at = PLACE(i % PLACES), old = PLACE((i + PLACES - 1) % PLACES);

        if (i % 2) {                        /* it goes, and then comes back */
            dev_write(CONFIG(3, 4), 0);
        }
        dev_write(CONFIG(3, 0x18), at);     /* or both in one step */
        dev_write(CONFIG(3, 4), 2);
        if (i && dev_read(at + 0xfff000) != MARK + i - 1) {
            crash("move %: # in memory at #", i, dev_read(at + 0xfff000), at);
        }
        dev_write(at + 0xfff000, MARK + i);
        if (i && dev_read(old + 0xfff000) == MARK + i) {
            crash("move %: memory still at #", i, old, 0);
        }
    }
    seen = watches;
    dev_write(CONFIG(3, 4), 0);
    after = read_pages(ram, RAM_LOOK);
    wait_for(&watches, seen, "the other vCPU stopped");
    watched = 0;
    say("256 MiB of RAM: % ns to look at each page, % after other memory went",
        before, after, 0);
    say("memory came and went 400 times", 0, 0, 0);
}

/*
 * The counter stands still while the machine does, for each vCPU, and none sees
 * what another has not seen yet. Two of them call this all the time.
 */
static void look_at_counter(void)
{
    static volatile u64 last;
    u64 before = __atomic_load_n(&last, __ATOMIC_ACQUIRE), t = now();

    if (t < before) {
        crash("the counter went back by % ticks", before - t, 0, 0);
    }
    if (before && ns(t - before) > 500000000) {
        say("the counter stepped by % ms", ns(t - before) / 1000000, 0, 0);
    }
    __atomic_store_n(&last, t, __ATOMIC_RELEASE);
}
/*
 * Nor is a timer lost, or late by what the machine stood still. @at is when it
 * is due; one that is early is asked for again, as the real monitor does. KVM
 * has it come some microseconds early for a vCPU that isn't halted.
 */
static u64 look_at_timer(u64 at)
{
    static u64 early;
    u64 due = at - (at ? boot->tsc_hz / 10000 : 0), last = fired;

    if (last < due && now() < at + boot->tsc_hz / 5) {
        if (at && last != early) {
            early = last;
            wrmsr(0x6e0, at);
        }
        return at;
    }
    if (fired < due) {
        say("a timer did not come: due % us ago, the last came % us before that",
            ns(now() - at) / 1000, ns(at - fired) / 1000, 0);
    }
    early = fired;
    at = now() + boot->tsc_hz / 10 * 3;
    wrmsr(0x6e0, at);
    return at;
}

/*
 * ARM page tables that map one page, at debug.py's address and at the same one
 * of the high half, and wait to be looked at.
 */
static void wait_for_debugger(void)
{
    u64 arm = boot->ram.at + (16 << 20), va = 0x123456784000, i;
    u64 at = arm < 1ULL << 32 ? boot->low_base + arm : arm, *t;

    below(below((u64 *)(cr3() & ~4095ULL), at, 39), at, 30)[at >> 21 & 511] =
        at | 0x83;
    asm volatile("invlpg (%0)" :: "r"(at));
    t = (u64 *)at;
    for (i = 0; i < 4 * 2048; i++) {
        t[i] = 0;
    }
    t[va >> 36 & 2047] = (arm + 0x4000) | 3;
    t[2048 + (va >> 25 & 2047)] = (arm + 0x8000) | 3;
    t[2 * 2048 + (va >> 14 & 2047)] = (arm + 0xc000) | 0x403;
    t[3 * 2048 + 2] = 0x1122334455667788;
    arm_tables = arm;
    /* A stop that comes right behind the line has a look before it, then. */
    look_at_counter();
    say("look now", 0, 0, 0);
    for (i = 0;;) {
        look_at_counter();
        i = look_at_timer(i);
    }
}

/* The serial port's line is up, its interrupt not taken, and RAM is marked. */
static void to_be_saved(void)
{
    u64 *ram = (u64 *)map_ram(boot->ram.at + RAM_LOOK, 2 << 20), i, old;

    for (i = 0; i < 512; i++) {
        ram[i * 512] = MARK + i;
    }
    keeps = 1;
    dev_write(UART + 0x38, 0x20);
    dev_write(UART + 0x30, 0x301);
    dev_write(UART, '.');
    wait_for(&shared->raised[0], 0, "the serial port's line did not rise");
    state = (uint8_t *)page();
    if (page() != (u64 *)(state + 4096)) {
        crash("the pages for the state are apart", 0, 0, 0);
    }
    shared->state_len = STATE_LEN;
    shared->state_at = (u64)state;
    slow = boot->arm_x0 == SLOW;
    if (boot->arm_x0 == WIDEN) {
        say("wants 48 bits in way %", boot->wide, 0, 0);
        call(MONITOR_CALL_WIDER);
        if (boot->wide == MONITOR_WIDE) {
            /* This one doesn't wait, and another vCPU may ask too. */
            call(MONITOR_CALL_WIDER);
        }
        for (;;) {
            asm volatile("pause");
        }
    }
    for (;;) {
        old = parks;
        say("save now", 0, 0, 0);
        while (parks == old) {
            asm volatile("pause");
        }
        say("it goes on", 0, 0, 0);
    }
}

static void look_at_state(void)
{
    const uint8_t *bytes = (uint8_t *)boot->state.at;
    u64 i;

    if (boot->state.len != 8192 || boot->state.at % 4096) {
        crash("a state of % bytes at #", boot->state.len, boot->state.at, 0);
    }
    for (i = 0; i < boot->state.len; i++) {
        if (bytes[i] != (i < STATE_LEN ? (uint8_t)(i * 7) : 0)) {
            crash("byte % of the state is #", i, bytes[i], 0);
        }
    }
}

static void was_saved(void)
{
    u64 *ram = (u64 *)map_ram(boot->ram.at + RAM_LOOK, 2 << 20), i;

    for (i = 0; i < 512; i++) {
        if (ram[i * 512] != MARK + i) {
            crash("# at page % of the RAM", ram[i * 512], i, 0);
        }
    }
    if (!(shared->level[0] & shared->raised[0] & 1 << UART_SPI)) {
        crash("lines #, raised #", shared->level[0], shared->raised[0], 0);
    }
    if (dev_read(UART + 0x38) != 0x20) {
        crash("the serial port has forgotten", 0, 0, 0);
    }
}

/* It stays at one place, which alive.py finds in the log. */
extern char hung[];
static void __attribute__((noreturn, noinline)) hang(void)
{
    asm volatile("cli");
    say("vCPU % hangs at #", self(), here(hung), 0);
    asm volatile("hung: jmp hung");
    __builtin_unreachable();
}

/* Longer than a stop waits for it, from the moment when that begins. */
static void be_slow(void)
{
    u64 end;

    slow = 0;
    say("vCPU % is slow", self(), 0, 0);
    while (!__atomic_load_n(&shared->park, __ATOMIC_ACQUIRE)) {
        asm volatile("pause");
    }
    end = now() + boot->tsc_hz * 3;
    while (now() < end) {
        asm volatile("pause");
    }
    asm volatile("sti; nop; nop; cli");
    say("vCPU % is no longer slow", self(), 0, 0);
}

/* The monitor's own hangs too. One works, one sleeps, and this has a timer. */
static void __attribute__((noreturn)) let_hang(void)
{
    u64 i;

    __atomic_store_n(&hangs, 1, __ATOMIC_RELEASE);
    for (i = 1; i < boot->cpus + boot->own_cpus; i++) {
        wrmsr(0x830, i << 32 | PING);
    }
    for (i = 0;;) {
        i = look_at_timer(i);
    }
}

void start(MonitorBoot *b, u64 cpu)
{
    u64 *starts;
    u64 i;

    if (cpu) {
        while (__atomic_load_n(&ready, __ATOMIC_ACQUIRE) == 0) {
            asm volatile("pause");
        }
        set_up_cpu();
        __atomic_add_fetch(&ready, 1, __ATOMIC_ACQ_REL);
        /* One of the monitor's own takes interrupts, and nothing else. */
        while (cpu >= b->cpus) {
            asm volatile("sti; hlt; cli");
            if (hangs) {
                hang();
            }
        }
        for (;;) {
            asm volatile("cli");
            if (hangs && cpu == 1) {
                hang();
            }
            if (slow && cpu == 1) {
                be_slow();
            }
            /* It is outside now and then, for stuck.c to hold it there. */
            while (hangs && cpu == 2) {
                asm volatile("sti");
                call(MONITOR_CALL_READY);
            }
            if (cpu == 1 && arm_tables) {
                look_at_counter();
            }
            if (cpu == 1 && watched) {
                volatile u64 *at = watched;

                if (at && *at != MARK) {
                    crash("# in the RAM", *at, 0, 0);
                }
                __atomic_add_fetch(&watches, 1, __ATOMIC_RELEASE);
            }
            while (cpu == 1 && looked_at) {
                volatile u64 *at = looked_at;

                if (at) {
                    looked = *at;
                    __atomic_add_fetch(&looks, 1, __ATOMIC_RELEASE);
                }
            }
            if (halt[cpu] || cpu > 1) {
                asm volatile("sti; hlt");
            } else {
                asm volatile("sti; pause");
            }
        }
    }

    boot = b;
    shared = (MonitorShared *)b->shared.at;
    /* A stop may ask for a park before was_saved() has looked at them. */
    keeps = b->state.len != 0;
    if (b->magic != MONITOR_MAGIC || b->version != MONITOR_VERSION ||
        shared->log_end || ready) {
        call(MONITOR_CALL_CRASH);
    }
    for (i = 0; i < 256; i++) {
        gate(i, on_other);
    }
    gate(0, fault0); gate(3, fault3); gate(6, fault6); gate(8, fault8);
    gate(12, fault12); gate(13, fault13); gate(14, page_fault);
    gate(SPI, on_spi); gate(TIMER, on_timer); gate(PING, on_ping);
    set_up_cpu();
    starts = (u64 *)b->heap.at;
    heap_next = b->heap.at + 4096;
    map_devices();
    asm volatile("sti");
    __atomic_store_n(&ready, 1, __ATOMIC_RELEASE);
    i = now() + b->tsc_hz * 5;
    while (__atomic_load_n(&ready, __ATOMIC_ACQUIRE) !=
           b->cpus + b->own_cpus) {
        if (now() > i) {
            crash("only % of % and % vCPUs started", ready, b->cpus,
                  b->own_cpus);
        }
    }
    /* Those of the monitor's own one reach into a second page. */
    registers = (MonitorRegisters *)page();
    if (page() != (u64 *)((u64)registers + 4096)) {
        crash("two pages that are not one behind the other", 0, 0, 0);
    }
    shared->registers_size = sizeof(*registers);
    __atomic_store_n(&shared->registers_at, (u64)registers, __ATOMIC_RELEASE);
    /* The real one takes them from either of its two spans. */
    alive = (u64 *)(boot->arm_x0 == MISPLACED ?
                    b->cache.at + b->cache.len - 64 : b->cache.at);
    __atomic_store_n(&shared->alive_at, (u64)alive, __ATOMIC_RELEASE);
    call(MONITOR_CALL_READY);
    say("start %, % vCPUs of the monitor's own", ++*starts, b->own_cpus, 0);
    say("mwait leaves the machine: %", b->mwait_leaves, 0, 0);
    say("the CPUs are numbered in way %", b->cpu_numbers, 0, 0);
    say("the CPUs' name is to be #", b->midr, 0, 0);
    if (boot->arm_x0 == LOOK) {
        wait_for_debugger();
    }
    if (boot->arm_x0 == WIDEN && boot->state.len ?
        boot->wide != MONITOR_WIDE && boot->wide != MONITOR_WIDE_SECOND :
        boot->wide != MONITOR_MAY_WIDEN) {
        crash("this machine is wide in way %", boot->wide, 0, 0);
    }
    if (boot->state.len) {
        if (boot->arm_x0 == REFUSE) {
            say("not this one", 0, 0, 0);
            leave(MONITOR_CALL_NO_STATE);
        }
        look_at_state();
        if (boot->looks_only) {
            if (boot->store_len || boot->own_cpus) {
                crash("a file of %, % vCPUs", boot->store_len, boot->own_cpus,
                      0);
            }
            leave(MONITOR_CALL_FITS);
        }
        was_saved();
        if (boot->wide == MONITOR_WIDE) {
            to_be_saved();
        }
        say("all tests passed, off", 0, 0, 0);
        leave(MONITOR_CALL_OFF);
    }
    if (boot->arm_x0 == SAVE || boot->arm_x0 == SLOW ||
        boot->arm_x0 == WIDEN) {
        to_be_saved();
    }
    if (boot->arm_x0 == HANG || boot->arm_x0 == MISPLACED) {
        let_hang();
    }
    if (boot->arm_x0 == PCI) {
        pci();
        say("all tests passed, off", 0, 0, 0);
        leave(MONITOR_CALL_OFF);
    }
    if (boot->arm_x0 == FOREIGN) {
        say("this kernel wants what there is not", 0, 0, 0);
        leave(MONITOR_CALL_REFUSED);
    }
    if (boot->arm_x0 == MISTAKE) {
        /* Nothing is in this place. */
        memset(READS, 0, MONITOR_ITEMS * sizeof(MonitorItem));
        say("calls for nothing", 0, 0, 0);
        call_for(5, 1);
        for (;;) {
            asm volatile("pause");
        }
    }
    if (boot->arm_x0 == FILL) {
        MonitorItem *list = (MonitorItem *)heap_next;

        say("writes", 0, 0, 0);
        for (i = 0;; i = (i + 1) % 32) {
            list[0] = to_write((u64 *)(heap_next + 4096), i, BATCH2,
                               i * BATCH2);
            ask(list, 1, "1");
        }
    }
    if (boot->arm_x0 == TALK) {
        talk();
        say("all tests passed, off", 0, 0, 0);
        leave(MONITOR_CALL_OFF);
    }
    if (*starts == 1 && FILE_LEN && seen(0, 4096)[1]) {
        lose_store();
        say("all tests passed, off", 0, 0, 0);
        leave(MONITOR_CALL_OFF);
    }
    tests();
    items(*starts);
    if (*starts == 1) {
        say("reset", 0, 0, 0);
        leave(MONITOR_CALL_RESET);
    }
    say("all tests passed, off", 0, 0, 0);
    leave(MONITOR_CALL_OFF);
}

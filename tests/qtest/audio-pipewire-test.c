/*
 * QTest testcase for the pipewire audio backend where PipeWire never runs
 * the stream
 *
 * The test runs a pipewire daemon of its own, in a directory of its own,
 * with no session manager and no driver: nothing links or drives QEMU's
 * streams, so PipeWire never runs them, as on a host whose daemon runs with
 * no session manager. The guest's sound devices must still move at the
 * stream's rate once the backend's grace for a slow sink (PW_UNRUN_GRACE_NS
 * in audio/pwaudio.c, 2 s) has passed: HDA playback (the DMA position) and
 * virtio-sound capture (its buffers, completed with silence). A stream
 * enabled again after a spell that was never run drops at once, with no
 * second grace.
 *
 * A second daemon runs without libpipewire-module-access, the module that
 * gives a client its permissions, so it answers nothing QEMU asks, as a
 * daemon does to a client a session manager has yet to grant: QEMU must
 * still start, once the backend's wait for the first answer has passed
 * (PW_SYNC_WAIT_NS in audio/pwaudio.c, 2 s), its HDA playback moving at the
 * rate as above.
 *
 * A third daemon ends under a running QEMU and starts again, as one its user
 * or an update restarts: QEMU's streams must reach the new one, with no
 * restart of the VM.
 *
 * Two more have an output each: a sink, and the stand-in PipeWire makes where
 * there is none. QEMU says at its start that there is no output device beside
 * a daemon with neither and one with the stand-in, and only there.
 *
 * A watcher process kills each daemon and removes its directory however the
 * test ends, a SIGKILL included; the daemons read no system or user
 * configuration and reach no D-Bus. Without a pipewire binary on PATH every
 * case is skipped, and the test says SKIPPED, but for two of virtio-sound
 * capture, which need no daemon: on a backend that opens no voice for it, and
 * of the samples it gives the guest, which ALSA reads from a file.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <math.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include "qemu/bswap.h"
#include "qemu/timer.h"
#include "libqtest.h"
#include "libqos/libqos-pc.h"
#include "libqos/qgraph.h"
#include "libqos/virtio.h"
#include "libqos/virtio-pci.h"
#include "standard-headers/linux/virtio_config.h"
#include "standard-headers/linux/virtio_snd.h"

#define TEST "audio-pipewire-test"

/* The streams' rate: 48 kHz, two channels of 16 bits, in bytes a second. */
#define RATE_BYTES (48000 * 2 * 2)
/* audio/pwaudio.c's PW_UNRUN_GRACE_NS. */
#define GRACE_MS 2000
/* audio/pwaudio.c's PW_SYNC_WAIT_NS, in real time. */
#define SYNC_WAIT_MS 2000
/*
 * How soon, in real time, QEMU is to answer the test against a daemon that
 * answers it nothing: the backend's wait for the daemon and the rest of its
 * start, which each case prints.
 */
#define START_MAX_MS (SYNC_WAIT_MS + 8000)
/* hw/audio/hda-codec.c's HDAAudioStream buffer, which its DMA fills. */
#define CODEC_BUFFER 8192
/* audio/audio.c's default frequency, the backend's voices' own. */
#define HW_RATE 44100
/* The voice's mix buffer: audio/pwaudio.c's 46440 us (audio_buffer_frames). */
#define HW_FRAMES ((HW_RATE * INT64_C(46440) + 500000) / 1000000)
/* One frame of the guest's audio. */
#define FRAME 4
/*
 * The mix buffer in the guest's bytes, with the one frame the resampler can
 * keep from a write to the next (audio_pcm_sw_write).
 */
#define MIX_BUFFER ((DIV_ROUND_UP(HW_FRAMES * 48000, HW_RATE) + 1) * FRAME)
/*
 * How far the HDA DMA position can lead the audio the voice took at the
 * rate: what the codec's buffer holds and what the mix buffer holds.
 */
#define AHEAD_MAX (CODEC_BUFFER + MIX_BUFFER)
#define STEP_MS 10

/* Bytes the stream's rate gives over ms milliseconds. */
static int64_t rate_bytes(int64_t ms)
{
    return RATE_BYTES * ms / 1000;
}

/* Bytes the stream's rate gives over ns nanoseconds, rounded up. */
static int64_t rate_bytes_ns(int64_t ns)
{
    return DIV_ROUND_UP(RATE_BYTES * ns, NANOSECONDS_PER_SECOND);
}

/* The virtual clock, read by a step of 1 ns. */
static int64_t clock_ns(QTestState *qts)
{
    return qtest_clock_step(qts, 1);
}

/* The daemons. */

typedef struct {
    /* Whether it loads libpipewire-module-access. */
    bool access;
    /* The name of the one sink it has, if any. */
    const char *sink;
    char *dir;
    pid_t pid;
    pid_t watcher;
    int watch_fd;
    bool tried;
} Daemon;

static char *pw_bin;
/* The daemon the cases share. */
static Daemon pwd = { .access = true };
/* The daemon without client access. */
static Daemon pwd_closed = { .access = false };
/* The daemon that is started again. */
static Daemon pwd_again = { .access = true };
/* The daemons with a sink: one to hear, and PipeWire's stand-in. */
static Daemon pwd_sink = { .access = true, .sink = "speakers" };
static Daemon pwd_dummy = { .access = true, .sink = "auto_null" };

/* Remove the daemon's directory and what it holds. */
static bool dir_remove(const char *dir)
{
    g_autoptr(GDir) d = g_dir_open(dir, 0, NULL);
    const char *name;

    while (d && (name = g_dir_read_name(d))) {
        g_autofree char *path = g_build_filename(dir, name, NULL);

        unlink(path);
    }
    rmdir(dir);
    return !g_file_test(dir, G_FILE_TEST_EXISTS);
}

/*
 * The watcher, a process of its own session that outlives the test: when
 * the test ends without telling it, by an abort, a signal or a SIGKILL, it
 * kills the daemon and removes its directory. The test tells it at a clean
 * stop, which does both itself.
 */
static void watcher_run(int fd, pid_t daemon_pid, const char *dir)
{
    char c;
    ssize_t n;
    bool gone;

    setsid();
    do {
        n = read(fd, &c, 1);
    } while (n < 0 && errno == EINTR);
    if (n == 1) {
        _exit(0);
    }
    kill(daemon_pid, SIGKILL);
    for (int i = 0; i < 500 && kill(daemon_pid, 0) == 0; i++) {
        g_usleep(10 * 1000);
    }
    gone = dir_remove(dir);
    g_printerr(TEST ": watcher: the test ended; its daemon (pid %d) killed, "
               "%s %s\n", daemon_pid, dir, gone ? "removed" : "LEFT BEHIND");
    _exit(0);
}

static void write_conf(Daemon *d, const char *name, const char *text)
{
    g_autofree char *path = g_build_filename(d->dir, name, NULL);
    g_autoptr(GError) err = NULL;

    g_assert_true(g_file_set_contents(path, text, -1, &err));
}

/*
 * The daemons' and QEMU's configuration: the native protocol, client nodes,
 * the converters and, for a daemon with it, client access, and nothing that
 * drives or links a node.
 */
#define CONF_SPA_LIBS \
    "context.spa-libs = {\n" \
    "    audio.convert.* = audioconvert/libspa-audioconvert\n" \
    "    audio.adapt = audioconvert/libspa-audioconvert\n" \
    "    support.* = support/libspa-support\n" \
    "}\n"
#define CONF_MODULES \
    "    { name = libpipewire-module-protocol-native }\n" \
    "    { name = libpipewire-module-client-node }\n" \
    "    { name = libpipewire-module-adapter }\n" \
    "    { name = libpipewire-module-metadata }\n"

/*
 * Point the environment at the daemon: it and QEMU, which inherits the
 * environment, find each other in its directory, read their configuration
 * from it alone, and reach no D-Bus.
 */
static void daemon_env(Daemon *d)
{
    g_autofree char *nobus = g_strdup_printf("unix:path=%s/no-bus", d->dir);

    g_setenv("PIPEWIRE_RUNTIME_DIR", d->dir, true);
    g_setenv("XDG_RUNTIME_DIR", d->dir, true);
    g_setenv("PIPEWIRE_CONFIG_DIR", d->dir, true);
    g_setenv("XDG_CONFIG_HOME", d->dir, true);
    g_setenv("PIPEWIRE_STATE_DIR", d->dir, true);
    g_setenv("DBUS_SESSION_BUS_ADDRESS", nobus, true);
    g_setenv("DBUS_SYSTEM_BUS_ADDRESS", nobus, true);
    g_unsetenv("PIPEWIRE_REMOTE");
    g_unsetenv("PIPEWIRE_CORE");
    /* Its log goes to its file, not to a journal the test runs under. */
    g_unsetenv("JOURNAL_STREAM");
}

static void daemon_run(Daemon *d);

static void daemon_start(Daemon *d)
{
    g_autofree char *conf = NULL;
    g_autofree char *sink = NULL;

    /*
     * In /tmp, not TMPDIR: the daemon's socket paths must fit a sockaddr_un
     * (108 bytes), and a TMPDIR can be longer.
     */
    d->dir = g_strdup("/tmp/qtest-pipewire-XXXXXX");
    g_assert_nonnull(g_mkdtemp(d->dir));

    if (d->sink) {
        sink = g_strdup_printf("context.objects = [ { factory = adapter\n"
                               "    args = {\n"
                               "        factory.name = "
                               "support.null-audio-sink\n"
                               "        node.name = %s\n"
                               "        media.class = Audio/Sink\n"
                               "        object.linger = true\n"
                               "        audio.position = [ FL FR ]\n"
                               "    } } ]\n", d->sink);
    }
    conf = g_strconcat("context.properties = {\n"
                       "    core.daemon = true\n"
                       "    core.name = pipewire-0\n"
                       "    support.dbus = false\n"
                       "}\n" CONF_SPA_LIBS
                       "context.modules = [\n" CONF_MODULES,
                       d->access ?
                       "    { name = libpipewire-module-access }\n" : "",
                       "]\n", sink, NULL);
    write_conf(d, "pipewire.conf", conf);
    write_conf(d, "client.conf",
               "context.properties = {\n"
               "    support.dbus = false\n"
               "}\n" CONF_SPA_LIBS
               "context.modules = [\n" CONF_MODULES "]\n");
    daemon_env(d);
    daemon_run(d);
}

/* Run the daemon, and its watcher, in its directory. */
static void daemon_run(Daemon *d)
{
    g_autofree char *logpath = g_build_filename(d->dir, "pipewire.log", NULL);
    g_autofree char *sock = g_build_filename(d->dir, "pipewire-0", NULL);
    Daemon *others[] = { &pwd, &pwd_closed, &pwd_again, &pwd_sink,
                         &pwd_dummy };
    pid_t parent = getpid();
    int64_t deadline;
    int fds[2];

    d->pid = fork();
    g_assert_cmpint(d->pid, >=, 0);
    if (d->pid == 0) {
        int fd;

        /* Die with the test, whatever kills it. */
        if (prctl(PR_SET_PDEATHSIG, SIGKILL) < 0 || getppid() != parent) {
            _exit(127);
        }
        fd = open(logpath, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd < 0 || dup2(fd, STDOUT_FILENO) < 0 ||
            dup2(fd, STDERR_FILENO) < 0) {
            _exit(127);
        }
        execl(pw_bin, "pipewire", (char *)NULL);
        _exit(127);
    }

    /* The test holds the pipe's write end, close-on-exec: QEMU gets none. */
    g_assert_cmpint(pipe2(fds, O_CLOEXEC), ==, 0);
    d->watcher = fork();
    g_assert_cmpint(d->watcher, >=, 0);
    if (d->watcher == 0) {
        close(fds[1]);
        /* Another daemon's watcher waits for the test alone. */
        for (int i = 0; i < ARRAY_SIZE(others); i++) {
            if (d != others[i] && others[i]->watcher > 0) {
                close(others[i]->watch_fd);
            }
        }
        watcher_run(fds[0], d->pid, d->dir);
    }
    close(fds[0]);
    d->watch_fd = fds[1];

    deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
    while (!g_file_test(sock, G_FILE_TEST_EXISTS)) {
        int status;

        if (waitpid(d->pid, &status, WNOHANG) == d->pid) {
            g_autofree char *text = NULL;

            d->pid = 0;
            g_file_get_contents(logpath, &text, NULL, NULL);
            g_printerr(TEST ": the daemon exited (status 0x%x):\n%s\n",
                       status, text ? text : "");
            g_assert_not_reached();
        }
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_usleep(10 * 1000);
    }
    g_printerr(TEST ": RAN: %s as pid %d in %s, watcher pid %d, %s\n",
               pw_bin, d->pid, d->dir, d->watcher,
               d->access ? "with client access" : "without client access");
}

/*
 * Start the daemon at the first case that needs it, and point the
 * environment at it; false without a pipewire binary.
 */
static bool daemon_ensure(Daemon *d)
{
    if (!pw_bin) {
        return false;
    }
    if (!d->tried) {
        d->tried = true;
        daemon_start(d);
    }
    g_assert_cmpint(d->pid, >, 0);
    daemon_env(d);
    return true;
}

/* End the daemon and its watcher, and say so. */
static void daemon_halt(Daemon *d)
{
    g_autofree char *logpath = g_build_filename(d->dir, "pipewire.log", NULL);
    g_autofree char *log_text = NULL;
    int status = 0;
    pid_t pid = d->pid;
    int64_t deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;

    if (pid > 0) {
        kill(pid, SIGTERM);
        while (waitpid(pid, &status, WNOHANG) == 0) {
            if (g_get_monotonic_time() > deadline) {
                kill(pid, SIGKILL);
                waitpid(pid, &status, 0);
                break;
            }
            g_usleep(10 * 1000);
        }
        d->pid = 0;
    }
    if (g_file_get_contents(logpath, &log_text, NULL, NULL) && *log_text) {
        g_printerr(TEST ": the daemon's log:\n%.2048s\n", log_text);
    }
    if (d->watcher > 0) {
        if (write(d->watch_fd, "x", 1) != 1) {
            /* At the pipe's end the watcher does the stop again. */
        }
        close(d->watch_fd);
        waitpid(d->watcher, NULL, 0);
        d->watcher = 0;
    }
    g_printerr(TEST ": the daemon (pid %d) ended (%s %d)\n", pid,
               WIFSIGNALED(status) ? "signal" : "status",
               WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status));
}

/* Stop the daemon at the test's end, and say that it is gone. */
static void daemon_stop(Daemon *d)
{
    if (!d->dir) {
        return;
    }
    daemon_halt(d);
    g_printerr(TEST ": %s %s\n", d->dir,
               dir_remove(d->dir) ? "removed" : "LEFT BEHIND");
}

/* HDA playback, on ich9-intel-hda and hda-output. */

#define HDA_GCTL        0x08
#define HDA_IC          0x60
#define HDA_IRS         0x68
#define HDA_IRS_BUSY    0x1
#define HDA_IRS_VALID   0x2
/* The first output stream descriptor: the controller has four inputs. */
#define HDA_SD          (0x80 + 4 * 0x20)
#define HDA_SD_CTL      (HDA_SD + 0x00)
#define HDA_SD_LPIB     (HDA_SD + 0x04)
#define HDA_SD_CBL      (HDA_SD + 0x08)
#define HDA_SD_LVI      (HDA_SD + 0x0c)
#define HDA_SD_FMT      (HDA_SD + 0x12)
#define HDA_SD_BDLPL    (HDA_SD + 0x18)
#define HDA_SD_BDLPU    (HDA_SD + 0x1c)
#define HDA_SD_RUN      0x2
#define HDA_STREAM_TAG  1
/* 48 kHz, 16 bits, 2 channels. */
#define HDA_FORMAT      0x0011
/* hda-output's DAC. */
#define HDA_DAC_NID     2
#define HDA_BDL_ENTRY   32768
#define HDA_CBL         (2 * HDA_BDL_ENTRY)

typedef struct {
    QOSState *qs;
    QPCIDevice *dev;
    QPCIBar bar;
    uint32_t lpib;
    int64_t total;
    /* The virtual clock when the stream last started to run. */
    int64_t run_ns;
    /* How long, in real time, QEMU took to start and answer the test. */
    int64_t start_ms;
} Hda;

static void hda_verb(Hda *h, uint32_t nid, uint32_t data)
{
    uint16_t irs;

    qpci_io_writel(h->dev, h->bar, HDA_IC, nid << 20 | data);
    qpci_io_writew(h->dev, h->bar, HDA_IRS, HDA_IRS_BUSY);
    irs = qpci_io_readw(h->dev, h->bar, HDA_IRS);
    g_assert_cmphex(irs & (HDA_IRS_BUSY | HDA_IRS_VALID), ==, HDA_IRS_VALID);
    qpci_io_writew(h->dev, h->bar, HDA_IRS, HDA_IRS_VALID);
}

static void hda_run(Hda *h, bool run)
{
    if (run) {
        h->run_ns = clock_ns(h->qs->qts);
    }
    qpci_io_writel(h->dev, h->bar, HDA_SD_CTL,
                   HDA_STREAM_TAG << 20 | (run ? HDA_SD_RUN : 0));
    if (run) {
        /* The controller starts the stream's position over. */
        h->lpib = 0;
    }
}

static void hda_start_with(Hda *h, const char *more)
{
    uint64_t bdl, buf;
    int64_t t0 = g_get_monotonic_time();

    h->qs = qtest_pc_boot("-machine q35 -audiodev pipewire,id=snd0 "
                          "-device ich9-intel-hda,id=hda,addr=0x1b "
                          "-device hda-output,bus=hda.0,audiodev=snd0 %s",
                          more);
    h->start_ms = (g_get_monotonic_time() - t0) / 1000;
    g_printerr(TEST ": QEMU started and answered the test in %" PRId64
               " ms\n", h->start_ms);
    h->dev = qpci_device_find(h->qs->pcibus, QPCI_DEVFN(0x1b, 0));
    g_assert_nonnull(h->dev);
    qpci_device_enable(h->dev);
    h->bar = qpci_iomap(h->dev, 0, NULL);
    qpci_io_writel(h->dev, h->bar, HDA_GCTL, 1);

    /* Codec 0's DAC: the stream's tag and format. */
    hda_verb(h, HDA_DAC_NID, 0x20000 | HDA_FORMAT);
    hda_verb(h, HDA_DAC_NID, 0x70600 | HDA_STREAM_TAG << 4);

    /* Two entries of a cyclic buffer, the controller's to read. */
    bdl = guest_alloc(&h->qs->alloc, 4096);
    buf = guest_alloc(&h->qs->alloc, HDA_CBL);
    qtest_memset(h->qs->qts, buf, 0, HDA_CBL);
    for (int i = 0; i < 2; i++) {
        qtest_writeq(h->qs->qts, bdl + 16 * i, buf + i * HDA_BDL_ENTRY);
        qtest_writel(h->qs->qts, bdl + 16 * i + 8, HDA_BDL_ENTRY);
        qtest_writel(h->qs->qts, bdl + 16 * i + 12, 0);
    }
    qpci_io_writel(h->dev, h->bar, HDA_SD_CBL, HDA_CBL);
    qpci_io_writew(h->dev, h->bar, HDA_SD_LVI, 1);
    qpci_io_writew(h->dev, h->bar, HDA_SD_FMT, HDA_FORMAT);
    qpci_io_writel(h->dev, h->bar, HDA_SD_BDLPL, (uint32_t)bdl);
    qpci_io_writel(h->dev, h->bar, HDA_SD_BDLPU, bdl >> 32);
    hda_run(h, true);
}

static void hda_start(Hda *h)
{
    hda_start_with(h, "");
}

/* Advance the VM ms of virtual time, adding up how far the DMA moved. */
static void hda_step(Hda *h, int64_t ms)
{
    for (int64_t t = 0; t < ms; t += STEP_MS) {
        uint32_t lpib;

        qtest_clock_step(h->qs->qts, STEP_MS * SCALE_MS);
        lpib = qpci_io_readl(h->dev, h->bar, HDA_SD_LPIB);
        h->total += (lpib + HDA_CBL - h->lpib) % HDA_CBL;
        h->lpib = lpib;
    }
}

static void hda_end(Hda *h)
{
    g_free(h->dev);
    qtest_shutdown(h->qs);
}

/*
 * The guest's DMA position moves at the stream's rate once the grace has
 * passed, and not before: inside the grace it fills the codec's buffer and
 * waits, as it does for a stream PipeWire runs late, since the voice takes
 * nothing from the codec while the backend has no room (audio_run_out).
 */
static void hda_check_rate(Hda *h, const char *what)
{
    int64_t at_1900, at_2500, bound;

    hda_step(h, GRACE_MS - 100);
    at_1900 = h->total;
    hda_step(h, 600);
    at_2500 = h->total;
    hda_step(h, 1500);
    /*
     * Never further ahead than the buffers: the codec's first fill, which it
     * drops when the voice first takes from a full buffer
     * (hda_audio_output_cb), the rate from the grace's end, and what the
     * buffers hold.
     */
    bound = CODEC_BUFFER + AHEAD_MAX +
        rate_bytes_ns(clock_ns(h->qs->qts) - h->run_ns - GRACE_MS * SCALE_MS);
    g_printerr(TEST ": %s: DMA moved %" PRId64 " bytes by 1.9 s (at most %d), "
               "%" PRId64 " from 2.5 to 4 s (%" PRId64 " at the rate), %"
               PRId64 " in all (at most %" PRId64 ")\n", what, at_1900,
               CODEC_BUFFER, h->total - at_2500, rate_bytes(1500), h->total,
               bound);
    g_assert_cmpint(at_1900, <=, CODEC_BUFFER);
    g_assert_cmpint(h->total - at_2500, >=, rate_bytes(1500) * 9 / 10);
    g_assert_cmpint(h->total - at_2500, <=, rate_bytes(1500) * 11 / 10);
    g_assert_cmpint(h->total, <=, bound);
}

static void test_hda_playback(void)
{
    Hda h = { 0 };

    if (!daemon_ensure(&pwd)) {
        g_test_skip("no pipewire binary on PATH");
        return;
    }
    hda_start(&h);
    hda_check_rate(&h, "playback");
    hda_end(&h);
}

/*
 * A stream the guest stops and starts again after a spell PipeWire never
 * ran drops at once: the grace is spent once, not at each sound.
 */
static void test_hda_playback_again(void)
{
    Hda h = { 0 };

    if (!daemon_ensure(&pwd)) {
        g_test_skip("no pipewire binary on PATH");
        return;
    }
    hda_start(&h);
    hda_step(&h, GRACE_MS + 500);

    hda_run(&h, false);
    hda_step(&h, 100);
    hda_run(&h, true);
    h.total = 0;
    hda_step(&h, 200);
    g_printerr(TEST ": playback-again: DMA moved %" PRId64 " bytes in 200 ms "
               "(%" PRId64 " at the rate, at most %" PRId64 ")\n", h.total,
               rate_bytes(200), rate_bytes(200) + AHEAD_MAX);
    g_assert_cmpint(h.total, >=, rate_bytes(200) * 3 / 4);
    g_assert_cmpint(h.total, <=, rate_bytes(200) + AHEAD_MAX);

    hda_end(&h);
}

/*
 * Against the daemon without client access, which answers nothing, QEMU
 * starts all the same, on the pipewire backend, once the backend's wait for
 * the daemon has passed and within START_MAX_MS, and the guest's DMA position
 * moves at the stream's rate once the grace has passed. A stream that runs
 * once the daemon answers later is not shown: the test's daemons run none.
 */
static void test_hda_no_answer(void)
{
    Hda h = { 0 };

    if (!daemon_ensure(&pwd_closed)) {
        g_test_skip("no pipewire binary on PATH");
        return;
    }
    hda_start(&h);
    g_assert_cmpint(h.start_ms, >=, SYNC_WAIT_MS);
    g_assert_cmpint(h.start_ms, <=, START_MAX_MS);
    hda_check_rate(&h, "no-answer");
    hda_end(&h);
}

/*
 * How many times a stream of QEMU's was made on a daemon, which pauses each
 * as it has made it, by QEMU's trace of its streams' states.
 */
static int streams_made(const char *trace)
{
    g_autofree char *text = NULL;
    int n = 0;

    if (g_file_get_contents(trace, &text, NULL, NULL)) {
        for (char *at = text; (at = strstr(at, "stream state: paused")); at++) {
            n++;
        }
    }
    return n;
}

/* Run the VM, 100 ms at a time, until the daemon has made N streams. */
static bool hda_wait_streams(Hda *h, const char *trace, int n)
{
    int64_t deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

    while (streams_made(trace) < n) {
        if (g_get_monotonic_time() > deadline) {
            return false;
        }
        hda_step(h, 100);
        g_usleep(20 * 1000);
    }
    return true;
}

/*
 * The daemon ends as the guest plays, and starts again: the guest's sound
 * goes on at the rate, and reaches the new daemon by itself. One that ends
 * between two sounds is reached as the second begins.
 */
static void test_hda_daemon_again(void)
{
    Hda h = { 0 };
    g_autofree char *trace = NULL;
    g_autofree char *more = NULL;
    int64_t before;

    if (!daemon_ensure(&pwd_again)) {
        g_test_skip("no pipewire binary on PATH");
        return;
    }
    trace = g_build_filename(pwd_again.dir, "qemu.trace", NULL);
    more = g_strdup_printf("-D %s -trace pw_state_changed", trace);
    hda_start_with(&h, more);
    g_assert_true(hda_wait_streams(&h, trace, 1));

    /* As it plays. */
    daemon_halt(&pwd_again);
    hda_step(&h, GRACE_MS + 500);
    before = h.total;
    hda_step(&h, 1000);
    g_printerr(TEST ": daemon-again: DMA moved %" PRId64 " bytes in 1 s "
               "without a daemon (%" PRId64 " at the rate)\n",
               h.total - before, rate_bytes(1000));
    g_assert_cmpint(h.total - before, >=, rate_bytes(1000) * 9 / 10);
    daemon_run(&pwd_again);
    g_assert_true(hda_wait_streams(&h, trace, 2));

    /* Between two sounds. */
    hda_run(&h, false);
    hda_step(&h, 100);
    daemon_halt(&pwd_again);
    daemon_run(&pwd_again);
    hda_run(&h, true);
    g_assert_true(hda_wait_streams(&h, trace, 3));
    g_printerr(TEST ": daemon-again: %d streams made on 3 daemons\n",
               streams_made(trace));

    hda_end(&h);
}

/* Whether QEMU says at its start that the daemon has no output device. */
static bool says_no_output(Daemon *d)
{
    Hda h = { 0 };
    g_autofree char *errors = g_build_filename(d->dir, "qemu.err", NULL);
    /* The shell that starts QEMU reads this. */
    g_autofree char *more = g_strdup_printf("2> %s", errors);
    g_autofree char *text = NULL;

    hda_start_with(&h, more);
    hda_end(&h);
    g_assert_true(g_file_get_contents(errors, &text, NULL, NULL));
    g_printerr(TEST ": beside %s: %s\n", d->sink ? d->sink : "no sink",
               *text ? text : "QEMU said nothing");
    return strstr(text, "pipewire: no sound output device");
}

/*
 * A guest whose sound plays nowhere is told of at QEMU's start: beside a
 * daemon with no sink and one with PipeWire's own stand-in, and not beside
 * one with an output.
 */
static void test_no_output(void)
{
    if (!daemon_ensure(&pwd)) {
        g_test_skip("no pipewire binary on PATH");
        return;
    }
    g_assert_true(says_no_output(&pwd));
    g_assert_true(daemon_ensure(&pwd_dummy));
    g_assert_true(says_no_output(&pwd_dummy));
    g_assert_true(daemon_ensure(&pwd_sink));
    g_assert_false(says_no_output(&pwd_sink));
}

/* virtio-sound capture, on an input-only virtio-sound-pci. */

#define SND_PERIOD  4800
#define SND_BUFFERS 4

typedef struct {
    QOSState *qs;
    QVirtioPCIDevice *dev;
    QVirtQueue *ctrl;
    QVirtQueue *rx;
    uint32_t head[SND_BUFFERS];
    uint64_t data[SND_BUFFERS];
    int64_t total;
    int64_t completed;
    bool silent;
    /* What was captured, where the case set it. */
    GByteArray *heard;
    /* The virtual clock when the stream was started. */
    int64_t start_ns;
} Snd;

/* Send a request, for the device's status. */
static uint32_t snd_ask(Snd *s, const void *req, size_t len)
{
    QTestState *qts = s->qs->qts;
    uint64_t r = guest_alloc(&s->qs->alloc, len);
    uint64_t resp = guest_alloc(&s->qs->alloc, sizeof(struct virtio_snd_hdr));
    uint32_t head, status;

    qtest_memwrite(qts, r, req, len);
    head = qvirtqueue_add(qts, s->ctrl, r, len, false, true);
    qvirtqueue_add(qts, s->ctrl, resp, sizeof(struct virtio_snd_hdr), true,
                   false);
    qvirtqueue_kick(qts, &s->dev->vdev, s->ctrl, head);
    qvirtio_wait_used_elem(qts, &s->dev->vdev, s->ctrl, head, NULL,
                           10 * G_USEC_PER_SEC);
    status = qtest_readl(qts, resp);
    guest_free(&s->qs->alloc, r);
    guest_free(&s->qs->alloc, resp);
    return status;
}

static void snd_ctrl(Snd *s, const void *req, size_t len)
{
    g_assert_cmphex(snd_ask(s, req, len), ==, VIRTIO_SND_S_OK);
}

static void snd_pcm(Snd *s, uint32_t code)
{
    struct virtio_snd_pcm_hdr req = {
        .hdr.code = cpu_to_le32(code),
        .stream_id = 0,
    };

    snd_ctrl(s, &req, sizeof(req));
}

static void snd_start(Snd *s, const char *driver, uint8_t format)
{
    QTestState *qts;
    QPCIAddress addr = { .devfn = QPCI_DEVFN(8, 0) };
    struct virtio_snd_pcm_set_params params = {
        .hdr.hdr.code = cpu_to_le32(VIRTIO_SND_R_PCM_SET_PARAMS),
        .hdr.stream_id = 0,
        .buffer_bytes = cpu_to_le32(SND_BUFFERS * SND_PERIOD),
        .period_bytes = cpu_to_le32(SND_PERIOD),
        .channels = 2,
        .format = format,
        .rate = VIRTIO_SND_PCM_RATE_48000,
    }, none = params;

    s->qs = qtest_pc_boot("-machine q35 -audiodev %s,id=snd0 "
                          "-device virtio-sound-pci,id=audioin,"
                          "audiodev=snd0,addr=0x8,streams=1,"
                          "input-streams=1", driver);
    qts = s->qs->qts;
    s->dev = virtio_pci_new(s->qs->pcibus, &addr);
    g_assert_nonnull(s->dev);
    qvirtio_pci_device_enable(s->dev);
    qvirtio_start_device(&s->dev->vdev);
    qvirtio_set_features(&s->dev->vdev, qvirtio_get_features(&s->dev->vdev) &
                         (1ull << VIRTIO_F_VERSION_1));
    s->ctrl = qvirtqueue_setup(&s->dev->vdev, &s->qs->alloc,
                               VIRTIO_SND_VQ_CONTROL);
    s->rx = qvirtqueue_setup(&s->dev->vdev, &s->qs->alloc, VIRTIO_SND_VQ_RX);
    qvirtio_set_driver_ok(&s->dev->vdev);

    /* Periods, or a buffer, of no bytes are refused, and no more happens. */
    none.period_bytes = 0;
    g_assert_cmphex(snd_ask(s, &none, sizeof(none)), ==, VIRTIO_SND_S_BAD_MSG);
    none = params;
    none.buffer_bytes = 0;
    g_assert_cmphex(snd_ask(s, &none, sizeof(none)), ==, VIRTIO_SND_S_BAD_MSG);

    snd_ctrl(s, &params, sizeof(params));
    snd_pcm(s, VIRTIO_SND_R_PCM_PREPARE);
    s->start_ns = clock_ns(qts);
    snd_pcm(s, VIRTIO_SND_R_PCM_START);

    /*
     * Each buffer is one chain, made once and posted again by its head
     * when it completes: the stream's id, its period of audio and its
     * status.
     */
    for (int i = 0; i < SND_BUFFERS; i++) {
        uint64_t xfer = guest_alloc(&s->qs->alloc,
                                    sizeof(struct virtio_snd_pcm_xfer));
        uint64_t status = guest_alloc(&s->qs->alloc,
                                      sizeof(struct virtio_snd_pcm_status));

        s->data[i] = guest_alloc(&s->qs->alloc, SND_PERIOD);
        qtest_memset(qts, s->data[i], 0xa5, SND_PERIOD);
        qtest_writel(qts, xfer, 0);
        s->head[i] = qvirtqueue_add(qts, s->rx, xfer,
                                    sizeof(struct virtio_snd_pcm_xfer),
                                    false, true);
        qvirtqueue_add(qts, s->rx, s->data[i], SND_PERIOD, true, true);
        qvirtqueue_add(qts, s->rx, status,
                       sizeof(struct virtio_snd_pcm_status), true, false);
        qvirtqueue_kick(qts, &s->dev->vdev, s->rx, s->head[i]);
    }
    s->silent = true;
}

/*
 * Advance the VM ms of virtual time, adding up what the completed buffers
 * captured and posting each again.
 */
static void snd_step(Snd *s, int64_t ms)
{
    QTestState *qts = s->qs->qts;

    for (int64_t t = 0; t < ms; t += STEP_MS) {
        uint32_t head, len;

        qtest_clock_step(qts, STEP_MS * SCALE_MS);
        while (qvirtqueue_get_buf(qts, s->rx, &head, &len)) {
            int i = 0;
            g_autofree uint8_t *data = g_malloc(SND_PERIOD);

            while (i < SND_BUFFERS && s->head[i] != head) {
                i++;
            }
            g_assert_cmpint(i, <, SND_BUFFERS);
            g_assert_cmpuint(len, ==, sizeof(struct virtio_snd_pcm_status) +
                             SND_PERIOD);
            qtest_memread(qts, s->data[i], data, SND_PERIOD);
            for (int b = 0; b < SND_PERIOD; b++) {
                s->silent &= data[b] == 0;
            }
            if (s->heard) {
                g_byte_array_append(s->heard, data, SND_PERIOD);
            }
            qtest_memset(qts, s->data[i], 0xa5, SND_PERIOD);
            s->total += SND_PERIOD;
            s->completed++;
            qvirtqueue_kick(qts, &s->dev->vdev, s->rx, head);
        }
    }
}

static void snd_end(Snd *s)
{
    qvirtqueue_cleanup(s->dev->vdev.bus, s->ctrl, &s->qs->alloc);
    qvirtqueue_cleanup(s->dev->vdev.bus, s->rx, &s->qs->alloc);
    qos_object_destroy((QOSGraphObject *)s->dev);
    qtest_shutdown(s->qs);
}

/*
 * The guest's capture buffers complete with silence at the stream's rate
 * once the grace has passed, and none before it.
 */
static void test_snd_capture(void)
{
    Snd s = { 0 };
    int64_t at_1900, at_2500, bound;

    if (!daemon_ensure(&pwd)) {
        g_test_skip("no pipewire binary on PATH");
        return;
    }
    snd_start(&s, "pipewire", VIRTIO_SND_PCM_FMT_S16);

    snd_step(&s, GRACE_MS - 100);
    at_1900 = s.completed;
    snd_step(&s, 600);
    at_2500 = s.total;
    snd_step(&s, 1500);
    /*
     * Silence comes at the rate from the grace's end, no faster
     * (audio_rate_get_bytes), and the resampler to the guest's rate can add
     * one frame (st_rate_flow); a buffer completes only once full.
     */
    bound = rate_bytes_ns(clock_ns(s.qs->qts) - s.start_ns -
                          GRACE_MS * SCALE_MS) + FRAME;
    g_printerr(TEST ": capture: %" PRId64 " buffers completed by 1.9 s, %"
               PRId64 " bytes from 2.5 to 4 s (%" PRId64 " at the rate), %"
               PRId64 " in all (at most %" PRId64 "), %s\n", at_1900,
               s.total - at_2500, rate_bytes(1500), s.total, bound,
               s.silent ? "all silence" : "NOT SILENCE");
    g_assert_cmpint(at_1900, ==, 0);
    g_assert_cmpint(s.total - at_2500, >=,
                    rate_bytes(1500) * 9 / 10 - SND_PERIOD);
    g_assert_cmpint(s.total - at_2500, <=,
                    rate_bytes(1500) * 11 / 10 + SND_PERIOD);
    g_assert_cmpint(s.total, <=, bound);
    g_assert_true(s.silent);

    snd_end(&s);
}

/*
 * A backend that opens no voice for the capture, as wav, which records
 * nothing: the guest's buffers complete with silence at the rate all the same.
 */
static void test_snd_no_host_voice(void)
{
    Snd s = { 0 };

    snd_start(&s, "wav", VIRTIO_SND_PCM_FMT_S16);
    snd_step(&s, 1000);
    g_printerr(TEST ": no host voice: %" PRId64 " bytes in 1 s (%" PRId64
               " at the rate), %s\n", s.total, rate_bytes(1000),
               s.silent ? "all silence" : "NOT SILENCE");
    g_assert_cmpint(s.total, >=, rate_bytes(1000) * 9 / 10 - SND_PERIOD);
    g_assert_cmpint(s.total, <=, rate_bytes(1000) * 11 / 10);
    g_assert_true(s.silent);

    snd_end(&s);
}

#ifdef CONFIG_AUDIO_ALSA
/*
 * A capture voice in the guest's own format gives it the host's samples as
 * they are, each channel its own. ALSA's file plugin reads them from a file,
 * as fast as they are asked for.
 */
static void test_snd_capture_samples(void)
{
    Snd s = { .heard = g_byte_array_new() };
    g_autofree char *dir = g_dir_make_tmp("qtest-capture-XXXXXX", NULL);
    g_autofree char *raw = g_build_filename(dir, "host.raw", NULL);
    g_autofree char *conf = g_build_filename(dir, "alsa.conf", NULL);
    g_autofree char *text = g_strdup_printf(
        "pcm.host {\n"
        "    type file\n"
        "    slave.pcm { type null }\n"
        "    file /dev/null\n"
        "    infile \"%s\"\n"
        "    format raw\n"
        "}\n", raw);
    const int frames = 20 * 48000;
    g_autofree float *host = g_new(float, 2 * frames);
    const float *heard;
    float worst = 0;
    int n;

    for (int i = 0; i < frames; i++) {
        /* Values over the whole of full scale, no two channels' alike. */
        host[2 * i] = (i * INT64_C(7919) % 65521 - 32760) / 32768.0f;
        host[2 * i + 1] = (i * INT64_C(104729) % 65521 - 32760) / 65536.0f;
    }
    g_assert_true(g_file_set_contents(raw, (char *)host,
                                      2 * frames * sizeof(*host), NULL));
    g_assert_true(g_file_set_contents(conf, text, -1, NULL));
    g_setenv("ALSA_CONFIG_PATH", conf, true);

    snd_start(&s, "alsa,in.dev=host,in.fixed-settings=off",
              VIRTIO_SND_PCM_FMT_FLOAT);
    snd_step(&s, 500);

    heard = (const float *)s.heard->data;
    n = s.heard->len / sizeof(*heard);
    g_assert_cmpint(n, >=, 2 * 48000 * 4 / 10);
    g_assert_cmpint(n, <=, 2 * frames);
    for (int i = 0; i < n; i++) {
        worst = MAX(worst, fabsf(heard[i] - host[i]));
    }
    g_printerr(TEST ": capture: %d frames, off the host's by %g at most\n",
               n / 2, worst);
    g_assert_cmpfloat(worst, <, 1e-6);

    snd_end(&s);
    g_unsetenv("ALSA_CONFIG_PATH");
    g_byte_array_unref(s.heard);
    g_assert_true(dir_remove(dir));
}
#endif

int main(int argc, char **argv)
{
    int ret;

    g_test_init(&argc, &argv, NULL);
    pw_bin = g_find_program_in_path("pipewire");
    if (!pw_bin) {
        g_printerr(TEST ": SKIPPED: no pipewire binary on PATH\n");
    }
    if (qtest_has_machine("q35")) {
        if (qtest_has_device("ich9-intel-hda") &&
            qtest_has_device("hda-output")) {
            qtest_add_func("/audio-pipewire/hda-output/playback",
                           test_hda_playback);
            qtest_add_func("/audio-pipewire/hda-output/playback-again",
                           test_hda_playback_again);
            qtest_add_func("/audio-pipewire/hda-output/no-answer",
                           test_hda_no_answer);
            qtest_add_func("/audio-pipewire/hda-output/daemon-again",
                           test_hda_daemon_again);
            qtest_add_func("/audio-pipewire/hda-output/no-output",
                           test_no_output);
        }
        if (qtest_has_device("virtio-sound-pci")) {
            qtest_add_func("/audio-pipewire/virtio-sound/capture",
                           test_snd_capture);
            qtest_add_func("/audio-pipewire/virtio-sound/no-host-voice",
                           test_snd_no_host_voice);
#ifdef CONFIG_AUDIO_ALSA
            qtest_add_func("/audio-pipewire/virtio-sound/capture-samples",
                           test_snd_capture_samples);
#endif
        }
    }
    ret = g_test_run();
    daemon_stop(&pwd);
    daemon_stop(&pwd_closed);
    daemon_stop(&pwd_again);
    daemon_stop(&pwd_sink);
    daemon_stop(&pwd_dummy);
    return ret;
}

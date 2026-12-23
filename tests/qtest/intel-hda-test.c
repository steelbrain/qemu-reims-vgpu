/*
 * QTest testcase for Intel HDA
 *
 * Copyright (c) 2014 SUSE LINUX Products GmbH
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "libqtest-single.h"
#include "qemu/bswap.h"
#include "qobject/qdict.h"
#include <glib/gstdio.h>

#define HDA_ID "hda0"
#define AUDIODEV " -audiodev driver=none,id=audio0 "
#define AUDIODEV_REF "audiodev=audio0"
#define CODEC_DEVICES " -device hda-output,bus=" HDA_ID ".0," AUDIODEV_REF \
                      " -device hda-micro,bus=" HDA_ID ".0," AUDIODEV_REF \
                      " -device hda-duplex,bus=" HDA_ID ".0," AUDIODEV_REF

/* Tests only initialization so far. TODO: Replace with functional tests */
static void ich6_test(void)
{
    qtest_start(AUDIODEV "-machine pc -device intel-hda,id=" HDA_ID CODEC_DEVICES);
    qtest_end();
}

static void ich9_test(void)
{
    qtest_start("-machine q35"
                AUDIODEV
                "-device ich9-intel-hda,bus=pcie.0,addr=1b.0,id="
                HDA_ID CODEC_DEVICES);
    qtest_end();
}

/*
 * https://gitlab.com/qemu-project/qemu/-/issues/542
 * Used to trigger:
 *  AddressSanitizer: stack-overflow
 */
static void test_issue542_ich6(void)
{
    QTestState *s;

    s = qtest_init("-nographic -nodefaults -M pc-q35-6.2 "
                   AUDIODEV
                   "-device intel-hda,id=" HDA_ID CODEC_DEVICES);

    qtest_outl(s, 0xcf8, 0x80000804);
    qtest_outw(s, 0xcfc, 0x06);
    qtest_bufwrite(s, 0xff0d060f, "\x03", 1);
    qtest_bufwrite(s, 0x0, "\x12", 1);
    qtest_bufwrite(s, 0x2, "\x2a", 1);
    qtest_writeb(s, 0x0, 0x12);
    qtest_writeb(s, 0x2, 0x2a);
    qtest_outl(s, 0xcf8, 0x80000811);
    qtest_outl(s, 0xcfc, 0x006a4400);
    qtest_bufwrite(s, 0x6a44005a, "\x01", 1);
    qtest_bufwrite(s, 0x6a44005c, "\x02", 1);
    qtest_bufwrite(s, 0x6a442050, "\x00\x00\x44\x6a", 4);
    qtest_bufwrite(s, 0x6a44204a, "\x01", 1);
    qtest_bufwrite(s, 0x6a44204c, "\x02", 1);
    qtest_bufwrite(s, 0x6a44005c, "\x02", 1);
    qtest_bufwrite(s, 0x6a442050, "\x00\x00\x44\x6a", 4);
    qtest_bufwrite(s, 0x6a44204a, "\x01", 1);
    qtest_bufwrite(s, 0x6a44204c, "\x02", 1);
    qtest_quit(s);
}

/* The controller's registers, where the test maps them, and its guest memory */
#define HDA_BAR         0xe0000000
#define HDA_GCTL        (HDA_BAR + 0x08)
#define HDA_ICW         (HDA_BAR + 0x60)
#define HDA_ICS         (HDA_BAR + 0x68)
#define HDA_IN0         (HDA_BAR + 0x80)
#define HDA_OUT0        (HDA_BAR + 0x100)
#define SD_CTL          0x00
#define SD_LPIB         0x04
#define SD_CBL          0x08
#define SD_LVI          0x0c
#define SD_BDLPL        0x18
#define BDL_ADDR        0x100000
#define BUF_ADDR        0x200000
#define BUF_LEN         0x40000

#define HDA_DAC         2
#define HDA_ADC         4
/* 16-bit stereo at 48 kHz, 192000 bytes a second, and at 44.1 kHz */
#define HDA_FMT_48K     0x0011
#define BYTES_PER_SEC   192000
#define HDA_FMT_44K     0x4011
/* The verb that sets both sides of an output's amplifier, and its steps */
#define HDA_SET_AMP     0x300
#define AMP_OUT_BOTH    0xb000
#define AMP_MUTE        0x80
#define AMP_STEPS       74

static void hda_verb(QTestState *s, unsigned nid, unsigned verb, unsigned arg)
{
    qtest_writel(s, HDA_ICW, nid << 20 | verb << 8 | arg);
    qtest_writew(s, HDA_ICS, 1);
}

/* QEMU with the codec on audiodev, and the controller out of its reset */
static QTestState *hda_init(const char *codec, const char *audiodev)
{
    QTestState *s = qtest_initf("-nodefaults -M q35 -audiodev %s "
                                "-device ich9-intel-hda,bus=pcie.0,addr=1b.0,"
                                "id=" HDA_ID " -device %s,bus=" HDA_ID
                                ".0,cad=0," AUDIODEV_REF, audiodev, codec);

    qtest_outl(s, 0xcf8, 0x8000d810);
    qtest_outl(s, 0xcfc, HDA_BAR);
    qtest_outl(s, 0xcf8, 0x8000d804);
    qtest_outw(s, 0xcfc, 0x06);
    qtest_writel(s, HDA_GCTL, 1);

    return s;
}

/* Runs the stream at sd over the two buffers at BUF_ADDR */
static void hda_start(QTestState *s, uint64_t sd, unsigned nid, unsigned fmt)
{
    int i;

    for (i = 0; i < 2; i++) {
        qtest_writeq(s, BDL_ADDR + i * 16, BUF_ADDR + i * BUF_LEN);
        qtest_writel(s, BDL_ADDR + i * 16 + 8, BUF_LEN);
        qtest_writel(s, BDL_ADDR + i * 16 + 12, 0);
    }
    qtest_writel(s, sd + SD_CBL, 2 * BUF_LEN);
    qtest_writew(s, sd + SD_LVI, 1);
    qtest_writel(s, sd + SD_BDLPL, BDL_ADDR);

    hda_verb(s, nid, 0x200, fmt);
    hda_verb(s, nid, 0x706, 1 << 4);
    qtest_writel(s, sd + SD_CTL, 1 << 20 | 2);
}

static void hda_step_ms(QTestState *s, int ms)
{
    while (ms--) {
        qtest_clock_step(s, 1000000);
    }
}

/* Bytes the stream at sd moves in a second of the guest's clock */
static uint32_t hda_run_second(QTestState *s, uint64_t sd, unsigned nid,
                               unsigned fmt)
{
    uint32_t moved;

    hda_start(s, sd, nid, fmt);
    hda_step_ms(s, 1000);
    moved = qtest_readl(s, sd + SD_LPIB);
    qtest_writel(s, sd + SD_CTL, 1 << 20);

    return moved;
}

/*
 * The host's sound device doesn't open: here a file in a directory that isn't
 * there, on a backend that records nothing. The codec's streams run on at
 * their rate, playing to nothing and recording silence, and a guest that waits
 * for the end of a sound gets there. The device is tried again at the next.
 */
static void test_no_host_voice(void)
{
    g_autofree char *dir = g_dir_make_tmp("intel-hda-test-XXXXXX", NULL);
    g_autofree char *sub = g_build_filename(dir, "sub", NULL);
    g_autofree char *wav = g_build_filename(sub, "out.wav", NULL);
    g_autofree char *opts = g_strdup_printf("wav,id=audio0,path=%s", wav);
    g_autofree uint8_t *rec = g_malloc(BUF_LEN);
    uint32_t moved, i;
    QTestState *s;

    s = hda_init("hda-duplex", opts);

    moved = hda_run_second(s, HDA_OUT0, HDA_DAC, HDA_FMT_48K);
    g_assert_cmpuint(moved, >, BYTES_PER_SEC * 95 / 100);
    g_assert_cmpuint(moved, <, BYTES_PER_SEC * 105 / 100);
    g_assert_false(g_file_test(wav, G_FILE_TEST_EXISTS));

    qtest_memset(s, BUF_ADDR, 0xff, BUF_LEN);
    moved = hda_run_second(s, HDA_IN0, HDA_ADC, HDA_FMT_48K);
    g_assert_cmpuint(moved, >, BYTES_PER_SEC * 95 / 100);
    g_assert_cmpuint(moved, <, BYTES_PER_SEC * 105 / 100);
    qtest_memread(s, BUF_ADDR, rec, BUF_LEN);
    for (i = 0; i < moved; i++) {
        g_assert_cmpuint(rec[i], ==, 0);
    }

    g_assert_cmpint(g_mkdir(sub, 0700), ==, 0);
    moved = hda_run_second(s, HDA_OUT0, HDA_DAC, HDA_FMT_48K);
    g_assert_cmpuint(moved, >, BYTES_PER_SEC * 95 / 100);
    g_assert_true(g_file_test(wav, G_FILE_TEST_EXISTS));

    qtest_quit(s);
    unlink(wav);
    rmdir(sub);
    rmdir(dir);
}

/*
 * The volume, or the mute, a guest set before a stream's format holds in it,
 * where the host's voice opens anew for the format and where it doesn't.
 */
static void test_volume_before_format(const void *fixed_settings)
{
    g_autofree char *dir = g_dir_make_tmp("intel-hda-test-XXXXXX", NULL);
    g_autofree char *wav = g_build_filename(dir, "out.wav", NULL);
    g_autofree char *opts = g_strdup_printf(
        "wav,id=audio0,path=%s,out.fixed-settings=%s", wav,
        (const char *)fixed_settings);
    const int half = AMP_STEPS / 2, sample = 0x4040;
    int mute;

    for (mute = 0; mute < 2; mute++) {
        g_autofree char *file = NULL;
        QTestState *s = hda_init("hda-output", opts);
        int want = mute ? 0 : sample * half / AMP_STEPS;
        int16_t got;
        gsize len;

        qtest_memset(s, BUF_ADDR, sample & 0xff, 2 * BUF_LEN);
        hda_verb(s, HDA_DAC, HDA_SET_AMP,
                 AMP_OUT_BOTH | (mute ? AMP_MUTE | AMP_STEPS : half));
        hda_run_second(s, HDA_OUT0, HDA_DAC, HDA_FMT_44K);
        qtest_quit(s);

        g_assert_true(g_file_get_contents(wav, &file, &len, NULL));
        g_assert_cmpuint(len, >, BYTES_PER_SEC / 2);
        memcpy(&got, file + len / 8 * 4, sizeof(got));
        got = le16_to_cpu(got);
        g_assert_cmpint(got, >=, want - sample / 100);
        g_assert_cmpint(got, <=, want + (mute ? 0 : sample / 100));
    }

    unlink(wav);
    rmdir(dir);
}

/* At the WAV file's own rate, so that it holds the samples as they were */
#define AHEAD_BYTES_PER_SEC 176400

/* The codec with ahead-ms, its sound to the file at wav */
static QTestState *hda_init_ahead(const char *wav, const char *more)
{
    g_autofree char *opts = g_strdup_printf(
        "wav,id=audio0,path=%s,out.fixed-settings=off%s", wav, more);

    return hda_init("hda-output,ahead-ms=2000", opts);
}

/* A sound that rises by one each 16 bytes */
static void hda_write_ramp(QTestState *s)
{
    g_autofree int16_t *sound = g_malloc(2 * BUF_LEN);
    int i;

    for (i = 0; i < BUF_LEN; i++) {
        sound[i] = cpu_to_le16(i / 8);
    }
    qtest_memwrite(s, BUF_ADDR, sound, 2 * BUF_LEN);
}

/*
 * The file at wav holds the ramp whole and in order: from the byte first of
 * the sound up to the byte end, begun anew as often as again says, and then
 * silence.
 */
static void hda_check_ramp(const char *wav, uint32_t first, uint32_t end,
                           int again)
{
    g_autofree char *file = NULL;
    int16_t got, last = 0;
    gsize len;
    size_t i;

    g_assert_true(g_file_get_contents(wav, &file, &len, NULL));
    while (len > 44 && !file[len - 1]) {
        len--;
    }
    len = ROUND_UP(len, sizeof(got));
    for (i = 44; i < len; i += sizeof(got)) {
        memcpy(&got, file + i, sizeof(got));
        got = le16_to_cpu(got);
        if (first && got) {
            g_assert_cmpint(got, >=, first / 16 - 2);
            g_assert_cmpint(got, <=, first / 16 + 2);
            first = 0;
        } else if (again && got < last) {
            g_assert_cmpint(got, <=, 2);
            again--;
        } else {
            g_assert_cmpint(got, >=, last);
            g_assert_cmpint(got, <=, last + 2);
        }
        last = got;
    }
    g_assert_cmpint(again, ==, 0);
    g_assert_cmpint(last, >=, end / 16 - 2);
    g_assert_cmpint(last, <=, end / 16 + 2);
}

/*
 * With ahead-ms, an output takes that much of the guest's sound in a fraction
 * of its length, and plays it to its end once the guest has stopped the stream.
 */
static void test_ahead(void)
{
    g_autofree char *dir = g_dir_make_tmp("intel-hda-test-XXXXXX", NULL);
    g_autofree char *wav = g_build_filename(dir, "out.wav", NULL);
    QTestState *s = hda_init_ahead(wav, "");
    uint32_t moved;

    hda_write_ramp(s);
    hda_start(s, HDA_OUT0, HDA_DAC, HDA_FMT_44K);
    hda_step_ms(s, 200);
    moved = qtest_readl(s, HDA_OUT0 + SD_LPIB);
    qtest_writel(s, HDA_OUT0 + SD_CTL, 1 << 20);
    g_assert_cmpuint(moved, >=, 2 * AHEAD_BYTES_PER_SEC);
    g_assert_cmpuint(moved, <, 2 * AHEAD_BYTES_PER_SEC * 12 / 10);
    hda_step_ms(s, 2500);
    qtest_quit(s);

    hda_check_ramp(wav, 0, moved, 0);
    unlink(wav);
    rmdir(dir);
}

/*
 * The guest stops the stream in the middle of its sound, or resets the codec
 * with the controller: its position stands still, or is back at zero, and what
 * the codec had taken by then plays to its end. A sound that starts before
 * that takes its place.
 */
static void test_ahead_cut_short(void)
{
    enum { STOP, RESET, RESET_AND_START, CASES };
    int how;

    for (how = STOP; how < CASES; how++) {
        g_autofree char *dir = g_dir_make_tmp("intel-hda-test-XXXXXX", NULL);
        g_autofree char *wav = g_build_filename(dir, "out.wav", NULL);
        QTestState *s = hda_init_ahead(wav, "");
        uint32_t moved, after;

        hda_write_ramp(s);
        hda_start(s, HDA_OUT0, HDA_DAC, HDA_FMT_44K);
        hda_step_ms(s, 20);
        moved = qtest_readl(s, HDA_OUT0 + SD_LPIB);
        g_assert_cmpuint(moved, >, AHEAD_BYTES_PER_SEC / 5);
        g_assert_cmpuint(moved, <, AHEAD_BYTES_PER_SEC / 2);

        if (how == STOP) {
            qtest_writel(s, HDA_OUT0 + SD_CTL, 1 << 20);
        } else {
            qtest_writel(s, HDA_GCTL, 0);
            qtest_writel(s, HDA_GCTL, 1);
        }
        hda_step_ms(s, 50);
        after = qtest_readl(s, HDA_OUT0 + SD_LPIB);
        g_assert_cmpuint(after, ==, how == STOP ? moved : 0);
        if (how == RESET_AND_START) {
            hda_start(s, HDA_OUT0, HDA_DAC, HDA_FMT_44K);
            hda_step_ms(s, 20);
            moved = qtest_readl(s, HDA_OUT0 + SD_LPIB);
            g_assert_cmpuint(moved, >, AHEAD_BYTES_PER_SEC / 5);
            qtest_writel(s, HDA_OUT0 + SD_CTL, 1 << 20);
        }
        hda_step_ms(s, 1000);
        qtest_quit(s);

        hda_check_ramp(wav, 0, moved, how == RESET_AND_START);
        unlink(wav);
        rmdir(dir);
    }
}

/*
 * A VM saved while the codec holds sound loads: a stream the guest still runs
 * goes on from its position, and one it had stopped stays so. What was held
 * at the save is not played.
 */
static void test_ahead_saved(const void *running)
{
    g_autofree char *dir = g_dir_make_tmp("intel-hda-test-XXXXXX", NULL);
    g_autofree char *wav = g_build_filename(dir, "out.wav", NULL);
    g_autofree char *wav2 = g_build_filename(dir, "out2.wav", NULL);
    g_autofree char *state = g_build_filename(dir, "state", NULL);
    g_autofree char *uri = g_strdup_printf("file:%s", state);
    g_autofree char *file = NULL;
    QTestState *s = hda_init_ahead(wav, "");
    uint32_t moved, after;
    gsize len;

    hda_write_ramp(s);
    hda_start(s, HDA_OUT0, HDA_DAC, HDA_FMT_44K);
    hda_step_ms(s, 50);
    if (!running) {
        qtest_writel(s, HDA_OUT0 + SD_CTL, 1 << 20);
    }
    moved = qtest_readl(s, HDA_OUT0 + SD_LPIB);
    g_assert_cmpuint(moved, >, AHEAD_BYTES_PER_SEC / 2);
    qtest_qmp_assert_success(s, "{ 'execute': 'migrate',"
                                "  'arguments': { 'uri': %s } }", uri);
    qtest_qmp_eventwait(s, "STOP");
    for (;;) {
        QDict *rsp = qtest_qmp_assert_success_ref(
            s, "{ 'execute': 'query-migrate' }");
        bool done = !strcmp(qdict_get_str(rsp, "status"), "completed");

        g_assert_cmpstr(qdict_get_str(rsp, "status"), !=, "failed");
        qobject_unref(rsp);
        if (done) {
            break;
        }
        g_usleep(1000);
    }
    qtest_quit(s);

    s = hda_init_ahead(wav2, " -incoming defer");
    qtest_qmp_assert_success(s, "{ 'execute': 'migrate-incoming',"
                                "  'arguments': { 'uri': %s } }", uri);
    qtest_qmp_eventwait(s, "RESUME");
    g_assert_cmpuint(qtest_readl(s, HDA_OUT0 + SD_LPIB), ==, moved);
    hda_step_ms(s, 50);
    after = qtest_readl(s, HDA_OUT0 + SD_LPIB);
    if (running) {
        g_assert_cmpuint(after, >, moved + AHEAD_BYTES_PER_SEC / 2);
        qtest_writel(s, HDA_OUT0 + SD_CTL, 1 << 20);
    } else {
        g_assert_cmpuint(after, ==, moved);
    }
    hda_step_ms(s, 1500);
    qtest_quit(s);

    if (running) {
        hda_check_ramp(wav2, moved, after, 0);
    } else if (g_file_get_contents(wav2, &file, &len, NULL)) {
        g_assert_cmpuint(len, <=, 44);
    }
    unlink(wav);
    unlink(wav2);
    unlink(state);
    rmdir(dir);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    if (qtest_has_machine("pc")) {
        qtest_add_func("/intel-hda/ich6", ich6_test);
    }
    if (qtest_has_machine("q35")) {
        qtest_add_func("/intel-hda/ich9", ich9_test);
        qtest_add_func("/intel-hda/no-host-voice", test_no_host_voice);
        qtest_add_data_func("/intel-hda/volume-before-format/new-voice", "off",
                            test_volume_before_format);
        qtest_add_data_func("/intel-hda/volume-before-format/same-voice", "on",
                            test_volume_before_format);
        qtest_add_func("/intel-hda/ahead/whole", test_ahead);
        qtest_add_func("/intel-hda/ahead/cut-short", test_ahead_cut_short);
        qtest_add_data_func("/intel-hda/ahead/saved-running", "yes",
                            test_ahead_saved);
        qtest_add_data_func("/intel-hda/ahead/saved-stopped", NULL,
                            test_ahead_saved);
        qtest_add_func("/intel-hda/fuzz/issue542", test_issue542_ich6);
    }
    return g_test_run();
}

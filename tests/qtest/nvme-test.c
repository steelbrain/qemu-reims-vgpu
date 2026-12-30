/*
 * QTest testcase for NVMe
 *
 * Copyright (c) 2014 SUSE LINUX Products GmbH
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include <glib/gstdio.h>
#include "qemu/bswap.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "libqtest.h"
#include "libqtest-single.h"
#include "qobject/qdict.h"
#include "qobject/qlist.h"
#include "libqos/qgraph.h"
#include "libqos/pci.h"
#include "block/nvme.h"
#include "read-ahead-starts.h"

typedef struct QNvme QNvme;

struct QNvme {
    QOSGraphObject obj;
    QPCIDevice dev;
};

static void *nvme_get_driver(void *obj, const char *interface)
{
    QNvme *nvme = obj;

    if (!g_strcmp0(interface, "pci-device")) {
        return &nvme->dev;
    }

    fprintf(stderr, "%s not present in nvme\n", interface);
    g_assert_not_reached();
}

static void *nvme_create(void *pci_bus, QGuestAllocator *alloc, void *addr)
{
    QNvme *nvme = g_new0(QNvme, 1);
    QPCIBus *bus = pci_bus;

    qpci_device_init(&nvme->dev, bus, addr);
    nvme->obj.get_driver = nvme_get_driver;

    return &nvme->obj;
}

/* This used to cause a NULL pointer dereference.  */
static void nvmetest_oob_cmb_test(void *obj, void *data, QGuestAllocator *alloc)
{
    const int cmb_bar_size = 2 * MiB;
    QNvme *nvme = obj;
    QPCIDevice *pdev = &nvme->dev;
    QPCIBar bar;

    qpci_device_enable(pdev);
    bar = qpci_iomap(pdev, 2, NULL);

    qpci_io_writel(pdev, bar, 0, 0xccbbaa99);
    g_assert_cmpint(qpci_io_readb(pdev, bar, 0), ==, 0x99);
    g_assert_cmpint(qpci_io_readw(pdev, bar, 0), ==, 0xaa99);

    /* Test partially out-of-bounds accesses.  */
    qpci_io_writel(pdev, bar, cmb_bar_size - 1, 0x44332211);
    g_assert_cmpint(qpci_io_readb(pdev, bar, cmb_bar_size - 1), ==, 0x11);
    g_assert_cmpint(qpci_io_readw(pdev, bar, cmb_bar_size - 1), !=, 0x2211);
    g_assert_cmpint(qpci_io_readl(pdev, bar, cmb_bar_size - 1), !=, 0x44332211);
}

static void nvmetest_reg_read_test(void *obj, void *data, QGuestAllocator *alloc)
{
    QNvme *nvme = obj;
    QPCIDevice *pdev = &nvme->dev;
    QPCIBar bar;
    uint32_t cap_lo, cap_hi;
    uint64_t cap;

    qpci_device_enable(pdev);
    bar = qpci_iomap(pdev, 0, NULL);

    cap_lo = qpci_io_readl(pdev, bar, 0x0);
    g_assert_cmpint(NVME_CAP_MQES(cap_lo), ==, 0x7ff);

    cap_hi = qpci_io_readl(pdev, bar, 0x4);
    g_assert_cmpint(NVME_CAP_MPSMAX((uint64_t)cap_hi << 32), ==, 0x4);

    cap = qpci_io_readq(pdev, bar, 0x0);
    g_assert_cmpint(NVME_CAP_MQES(cap), ==, 0x7ff);
    g_assert_cmpint(NVME_CAP_MPSMAX(cap), ==, 0x4);

    qpci_iounmap(pdev, bar);
}

static void nvmetest_pmr_reg_test(void *obj, void *data, QGuestAllocator *alloc)
{
    QNvme *nvme = obj;
    QPCIDevice *pdev = &nvme->dev;
    QPCIBar pmr_bar, nvme_bar;
    uint32_t pmrcap, pmrsts;

    qpci_device_enable(pdev);
    pmr_bar = qpci_iomap(pdev, 4, NULL);

    /* Without Enabling PMRCTL check bar enablemet */
    qpci_io_writel(pdev, pmr_bar, 0, 0xccbbaa99);
    g_assert_cmpint(qpci_io_readb(pdev, pmr_bar, 0), !=, 0x99);
    g_assert_cmpint(qpci_io_readw(pdev, pmr_bar, 0), !=, 0xaa99);

    /* Map NVMe Bar Register to Enable the Mem Region */
    nvme_bar = qpci_iomap(pdev, 0, NULL);

    pmrcap = qpci_io_readl(pdev, nvme_bar, 0xe00);
    g_assert_cmpint(NVME_PMRCAP_RDS(pmrcap), ==, 0x1);
    g_assert_cmpint(NVME_PMRCAP_WDS(pmrcap), ==, 0x1);
    g_assert_cmpint(NVME_PMRCAP_BIR(pmrcap), ==, 0x4);
    g_assert_cmpint(NVME_PMRCAP_PMRWBM(pmrcap), ==, 0x2);
    g_assert_cmpint(NVME_PMRCAP_CMSS(pmrcap), ==, 0x1);

    /* Enable PMRCTRL */
    qpci_io_writel(pdev, nvme_bar, 0xe04, 0x1);

    qpci_io_writel(pdev, pmr_bar, 0, 0x44332211);
    g_assert_cmpint(qpci_io_readb(pdev, pmr_bar, 0), ==, 0x11);
    g_assert_cmpint(qpci_io_readw(pdev, pmr_bar, 0), ==, 0x2211);
    g_assert_cmpint(qpci_io_readl(pdev, pmr_bar, 0), ==, 0x44332211);

    pmrsts = qpci_io_readl(pdev, nvme_bar, 0xe08);
    g_assert_cmpint(NVME_PMRSTS_NRDY(pmrsts), ==, 0x0);

    /* Disable PMRCTRL */
    qpci_io_writel(pdev, nvme_bar, 0xe04, 0x0);

    qpci_io_writel(pdev, pmr_bar, 0, 0x88776655);
    g_assert_cmpint(qpci_io_readb(pdev, pmr_bar, 0), !=, 0x55);
    g_assert_cmpint(qpci_io_readw(pdev, pmr_bar, 0), !=, 0x6655);
    g_assert_cmpint(qpci_io_readl(pdev, pmr_bar, 0), !=, 0x88776655);

    pmrsts = qpci_io_readl(pdev, nvme_bar, 0xe08);
    g_assert_cmpint(NVME_PMRSTS_NRDY(pmrsts), ==, 0x1);

    qpci_iounmap(pdev, nvme_bar);
    qpci_iounmap(pdev, pmr_bar);
}

typedef struct nvme_ctrl nvme_ctrl;

typedef struct nvme_queue {
    nvme_ctrl *ctrl;
    uint64_t doorbell;
    uint32_t size;
} nvme_queue;

typedef struct nvme_cq {
    nvme_queue common;
    uint64_t phys_cqe; /* NvmeCqe* */
    uint16_t head;
    uint8_t phase;
} nvme_cq;

typedef struct nvme_sq {
    nvme_queue common;
    uint64_t phys_sqe; /* NvmeCmd* */
    nvme_cq *cq;
    uint16_t head;
    uint16_t tail;
} nvme_sq;

struct nvme_ctrl {
    QGuestAllocator *alloc;
    QPCIDevice *pdev;
    QPCIBar bar;

    uint32_t db_stride;

    nvme_sq admin_sq;
    nvme_cq admin_cq;
};

#define PHYS_ADDR_OF_FIELD(T, base_phys_addr, field) \
    ((uint64_t)&((T *)(base_phys_addr))->field)

#define PHYS_ADDR_OF(T, base_phys_addr, accessor) \
    ((uint64_t)&((T *)(base_phys_addr))accessor)

static void nvme_init_queue_common(nvme_ctrl *ctrl, nvme_queue *q,
                                   uint16_t db_idx, uint32_t size)
{
    q->ctrl = ctrl;
    q->doorbell = (sizeof(NvmeBar) + db_idx * ctrl->db_stride);
    g_test_message(" q %p db_idx %u doorbell 0x%" PRIx64, q, db_idx, q->doorbell);
    q->size = size;
}

static void nvme_init_sq(nvme_ctrl *ctrl, nvme_sq *sq, uint16_t db_idx,
                         uint32_t size, nvme_cq *cq)
{
    nvme_init_queue_common(ctrl, &sq->common, db_idx, size);

    sq->phys_sqe = guest_alloc(ctrl->alloc, sizeof(NvmeCmd) * size);
    g_assert(sq->phys_sqe);

    g_test_message("sq %p db_idx %u sqe 0x%" PRIx64, sq, db_idx, sq->phys_sqe);
    sq->cq = cq;
    sq->head = 0;
    sq->tail = 0;
}

static void nvme_init_cq(nvme_ctrl *ctrl, nvme_cq *cq, uint16_t db_idx,
                         uint32_t size)
{
    nvme_init_queue_common(ctrl, &cq->common, db_idx, size);

    cq->phys_cqe = guest_alloc(ctrl->alloc, sizeof(NvmeCqe) * size);
    g_assert(cq->phys_cqe);
    /*
     * A driver clears the entries' phase tags first. A test with the command
     * line of the one before it runs on that one's QEMU, reset, whose memory
     * still holds its answers.
     */
    qtest_memset(ctrl->pdev->bus->qts, cq->phys_cqe, 0, sizeof(NvmeCqe) * size);

    g_test_message("cq %p db_idx %u cqe 0x%" PRIx64, cq, db_idx, cq->phys_cqe);
    cq->head = 0;
    cq->phase = 1;
}

static int nvme_cqe_pending(nvme_cq *cq)
{
    uint16_t status;

    qtest_memread(cq->common.ctrl->pdev->bus->qts,
                  PHYS_ADDR_OF(NvmeCqe, cq->phys_cqe, [cq->head].status),
                  &status, sizeof(status));
    return (le16_to_cpu(status) & 1) == cq->phase;
}

static int nvme_is_cqe_success(NvmeCqe *cqe)
{
    return (le16_to_cpu(cqe->status) >> 1) == NVME_SUCCESS;
}

static NvmeCqe nvme_handle_cqe(nvme_sq *sq)
{
    nvme_cq *cq = sq->cq;
    uint64_t phys_cqe = PHYS_ADDR_OF(
                            NvmeCqe, cq->phys_cqe, [cq->head]); /* NvmeCqe* */
    NvmeCqe cqe;
    uint16_t cq_next_head;

    g_assert(nvme_cqe_pending(cq));

    qtest_memread(sq->common.ctrl->pdev->bus->qts, phys_cqe, &cqe, sizeof(cqe));

    cq_next_head = (cq->head + 1) % cq->common.size;
    g_test_message("cq %p head %u -> %u", cq, cq->head, cq_next_head);
    if (cq_next_head < cq->head) {
        cq->phase ^= 1;
    }
    cq->head = cq_next_head;

    if (le16_to_cpu(cqe.sq_head) != sq->head) {
        sq->head = le16_to_cpu(cqe.sq_head);
        g_test_message("sq %p head = %u", sq, sq->head);
    }

    qpci_io_writel(cq->common.ctrl->pdev, cq->common.ctrl->bar,
                   cq->common.doorbell, cq->head);

    return cqe;
}

static NvmeCqe nvme_wait(nvme_sq *sq)
{
    int i;
    bool ready = false;

    for (i = 0; i < 10; i++) {
        if (nvme_cqe_pending(sq->cq)) {
            ready = true;
            break;
        }

        g_usleep(1000);
    }

    g_assert(ready);

    return nvme_handle_cqe(sq);
}

static uint64_t nvme_get_next_sqe(nvme_sq *sq, uint8_t opcode,
                                  uint16_t cid, uint64_t prp1)
{
    uint64_t phys_sqe = PHYS_ADDR_OF(NvmeCmd, sq->phys_sqe, [sq->tail]);

    if (((sq->tail + 1) % sq->common.size) == sq->head) {
        /* no space in SQ */
        g_test_message("%s head %d tail %d", __func__, sq->head, sq->tail);
        g_assert_not_reached();
        return 0;
    }

    qtest_memset(sq->common.ctrl->pdev->bus->qts,
                 phys_sqe, 0, sizeof(NvmeCmd));

    #define GUEST_MEM_WRITE(phys_addr, val) \
        qtest_memwrite(sq->common.ctrl->pdev->bus->qts, phys_addr, &val, sizeof(val))

    GUEST_MEM_WRITE(PHYS_ADDR_OF_FIELD(NvmeCmd, phys_sqe, opcode), opcode);
    cid = cpu_to_le16(cid);
    GUEST_MEM_WRITE(PHYS_ADDR_OF_FIELD(NvmeCmd, phys_sqe, cid), cid);
    prp1 = cpu_to_le64(prp1);
    GUEST_MEM_WRITE(PHYS_ADDR_OF_FIELD(NvmeCmd, phys_sqe, dptr.prp1), prp1);

    #undef GUEST_MEM_WRITE

    g_test_message("sq %p next_sqe %u sqe 0x%" PRIx64, sq, sq->tail, phys_sqe);
    return phys_sqe;
}

static void nvme_commit_sqe(nvme_sq *sq)
{
    g_test_message("sq %p commit sqe tail %u", sq, sq->tail);
    sq->tail = (sq->tail + 1) % sq->common.size;
    qpci_io_writel(sq->common.ctrl->pdev, sq->common.ctrl->bar,
                   sq->common.doorbell, sq->tail);
}

static uint64_t nvme_admin_identify_ctrl(nvme_ctrl *ctrl,
                                         uint16_t cid, bool no_wait)
{
    uint64_t phys_cmd_identify; /* NvmeCmd* */
    uint64_t phys_identify; /* NvmeIdCtrl* */
    NvmeCqe cqe;

    g_test_message("sending req cid %u no_wait %d", cid, no_wait);

    phys_identify = guest_alloc(ctrl->alloc, sizeof(NvmeIdCtrl));
    g_assert(phys_identify);

    phys_cmd_identify = nvme_get_next_sqe(&ctrl->admin_sq,
                                          NVME_ADM_CMD_IDENTIFY, cid,
                                          phys_identify);
    g_assert(phys_cmd_identify);

    #define GUEST_MEM_WRITE(fn, phys_addr, val) \
        fn(ctrl->pdev->bus->qts, phys_addr, (val))

    GUEST_MEM_WRITE(qtest_writel,
                    PHYS_ADDR_OF_FIELD(NvmeCmd, phys_cmd_identify, nsid), 0);
    GUEST_MEM_WRITE(qtest_writeb,
                    PHYS_ADDR_OF_FIELD(NvmeIdentify, phys_cmd_identify, cns),
                    NVME_ID_CNS_CTRL);

    #undef GUEST_MEM_WRITE

    nvme_commit_sqe(&ctrl->admin_sq);

    if (no_wait) {
        return phys_identify;
    }

    cqe = nvme_wait(&ctrl->admin_sq);
    g_assert(nvme_is_cqe_success(&cqe));
    g_assert(le16_to_cpu(cqe.cid) == cid);

    return phys_identify;
}

static void nvme_wait_ready(nvme_ctrl *ctrl, int val)
{
    int i;

    for (i = 0; i < 10; i++) {
        uint32_t csts = qpci_io_readl(ctrl->pdev, ctrl->bar, NVME_REG_CSTS);
        g_test_message("%s: csts %x", __func__, csts);

        if (NVME_CSTS_RDY(csts) == val) {
            return;
        }

        g_usleep(1000);
    }

    g_assert_not_reached();
}

static void test_migrate_setup_nvme_ctrl(nvme_ctrl *ctrl)
{
    uint64_t cap;

    /* disable controller */
    qpci_io_writel(ctrl->pdev, ctrl->bar, NVME_REG_CC, 0);
    nvme_wait_ready(ctrl, 0);

    cap = qpci_io_readq(ctrl->pdev, ctrl->bar, NVME_REG_CAP);
    ctrl->db_stride = 4 << NVME_CAP_DSTRD(cap);

    nvme_init_cq(ctrl, &ctrl->admin_cq, 1, 2 /* CQEs num */);
    nvme_init_sq(ctrl, &ctrl->admin_sq, 0, 4 /* SQEs num */, &ctrl->admin_cq);

    qpci_io_writel(ctrl->pdev, ctrl->bar, NVME_REG_AQA,
        ((ctrl->admin_cq.common.size - 1) << AQA_ACQS_SHIFT) |
        ((ctrl->admin_sq.common.size - 1) << AQA_ASQS_SHIFT)
    );

    qpci_io_writeq(ctrl->pdev, ctrl->bar,
                   NVME_REG_ASQ, (uint64_t)ctrl->admin_sq.phys_sqe);
    qpci_io_writeq(ctrl->pdev, ctrl->bar,
                   NVME_REG_ACQ, (uint64_t)ctrl->admin_cq.phys_cqe);

    /* enable controller */
    {
        uint32_t cc = 0;
        NVME_SET_CC_EN(cc, 1);
        qpci_io_writel(ctrl->pdev, ctrl->bar, NVME_REG_CC, cc);
    }

    nvme_wait_ready(ctrl, 1);
}

typedef struct test_migrate_req {
    uint16_t cid;
    bool handle_cqe;
    uint64_t phys_identify; /* NvmeIdCtrl* */
} test_migrate_req;

static void test_migrate_send_nvme_reqs(nvme_ctrl *ctrl, test_migrate_req *reqs,
                                        int num)
{
    int i;

    for (i = 0; i < num; i++) {
        reqs[i].phys_identify = nvme_admin_identify_ctrl(ctrl, reqs[i].cid,
                                                         !reqs[i].handle_cqe);
        g_assert(reqs[i].phys_identify);

        if (reqs[i].handle_cqe) {
            guest_free(ctrl->alloc, reqs[i].phys_identify);
        }
    }
}

static void test_migrate_check_nvme(nvme_ctrl *ctrl,
                                    test_migrate_req *reqs, int num)
{
    int i;

    for (i = 0; i < num; i++) {
        NvmeCqe cqe;

        if (reqs[i].handle_cqe) {
            continue;
        }

        cqe = nvme_wait(&ctrl->admin_sq);
        g_assert(nvme_is_cqe_success(&cqe));

        g_assert_cmpint(le16_to_cpu(cqe.cid), ==, reqs[i].cid);

        #define GUEST_MEM_READB(phys_addr) \
                    qtest_readb(ctrl->pdev->bus->qts, (phys_addr))

        g_assert_cmpint(GUEST_MEM_READB(
            PHYS_ADDR_OF_FIELD(NvmeIdCtrl, reqs[i].phys_identify, ieee[0])),
            ==, 0x0);
        g_assert_cmpint(GUEST_MEM_READB(
            PHYS_ADDR_OF_FIELD(NvmeIdCtrl, reqs[i].phys_identify, ieee[1])),
            ==, 0x54);
        g_assert_cmpint(GUEST_MEM_READB(
            PHYS_ADDR_OF_FIELD(NvmeIdCtrl, reqs[i].phys_identify, ieee[2])),
            ==, 0x52);

        #undef GUEST_MEM_READB

        guest_free(ctrl->alloc, reqs[i].phys_identify);
    }
}

static void test_migrate(void *obj, void *data, QGuestAllocator *alloc)
{
    g_autofree gchar *tmpfs = NULL;
    GError *err = NULL;
    g_autofree gchar *mig_path = NULL;
    g_autofree gchar *uri = NULL;
    GString *dest_cmdline;
    QTestState *to;
    QDict *rsp;
    QNvme *nvme = obj;
    QPCIDevice *pdev = &nvme->dev;
    g_autofree nvme_ctrl *ctrl = NULL;
    test_migrate_req test_reqs[] = {
        { 123, true },
        { 456, false },
        { 300, false },
        { 333, false }
    };

    /* create temporary dir and prepare unix socket path for migration */
    tmpfs = g_dir_make_tmp("nvme-test-XXXXXX", &err);
    if (!tmpfs) {
        g_test_message("Can't create temporary directory in %s: %s",
                       g_get_tmp_dir(), err->message);
        g_error_free(err);
    }
    g_assert(tmpfs);

    mig_path = g_strdup_printf("%s/socket.mig", tmpfs);
    uri = g_strdup_printf("unix:%s", mig_path);

    /* enable NVMe PCI device */
    qpci_device_enable(pdev);

    ctrl = g_malloc0(sizeof(*ctrl));
    ctrl->alloc = alloc;
    ctrl->pdev = pdev;
    ctrl->bar = qpci_iomap(ctrl->pdev, 0, NULL);
    g_assert(pdev->bus->qts == global_qtest);

    test_migrate_setup_nvme_ctrl(ctrl);
    test_migrate_send_nvme_reqs(ctrl, test_reqs, ARRAY_SIZE(test_reqs));

    dest_cmdline = g_string_new(qos_get_current_command_line());
    g_string_append_printf(dest_cmdline, " -incoming %s", uri);

    /* Create destination VM */
    to = qtest_init(dest_cmdline->str);

    /* Get access to PCI device from destination VM */
    nvme = qos_allocate_objects(to, &ctrl->alloc);
    pdev = &nvme->dev;
    qpci_migrate_fixup(pdev, ctrl->pdev);
    ctrl->pdev = pdev;
    g_assert(pdev->bus->qts == to);

    /* Migrate VM */
    rsp = qmp("{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    g_assert(qdict_haskey(rsp, "return"));
    qobject_unref(rsp);

    /* Wait when source VM is stopped */
    qmp_eventwait("STOP");

    /* Copy guest physical memory allocator state */
    migrate_allocator(alloc, ctrl->alloc);

    /* Wait for destination VM to become alive */
    qtest_qmp_eventwait(to, "RESUME");

    test_migrate_check_nvme(ctrl, test_reqs, ARRAY_SIZE(test_reqs));

    qpci_iounmap(ctrl->pdev, ctrl->bar);

    qtest_quit(to);
    g_unlink(mig_path);
    g_rmdir(tmpfs);
    g_string_free(dest_cmdline, true);
}

/*
 * Error actions: the namespace the tests write to (nsid 2) is a blkdebug
 * drive whose first write fails with the errno the test names. The drive
 * takes -drive's default werror=enospc, which virtio-blk and IDE follow.
 * The error comes once in a QEMU's life, and qos-test keeps one QEMU for
 * tests with the same command line, so each test names its namespace.
 */
#define ERR_NSID 2
#define ERR_DRIVE(err, test) \
    "-drive id=drv1,if=none,format=raw,file.driver=blkdebug," \
    "file.image.driver=null-co,file.image.read-zeroes=on," \
    "file.inject-error.0.event=write_aio," \
    "file.inject-error.0.errno=" err "," \
    "file.inject-error.0.once=on " \
    "-device nvme-ns,id=" test ",drive=drv1,bus=nvme0,nsid=2"

static void nvme_submit(nvme_sq *sq, uint8_t opcode, uint16_t cid,
                        uint32_t nsid, uint64_t prp1,
                        uint32_t cdw10, uint32_t cdw11, uint32_t cdw12)
{
    QTestState *qts = sq->common.ctrl->pdev->bus->qts;
    uint64_t sqe = nvme_get_next_sqe(sq, opcode, cid, prp1);

    qtest_writel(qts, PHYS_ADDR_OF_FIELD(NvmeCmd, sqe, nsid), nsid);
    qtest_writel(qts, PHYS_ADDR_OF_FIELD(NvmeCmd, sqe, cdw10), cdw10);
    qtest_writel(qts, PHYS_ADDR_OF_FIELD(NvmeCmd, sqe, cdw11), cdw11);
    qtest_writel(qts, PHYS_ADDR_OF_FIELD(NvmeCmd, sqe, cdw12), cdw12);
    nvme_commit_sqe(sq);
}

static const char *vm_status(QTestState *qts)
{
    static char status[32];
    QDict *rsp = qtest_qmp(qts, "{ 'execute': 'query-status' }");

    g_strlcpy(status,
              qdict_get_str(qdict_get_qdict(rsp, "return"), "status"),
              sizeof(status));
    qobject_unref(rsp);
    return status;
}

/* The io-status query-block gives the drive drv1. */
static char *drv1_io_status(QTestState *qts)
{
    QDict *rsp = qtest_qmp(qts, "{ 'execute': 'query-block' }");
    QList *blocks = qdict_get_qlist(rsp, "return");
    const QListEntry *e;
    char *io_status = NULL;

    QLIST_FOREACH_ENTRY(blocks, e) {
        QDict *b = qobject_to(QDict, qlist_entry_obj(e));

        if (!strcmp(qdict_get_str(b, "device"), "drv1")) {
            io_status = g_strdup(qdict_haskey(b, "io-status") ?
                                 qdict_get_str(b, "io-status") : "none");
        }
    }
    qobject_unref(rsp);
    g_assert(io_status);
    return io_status;
}

/*
 * Waits up to 5 s for the write's completion or for QEMU to pause the VM,
 * whichever comes first: true where a completion is there.
 */
static bool nvme_wait_cqe_or_pause(nvme_cq *cq, QTestState *qts)
{
    for (int i = 0; i < 5000; i++) {
        if (nvme_cqe_pending(cq)) {
            return true;
        }
        if (!strcmp(vm_status(qts), "io-error")) {
            return false;
        }
        g_usleep(1000);
    }
    g_assert_not_reached();
}

/* An I/O queue pair (qid 1), and a one-block write to ERR_NSID on it. */
static void nvme_err_setup(nvme_ctrl *ctrl, nvme_sq *io_sq, nvme_cq *io_cq,
                           void *obj, QGuestAllocator *alloc)
{
    QNvme *nvme = obj;
    NvmeCqe cqe;
    uint64_t buf;

    qpci_device_enable(&nvme->dev);
    ctrl->alloc = alloc;
    ctrl->pdev = &nvme->dev;
    ctrl->bar = qpci_iomap(ctrl->pdev, 0, NULL);
    test_migrate_setup_nvme_ctrl(ctrl);

    /* I/O queues take the entry sizes CC gives, which an enable sets. */
    qpci_io_writel(ctrl->pdev, ctrl->bar, NVME_REG_CC, 0);
    nvme_wait_ready(ctrl, 0);
    {
        uint32_t cc = 0;

        NVME_SET_CC_EN(cc, 1);
        NVME_SET_CC_IOSQES(cc, 6);
        NVME_SET_CC_IOCQES(cc, 4);
        qpci_io_writel(ctrl->pdev, ctrl->bar, NVME_REG_CC, cc);
    }
    nvme_wait_ready(ctrl, 1);

    nvme_init_cq(ctrl, io_cq, 3, 4);
    nvme_submit(&ctrl->admin_sq, NVME_ADM_CMD_CREATE_CQ, 1, 0,
                io_cq->phys_cqe, (3 << 16) | 1, 1, 0);
    cqe = nvme_wait(&ctrl->admin_sq);
    g_assert(nvme_is_cqe_success(&cqe));

    nvme_init_sq(ctrl, io_sq, 2, 4, io_cq);
    nvme_submit(&ctrl->admin_sq, NVME_ADM_CMD_CREATE_SQ, 2, 0,
                io_sq->phys_sqe, (3 << 16) | 1, (1 << 16) | 1, 0);
    cqe = nvme_wait(&ctrl->admin_sq);
    g_assert(nvme_is_cqe_success(&cqe));

    buf = guest_alloc(alloc, 4096);
    qtest_memset(ctrl->pdev->bus->qts, buf, 0xa5, 4096);
    nvme_submit(io_sq, NVME_CMD_WRITE, 7, ERR_NSID, buf, 0, 0, 0);
}

/*
 * A write that fails with ENOSPC, as a full host disk fails it, pauses the
 * VM with the write held, as virtio-blk and IDE do under werror=enospc: the
 * guest sees no error. query-block says the drive found no space, and cont
 * runs the write again, which then completes.
 */
static void nvmetest_enospc_pauses(void *obj, void *data,
                                   QGuestAllocator *alloc)
{
    g_autofree nvme_ctrl *ctrl = g_malloc0(sizeof(*ctrl));
    nvme_sq io_sq;
    nvme_cq io_cq;
    QTestState *qts;
    g_autofree char *io_status = NULL;
    QDict *rsp;
    NvmeCqe cqe;

    nvme_err_setup(ctrl, &io_sq, &io_cq, obj, alloc);
    qts = ctrl->pdev->bus->qts;

    if (nvme_wait_cqe_or_pause(&io_cq, qts)) {
        cqe = nvme_handle_cqe(&io_sq);
        g_test_message("the write completed to the guest, status 0x%x, "
                       "and the VM runs", le16_to_cpu(cqe.status) >> 1);
        g_assert_not_reached();
    }
    io_status = drv1_io_status(qts);
    g_assert_cmpstr(io_status, ==, "nospace");
    g_assert(!nvme_cqe_pending(&io_cq));

    rsp = qtest_qmp(qts, "{ 'execute': 'cont' }");
    g_assert(qdict_haskey(rsp, "return"));
    qobject_unref(rsp);

    g_assert(nvme_wait_cqe_or_pause(&io_cq, qts));
    cqe = nvme_handle_cqe(&io_sq);
    g_assert_cmpint(le16_to_cpu(cqe.cid), ==, 7);
    g_assert_cmphex(le16_to_cpu(cqe.status) >> 1, ==, NVME_SUCCESS);
    g_assert_cmpstr(vm_status(qts), ==, "running");

    qpci_iounmap(ctrl->pdev, ctrl->bar);
}

/*
 * A reset while the VM is paused with a write held drops the write with the
 * controller's queues: the resume runs nothing again, and QEMU runs on.
 */
static void nvmetest_enospc_reset(void *obj, void *data,
                                  QGuestAllocator *alloc)
{
    g_autofree nvme_ctrl *ctrl = g_malloc0(sizeof(*ctrl));
    nvme_sq io_sq;
    nvme_cq io_cq;
    QTestState *qts;
    QDict *rsp;
    int i;

    nvme_err_setup(ctrl, &io_sq, &io_cq, obj, alloc);
    qts = ctrl->pdev->bus->qts;
    g_assert(!nvme_wait_cqe_or_pause(&io_cq, qts));

    rsp = qtest_qmp(qts, "{ 'execute': 'system_reset' }");
    g_assert(qdict_haskey(rsp, "return"));
    qobject_unref(rsp);
    for (i = 0; i < 5000 && !strcmp(vm_status(qts), "io-error"); i++) {
        g_usleep(1000);
    }
    g_assert_cmpstr(vm_status(qts), ==, "prelaunch");

    rsp = qtest_qmp(qts, "{ 'execute': 'cont' }");
    g_assert(qdict_haskey(rsp, "return"));
    qobject_unref(rsp);
    g_usleep(100 * 1000);
    g_assert_cmpstr(vm_status(qts), ==, "running");
    g_assert(!nvme_cqe_pending(&io_cq));
}

/*
 * A write that fails otherwise (EIO) still completes to the guest with its
 * error under werror=enospc, and the VM runs on.
 */
static void nvmetest_eio_reports(void *obj, void *data, QGuestAllocator *alloc)
{
    g_autofree nvme_ctrl *ctrl = g_malloc0(sizeof(*ctrl));
    nvme_sq io_sq;
    nvme_cq io_cq;
    QTestState *qts;
    NvmeCqe cqe;

    nvme_err_setup(ctrl, &io_sq, &io_cq, obj, alloc);
    qts = ctrl->pdev->bus->qts;

    g_assert(nvme_wait_cqe_or_pause(&io_cq, qts));
    cqe = nvme_handle_cqe(&io_sq);
    g_assert_cmpint(le16_to_cpu(cqe.cid), ==, 7);
    g_assert_cmphex(le16_to_cpu(cqe.status) >> 1, ==, NVME_WRITE_FAULT);
    g_assert_cmpstr(vm_status(qts), ==, "running");

    qpci_iounmap(ctrl->pdev, ctrl->bar);
}

/*
 * Flushes: one covers each write that was sent before it, on any queue, and so
 * waits for those that are under way. The tests hold a write in its drive,
 * either in blkdebug (nsid 2) or by a limit of the drive's rate (nsid 1), which
 * a drain lifts as no guest can.
 */
#define FLUSH_NSID 2
#define FLUSH_DRIVE(test, blkdebug) \
    "-drive id=drv1,if=none,format=raw,file.driver=blkdebug," \
    "file.image.driver=null-co,file.image.read-zeroes=on" blkdebug " " \
    "-device nvme-ns,id=" test ",drive=drv1,bus=nvme0,nsid=2"
#define FLUSH_FAILED_WRITE(err) \
    ",file.inject-error.0.event=none,file.inject-error.0.iotype=write," \
    "file.inject-error.0.errno=" err ",file.inject-error.0.once=on"

#define IO_QUEUES 2
#define IO_ENTRIES 16
#define IO_TIMEOUT_US (30 * 1000 * 1000)

typedef struct FlushTest {
    nvme_ctrl ctrl;
    QTestState *qts;
    /* The queue pairs of ids 1 and 2 */
    nvme_sq sq[IO_QUEUES];
    nvme_cq cq[IO_QUEUES];
    uint64_t buf;
} FlushTest;

/* The command that the next answer on the queue of @sq, with @status, is to */
static uint16_t io_next_done(nvme_sq *sq, uint16_t status)
{
    gint64 start = g_get_monotonic_time();
    NvmeCqe cqe;

    while (!nvme_cqe_pending(sq->cq)) {
        g_assert_cmpint(g_get_monotonic_time() - start, <, IO_TIMEOUT_US);
        g_usleep(1000);
    }
    cqe = nvme_handle_cqe(sq);
    g_assert_cmphex(le16_to_cpu(cqe.status) >> 1, ==, status);

    return le16_to_cpu(cqe.cid);
}

/* The next answer on the queue of @sq is to the command @cid, with @status */
static void io_done(nvme_sq *sq, uint16_t cid, uint16_t status)
{
    g_assert_cmpint(io_next_done(sq, status), ==, cid);
}

static void admin(FlushTest *t, uint8_t opcode, uint64_t prp1, uint32_t cdw10,
                  uint32_t cdw11)
{
    nvme_submit(&t->ctrl.admin_sq, opcode, 1, 0, prp1, cdw10, cdw11, 0);
    io_done(&t->ctrl.admin_sq, 1, NVME_SUCCESS);
}

/* The guest's driver from the controller's reset on */
static void flush_test_enable(FlushTest *t)
{
    nvme_ctrl *ctrl = &t->ctrl;
    uint32_t cc = 0;

    test_migrate_setup_nvme_ctrl(ctrl);

    /* I/O queues take the entry sizes CC gives, which an enable sets. */
    qpci_io_writel(ctrl->pdev, ctrl->bar, NVME_REG_CC, 0);
    nvme_wait_ready(ctrl, 0);
    NVME_SET_CC_EN(cc, 1);
    NVME_SET_CC_IOSQES(cc, 6);
    NVME_SET_CC_IOCQES(cc, 4);
    qpci_io_writel(ctrl->pdev, ctrl->bar, NVME_REG_CC, cc);
    nvme_wait_ready(ctrl, 1);

    for (int i = 0; i < IO_QUEUES; i++) {
        uint32_t qid = i + 1;

        nvme_init_cq(ctrl, &t->cq[i], 2 * qid + 1, IO_ENTRIES);
        admin(t, NVME_ADM_CMD_CREATE_CQ, t->cq[i].phys_cqe,
              (IO_ENTRIES - 1) << 16 | qid, 1);
        nvme_init_sq(ctrl, &t->sq[i], 2 * qid, IO_ENTRIES, &t->cq[i]);
        admin(t, NVME_ADM_CMD_CREATE_SQ, t->sq[i].phys_sqe,
              (IO_ENTRIES - 1) << 16 | qid, qid << 16 | 1);
    }
}

static void flush_test_start(FlushTest *t, void *obj, QGuestAllocator *alloc)
{
    QNvme *nvme = obj;

    qpci_device_enable(&nvme->dev);
    t->ctrl.alloc = alloc;
    t->ctrl.pdev = &nvme->dev;
    t->ctrl.bar = qpci_iomap(t->ctrl.pdev, 0, NULL);
    t->qts = nvme->dev.bus->qts;
    t->buf = guest_alloc(alloc, 4096);
    qtest_memset(t->qts, t->buf, 0, 4096);
    flush_test_enable(t);
}

static void flush_test_end(FlushTest *t)
{
    qpci_iounmap(t->ctrl.pdev, t->ctrl.bar);
}

/* One block, or for a flush the whole namespace */
static void io_send(FlushTest *t, nvme_sq *sq, uint8_t opcode, uint32_t nsid,
                    uint16_t cid)
{
    nvme_submit(sq, opcode, cid, nsid, t->buf, 0, 0, 0);
}

static void G_GNUC_PRINTF(2, 3) drv1_do(FlushTest *t, const char *fmt, ...)
{
    g_autofree char *cmd = NULL;
    g_autofree char *out = NULL;
    va_list ap;

    va_start(ap, fmt);
    cmd = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    out = qtest_hmp(t->qts, "qemu-io drv1 \"%s\"", cmd);
    g_assert_cmpstr(out, ==, "");
}

/* Send a command on @sq whose first @event in blkdebug holds it there */
static void io_send_held(FlushTest *t, nvme_sq *sq, uint8_t opcode,
                         uint16_t cid, const char *event, const char *tag)
{
    drv1_do(t, "break %s %s", event, tag);
    io_send(t, sq, opcode, FLUSH_NSID, cid);
    drv1_do(t, "wait_break %s", tag);
}

static void let_go(FlushTest *t, const char *tag)
{
    drv1_do(t, "resume %s", tag);
}

/* No answer is there, and none comes in a time that is ample for a flush. */
static void io_none_done(FlushTest *t)
{
    g_usleep(100 * 1000);
    for (int i = 0; i < IO_QUEUES; i++) {
        g_assert(!nvme_cqe_pending(&t->cq[i]));
    }
}

/* What query-blockstats counts of it, on all the drives */
static int64_t drives_counted(FlushTest *t, const char *stat)
{
    QDict *reply = qtest_qmp(t->qts, "{'execute': 'query-blockstats'}");
    QListEntry *e;
    int64_t n = 0;

    QLIST_FOREACH_ENTRY(qdict_get_qlist(reply, "return"), e) {
        QDict *drive = qobject_to(QDict, qlist_entry_obj(e));

        n += qdict_get_int(qdict_get_qdict(drive, "stats"), stat);
    }
    qobject_unref(reply);
    return n;
}

/*
 * The flushes on both queues wait for the write before them, and neither for
 * the write after them, nor does that write wait for them.
 */
static void nvmetest_flush_order(void *obj, void *data, QGuestAllocator *alloc)
{
    FlushTest t = {};

    flush_test_start(&t, obj, alloc);
    io_send_held(&t, &t.sq[0], NVME_CMD_WRITE, 1, "pwritev", "first");
    io_send(&t, &t.sq[1], NVME_CMD_FLUSH, FLUSH_NSID, 2);
    io_send(&t, &t.sq[0], NVME_CMD_FLUSH, FLUSH_NSID, 3);
    io_send(&t, &t.sq[1], NVME_CMD_FLUSH, NVME_NSID_BROADCAST, 4);
    io_none_done(&t);
    io_send_held(&t, &t.sq[0], NVME_CMD_WRITE, 5, "pwritev", "later");

    /* A read, a write, and a flush of the other namespace go through. */
    io_send(&t, &t.sq[1], NVME_CMD_READ, FLUSH_NSID, 6);
    io_done(&t.sq[1], 6, NVME_SUCCESS);
    io_send(&t, &t.sq[1], NVME_CMD_WRITE, FLUSH_NSID, 7);
    io_done(&t.sq[1], 7, NVME_SUCCESS);
    io_send(&t, &t.sq[0], NVME_CMD_FLUSH, 1, 8);
    io_done(&t.sq[0], 8, NVME_SUCCESS);
    io_none_done(&t);

    let_go(&t, "first");
    io_done(&t.sq[0], 1, NVME_SUCCESS);
    io_done(&t.sq[0], 3, NVME_SUCCESS);
    io_done(&t.sq[1], 2, NVME_SUCCESS);
    io_done(&t.sq[1], 4, NVME_SUCCESS);

    /* The next flush waits for the later write, which is still held. */
    io_send(&t, &t.sq[1], NVME_CMD_FLUSH, FLUSH_NSID, 9);
    io_none_done(&t);
    let_go(&t, "later");
    io_done(&t.sq[0], 5, NVME_SUCCESS);
    io_done(&t.sq[1], 9, NVME_SUCCESS);

    /* Five commands, of which the broadcast is one flush a namespace */
    g_assert_cmpint(drives_counted(&t, "flush_operations"), ==, 6);
    flush_test_end(&t);
}

/* A flush waits for a write of zeroes and for a copy too. */
static void nvmetest_flush_kinds(void *obj, void *data, QGuestAllocator *alloc)
{
    NvmeCopySourceRangeFormat0_2 range = { .slba = cpu_to_le64(8) };
    FlushTest t = {};

    flush_test_start(&t, obj, alloc);

    io_send_held(&t, &t.sq[0], NVME_CMD_WRITE_ZEROES, 1, "pwritev_zero",
                 "zeroes");
    io_send(&t, &t.sq[1], NVME_CMD_FLUSH, FLUSH_NSID, 2);
    io_none_done(&t);
    let_go(&t, "zeroes");
    io_done(&t.sq[0], 1, NVME_SUCCESS);
    io_done(&t.sq[1], 2, NVME_SUCCESS);

    qtest_memwrite(t.qts, t.buf, &range, sizeof(range));
    io_send_held(&t, &t.sq[0], NVME_CMD_COPY, 3, "pwritev", "copy");
    io_send(&t, &t.sq[1], NVME_CMD_FLUSH, FLUSH_NSID, 4);
    io_none_done(&t);
    let_go(&t, "copy");
    io_done(&t.sq[0], 3, NVME_SUCCESS);
    io_done(&t.sq[1], 4, NVME_SUCCESS);
    flush_test_end(&t);
}

/* A write that fails holds the flush up no longer than one that does not. */
static void nvmetest_flush_failed_write(void *obj, void *data,
                                        QGuestAllocator *alloc)
{
    FlushTest t = {};

    flush_test_start(&t, obj, alloc);
    io_send_held(&t, &t.sq[0], NVME_CMD_WRITE, 1, "pwritev", "write");
    io_send(&t, &t.sq[1], NVME_CMD_FLUSH, FLUSH_NSID, 2);
    io_none_done(&t);
    let_go(&t, "write");
    io_done(&t.sq[0], 1, NVME_WRITE_FAULT);
    io_done(&t.sq[1], 2, NVME_SUCCESS);
    flush_test_end(&t);
}

/* A write finds the host's disk full: the VM stops, with flushes behind it. */
static void flush_stop_at_write(FlushTest *t)
{
    io_send_held(t, &t->sq[1], NVME_CMD_WRITE, 1, "pwritev", "write");
    io_send(t, &t->sq[0], NVME_CMD_FLUSH, FLUSH_NSID, 2);
    io_send(t, &t->sq[1], NVME_CMD_FLUSH, FLUSH_NSID, 3);
    io_none_done(t);
    let_go(t, "write");
    qtest_qmp_eventwait(t->qts, "STOP");
    io_none_done(t);
}

/* The flushes still wait when the write runs again. */
static void nvmetest_flush_held_write(void *obj, void *data,
                                      QGuestAllocator *alloc)
{
    FlushTest t = {};

    flush_test_start(&t, obj, alloc);
    flush_stop_at_write(&t);
    drv1_do(&t, "break pwritev again");
    qtest_qmp_assert_success(t.qts, "{ 'execute': 'cont' }");
    drv1_do(&t, "wait_break again");
    io_none_done(&t);
    let_go(&t, "again");
    io_done(&t.sq[1], 1, NVME_SUCCESS);
    io_done(&t.sq[1], 3, NVME_SUCCESS);
    io_done(&t.sq[0], 2, NVME_SUCCESS);
    flush_test_end(&t);
}

/*
 * A reset drops them all, and tells of none that it is done: a flush may still
 * have its answer as the reset ends it, but not a good one. The disk works on,
 * its flushes too.
 */
static void nvmetest_flush_held_reset(void *obj, void *data,
                                      QGuestAllocator *alloc)
{
    FlushTest t = {};
    nvme_cq before[IO_QUEUES];

    flush_test_start(&t, obj, alloc);
    flush_stop_at_write(&t);
    memcpy(before, t.cq, sizeof(before));
    qpci_io_writel(t.ctrl.pdev, t.ctrl.bar, NVME_REG_CC, 0);
    qtest_qmp_assert_success(t.qts, "{ 'execute': 'cont' }");
    flush_test_enable(&t);

    io_send(&t, &t.sq[0], NVME_CMD_WRITE, FLUSH_NSID, 4);
    io_done(&t.sq[0], 4, NVME_SUCCESS);
    io_send(&t, &t.sq[1], NVME_CMD_FLUSH, FLUSH_NSID, 5);
    io_done(&t.sq[1], 5, NVME_SUCCESS);
    for (int i = 0; i < IO_QUEUES; i++) {
        NvmeCqe cqe;

        if (nvme_cqe_pending(&before[i])) {
            qtest_memread(t.qts, PHYS_ADDR_OF(NvmeCqe, before[i].phys_cqe,
                                              [before[i].head]),
                          &cqe, sizeof(cqe));
            g_assert_cmpint(le16_to_cpu(cqe.cid), ==, 2 + i);
            g_assert_cmphex(le16_to_cpu(cqe.status) >> 1, ==,
                            NVME_CMD_ABORT_SQ_DEL);
        }
    }
    flush_test_end(&t);
}

/* Bytes a second that drv0 may write, 0 for no limit */
static void limit_writes(FlushTest *t, int bps)
{
    qtest_qmp_assert_success(t->qts,
        "{ 'execute': 'block_set_io_throttle', 'arguments': {"
        " 'device': 'drv0', 'bps': 0, 'bps_rd': 0, 'bps_wr': %d,"
        " 'iops': 0, 'iops_rd': 0, 'iops_wr': 0 } }", bps);
}

/* The limit lets one write through, and leaves the next one, @cid, waiting. */
static void flush_limit_write(FlushTest *t, uint32_t control, uint16_t cid)
{
    limit_writes(t, 1);
    io_send(t, &t->sq[0], NVME_CMD_WRITE, 1, 100);
    io_done(&t->sq[0], 100, NVME_SUCCESS);
    nvme_submit(&t->sq[0], NVME_CMD_WRITE, cid, 1, t->buf, 0, 0,
                control << 16);
}

/*
 * A guest that aborts a waiting flush, or deletes its queue, has its answer at
 * once, and the other flush goes on waiting.
 */
static void nvmetest_flush_cancel(void *obj, void *data,
                                  QGuestAllocator *alloc)
{
    FlushTest t = {};

    flush_test_start(&t, obj, alloc);
    flush_limit_write(&t, 0, 1);
    io_send(&t, &t.sq[0], NVME_CMD_FLUSH, 1, 2);
    io_send(&t, &t.sq[1], NVME_CMD_FLUSH, 1, 3);
    io_send(&t, &t.sq[1], NVME_CMD_FLUSH, 1, 4);
    io_none_done(&t);

    admin(&t, NVME_ADM_CMD_ABORT, 0, 3 << 16 | 2, 0);
    io_done(&t.sq[1], 3, NVME_CMD_ABORT_REQ);
    admin(&t, NVME_ADM_CMD_DELETE_SQ, 0, 2, 0);
    io_done(&t.sq[1], 4, NVME_CMD_ABORT_SQ_DEL);
    io_none_done(&t);

    limit_writes(&t, 0);
    io_done(&t.sq[0], 1, NVME_SUCCESS);
    io_done(&t.sq[0], 2, NVME_SUCCESS);
    flush_test_end(&t);
}

/* A reset of the controller ends a waiting flush, and the disk works on. */
static void nvmetest_flush_reset(void *obj, void *data, QGuestAllocator *alloc)
{
    FlushTest t = {};

    flush_test_start(&t, obj, alloc);
    flush_limit_write(&t, 0, 1);
    io_send(&t, &t.sq[0], NVME_CMD_FLUSH, 1, 2);
    io_send(&t, &t.sq[1], NVME_CMD_FLUSH, 1, 3);
    io_none_done(&t);

    qpci_io_writel(t.ctrl.pdev, t.ctrl.bar, NVME_REG_CC, 0);
    nvme_wait_ready(&t.ctrl, 0);
    limit_writes(&t, 0);
    flush_test_enable(&t);
    io_send(&t, &t.sq[0], NVME_CMD_WRITE, 1, 4);
    io_done(&t.sq[0], 4, NVME_SUCCESS);
    io_send(&t, &t.sq[1], NVME_CMD_FLUSH, 1, 5);
    io_done(&t.sq[1], 5, NVME_SUCCESS);
    flush_test_end(&t);
}

/* Saves the VM to a file that nothing reads, and leaves it stopped. */
static void save_vm(FlushTest *t)
{
    g_autofree char *path = g_strdup_printf("%s/nvme-saved-%d", g_get_tmp_dir(),
                                            getpid());
    g_autofree char *uri = g_strdup_printf("file:%s", path);
    gint64 start = g_get_monotonic_time();
    bool saved = false;

    qtest_qmp_assert_success(t->qts, "{ 'execute': 'migrate', 'arguments': "
                             "{ 'uri': %s } }", uri);
    while (!saved) {
        QDict *reply = qtest_qmp_assert_success_ref(
            t->qts, "{ 'execute': 'query-migrate' }");
        const char *status = qdict_get_try_str(reply, "status");

        g_assert_cmpstr(status, !=, "failed");
        saved = !g_strcmp0(status, "completed");
        qobject_unref(reply);
        g_assert_cmpint(g_get_monotonic_time() - start, <, IO_TIMEOUT_US);
        g_usleep(1000);
    }
    unlink(path);
}

/*
 * A VM that is saved has its flush done by then, and the write before it, which
 * is one with Force Unit Access and so makes a flush of its own in between.
 */
static void nvmetest_flush_saved(void *obj, void *data, QGuestAllocator *alloc)
{
    FlushTest t = {};

    flush_test_start(&t, obj, alloc);
    flush_limit_write(&t, NVME_RW_FUA, 1);
    io_send(&t, &t.sq[1], NVME_CMD_FLUSH, 1, 2);
    io_none_done(&t);

    save_vm(&t);
    g_assert(nvme_cqe_pending(&t.cq[0]));
    g_assert(nvme_cqe_pending(&t.cq[1]));
    flush_test_end(&t);
}

/* A read on each queue is answered. */
static void io_both(FlushTest *t, uint16_t cid)
{
    for (int i = 0; i < IO_QUEUES; i++) {
        io_send(t, &t->sq[i], NVME_CMD_READ, 1, cid + i);
        io_done(&t->sq[i], cid + i, NVME_SUCCESS);
    }
}

#ifdef CONFIG_TRACE_LOG
/*
 * How the controller takes a guest's doorbells and gives its answers shows in
 * no register, only in the time it takes, so these tests read QEMU's trace.
 */
typedef struct Told {
    FlushTest *t;
    char *path;
} Told;

static void told_start(Told *told, FlushTest *t, const char *events)
{
    g_autofree char *file = NULL, *log = NULL, *out = NULL, *out2 = NULL;

    told->t = t;
    told->path = g_strdup_printf("%s/nvme-told-%d", g_get_tmp_dir(), getpid());
    unlink(told->path);
    file = g_strdup_printf("logfile %s", told->path);
    log = g_strdup_printf("log trace:%s", events);
    out = qtest_hmp(t->qts, "%s", file);
    g_assert_cmpstr(out, ==, "");
    out2 = qtest_hmp(t->qts, "%s", log);
    g_assert_cmpstr(out2, ==, "");
}

/* How often the trace has told of @event */
static int told_of(Told *told, const char *event)
{
    g_autofree char *text = NULL;
    int n = 0;

    g_assert(g_file_get_contents(told->path, &text, NULL, NULL));
    for (char *at = text; (at = strstr(at, event)); at++) {
        n++;
    }
    return n;
}

static void told_end(Told *told)
{
    g_autofree char *out = qtest_hmp(told->t->qts, "log none");

    unlink(told->path);
    g_free(told->path);
}

/*
 * The completion queues' doorbells are noted, not taken at once, exactly while
 * MSI-X is on: a pin's interrupt falls with them. A reset ends it too.
 */
static void nvmetest_doorbells_noted(void *obj, void *data,
                                     QGuestAllocator *alloc)
{
    FlushTest t = {};
    Told told;

    flush_test_start(&t, obj, alloc);
    told_start(&told, &t, "pci_nvme_*note_doorbell*");
    io_both(&t, 1);
    g_assert_cmpint(told_of(&told, "pci_nvme_note_doorbell"), ==, 0);

    qpci_msix_enable(t.ctrl.pdev);
    g_assert_cmpint(told_of(&told, "pci_nvme_note_doorbell"), ==, IO_QUEUES);
    g_assert_cmpint(told_of(&told, "pci_nvme_unnote_doorbells"), ==, 0);
    io_both(&t, 3);

    qpci_msix_disable(t.ctrl.pdev);
    g_assert_cmpint(told_of(&told, "pci_nvme_unnote_doorbells"), ==, 1);
    io_both(&t, 5);

    qpci_msix_enable(t.ctrl.pdev);
    g_assert_cmpint(told_of(&told, "pci_nvme_note_doorbell"), ==,
                    2 * IO_QUEUES);
    io_both(&t, 7);

    qpci_io_writel(t.ctrl.pdev, t.ctrl.bar, NVME_REG_CC, 0);
    nvme_wait_ready(&t.ctrl, 0);
    g_assert_cmpint(told_of(&told, "pci_nvme_unnote_doorbells"), ==, 2);

    /* Queues that are made while MSI-X is on have theirs noted as well. */
    flush_test_enable(&t);
    g_assert_cmpint(told_of(&told, "pci_nvme_note_doorbell"), ==,
                    3 * IO_QUEUES);
    io_both(&t, 9);

    qpci_msix_disable(t.ctrl.pdev);
    told_end(&told);
    flush_test_end(&t);
}

/*
 * The answer to the only command on a queue is posted at once. Answers that can
 * share an interrupt with one still to come, and those to commands that failed,
 * wait a turn of the main loop, as the admin queue's do.
 */
static void nvmetest_answer_at_once(void *obj, void *data,
                                    QGuestAllocator *alloc)
{
    FlushTest t = {};
    Told told;

    flush_test_start(&t, obj, alloc);
    told_start(&told, &t, "pci_nvme_post_at_once");
    io_both(&t, 1);
    g_assert_cmpint(told_of(&told, "pci_nvme_post_at_once"), ==, IO_QUEUES);

    /* The first command is held in its drive. */
    io_send_held(&t, &t.sq[0], NVME_CMD_WRITE, 3, "pwritev", "held");
    io_send(&t, &t.sq[0], NVME_CMD_READ, FLUSH_NSID, 4);
    io_done(&t.sq[0], 4, NVME_SUCCESS);
    g_assert_cmpint(told_of(&told, "pci_nvme_post_at_once"), ==, IO_QUEUES);
    let_go(&t, "held");
    io_done(&t.sq[0], 3, NVME_SUCCESS);
    g_assert_cmpint(told_of(&told, "pci_nvme_post_at_once"), ==,
                    IO_QUEUES + 1);

    /* A write and the flush that waits for it, each on a queue of its own */
    io_send_held(&t, &t.sq[0], NVME_CMD_WRITE, 5, "pwritev", "held");
    io_send(&t, &t.sq[1], NVME_CMD_FLUSH, FLUSH_NSID, 6);
    io_none_done(&t);
    let_go(&t, "held");
    io_done(&t.sq[0], 5, NVME_SUCCESS);
    io_done(&t.sq[1], 6, NVME_SUCCESS);
    g_assert_cmpint(told_of(&told, "pci_nvme_post_at_once"), ==,
                    IO_QUEUES + 3);

    /* No namespace has this number. */
    io_send(&t, &t.sq[0], NVME_CMD_READ, 77, 7);
    io_done(&t.sq[0], 7, NVME_INVALID_FIELD | NVME_DNR);
    admin(&t, NVME_ADM_CMD_DELETE_SQ, 0, 2, 0);
    g_assert_cmpint(told_of(&told, "pci_nvme_post_at_once"), ==,
                    IO_QUEUES + 3);

    told_end(&told);
    flush_test_end(&t);
}
#endif

/*
 * An I/O submission queue's doorbell only leaves its tail for the main loop,
 * and so do two vCPUs that ring at once. These tests make writes that come
 * together: QEMU takes them in one turn of its main loop.
 */
typedef struct Together {
    FlushTest *t;
    uint64_t addrs[20];
    uint32_t values[20];
    int n;
} Together;

static void also_write(Together *w, uint64_t reg, uint32_t value)
{
    g_assert_cmpint(w->n, <, ARRAY_SIZE(w->addrs));
    w->addrs[w->n] = w->t->ctrl.bar.addr + reg;
    w->values[w->n++] = qtest_big_endian(w->t->qts) ? bswap32(value) : value;
}

static void write_together(Together *w)
{
    qtest_writels(w->t->qts, w->addrs, w->values, w->n);
    w->n = 0;
}

/* As nvme_submit() for a read of one block, but for the doorbell */
static void io_put(FlushTest *t, nvme_sq *sq, uint16_t cid)
{
    uint64_t sqe = nvme_get_next_sqe(sq, NVME_CMD_READ, cid, t->buf);

    qtest_writel(t->qts, PHYS_ADDR_OF_FIELD(NvmeCmd, sqe, nsid), 1);
    sq->tail = (sq->tail + 1) % sq->common.size;
}

static void admin_put(FlushTest *t, uint8_t opcode, uint16_t cid,
                      uint64_t prp1, uint64_t prp2, uint32_t cdw10)
{
    nvme_sq *sq = &t->ctrl.admin_sq;
    uint64_t sqe = nvme_get_next_sqe(sq, opcode, cid, prp1);

    qtest_writeq(t->qts, PHYS_ADDR_OF_FIELD(NvmeCmd, sqe, dptr.prp2), prp2);
    qtest_writel(t->qts, PHYS_ADDR_OF_FIELD(NvmeCmd, sqe, cdw10), cdw10);
    sq->tail = (sq->tail + 1) % sq->common.size;
}

/* The event @info of a doorbell answers the request @cid. */
static void doorbell_event(FlushTest *t, uint16_t cid, uint8_t info)
{
    gint64 start = g_get_monotonic_time();
    NvmeCqe cqe;

    while (!nvme_cqe_pending(&t->ctrl.admin_cq)) {
        g_assert_cmpint(g_get_monotonic_time() - start, <, IO_TIMEOUT_US);
        g_usleep(1000);
    }
    cqe = nvme_handle_cqe(&t->ctrl.admin_sq);
    g_assert_cmpint(le16_to_cpu(cqe.cid), ==, cid);
    g_assert_cmphex(le32_to_cpu(cqe.result), ==, NVME_AER_TYPE_ERROR |
                    info << 8 | NVME_LOG_ERROR_INFO << 16);
}

static void nvmetest_doorbells_together(void *obj, void *data,
                                        QGuestAllocator *alloc)
{
    FlushTest t = {};
    Together w = { .t = &t };
    uint64_t rings[2], shadow;
    nvme_sq *sq = t.sq;
    uint16_t cid;

    flush_test_start(&t, obj, alloc);
    rings[0] = sq[0].common.doorbell;
    rings[1] = sq[1].common.doorbell;

    /* Of the tails rung on a queue the last counts, highest or not. */
    for (cid = 1; cid <= 3; cid++) {
        io_put(&t, &sq[0], cid);
    }
    io_put(&t, &sq[1], 4);
    also_write(&w, rings[0], 1);
    also_write(&w, rings[0], 3);
    also_write(&w, rings[1], 1);
    also_write(&w, rings[0], 2);
    write_together(&w);
    io_done(&sq[1], 4, NVME_SUCCESS);
    /* Commands that are under way together may end in any order. */
    cid = io_next_done(&sq[0], NVME_SUCCESS);
    g_assert(cid == 1 || cid == 2);
    io_done(&sq[0], 3 - cid, NVME_SUCCESS);
    io_none_done(&t);
    qpci_io_writel(t.ctrl.pdev, t.ctrl.bar, rings[0], 3);
    io_done(&sq[0], 3, NVME_SUCCESS);

    /*
     * A tail beyond the queue is answered with an event and changes nothing:
     * the one before it counts.
     */
    nvme_submit(&t.ctrl.admin_sq, NVME_ADM_CMD_ASYNC_EV_REQ, 5, 0, 0, 0, 0, 0);
    io_put(&t, &sq[0], 6);
    also_write(&w, rings[0], sq[0].tail);
    also_write(&w, rings[0], IO_ENTRIES);
    write_together(&w);
    doorbell_event(&t, 5, NVME_AER_INFO_ERR_INVALID_DB_VALUE);
    io_done(&sq[0], 6, NVME_SUCCESS);

    /* A command and its queue's deletion: both orders are the guest's risk. */
    io_put(&t, &sq[1], 7);
    admin_put(&t, NVME_ADM_CMD_DELETE_SQ, 8, 0, 0, 2);
    also_write(&w, rings[1], sq[1].tail);
    also_write(&w, t.ctrl.admin_sq.common.doorbell, t.ctrl.admin_sq.tail);
    write_together(&w);
    io_done(&t.ctrl.admin_sq, 8, NVME_SUCCESS);

    /* A reset beside doorbells, which it takes the queues from */
    io_put(&t, &sq[0], 9);
    also_write(&w, rings[0], sq[0].tail);
    also_write(&w, NVME_REG_CC, 0);
    also_write(&w, rings[0], 0);
    also_write(&w, rings[1], 1);
    write_together(&w);
    flush_test_enable(&t);
    io_both(&t, 10);

    /* The doorbell of a queue that is gone */
    admin(&t, NVME_ADM_CMD_DELETE_SQ, 0, 2, 0);
    nvme_submit(&t.ctrl.admin_sq, NVME_ADM_CMD_ASYNC_EV_REQ, 12, 0, 0, 0, 0, 0);
    also_write(&w, rings[1], 0);
    write_together(&w);
    doorbell_event(&t, 12, NVME_AER_INFO_ERR_INVALID_DB_REGISTER);

    /*
     * Shadow doorbells begin beside a command that was rung on the real one,
     * whose tail they are then told.
     */
    flush_test_enable(&t);
    shadow = guest_alloc(alloc, 2 * 4096);
    qtest_memset(t.qts, shadow, 0, 2 * 4096);
    io_put(&t, &sq[0], 13);
    admin_put(&t, NVME_ADM_CMD_DBBUF_CONFIG, 14, shadow, shadow + 4096, 0);
    also_write(&w, rings[0], sq[0].tail);
    also_write(&w, t.ctrl.admin_sq.common.doorbell, t.ctrl.admin_sq.tail);
    write_together(&w);
    io_done(&t.ctrl.admin_sq, 14, NVME_SUCCESS);
    io_done(&sq[0], 13, NVME_SUCCESS);

    flush_test_enable(&t);
    io_both(&t, 15);
    flush_test_end(&t);
}

/*
 * Doorbells of any value, on queues that are there and not, among resets,
 * enables and deletions, in any order: what they make of the commands is the
 * guest's risk, but after a reset the controller works.
 */
static void nvmetest_doorbells_any(void *obj, void *data,
                                   QGuestAllocator *alloc)
{
    FlushTest t = {};
    Together w = { .t = &t };
    uint32_t cc = 0;

    NVME_SET_CC_EN(cc, 1);
    NVME_SET_CC_IOSQES(cc, 6);
    NVME_SET_CC_IOCQES(cc, 4);

    flush_test_start(&t, obj, alloc);
    for (int round = 0; round < 60; round++) {
        nvme_sq *admin_sq = &t.ctrl.admin_sq;
        int writes = g_test_rand_int_range(2, ARRAY_SIZE(w.addrs) + 1);

        for (int i = 0; i < IO_QUEUES; i++) {
            for (int cid = 0; cid < g_test_rand_int_range(0, 8); cid++) {
                io_put(&t, &t.sq[i], cid);
            }
        }
        if (g_test_rand_bit()) {
            admin_put(&t, NVME_ADM_CMD_DELETE_SQ, 1, 0, 0,
                      g_test_rand_int_range(1, IO_QUEUES + 2));
        }

        while (writes--) {
            nvme_sq *sq = &t.sq[g_test_rand_int_range(0, IO_QUEUES)];

            switch (g_test_rand_int_range(0, 10)) {
            case 0:
                also_write(&w, NVME_REG_CC, 0);
                break;
            case 1:
                also_write(&w, NVME_REG_CC, cc);
                break;
            case 2:
                also_write(&w, admin_sq->common.doorbell, admin_sq->tail);
                break;
            case 3:
                also_write(&w, sizeof(NvmeBar) +
                               g_test_rand_int_range(2, 9) * t.ctrl.db_stride,
                           g_test_rand_int_range(0, 2 * IO_ENTRIES));
                break;
            case 4:
                also_write(&w, sq->common.doorbell, g_test_rand_int());
                break;
            default:
                also_write(&w, sq->common.doorbell,
                           g_test_rand_int_range(0, IO_ENTRIES));
                break;
            }
        }
        write_together(&w);

        flush_test_enable(&t);
        io_both(&t, 100);
    }
    flush_test_end(&t);
}

/*
 * A command whose doorbell came just before the VM stopped is answered in the
 * VM that takes over, if it was not before.
 */
static void nvmetest_doorbell_saved(void *obj, void *data,
                                    QGuestAllocator *alloc)
{
    g_autofree char *path = g_strdup_printf("%s/nvme-saved-%d", g_get_tmp_dir(),
                                            getpid());
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    g_autoptr(GString) cmdline = g_string_new(qos_get_current_command_line());
    FlushTest t = {};
    QTestState *to;
    QNvme *nvme;

    flush_test_start(&t, obj, alloc);
    g_string_append_printf(cmdline, " -incoming %s", uri);
    to = qtest_init(cmdline->str);
    nvme = qos_allocate_objects(to, &t.ctrl.alloc);
    qpci_migrate_fixup(&nvme->dev, t.ctrl.pdev);

    io_send(&t, &t.sq[0], NVME_CMD_READ, 1, 1);
    io_send(&t, &t.sq[1], NVME_CMD_READ, 1, 2);
    qtest_qmp_assert_success(t.qts, "{ 'execute': 'migrate', 'arguments': "
                             "{ 'uri': %s } }", uri);
    qtest_qmp_eventwait(t.qts, "STOP");
    migrate_allocator(alloc, t.ctrl.alloc);
    qtest_qmp_eventwait(to, "RESUME");

    t.ctrl.pdev = &nvme->dev;
    t.qts = to;
    io_done(&t.sq[0], 1, NVME_SUCCESS);
    io_done(&t.sq[1], 2, NVME_SUCCESS);
    io_both(&t, 3);

    flush_test_end(&t);
    qtest_quit(to);
    unlink(path);
}

/* It is answered in the VM that was saved too, once that runs on. */
static void nvmetest_doorbell_run_on(void *obj, void *data,
                                     QGuestAllocator *alloc)
{
    FlushTest t = {};

    flush_test_start(&t, obj, alloc);
    io_send(&t, &t.sq[0], NVME_CMD_READ, 1, 1);
    io_send(&t, &t.sq[1], NVME_CMD_READ, 1, 2);
    save_vm(&t);
    qtest_qmp_assert_success(t.qts, "{ 'execute': 'cont' }");
    io_done(&t.sq[0], 1, NVME_SUCCESS);
    io_done(&t.sq[1], 2, NVME_SUCCESS);
    flush_test_end(&t);
}

/* A read or write of @nlb blocks from the first, whose data is in @pages */
static void io_send_pages(FlushTest *t, nvme_sq *sq, uint8_t opcode,
                          uint32_t nsid, uint16_t cid, const uint64_t *pages,
                          int num_pages, uint32_t nlb)
{
    uint64_t sqe = nvme_get_next_sqe(sq, opcode, cid, pages[0]);
    uint64_t list = guest_alloc(t->ctrl.alloc, 4096);

    g_assert_cmpint(num_pages, >, 2);
    g_assert_cmpint(num_pages, <=, 1 + 4096 / sizeof(uint64_t));
    for (int i = 1; i < num_pages; i++) {
        uint64_t entry = cpu_to_le64(pages[i]);

        qtest_memwrite(t->qts, list + (i - 1) * sizeof(entry), &entry,
                       sizeof(entry));
    }

    list = cpu_to_le64(list);
    qtest_memwrite(t->qts, PHYS_ADDR_OF_FIELD(NvmeCmd, sqe, dptr.prp2), &list,
                   sizeof(list));
    qtest_writel(t->qts, PHYS_ADDR_OF_FIELD(NvmeCmd, sqe, nsid), nsid);
    qtest_writel(t->qts, PHYS_ADDR_OF_FIELD(NvmeCmd, sqe, cdw12), nlb - 1);
    nvme_commit_sqe(sq);
}

/* A command moves 1 MiB at most, wherever in a page it starts. */
#define LARGEST_BLOCKS (MiB / 512)
#define LARGEST_PAGES (MiB / 4096 + 1)
static void nvmetest_largest_command(void *obj, void *data,
                                     QGuestAllocator *alloc)
{
    const uint8_t opcodes[] = { NVME_CMD_READ, NVME_CMD_WRITE };
    FlushTest t = {};
    uint64_t pages[LARGEST_PAGES], buf;
    uint16_t cid = 1;

    flush_test_start(&t, obj, alloc);
    buf = guest_alloc(alloc, sizeof(pages) / sizeof(pages[0]) * 4096);
    for (int i = 0; i < ARRAY_SIZE(pages); i++) {
        pages[i] = buf + i * 4096;
    }

    for (int offset = 0; offset < 4096; offset += 4096 - 512) {
        pages[0] = buf + offset;
        for (int i = 0; i < ARRAY_SIZE(opcodes); i++) {
            io_send_pages(&t, t.sq, opcodes[i], 1, cid, pages,
                          ARRAY_SIZE(pages), LARGEST_BLOCKS);
            io_done(t.sq, cid++, NVME_SUCCESS);
            io_send_pages(&t, t.sq, opcodes[i], 1, cid, pages,
                          ARRAY_SIZE(pages), LARGEST_BLOCKS + 1);
            io_done(t.sq, cid++, NVME_INVALID_FIELD | NVME_DNR);
        }
    }
    flush_test_end(&t);
}

/*
 * A drive that takes 8 s for each 256 MiB that it frees, by the host's clock, as
 * QEMU makes the throttle group before it knows of the test. The guest's clock
 * goes twice as fast here. The guest's deallocation of eight ranges of 1 GiB
 * has its answer within the first of them, and the drive works on.
 */
#define TRIM_NSID 2
#define TRIM_RANGES 8
#define TRIM_DRIVE \
    "-object throttle-group,id=trim-group,x-iops-write=1,x-iops-size=33554432 " \
    "-drive id=drv1,if=none,discard=unmap,driver=throttle," \
    "throttle-group=trim-group,file.driver=null-co,file.read-zeroes=on " \
    "-device nvme-ns,drive=drv1,bus=nvme0,nsid=2"

static void nvmetest_trim_slow(void *obj, void *data, QGuestAllocator *alloc)
{
    FlushTest t = {};
    int64_t unmaps;
    int seconds = 0;

    flush_test_start(&t, obj, alloc);
    for (int i = 0; i < TRIM_RANGES; i++) {
        uint64_t range = t.buf + i * sizeof(NvmeDsmRange);

        qtest_writel(t.qts, range + offsetof(NvmeDsmRange, nlb),
                     1 * GiB / 512);
        qtest_writeq(t.qts, range + offsetof(NvmeDsmRange, slba), 0);
    }
    nvme_submit(&t.sq[0], NVME_CMD_DSM, 1, TRIM_NSID, t.buf, TRIM_RANGES - 1,
                NVME_DSMGMT_AD, 0);
    while (!nvme_cqe_pending(&t.cq[0])) {
        g_assert_cmpint(++seconds, <=, 30);
        qtest_clock_step(t.qts, NANOSECONDS_PER_SECOND);
        g_usleep(500 * 1000);
    }
    g_assert_cmpint(seconds, >=, 10);
    io_done(&t.sq[0], 1, NVME_SUCCESS);
    /* Each piece counts once the drive has freed it. */
    unmaps = drives_counted(&t, "unmap_operations");
    g_assert_cmpint(unmaps, >, 0);
    g_assert_cmpint(drives_counted(&t, "unmap_bytes"), ==,
                    unmaps * 256 * MiB);

    io_send(&t, &t.sq[0], NVME_CMD_READ, TRIM_NSID, 2);
    io_done(&t.sq[0], 2, NVME_SUCCESS);
    io_send(&t, &t.sq[0], NVME_CMD_FLUSH, TRIM_NSID, 3);
    io_done(&t.sq[0], 3, NVME_SUCCESS);
    flush_test_end(&t);
}

static void stall_status(QTestState *qts, const char *want)
{
    QDict *rsp = qtest_qmp(qts, "{ 'execute': 'query-status' }");

    g_assert_cmpstr(qdict_get_str(qdict_get_qdict(rsp, "return"), "status"),
                    ==, want);
    qobject_unref(rsp);
}

/*
 * A disk that does not answer: after 25 s of the guest's clock the VM stands
 * still. The tests hold its write as the flushes' tests do, so that no answer
 * depends on how long the host takes: in blkdebug, until the test lets it go,
 * or by a limit of the drive's rate, which counts the guest's clock and which
 * QEMU's drain lifts.
 */
static void stall_wait(FlushTest *t)
{
    qtest_clock_step(t->qts, 24 * NANOSECONDS_PER_SECOND);
    stall_status(t->qts, "running");
    g_assert_false(nvme_cqe_pending(&t->cq[0]));
    qtest_clock_step(t->qts, 2 * NANOSECONDS_PER_SECOND);
    qtest_qmp_eventwait(t->qts, "STOP");
    stall_status(t->qts, "io-error");
    g_assert_false(nvme_cqe_pending(&t->cq[0]));
}

/* The VM goes on by itself as the write has its answer. */
static void nvmetest_stall(void *obj, void *data, QGuestAllocator *alloc)
{
    FlushTest t = {};

    flush_test_start(&t, obj, alloc);
    io_send_held(&t, &t.sq[0], NVME_CMD_WRITE, 1, "pwritev", "write");
    stall_wait(&t);
    let_go(&t, "write");
    qtest_qmp_eventwait(t.qts, "RESUME");
    io_done(&t.sq[0], 1, NVME_SUCCESS);
    flush_test_end(&t);
}

/* One that is paused while it waits for its disk stays paused. */
static void nvmetest_stall_stop(void *obj, void *data, QGuestAllocator *alloc)
{
    FlushTest t = {};

    flush_test_start(&t, obj, alloc);
    flush_limit_write(&t, 0, 1);
    stall_wait(&t);
    /* It ends as the disk has answered. */
    qtest_qmp_assert_success(t.qts, "{ 'execute': 'stop' }");
    stall_status(t.qts, "paused");
    g_usleep(200 * 1000);
    stall_status(t.qts, "paused");
    qtest_qmp_assert_success(t.qts, "{ 'execute': 'cont' }");
    stall_status(t.qts, "running");
    io_done(&t.sq[0], 1, NVME_SUCCESS);
    flush_test_end(&t);
}

/*
 * One whose state is saved while it waits for its disk never runs beside the
 * saved state, though the disk answers while QEMU stops the VM for the save.
 */
static void nvmetest_stall_save(void *obj, void *data, QGuestAllocator *alloc)
{
    FlushTest t = {};

    flush_test_start(&t, obj, alloc);
    flush_limit_write(&t, 0, 1);
    stall_wait(&t);
    save_vm(&t);
    stall_status(t.qts, "postmigrate");
    qtest_qmp_assert_success(t.qts, "{ 'execute': 'cont' }");
    io_done(&t.sq[0], 1, NVME_SUCCESS);
    flush_test_end(&t);
}

/*
 * One whose save fails runs on once its disk has answered. No VM of two
 * namespaces can be saved.
 */
static void nvmetest_stall_unsaved(void *obj, void *data,
                                   QGuestAllocator *alloc)
{
    FlushTest t = {};

    flush_test_start(&t, obj, alloc);
    flush_limit_write(&t, 0, 1);
    stall_wait(&t);
    qtest_qmp_assert_success(t.qts, "{ 'execute': 'migrate', 'arguments': "
                             "{ 'uri': 'exec:cat > /dev/null' } }");
    qtest_qmp_eventwait(t.qts, "RESUME");
    stall_status(t.qts, "running");
    io_done(&t.sq[0], 1, NVME_SUCCESS);
    flush_test_end(&t);
}

/*
 * A VM that stands still for its disk can be turned off: QEMU gives the disk
 * some seconds more, and ends though it never answers.
 */
static void nvmetest_stall_end(void *obj, void *data, QGuestAllocator *alloc)
{
    FlushTest t = {};

    flush_test_start(&t, obj, alloc);
    io_send_held(&t, &t.sq[0], NVME_CMD_WRITE, 1, "pwritev", "write");
    stall_wait(&t);
    qtest_qmp_send(t.qts, "{ 'execute': 'quit' }");
    /* It kills a QEMU that has not ended after 30 s or more, and fails. */
    qtest_wait_qemu(t.qts);
    qos_invalidate_command_line();
}

/*
 * Reading ahead, in QEMUs of the test's own, whose command line is the usual
 * one but for the controller's drive, which has @drive in place of its name
 */
static QTestState *ahead_vm_start(FlushTest *t, const char *dir,
                                  const char *disk, const char *drive,
                                  const char *more)
{
    g_auto(GStrv) parts = g_strsplit(qos_get_current_command_line(),
                                     "drive=drv0", -1);
    g_autofree char *cmdline = NULL;
    QGuestAllocator *alloc;
    QTestState *qts;
    QNvme *nvme;

    g_assert_cmpint(g_strv_length(parts), ==, 2);
    cmdline = g_strdup_printf("%s%s%s -drive id=disk,if=none,format=raw,file=%s"
                              "%s 2>%s/log", parts[0], drive, parts[1], disk,
                              more, dir);
    qts = qtest_init(cmdline);
    nvme = qos_allocate_objects(qts, &alloc);
    flush_test_start(t, nvme, alloc);
    return qts;
}

/* A start of a guest that reads its disk of @mib MiB at each of @reads */
static Start start_reading(const char *dir, unsigned mib, const char *cache,
                           const int *reads)
{
    g_autofree char *disk = read_ahead_disk(dir, mib);
    g_autofree char *drive = g_strdup_printf(
        "drive=disk,read-ahead=%s/" READ_AHEAD_LIST
        ",x-read-ahead-seconds=1", dir);
    FlushTest t = {};
    QTestState *qts = ahead_vm_start(&t, dir, disk, drive, cache);
    Start start;

    for (; *reads >= 0; reads++) {
        nvme_submit(&t.sq[0], NVME_CMD_READ, 1, 1, t.buf, *reads * 2, 0, 7);
        io_done(&t.sq[0], 1, NVME_SUCCESS);
    }
    start = read_ahead_said(dir, cache);
    flush_test_end(&t);
    qtest_quit(qts);
    return start;
}

/* What a start reads, the next has in memory before */
static void nvmetest_read_ahead(void *obj, void *data, QGuestAllocator *alloc)
{
    char *dir = read_ahead_dir();
    Start s = start_reading(dir, 64, ",cache=writeback", far_reads());

    g_assert_true(s.said);
    g_assert_cmpint(s.ahead, ==, 0);
    g_assert_cmpint(s.reads, ==, 33);
    g_assert_cmpint(s.listed, ==, 0);
    g_assert_cmpint(s.saved, ==, 2);

    s = start_reading(dir, 64, ",cache=writeback", far_reads());
    g_assert_cmpint(s.ahead, ==, 2);
    g_assert_cmpint(s.reads, ==, 33);
    g_assert_cmpint(s.listed, ==, 33);
    g_assert_cmpint(s.saved, ==, 2);

    /* Without the host's page cache there is no use in it */
    s = start_reading(dir, 64, ",cache=none", far_reads());
    g_assert_false(s.said);
    read_ahead_dir_end(dir);
}

/*
 * A guest's read on a disk that does four in a second, with 32 more to be read
 * ahead. It waits behind two of them at most, not behind as many as a quick
 * disk has under way.
 */
static void nvmetest_read_ahead_slow_disk(void *obj, void *data,
                                          QGuestAllocator *alloc)
{
    char *dir = read_ahead_dir();
    g_autofree char *disk = read_ahead_disk(dir, 64);
    g_autofree char *drive = g_strdup_printf(
        "drive=disk,read-ahead=%s/" READ_AHEAD_LIST
        ",x-read-ahead-seconds=1", dir);
    FlushTest t = {};
    QTestState *qts;
    gint64 begun;

    start_reading(dir, 64, ",cache=writeback", far_reads());

    qts = ahead_vm_start(&t, dir, disk, drive,
                         ",cache=writeback,throttling.iops-read=4");
    /* The drive lets the first few through at once and makes up for them */
    g_usleep(2 * G_USEC_PER_SEC);
    /* Not one that the list names */
    begun = g_get_monotonic_time();
    nvme_submit(&t.sq[0], NVME_CMD_READ, 1, 1, t.buf, 0, 0, 7);
    io_done(&t.sq[0], 1, NVME_SUCCESS);
    g_assert_cmpint(g_get_monotonic_time() - begun, <, 1500 * 1000);

    flush_test_end(&t);
    qtest_quit(qts);
    read_ahead_dir_end(dir);
}

/* A namespace that goes while its disk is still read ahead */
static void nvmetest_read_ahead_unplug(void *obj, void *data,
                                       QGuestAllocator *alloc)
{
    char *dir = read_ahead_dir();
    g_autofree char *disk = read_ahead_disk(dir, 64);
    g_autofree char *more = g_strdup_printf(
        ",cache=writeback,throttling.iops-read=10 -device nvme-ns,id=ahead,"
        "drive=disk,bus=nvme0,nsid=2,read-ahead=%s/" READ_AHEAD_LIST, dir);
    FlushTest t = {};
    QTestState *qts;

    start_reading(dir, 64, ",cache=writeback", far_reads());

    qts = ahead_vm_start(&t, dir, disk, "drive=drv0", more);
    nvme_submit(&t.sq[0], NVME_CMD_READ, 1, 2, t.buf, 0, 0, 7);
    io_done(&t.sq[0], 1, NVME_SUCCESS);
    qtest_qmp_assert_success(qts, "{ 'execute': 'device_del', 'arguments': "
                             "{ 'id': 'ahead' } }");
    qtest_qmp_eventwait(qts, "DEVICE_DELETED");
    nvme_submit(&t.sq[0], NVME_CMD_READ, 2, 1, t.buf, 0, 0, 7);
    io_done(&t.sq[0], 2, NVME_SUCCESS);

    flush_test_end(&t);
    qtest_quit(qts);
    read_ahead_dir_end(dir);
}

/*
 * A save with a command under way: the VM that loads it has the answer, and
 * what the command did is done.
 *
 * QEMU stops the VM, takes a last look at which of its memory changed, hands
 * the disk over, and then saves the devices. A drain lifts the limit of the
 * drive's rate, so each of those lets the drive go on for a moment, and a
 * command that needs the drive several times is in the middle at each.
 *
 * A copy cannot be under way in a save: a VM can be saved with the controller's
 * own drive alone, whose Maximum Copy Length is 0, so that it refuses each.
 */
#define SAVED_MIB 4
#define SAVED_BLOCKS 128
#define SAVED_TO 1024
#define SAVED_PIECES 16
#define SAVED_READ_BLOCKS 4

typedef enum SavedKind {
    SAVED_TRIM_SHORT,
    SAVED_TRIM,
    SAVED_ZEROES,
    SAVED_COMPARE,
    SAVED_WRITE_FUA,
    SAVED_READS,
    SAVED_FLUSHES,
    SAVED_FORMAT,
    SAVED_STALLED,
    SAVED_KINDS
} SavedKind;

static const char *const saved_names[SAVED_KINDS] = {
    "saved-trim-short", "saved-trim", "saved-zeroes", "saved-compare",
    "saved-write-fua", "saved-reads", "saved-flushes", "saved-format",
    "saved-stalled"
};

/* Those that need the drive after the drain, saved from a running VM too */
static const SavedKind saved_running[] = {
    SAVED_TRIM_SHORT, SAVED_TRIM, SAVED_FLUSHES, SAVED_STALLED
};

/* What the disk has at first: no two blocks the same, and none zero */
static void saved_pattern(uint8_t *data, size_t size)
{
    for (size_t i = 0; i < size; i++) {
        data[i] = 1 + (i / 512 * 7 + i) % 251;
    }
}

static char *saved_disk(void)
{
    g_autofree uint8_t *data = g_malloc(SAVED_MIB * MiB);
    char *path = NULL;
    int fd = g_file_open_tmp("qtest-nvme-XXXXXX", &path, NULL);

    g_assert_cmpint(fd, >=, 0);
    close(fd);
    saved_pattern(data, SAVED_MIB * MiB);
    g_assert_true(g_file_set_contents(path, (char *)data, SAVED_MIB * MiB,
                                      NULL));
    return path;
}

/*
 * The usual command line, but for the controller's drive: it does two requests
 * in a second, by the host's clock, as QEMU makes the throttle group before it
 * knows of the test. With @by_block each block counts as one, so that a trim's
 * range takes 4 s or more, and QEMU's drains alone let it go on in a save. Under
 * @full its first write finds no space.
 */
static char *saved_command_line(const char *disk, bool by_block, bool full)
{
    g_auto(GStrv) parts = g_strsplit(qos_get_current_command_line(),
                                     "drive=drv0", -1);

    g_assert_cmpint(g_strv_length(parts), ==, 2);
    return g_strdup_printf(
        "%sdrive=slow%s -object throttle-group,id=slow-group,x-iops-total=2%s "
        "-drive id=slow,if=none,discard=unmap,driver=throttle,"
        "throttle-group=slow-group,file.driver=%s=%s",
        parts[0], parts[1], by_block ? ",x-iops-size=512" : "",
        full ? "blkdebug,file.inject-error.0.event=none,"
               "file.inject-error.0.iotype=write,file.inject-error.0.errno=28,"
               "file.inject-error.0.once=on,file.image.driver=file,"
               "file.image.filename" : "file,file.filename", disk);
}

/* QTEST_QEMU_BINARY_SRC may name an older QEMU, whose state this one loads. */
static void saved_vm_start(FlushTest *t, const char *cmdline)
{
    QGuestAllocator *alloc;
    QTestState *qts = qtest_init_ext("QTEST_QEMU_BINARY_SRC", cmdline, NULL,
                                     true);
    QNvme *nvme = qos_allocate_objects(qts, &alloc);

    flush_test_start(t, nvme, alloc);
}

/* The drive lets the first requests through at once and makes up for them. */
static void saved_drive_slow(FlushTest *t)
{
    gint64 begun;

    do {
        begun = g_get_monotonic_time();
        io_send(t, &t->sq[0], NVME_CMD_READ, 1, 100);
        io_done(&t->sq[0], 100, NVME_SUCCESS);
    } while (g_get_monotonic_time() - begun < 300 * 1000);
}

/* Sends the commands, whose answers saved_done() waits for */
static void saved_send(FlushTest *t, SavedKind kind, bool running)
{
    NvmeDsmRange trim[SAVED_PIECES] = { };
    int each = SAVED_BLOCKS / SAVED_PIECES;
    int n = SAVED_PIECES;

    switch (kind) {
    case SAVED_TRIM_SHORT:
        /*
         * One for each stop, and one for the drain as the disk is handed over:
         * it ends after the last look at the memory, but in time for the disk.
         */
        n = running ? 2 : 3;
        each = SAVED_BLOCKS;
        /* fall through */
    case SAVED_TRIM:
        for (int i = 0; i < n; i++) {
            trim[i].slba = cpu_to_le64(SAVED_TO + i * 2 * each);
            trim[i].nlb = cpu_to_le32(each);
        }
        qtest_memwrite(t->qts, t->buf, trim, sizeof(trim));
        nvme_submit(&t->sq[0], NVME_CMD_DSM, 1, 1, t->buf, n - 1,
                    NVME_DSMGMT_AD, 0);
        break;
    case SAVED_ZEROES:
        nvme_submit(&t->sq[0], NVME_CMD_WRITE_ZEROES, 1, 1, 0, SAVED_TO, 0,
                    SAVED_BLOCKS - 1);
        break;
    case SAVED_COMPARE:
        /* What the read before has left there */
        nvme_submit(&t->sq[0], NVME_CMD_COMPARE, 1, 1, t->buf, 0, 0, 0);
        break;
    case SAVED_WRITE_FUA:
        nvme_submit(&t->sq[0], NVME_CMD_WRITE, 1, 1, t->buf, SAVED_TO, 0,
                    NVME_RW_FUA << 16);
        break;
    case SAVED_READS:
    case SAVED_STALLED:
        for (int i = 0; i < SAVED_READ_BLOCKS; i++) {
            nvme_submit(&t->sq[0], NVME_CMD_READ, 1 + i, 1,
                        t->buf + i * 512, SAVED_TO + i, 0, 0);
        }
        break;
    case SAVED_FLUSHES:
        nvme_submit(&t->sq[0], NVME_CMD_WRITE, 1, 1, t->buf, SAVED_TO, 0, 0);
        io_send(t, &t->sq[0], NVME_CMD_FLUSH, 1, 2);
        io_send(t, &t->sq[1], NVME_CMD_FLUSH, 1, 3);
        break;
    case SAVED_FORMAT:
        nvme_submit(&t->ctrl.admin_sq, NVME_ADM_CMD_FORMAT_NVM, 1, 1, 0, 0, 0,
                    0);
        break;
    default:
        g_assert_not_reached();
    }
}

static bool saved_reads(SavedKind kind)
{
    return kind == SAVED_READS || kind == SAVED_STALLED;
}

/* Each has its answer, and only one: the next is to the read after it. */
static void saved_done(FlushTest *t, SavedKind kind)
{
    nvme_sq *sq = kind == SAVED_FORMAT ? &t->ctrl.admin_sq : &t->sq[0];
    int n = saved_reads(kind) ? SAVED_READ_BLOCKS :
            kind == SAVED_FLUSHES ? 2 : 1;
    uint32_t done = 0;

    /* The answers come in any order. */
    for (int i = 0; i < n; i++) {
        done |= 1u << io_next_done(sq, NVME_SUCCESS);
    }
    g_assert_cmphex(done, ==, ((1u << n) - 1) << 1);
    if (kind == SAVED_FLUSHES) {
        io_done(&t->sq[1], 3, NVME_SUCCESS);
    }
}

/* What the guest has in @t->buf, and what the disk has once QEMU has ended */
static void saved_check_read(FlushTest *t, const uint8_t *was)
{
    uint8_t got[SAVED_READ_BLOCKS * 512];

    qtest_memread(t->qts, t->buf, got, sizeof(got));
    g_assert_cmpmem(got, sizeof(got), was + SAVED_TO * 512, sizeof(got));
}

static void saved_check_disk(const char *disk, SavedKind kind,
                             const uint8_t *was)
{
    g_autofree uint8_t *want = g_memdup2(was, SAVED_MIB * MiB);
    g_autofree char *data = NULL;
    uint8_t *to = want + SAVED_TO * 512;
    gsize size;

    switch (kind) {
    case SAVED_TRIM_SHORT:
    case SAVED_TRIM:
        /* A trim may leave as much of it undone as it likes. */
        return;
    case SAVED_ZEROES:
        memset(to, 0, SAVED_BLOCKS * 512);
        break;
    case SAVED_WRITE_FUA:
    case SAVED_FLUSHES:
        memcpy(to, was, 512);
        break;
    case SAVED_FORMAT:
        memset(want, 0, SAVED_MIB * MiB);
        break;
    default:
        break;
    }
    g_assert_true(g_file_get_contents(disk, &data, &size, NULL));
    g_assert_cmpint(size, ==, SAVED_MIB * MiB);
    g_assert_cmpint(memcmp(data, want, size), ==, 0);
}

static void saved_wait(QTestState *qts, const char *want)
{
    char status[16];

    do {
        QDict *reply = qtest_qmp_assert_success_ref(
            qts, "{ 'execute': 'query-migrate' }");

        g_strlcpy(status, qdict_get_try_str(reply, "status") ?: "",
                  sizeof(status));
        qobject_unref(reply);
        if (strcmp(status, want)) {
            g_assert_cmpstr(status, !=, "completed");
            g_assert_cmpstr(status, !=, "failed");
        }
        g_usleep(1000);
    } while (strcmp(status, want));
}

/*
 * The VM is paused before the save, as whoever saves it to go on later does, or
 * with @running runs until the save stops it.
 */
static void saved_and_loaded(SavedKind kind, bool running)
{
    g_autofree uint8_t *was = g_malloc(SAVED_MIB * MiB);
    g_autofree char *disk = saved_disk();
    g_autofree char *cmdline = saved_command_line(disk, true, false);
    g_autofree char *path = g_strdup_printf("%s/nvme-saved-%d", g_get_tmp_dir(),
                                            getpid());
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    g_autofree char *incoming = g_strdup_printf("%s -S -incoming defer",
                                                cmdline);
    FlushTest t = {};
    QGuestAllocator *alloc;
    QTestState *from, *to;
    QNvme *nvme;

    saved_pattern(was, SAVED_MIB * MiB);
    saved_vm_start(&t, cmdline);
    from = t.qts;
    saved_drive_slow(&t);

    to = qtest_init(incoming);
    nvme = qos_allocate_objects(to, &alloc);
    qpci_migrate_fixup(&nvme->dev, t.ctrl.pdev);

    saved_send(&t, kind, running);
    if (kind == SAVED_STALLED) {
        /* The VM stands still for its disk as it is saved. */
        qtest_clock_step(from, 26 * NANOSECONDS_PER_SECOND);
        qtest_qmp_eventwait(from, "STOP");
        stall_status(from, "io-error");
    }
    if (!running) {
        qtest_qmp_assert_success(from, "{ 'execute': 'stop' }");
    }
    qtest_qmp_assert_success(to, "{ 'execute': 'migrate-incoming', "
                             "'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from, "{ 'execute': 'migrate', 'arguments': "
                             "{ 'uri': %s } }", uri);
    saved_wait(from, "completed");
    saved_wait(to, "completed");
    qtest_qmp_assert_success(to, "{ 'execute': 'cont' }");
    migrate_allocator(t.ctrl.alloc, alloc);
    /* After a save it ends at once by this alone. */
    qtest_qmp_assert_success(from, "{ 'execute': 'quit' }");
    qtest_wait_qemu(from);
    qtest_quit(from);

    t.ctrl.alloc = alloc;
    t.ctrl.pdev = &nvme->dev;
    t.qts = to;
    saved_done(&t, kind);
    if (saved_reads(kind)) {
        saved_check_read(&t, was);
    }
    io_both(&t, 10);
    flush_test_end(&t);
    qtest_quit(to);
    saved_check_disk(disk, kind, was);
    unlink(path);
    unlink(disk);
}

static void nvmetest_saved(void *obj, void *data, QGuestAllocator *alloc)
{
    saved_and_loaded((uintptr_t)data, false);
}

static void nvmetest_saved_running(void *obj, void *data,
                                   QGuestAllocator *alloc)
{
    saved_and_loaded((uintptr_t)data, true);
}

/*
 * A write that finds the host's disk full as QEMU stops the VM for the save:
 * the save is refused rather than waiting for a write that only the VM's resume
 * runs again, and the VM has one answer, with the write done.
 */
static void nvmetest_saved_full(void *obj, void *data, QGuestAllocator *alloc)
{
    g_autofree uint8_t *was = g_malloc(SAVED_MIB * MiB);
    g_autofree char *disk = saved_disk();
    g_autofree char *cmdline = saved_command_line(disk, true, true);
    FlushTest t = {};

    saved_pattern(was, SAVED_MIB * MiB);
    saved_vm_start(&t, cmdline);
    saved_drive_slow(&t);
    saved_send(&t, SAVED_WRITE_FUA, true);
    qtest_qmp_assert_success(t.qts, "{ 'execute': 'migrate', 'arguments': "
                             "{ 'uri': 'exec:cat > /dev/null' } }");
    saved_wait(t.qts, "failed");

    qtest_qmp_assert_success(t.qts, "{ 'execute': 'cont' }");
    saved_done(&t, SAVED_WRITE_FUA);
    io_both(&t, 10);
    flush_test_end(&t);
    qtest_quit(t.qts);
    saved_check_disk(disk, SAVED_WRITE_FUA, was);
    unlink(disk);
}

/* A VM that is only paused has each answer too, and none twice. */
static void nvmetest_paused(void *obj, void *data, QGuestAllocator *alloc)
{
    g_autofree uint8_t *was = g_malloc(SAVED_MIB * MiB);

    saved_pattern(was, SAVED_MIB * MiB);
    for (SavedKind kind = 0; kind < SAVED_STALLED; kind++) {
        g_autofree char *disk = saved_disk();
        g_autofree char *cmdline = saved_command_line(disk, false, false);
        FlushTest t = {};

        g_test_message("%s", saved_names[kind]);
        saved_vm_start(&t, cmdline);
        saved_drive_slow(&t);
        saved_send(&t, kind, false);
        for (int i = 0; i < 2; i++) {
            qtest_qmp_assert_success(t.qts, "{ 'execute': 'stop' }");
            g_usleep(50 * 1000);
            qtest_qmp_assert_success(t.qts, "{ 'execute': 'cont' }");
        }
        saved_done(&t, kind);
        if (saved_reads(kind)) {
            saved_check_read(&t, was);
        }
        io_both(&t, 10);
        flush_test_end(&t);
        qtest_quit(t.qts);
        saved_check_disk(disk, kind, was);
        unlink(disk);
    }
}

static void nvme_register_nodes(void)
{
    QOSGraphEdgeOptions opts = {
        .extra_device_opts = "addr=04.0,drive=drv0,serial=foo",
        .before_cmd_line = "-drive id=drv0,if=none,file=null-co://,"
                           "file.read-zeroes=on,format=raw "
                           "-object memory-backend-ram,id=pmr0,"
                           "share=on,size=16",
    };

    add_qpci_address(&opts, &(QPCIAddress) { .devfn = QPCI_DEVFN(4, 0) });

    qos_node_create_driver("nvme", nvme_create);
    qos_node_consumes("nvme", "pci-bus", &opts);
    qos_node_produces("nvme", "pci-device");

    qos_add_test("oob-cmb-access", "nvme", nvmetest_oob_cmb_test, &(QOSGraphTestOptions) {
        .edge.extra_device_opts = "cmb_size_mb=2"
    });

    qos_add_test("pmr-test-access", "nvme", nvmetest_pmr_reg_test,
                 &(QOSGraphTestOptions) {
        .edge.extra_device_opts = "pmrdev=pmr0"
    });

    qos_add_test("reg-read", "nvme", nvmetest_reg_read_test, NULL);

    qos_add_test("migrate", "nvme", test_migrate, NULL);

    qos_add_test("enospc-pauses", "nvme", nvmetest_enospc_pauses,
                 &(QOSGraphTestOptions) {
        .edge.extra_device_opts = "id=nvme0",
        .edge.after_cmd_line = ERR_DRIVE("28", "pauses"),
    });

    qos_add_test("enospc-reset", "nvme", nvmetest_enospc_reset,
                 &(QOSGraphTestOptions) {
        .edge.extra_device_opts = "id=nvme0",
        .edge.after_cmd_line = ERR_DRIVE("28", "reset"),
    });

    qos_add_test("eio-reports", "nvme", nvmetest_eio_reports,
                 &(QOSGraphTestOptions) {
        .edge.extra_device_opts = "id=nvme0",
        .edge.after_cmd_line = ERR_DRIVE("5", "reports"),
    });

    qos_add_test("flush-order", "nvme", nvmetest_flush_order,
                 &(QOSGraphTestOptions) {
        .edge.extra_device_opts = "id=nvme0",
        .edge.after_cmd_line = FLUSH_DRIVE("flush-order", ""),
    });

    qos_add_test("flush-kinds", "nvme", nvmetest_flush_kinds,
                 &(QOSGraphTestOptions) {
        .edge.extra_device_opts = "id=nvme0",
        .edge.after_cmd_line = FLUSH_DRIVE("flush-kinds", ""),
    });

    qos_add_test("flush-failed-write", "nvme", nvmetest_flush_failed_write,
                 &(QOSGraphTestOptions) {
        .edge.extra_device_opts = "id=nvme0",
        .edge.after_cmd_line = FLUSH_DRIVE("flush-failed-write", FLUSH_FAILED_WRITE("5")),
    });

    qos_add_test("flush-held-write", "nvme", nvmetest_flush_held_write,
                 &(QOSGraphTestOptions) {
        .edge.extra_device_opts = "id=nvme0",
        .edge.after_cmd_line = FLUSH_DRIVE("flush-held-write", FLUSH_FAILED_WRITE("28")),
    });

    qos_add_test("flush-held-reset", "nvme", nvmetest_flush_held_reset,
                 &(QOSGraphTestOptions) {
        .edge.extra_device_opts = "id=nvme0",
        .edge.after_cmd_line = FLUSH_DRIVE("flush-held-reset", FLUSH_FAILED_WRITE("28")),
    });

    qos_add_test("flush-cancel", "nvme", nvmetest_flush_cancel,
                 &(QOSGraphTestOptions) {
        .edge.extra_device_opts = "id=flush-cancel",
    });

    qos_add_test("flush-reset", "nvme", nvmetest_flush_reset,
                 &(QOSGraphTestOptions) {
        .edge.extra_device_opts = "id=flush-reset",
    });

    qos_add_test("flush-saved", "nvme", nvmetest_flush_saved,
                 &(QOSGraphTestOptions) {
        .edge.extra_device_opts = "id=flush-saved",
    });

    for (uintptr_t kind = 0; kind < SAVED_KINDS; kind++) {
        qos_add_test(saved_names[kind], "nvme", nvmetest_saved,
                     &(QOSGraphTestOptions) {
            .edge.extra_device_opts = "id=nvme-saved",
            .arg = (void *)kind,
        });
    }
    for (int i = 0; i < ARRAY_SIZE(saved_running); i++) {
        g_autofree char *name = g_strdup_printf("%s-running",
                                                saved_names[saved_running[i]]);

        qos_add_test(name, "nvme", nvmetest_saved_running,
                     &(QOSGraphTestOptions) {
            .edge.extra_device_opts = "id=nvme-saved-running",
            .arg = (void *)(uintptr_t)saved_running[i],
        });
    }
    qos_add_test("saved-full", "nvme", nvmetest_saved_full,
                 &(QOSGraphTestOptions) {
        .edge.extra_device_opts = "id=nvme-saved-full",
    });
    qos_add_test("paused", "nvme", nvmetest_paused,
                 &(QOSGraphTestOptions) {
        .edge.extra_device_opts = "id=nvme-paused",
    });

    qos_add_test("trim-slow", "nvme", nvmetest_trim_slow,
                 &(QOSGraphTestOptions) {
        .edge.extra_device_opts = "id=nvme0",
        .edge.after_cmd_line = TRIM_DRIVE,
    });

    qos_add_test("stall", "nvme", nvmetest_stall,
                 &(QOSGraphTestOptions) {
        .edge.extra_device_opts = "id=nvme0",
        .edge.after_cmd_line = FLUSH_DRIVE("stall", ""),
    });
    qos_add_test("stall-stop", "nvme", nvmetest_stall_stop,
                 &(QOSGraphTestOptions) {
        .edge.extra_device_opts = "id=stall-stop",
    });
    qos_add_test("stall-save", "nvme", nvmetest_stall_save,
                 &(QOSGraphTestOptions) {
        .edge.extra_device_opts = "id=stall-save",
    });
    qos_add_test("stall-unsaved", "nvme", nvmetest_stall_unsaved,
                 &(QOSGraphTestOptions) {
        .edge.extra_device_opts = "id=nvme0",
        .edge.after_cmd_line = FLUSH_DRIVE("stall-unsaved", ""),
    });
    qos_add_test("stall-end", "nvme", nvmetest_stall_end,
                 &(QOSGraphTestOptions) {
        .edge.extra_device_opts = "id=nvme0",
        .edge.after_cmd_line = FLUSH_DRIVE("stall-end", ""),
    });

    qos_add_test("largest-command", "nvme", nvmetest_largest_command,
                 &(QOSGraphTestOptions) {
        .edge.extra_device_opts = "id=largest-command",
    });

    qos_add_test("doorbells-together", "nvme", nvmetest_doorbells_together,
                 &(QOSGraphTestOptions) {
        .edge.extra_device_opts = "id=doorbells-together",
    });

    qos_add_test("doorbells-any", "nvme", nvmetest_doorbells_any,
                 &(QOSGraphTestOptions) {
        .edge.extra_device_opts = "id=doorbells-any",
    });

    qos_add_test("doorbell-run-on", "nvme", nvmetest_doorbell_run_on,
                 &(QOSGraphTestOptions) {
        .edge.extra_device_opts = "id=doorbell-run-on",
    });

    qos_add_test("doorbell-saved", "nvme", nvmetest_doorbell_saved,
                 &(QOSGraphTestOptions) {
        .edge.extra_device_opts = "id=doorbell-saved",
    });

    qos_add_test("read-ahead", "nvme", nvmetest_read_ahead,
                 &(QOSGraphTestOptions) {
        .edge.extra_device_opts = "id=nvme-ahead",
    });
    qos_add_test("read-ahead-slow-disk", "nvme",
                 nvmetest_read_ahead_slow_disk, &(QOSGraphTestOptions) {
        .edge.extra_device_opts = "id=nvme-ahead",
    });
    qos_add_test("read-ahead-unplug", "nvme", nvmetest_read_ahead_unplug,
                 &(QOSGraphTestOptions) {
        .edge.extra_device_opts = "id=nvme0",
    });

#ifdef CONFIG_TRACE_LOG
    qos_add_test("doorbells-noted", "nvme", nvmetest_doorbells_noted,
                 &(QOSGraphTestOptions) {
        .edge.extra_device_opts = "id=doorbells-noted",
    });

    qos_add_test("answer-at-once", "nvme", nvmetest_answer_at_once,
                 &(QOSGraphTestOptions) {
        .edge.extra_device_opts = "id=nvme0",
        .edge.after_cmd_line = FLUSH_DRIVE("answer-at-once", ""),
    });
#endif
}

libqos_init(nvme_register_nodes);

/*
 * QTest for the PowerMac screamer (AWACS) sound chip register interface
 *
 * Local experiment (forward-port of Mark Cave-Ayland's screamer), not for
 * upstream.
 *
 * No firmware runs under qtest, so the test finds macio on the PCI bus and
 * maps its BAR itself. Then it checks:
 *  - codec status: manufacturer/revision/valid bits and jack sense
 *  - codec register readback (codec reg 7 readback mode)
 *  - sound control register: rate bits, PORTCHG write-1-to-clear
 *  - the status IRQ follows PORTCHG && IEPC
 *  - a DBDMA completion pulses the TX DMA IRQ rather than leaving it high
 *
 * Interrupts: on g3beige the Heathrow PIC latches an event bit on each
 * rising edge (for these lines) and shows the current level separately, so
 * a pulse reads as "event set, level low". On mac99 (OpenPIC) the
 * screamer's outputs are intercepted, which only shows the current level.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "libqtest.h"
#include "qobject/qdict.h"

#define MACIO_BAR           0x81000000u

/* offsets in the macio BAR */
#define HEATHROW_PIC        0x00000
#define DBDMA_BASE          0x08000
#define SCREAMER_BASE       0x14000

/* screamer registers (one every 16 bytes, little endian) */
#define SND_CTRL            0x00
#define CODEC_CTRL          0x10
#define CODEC_STAT          0x20

#define SND_CTRL_PORTCHG    (1u << 12)
#define SND_CTRL_IEPC       (1u << 14)
#define CODEC_CTRL_MASKECMD (1u << 24)
#define CODEC_STAT_ID       0x00403100u /* valid, revision 3, Crystal */

/* DBDMA channel registers (little endian) */
#define DBDMA_CH(n)         (DBDMA_BASE + ((n) << 7))
#define DBDMA_CONTROL       0x00
#define DBDMA_STATUS        0x04
#define DBDMA_CMDPTR_LO     0x0c
#define DBDMA_BRANCH_SEL    0x14
#define DBDMA_RUN           0x8000
#define DBDMA_ACTIVE        0x0400
#define OUTPUT_LAST         0x1000
#define DBDMA_STOP_CMD      0x7000
#define INTR_ALWAYS         0x0030
#define BR_IFSET            0x0004

#define SCREAMER_TX_CHANNEL 0x10

/* Heathrow: IRQs 0-31 are in the second register bank */
#define HEATHROW_EVENTS     0x20
#define HEATHROW_LEVELS     0x2c
#define OLDWORLD_SCREAMER_IRQ        17
#define OLDWORLD_SCREAMER_TX_DMA_IRQ 8

/* guest RAM used by the DMA test */
#define DESC_ADDR           0x10000
#define DATA_ADDR           0x20000

typedef struct {
    const char *machine;
    uint32_t conf_addr;     /* PCI host bridge config address register */
    uint32_t conf_data;     /* and data register */
    bool heathrow;          /* old world: observe IRQs via the Heathrow PIC */
} ScreamerTestMachine;

static const ScreamerTestMachine machines[] = {
    { "g3beige", 0xfec00000, 0xfee00000, true },
    { "mac99",   0xf2800000, 0xf2c00000, false },
};

typedef struct {
    QTestState *qts;
    const ScreamerTestMachine *m;
} ScreamerTest;

/* little-endian MMIO, as the guest does it with stwbrx/lwbrx */
static void le_write(ScreamerTest *t, uint32_t addr, uint32_t val)
{
    qtest_writel(t->qts, addr, bswap32(val));
}

static uint32_t le_read(ScreamerTest *t, uint32_t addr)
{
    return bswap32(qtest_readl(t->qts, addr));
}

/* PCI config space through the host bridge ("type 1" style address) */
static uint32_t pci_cfg_read(ScreamerTest *t, int devfn, int reg)
{
    le_write(t, t->m->conf_addr, 0x80000000u | (devfn << 8) | reg);
    return le_read(t, t->m->conf_data);
}

static void pci_cfg_write(ScreamerTest *t, int devfn, int reg, uint32_t val)
{
    le_write(t, t->m->conf_addr, 0x80000000u | (devfn << 8) | reg);
    le_write(t, t->m->conf_data, val);
}

static void map_macio(ScreamerTest *t)
{
    int devfn;

    for (devfn = 0; devfn < 256; devfn += 8) {
        uint32_t id = pci_cfg_read(t, devfn, 0x00);
        uint32_t class = pci_cfg_read(t, devfn, 0x08) >> 16;

        if ((id & 0xffff) == 0x106b && class == 0xff00) {
            pci_cfg_write(t, devfn, 0x10, MACIO_BAR);
            pci_cfg_write(t, devfn, 0x04,
                          pci_cfg_read(t, devfn, 0x04) | 0x6); /* mem, master */
            g_assert_cmphex(pci_cfg_read(t, devfn, 0x10) & ~0xfu, ==,
                            MACIO_BAR);
            return;
        }
    }
    g_assert_not_reached();
}

static ScreamerTest *screamer_start(const void *data)
{
    ScreamerTest *t = g_new0(ScreamerTest, 1);

    t->m = data;
    t->qts = qtest_initf("-M %s -audiodev none,id=snd0 "
                         "-global screamer.audiodev=snd0", t->m->machine);
    map_macio(t);
    if (!t->m->heathrow) {
        qtest_irq_intercept_out_named(t->qts, "screamer", "sysbus-irq");
    }
    return t;
}

static void screamer_stop(ScreamerTest *t)
{
    qtest_quit(t->qts);
    g_free(t);
}

static void scr_write(ScreamerTest *t, uint32_t reg, uint32_t val)
{
    le_write(t, MACIO_BAR + SCREAMER_BASE + reg, val);
}

static uint32_t scr_read(ScreamerTest *t, uint32_t reg)
{
    return le_read(t, MACIO_BAR + SCREAMER_BASE + reg);
}

static void codec_write(ScreamerTest *t, int reg, uint32_t val)
{
    scr_write(t, CODEC_CTRL, (reg << 12) | (val & 0xfff));
}

static void set_jack_sense(ScreamerTest *t, int val)
{
    qtest_qmp_assert_success(t->qts,
        "{ 'execute': 'qom-set', 'arguments': { 'path': 'screamer', "
        "'property': 'jack-sense', 'value': %d } }", val);
}

/* current level of the screamer status IRQ */
static bool status_irq(ScreamerTest *t)
{
    if (t->m->heathrow) {
        return le_read(t, MACIO_BAR + HEATHROW_PIC + HEATHROW_LEVELS) &
               (1u << OLDWORLD_SCREAMER_IRQ);
    }
    return qtest_get_irq(t->qts, 0);
}

static void test_codec_status(const void *data)
{
    ScreamerTest *t = screamer_start(data);

    g_assert_cmphex(scr_read(t, CODEC_STAT), ==, CODEC_STAT_ID);

    set_jack_sense(t, 0x5);
    g_assert_cmphex(scr_read(t, CODEC_STAT), ==, CODEC_STAT_ID | 0x5);
    set_jack_sense(t, 0xf);
    g_assert_cmphex(scr_read(t, CODEC_STAT), ==, CODEC_STAT_ID | 0xf);

    /* the busy bit (a codec write in progress) always reads clear */
    scr_write(t, CODEC_CTRL, CODEC_CTRL_MASKECMD | 0x1123);
    g_assert_cmphex(scr_read(t, CODEC_CTRL), ==, 0x1123);

    screamer_stop(t);
}

static void test_codec_readback(const void *data)
{
    ScreamerTest *t = screamer_start(data);
    uint32_t vals[7];
    int i;

    for (i = 0; i < 7; i++) {
        vals[i] = (0x0a5 + i * 0x111) & 0xfff;
        codec_write(t, i, vals[i]);
    }
    /* reg 1: recalibration (bit 2) completes at once, so reads back clear */
    codec_write(t, 1, 0x280 | 0x4);
    vals[1] = 0x280;

    for (i = 0; i < 7; i++) {
        codec_write(t, 7, (i << 1) | 1);     /* readback register i */
        g_assert_cmphex(scr_read(t, CODEC_STAT), ==, vals[i]);
    }

    /* readback off: the status register again */
    codec_write(t, 7, 0);
    g_assert_cmphex(scr_read(t, CODEC_STAT), ==, CODEC_STAT_ID);

    screamer_stop(t);
}

static void test_control_portchg(const void *data)
{
    ScreamerTest *t = screamer_start(data);

    /* rate and subframe bits read back */
    scr_write(t, SND_CTRL, 0x311);
    g_assert_cmphex(scr_read(t, SND_CTRL), ==, 0x311);

    /* PORTCHG can't be set by software */
    scr_write(t, SND_CTRL, SND_CTRL_PORTCHG);
    g_assert_cmphex(scr_read(t, SND_CTRL), ==, 0);
    g_assert_false(status_irq(t));

    /* a jack change sets it; with IEPC clear there is no interrupt */
    set_jack_sense(t, 4);
    g_assert_cmphex(scr_read(t, SND_CTRL), ==, SND_CTRL_PORTCHG);
    g_assert_false(status_irq(t));

    /* enabling IEPC with PORTCHG pending raises it (level) */
    scr_write(t, SND_CTRL, SND_CTRL_IEPC);
    g_assert_cmphex(scr_read(t, SND_CTRL), ==,
                    SND_CTRL_IEPC | SND_CTRL_PORTCHG);
    g_assert_true(status_irq(t));

    /* writing 0 to PORTCHG keeps it */
    scr_write(t, SND_CTRL, SND_CTRL_IEPC | 0x100);
    g_assert_cmphex(scr_read(t, SND_CTRL), ==,
                    SND_CTRL_IEPC | SND_CTRL_PORTCHG | 0x100);
    g_assert_true(status_irq(t));

    /* writing back what was read (as Linux does) clears it and the IRQ */
    scr_write(t, SND_CTRL, scr_read(t, SND_CTRL));
    g_assert_cmphex(scr_read(t, SND_CTRL), ==, SND_CTRL_IEPC | 0x100);
    g_assert_false(status_irq(t));

    /* with IEPC set, a change interrupts straight away */
    set_jack_sense(t, 0);
    g_assert_true(status_irq(t));
    scr_write(t, SND_CTRL, SND_CTRL_IEPC | SND_CTRL_PORTCHG);
    g_assert_false(status_irq(t));

    /* setting the same value isn't a change */
    set_jack_sense(t, 0);
    g_assert_cmphex(scr_read(t, SND_CTRL), ==, SND_CTRL_IEPC);
    g_assert_false(status_irq(t));

    screamer_stop(t);
}

static void write_desc(ScreamerTest *t, uint32_t addr, uint16_t req_count,
                       uint16_t command, uint32_t phy_addr)
{
    uint8_t d[16] = { 0 };

    stw_le_p(&d[0], req_count);
    stw_le_p(&d[2], command);
    stl_le_p(&d[4], phy_addr);
    qtest_memwrite(t->qts, addr, d, sizeof(d));
}

static void test_dma_irq_pulse(const void *data)
{
    ScreamerTest *t = screamer_start(data);
    uint32_t ch = MACIO_BAR + DBDMA_CH(SCREAMER_TX_CHANNEL);
    uint8_t done[16];
    int i;

    /* one 256-byte output command that always interrupts, then stop */
    write_desc(t, DESC_ADDR, 0x100, OUTPUT_LAST | INTR_ALWAYS, DATA_ADDR);
    write_desc(t, DESC_ADDR + 16, 0, DBDMA_STOP_CMD, 0);

    le_write(t, ch + DBDMA_CMDPTR_LO, DESC_ADDR);
    le_write(t, ch + DBDMA_CONTROL, (DBDMA_RUN << 16) | DBDMA_RUN);

    /* DBDMA runs from a bottom half: wait for the completion write-back */
    for (i = 0; i < 1000; i++) {
        qtest_memread(t->qts, DESC_ADDR, done, sizeof(done));
        if (lduw_le_p(&done[14])) {
            break;
        }
        g_usleep(1000);
    }
    /* completed: status written with RUN and ACTIVE, nothing left over */
    g_assert_cmphex(lduw_le_p(&done[14]) & (DBDMA_RUN | DBDMA_ACTIVE), ==,
                    DBDMA_RUN | DBDMA_ACTIVE);
    g_assert_cmphex(lduw_le_p(&done[12]), ==, 0);

    if (t->m->heathrow) {
        uint32_t bit = 1u << OLDWORLD_SCREAMER_TX_DMA_IRQ;

        /* raised (event latched) and lowered again (level clear) */
        g_assert_true(le_read(t, MACIO_BAR + HEATHROW_PIC + HEATHROW_EVENTS) &
                      bit);
        g_assert_false(le_read(t, MACIO_BAR + HEATHROW_PIC + HEATHROW_LEVELS) &
                       bit);
    } else {
        /* only the final level is visible: not left high */
        g_assert_false(qtest_get_irq(t->qts, 1));
    }

    screamer_stop(t);
}

/*
 * DBDMA device status bits S0-S7 are set by software through CONTROL's
 * mask/value halves and tested by BR_IFSET. Mac OS 9 stops sound input
 * this way: it sets S0 so the running INPUT_MORE branches to a STOP, then
 * waits for ACTIVE to clear (it hung at boot when S0 writes were ignored).
 */
static void test_dbdma_devstat(const void *data)
{
    ScreamerTest *t = screamer_start(data);
    uint32_t ch = MACIO_BAR + DBDMA_CH(SCREAMER_TX_CHANNEL);
    uint8_t d[16];
    int i;

    /* set S0 and S2, then clear S0: masked bits only, RUN untouched */
    le_write(t, ch + DBDMA_CONTROL, (0xffu << 16) | 0x05);
    g_assert_cmphex(le_read(t, ch + DBDMA_STATUS), ==, 0x05);
    le_write(t, ch + DBDMA_CONTROL, (0x01u << 16) | 0x00);
    g_assert_cmphex(le_read(t, ch + DBDMA_STATUS), ==, 0x04);

    /*
     * With S0 set and BRANCH_SEL selecting S0, the first command branches
     * over the second one to a STOP.
     */
    write_desc(t, DESC_ADDR, 0x100, OUTPUT_LAST | BR_IFSET, DATA_ADDR);
    stl_le_p(d, DESC_ADDR + 48);
    qtest_memwrite(t->qts, DESC_ADDR + 8, d, 4);         /* branch target */
    write_desc(t, DESC_ADDR + 16, 0x100, OUTPUT_LAST, DATA_ADDR);
    write_desc(t, DESC_ADDR + 32, 0, DBDMA_STOP_CMD, 0);
    write_desc(t, DESC_ADDR + 48, 0, DBDMA_STOP_CMD, 0);

    le_write(t, ch + DBDMA_BRANCH_SEL, (0x01u << 16) | 0x01);
    le_write(t, ch + DBDMA_CONTROL, (0x01u << 16) | 0x01);
    le_write(t, ch + DBDMA_CMDPTR_LO, DESC_ADDR);
    le_write(t, ch + DBDMA_CONTROL, (DBDMA_RUN << 16) | DBDMA_RUN);

    for (i = 0; i < 1000; i++) {
        if (!(le_read(t, ch + DBDMA_STATUS) & DBDMA_ACTIVE)) {
            break;
        }
        g_usleep(1000);
    }
    g_assert_cmphex(le_read(t, ch + DBDMA_STATUS) & DBDMA_ACTIVE, ==, 0);
    g_assert_cmphex(le_read(t, ch + DBDMA_CMDPTR_LO), ==, DESC_ADDR + 48);

    qtest_memread(t->qts, DESC_ADDR, d, sizeof(d));
    g_assert_cmphex(lduw_le_p(&d[14]) & 0xff, ==, 0x05);   /* ran, S0|S2 */
    qtest_memread(t->qts, DESC_ADDR + 16, d, sizeof(d));
    g_assert_cmphex(lduw_le_p(&d[14]), ==, 0);              /* skipped */

    screamer_stop(t);
}

static void add_tests(const ScreamerTestMachine *m)
{
    static const struct {
        const char *name;
        void (*fn)(const void *);
    } tests[] = {
        { "codec-status", test_codec_status },
        { "codec-readback", test_codec_readback },
        { "control-portchg", test_control_portchg },
        { "dma-irq-pulse", test_dma_irq_pulse },
        { "dbdma-devstat", test_dbdma_devstat },
    };
    int i;

    for (i = 0; i < ARRAY_SIZE(tests); i++) {
        g_autofree char *path = g_strdup_printf("screamer/%s/%s",
                                                m->machine, tests[i].name);
        qtest_add_data_func(path, m, tests[i].fn);
    }
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    add_tests(&machines[0]);
    /* on ppc64, mac99 has a 970 and the U3 bridges instead */
    if (!strcmp(qtest_get_arch(), "ppc")) {
        add_tests(&machines[1]);
    }

    return g_test_run();
}

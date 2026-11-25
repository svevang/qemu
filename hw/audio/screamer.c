/*
 * QEMU PowerMac Awacs Screamer device support
 *
 * Copyright (c) 2016 Mark Cave-Ayland
 *
 * Forward-ported to current QEMU APIs as a local experiment (not for
 * upstream).
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/log.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/audio/screamer.h"
#include "hw/ppc/mac_dbdma.h"
#include "system/dma.h"
#include "system/runstate.h"
#include "migration/vmstate.h"
#include "trace.h"

/* chip registers */
#define SND_CTRL_REG   0x0
#define CODEC_CTRL_REG 0x1
#define CODEC_STAT_REG 0x2
#define CLIP_CNT_REG   0x3
#define BYTE_SWAP_REG  0x4
#define FRAME_CNT_REG  0x5

#define CODEC_CTRL_MASKECMD        (0x1 << 24)
#define CODEC_CTRL1_RECALIBRATE    0x4

#define CODEC_STAT_MANUFACTURER_CRYSTAL    0x100
#define CODEC_STAT_AWACS_REVISION          0x3000
#define CODEC_STAT_MASK_VALID              (0x1 << 22)

/* SND_CTRL bits 8-10 select the sample rate */
static const uint32_t screamer_rates[8] = {
    44100, 29400, 22050, 17640, 14700, 11025, 8820, 7350
};
#define SND_CTRL_RATE(v)   screamer_rates[((v) & 0x700) >> 8]

/* Copy a DBDMA output request into the ring and complete it */
static void pmac_screamer_tx_transfer(DBDMA_io *io)
{
    ScreamerState *s = io->opaque;
    uint32_t wpos = (s->rpos + s->count) % SCREAMER_BUFFER_SIZE;
    uint32_t first = MIN((uint32_t)io->len, SCREAMER_BUFFER_SIZE - wpos);

    trace_screamer_dma_tx(io->addr, io->len, s->count);

    dma_memory_read(&address_space_memory, io->addr, &s->buf[wpos],
                    first, MEMTXATTRS_UNSPECIFIED);
    if (first < io->len) {
        dma_memory_read(&address_space_memory, io->addr + first, s->buf,
                        io->len - first, MEMTXATTRS_UNSPECIFIED);
    }
    s->count += io->len;

    /* Indicate success */
    io->len = 0;

    /* Finish: may chain straight into the next command */
    io->dma_end(io);
}

static void pmac_screamer_tx(DBDMA_io *io)
{
    ScreamerState *s = io->opaque;

    if (s->count + io->len > SCREAMER_BUFFER_SIZE) {
        /*
         * Not enough room yet, so defer completion until the audio
         * callback has played enough. The channel stays "processing"
         * meanwhile, so the DBDMA engine won't start another command.
         */
        memcpy(&s->io, io, sizeof(DBDMA_io));
        trace_screamer_dma_tx_defer(io->len, s->count);
        return;
    }

    pmac_screamer_tx_transfer(io);
}

static void pmac_screamer_flush(DBDMA_io *io)
{
    ScreamerState *s = io->opaque;
    DBDMA_channel *ch = io->channel;
    dbdma_cmd *current = &ch->current;
    uint16_t mask = ch->regs[DBDMA_CONTROL] >> 16;
    uint16_t value = ch->regs[DBDMA_CONTROL] & 0xffff;
    uint16_t cmd;

    trace_screamer_dma_flush(ch->channel);

    /*
     * The flush hook also runs when the guest stops the channel (clears
     * RUN or sets PAUSE). Drop any deferred request then: otherwise it
     * would be completed later from stale guest memory, possibly after
     * the guest has reprogrammed the channel for a new stream, and its
     * "processing" flag would keep the channel from starting again.
     */
    if (s->io.len && s->io.channel == ch &&
        (((mask & RUN) && !(value & RUN)) || ((mask & PAUSE) && (value & PAUSE)))) {
        trace_screamer_dma_tx_drop(s->io.len);
        s->io.len = 0;
        ch->io.processing = false;
    }

    cmd = le16_to_cpu(current->command) & COMMAND_MASK;
    if (cmd == OUTPUT_MORE || cmd == OUTPUT_LAST ||
        cmd == INPUT_MORE || cmd == INPUT_LAST) {
        current->xfer_status = cpu_to_le16(ch->regs[DBDMA_STATUS]);
        current->res_count = cpu_to_le16(io->len);

        dma_memory_write(&address_space_memory, ch->regs[DBDMA_CMDPTR_LO],
                         &ch->current, sizeof(dbdma_cmd),
                         MEMTXATTRS_UNSPECIFIED);
    }
}

static void pmac_screamer_rx(DBDMA_io *io)
{
    ScreamerState *s = io->opaque;
    DBDMAState *dbs = s->dbdma;
    DBDMA_channel *ch = &dbs->channels[s->rx_channel];

    trace_screamer_dma_rx(io->addr, io->len);

    /*
     * Capture is not implemented. FIXME (from the original WIP): stop the
     * channel after updating with status to stop MacOS 9 freezing.
     */
    ch->regs[DBDMA_STATUS] = 0x0;

    io->dma_end(io);
}

/*
 * The DBDMA engine only ever raises a channel IRQ, it never lowers it.
 * Real DBDMA interrupts are per-completion pulses, and the old-world
 * Heathrow PIC reports raw line levels (Linux's pmac_pic_get_irq() ORs in
 * the LEVEL register for every line), so a line left high causes an
 * interrupt storm in the guest. Turn each raise into a pulse.
 */
static void screamer_dbdma_irq(void *opaque, int n, int level)
{
    ScreamerState *s = opaque;

    if (level) {
        qemu_irq_pulse(n ? s->dma_rx_irq : s->dma_tx_irq);
    }
}

void macio_screamer_register_dma(ScreamerState *s, void *dbdma,
                                 int txchannel, int rxchannel)
{
    DeviceState *dev = DEVICE(s);

    s->dbdma = dbdma;
    s->tx_channel = txchannel;
    s->rx_channel = rxchannel;
    DBDMA_register_channel(dbdma, txchannel,
                           qdev_get_gpio_in_named(dev, "dbdma-irq", 0),
                           pmac_screamer_tx, pmac_screamer_flush, s);
    DBDMA_register_channel(dbdma, rxchannel,
                           qdev_get_gpio_in_named(dev, "dbdma-irq", 1),
                           pmac_screamer_rx, pmac_screamer_flush, s);
}

static void screamer_out_cb(void *opaque, int avail)
{
    ScreamerState *s = opaque;

    /* Play as much as the backend takes, handling ring wrap-around */
    while (avail > 0 && s->count > 0) {
        uint32_t chunk = MIN(s->count, SCREAMER_BUFFER_SIZE - s->rpos);
        size_t len;

        chunk = MIN(chunk, (uint32_t)avail);
        len = audio_be_write(s->audio_be, s->voice, &s->buf[s->rpos], chunk);
        trace_screamer_audio_write(s->rpos, s->count, len);
        if (!len) {
            break;
        }
        s->rpos = (s->rpos + len) % SCREAMER_BUFFER_SIZE;
        s->count -= len;
        avail -= len;
    }

    /* Resume a deferred request as soon as it fits */
    if (s->io.len && s->count + s->io.len <= SCREAMER_BUFFER_SIZE) {
        DBDMA_io io = s->io;

        s->io.len = 0;
        trace_screamer_dma_tx_resume(io.len);
        pmac_screamer_tx_transfer(&io);
    }
}

/* (Re)open the output voice, but only if the stream format changed */
static void screamer_update_settings(ScreamerState *s, bool force)
{
    bool big_endian = !s->regs[BYTE_SWAP_REG];
    struct audsettings as = {
        .freq = s->rate,
        .nchannels = 2,
        .fmt = AUDIO_FORMAT_S16,
        .big_endian = big_endian,
    };

    if (!force && s->voice && s->big_endian == big_endian &&
        (uint32_t)s->voice_rate == s->rate) {
        return;
    }

    s->voice = audio_be_open_out(s->audio_be, s->voice, "screamer", s,
                                 screamer_out_cb, &as);
    if (!s->voice) {
        qemu_log_mask(LOG_GUEST_ERROR, "screamer: could not open voice\n");
        return;
    }
    s->voice_rate = s->rate;
    s->big_endian = big_endian;
    trace_screamer_set_format(s->rate, big_endian);

    audio_be_set_active_out(s->audio_be, s->voice, true);
}

/*
 * Codec register 1 mute bits and the per-output volume registers, as in
 * Linux sound/ppc/awacs.h. Output A (headphone/line out, Linux "Master")
 * uses register 2; output C (speaker) uses register 4. Volume registers
 * hold attenuation: right in bits 0-3, left in bits 6-9.
 */
#define CODEC_REG1_CMUTE   (1 << 7)    /* output C (speaker) mute */
#define CODEC_REG1_AMUTE   (1 << 9)    /* output A (headphone) mute */
#define CODEC_VOL_A        0x2
#define CODEC_VOL_C        0x4
#define CODEC_ATT_RIGHT(v) ((v) & 0xf)
#define CODEC_ATT_LEFT(v)  (((v) >> 6) & 0xf)

static void screamer_update_volume(ScreamerState *s)
{
    uint32_t r1 = s->codec_ctrl_regs[0x1];
    bool a_on = !(r1 & CODEC_REG1_AMUTE);
    bool c_on = !(r1 & CODEC_REG1_CMUTE);
    uint8_t att_l = 0xf, att_r = 0xf;

    /*
     * QEMU has a single output stream: play it at the louder of the
     * unmuted outputs (least attenuation per channel).
     */
    if (a_on) {
        att_l = MIN(att_l, CODEC_ATT_LEFT(s->codec_ctrl_regs[CODEC_VOL_A]));
        att_r = MIN(att_r, CODEC_ATT_RIGHT(s->codec_ctrl_regs[CODEC_VOL_A]));
    }
    if (c_on) {
        att_l = MIN(att_l, CODEC_ATT_LEFT(s->codec_ctrl_regs[CODEC_VOL_C]));
        att_r = MIN(att_r, CODEC_ATT_RIGHT(s->codec_ctrl_regs[CODEC_VOL_C]));
    }

    trace_screamer_set_volume(!a_on && !c_on, att_l, att_r);

    /* 15 steps of attenuation -> 0..255 */
    audio_be_set_volume_out_lr(s->audio_be, s->voice, !a_on && !c_on,
                               (0xf - att_l) * 17, (0xf - att_r) * 17);
}

static void screamer_control_write(ScreamerState *s, uint32_t val)
{
    /* Basic rate selection */
    s->rate = SND_CTRL_RATE(val);
    s->regs[SND_CTRL_REG] = val;

    trace_screamer_control_write(val, s->rate);
    screamer_update_settings(s, false);
}

static void screamer_codec_write(ScreamerState *s, hwaddr addr, uint64_t val)
{
    trace_screamer_codec_write(addr, val);

    if (addr == 0x1) {
        /* Recalibration completes immediately */
        val &= ~CODEC_CTRL1_RECALIBRATE;
    }

    /* Store first so the volume update sees the new value */
    s->codec_ctrl_regs[addr] = val;

    switch (addr) {
    case 0x1:           /* mute bits */
    case CODEC_VOL_A:   /* headphone/line-out attenuation */
    case CODEC_VOL_C:   /* speaker attenuation */
        screamer_update_volume(s);
        break;
    }
}

static uint64_t screamer_read(void *opaque, hwaddr addr, unsigned size)
{
    ScreamerState *s = opaque;
    uint32_t val;

    addr = addr >> 4;
    switch (addr) {
    case SND_CTRL_REG:
        val = s->regs[addr];
        break;
    case CODEC_CTRL_REG:
        val = s->regs[addr] & ~CODEC_CTRL_MASKECMD;
        break;
    case CODEC_STAT_REG:
        if (s->codec_ctrl_regs[7] & 1) {
            /*
             * Read back mode: register number in bits 1-3. The WIP code
             * masked with 0xe, which could index past the 8 registers.
             * Unverified against the datasheet.
             */
            val = s->codec_ctrl_regs[(s->codec_ctrl_regs[7] >> 1) & 0x7];
        } else {
            /* Return status register */
            val = s->regs[addr] & ~0xff00;
            val |= CODEC_STAT_MANUFACTURER_CRYSTAL | CODEC_STAT_AWACS_REVISION |
                   CODEC_STAT_MASK_VALID;
        }
        break;
    case CLIP_CNT_REG:
    case BYTE_SWAP_REG:
    case FRAME_CNT_REG:
        val = s->regs[addr];
        break;
    default:
        qemu_log_mask(LOG_UNIMP,
                      "screamer: Unimplemented register read "
                      "reg 0x%" HWADDR_PRIx " size 0x%x\n", addr, size);
        val = 0;
        break;
    }

    trace_screamer_read(addr, val);
    return val;
}

static void screamer_write(void *opaque, hwaddr addr,
                           uint64_t val, unsigned size)
{
    ScreamerState *s = opaque;
    uint32_t codec_addr;

    addr = addr >> 4;
    trace_screamer_write(addr, val);

    switch (addr) {
    case SND_CTRL_REG:
        screamer_control_write(s, val & 0xffffffff);
        break;
    case CODEC_CTRL_REG:
        s->regs[addr] = val & 0xffffffff;
        codec_addr = (val & 0x7fff) >> 12;
        screamer_codec_write(s, codec_addr, val & 0xfff);
        break;
    case BYTE_SWAP_REG:
        s->regs[addr] = val & 0xffffffff;
        screamer_update_settings(s, false);
        break;
    case CODEC_STAT_REG:
    case CLIP_CNT_REG:
        s->regs[addr] = val & 0xffffffff;
        break;
    default:
        qemu_log_mask(LOG_UNIMP,
                      "screamer: Unimplemented register write "
                      "reg 0x%" HWADDR_PRIx " size 0x%x value 0x%" PRIx64 "\n",
                      addr, size, val);
        break;
    }
}

static const MemoryRegionOps screamer_ops = {
    .read = screamer_read,
    .write = screamer_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static void screamer_reset_hold(Object *obj, ResetType type)
{
    ScreamerState *s = SCREAMER(obj);

    memset(s->regs, 0, sizeof(s->regs));
    memset(s->codec_ctrl_regs, 0, sizeof(s->codec_ctrl_regs));
    memset(&s->io, 0, sizeof(s->io));

    s->rate = 44100;
    s->rpos = 0;
    s->count = 0;
    s->resume_deferred = false;

    screamer_update_settings(s, false);
}

/*
 * Migration
 *
 * A deferred TX request is a copy of the DBDMA channel's DBDMA_io and
 * holds pointers (dma_end etc.) that can't be migrated. It hasn't
 * completed and no data was consumed, and the DBDMA channel's current
 * command and registers are migrated by the DBDMA device. So only record
 * that one existed, and once the VM runs again clear the channel's
 * "processing" flag and kick DBDMA: it re-issues the same command into
 * pmac_screamer_tx(). Doing this from a run-state handler rather than
 * post_load avoids depending on the DBDMA device's load order (its own
 * load restores "processing").
 */
static int screamer_pre_save(void *opaque)
{
    ScreamerState *s = opaque;

    s->tx_deferred = s->io.len != 0;
    return 0;
}

static int screamer_post_load(void *opaque, int version_id)
{
    ScreamerState *s = opaque;

    if (s->rpos >= SCREAMER_BUFFER_SIZE || s->count > SCREAMER_BUFFER_SIZE) {
        return -EINVAL;
    }

    s->rate = SND_CTRL_RATE(s->regs[SND_CTRL_REG]);
    memset(&s->io, 0, sizeof(s->io));
    s->resume_deferred = s->tx_deferred;

    screamer_update_settings(s, true);
    screamer_update_volume(s);
    return 0;
}

static void screamer_vm_state_change(void *opaque, bool running,
                                     RunState state)
{
    ScreamerState *s = opaque;
    DBDMAState *dbs = s->dbdma;

    if (!running || !s->resume_deferred || !dbs) {
        return;
    }
    s->resume_deferred = false;
    trace_screamer_migrate_resume(s->tx_channel);
    dbs->channels[s->tx_channel].io.processing = false;
    DBDMA_kick(dbs);
}

static const VMStateDescription vmstate_screamer = {
    .name = "screamer",
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_save = screamer_pre_save,
    .post_load = screamer_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, ScreamerState, 6),
        VMSTATE_UINT32_ARRAY(codec_ctrl_regs, ScreamerState, 8),
        VMSTATE_UINT32(rpos, ScreamerState),
        VMSTATE_UINT32(count, ScreamerState),
        VMSTATE_UINT8_ARRAY(buf, ScreamerState, SCREAMER_BUFFER_SIZE),
        VMSTATE_BOOL(tx_deferred, ScreamerState),
        VMSTATE_END_OF_LIST()
    }
};

static void screamer_unrealize(DeviceState *dev)
{
    ScreamerState *s = SCREAMER(dev);

    if (s->vmstate_change) {
        qemu_del_vm_change_state_handler(s->vmstate_change);
        s->vmstate_change = NULL;
    }
}

static void screamer_realize(DeviceState *dev, Error **errp)
{
    ScreamerState *s = SCREAMER(dev);

    if (!audio_be_check(&s->audio_be, errp)) {
        return;
    }

    s->rate = 44100;
    screamer_update_settings(s, true);
    if (!s->voice) {
        error_setg(errp, "screamer: initializing audio stream failed");
        return;
    }

    s->vmstate_change = qemu_add_vm_change_state_handler(
        screamer_vm_state_change, s);
}

static void screamer_init(Object *obj)
{
    SysBusDevice *d = SYS_BUS_DEVICE(obj);
    ScreamerState *s = SCREAMER(obj);

    memory_region_init_io(&s->mem, obj, &screamer_ops, s, "screamer", 0x1000);
    sysbus_init_mmio(d, &s->mem);
    sysbus_init_irq(d, &s->irq);
    sysbus_init_irq(d, &s->dma_tx_irq);
    sysbus_init_irq(d, &s->dma_rx_irq);
    /* inputs fed by the DBDMA channels, forwarded as pulses */
    qdev_init_gpio_in_named(DEVICE(obj), screamer_dbdma_irq, "dbdma-irq", 2);
}

static const Property screamer_properties[] = {
    DEFINE_AUDIO_PROPERTIES(ScreamerState, audio_be),
};

static void screamer_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    dc->realize = screamer_realize;
    dc->unrealize = screamer_unrealize;
    dc->vmsd = &vmstate_screamer;
    set_bit(DEVICE_CATEGORY_SOUND, dc->categories);
    device_class_set_props(dc, screamer_properties);
    rc->phases.hold = screamer_reset_hold;
}

static const TypeInfo screamer_types[] = {
    {
        .name = TYPE_SCREAMER,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(ScreamerState),
        .instance_init = screamer_init,
        .class_init = screamer_class_init,
    },
};

DEFINE_TYPES(screamer_types)

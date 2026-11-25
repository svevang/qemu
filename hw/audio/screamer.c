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

static void pmac_screamer_tx_transfer(DBDMA_io *io)
{
    ScreamerState *s = io->opaque;

    trace_screamer_dma_tx(io->addr, io->len, s->bpos);

    dma_memory_read(&address_space_memory, io->addr, &s->buf[s->bpos],
                    io->len, MEMTXATTRS_UNSPECIFIED);

    s->bpos += io->len;

    /* Indicate success */
    io->len = 0;

    /* Finish */
    io->dma_end(io);
}

static void pmac_screamer_tx(DBDMA_io *io)
{
    ScreamerState *s = io->opaque;

    if (s->bpos + io->len > SCREAMER_BUFFER_SIZE) {
        /*
         * Not enough space in the buffer, so defer completion until the
         * audio callback has drained it. The channel stays "processing"
         * meanwhile, so the DBDMA engine won't start another command.
         */
        memcpy(&s->io, io, sizeof(DBDMA_io));
        trace_screamer_dma_tx_defer(io->len, s->bpos);
        return;
    }

    s->io.addr = 0;
    s->io.len = 0;

    pmac_screamer_tx_transfer(io);
}

static void pmac_screamer_flush(DBDMA_io *io)
{
    DBDMA_channel *ch = io->channel;
    dbdma_cmd *current = &ch->current;
    uint16_t cmd;

    trace_screamer_dma_flush(ch->channel);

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
    DBDMA_channel *ch = &dbs->channels[0x12];

    trace_screamer_dma_rx(io->addr, io->len);

    /*
     * Capture is not implemented. FIXME (from the original WIP): stop the
     * channel after updating with status to stop MacOS 9 freezing.
     */
    ch->regs[DBDMA_STATUS] = 0x0;

    io->dma_end(io);
}

void macio_screamer_register_dma(ScreamerState *s, void *dbdma,
                                 int txchannel, int rxchannel)
{
    s->dbdma = dbdma;
    DBDMA_register_channel(dbdma, txchannel, s->dma_tx_irq,
                           pmac_screamer_tx, pmac_screamer_flush, s);
    DBDMA_register_channel(dbdma, rxchannel, s->dma_rx_irq,
                           pmac_screamer_rx, pmac_screamer_flush, s);
}

static void screamer_out_cb(void *opaque, int avail)
{
    ScreamerState *s = opaque;
    int n, len;

    if (s->bpos && s->ppos < s->bpos) {
        n = MIN(s->bpos - s->ppos, (unsigned int)avail);
        len = audio_be_write(s->audio_be, s->voice, &s->buf[s->ppos], n);
        trace_screamer_audio_write(s->ppos, s->bpos, len);
        s->ppos += len;
        return;
    }

    if (s->io.len) {
        /* Buffer drained: restart it and complete the deferred request */
        s->bpos = 0;
        s->ppos = 0;
        trace_screamer_dma_tx_resume(s->io.len);
        pmac_screamer_tx_transfer(&s->io);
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

static void screamer_update_volume(ScreamerState *s)
{
    bool muted = s->codec_ctrl_regs[0x1] & 0x80;
    uint8_t att_left = s->codec_ctrl_regs[0x4] & 0xf;
    uint8_t att_right = (s->codec_ctrl_regs[0x4] & 0x3c0) >> 6;

    trace_screamer_set_volume(muted, att_left, att_right);

    audio_be_set_volume_out_lr(s->audio_be, s->voice, muted,
                               (0xf - att_left) << 4,
                               (0xf - att_right) << 4);
}

static void screamer_control_write(ScreamerState *s, uint32_t val)
{
    static const uint32_t rates[8] = {
        44100, 29400, 22050, 17640, 14700, 11025, 8820, 7350
    };

    /* Basic rate selection */
    s->rate = rates[(val & 0x700) >> 8];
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
    case 0x1:   /* mute */
    case 0x4:   /* speaker attenuation */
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
    s->bpos = 0;
    s->ppos = 0;

    screamer_update_settings(s, false);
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
    }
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
}

static const Property screamer_properties[] = {
    DEFINE_AUDIO_PROPERTIES(ScreamerState, audio_be),
};

static void screamer_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    dc->realize = screamer_realize;
    set_bit(DEVICE_CATEGORY_SOUND, dc->categories);
    device_class_set_props(dc, screamer_properties);
    rc->phases.hold = screamer_reset_hold;
    /* No VMState yet (PLAN 2b-2): not migratable */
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

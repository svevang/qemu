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
#include "qemu/timer.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/audio/screamer.h"
#include "hw/ppc/mac_dbdma.h"
#include "system/dma.h"
#include "system/runstate.h"
#include "migration/vmstate.h"
#include "qapi/visitor.h"
#include "qapi/qapi-builtin-type-infos.h"
#include "trace.h"

/* chip registers */
#define SND_CTRL_REG   0x0
#define CODEC_CTRL_REG 0x1
#define CODEC_STAT_REG 0x2
#define CLIP_CNT_REG   0x3
#define BYTE_SWAP_REG  0x4
#define FRAME_CNT_REG  0x5

#define CODEC_CTRL_MASKECMD        (0x1 << 24)

/* sound control register: status bits (write 1 to clear) and enables */
#define SND_CTRL_CNTLERR   (1 << 11)   /* codec error */
#define SND_CTRL_PORTCHG   (1 << 12)   /* port (jack) sense changed */
#define SND_CTRL_IEE       (1 << 13)   /* interrupt on CNTLERR */
#define SND_CTRL_IEPC      (1 << 14)   /* interrupt on PORTCHG */
#define SND_CTRL_W1C       (SND_CTRL_CNTLERR | SND_CTRL_PORTCHG)

/* codec status register: port sense bits */
#define CODEC_STAT_SENSE_MASK      0xf
#define CODEC_CTRL1_RECALIBRATE    0x4

#define CODEC_STAT_MANUFACTURER_CRYSTAL    0x100
#define CODEC_STAT_AWACS_REVISION          0x3000
#define CODEC_STAT_MASK_VALID              (0x1 << 22)

/* Codec register 0 input mux: CD bit 9, mic bit 10, line bit 11 */
#define CODEC_REG0_MUX_MASK   (0x7 << 9)

/* SND_CTRL bits 8-10 select the sample rate */
static const uint32_t screamer_rates[8] = {
    44100, 29400, 22050, 17640, 14700, 11025, 8820, 7350
};
#define SND_CTRL_RATE(v)   screamer_rates[((v) & 0x700) >> 8]

static void screamer_update_volume(ScreamerState *s);
static void screamer_update_input_volume(ScreamerState *s);
static void screamer_set_input_active(ScreamerState *s, bool on);

/* Copy a DBDMA output request into the ring and complete it */
static void pmac_screamer_tx_transfer(DBDMA_io *io)
{
    ScreamerState *s = io->opaque;
    uint32_t wpos = (s->rpos + s->count) % SCREAMER_BUFFER_SIZE;
    uint32_t first = MIN((uint32_t)io->len, SCREAMER_BUFFER_SIZE - wpos);

    trace_screamer_dma_tx(io->addr, io->len, s->count);

    dma_memory_read(s->dma_as, io->addr, &s->buf[wpos],
                    first, MEMTXATTRS_UNSPECIFIED);
    if (first < io->len) {
        dma_memory_read(s->dma_as, io->addr + first, s->buf,
                        io->len - first, MEMTXATTRS_UNSPECIFIED);
    }
    s->count += io->len;

    /* Indicate success */
    io->len = 0;

    /* Finish: may chain straight into the next command */
    io->dma_end(io);
}

/*
 * How far TX DMA may run ahead of playback. Real hardware reads guest
 * memory at the sample rate; Mac OS relies on that and fills its buffers
 * just ahead of the DMA position, so if the whole ring were filled at
 * once DMA would read buffers that hadn't been written yet (an exactly
 * ring-sized dropout when a sound starts). 8 KB is ~46 ms at 44.1 kHz,
 * several audio callback periods.
 */
#define SCREAMER_TX_LATENCY 0x2000

static bool screamer_tx_fits(ScreamerState *s, int len)
{
    return s->count < SCREAMER_TX_LATENCY &&
           s->count + len <= SCREAMER_BUFFER_SIZE;
}

static void pmac_screamer_tx(DBDMA_io *io)
{
    ScreamerState *s = io->opaque;

    if (!screamer_tx_fits(s, io->len)) {
        /*
         * Enough is queued, so defer completion until the audio callback
         * has played some of it. The channel stays "processing"
         * meanwhile, so the DBDMA engine won't start another command.
         */
        memcpy(&s->io, io, sizeof(DBDMA_io));
        trace_screamer_dma_tx_defer(io->len, s->count);
        return;
    }

    pmac_screamer_tx_transfer(io);
}

/*
 * DBDMA flush hooks. They run on a FLUSH command and when the guest stops
 * the channel (clears RUN or sets PAUSE).
 *
 * A request is transferred all at once or not at all, so a deferred
 * request has made no progress: report that (residual = full length) in
 * its command, which is what Mac OS looks at after a flush.
 *
 * On a stop, also drop the deferred request: otherwise it would be
 * completed later from stale guest memory, possibly after the guest has
 * reprogrammed the channel for a new stream, and it would keep the
 * channel busy so it couldn't start again.
 */
static void pmac_screamer_tx_flush(DBDMA_io *io)
{
    ScreamerState *s = io->opaque;

    trace_screamer_dma_flush(s->tx_channel);
    DBDMA_report_progress(io);

    if (DBDMA_flush_stops_channel(io) && s->io.len) {
        trace_screamer_dma_tx_drop(s->io.len);
        s->io.len = 0;
        DBDMA_cancel(io);
    }
}

static void pmac_screamer_rx_flush(DBDMA_io *io)
{
    ScreamerState *s = io->opaque;

    trace_screamer_dma_flush(s->rx_channel);
    DBDMA_report_progress(io);

    if (DBDMA_flush_stops_channel(io)) {
        if (s->rx_io.len) {
            trace_screamer_dma_rx_drop(s->rx_io.len);
            s->rx_io.len = 0;
            DBDMA_cancel(io);
        }
        /* capture stopped: release the input, discard stale samples */
        screamer_set_input_active(s, false);
        s->rx_rpos = 0;
        s->rx_count = 0;
    }
}

/* Copy captured samples from the ring into a DBDMA input request */
static void pmac_screamer_rx_transfer(DBDMA_io *io)
{
    ScreamerState *s = io->opaque;
    uint32_t first = MIN((uint32_t)io->len, SCREAMER_BUFFER_SIZE - s->rx_rpos);

    trace_screamer_dma_rx(io->addr, io->len, s->rx_count);

    dma_memory_write(s->dma_as, io->addr, &s->rxbuf[s->rx_rpos],
                     first, MEMTXATTRS_UNSPECIFIED);
    if (first < io->len) {
        dma_memory_write(s->dma_as, io->addr + first, s->rxbuf,
                         io->len - first, MEMTXATTRS_UNSPECIFIED);
    }
    s->rx_rpos = (s->rx_rpos + io->len) % SCREAMER_BUFFER_SIZE;
    s->rx_count -= io->len;

    io->len = 0;
    io->dma_end(io);
}

static void pmac_screamer_rx(DBDMA_io *io)
{
    ScreamerState *s = io->opaque;

    /* The guest is capturing: make sure the input is running */
    screamer_set_input_active(s, true);

    if (s->rx_count < io->len) {
        /*
         * Not enough samples yet: complete the request once the input
         * has delivered them. This paces RX DMA at the sample rate.
         */
        memcpy(&s->rx_io, io, sizeof(DBDMA_io));
        trace_screamer_dma_rx_defer(io->len, s->rx_count);
        return;
    }

    pmac_screamer_rx_transfer(io);
}

/* Complete a deferred RX request once enough samples are buffered */
static void screamer_rx_resume(ScreamerState *s)
{
    if (s->rx_io.len && s->rx_count >= (uint32_t)s->rx_io.len) {
        DBDMA_io io = s->rx_io;

        s->rx_io.len = 0;
        trace_screamer_dma_rx_resume(io.len);
        pmac_screamer_rx_transfer(&io);
    }
}

/* Append silence to the capture ring (used when there is no input voice) */
static void screamer_rx_push_silence(ScreamerState *s, uint32_t len)
{
    len = MIN(len, SCREAMER_BUFFER_SIZE - s->rx_count);
    while (len) {
        uint32_t wpos = (s->rx_rpos + s->rx_count) % SCREAMER_BUFFER_SIZE;
        uint32_t chunk = MIN(len, SCREAMER_BUFFER_SIZE - wpos);

        memset(&s->rxbuf[wpos], 0, chunk);
        s->rx_count += chunk;
        len -= chunk;
    }
    screamer_rx_resume(s);
}

static void screamer_in_cb(void *opaque, int avail)
{
    ScreamerState *s = opaque;

    /* Take what the backend has, as far as the ring has room */
    while (avail > 0 && s->rx_count < SCREAMER_BUFFER_SIZE) {
        uint32_t wpos = (s->rx_rpos + s->rx_count) % SCREAMER_BUFFER_SIZE;
        uint32_t chunk = MIN(SCREAMER_BUFFER_SIZE - s->rx_count,
                             SCREAMER_BUFFER_SIZE - wpos);
        size_t len;

        chunk = MIN(chunk, (uint32_t)avail);
        len = audio_be_read(s->audio_be, s->voice_in, &s->rxbuf[wpos], chunk);
        trace_screamer_audio_read(s->rx_count, len);
        if (!len) {
            break;
        }
        /*
         * No input source selected means no signal, as on the real chip.
         * Enforce it here too: backends that apply mute themselves (e.g.
         * PipeWire) do so asynchronously, letting a few ms through.
         */
        if (!(s->codec_ctrl_regs[0x0] & CODEC_REG0_MUX_MASK)) {
            memset(&s->rxbuf[wpos], 0, len);
        }
        s->rx_count += len;
        avail -= len;
    }

    screamer_rx_resume(s);
}

static void screamer_set_input_active(ScreamerState *s, bool on)
{
    if (s->in_active == on) {
        return;
    }
    s->in_active = on;
    s->silence_ns = 0;
    trace_screamer_input_active(on);
    if (s->voice_in) {
        audio_be_set_active_in(s->audio_be, s->voice_in, on);
    }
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
    /* transfer data through the same address space DBDMA reads commands */
    s->dma_as = DBDMA_get_address_space(dbdma);
    s->tx_channel = txchannel;
    s->rx_channel = rxchannel;
    DBDMA_register_channel(dbdma, txchannel,
                           qdev_get_gpio_in_named(dev, "dbdma-irq", 0),
                           pmac_screamer_tx, pmac_screamer_tx_flush, s);
    DBDMA_register_channel(dbdma, rxchannel,
                           qdev_get_gpio_in_named(dev, "dbdma-irq", 1),
                           pmac_screamer_rx, pmac_screamer_rx_flush, s);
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
    if (s->io.len && screamer_tx_fits(s, s->io.len)) {
        DBDMA_io io = s->io;

        s->io.len = 0;
        trace_screamer_dma_tx_resume(io.len);
        pmac_screamer_tx_transfer(&io);
    }

    /*
     * No capture voice (backend without input): feed the guest silence so
     * RX DMA still makes progress. Pace it by virtual time at the current
     * sample rate (4 bytes per frame), not by the output's free space,
     * which is the whole buffer whenever nothing is playing.
     */
    if (s->in_active && !s->voice_in) {
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        uint64_t frames;

        if (!s->silence_ns) {
            s->silence_ns = now;
        }
        frames = muldiv64(now - s->silence_ns, s->rate, NANOSECONDS_PER_SECOND);
        if (frames) {
            /* advance by exactly the time those frames cover */
            s->silence_ns += muldiv64(frames, NANOSECONDS_PER_SECOND, s->rate);
            screamer_rx_push_silence(s, MIN(frames * 4, SCREAMER_BUFFER_SIZE));
        }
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
    screamer_update_volume(s);

    /*
     * Capture uses the same rate and byte order as playback. If the
     * backend can't capture, don't retry (and re-log) on every reopen.
     */
    if (s->in_unavailable) {
        return;
    }
    s->voice_in = audio_be_open_in(s->audio_be, s->voice_in, "screamer.in", s,
                                   screamer_in_cb, &as);
    if (!s->voice_in) {
        s->in_unavailable = true;
        trace_screamer_input_unavailable();
    } else {
        audio_be_set_active_in(s->audio_be, s->voice_in, s->in_active);
        screamer_update_input_volume(s);
    }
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

/*
 * Codec register 0: input mux (CD bit 9, mic bit 10, line bit 11) and
 * input gain (right bits 0-3, left bits 4-7, 1.5 dB steps of *gain*).
 * QEMU can't amplify, so maximum gain maps to full scale and lower gain
 * values attenuate by 1.5 dB per step. No source selected mutes input.
 */
#define CODEC_GAIN_RIGHT(v)   ((v) & 0xf)
#define CODEC_GAIN_LEFT(v)    (((v) >> 4) & 0xf)

static const uint8_t screamer_in_gain[16] = {
    19, 22, 27, 32, 38, 45, 54, 64, 76, 90, 107, 128, 152, 180, 214, 255
};

static void screamer_update_input_volume(ScreamerState *s)
{
    uint32_t r0 = s->codec_ctrl_regs[0x0];
    bool muted = !(r0 & CODEC_REG0_MUX_MASK);
    uint8_t l = screamer_in_gain[CODEC_GAIN_LEFT(r0)];
    uint8_t r = screamer_in_gain[CODEC_GAIN_RIGHT(r0)];

    trace_screamer_set_input_volume(muted, l, r);
    if (s->voice_in) {
        audio_be_set_volume_in_lr(s->audio_be, s->voice_in, muted, l, r);
    }
}

/* The status IRQ: port change or codec error, if enabled */
static void screamer_update_irq(ScreamerState *s)
{
    uint32_t ctrl = s->regs[SND_CTRL_REG];
    bool level = ((ctrl & SND_CTRL_PORTCHG) && (ctrl & SND_CTRL_IEPC)) ||
                 ((ctrl & SND_CTRL_CNTLERR) && (ctrl & SND_CTRL_IEE));

    qemu_set_irq(s->irq, level);
}

static void screamer_control_write(ScreamerState *s, uint32_t val)
{
    /* PORTCHG and CNTLERR are status bits: writing 1 clears them */
    uint32_t status = s->regs[SND_CTRL_REG] & SND_CTRL_W1C & ~val;

    s->rate = SND_CTRL_RATE(val);
    s->regs[SND_CTRL_REG] = (val & ~SND_CTRL_W1C) | status;

    trace_screamer_control_write(val, s->rate);
    screamer_update_settings(s, false);
    screamer_update_irq(s);
}

/*
 * Port sense: which jacks have something plugged in (codec status bits
 * 0-3). The meaning of each bit depends on the machine; Linux reads bit 2
 * (line out) as "headphones" for device-id 5, which is what OpenBIOS
 * reports. Settable at runtime (qom-set) to emulate plugging in, which
 * raises PORTCHG like the real chip.
 */
static void screamer_get_jack_sense(Object *obj, Visitor *v, const char *name,
                                    void *opaque, Error **errp)
{
    ScreamerState *s = SCREAMER(obj);

    visit_type_uint8(v, name, &s->jack_sense, errp);
}

static void screamer_set_jack_sense(Object *obj, Visitor *v, const char *name,
                                    void *opaque, Error **errp)
{
    ScreamerState *s = SCREAMER(obj);
    uint8_t val;

    if (!visit_type_uint8(v, name, &val, errp)) {
        return;
    }
    if (val & ~CODEC_STAT_SENSE_MASK) {
        error_setg(errp, "jack-sense must be 0-15");
        return;
    }
    trace_screamer_jack_sense(s->jack_sense, val);
    if (val == s->jack_sense) {
        return;
    }
    s->jack_sense = val;
    if (DEVICE(obj)->realized) {
        s->regs[SND_CTRL_REG] |= SND_CTRL_PORTCHG;
        screamer_update_irq(s);
    }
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
    case 0x0:           /* input mux and gain */
        screamer_update_input_volume(s);
        break;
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
            val = s->regs[addr] & ~(0xff00 | CODEC_STAT_SENSE_MASK);
            val |= CODEC_STAT_MANUFACTURER_CRYSTAL | CODEC_STAT_AWACS_REVISION |
                   CODEC_STAT_MASK_VALID | s->jack_sense;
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
    memset(&s->rx_io, 0, sizeof(s->rx_io));
    s->rx_rpos = 0;
    s->rx_count = 0;
    screamer_set_input_active(s, false);
    s->tx_resume = false;
    s->rx_resume = false;

    screamer_update_settings(s, false);
    screamer_update_irq(s);
}

/*
 * Migration
 *
 * A deferred TX or RX request is a copy of the DBDMA channel's DBDMA_io and
 * holds pointers (dma_end etc.) that can't be migrated. It hasn't
 * completed and no data was consumed, and the DBDMA channel's current
 * command and registers are migrated by the DBDMA device. So only record
 * that one existed, and once the VM runs again have DBDMA abandon the
 * request and issue the same command again (DBDMA_reissue()), into
 * pmac_screamer_tx(). Doing this from a run-state handler rather than
 * post_load avoids depending on the DBDMA device's load order (its own
 * load restores "processing").
 */
static int screamer_pre_save(void *opaque)
{
    ScreamerState *s = opaque;

    s->tx_deferred = s->io.len != 0;
    s->rx_deferred = s->rx_io.len != 0;
    return 0;
}

static int screamer_post_load(void *opaque, int version_id)
{
    ScreamerState *s = opaque;

    if (s->rpos >= SCREAMER_BUFFER_SIZE || s->count > SCREAMER_BUFFER_SIZE ||
        s->rx_rpos >= SCREAMER_BUFFER_SIZE ||
        s->rx_count > SCREAMER_BUFFER_SIZE) {
        return -EINVAL;
    }

    s->rate = SND_CTRL_RATE(s->regs[SND_CTRL_REG]);
    memset(&s->io, 0, sizeof(s->io));
    memset(&s->rx_io, 0, sizeof(s->rx_io));
    s->tx_resume = s->tx_deferred;
    s->rx_resume = s->rx_deferred;

    screamer_update_settings(s, true);
    screamer_update_volume(s);
    return 0;
}

static void screamer_vm_state_change(void *opaque, bool running,
                                     RunState state)
{
    ScreamerState *s = opaque;
    DBDMAState *dbs = s->dbdma;

    if (!running || !dbs || (!s->tx_resume && !s->rx_resume)) {
        return;
    }
    if (s->tx_resume) {
        s->tx_resume = false;
        trace_screamer_migrate_resume(s->tx_channel);
        DBDMA_reissue(dbs, s->tx_channel);
    }
    if (s->rx_resume) {
        s->rx_resume = false;
        trace_screamer_migrate_resume(s->rx_channel);
        DBDMA_reissue(dbs, s->rx_channel);
    }
}

static const VMStateDescription vmstate_screamer = {
    .name = "screamer",
    .version_id = 3,
    .minimum_version_id = 2,
    .pre_save = screamer_pre_save,
    .post_load = screamer_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, ScreamerState, 6),
        VMSTATE_UINT32_ARRAY(codec_ctrl_regs, ScreamerState, 8),
        VMSTATE_UINT32(rpos, ScreamerState),
        VMSTATE_UINT32(count, ScreamerState),
        VMSTATE_UINT8_ARRAY(buf, ScreamerState, SCREAMER_BUFFER_SIZE),
        VMSTATE_BOOL(tx_deferred, ScreamerState),
        VMSTATE_UINT32(rx_rpos, ScreamerState),
        VMSTATE_UINT32(rx_count, ScreamerState),
        VMSTATE_UINT8_ARRAY(rxbuf, ScreamerState, SCREAMER_BUFFER_SIZE),
        VMSTATE_BOOL(rx_deferred, ScreamerState),
        VMSTATE_BOOL(in_active, ScreamerState),
        VMSTATE_UINT8_V(jack_sense, ScreamerState, 3),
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

    object_class_property_add(oc, "jack-sense", "uint8", &uint8_type_info,
                              screamer_get_jack_sense,
                              screamer_set_jack_sense, NULL, NULL);
    object_class_property_set_description(oc, "jack-sense",
        "Codec port sense bits 0-3 (jacks plugged in); "
        "changing it raises a port-change interrupt");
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

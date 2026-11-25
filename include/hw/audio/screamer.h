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

#ifndef HW_AUDIO_SCREAMER_H
#define HW_AUDIO_SCREAMER_H

#include "hw/core/sysbus.h"
#include "hw/ppc/mac_dbdma.h"
#include "qemu/audio.h"
#include "qom/object.h"

#define TYPE_SCREAMER "screamer"
OBJECT_DECLARE_SIMPLE_TYPE(ScreamerState, SCREAMER)

/* Must hold the largest DBDMA request (req_count is 16 bits) */
#define SCREAMER_BUFFER_SIZE 0x10000

struct ScreamerState {
    /*< private >*/
    SysBusDevice parent_obj;

    /*< public >*/
    MemoryRegion mem;
    qemu_irq irq;
    void *dbdma;
    AddressSpace *dma_as;   /* DBDMA's; set by macio_screamer_register_dma */
    qemu_irq dma_tx_irq;
    qemu_irq dma_rx_irq;

    AudioBackend *audio_be;
    SWVoiceOut *voice;
    SWVoiceIn *voice_in;    /* NULL if the backend can't capture */
    /* ring buffer between DBDMA (producer) and the audio backend */
    uint8_t buf[SCREAMER_BUFFER_SIZE];
    uint32_t rpos;      /* next byte to play */
    uint32_t count;     /* bytes buffered */
    uint32_t rate;
    /* format the voice is currently open with */
    uint32_t voice_rate;
    bool big_endian;
    DBDMA_io io;        /* deferred TX request (io.len != 0) */

    /* capture: audio backend (producer) -> ring -> DBDMA RX (consumer) */
    uint8_t rxbuf[SCREAMER_BUFFER_SIZE];
    uint32_t rx_rpos;
    uint32_t rx_count;
    DBDMA_io rx_io;     /* deferred RX request (rx_io.len != 0) */
    bool in_active;     /* input open only while the guest runs RX DMA */
    bool in_unavailable; /* backend can't capture: don't retry opening */
    int64_t silence_ns; /* fallback silence: virtual time already covered */
    int tx_channel;
    int rx_channel;

    uint32_t regs[6];
    uint32_t codec_ctrl_regs[8];
    uint8_t jack_sense;     /* codec status bits 0-3: jacks plugged in */

    /* migration */
    bool tx_deferred;       /* saved: a TX request was deferred */
    bool rx_deferred;       /* saved: an RX request was deferred */
    bool tx_resume;         /* re-issue them once the VM runs */
    bool rx_resume;
    VMChangeStateEntry *vmstate_change;
};

void macio_screamer_register_dma(ScreamerState *s, void *dbdma,
                                 int txchannel, int rxchannel);

#endif

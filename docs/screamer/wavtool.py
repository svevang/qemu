#!/usr/bin/env python3
"""
Tiny WAV helper for the screamer level-3 test (stdlib only).

  wavtool.py gen  OUT.wav FREQ RATE SECONDS   write a stereo S16_LE sine
  wavtool.py analyse IN.wav                   report loud segments with
                                              RMS and estimated frequency

Local experiment, not for upstream.
"""

import math
import struct
import sys
import wave


def gen(path, freq, rate, seconds):
    n = int(rate * seconds)
    with wave.open(path, "wb") as w:
        w.setnchannels(2)
        w.setsampwidth(2)
        w.setframerate(rate)
        frames = bytearray()
        for i in range(n):
            v = int(12000 * math.sin(2 * math.pi * freq * i / rate))
            frames += struct.pack("<hh", v, v)
        w.writeframes(bytes(frames))


def read_wav(path):
    """
    Read a canonical 44-byte-header PCM WAV. QEMU's wav audiodev only
    fills in the RIFF/data sizes when the voice is closed, which doesn't
    happen when the guest powers off, so a size of 0 means "to EOF".
    """
    data = open(path, "rb").read()
    if data[:4] != b"RIFF" or data[8:16] != b"WAVEfmt " or data[36:40] != b"data":
        sys.exit("%s: not a canonical PCM WAV" % path)
    _, _, ch, rate, _, _, bits = struct.unpack("<IHHIIHH", data[16:36])
    size = struct.unpack("<I", data[40:44])[0]
    raw = data[44:] if size == 0 else data[44:44 + size]
    if size == 0:
        print("note: header data size is 0 (QEMU didn't finalise it), "
              "using %d bytes to EOF" % len(raw))
    return ch, bits // 8, rate, raw[:len(raw) - len(raw) % (ch * bits // 8)]


def analyse(path, window=0.1, threshold=500):
    ch, width, rate, raw = read_wav(path)
    if width != 2:
        sys.exit("only 16-bit WAV supported, got %d bytes/sample" % width)
    samples = struct.unpack("<%dh" % (len(raw) // 2), raw)
    left = samples[0::ch]
    right = samples[1::ch] if ch > 1 else left
    print("file: %s  %d Hz, %d ch, %.2f s" % (path, rate, ch, len(left) / rate))

    step = int(rate * window)
    segs = []   # [start_s, end_s, sum_sq, count, crossings, sum_sq_left, sum_sq_right]
    for off in range(0, len(left) - step + 1, step):
        lb = left[off:off + step]
        rb = right[off:off + step]
        sl = sum(x * x for x in lb)
        sr = sum(x * x for x in rb)
        # detect on whichever channel is louder
        blk = lb if sl >= sr else rb
        rms = math.sqrt(max(sl, sr) / len(blk))
        if rms < threshold:
            continue
        cross = sum(1 for a, b in zip(blk, blk[1:]) if (a < 0) != (b < 0))
        t = off / rate
        # continue the segment only if adjacent and at a similar frequency
        same_tone = False
        if segs and abs(segs[-1][1] - t) < 1e-6:
            seg_rate = segs[-1][4] / segs[-1][3]
            same_tone = abs(cross / len(blk) - seg_rate) <= 0.1 * seg_rate
        if same_tone:
            s = segs[-1]
            s[1] = t + window
            s[2] += rms * rms * len(blk)
            s[3] += len(blk)
            s[4] += cross
            s[5] += sl
            s[6] += sr
        else:
            segs.append([t, t + window, rms * rms * len(blk), len(blk), cross,
                         sl, sr])

    if not segs:
        print("RESULT: silent (no window above RMS %d)" % threshold)
        return 1
    for s in segs:
        dur = s[3] / rate
        print("tone %6.2f-%6.2f s  dur %5.2f s  freq ~%6.1f Hz  RMS L %6.0f  R %6.0f"
              % (s[0], s[1], dur, s[4] / 2 / dur,
                 math.sqrt(s[5] / s[3]), math.sqrt(s[6] / s[3])))
    return 0


if __name__ == "__main__":
    if len(sys.argv) == 6 and sys.argv[1] == "gen":
        gen(sys.argv[2], float(sys.argv[3]), int(sys.argv[4]),
            float(sys.argv[5]))
    elif len(sys.argv) == 3 and sys.argv[1] == "analyse":
        sys.exit(analyse(sys.argv[2]))
    else:
        sys.exit(__doc__)

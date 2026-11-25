#!/usr/bin/env python3
"""
Screamer migration test: migrate a guest in the middle of playback and
check that playback continues correctly on the destination.

Local experiment, not for upstream.

Uses the initramfs built by check-audio.sh (440 Hz @ 44.1 kHz for 3 s,
then 1000 Hz @ 22.05 kHz for 3 s). The source is stopped and migrated to
a file MIGRATE_AT seconds into the 440 Hz tone; the destination loads it
with -incoming and runs to the end.

  check-migrate.py --initramfs OUT/initramfs.cpio.gz --kroot KROOT
                   [--out DIR] [--machine mac99 ...] [--at 1.5]
"""

import argparse
import glob
import os
import select
import socket
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
QEMU_DEFAULT = os.path.join(HERE, "..", "..", "build-screamer", "qemu-system-ppc")
BIOS_DEFAULT = "/home/family/src/openbios/obj-ppc/openbios-qemu.elf"


def wait_for(proc, marker, timeout, log):
    """Read QEMU's console until marker appears; return everything read."""
    buf = b""
    deadline = time.monotonic() + timeout
    while marker not in buf:
        left = deadline - time.monotonic()
        if left <= 0:
            raise TimeoutError("timed out waiting for %r" % marker)
        r, _, _ = select.select([proc.stdout], [], [], left)
        if r:
            chunk = os.read(proc.stdout.fileno(), 4096)
            if not chunk:
                raise EOFError("QEMU exited while waiting for %r" % marker)
            buf += chunk
            log.write(chunk)
    return buf


class Hmp:
    def __init__(self, path):
        for _ in range(300):    # up to 30 s: QEMU may be busy loading state
            try:
                self.s = socket.socket(socket.AF_UNIX)
                self.s.connect(path)
                break
            except OSError:
                time.sleep(0.1)
        else:
            raise RuntimeError("cannot connect to monitor " + path)
        self._read_prompt()

    def _read_prompt(self):
        buf = b""
        while not buf.endswith(b"(qemu) "):
            chunk = self.s.recv(4096)
            if not chunk:
                break
            buf += chunk
        return buf.decode(errors="replace")

    def cmd(self, line):
        self.s.sendall(line.encode() + b"\n")
        return self._read_prompt()


def qemu_args(qemu, bios, kroot, initramfs, machine, wav):
    kernel = glob.glob(os.path.join(kroot, "usr/lib/modules/*/vmlinuz"))[0]
    return [qemu, "-M", machine, "-m", "512", "-bios", bios, "-nographic",
            "-audiodev", "wav,id=snd0,path=" + wav,
            "-global", "screamer.audiodev=snd0",
            "-kernel", kernel, "-initrd", initramfs,
            "-append", "console=ttyPZ0"]


def run(args, machine):
    out = os.path.abspath(os.path.join(args.out, machine))
    os.makedirs(out, exist_ok=True)
    src_wav, dst_wav = os.path.join(out, "src.wav"), os.path.join(out, "dst.wav")
    state = os.path.join(out, "state.bin")
    sock = "mon.sock"     # relative to out: unix socket path length limit
    os.chdir(out)
    for f in (src_wav, dst_wav, state, sock):
        if os.path.exists(f):
            os.unlink(f)
    ok = True

    # --- source
    src_log = open(os.path.join(out, "src.log"), "wb")
    src = subprocess.Popen(
        qemu_args(args.qemu, args.bios, args.kroot, args.initramfs, machine,
                  src_wav) + ["-monitor", "unix:%s,server=on,wait=off" % sock],
        stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT, cwd=out)
    try:
        wait_for(src, args.start.encode(), 180, src_log)
        time.sleep(args.at)
        hmp = Hmp(sock)
        hmp.cmd("stop")
        hmp.cmd("migrate \"exec:cat > %s\"" % state)
        for _ in range(100):
            info = hmp.cmd("info migrate")
            if "completed" in info or "failed" in info:
                break
            time.sleep(0.1)
        status = "completed" if "completed" in info else "NOT completed"
        print("  source: migrated %.1f s after %r: %s, state %d bytes"
              % (args.at, args.start, status, os.path.getsize(state)))
        ok &= status == "completed"
        try:
            hmp.cmd("quit")
        except OSError:
            pass
    finally:
        try:
            src.wait(timeout=10)
        except subprocess.TimeoutExpired:
            src.kill()
        src_log.close()

    # --- destination
    dst_log_path = os.path.join(out, "dst.log")
    trace = os.path.join(out, "dst-trace.log")
    dst_log = open(dst_log_path, "wb")
    dsock = "dmon.sock"
    if os.path.exists(dsock):
        os.unlink(dsock)
    dst = subprocess.Popen(
        qemu_args(args.qemu, args.bios, args.kroot, args.initramfs, machine,
                  dst_wav) + ["-incoming", "exec:cat %s" % state,
                              "-monitor", "unix:%s,server=on,wait=off" % dsock,
                              "-trace", "screamer_migrate_resume",
                              "-trace", "screamer_dma_tx_drop",
                              "-trace", "screamer_dma_rx_drop", "-D", trace],
        stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT, cwd=out)
    try:
        # the source was stopped before migrating, so the destination
        # comes up paused: wait for the load to finish, then continue
        dhmp = Hmp(dsock)
        for _ in range(300):
            st = dhmp.cmd("info status")
            if "paused (postmigrate)" in st or "paused" in st and "inmigrate" not in st:
                break
            time.sleep(0.1)
        print("  destination: loaded (%s), continuing" % st.strip().splitlines()[-2:][0])
        dhmp.cmd("cont")
        wait_for(dst, args.end.encode(), 120, dst_log)
        print("  destination: guest reached %r" % args.end)
    except (TimeoutError, EOFError) as e:
        print("  destination: FAILED (%s)" % e)
        ok = False
    finally:
        try:
            dst.wait(timeout=30)
        except subprocess.TimeoutExpired:
            dst.kill()
        dst_log.close()

    text = open(dst_log_path, errors="replace").read()
    for bad in ("soft lockup", "BUG:", "Oops", "underrun"):
        if bad in text:
            print("  destination log contains %r" % bad)
            ok &= bad == "underrun"     # one underrun at stream end is normal
    tr = open(trace).read() if os.path.exists(trace) else ""
    resumed = sorted(set(l.split("channel ")[-1].strip()
                         for l in tr.splitlines() if "screamer_migrate_resume" in l))
    print("  deferred-command resume on destination: %s"
          % (", ".join("channel " + c for c in resumed) or "none (nothing was deferred)"))

    if args.capture:
        # check-capture.sh initramfs: the guest reports each recording
        results = [l.strip() for l in text.replace("\r", "").splitlines()
                   if l.startswith("RESULT ")]
        for l in results:
            f = l.split()
            good = f[5] == f[7] and 2.5 <= float(f[3]) <= 4.5 and f[9] == "0"
            print("  guest %s -> %s" % (l, "ok" if good else "FAIL"))
            ok &= good
        ok &= len(results) == 3
        return ok

    for name, wav in (("source", src_wav), ("destination", dst_wav)):
        print("  %s recording:" % name)
        r = subprocess.run([sys.executable, "-I", os.path.join(HERE, "wavtool.py"),
                            "analyse", wav], capture_output=True, text=True)
        for line in r.stdout.splitlines():
            if not line.startswith("note:"):
                print("    " + line)
        ok &= r.returncode == 0
    return ok


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--qemu", default=QEMU_DEFAULT, type=os.path.abspath)
    ap.add_argument("--bios", default=BIOS_DEFAULT, type=os.path.abspath)
    ap.add_argument("--kroot", required=True, type=os.path.abspath)
    ap.add_argument("--initramfs", required=True, type=os.path.abspath)
    ap.add_argument("--out", default="migrate-out")
    ap.add_argument("--machine", nargs="+", default=["mac99", "g3beige"])
    ap.add_argument("--at", type=float, default=1.5,
                    help="seconds after the start marker to migrate")
    ap.add_argument("--start", default="--- aplay t440",
                    help="guest console marker to time the migration from")
    ap.add_argument("--end", default="=== PLAY-END",
                    help="guest console marker that ends the test")
    ap.add_argument("--capture", action="store_true",
                    help="initramfs is check-capture.sh's: check the guest's "
                         "RESULT lines instead of analysing tones")
    args = ap.parse_args()

    ok = True
    for m in args.machine:
        print("################ " + m)
        ok &= run(args, m)
    print("RESULT: " + ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())

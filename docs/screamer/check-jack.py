#!/usr/bin/env python3
"""
Screamer jack-sense test: plug and unplug "headphones" from the host with
qom-set and check that the Linux driver sees it and auto-mutes.

Local experiment, not for upstream.

The guest loads snd-powermac (Auto Mute is on by default) and prints a
STATE line: Headphone Detection, the output A switch (Master, or "Line
out" on mac99) and the Speaker (output C) switch, and the count of the "PMac" control interrupt. At
each step the host sets the screamer's jack-sense property and the guest
waits for the state to change:

  step    jack-sense  expected
  boot    0           hp=off outA=off speaker=on
  plug    4           hp=on  outA=on  speaker=off  irq+1
  extra   12          hp=on  outA=on  speaker=off  irq+1
  unplug  0           hp=off outA=off speaker=on   irq+1

OpenBIOS reports device-id 5, for which Linux uses sense bit 2 (0x4) as
"headphones"; bit 3 (0x8) is another jack, so "extra" only changes the
interrupt count.

  check-jack.py --kroot KROOT [--out DIR] [--machine mac99 g3beige]
"""

import argparse
import glob
import os
import re
import shutil
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from importlib import import_module  # noqa: E402

mig = import_module("check-migrate")

MODS = ["soundcore", "snd", "snd-timer", "snd-pcm", "snd-powermac"]
MODPATHS = ["sound/soundcore", "sound/core/snd", "sound/core/snd-timer",
            "sound/core/snd-pcm", "sound/ppc/snd-powermac"]
LIBDIR = "usr/lib/powerpc-linux-gnu"

STEPS = [("plug", 4, dict(hp="on", outA="on", speaker="off"), 1),
         ("extra", 12, dict(hp="on", outA="on", speaker="off"), 1),
         ("unplug", 0, dict(hp="off", outA="off", speaker="on"), 1)]
BOOT = dict(hp="off", outA="off", speaker="on")

INIT = r"""#!/bin/busybox sh
/bin/busybox --install -s /bin
mount -t proc proc /proc
mount -t sysfs sys /sys
mount -t devtmpfs dev /dev 2>/dev/null
echo 1 > /proc/sys/kernel/printk
for m in %(mods)s; do insmod /mod/$m.ko || echo "insmod $m: FAILED"; done
export LD_LIBRARY_PATH=/%(libdir)s
get() { amixer -c0 cget name="$1" 2>/dev/null | sed -n 's/.*: values=//p'; }
# output A's switch is named after the model (mac99 = G4 AGP: "Line out")
outa() { for c in Master 'Line out' Headphone; do v=$(get "$c Playback Switch"); [ -n "$v" ] && { echo $v; return; }; done; }
state() {
    echo "hp=$(get 'Headphone Detection') outA=$(outa) speaker=$(get 'Speaker Playback Switch') irq=$(awk '/PMac$/ {print $2}' /proc/interrupts)"
}
s=$(state)
echo "STATE boot $s"
for step in %(steps)s; do
    echo "=== STEP $step"
    i=0
    while [ $i -lt 50 ]; do      # up to 10 s
        sleep 0.2
        n=$(state)
        [ "$n" != "$s" ] && break
        i=$((i + 1))
    done
    s=$n
    echo "STATE $step $s"
done
echo "=== JACK-END"
poweroff -f
"""


def build_initramfs(kroot, out):
    root = os.path.join(out, "initramfs")
    shutil.rmtree(root, ignore_errors=True)
    kver = os.listdir(os.path.join(kroot, "usr/lib/modules"))[0]
    moddir = os.path.join(kroot, "usr/lib/modules", kver)
    for d in ("bin", "proc", "sys", "dev", "mod", "lib", "usr/bin", LIBDIR,
              "usr/share"):
        os.makedirs(os.path.join(root, d), exist_ok=True)
    shutil.copy(os.path.join(kroot, "usr/bin/busybox"), os.path.join(root, "bin"))
    for p in MODPATHS:
        with open(os.path.join(root, "mod", os.path.basename(p) + ".ko"), "wb") as f:
            subprocess.run(["xz", "-dc", os.path.join(moddir, "kernel", p + ".ko.xz")],
                           stdout=f, check=True)
    shutil.copy(os.path.join(kroot, "usr/bin/amixer"), os.path.join(root, "usr/bin"))
    shutil.copy(os.path.join(kroot, LIBDIR, "ld.so.1"), os.path.join(root, "lib"))
    for lib in ("libc.so.6", "libm.so.6", "libasound.so.2"):
        shutil.copy(os.path.join(kroot, LIBDIR, lib), os.path.join(root, LIBDIR))
    shutil.copytree(os.path.join(kroot, "usr/share/alsa"),
                    os.path.join(root, "usr/share/alsa"))
    init = os.path.join(root, "init")
    with open(init, "w") as f:
        f.write(INIT % dict(mods=" ".join(MODS), libdir=LIBDIR,
                            steps=" ".join(s[0] for s in STEPS)))
    os.chmod(init, 0o755)
    img = os.path.join(out, "initramfs-jack.cpio.gz")
    with open(img, "wb") as f:
        files = subprocess.run("find .", shell=True, cwd=root, check=True,
                               capture_output=True).stdout
        cpio = subprocess.run(["cpio", "-o", "-H", "newc", "--quiet"], cwd=root,
                              input=files, check=True, capture_output=True).stdout
        f.write(subprocess.run(["gzip", "-6"], input=cpio, check=True,
                               capture_output=True).stdout)
    return img


def screamer_path(hmp):
    """Find the screamer's QOM path in 'info qom-tree'."""
    stack = []
    for line in hmp.cmd("info qom-tree").splitlines():
        m = re.match(r"^( *)(/\S*) \(([^)]*)\)", line)
        if not m:
            continue
        depth = len(m.group(1)) // 2
        stack = stack[:depth] + [m.group(2).lstrip("/")]
        if m.group(3) == "screamer":
            return "/" + "/".join(stack)
    raise RuntimeError("no screamer in the QOM tree")


def parse_state(line):
    return dict(kv.split("=", 1) for kv in line.split()[2:])


def check(name, st, want, prev_irq, irq_delta):
    bad = [k for k, v in want.items() if st.get(k) != v]
    irq = int(st.get("irq") or 0)
    if irq_delta is not None and irq - prev_irq != irq_delta:
        bad.append("irq %+d (want %+d)" % (irq - prev_irq, irq_delta))
    print("  %-7s %s  %s" % (name, " ".join("%s=%s" % kv for kv in st.items()),
                             "ok" if not bad else "FAIL: " + ", ".join(bad)))
    return not bad, irq


def run(args, img, machine):
    out = os.path.abspath(os.path.join(args.out, machine))
    os.makedirs(out, exist_ok=True)
    os.chdir(out)
    sock = "mon.sock"
    if os.path.exists(sock):
        os.unlink(sock)
    kernel = glob.glob(os.path.join(args.kroot, "usr/lib/modules/*/vmlinuz"))[0]
    log = open(os.path.join(out, "jack.log"), "wb")
    q = subprocess.Popen(
        [args.qemu, "-M", machine, "-m", "512", "-bios", args.bios,
         "-nographic", "-audiodev", "none,id=snd0",
         "-global", "screamer.audiodev=snd0",
         "-kernel", kernel, "-initrd", img, "-append", "console=ttyPZ0",
         "-monitor", "unix:%s,server=on,wait=off" % sock],
        stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT, cwd=out)
    print("################ %s  (log: %s)" % (machine, log.name))
    ok = True
    try:
        buf = mig.wait_for(q, b"=== STEP", 180, log)
        hmp = mig.Hmp(sock)
        path = screamer_path(hmp)
        print("  screamer at %s" % path)
        text = buf.decode(errors="replace").replace("\r", "")
        line = re.search(r"^STATE boot .*$", text, re.M).group(0)
        good, irq = check("boot", parse_state(line), BOOT, 0, None)
        ok &= good
        for i, (name, sense, want, delta) in enumerate(STEPS):
            hmp.cmd("qom-set %s jack-sense %d" % (path, sense))
            got = hmp.cmd("qom-get %s jack-sense" % path)
            if str(sense) not in got:
                print("  qom-get returned %r" % got)
                ok = False
            nxt = b"=== STEP" if i + 1 < len(STEPS) else b"=== JACK-END"
            buf = mig.wait_for(q, b"STATE " + name.encode(), 60, log)
            buf += mig.wait_for(q, nxt, 60, log)
            text = buf.decode(errors="replace").replace("\r", "")
            line = re.search(r"^STATE %s .*$" % name, text, re.M).group(0)
            good, irq = check(name, parse_state(line), want, irq, delta)
            ok &= good
    except (TimeoutError, EOFError, AttributeError) as e:
        print("  !! %s" % e)
        ok = False
    finally:
        try:
            q.wait(timeout=30)
        except subprocess.TimeoutExpired:
            q.kill()
        log.close()
    return ok


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--qemu", default=mig.QEMU_DEFAULT)
    ap.add_argument("--bios", default=mig.BIOS_DEFAULT)
    ap.add_argument("--kroot", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--machine", nargs="+", default=["mac99", "g3beige"])
    args = ap.parse_args()
    args.qemu, args.out = os.path.abspath(args.qemu), os.path.abspath(args.out)
    os.makedirs(args.out, exist_ok=True)
    img = build_initramfs(args.kroot, args.out)
    ok = True
    for m in args.machine:
        ok &= run(args, img, m)
    print("RESULT: %s" % ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())

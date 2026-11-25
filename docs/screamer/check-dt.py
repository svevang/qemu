#!/usr/bin/env python3
"""
Level-1 screamer test: boot OpenBIOS to the Forth prompt on mac99 and
g3beige, dump the mac-io/davbus device-tree nodes, and compare them with
a saved baseline.

Local experiment, not for upstream.

  check-dt.py            compare against baseline/ (exit 1 on any difference)
  check-dt.py --update   write the current output as the new baseline

Options --qemu and --bios override the binaries (defaults below).
"""

import argparse
import difflib
import os
import re
import select
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
QEMU_DEFAULT = os.path.join(HERE, "..", "..", "build-screamer", "qemu-system-ppc")
BIOS_DEFAULT = "/home/family/src/openbios/obj-ppc/openbios-qemu.elf"
MACHINES = ["mac99", "g3beige"]
COMMANDS = [
    "dev /pci/mac-io ls",
    "dev /pci/mac-io/davbus .properties",
    "dev /pci/mac-io/davbus/sound .properties",
]
PROMPT = b"0 > "
BOOT_TIMEOUT = 30
CMD_TIMEOUT = 10


def read_until(proc, marker, timeout, buf):
    """Read from proc.stdout until marker appears after buf's current end."""
    start = len(buf)
    deadline = time.monotonic() + timeout
    while marker not in buf[start:]:
        left = deadline - time.monotonic()
        if left <= 0:
            raise TimeoutError("timed out waiting for %r" % marker)
        r, _, _ = select.select([proc.stdout], [], [], left)
        if r:
            chunk = os.read(proc.stdout.fileno(), 4096)
            if not chunk:
                raise EOFError("QEMU exited early")
            buf += chunk
    return buf


def normalise(text):
    """Strip build-specific values so baselines survive firmware rebuilds."""
    out = []
    for line in text.replace("\r", "").split("\n"):
        line = line.rstrip()
        # `ls` lines start with the node's phandle: "fff64ccc davbus@14000"
        line = re.sub(r"^[0-9a-f]{8} (\S+@)", r"<phandle> \1", line)
        # interrupt-parent holds a phandle
        line = re.sub(r"^(interrupt-parent\s+)[0-9a-f]+", r"\1<phandle>", line)
        out.append(line)
    return "\n".join(out).strip() + "\n"


def dump(qemu, bios, machine):
    proc = subprocess.Popen(
        [qemu, "-M", machine, "-bios", bios, "-nographic",
         "-prom-env", "auto-boot?=false"],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    try:
        buf = read_until(proc, PROMPT, BOOT_TIMEOUT, bytearray())
        result = []
        for cmd in COMMANDS:
            mark = len(buf)
            proc.stdin.write(cmd.encode() + b"\r")
            proc.stdin.flush()
            buf = read_until(proc, PROMPT, CMD_TIMEOUT, buf)
            reply = buf[mark:].decode(errors="replace")
            reply = reply[:reply.rfind("0 > ")]
            result.append("### " + cmd + "\n" + normalise(reply))
        return "\n".join(result)
    finally:
        proc.kill()
        proc.wait()


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--qemu", default=QEMU_DEFAULT)
    ap.add_argument("--bios", default=BIOS_DEFAULT)
    ap.add_argument("--baseline", default=os.path.join(HERE, "baseline"))
    ap.add_argument("--update", action="store_true",
                    help="save current output as the baseline")
    args = ap.parse_args()

    os.makedirs(args.baseline, exist_ok=True)
    failed = False
    for m in MACHINES:
        try:
            got = dump(args.qemu, args.bios, m)
        except (TimeoutError, EOFError) as e:
            print("%-8s ERROR: %s" % (m, e))
            failed = True
            continue
        path = os.path.join(args.baseline, "dt-%s.txt" % m)
        if args.update:
            with open(path, "w") as f:
                f.write(got)
            print("%-8s baseline written: %s" % (m, path))
            continue
        if not os.path.exists(path):
            print("%-8s no baseline (run with --update first)" % m)
            failed = True
            continue
        want = open(path).read()
        if got == want:
            print("%-8s same" % m)
        else:
            failed = True
            print("%-8s DIFFERENT:" % m)
            sys.stdout.writelines(difflib.unified_diff(
                want.splitlines(True), got.splitlines(True),
                "baseline/dt-%s.txt" % m, "current"))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())

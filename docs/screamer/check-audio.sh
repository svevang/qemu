#!/bin/bash
# Level-3 screamer test: play known tones with aplay inside a Debian ports
# powerpc guest and record QEMU's audio output with -audiodev wav, then
# check the recording for the expected tones.
#
# Local experiment, not for upstream.
#
# Usage: check-audio.sh [machine...]        (default: mac99 g3beige)
# Env:   QEMU=..  BIOS=..  KROOT=<extracted debs>  OUT=<work dir>
#        QEMU_EXTRA="..." extra QEMU arguments (e.g. -trace ...)
#
# KROOT must contain the extracted linux-binary, linux-modules,
# busybox-static, alsa-utils, libasound2t64, libasound2-data, libc6 and
# libgcc-s1 powerpc .debs (dpkg-deb -x).
#
# Tones: 440 Hz @ 44100 Hz, then 1000 Hz @ 22050 Hz (3 s each). A wrong
# sample-rate selection in the device shows up as a shifted frequency.

set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
QEMU=${QEMU:-$HERE/../../build-screamer/qemu-system-ppc}
BIOS=${BIOS:-/home/family/src/openbios/obj-ppc/openbios-qemu.elf}
KROOT=${KROOT:?set KROOT to the directory holding the extracted debs}
OUT=${OUT:-$(mktemp -d)}
MACHINES=${*:-mac99 g3beige}

KVER=$(ls "$KROOT/usr/lib/modules" | head -1)
MODDIR=$KROOT/usr/lib/modules/$KVER
KERNEL=$MODDIR/vmlinuz
MODS="sound/soundcore sound/core/snd sound/core/snd-timer sound/core/snd-pcm sound/ppc/snd-powermac"
LIBDIR=usr/lib/powerpc-linux-gnu

build_initramfs() {
    local root=$OUT/initramfs
    rm -rf "$root"
    mkdir -p "$root"/{bin,proc,sys,dev,mod,lib,usr/bin,$LIBDIR,usr/share}
    cp "$KROOT/usr/bin/busybox" "$root/bin/busybox"
    for m in $MODS; do
        xz -dc "$MODDIR/kernel/$m.ko.xz" > "$root/mod/$(basename "$m").ko"
    done
    cp "$KROOT/usr/bin/aplay" "$KROOT/usr/bin/amixer" "$root/usr/bin/"
    cp -L "$KROOT/$LIBDIR/ld.so.1" "$root/lib/ld.so.1"
    for l in libc.so.6 libm.so.6 libasound.so.2; do
        cp -L "$KROOT/$LIBDIR/$l" "$root/$LIBDIR/$l"
    done
    cp -a "$KROOT/usr/share/alsa" "$root/usr/share/"
    python3 -I "$HERE/wavtool.py" gen "$root/t440.wav" 440 44100 3
    python3 -I "$HERE/wavtool.py" gen "$root/t1000.wav" 1000 22050 3

    cat > "$root/init" <<'EOF'
#!/bin/busybox sh
/bin/busybox --install -s /bin
mount -t proc proc /proc
mount -t sysfs sys /sys
mount -t devtmpfs dev /dev 2>/dev/null
for m in soundcore snd snd-timer snd-pcm snd-powermac; do
    insmod /mod/$m.ko || echo "insmod $m: FAILED"
done
export LD_LIBRARY_PATH=/usr/lib/powerpc-linux-gnu
echo "=== PLAY-BEGIN"
cat /proc/asound/cards
sleep 1
amixer -c0 scontrols | tr '\n' ' '; echo
# the driver mutes the headphone path itself when no headphone is sensed
amixer -q -c0 sset 'Auto Mute' off 2>/dev/null
# t440: output A only ("Master" = headphone path, codec reg 2 / AMUTE)
# t1000: output C only ("Speaker", codec reg 4 / CMUTE), left 100% right 0%
for t in t440 t1000; do
    if [ $t = t440 ]; then
        # output A is "Master" or "Line out"/"Headphone", depending on
        # which mixer layout the driver picked for this machine
        for c in Master 'Line out' Headphone; do amixer -q -c0 sset "$c" 100% unmute 2>/dev/null; done
        amixer -q -c0 sset Speaker 0% mute
    else
        for c in Master 'Line out' Headphone; do amixer -q -c0 sset "$c" 0% mute 2>/dev/null; done
        amixer -q -c0 sset Speaker 100%,0% unmute
    fi
    echo "--- mixer for $t:"
    for c in Master 'Line out' Speaker; do
        amixer -c0 sget "$c" 2>/dev/null | sed -n "s/^ *Front \(Left\|Right\):/  $c \1:/p"
    done
    echo "--- aplay $t"
    /usr/bin/aplay -v -D plughw:0,0 /$t.wav 2>&1 | grep -E -i 'playing|format|rate|error|cannot|unable' | head -8
    sleep 1
done
echo "=== PLAY-END"
poweroff -f
EOF
    chmod +x "$root/init"
    (cd "$root" && find . | cpio -o -H newc --quiet | gzip -6) > "$OUT/initramfs.cpio.gz"
}

build_initramfs
echo "kernel:    $KVER"
echo "qemu:      $QEMU"
echo "work dir:  $OUT"

rc=0
for m in $MACHINES; do
    log=$OUT/audio-$m.log
    wav=$OUT/out-$m.wav
    rm -f "$wav"
    timeout 300 "$QEMU" -M "$m" -m 512 -bios "$BIOS" -nographic \
        -audiodev wav,id=snd0,path="$wav" -global screamer.audiodev=snd0 \
        -kernel "$KERNEL" -initrd "$OUT/initramfs.cpio.gz" \
        -append "console=ttyPZ0" ${QEMU_EXTRA:-} > "$log" 2>&1 || true
    echo
    echo "################ $m  (log: $log)"
    tr -d '\r' < "$log" | sed -n '/=== PLAY-BEGIN/,/=== PLAY-END/p'
    grep -q "=== PLAY-END" "$log" || { echo "!! guest did not finish; tail:"; tr -d '\r' < "$log" | tail -20; rc=1; }
    if [ -s "$wav" ]; then
        python3 -I "$HERE/wavtool.py" analyse "$wav" || rc=1
    else
        echo "!! no recording at $wav"; rc=1
    fi
done
exit $rc

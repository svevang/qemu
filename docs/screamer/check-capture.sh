#!/bin/bash
# Capture test for the screamer: record with arecord inside a Debian ports
# powerpc guest and check timing and size, then record while playing.
#
# Local experiment, not for upstream.
#
# Usage: check-capture.sh [machine...]      (default: mac99 g3beige)
# Env:   QEMU=..  BIOS=..  KROOT=..  OUT=..  BACKENDS="none wav"
#        QEMU_EXTRA="..." extra QEMU arguments (e.g. -trace ...)
#
# KROOT: same extracted debs as check-audio.sh.
# Backends: "none" has an input voice that delivers silence (normal input
# path); "wav" has no input voices, so the device's silence fallback is
# used. Neither can supply a known signal, so content is only checked to
# be silence; timing and size check the DMA pacing.
#
# Checks per recording: elapsed time ~3 s, size = rate * 4 * 3 + 44 bytes.
# Full duplex: aplay (440 Hz, 3 s) and arecord (3 s) at the same time; on
# the wav backend the playback recording is analysed too.

set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
QEMU=${QEMU:-$HERE/../../build-screamer/qemu-system-ppc}
BIOS=${BIOS:-/home/family/src/openbios/obj-ppc/openbios-qemu.elf}
KROOT=${KROOT:?set KROOT to the directory holding the extracted debs}
OUT=${OUT:-$(mktemp -d)}
MACHINES=${*:-mac99 g3beige}
BACKENDS=${BACKENDS:-none wav}

KVER=$(ls "$KROOT/usr/lib/modules" | head -1)
MODDIR=$KROOT/usr/lib/modules/$KVER
KERNEL=$MODDIR/vmlinuz
MODS="sound/soundcore sound/core/snd sound/core/snd-timer sound/core/snd-pcm sound/ppc/snd-powermac"
LIBDIR=usr/lib/powerpc-linux-gnu

build_initramfs() {
    local root=$OUT/initramfs
    rm -rf "$root"
    mkdir -p "$root"/{bin,proc,sys,dev,mod,lib,tmp,usr/bin,$LIBDIR,usr/share}
    cp "$KROOT/usr/bin/busybox" "$root/bin/busybox"
    for m in $MODS; do
        xz -dc "$MODDIR/kernel/$m.ko.xz" > "$root/mod/$(basename "$m").ko"
    done
    cp "$KROOT/usr/bin/aplay" "$KROOT/usr/bin/amixer" "$root/usr/bin/"
    ln -s aplay "$root/usr/bin/arecord"
    cp -L "$KROOT/$LIBDIR/ld.so.1" "$root/lib/ld.so.1"
    for l in libc.so.6 libm.so.6 libasound.so.2; do
        cp -L "$KROOT/$LIBDIR/$l" "$root/$LIBDIR/$l"
    done
    cp -a "$KROOT/usr/share/alsa" "$root/usr/share/"
    python3 -I "$HERE/wavtool.py" gen "$root/t440.wav" 440 44100 3

    cat > "$root/init" <<'EOF'
#!/bin/busybox sh
/bin/busybox --install -s /bin
mount -t proc proc /proc
mount -t sysfs sys /sys
mount -t devtmpfs dev /dev 2>/dev/null
mount -t tmpfs tmp /tmp
for m in soundcore snd snd-timer snd-pcm snd-powermac; do
    insmod /mod/$m.ko || echo "insmod $m: FAILED"
done
export LD_LIBRARY_PATH=/usr/lib/powerpc-linux-gnu
up() { cut -d' ' -f1 /proc/uptime; }
report() {   # file rate t0 t1
    size=$(wc -c < $1)
    nz=$(dd if=$1 bs=44 skip=1 2>/dev/null | tr -d '\000' | wc -c)
    echo "RESULT $2 elapsed $(echo "$4 $3" | awk '{printf "%.2f", $1-$2}') size $size expect $(($2 * 4 * 3 + 44)) nonzero $nz"
}
amixer -q -c0 sset 'Auto Mute' off 2>/dev/null
for c in Master 'Line out' Headphone Speaker; do amixer -q -c0 sset "$c" 100% unmute 2>/dev/null; done
echo "=== CAPTURE-BEGIN"
for r in 44100 22050; do
    t0=$(up)
    arecord -q -D plughw:0,0 -f S16_LE -c 2 -r $r -d 3 /tmp/c$r.wav 2>&1 | head -3
    t1=$(up)
    report /tmp/c$r.wav $r $t0 $t1
done
echo "--- full duplex"
t0=$(up)
aplay -q -D plughw:0,0 /t440.wav &
arecord -q -D plughw:0,0 -f S16_LE -c 2 -r 44100 -d 3 /tmp/cdup.wav 2>&1 | head -3
wait
t1=$(up)
report /tmp/cdup.wav 44100 $t0 $t1
echo "=== CAPTURE-END"
poweroff -f
EOF
    chmod +x "$root/init"
    (cd "$root" && find . | cpio -o -H newc --quiet | gzip -6) > "$OUT/initramfs.cpio.gz"
}

build_initramfs
echo "kernel:    $KVER"
echo "work dir:  $OUT"

rc=0
for m in $MACHINES; do
    for b in $BACKENDS; do
        log=$OUT/capture-$m-$b.log
        wav=$OUT/play-$m-$b.wav
        rm -f "$wav"
        if [ "$b" = wav ]; then
            ad="wav,id=snd0,path=$wav"
        else
            ad="none,id=snd0"
        fi
        timeout 300 "$QEMU" -M "$m" -m 512 -bios "$BIOS" -nographic \
            -audiodev "$ad" -global screamer.audiodev=snd0 \
            -kernel "$KERNEL" -initrd "$OUT/initramfs.cpio.gz" \
            -append "console=ttyPZ0" ${QEMU_EXTRA:-} > "$log" 2>&1 || true
        echo
        echo "################ $m / audiodev $b  (log: $log)"
        tr -d '\r' < "$log" | sed -n '/=== CAPTURE-BEGIN/,/=== CAPTURE-END/p' | grep -v '^\['
        if ! grep -q "=== CAPTURE-END" "$log"; then
            echo "!! guest did not finish; tail:"; tr -d '\r' < "$log" | tail -15; rc=1
        fi
        grep -q -E "soft lockup|BUG:|Oops" "$log" && { echo "!! kernel problem in log"; rc=1; }
        # each recording: size exact, elapsed 2.5-4.5 s, content silent
        tr -d '\r' < "$log" | awk '/^RESULT/ {
            ok = ($6 == $8) && ($4 >= 2.5) && ($4 <= 4.5) && ($10 == 0)
            print "  check " $2 " Hz: " (ok ? "ok" : "FAIL"); if (!ok) bad = 1 }
            END { exit bad }' || rc=1
        if [ "$b" = wav ] && [ -s "$wav" ]; then
            echo "  playback during full duplex:"
            python3 -I "$HERE/wavtool.py" analyse "$wav" | sed 's/^/    /' | grep -v note: || rc=1
        fi
    done
done
exit $rc

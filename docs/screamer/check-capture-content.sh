#!/bin/bash
# Capture *content* test for the screamer, using PipeWire.
#
# Local experiment, not for upstream.
#
# The host plays a 523 Hz tone into a temporary PipeWire virtual
# microphone (pw-testnodes.sh); QEMU's pipewire audiodev records from it
# and plays into a null sink (nothing reaches the speakers). The guest
# records four 2 s clips with arecord and prints them as base64 on the
# serial console; the host decodes and analyses them:
#
#   c1  44100 Hz  gain 15  CD source on   -> 523 Hz, full scale
#   c2  22050 Hz  gain 15  CD source on   -> 523 Hz, full scale
#   c3  44100 Hz  gain 7   CD source on   -> 523 Hz, ~25% (12 dB less)
#   c4  44100 Hz  gain 15  no source      -> silence (mux mute)
#
# Usage: check-capture-content.sh [machine...]  (default: mac99 g3beige)
# Env:   QEMU=..  BIOS=..  KROOT=..  OUT=..
# Needs a QEMU built with the pipewire audio backend.

set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
QEMU=${QEMU:-$HERE/../../build-screamer/qemu-system-ppc}
BIOS=${BIOS:-/home/family/src/openbios/obj-ppc/openbios-qemu.elf}
KROOT=${KROOT:?set KROOT to the directory holding the extracted debs}
OUT=$(cd "${OUT:?set OUT to a work directory}" 2>/dev/null && pwd || { mkdir -p "$OUT" && cd "$OUT" && pwd; })
MACHINES=${*:-mac99 g3beige}
TONE_HZ=523

KVER=$(ls "$KROOT/usr/lib/modules" | head -1)
MODDIR=$KROOT/usr/lib/modules/$KVER
KERNEL=$MODDIR/vmlinuz
MODS="sound/soundcore sound/core/snd sound/core/snd-timer sound/core/snd-pcm sound/ppc/snd-powermac"
LIBDIR=usr/lib/powerpc-linux-gnu

PLAYER_PID=
cleanup() {
    [ -n "$PLAYER_PID" ] && kill "$PLAYER_PID" 2>/dev/null || true
    "$HERE/pw-testnodes.sh" down "$OUT" || true
}
trap cleanup EXIT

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

    cat > "$root/init" <<'EOF'
#!/bin/busybox sh
/bin/busybox --install -s /bin
mount -t proc proc /proc
mount -t sysfs sys /sys
mount -t devtmpfs dev /dev 2>/dev/null
mount -t tmpfs tmp /tmp
echo 1 > /proc/sys/kernel/printk      # keep kernel messages out of the dumps
for m in soundcore snd snd-timer snd-pcm snd-powermac; do
    insmod /mod/$m.ko || echo "insmod $m: FAILED"
done
export LD_LIBRARY_PATH=/usr/lib/powerpc-linux-gnu
cs() { amixer -q -c0 cset name="$1" "$2" 2>/dev/null || echo "(no control '$1')"; }
sources() { for c in 'CD Capture Switch' 'Line Capture Switch' 'Mic Capture Switch'; do cs "$c" $1; done; }
clip() {   # name rate gain source(on|off)
    cs 'Master Capture Volume' $3,$3
    sources off; [ $4 = on ] && cs 'CD Capture Switch' on
    arecord -q -D plughw:0,0 -f S16_LE -c 2 -r $2 -d 2 /tmp/$1.wav 2>&1 | head -3
    echo "=== CLIP $1 rate $2 gain $3 source $4"
    base64 /tmp/$1.wav
    echo "=== CLIPEND"
}
echo "=== CONTENT-BEGIN"
amixer -c0 cget name='Master Capture Volume' | grep -E "values|: values"
clip c1 44100 15 on
clip c2 22050 15 on
clip c3 44100 7 on
clip c4 44100 15 off
echo "=== CONTENT-END"
poweroff -f
EOF
    chmod +x "$root/init"
    (cd "$root" && find . | cpio -o -H newc --quiet | gzip -6) > "$OUT/initramfs.cpio.gz"
}

build_initramfs
python3 -I "$HERE/wavtool.py" gen "$OUT/tone.wav" $TONE_HZ 44100 120
"$HERE/pw-testnodes.sh" up "$OUT" > /dev/null

rc=0
for m in $MACHINES; do
    log=$OUT/content-$m.log
    pw-play --target qemu-scr-feed "$OUT/tone.wav" &
    PLAYER_PID=$!
    timeout 400 "$QEMU" -M "$m" -m 512 -bios "$BIOS" -nographic \
        -audiodev pipewire,id=snd0,in.name=qemu-scr-src,out.name=qemu-scr-sink \
        -global screamer.audiodev=snd0 \
        -kernel "$KERNEL" -initrd "$OUT/initramfs.cpio.gz" \
        -append "console=ttyPZ0 quiet" > "$log" 2>&1 || true
    kill "$PLAYER_PID" 2>/dev/null || true
    wait "$PLAYER_PID" 2>/dev/null || true
    PLAYER_PID=

    echo
    echo "################ $m  (log: $log)"
    if ! grep -q "=== CONTENT-END" "$log"; then
        echo "!! guest did not finish; tail:"; tr -d '\r' < "$log" | tail -15; rc=1; continue
    fi
    # split the base64 dumps out of the console log and decode them
    tr -d '\r' < "$log" | awk -v dir="$OUT" -v m="$m" '
        /^=== CLIP / { f = dir "/" m "-" $3 ".b64"; info[$3] = $0; next }
        /^=== CLIPEND/ { close(f); f = ""; next }
        f { print > f }'
    for c in c1 c2 c3 c4; do
        b=$OUT/$m-$c.b64
        if ! base64 -d "$b" > "$OUT/$m-$c.wav" 2>/dev/null; then
            echo "  $c: could not decode"; rc=1; continue
        fi
        echo "  $(tr -d '\r' < "$log" | grep "^=== CLIP $c " | sed 's/^=== CLIP //')"
        python3 -I "$HERE/wavtool.py" analyse "$OUT/$m-$c.wav" | grep -v -E '^note:|^file:' | sed 's/^/    /' || true
    done
done
exit $rc

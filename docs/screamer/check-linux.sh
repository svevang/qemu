#!/bin/bash
# Level-2 screamer test: boot a Debian ports powerpc kernel with a tiny
# busybox initramfs, show what Linux sees under mac-io/davbus, load
# snd-powermac and report what the driver does. Powers off when done.
#
# Local experiment, not for upstream.
#
# Usage: check-linux.sh [machine...]        (default: mac99 g3beige)
# Env:   QEMU=..  BIOS=..  KROOT=<extracted debs>  OUT=<work dir>
#
# KROOT must contain the extracted linux-binary, linux-modules and
# busybox-static powerpc .debs (dpkg-deb -x).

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
# snd-powermac and its dependencies, in load order
MODS="sound/soundcore sound/core/snd sound/core/snd-timer sound/core/snd-pcm sound/ppc/snd-powermac"

build_initramfs() {
    local root=$OUT/initramfs
    rm -rf "$root"
    mkdir -p "$root"/{bin,proc,sys,dev,mod}
    cp "$KROOT/usr/bin/busybox" "$root/bin/busybox"
    for m in $MODS; do
        xz -dc "$MODDIR/kernel/$m.ko.xz" > "$root/mod/$(basename "$m").ko"
    done
    cat > "$root/init" <<EOF
#!/bin/busybox sh
/bin/busybox --install -s /bin
mount -t proc proc /proc
mount -t sysfs sys /sys
mount -t devtmpfs dev /dev 2>/dev/null
echo "=== DT-BEGIN"
for n in \$(find /proc/device-tree/ -type d -path '*davbus*'); do
    echo "node \$n"
    for p in \$(ls \$n); do
        [ -f "\$n/\$p" ] || continue
        printf '  %-28s ' "\$p"
        if [ "\$p" = name ] || [ "\$p" = compatible ] || [ "\$p" = device_type ] || [ "\$p" = model ]; then
            tr '\0' ' ' < "\$n/\$p"; echo
        else
            hexdump -v -e '4/1 "%02x" " "' "\$n/\$p" | cut -c1-90; echo
        fi
    done
done
echo "=== DT-END"
echo "=== INSMOD-BEGIN"
for m in $(for m in $MODS; do printf '%s ' "$(basename "$m")"; done); do
    insmod /mod/\$m.ko && echo "insmod \$m: ok" || echo "insmod \$m: FAILED"
done
echo "=== INSMOD-END"
echo "=== DMESG-BEGIN"
dmesg | grep -i -E 'snd|awacs|screamer|davbus|sound|beep|audio|burgundy|tumbler|dbdma'
echo "=== DMESG-END"
echo "=== ASOUND-BEGIN"
cat /proc/asound/cards 2>&1
ls /dev/snd 2>&1
echo "=== ASOUND-END"
poweroff -f
EOF
    chmod +x "$root/init"
    (cd "$root" && find . | cpio -o -H newc --quiet | gzip -9) > "$OUT/initramfs.cpio.gz"
}

build_initramfs
echo "kernel:    $KVER"
echo "qemu:      $QEMU"
echo "bios:      $BIOS"
echo "work dir:  $OUT"

for m in $MACHINES; do
    log=$OUT/linux-$m.log
    timeout 180 "$QEMU" -M "$m" -m 512 -bios "$BIOS" -nographic \
        -kernel "$KERNEL" -initrd "$OUT/initramfs.cpio.gz" \
        -append "console=ttyPZ0 loglevel=7" > "$log" 2>&1 || true
    echo
    echo "################ $m  (full log: $log)"
    tr -d '\r' < "$log" | sed -n '/=== DT-BEGIN/,/=== ASOUND-END/p'
    grep -q "=== ASOUND-END" "$log" || { echo "!! guest did not finish; tail of log:"; tr -d '\r' < "$log" | tail -25; }
done

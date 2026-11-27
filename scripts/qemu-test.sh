#!/usr/bin/env bash
# Boot a kernel in QEMU with a busybox initramfs and run scripts/test.sh.
# No root needed on the host. Usage:
#   KDIR=/path/to/built/linux ./scripts/qemu-test.sh
# KDIR must contain a built bzImage and i2c-stub.ko (CONFIG_I2C_STUB=m).
# Needs on the host: qemu-system-x86_64, busybox (static), i2c-tools.
set -euo pipefail

KDIR=${KDIR:?set KDIR to a built kernel tree}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

make -C "$ROOT" module KDIR="$KDIR" >/dev/null
gcc -static -O2 -I"$ROOT/include" -o "$WORK/vsensor_cli" "$ROOT/tools/vsensor_cli.c"

R=$WORK/root
mkdir -p "$R"/{bin,sbin,lib,lib64,proc,sys,dev,tmp,t}
cp "$(command -v busybox)" "$R/bin/busybox"
for app in sh mount awk grep sleep cat echo dmesg insmod rmmod modprobe tail reboot; do
	ln -s busybox "$R/bin/$app"
done
# i2c-tools are dynamically linked: copy them with their libraries.
for tool in i2cset i2cget; do
	bin=$(command -v $tool)
	cp "$bin" "$R/bin/"
	for lib in $(ldd "$bin" | grep -o '/[^ ]*'); do
		mkdir -p "$R$(dirname "$lib")"
		cp -L "$lib" "$R$lib"
	done
done
cp "$ROOT/driver/vsensor.ko" "$R/t/"
cp "$(find "$KDIR" -name i2c-stub.ko | head -n 1)" "$R/t/"
cp "$WORK/vsensor_cli" "$ROOT/scripts/test.sh" "$R/t/"

cat > "$R/init" <<'EOF'
#!/bin/sh
mount -t proc proc /proc
mount -t sysfs sys /sys
mount -t devtmpfs dev /dev
mount -t tmpfs tmp /tmp
cd /t
if CLI=./vsensor_cli KO=./vsensor.ko STUB_KO=./i2c-stub.ko sh ./test.sh; then
	echo "QEMU-RESULT: PASS"
else
	echo "QEMU-RESULT: FAIL"
fi
reboot -f
EOF
chmod +x "$R/init"
(cd "$R" && find . | cpio -o -H newc 2>/dev/null | gzip) > "$WORK/initrd.gz"

timeout 300 qemu-system-x86_64 -m 512 -smp 2 -nographic -no-reboot \
	-kernel "$KDIR/arch/x86/boot/bzImage" -initrd "$WORK/initrd.gz" \
	-append "console=ttyS0 quiet panic=-1" | tee "$WORK/log.txt"

grep -q "QEMU-RESULT: PASS" "$WORK/log.txt"

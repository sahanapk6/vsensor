#!/bin/sh
# End-to-end test with no hardware: i2c-stub plays the TMP102 chip.
# Run as root from the repo root:  sudo ./scripts/test.sh
# Needs: i2c-tools (i2cset/i2cget) and the i2c-stub kernel module.
#
# TMP102 registers are big-endian; i2cset/i2cget "w" use SMBus order
# (low byte first), so every chip value below is written byte-swapped:
#   config 0x60A0 -> 0xa060      temp 0x1900 (25.0 C)   -> 0x0019
#   config 0x61A0 -> 0xa061 (SD) temp 0xF580 (-10.5 C)  -> 0x80f5
set -eu

CLI=${CLI:-./tools/vsensor_cli}
KO=${KO:-driver/vsensor.ko}
ADDR=0x48
FAILED=0
dmesg -C 2>/dev/null || true

pass() { echo "PASS: $*"; }
fail() { echo "FAIL: $*"; FAILED=1; }

modprobe i2c-stub chip_addr=$ADDR 2>/dev/null || insmod "${STUB_KO:?no i2c-stub}" chip_addr=$ADDR
BUS=""
for d in /sys/bus/i2c/devices/i2c-*; do
	if grep -q "SMBus stub" "$d/name"; then BUS=${d##*/i2c-}; fi
done
[ -n "$BUS" ] || { echo "FAIL: no i2c-stub bus"; exit 1; }
echo "i2c-stub is bus $BUS"

i2cset -f -y "$BUS" $ADDR 0x01 0xa060 w   # power-on config
i2cset -f -y "$BUS" $ADDR 0x00 0x0019 w   # 25.0 C

insmod "$KO" period_ms=20
echo vtmp102 $ADDR > /sys/bus/i2c/devices/i2c-$BUS/new_device
sleep 0.2
DEV=/dev/vsensor0
[ -c $DEV ] && pass "probe created $DEV" || fail "$DEV missing"

conf=$(i2cget -f -y "$BUS" $ADDR 0x01 w)
[ "$conf" = "0xa061" ] && pass "chip parked in shutdown after probe" \
	|| fail "config after probe = $conf, want 0xa061"

out=$($CLI read 3)
echo "$out"
[ "$(echo "$out" | grep -c ' 25.000 C')" -eq 3 ] && pass "blocking read: 25.000 C" \
	|| fail "blocking read"

i2cset -f -y "$BUS" $ADDR 0x00 0x80f5 w   # -10.5 C
out=$($CLI poll 5)
echo "$out" | tail -n 1
echo "$out" | tail -n 1 | grep -q ' -10.500 C' && pass "negative temperature decoded" \
	|| fail "negative temperature"

if $CLI period 1 2>/dev/null; then fail "period 1 ms accepted"; else pass "bad period rejected"; fi

# Keep the device open without reading so the FIFO fills and overflows.
$CLI period 10
exec 3<$DEV
conf=$(i2cget -f -y "$BUS" $ADDR 0x01 w)
[ "$conf" = "0xa060" ] && pass "chip awake while open" || fail "config while open = $conf"
sleep 1.5
stats=$($CLI stats)
echo "$stats"
overruns=$(echo "$stats" | awk '/overruns/ {print $3}')
level=$(echo "$stats" | awk '/fifo_level/ {print $3}')
[ "$overruns" -gt 0 ] && [ "$level" -eq 64 ] && pass "FIFO full, oldest dropped" \
	|| fail "overrun: overruns=$overruns level=$level"
$CLI flush
level=$($CLI stats | awk '/fifo_level/ {print $3}')
[ "$level" -le 2 ] && pass "flush emptied FIFO" || fail "flush left $level"
exec 3<&-
sleep 0.1
conf=$(i2cget -f -y "$BUS" $ADDR 0x01 w)
[ "$conf" = "0xa061" ] && pass "chip back in shutdown after last close" \
	|| fail "config after close = $conf"

# Unbind the chip while a reader is blocked: it must get ENODEV, no oops.
$CLI read 1000000 > /tmp/vs_reader.out 2>&1 &
RPID=$!
sleep 0.3
echo $ADDR > /sys/bus/i2c/devices/i2c-$BUS/delete_device
rc=0; wait $RPID || rc=$?
[ $rc -ne 0 ] && grep -q "No such device" /tmp/vs_reader.out \
	&& pass "reader got ENODEV after unbind" || fail "unbind: rc=$rc $(tail -n 1 /tmp/vs_reader.out)"
[ ! -e $DEV ] && pass "$DEV removed" || fail "$DEV still present"

rmmod vsensor && pass "module unloaded" || fail "rmmod"
rmmod i2c_stub 2>/dev/null || true

if dmesg | grep -E "BUG:|WARNING:|Oops|possible circular locking|inconsistent lock state|sleeping function called|use-after-free"; then
	fail "kernel log has warnings"
else
	pass "kernel log clean"
fi
dmesg | grep vsensor | tail -n 5

[ $FAILED -eq 0 ] && echo "All tests passed." || { echo "Some tests FAILED."; exit 1; }

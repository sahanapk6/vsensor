#!/usr/bin/env bash
# End-to-end test: load the module, exercise every feature, unload.
# Run as root from the repo root:  sudo ./scripts/test.sh
set -euo pipefail

CLI=./tools/vsensor_cli
pass() { echo "PASS: $*"; }
fail() { echo "FAIL: $*"; dmesg | tail -n 20; exit 1; }

cleanup() { exec 3<&- 2>/dev/null || true; rmmod vsensor 2>/dev/null || true; }
trap cleanup EXIT

rmmod vsensor 2>/dev/null || true
insmod driver/vsensor.ko period_ms=20
[ -c /dev/vsensor ] || fail "/dev/vsensor was not created"
pass "module loaded, /dev/vsensor exists"

out=$($CLI read 5)
[ "$(echo "$out" | grep -c '^seq=')" -eq 5 ] || fail "blocking read"
pass "blocking read returned 5 samples"

out=$($CLI poll 5)
[ "$(echo "$out" | grep -c '^seq=')" -eq 5 ] || fail "poll read"
pass "poll + O_NONBLOCK read returned 5 samples"

if $CLI period 1 2>/dev/null; then fail "period 1 ms should be rejected"; fi
pass "out-of-range period rejected with EINVAL"

# Overrun: keep the device open (so it keeps sampling) without reading.
# 10 ms period for 1.5 s = ~150 samples into a 64-entry FIFO.
$CLI period 10
exec 3</dev/vsensor
sleep 1.5
stats=$($CLI stats)
echo "$stats"
overruns=$(echo "$stats" | awk '/overruns/ {print $3}')
level=$(echo "$stats" | awk '/fifo_level/ {print $3}')
[ "$overruns" -gt 0 ] || fail "expected overruns > 0"
[ "$level" -eq 64 ] || fail "expected a full FIFO (64), got $level"
pass "FIFO filled and oldest samples were dropped"

$CLI flush
level=$($CLI stats | awk '/fifo_level/ {print $3}')
[ "$level" -le 1 ] || fail "flush left $level samples"
pass "flush emptied the FIFO"
exec 3<&-

rmmod vsensor
[ ! -e /dev/vsensor ] || fail "/dev/vsensor still present after rmmod"
pass "module unloaded cleanly"
dmesg | grep vsensor | tail -n 5
echo "All tests passed."

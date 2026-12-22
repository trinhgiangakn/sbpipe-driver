#!/bin/bash
set -e

KO_PATH="${1:-./sbpipe.ko}"
STRESS_SECS="${2:-60}"
MODE="${3:-}"

echo "1. Clean old module & clear dmesg"
sudo rmmod sbpipe 2>/dev/null || true
sudo dmesg -C

echo "2. Load module ($KO_PATH)"
sudo insmod "$KO_PATH"
sudo chmod 666 /dev/sbpipe0 /dev/sbpipe1

if [ "$MODE" = "--stress-only" ]; then
    echo "3. Run TC11 only (stress ${STRESS_SECS}s)"
    ./test_sbpipe --stress-only "$STRESS_SECS"
    sudo rmmod sbpipe
    echo "4. Check dmesg for Oops / BUG / WARNING"
    if sudo dmesg | grep -iE "Oops|BUG:|WARNING:|KASAN:|lockdep"; then
        echo "FAIL: Kernel warning/error detected in dmesg!"
        exit 1
    fi
    echo "[PASS] dmesg is completely clean"
    exit 0
fi

echo "3. Run TC01-TC09 & TC11 (stress ${STRESS_SECS}s, capacity=4096)"
./test_sbpipe "$STRESS_SECS"

echo "4. Run TC10: rmmod refused while open, clean after close"
exec 3< /dev/sbpipe0
if sudo rmmod sbpipe 2>/dev/null; then
    echo "FAIL [TC10]: rmmod succeeded while fd 3 was open!"
    exec 3<&-
    exit 1
fi
echo "[PASS] TC10a: rmmod refused while open"
exec 3<&-

sudo rmmod sbpipe
if ls /dev/sbpipe* 2>/dev/null || ls /sys/class/sbpipe 2>/dev/null || grep -q sbpipe /proc/devices; then
    echo "FAIL [TC10b]: stale resources left after rmmod!"
    exit 1
fi
echo "[PASS] TC10b: rmmod cleaned up /dev, /sys/class, /proc/devices"

echo "5. Run TC12: non-default capacity=1024"
sudo insmod "$KO_PATH" capacity=1024
sudo chmod 666 /dev/sbpipe0 /dev/sbpipe1
./test_sbpipe --capacity 1024 3
sudo rmmod sbpipe
echo "[PASS] TC12: non-default capacity=1024 verified"

echo "6. Check dmesg for Oops / BUG / WARNING"
if sudo dmesg | grep -iE "Oops|BUG:|WARNING:|KASAN:|lockdep"; then
    echo "FAIL: Kernel warning/error detected in dmesg!"
    exit 1
fi
echo "[PASS] dmesg is completely clean"
echo "ALL TESTS PASSED"
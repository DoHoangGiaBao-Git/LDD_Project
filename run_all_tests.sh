#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
KO_PATH="$ROOT_DIR/driver/sbpipe.ko"
STRESS_SEC="${1:-60}"

echo "[1/7] Building driver and test binaries..."
make -C "$ROOT_DIR/driver"
gcc -O2 -Wall -Wextra -Werror "$ROOT_DIR/tests/test_basic.c" -o "$ROOT_DIR/tests/test_basic"
gcc -O2 -Wall -Wextra -Werror -pthread "$ROOT_DIR/tests/test_stress.c" -o "$ROOT_DIR/tests/test_stress"

DMESG_START=$(dmesg | wc -l)

echo "[2/7] Loading sbpipe.ko..."
sudo rmmod sbpipe 2>/dev/null || true
sudo insmod "$KO_PATH"
sudo chmod 666 /dev/sbpipe0 /dev/sbpipe1

echo "[3/7] Verifying rmmod fails while device is open..."
sleep 1 < /dev/sbpipe0 &
HOLDER_PID=$!
sleep 0.2
if sudo rmmod sbpipe 2>/dev/null; then
    echo "[FAIL] rmmod succeeded while device was still open!"
    exit 1
fi
wait "$HOLDER_PID"
echo "[PASS] rmmod properly blocked while device is busy"

echo "[4/7] Running basic & edge-case tests (TC01 - TC10)..."
"$ROOT_DIR/tests/test_basic"

echo "[5/7] Running multi-threaded stress test (${STRESS_SEC}s)..."
"$ROOT_DIR/tests/test_stress" "$STRESS_SEC"

echo "[6/7] Running negative test (disable_lock=1)..."
sudo rmmod sbpipe
sudo insmod "$KO_PATH" disable_lock=1
sudo chmod 666 /dev/sbpipe0 /dev/sbpipe1
"$STRESS_BIN" 5 --expect-fail

echo "[7/7] Unloading module and auditing dmesg..."
sudo rmmod sbpipe
if ls /dev/sbpipe* >/dev/null 2>&1; then
    echo "[FAIL] Device nodes were not cleaned up!"
    exit 1
fi

NEW_LOGS=$(dmesg | tail -n +"$((DMESG_START + 1))")
echo "--- Kernel logs during test run ---"
echo "$NEW_LOGS"
echo "-----------------------------------"

if echo "$NEW_LOGS" | grep -Eqi "Oops|BUG:|WARNING:|Call Trace"; then
    echo "[FAIL] Kernel warning or Oops detected in dmesg!"
    exit 1
fi

echo "=== ALL AUTOMATED TESTS PASSED CLEANLY (EXIT 0) ==="
exit 0

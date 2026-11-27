#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0
# Automated End-to-End Integration Test for vbmc_guardian.ko & userspace tools

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
KO_PATH="${ROOT_DIR}/driver/vbmc_guardian.ko"
CTL_BIN="${ROOT_DIR}/userspace/vbmc_ctl"

echo "=== [1/7] Building Kernel Module & User-space Utilities ==="
make -C "${ROOT_DIR}/driver"
make -C "${ROOT_DIR}/userspace"
modinfo "${KO_PATH}"

if [[ "$(id -u)" -ne 0 ]]; then
    echo "NOTE: Skipping live insmod test (requires root privileges)."
    exit 0
fi

cleanup() {
    if lsmod | grep -q "^vbmc_guardian "; then
        rmmod vbmc_guardian || true
    fi
}
trap cleanup EXIT

echo "=== [2/7] Loading vbmc_guardian.ko into Running Kernel ==="
modprobe watchdog 2>/dev/null || true
insmod "${KO_PATH}" initial_timeout=10
sleep 1

test -c /dev/vbmc0
echo "Character device /dev/vbmc0 is online."

echo "=== [3/7] Verifying Character Device Read & Sysfs Telemetry ==="
cat /dev/vbmc0
SYSFS_DIR="$(find /sys/devices/platform -maxdepth 2 -name "vbmc_guardian*" | head -n 1)"
test -n "${SYSFS_DIR}"
echo "Sysfs temp_mc     : $(cat "${SYSFS_DIR}/telemetry/temp_mc")"
echo "Sysfs fan_rpm     : $(cat "${SYSFS_DIR}/telemetry/fan_rpm")"
echo "Sysfs volt_12v_mv : $(cat "${SYSFS_DIR}/telemetry/volt_12v_mv")"

echo "=== [4/7] Verifying Debugfs Raw Hardware Register Dump ==="
if [[ -f /sys/kernel/debug/vbmc_guardian/regdump ]]; then
    cat /sys/kernel/debug/vbmc_guardian/regdump
fi

echo "=== [5/7] Testing Fault Injection, Asynchronous poll() Wakeup & Fan Failsafe ==="
"${CTL_BIN}" clear-irq
"${CTL_BIN}" fault overtemp

# Block in poll() until thermal runaway crosses threshold and triggers IRQ wakeup
"${CTL_BIN}" wait-irq 5000
# Allow bottom-half workqueue & next tach sample to reflect 100% fan boost RPM
sleep 2
STATUS_OUT="$("${CTL_BIN}" status)"
echo "${STATUS_OUT}"

echo "${STATUS_OUT}" | grep -q "EMERGENCY 100% BOOST"
echo "Verified: Autonomous bottom-half workqueue engaged 100% emergency fan boost!"

echo "=== [6/7] Clearing Faults & Testing Watchdog Keepalive IOCTL ==="
"${CTL_BIN}" fault clear
"${CTL_BIN}" clear-irq
"${CTL_BIN}" wdt-timeout 12
"${CTL_BIN}" wdt-ping

echo "=== [7/7] Unloading Module & Checking Kernel Log ==="
rmmod vbmc_guardian
dmesg | tail -n 15

echo "ALL KERNEL DRIVER INTEGRATION TESTS PASSED!"

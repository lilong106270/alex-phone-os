#!/bin/sh
# usage: run-qemu.sh <logfile> [seconds]
# Kernel loops forever after printing; timeout ends QEMU (expected rc=124).
LOG=${1:?logfile required}
SECS=${2:-5}
cd "$(dirname "$0")"
timeout "$SECS" qemu-system-aarch64 \
  -machine virt,gic-version=3 \
  -cpu cortex-a72 \
  -m 512M \
  -display none -monitor none \
  -serial file:"$LOG" \
  -kernel "$PWD/Image"
echo "qemu exited rc=$? (124 = timeout, expected)"

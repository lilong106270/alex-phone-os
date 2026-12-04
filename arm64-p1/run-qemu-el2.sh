#!/bin/sh
# usage: run-qemu-el2.sh <logfile> [seconds]
# Same as run-qemu.sh but with virtualization=on so QEMU enters the
# kernel at EL2 (like real SDM845 via ABL); boot.S must drop to EL1.
LOG=${1:?logfile required}
SECS=${2:-8}
cd "$(dirname "$0")"
timeout "$SECS" qemu-system-aarch64 \
  -machine virt,gic-version=3,virtualization=on \
  -cpu cortex-a72 \
  -m 512M \
  -display none -monitor none \
  -serial file:"$LOG" \
  -kernel "$PWD/Image"
echo "qemu exited rc=$? (124 = timeout, expected)"

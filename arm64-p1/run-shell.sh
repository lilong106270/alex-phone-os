#!/bin/sh
# usage: run-shell.sh <logfile>
# Full boot (S1-S7) into the S8 serial shell, with scripted commands
# fed over -serial stdio after a delay (shell is listening by then).
# The writer keeps stdin open past the last command; timeout ends
# QEMU (expected). Serial output (stdout) lands in the logfile.
LOG=${1:?logfile required}
cd "$(dirname "$0")"
( sleep 5; printf 'help\rver\rmem\rtick\r'; sleep 20 ) | \
timeout 12 qemu-system-aarch64 \
  -machine virt,gic-version=3 \
  -cpu cortex-a72 \
  -m 512M \
  -display none -monitor none \
  -serial stdio \
  -kernel "$PWD/Image" > "$LOG" 2>/dev/null
echo "shell run done (log: $LOG)"

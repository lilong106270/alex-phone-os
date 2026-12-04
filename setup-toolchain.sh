#!/bin/sh
# Alex Phone OS host toolchain (Ubuntu 24.04). Run once on a fresh machine.
set -e
sudo apt-get update
sudo apt-get install -y gcc-aarch64-linux-gnu qemu-system-arm python3 python3-pil
which aarch64-linux-gnu-gcc qemu-system-aarch64
echo "Toolchain OK. Build: cd arm64-p1 && ./build.sh"

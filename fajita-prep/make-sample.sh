#!/bin/sh
# Build the structural sample boot.img from the current P1 virt Image.
# NOT flashable: virt kernel (PL011/virt memmap) + virt DTB placeholder.
set -e
cd "$(dirname "$0")"
ROOT="$PWD/.."

# kernel blob in fajita form: gzip(Image) with DTB appended (Image.gz-dtb).
# The DTB appended here is the QEMU virt DTB - a placeholder only.
gzip -9 -c "$ROOT/arm64-p1/Image" > sample-kernel.gz
cat "$ROOT/state/virt.dtb" >> sample-kernel.gz

# minimal placeholder ramdisk (content meaningless; exercises padding)
printf 'APHONE PREP PLACEHOLDER RAMDISK\n' > sample-ramdisk.bin

python3 mkbootimg.py \
  --kernel sample-kernel.gz \
  --ramdisk sample-ramdisk.bin \
  --base 0x00000000 \
  --kernel_offset 0x00008000 \
  --ramdisk_offset 0x01000000 \
  --second_offset 0x00f00000 \
  --tags_offset 0x00000100 \
  --pagesize 4096 \
  --header_version 1 \
  --cmdline "aphone-prep placeholder (structure sample only, not flashable)" \
  --output sample-boot.img

echo "--- unpack/validate ---"
python3 unpack_bootimg.py --boot_img sample-boot.img

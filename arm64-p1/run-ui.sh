#!/bin/sh
# Build the UI preview image and drive it in QEMU (screendumps + tap/ESC
# loop via QMP). PNG evidence lands in ../results/, serial in ../logs/.
set -e
cd "$(dirname "$0")"
BUILD_UI=1 ./build.sh
python3 ui-drive.py

/* tiles_blob.S - embed the packed OSM tile blob (tiles.bin,
   produced by tools/pack-tiles.py from the tiles-cache) into
   the UI image. UI builds only; build.sh adds tiles_blob.o
   when BUILD_UI=1. The blob is read-only data: per-tile
   RGB565 palettes + PackBits index streams (tiles_index.h
   carries the sorted index). */
    .section .rodata.tiles, "a"
    .balign 8
    .globl tiles_blob_start
    .globl tiles_blob_end
tiles_blob_start:
    .incbin "tiles.bin"
tiles_blob_end:

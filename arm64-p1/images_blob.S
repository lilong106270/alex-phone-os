/* images_blob.S - embed the packed launcher pictures
   (images.bin, produced by tools/pack-images.py: wallpaper,
   photo-card image and the gallery set) into the UI image.
   UI builds only; build.sh adds images_blob.o when
   BUILD_UI=1. Same record format as the map tiles: per-image
   RGB565 palette + PackBits index stream (images_index.h
   carries the index). */
    .section .rodata.images, "a"
    .balign 8
    .globl images_blob_start
    .globl images_blob_end
images_blob_start:
    .incbin "images.bin"
images_blob_end:

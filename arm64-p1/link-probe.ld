/* Minimal linker script for the pure-assembly probe images
   (probe0 / probe0b / probe1a / probe1b): same load address and
   Image-header contract as link-gauguin.ld, but no C runtime, no
   BSS, no stack - the probe bodies use registers and physical
   constants only. __image_end feeds the header's image_size. */
ENTRY(_start)
SECTIONS
{
  . = 0x80080000;
  .text.boot : { *(.text.boot) *(.text) *(.rodata*) }
  . = ALIGN(16);
  __image_end = .;
  /DISCARD/ : { *(.note*) *(.comment) *(.eh_frame*) }
}

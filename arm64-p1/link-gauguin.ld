/* gauguin (SM7225): RAM base 0x80000000, Image text_offset 0x80000
   (ARM64 boot protocol; ABL loads at 2M-aligned base + text_offset,
   the same shape LineageOS kernels for this device ship with). */
ENTRY(_start)
SECTIONS
{
  . = 0x80080000;
  .text.boot : { *(.text.boot) }
  .text      : { *(.text) *(.text.*) }
  .rodata    : { *(.rodata) *(.rodata.*) }
  .data      : { *(.data) *(.data.*) }
  .bss (NOLOAD) :
  {
    __bss_start = .;
    *(.bss) *(.bss.*) *(COMMON)
    __bss_end = .;
  }
  . = ALIGN(16);
  . += 0x10000;              /* 64K boot stack */
  __stack_top = .;
  __image_end = .;
  /DISCARD/ : { *(.note*) *(.comment) *(.eh_frame*) }
}

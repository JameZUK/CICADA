ENTRY(blob_entry)
MEMORY {
  FLASH (rx)  : ORIGIN = 0x0807ED18, LENGTH = 4840    /* max free bank0 tail (stock ends ~0x0807ED18) */
  RAM   (xrw) : ORIGIN = 0x2000F000, LENGTH = 4K
}
_estack = ORIGIN(RAM) + LENGTH(RAM);
SECTIONS {
  .entry : { . = ALIGN(4); KEEP(*(.entry)) } > FLASH
  .text  : { . = ALIGN(4); *(.text*) *(.rodata*) . = ALIGN(4); _etext = .; } > FLASH
  _sidata = LOADADDR(.data);
  .data  : { . = ALIGN(4); _sdata = .; *(.data*) . = ALIGN(4); _edata = .; } > RAM AT > FLASH
  .bss   : { . = ALIGN(4); _sbss = .; *(.bss*) *(COMMON) . = ALIGN(4); _ebss = .; } > RAM
  . = ALIGN(8); _end = .;
}

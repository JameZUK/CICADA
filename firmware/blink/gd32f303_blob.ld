ENTRY(blob_entry)
MEMORY {
  FLASH (rx)  : ORIGIN = 0x08080000, LENGTH = 400K
  RAM   (xrw) : ORIGIN = 0x2000F000, LENGTH = 4K    /* above the stock's stack/globals -> no corruption */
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

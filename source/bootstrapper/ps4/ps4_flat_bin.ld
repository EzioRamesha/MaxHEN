OUTPUT_FORMAT("elf64-x86-64")
OUTPUT_ARCH(i386:x86-64)
ENTRY(_start)

PHDRS
{
  ph_all PT_LOAD FLAGS(7);
}

SECTIONS
{
  . = 0x0;

  .text : {
    KEEP(*(.text._start))
    *(.text .text.*)
  } :ph_all

  .rodata : {
    *(.rodata .rodata.*)
  } :ph_all

  .data : {
    *(.data .data.*)
  } :ph_all

  .bss : {
    *(.bss .bss.*)
    *(COMMON)
  } :ph_all

  /DISCARD/ : {
    *(.comment)
    *(.note*)
    *(.eh_frame*)
    *(.interp)
    *(.dynamic)
    *(.dynsym)
    *(.dynstr)
    *(.hash)
    *(.gnu.hash)
    *(.rela*)
    *(.got*)
    *(.plt*)
  }
}

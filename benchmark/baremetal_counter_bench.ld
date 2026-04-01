ENTRY(_start)

SECTIONS
{
  . = 0x80080000;

  .text : ALIGN(8) {
    *(.text.boot)
    *(.text*)
  }

  .rodata : ALIGN(8) {
    *(.rodata*)
  }

  .data : ALIGN(8) {
    *(.data*)
  }

  .bss (NOLOAD) : ALIGN(8) {
    *(.bss*)
    *(COMMON)
  }

  . = ALIGN(16);
  counter = .;      . += 8;
  checksum = .;     . += 8;
  scratch = .;      . += 4096;

  . = ALIGN(16);
  __stack_top = . + 0x4000;
}

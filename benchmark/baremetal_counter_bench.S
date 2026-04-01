    .section .text.boot, "ax"
    .global _start
_start:
    ldr x0, =__stack_top
    mov sp, x0

    ldr x20, =counter
    ldr x21, =checksum
    ldr x22, =scratch

    mov x0, #0
    mov x1, #1
    mov x2, #0x1234
    mov x3, #0x55aa

1:
    add x0, x0, x1
    eor x2, x2, x0
    add x3, x3, x2

    str x0, [x20]
    str x3, [x21]

    // touch a small working set in memory so mem.log hash changes over time
    and x4, x0, #0x3f
    add x5, x22, x4, lsl #3
    str x2, [x5]
    ldr x6, [x5]
    add x3, x3, x6

    b 1b

.section .text.boot
.global _start
_start:
    ldr x0, =stack_top
    mov sp, x0
    bl main
    mov x2, x0
    adrp x1, exit_block
    add x1, x1, :lo12:exit_block
    movz x3, #0x0026
    movk x3, #0x0002, lsl #16
    str x3, [x1]
    str x2, [x1, #8]
    movz x0, #0x20
    hlt #0xf000
1:  wfe
    b 1b
.section .data
.align 3
exit_block:
    .quad 0, 0
.section .bss
.align 12
stack:
    /* The API harness keeps a 1 MiB fake physical-memory buffer on stack. */
    .space 0x200000
stack_top:

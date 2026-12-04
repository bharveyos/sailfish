[BITS 64]

extern kernel_main
global kernel_entry

section .text

kernel_entry:
    cli
    cld
    mov rsp, rsi
    and rsp, -16
    call kernel_main
.halt:
    hlt
    jmp .halt
.text
.global _start
_start:
    mov x8, #214
    mov x0, #0
    mov x9, #0x234
    svc #0
    mov x19, x0
    add x0, x0, #4096
    svc #0
    add x19, x19, #4096
    cmp x0, x19
    b.ne fail
    cmp x8, #214
    b.ne fail
    cmp x9, #0x234
    b.ne fail

    mov x0, #0
    mov x1, #4096
    mov x2, #3
    mov x3, #0x22
    mov x4, #-1
    mov x5, #0
    mov x8, #222
    svc #0
    tbnz x0, #63, fail
    cmp x8, #222
    b.ne fail
    cmp x9, #0x234
    b.ne fail
    mov x0, #0
    b exit
fail:
    mov x0, #1
exit:
    mov x8, #93
    svc #0

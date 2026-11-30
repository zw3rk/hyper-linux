.text
.global _start
_start:
#ifdef WARM_POOL
    adr x0, delay
    mov x1, #0
    mov x8, #101
    svc #0
#endif
    adr x19, value
#ifdef PRIVATE_VFORK
    mov x0, #0x4011
#else
    mov x0, #0x4111
#endif
    mov x1, #0
    mov x2, #0
    mov x3, #0
    mov x4, #0
    mov x8, #220
    svc #0
    cbnz x0, parent
    mov w0, #123
    str w0, [x19]
    mov x0, #37
    mov x8, #94
    svc #0
parent:
    tbnz x0, #63, fail
    mov x20, x0
    ldr w1, [x19]
#ifdef PRIVATE_VFORK
    cmp w1, #0
#else
    cmp w1, #123
#endif
    b.ne fail
    adr x1, status
    mov x2, #0
    mov x3, #0
    mov x8, #260
    svc #0
    cmp x0, x20
    b.ne fail
    adr x1, status
    ldr w1, [x1]
    mov w2, #0x2500
    cmp w1, w2
    b.ne fail
    mov x0, #0
    b exit
fail:
    mov x0, #1
exit:
    mov x8, #93
    svc #0
.align 3
value: .word 0
status: .word 0
#ifdef WARM_POOL
.align 3
delay: .quad 1, 0
#endif

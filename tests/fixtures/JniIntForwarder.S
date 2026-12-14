// Synthetic metadata for offline JNI recognition tests; not an executable guest.
// Assemble with --no-relax to retain the ADRP+ADD literal loads.
.section .rodata
#ifdef HOST_PARENT
parent: .asciz "com/github/catvod/crawler/Spider"
#else
parent: .asciz "probe/Parent"
#endif
name:   .asciz "<init>"
sig:    .asciz "(I)V"
empty_sig: .asciz "()V"
.text
.p2align 2
resolver:
#ifdef PAIRED
    ldr x8, [x26]
    tst w25, #1
    mov w9, #264
    mov w10, #904
    ldr x1, [x24]
    mov x0, x26
    csel x9, x10, x9, ne
    mov x2, x21
    mov x3, x20
    ldr x8, [x8, x9]
#else
    tst w24, #1
    mov w8, #264
    mov w9, #904
    ldr x1, [x22]
    csel x8, x9, x8, ne
    ldr x9, [x23]
    mov x0, x23
    mov x2, x21
    mov x3, x20
    ldr x8, [x9, x8]
#endif
    blr x8
    str x0, [x19]
other:
    ret

#ifdef PAIRED
// Both overloads use the same parent and resolver, but different registers
// and different argument stores. The caller must not share their verdicts.
.macro forward symbol, signature, with_int
    .globl \symbol
    .type \symbol,%function
\symbol:
    sub sp, sp, #80
    stp x29, x30, [sp, #32]
.if \with_int
    stp x22, x21, [sp, #48]
.else
    str x21, [sp, #48]
.endif
    stp x20, x19, [sp, #64]
    add x29, sp, #32
.if \with_int
    mrs x22, TPIDR_EL0
    mov w20, w2
    mov x19, x0
    ldr x8, [x22, #40]
.else
    mrs x21, TPIDR_EL0
    mov x19, x0
    ldr x8, [x21, #40]
.endif
    stur x8, [x29, #-8]
    ldr x8, [x0]
    stp xzr, xzr, [sp]
    ldr x8, [x8, #200]
    blr x8
    cbz x0, 2f
.if \with_int
    mov x21, x0
.else
    mov x20, x0
.endif
    adrp x4, parent
    add x4, x4, :lo12:parent
    adrp x5, name
    add x5, x5, :lo12:name
    adrp x6, \signature
    add x6, x6, :lo12:\signature
    add x1, sp, #8
    mov x2, sp
    mov x0, x19
    mov w3, wzr
    bl resolver
    tbnz w0, #0, 1f
    ldr x8, [x19]
    ldr x2, [sp]
    add x3, sp, #16
    mov x0, x19
.if \with_int
    mov x1, x21
    str w20, [sp, #16]
.else
    mov x1, x20
.endif
    ldr x8, [x8, #504]
    blr x8
    ldr x8, [x19]
    mov x0, x19
    ldr x8, [x8, #1824]
    blr x8
1:
.if \with_int
    ldr x8, [x22, #40]
.else
    ldr x8, [x21, #40]
.endif
    ldur x9, [x29, #-8]
    cmp x8, x9
    b.ne 3f
    ldp x20, x19, [sp, #64]
.if \with_int
    ldp x22, x21, [sp, #48]
.else
    ldr x21, [sp, #48]
.endif
    ldp x29, x30, [sp, #32]
    add sp, sp, #80
    ret
2:
    .rept 14
    nop
    .endr
3:
    bl other
    .size \symbol, .-\symbol
.endm
forward Java_probe_Child_1Name_00024Inner__0003cinit_0003e__I, sig, 1
forward Java_probe_Child_1Name_00024Inner__0003cinit_0003e__, empty_sig, 0
#else
.globl Java_probe_Child_1Name_00024Inner__0003cinit_0003e__I
.type Java_probe_Child_1Name_00024Inner__0003cinit_0003e__I,%function
Java_probe_Child_1Name_00024Inner__0003cinit_0003e__I:
    sub sp, sp, #80
    stp x29, x30, [sp, #32]
    add x29, sp, #32
    stp x22, x21, [sp, #48]
    stp x20, x19, [sp, #64]
    mrs x22, TPIDR_EL0
    mov w20, w2
    ldr x8, [x22, #40]
    mov x19, x0
    stur x8, [x29, #-8]
    ldr x8, [x0]
    stp xzr, xzr, [sp]
    ldr x8, [x8, #200]
    blr x8
    cbz x0, null_receiver
    adrp x4, parent
    adrp x5, name
    adrp x6, sig
    mov x21, x0
    add x4, x4, :lo12:parent
    add x5, x5, :lo12:name
    add x6, x6, :lo12:sig
    add x1, sp, #8
    mov x2, sp
    mov x0, x19
    mov w3, wzr
    bl resolver
    tbnz w0, #0, done
    ldr x8, [x19]
    add x3, sp, #16
    ldr x2, [sp]
    mov x0, x19
    mov x1, x21
    str w20, [sp, #16]
    ldr x8, [x8, #504]
    blr x8
    ldr x8, [x19]
    mov x0, x19
    ldr x8, [x8, #1824]
    blr x8
    b done
null_receiver:
    .rept 6
    nop
    .endr
done:
    ldr x8, [x22, #40]
    ldur x9, [x29, #-8]
    cmp x8, x9
    b.ne failed
    ldp x20, x19, [sp, #64]
    ldp x22, x21, [sp, #48]
    ldp x29, x30, [sp, #32]
    add sp, sp, #80
    ret
failed:
    bl other
.size Java_probe_Child_1Name_00024Inner__0003cinit_0003e__I, .-Java_probe_Child_1Name_00024Inner__0003cinit_0003e__I
#endif

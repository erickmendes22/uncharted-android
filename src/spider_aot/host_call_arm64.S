// void bbcpu_host_call(void *fn, const HostArgs *args, HostResult *result)
// HostArgs: x[8] at 0, stack_count at 64, stack at 72, v[8] at 80. HostResult: x[2] at 0, v[2] at 16.
// x8 also gets args->x[0]: a SysV callee returning a large structure takes its address in rdi.
    .text
    .globl bbcpu_host_call
    .type bbcpu_host_call, %function
    .p2align 4
bbcpu_host_call:
    stp x29, x30, [sp, #-32]!
    mov x29, sp
    str x19, [sp, #16]
    mov x19, x2
    mov x16, x0
    mov x17, x1
    ldr x9, [x17, #64]
    ldr x10, [x17, #72]
    add x11, x9, #1
    and x11, x11, #~1
    sub sp, sp, x11, lsl #3
    mov x12, #0
1:  cmp x12, x9
    b.hs 2f
    ldr x13, [x10, x12, lsl #3]
    str x13, [sp, x12, lsl #3]
    add x12, x12, #1
    b 1b
2:  ldp q0, q1, [x17, #80]
    ldp q2, q3, [x17, #112]
    ldp q4, q5, [x17, #144]
    ldp q6, q7, [x17, #176]
    ldp x0, x1, [x17, #0]
    ldp x2, x3, [x17, #16]
    ldp x4, x5, [x17, #32]
    ldp x6, x7, [x17, #48]
    mov x8, x0
    blr x16
    stp x0, x1, [x19]
    stp q0, q1, [x19, #16]
    mov sp, x29
    ldr x19, [sp, #16]
    ldp x29, x30, [sp], #32
    ret
    .size bbcpu_host_call, .-bbcpu_host_call

// Internal AOT entry (fn, GuestState*, const bool* replaced). Pass the same ten
// guest stack slots as the generic bridge. Write directly to guest result registers
// once the call returns, unless the import replaced the guest context.
    .globl bbcpu_host_call_state
    .hidden bbcpu_host_call_state
    .type bbcpu_host_call_state, %function
    .p2align 4
bbcpu_host_call_state:
    .cfi_startproc
    stp x29, x30, [sp, #-32]!
    .cfi_def_cfa_offset 32
    .cfi_offset x29, -32
    .cfi_offset x30, -24
    mov x29, sp
    .cfi_def_cfa_register x29
    stp x19, x20, [sp, #16]
    .cfi_offset x19, -16
    .cfi_offset x20, -8
    mov x19, x1
    mov x20, x2
    mov x16, x0
    mov x17, x1
    ldr x9, [x17, #64]
    sub sp, sp, #64
    ldp x6, x7, [x9, #8]
    ldp x10, x11, [x9, #24]
    stp x10, x11, [sp]
    ldp x10, x11, [x9, #40]
    stp x10, x11, [sp, #16]
    ldp x10, x11, [x9, #56]
    stp x10, x11, [sp, #32]
    ldp x10, x11, [x9, #72]
    stp x10, x11, [sp, #48]
    ldp q0, q1, [x17, #448]
    ldp q2, q3, [x17, #480]
    ldp q4, q5, [x17, #512]
    ldp q6, q7, [x17, #544]
    ldp x1, x0, [x17, #80]
    ldp x3, x2, [x17, #40]
    ldp x4, x5, [x17, #96]
    mov x8, x0
    blr x16
    ldrb w9, [x20]
    cbnz w9, 1f
    str x0, [x19, #32]
    str x1, [x19, #48]
    stp q0, q1, [x19, #448]
1:
    mov sp, x29
    ldp x19, x20, [sp, #16]
    .cfi_restore x19
    .cfi_restore x20
    ldp x29, x30, [sp], #32
    .cfi_def_cfa sp, 0
    .cfi_restore x29
    .cfi_restore x30
    ret
    .cfi_endproc
    .size bbcpu_host_call_state, .-bbcpu_host_call_state
    .section .note.GNU-stack,"",%progbits

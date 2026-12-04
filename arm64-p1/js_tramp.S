/* js_tramp.S — JS-S1: run a C function on the dedicated
 * 1 MiB JS stack. The UI normally runs on link.ld's 64 KiB
 * boot stack, which the QuickJS interpreter's C recursion
 * would blow through (the desktop line's o151 lesson, and
 * the JS-S0 harness finding). js_invoke(fn, arg, stack_top)
 * switches SP to stack_top, calls fn(arg), restores the
 * caller's SP and returns normally. Note the argument
 * shuffle: fn arrives in x0 and arg in x1, but the callee
 * expects arg in x0 — the first version missed the move
 * and the callee read its own prologue as the argument
 * struct (a data abort whose FAR was instruction bytes).
 * Callee-saved registers are untouched by the switch
 * itself; fn follows AAPCS as usual. FP/SIMD state is
 * safe: the UI-side callers are built -mgeneral-regs-only
 * and hold no live FP values, and QuickJS preserves the
 * callee-saved FP registers per AAPCS. */
    .text
    .globl js_invoke
    .type js_invoke, %function
js_invoke:
    mov x9, sp
    mov x10, x0
    mov sp, x2
    stp x9, x30, [sp, #-16]!
    mov x0, x1
    blr x10
    ldp x9, x30, [sp], #16
    mov sp, x9
    ret

    .syntax unified
    .arm
    .text
    .align 2

    .global nds_coro_swap
    .type nds_coro_swap, %function
/* void nds_coro_swap(void **old_sp, void *new_sp); */
nds_coro_swap:
    stmdb   sp!, {r4-r11, lr}
    str     sp, [r0]
    mov     sp, r1
    ldmia   sp!, {r4-r11, lr}
    bx      lr

    .global nds_coro_trampoline
    .type nds_coro_trampoline, %function
    .extern nds_coro_run
/* Entered from nds_coro_swap on a new coroutine's first activation.
 * r4 holds PcCoro *c; sp is already 8-byte aligned. */
nds_coro_trampoline:
    mov     r0, r4
    bl      nds_coro_run
1:
    b       1b

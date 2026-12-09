# D0 (2026-11-28): count every call of the GX2 functions in d0_gx2_list.h. The linker sends our
# calls to __wrap_X (-Wl,--wrap=X); the trampoline bumps a counter with r11/r12 (volatile, never
# arguments) and tail-calls __real_X, so it works for any signature.
# pa9 (2026-12-04): with d0_gx2_timing set (d0=1), D0X wrappers also time the call (mftb around a
# real call; a 16-byte frame holds LR and the start time; r0/r11/r12 are the only registers used,
# so register arguments and results pass through). D0C wrappers (functions with stack arguments)
# only count.
    .section .bss
    .align 2
    .globl d0_gx2_counts
d0_gx2_counts:
    .space 4 * 64
    .globl d0_gx2_ticks
d0_gx2_ticks:
    .space 4 * 64
    .globl d0_gx2_timing
d0_gx2_timing:
    .space 4
    .text
    .macro D0C_ name, index
    .globl __wrap_\name
    .type __wrap_\name, @function
__wrap_\name:
    lis 11, (d0_gx2_counts + 4 * \index)@ha
    lwz 12, (d0_gx2_counts + 4 * \index)@l(11)
    addi 12, 12, 1
    stw 12, (d0_gx2_counts + 4 * \index)@l(11)
    b __real_\name
    .endm
    .macro D0X_ name, index
    .globl __wrap_\name
    .type __wrap_\name, @function
__wrap_\name:
    lis 11, (d0_gx2_counts + 4 * \index)@ha
    lwz 12, (d0_gx2_counts + 4 * \index)@l(11)
    addi 12, 12, 1
    stw 12, (d0_gx2_counts + 4 * \index)@l(11)
    lis 11, d0_gx2_timing@ha
    lwz 12, d0_gx2_timing@l(11)
    cmpwi 12, 0
    bne 1f
    b __real_\name
1:
    stwu 1, -16(1)
    mflr 0
    stw 0, 20(1)
    mftb 12
    stw 12, 8(1)
    bl __real_\name
    mftb 11
    lwz 12, 8(1)
    subf 11, 12, 11
    lis 12, (d0_gx2_ticks + 4 * \index)@ha
    lwz 0, (d0_gx2_ticks + 4 * \index)@l(12)
    add 0, 0, 11
    stw 0, (d0_gx2_ticks + 4 * \index)@l(12)
    lwz 0, 20(1)
    mtlr 0
    addi 1, 1, 16
    blr
    .endm
#define D0X(name) D0X_ name, __COUNTER__ ;
#define D0C(name) D0C_ name, __COUNTER__ ;
#include "d0_gx2_list.h"

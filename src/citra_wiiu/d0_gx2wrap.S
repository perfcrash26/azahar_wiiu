# D0 (2026-11-28): count every call of the GX2 functions in d0_gx2_list.h. The linker sends our
# calls to __wrap_X (-Wl,--wrap=X); the trampoline bumps a counter with r11/r12 (volatile, never
# arguments) and tail-calls __real_X, so it works for any signature.
    .section .bss
    .align 2
    .globl d0_gx2_counts
d0_gx2_counts:
    .space 4 * 64
    .text
    .macro D0X_ name, index
    .globl __wrap_\name
    .type __wrap_\name, @function
__wrap_\name:
    lis 11, (d0_gx2_counts + 4 * \index)@ha
    lwz 12, (d0_gx2_counts + 4 * \index)@l(11)
    addi 12, 12, 1
    stw 12, (d0_gx2_counts + 4 * \index)@l(11)
    b __real_\name
    .endm
#define D0X(name) D0X_ name, __COUNTER__ ;
#include "d0_gx2_list.h"

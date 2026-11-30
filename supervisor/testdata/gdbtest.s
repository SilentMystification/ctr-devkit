@ ctr-devkit: the test program for the GDB stub's host test (devupdate/test_ctrdk_dbg.py).
@ Three ARM functions with exact call frames (CFI), linked at 0x00100000 like a 3DS app:
@ top -> middle -> leaf. gdbstub_host's mock target puts thread 0x21 at leaf_bp.
@ SPDX-License-Identifier: MIT
    .syntax unified
    .arm
    .cfi_sections .debug_frame
    .text
    .global _start, top, middle, leaf, leaf_bp, middle_ret, top_ret
_start:
top:
    .cfi_startproc
    push {r4, lr}
    .cfi_def_cfa_offset 8
    .cfi_offset 4, -8
    .cfi_offset 14, -4
    bl middle
top_ret:
    pop {r4, pc}
    .cfi_endproc
    .type top, %function
    .size top, . - top

middle:
    .cfi_startproc
    push {r4, lr}
    .cfi_def_cfa_offset 8
    .cfi_offset 4, -8
    .cfi_offset 14, -4
    bl leaf
middle_ret:
    pop {r4, pc}
    .cfi_endproc
    .type middle, %function
    .size middle, . - middle

leaf:
    .cfi_startproc
    mov r0, #1
leaf_bp:
    add r0, r0, #1
    add r0, r0, #2
    bx lr
    .cfi_endproc
    .type leaf, %function
    .size leaf, . - leaf

    .data
    .global counter
    .type counter, %object
counter:
    .word 0x12345678
    .size counter, 4

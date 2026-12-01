/* SPDX-License-Identifier: GPL-2.0-only */
.syntax unified
.cpu cortex-r4
.thumb
.section .text.beacon_patch,"ax",%progbits
.global beacon_patch
.type beacon_patch,%function
.thumb_func
beacon_patch:
    /* r0: cleared rate word; r4: beacon frame; r5: descriptor.
     * Preserve every live caller register and 8-byte stack alignment.
     */
    push {r1-r4, r12, lr}
    mov r1, r4
    bl beacon_rate
    pop {r1-r4, r12, lr}
    str r0, [r5, #0x28]
    /* Original antenna/power helper and store. */
    ldr r0, =0xb65b
    blx r0
    strb r0, [r5, #0x2b]
    /* Keep the original 2.4 GHz descriptor-format/preamble cleanup. */
    ldr r0, =0x9411
    bx r0
.size beacon_patch, .-beacon_patch
.section .note.GNU-stack,"",%progbits

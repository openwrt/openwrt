/* SPDX-License-Identifier: GPL-2.0-only
 * Fix the first VHT Operation element after firmware-controlled CSA.
 * 88W8864 7.2.9.27, SHA256 ce99d440...37dfc08 only.
 * Called in place of the BL at 0x9624, before CSA state is cleared and
 * before the first destination-channel beacon is rebuilt.
 */
typedef unsigned char u8;
typedef unsigned int u32;

__attribute__((section(".text.csa_patch")))
void csa_patch(u32 vif)
{
    volatile u8 *state = (volatile u8 *)0xc00acf64;
    volatile u8 *slot;
    volatile u8 *element;
    u32 length, offset, primary, index, width, center, vht_width;

    /* Preserve the original primary-channel/HT update. */
    ((void (*)(u32))0x955f)(vif);
    if (vif >= 16)
        return;
    primary = state[0x40];
    width = state[0x41];
    index = state[0x43];
    if (width == 5) { /* firmware CH_80_MHZ_WIDTH */
        if (primary < 36 || primary > 177 || index > 3)
            return;
        center = primary + 6 - 4 * index;
        vht_width = 1;
    } else if (width == 2 || width == 4) { /* 20/40 MHz uses HT Operation */
        center = 0;
        vht_width = 0;
    } else {
        return;
    }
    /* SET_IES handler: 0x15f-byte slots, VHT length at +1 and data at +0x97. */
    slot = (volatile u8 *)(0xc00b2cf7 + 0x15f * vif);
    length = slot[1];
    if (length > 24)
        return;
    element = slot + 0x97;
    for (offset = 0; offset + 2 <= length; offset += 2 + element[offset + 1]) {
        u32 size = element[offset + 1];

        if (offset + 2 + size > length)
            return;
        if (element[offset] != 192)
            continue;
        if (size != 5)
            return;
        element[offset + 2] = vht_width;
        element[offset + 3] = center;
        element[offset + 4] = 0;
        return;
    }
}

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

/* The beacon builder uses a 32-byte firmware header and 12 fixed beacon
 * bytes. Its leading length excludes that header. The per-BSS descriptor
 * owns 648 bytes; the frame starts at +48, leaving at most 600 bytes.
 * Return the original rate word on malformed/ambiguous data or any CCK
 * support. This preserves legacy behavior unless the BSS is OFDM-only.
 */
u32 beacon_rate(u32 word, volatile const u8 *frame)
{
    static const u8 ofdm[] = { 12, 18, 24, 36, 48, 72, 96, 108 };
    u32 length = frame[0] | ((u32)frame[1] << 8);
    u32 offset = 44, end, seen = 0, lowest = 255, index = 0;

    if (length < 12 || length > 568)
        return word;
    end = length + 32;
    while (offset < end) {
        u32 id, size, i;
        if (end - offset < 2)
            return word;
        id = frame[offset++];
        size = frame[offset++];
        if (size > end - offset)
            return word;
        if (id == 1 || id == 50) {
            u32 mask = id == 1 ? 1 : 2;
            /* This firmware emits an empty Extended Supported Rates IE
             * when all rates fit in Supported Rates. It adds no rates.
             */
            if ((seen & mask) || (id == 1 && (!size || size > 8)))
                return word;
            seen |= mask;
            for (i = 0; i < size; i++) {
                u32 rate = frame[offset + i], value = rate & 127, j;
                if (value == 2 || value == 4 || value == 11 || value == 22)
                    return word;
                /* HT/VHT/HE/EHT and SAE membership selectors are not rates. */
                if ((rate & 128) && value >= 121)
                    continue;
                for (j = 0; j < 8 && ofdm[j] != value; j++)
                    ;
                if (j == 8)
                    return word;
                if ((rate & 128) && value < lowest) {
                    lowest = value;
                    index = j + 5; /* firmware indices 0..4 precede OFDM */
                }
            }
        }
        offset += size;
    }
    if (!(seen & 1) || lowest == 255)
        return word;
    return (word & ~0x7f00U) | (index << 8);
}

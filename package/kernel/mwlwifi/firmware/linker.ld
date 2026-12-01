ENTRY(csa_patch)
SECTIONS {
    . = 0x2fc30;
    .text : { *(.text.csa_patch) *(.text*) *(.rodata*) }
    /DISCARD/ : { *(.ARM.exidx*) *(.ARM.extab*) *(.comment*) *(.note*) }
}

# Local 88W8864 firmware fixups

This opt-in experiment targets original Marvell 7.2.9.27 only, SHA-256
ce99d44001b25de01826fb25881e3ca768afcfae1ec947e8e7c874ab037dfc08.
It does not change the upstream driver source pin or other chip firmware.

Enable CONFIG_MWLWIFI_8864_CSA_FIX=y along with the 8864 firmware package.
The build cross-compiles a freestanding Cortex-R4/Thumb helper, verifies the
original record CRCs, applies a pinned hook, and regenerates all CRCs.
Python uses only its standard library. The source firmware remains unchanged;
installation uses the separately generated 88W8864-fixed.bin under the normal
runtime name. Unset the option to package the original binary.

The helper preserves the original HT update and fixes VHT Operation before
the first beacon on a new channel. It occupies memory immediately past BSS;
the allocator base moves to the aligned end of the helper. No radar classifier
or detection thresholds are patched. A package upgrade without these options
reinstalls stock firmware. A reboot is needed to load a different radio image;
this package does not hot-unload the driver or restart Wi-Fi.

The earlier equivalent CSA binary was validated on a WRT1200AC with on-air
captures. Generated artifacts still require checks on additional hardware.
These experimental fixups are for draft review, not approved for release.

Upstream review must address the firmware license: the bundled
Marvell_license.txt says redistribution is permitted "without modification".
No modified firmware binary is included in this source patch series. Do not
represent this local opt-in packaging as vendor-approved redistribution.

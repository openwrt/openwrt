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

## Conditional 2.4 GHz beacon rate

The two options are independent and both default to disabled. Enable just
BEACON_RATES to preserve the original CSA hook, or just CSA_FIX to preserve
the original beacon rate. Enabling both combines the helpers in one image.

CONFIG_MWLWIFI_8864_BEACON_RATES=y independently hooks the 2.4 GHz descriptor
path. It parses Supported Rates and Extended Supported Rates from that BSS's
already-built beacon, after validating lengths within its descriptor buffer:

- Any advertised 1/2/5.5/11 Mbit/s rate preserves stock 1 Mbit/s beacons.
- Otherwise use the lowest advertised OFDM basic rate (normally 6 Mbit/s;
  custom basic_rate/cell_density can select a higher OFDM rate).
- Missing/malformed/ambiguous rates preserve the original behavior.
- 5 GHz uses its original code path without changes.

This follows the actual rates emitted by hostapd: legacy_rates=0 removes
CCK by default, legacy_rates=1 preserves it, and explicit supported_rates
can override those defaults. No netifd or hostapd changes are needed. The
selection is per SSID and is reevaluated when firmware rebuilds its beacon;
there is no persistent debugfs toggle, separate UCI option, or radio-wide
state that could make mixed SSIDs disagree.

This is not arbitrary beacon_rate UCI control. It does not correct every
pre-existing rate inconsistency: fallback is stock behavior, and an operator
can still provide contradictory custom configuration. The firmware's empty
Extended Supported Rates IE is accepted as adding no rates; an empty Supported
Rates IE, duplicate rate elements and truncated elements retain stock behavior.

Hardware validation on one WRT1200AC (2026-12-01), with the CSA option disabled,
captured three 2.4 GHz BSSes through OFDM6 -> legacy1 -> OFDM6 -> OFDM12 ->
OFDM24 -> OFDM6 configuration changes. Each BSS transmitted at the expected
6/1/6/12/24/6 Mbit/s rate, with 135-137 captured beacons per BSS per phase.
A separate 5 GHz capture retained 6 Mbit/s and its correct VHT Operation.
Stock firmware reproduced 1 Mbit/s despite advertising only OFDM rates.
The initial candidate incorrectly rejected empty Extended Supported Rates;
that hardware finding was added to the emulator cases before this revision.

The hostapd supported/basic rate lists are radio-wide, so mixed rate policies
across simultaneous BSSes were not tested on air. Offline checks cover all
16 firmware BSS slots, both bands, all eight OFDM basic rates, malformed data,
register/descriptor preservation and real firmware startup/allocator movement.
The hardware used an existing development driver/mac80211/wpad stack, not a
pristine OpenWrt image. Further boards, long-term behavior and association
compatibility need validation. Firmware build/install recipe success is not
a full APK/image build or DFS certification.

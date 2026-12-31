# Netgear R7960P OpenWrt port — contributor handoff

**Status:** complete and hardware-verified on a real unit — boots, all three Wi-Fi
radios up, panel LEDs and front-panel buttons work, sysupgrade works. The branch
`r7960p-port` is the source material for an upstream OpenWrt contribution. This
README is the handoff: what exists, what is already known, and what is left before
it can be submitted upstream.

> **If you are an OpenWrt contributor picking this up:** the single most important
> thing to know is in the next section, and the single most important warning is
> "read this first" in *What is in the branch*. Some of this branch is **not yours
> to submit** — it belongs to an open pull request by someone else.

---

## The headline finding: the R7960P *is* the R8000P board

The router is sold as a **Netgear R7960P** (Nighthawk X6S AC3600), and OpenWrt has
no `netgear_r7960p`. But it is **hardware-identical to the R8000P** (Nighthawk
AC4000):

- Same PCB / board id: **U12H359T00(_NETGEAR)**
- Same stock boardparms table: **`g_r8000p`** (`bp_cpBoardId = "R8000P"`)
- Same SoC: **Broadcom BCM4906** (`bp_ulCompatChipId = 0x4906`), ARMv8 Cortex-A53
  dual-core 1.8 GHz
- The R7960P's *own* stock firmware reports "R8000P" in its CFE, boardparms and
  `image_version` (`5024HNDrc11R8000P2351033`)

The AC3600-vs-AC4000 difference is **per-band radio tuning carried in
firmware/NVRAM**, not a different board.

**Why that matters upstream:** OpenWrt already has a `netgear_r8000p` device
(24.10.4), but its wiki page lists **WiFi 2.4 GHz / 5 GHz under *Unsupported
Functions*** — upstream's R8000P support has non-working Wi-Fi. This port's PCIe +
NVRAM + brcmfmac work is exactly what brings those radios up. So the highest-value
contribution is **completing `netgear_r8000p` board support** (which makes the
R7960P work too — same board), and asking on the forum whether the R7960P should
also get its own device entry.

## Hardware specification (verified)

| Component | Value |
|---|---|
| SoC | Broadcom BCM4906, Cortex-A53 dual-core 1.8 GHz |
| RAM | 512 MiB DDR |
| Flash | 128 MiB NAND |
| Wi-Fi | 3× Broadcom BCM4366 (PCI `14e4:4365`), tri-band: 2.4 + 5 GHz-low + 5 GHz-high |
| Ethernet | 1× 1GbE WAN + 4× 1GbE LAN (BCM4906 built-in switch) |
| USB | 1× USB 3.0 + 1× USB 2.0 |
| Serial console | 115200 8N1 |

> TechInfoDepot and the OpenWrt wiki label the radios "BCM4365E" — that is a
> garbled label for **BCM4366** (PCI `14e4:4365`), confirmed by `lspci` on the unit.
> The wiki's "2 radios" count is also wrong; this board has **three** BCM4366
> radios (tri-band).

## MAC address layout (for the device commit message)

MACs come from the per-unit factory NVRAM (`.kernel_nvram.setting` on the JFFS2
"data" partition, mtd10, zlib-compressed per chunk). Per OpenWrt policy, document
the *source*, not unit-specific values — **no unit MAC appears anywhere in this
tree**:

```
use            source
LAN (br-lan)   NVRAM et0macaddr
eth1           NVRAM et1macaddr
2.4 GHz        NVRAM block "1:" macaddr   (PCI domain 0001 / pcie1)
5 GHz (low)    NVRAM block "2:" macaddr   (PCI domain 0000 / pcie0)
5 GHz (high)   NVRAM block "3:" macaddr   (PCI domain 0002 / pcie2)
```

**Critical detail — the block→domain mapping is NOT in order.** The stock NVRAM
blocks `1:`/`2:`/`3:` do not map to PCI domains in order. The corrected mapping
(derived from transmit-band measurement) is:

| NVRAM block | PCI domain | Band |
|---|---|---|
| `1:` | 0001 (pcie1) | 2.4 GHz |
| `2:` | 0000 (pcie0) | 5 GHz low |
| `3:` | 0002 (pcie2) | 5 GHz high |

`brcmfmac` looks up each radio by PCI domain (`pcie/<domain>/1/<key>`); the
`05_r8000p_factory` preinit hook repacks the stock blocks into that layout. Get
this wrong and the radios transmit through the wrong band's filter.

## What is in the branch (17 files, +1,296/−2 over the merge base)

### ⚠️ Read this first: part of this is not yours to submit

The branch mixes **device-specific work** with **platform patches that already
belong to someone else's open pull request.** Do not re-submit the platform parts.

**A. Platform / kernel — belongs to OPEN PR #24902 (coordinate, don't duplicate):**

| Patch | What it does |
|---|---|
| `720-…bcm4908-add-pcie-controllers` | BCM4908 PCIe controller nodes |
| `800-pci-brcmstb-enable-ubus-inbound-access` | brcmstb PCIe → userspace (ubus) |
| `801-pci-brcmstb-unmask-cpu-intr1` | brcmstb PCIe interrupts |
| `iwinfo/patches/110-add-bcm4366-device-id` | BCM4366 device id |

These are authored by **Anatoliy Shulika (GitHub: T01iK)** and are part of **open
PR #24902** ("bcm4908: complete TP-Link Archer C2300 v1 support") — its first six
commits cover "the iwinfo device ID, PCIe inbound access and interrupts, device
tree." The brcmstb fixes (800/801) are **also posted to linux-pci** by the same
author (for a newer kernel; they don't apply to 6.18 as-is).

**Coordinate with #24902 / T01iK rather than re-submitting** — or propose
extracting them into a standalone "bcm4908 PCIe platform" PR that both the C2300
and the R7960P reference. Context: #24902 has been open since 2026-08-25 (127+
days as of this writing); a carry attempt (#27525) was closed unmerged; a small
single-purpose fix (#27294) merged in 5 days — so a focused platform PR is the
fast route, a big series is the slow one.

**B. Device-specific (the actual R7960P / r8000p contribution):**

| File | What it does |
|---|---|
| `725-…r8000p-enable-pcie-and-map-stock-partitions` | Enable PCIe + map stock MTD partitions |
| `726-…r8000p-panel-leds-and-model-name` | bcm63138 panel-LED engine; model name |
| `727-…r8000p-enable-gpio1` | gpio1 for the WiFi/WPS buttons + triangle LED |
| `base-files/lib/preinit/05_r8000p_factory` | Factory-NVRAM clean path (block→domain repack) |
| `base-files/lib/preinit/81_r8000p_nvram` | Install the NVRAM for brcmfmac |
| `base-files/etc/board.d/03_wireless` | Per-board wireless setup |
| `base-files/usr/bin/r8000p-leds` + `etc/init.d/r8000p-leds` | Panel-LED state daemon + buttons + rear-panel LED on/off slider (gpio564) |
| `config-6.18`, `Makefile`, `image/Makefile` | Build config |

**C. Package / driver fixes:**

| File | What it does |
|---|---|
| `mac80211/patches/brcm/920-brcmfmac-treat-empty-firmware-as-not-found` | brcmfmac robustness fix |
| `mac80211/Makefile` | release bump |

## Upstream readiness — cleanup status

**Done in this branch** (no contributor action needed):

- **Author identity / DCO.** Every commit and every device patch (725, 726, 727,
  brcmfmac 920) is now authored and signed off as `Markvis <mf_github@mfavis.com>`;
  the previously authorless `920-brcmfmac` patch got a proper header. Anatoliy's
  platform patches (720/800/801, iwinfo) keep his sign-off — don't re-author those.
- **Internal references.** Milestone codes, the engine-sweep-video references, the
  decode date and the private-repo pointer are gone from the DTS patches (726/727),
  the LED init script and every commit message. *Caveat:* the DTS-comment edits kept
  line counts (hunks stay structurally valid) but no full rebuild has re-confirmed
  the patches apply — comment-only changes should produce identical binaries, yet
  verify on the first build.

**Still required — genuine upstream decisions (contributor / maintainer call):**

1. **model/compatible mismatch.** Patch 726 sets `model = "Netgear R7960P"` but
   keeps `compatible = "netgear,r8000p"`. Resolve it explicitly: if landing under
   r8000p, say *why* in the commit (the shared U12H359T00 board id); if adding an
   r7960p entry, give it `compatible = "netgear,r7960p"` and update every
   compatible-gated file. Ask on the forum which is preferred.

2. **iwinfo BCM4366 id.** This should go to the **iwinfo project's upstream
   `devices.txt`** (pulled via `PKG_SOURCE_VERSION`), not be carried as an OpenWrt
   local patch — per OpenWrt reviewer guidance. It is also cosmetic only (the LuCI
   display name; Wi-Fi works without it).

3. **Hardcoded `country="US"`** in `05_r8000p_factory`. The BCM4366 firmware only
   enables its 5 GHz channels for a country its CLM data covers; the unit's factory
   ccode (CA/Q2) is not accepted, so US is forced. But the NVRAM ccode **overrides**
   whatever country a user sets in LuCI — effectively locking regulatory to the US.
   Decide: make it configurable, or document the limitation loudly.

4. **LED daemon — discuss before submitting.** OpenWrt convention is DTS LED
   triggers + `diag.sh`, not a userspace polling daemon. There is a real
   justification here (the bcm63138 LED *engine* and the gpio1 buttons/triangle do
   not map cleanly onto standard `gpio-leds` triggers; this kernel has `CONFIG_INPUT`
   disabled so gpio-keys is impossible, and there are no phy/hostport LED triggers),
   **but** a maintainer may ask for it to be re-expressed. Post to the forum /
   mailing list first; be ready to refactor.

## How to build and test

```bash
# From an OpenWrt tree with this branch applied
make menuconfig   # Target Images → BCM4908 → the Netgear device profile
make -j$(nproc)
```

Flash via CFE TFTP or sysupgrade. **Verified on hardware:** boots; all three
BCM4366 radios up (2.4 + 5G-low + 5G-high, VHT80); panel LEDs correct; WiFi/WPS
buttons + triangle work; the rear-panel LED on/off slider blanks and restores
the whole panel; sysupgrade works.

## Recommended PR strategy

Submit small, single-purpose pull requests (reviewers reject "patch bombs"):

1. Coordinate / extract the platform PCIe fixes (group A) — via #24902 or a
   standalone platform PR.
2. brcmfmac empty-firmware fix (group C) — to the mac80211 home; check whether it
   belongs in mainline Linux first.
3. iwinfo device id — to iwinfo upstream.
4. **Complete `netgear_r8000p` support** (group B DTS + hooks + config) — the core
   contribution; fixes the documented broken-WiFi gap. Include Specifications /
   Flashing instructions / MAC table in the commit message.
5. Panel-LED + button daemon — after forum discussion.

## Open questions for the forum

- Should the R7960P get its own `netgear_r7960p` device entry, or is completing
  `netgear_r8000p` (+ documenting the R7960P as the same board) sufficient?
- Is the LED-daemon approach acceptable, or should it be re-expressed as DTS
  triggers?

---

*Prepared 2026-12-31. Facts verified against the unit's stock firmware
(`R7960P-V1.4.4.94`), the recovered factory NVRAM, the stock `boardparms`,
TechInfoDepot, the Netgear R7960P datasheet, and the OpenWrt wiki. Unit-specific
calibration data and MAC addresses are deliberately not included.*
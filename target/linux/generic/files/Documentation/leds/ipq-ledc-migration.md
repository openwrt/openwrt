<!-- SPDX-License-Identifier: GPL-2.0-only -->
# Migrating 74x164 serial LEDs and direct GPIO LEDs to the Qualcomm IPQ LED controller

On OpenWrt `ipq40xx` and `qualcommax/ipq807x` boards, each Qualcomm IPQ LED
controller (LEDC) drives either a serial shift-register chain or individual
LEDs on parallel outputs.

<a name="match-the-wired-pads-to-ledc-pins"></a>

## Shared pinmux requirements

Trace a serial chain's data, shift clock and optional strobe to their TLMM
pads. For a directly wired lamp, trace its GPIO. Record each pad's GPIO
number and `ledN` pinctrl function. For example, IPQ4019 GPIO40 supports
`led4`. Two pads muxed to the same `ledN` carry the same signal, so use a
distinct index for each independent signal. Check the board DTS for other
devices or pinctrl groups claiming each pad.

| Target | LEDC pin functions and possible TLMM GPIOs |
| --- | --- |
| `ipq40xx` | `led0` → 16, 36, 60. `led1` → 17, 37, 61. `led2` → 36, 38, 58. `led3` → 39. `led4` → 40. `led5` through `led11` → 44 through 50 respectively. GPIO36 can serve one of its two functions at a time. |
| `qualcommax/ipq807x` | `led0` → 18, `led1` → 19, `led2` → 20. These are the three LED functions exported by the IPQ8074 pinctrl driver. |

On IPQ4019, a chain wired to GPIO4 and GPIO5 needs rewiring to use LEDC. [IPQ4019 pinmux](https://github.com/torvalds/linux/blob/v6.18/drivers/pinctrl/qcom/pinctrl-ipq4019.c) · [IPQ8074 pinmux](https://github.com/torvalds/linux/blob/v6.18/drivers/pinctrl/qcom/pinctrl-ipq8074.c)

### Controller resources

| OpenWrt target | Compatible | CG0 address / size | Reference clock |
| --- | --- | --- | --- |
| `ipq40xx` | `qcom,ipq4019-ledc` | `0x01957040` / `0x30` | `<&gcc GCC_TCSR_AHB_CLK>` |
| `qualcommax/ipq807x` | `qcom,ipq8074-ledc` | `0x0193e040` / `0x30` | `<&gcc GCC_TCSR_AHB_CLK>` |

OpenWrt builds the driver into the kernel (`CONFIG_LEDS_IPQ=y`) on both
`ipq40xx` and `qualcommax/ipq807x`. Both SoC device trees supply the register
window and clock in a disabled `&ledc` node. Enable the node in the board DTS
and describe the board's LED wiring. The IPQ8074 GCC driver assumes the same
`pcnoc_clk_src` parent as IPQ4019. [QSDK reference configurations](#qsdk-reference-configurations)

Preserve LED names, boot aliases, default triggers and UCI entries when
moving LED nodes. With LEDC, `default-state = "on"` starts a lamp on and
`default-state = "keep"` starts it off.

On IPQ807x, migrated Ethernet LEDs use software `netdev` activity tracking.
The native Ethernet backend supports only IPQ4019 ESS. The `phy0radio` and
`phy1radio` triggers indicate radio on/off state. The `timer` trigger and
Wi-Fi throughput triggers such as `phy0tpt` can use LEDC for supported
blink timings. [Native activity backends](leds-ipq.rst#native-activity-backends) · [Blinking and Wi-Fi](leds-ipq.rst#blinking-and-wi-fi)

<a name="verify-a-converted-board"></a>

Follow the `gpios` phandle on each existing `gpio-leds` child to choose its
migration steps and checks.

| GPIO provider in the existing DTS | Migration steps | Board checks |
| --- | --- | --- |
| SPI `74x164` shift register | [74x164 serial LEDs](#migrate-74x164-serial-leds) | [Verify the serial chain](#verify-the-serial-chain) |
| SoC GPIO controller | [Direct GPIO LEDs](#migrate-direct-gpio-leds) | [Verify the direct outputs](#verify-the-direct-outputs) |

## Migrate 74x164 serial LEDs

### Check what the existing chain controls

Trace the chain's data, shift clock, latch, clear and enable wires. Record
`registers-number`, SPI bit order, LED GPIO offsets and polarities, and any
`lines-initial-states` or enable sequence. Check **every expander consumer**
and any peripheral sharing the SPI wires. LEDC owns the full chain and
exports LEDs. Keep the GPIO expander if resets, regulators, GPIO hogs or
other lines still need it.

### IPQ807x serial boards

These boards use GPIO18 (`led0`) for the shift clock and GPIO19 (`led1`)
for data. With GPIO SPI, `enable-gpios` holds GPIO20 HIGH.

OpenWrt sends eight bits per frame on the WAX218 and WAX620 and 16 bits
on the AW1000, matching each board's original SPI transfer length. All
three use the [AP-HK07 timing](#qualcommaxipq807x-example-using-ap-hk07-wiring)
with a 2 MHz clock, a 16 ms frame interval and a LOW pulse on GPIO20
(`led2`) in slot 0. Leave that slot unused and check the clear or latch
wiring before reusing the configuration on another board.

| Board | Original SPI width | LED wiring |
| --- | ---: | --- |
| Arcadyan AW1000 | 16 bits | LEDC slots 4, 6–7 and 9–15. Power, Wi-Fi, Internet and phone are active-high. The cellular 5G and signal RGB channels are active-low. [Original DTS](https://github.com/openwrt/openwrt/blob/709f56f4e5f9bddc1b76fd24268b792a99095190/target/linux/qualcommax/dts/ipq8072-aw1000.dts#L85-L156) |
| NETGEAR WAX218 | 8 bits | LEDC slots 3–6. Amber power, blue LAN and both blue WLAN LEDs are active-high. [Original DTS](https://github.com/openwrt/openwrt/blob/709f56f4e5f9bddc1b76fd24268b792a99095190/target/linux/qualcommax/dts/ipq8072-wax218.dts#L43-L85) |
| NETGEAR WAX620 | 8 bits | LEDC slots 2–7. The six LAN and WLAN channels are active-high. The system RGB LED stays on GPIO54–56. [Original DTS](https://github.com/openwrt/openwrt/blob/709f56f4e5f9bddc1b76fd24268b792a99095190/target/linux/qualcommax/dts/ipq8072-wax620.dts#L46-L111) |
| NETGEAR RAX120v2 | 16 bits | 9 active-low system, WLAN, USB, WAN and multigigabit port channels. WPS uses GPIO40. [Board DTS](https://github.com/openwrt/openwrt/blob/709f56f4e5f9bddc1b76fd24268b792a99095190/target/linux/qualcommax/dts/ipq8074-rax120v2.dts#L53-L125) |

The NETGEAR WAX630 also declares a shift register on these pads. All 13
LEDs are wired to TLMM GPIOs outside the LEDC pinmux. [WAX630 LED wiring](https://github.com/openwrt/openwrt/blob/709f56f4e5f9bddc1b76fd24268b792a99095190/target/linux/qualcommax/dts/ipq8074-wax630.dts#L45-L145)

### Convert GPIO offsets to serial slots

Use the number of clocks in the LEDC frame for `N`, including unused slots
(maximum 32). To keep the original SPI width, set `N = 8 × registers-number`.
LEDC sends slot 0 first. The SPI GPIO driver sends the farthest chip first
and normally sends each byte MSB first. With the same wiring and latch
timing, old GPIO offset `g` becomes **`reg = N − 1 − g`**. For example, the
WAX218 power LED at GPIO offset 1 maps to slot 6 in an eight-slot frame.

| Chain | Old GPIO offsets | LEDC slots in the same order |
| --- | --- | --- |
| Tested AP-DK04.1 implementation, 8 positions | WAN 0, LAN1 1, LAN2 2, WLAN2G 5, WLAN5G 6 | 7, 6, 5, 2, 1 |
| Two cascaded chips, 16 positions | 0, 7, 8, 15 | 15, 8, 7, 0 |

With `spi-lsb-first`, reverse only the order of the chips. Use
`reg = N − 8 × (1 + floor(g / 8)) + (g mod 8)`.
For one chip and an eight-slot frame, `reg = g`. [Linux 74x164 driver](https://github.com/torvalds/linux/blob/v6.18/drivers/gpio/gpio-74x164.c) · [Linux SPI bit order](https://docs.kernel.org/spi/spi-summary.html) · [Measured LEDC serial order](ipq-ledc-registers.md#clock-and-capacity)

### Replace the LED nodes

In the controller's `default` pinctrl state, mux data and shift clock to
separate `ledN` functions. Use their LEDC indices in `qcom,serial-data-pin`
and `qcom,serial-clock-pin`. The two signals can exchange roles on
eligible pads. Set `qcom,serial-shift-bits` to the frame length, including
unused slots, and `qcom,serial-clock-hz` to the shift-clock rate. For an
idle gap between frames, set `qcom,serial-frame-interval-us` long enough for
burst mode. [Serial mode selection](leds-ipq.rst#serial-mode-selection)

Move the expander's lamps from `gpio-leds` to `led@slot` children of the
LEDC. Replace each `gpios` entry with `reg = <slot>` using the mapped
serial slot. Carry `GPIO_ACTIVE_LOW` across as `active-low`. Active-high is
the default. [AP-DK04.1 two-wire example](#ipq40xx-example-using-ap-dk041-wiring) ·
[AP-HK07 three-wire example](#qualcommaxipq807x-example-using-ap-hk07-wiring)

Remove the expander and its dedicated SPI bus and pinctrl state once
their last consumer has moved. Keep separately wired GPIO LEDs under
`gpio-leds` while this controller drives the chain. Maintain any static
`enable-gpios` level the chip requires. A separate per-frame latch or
clear wire can use the LEDC strobe.

### Wire a separate strobe to a 74HC595

Connect LEDC **data → SER**, **clock → SRCLK** and **strobe → RCLK**. On
the SN74HC595, rising SRCLK shifts in one bit and rising RCLK copies the
shift register to the output latch. A former SPI chip-select wire used as
RCLK needs a third LEDC-capable pad. Keep `/SRCLR` HIGH and `/OE` LOW
during display, accounting for board-level inversion. A 74HC164 has no
output latch. On a 595 with RCLK tied to SRCLK the latch trails by one clock. [TI SN74HC595 datasheet, sections 6.6 and 8.4](https://www.ti.com/lit/ds/symlink/sn74hc595.pdf)

With a separate directly wired RCLK and the default rising leading
shift-clock edge, choose the **last slot** (`N−1`) and set
`qcom,serial-strobe-active-low`. RCLK rises half a clock after the last shift
with the driver's balanced clock. Normal strobe polarity would latch half
a clock before that shift. The pulse lasts one clock per frame in both
burst and continuous mode. Check the chip's setup and pulse widths at
the actual clock rate. [Measured strobe timing](ipq-ledc-registers.md)

This eight-slot example assumes GPIO20 is wired to RCLK. For 16 slots use slot 15.
Two-wire boards omit the strobe properties.

```dts
&ledc_pins {
	strobe-pins { pins = "gpio20"; function = "led2"; };
};

&ledc {
	qcom,serial-strobe-pin = <2>;
	qcom,serial-strobe-slot = <7>;
	qcom,serial-strobe-active-low;
};
```

### IPQ40xx example using AP-DK04.1 wiring

Enable `&ledc`. GPIO36 (`led0`) carries data and GPIO40 (`led4`) carries
clock. The adjacent TCSR resource at `0x01957000` has size `0x40`. [AP-DK04.1 pinmux and LEDC enable](https://github.com/SpaceExplorationTechnologies/starlink-wifi/blob/1d585ee8909bf7bab4391c0c52d8a9d44137b3bb/qca/src/linux-4.4/arch/arm/boot/dts/qcom-ipq4019-ap.dk04.1.dtsi)

```dts
#include <dt-bindings/leds/common.h>

&tlmm {
	ledc_pins: ledc-state {
		data-pins {
			pins = "gpio36";
			function = "led0";
			bias-pull-down;
		};

		clock-pins {
			pins = "gpio40";
			function = "led4";
			bias-pull-down;
		};
	};
};

&ledc {
	pinctrl-names = "default";
	pinctrl-0 = <&ledc_pins>;

	qcom,serial-clock-hz = <4000000>;
	qcom,serial-frame-interval-us = <16000>;
	qcom,serial-shift-bits = <8>;
	qcom,serial-data-pin = <0>;
	qcom,serial-clock-pin = <4>;

	status = "okay";

	led@1 {
		reg = <1>;
		color = <LED_COLOR_ID_BLUE>;
		function = LED_FUNCTION_WLAN_5GHZ;
		active-low;
		linux,default-trigger = "phy1tpt";
	};

	led@2 {
		reg = <2>;
		color = <LED_COLOR_ID_BLUE>;
		function = LED_FUNCTION_WLAN_2GHZ;
		active-low;
		linux,default-trigger = "phy0tpt";
	};

	led@5 {
		reg = <5>;
		color = <LED_COLOR_ID_BLUE>;
		function = LED_FUNCTION_LAN;
		function-enumerator = <2>;
		active-low;
		trigger-sources = <&swport3>;
	};

	led@6 {
		reg = <6>;
		color = <LED_COLOR_ID_BLUE>;
		function = LED_FUNCTION_LAN;
		function-enumerator = <1>;
		active-low;
		trigger-sources = <&swport4>;
	};

	led@7 {
		reg = <7>;
		color = <LED_COLOR_ID_BLUE>;
		function = LED_FUNCTION_WAN;
		active-low;
		trigger-sources = <&swport5>;
	};
};

&swport3 { #trigger-source-cells = <0>; };
&swport4 { #trigger-source-cells = <0>; };
&swport5 { #trigger-source-cells = <0>; };
```

The LED core builds the sysfs names below from `color` and `function`.
For example, `function-enumerator = <2>` adds `-2` to `blue:lan`.
If replacing `label` changes an LED name, update `board.d/01_leds` and
the corresponding `sysfs` option in `/etc/config/system`.

All five LEDs are active-low. Each Ethernet LED's `trigger-sources` selects
its fixed DSA port. UCI sets `netdev` to the matching interface and selects
the link and activity rules. The Wi-Fi throughput triggers request LEDC blink
timing. The source ID depends on the allocated channel or generator.

| LED | Serial slot | Trigger and device | LEDC source ID during offload | CG7 bit |
| --- | ---: | --- | --- | ---: |
| `blue:wlan-5ghz` | 1 | `phy1tpt` | 19–22 (allocated blink generator) | 1 |
| `blue:wlan-2ghz` | 2 | `phy0tpt` | 19–22 (allocated blink generator) | 1 |
| `blue:lan-2` | 5 | `netdev` on `lan2` | 10–12 (ESS port 3) | 0 |
| `blue:lan-1` | 6 | `netdev` on `lan1` | 13–15 (ESS port 4) | 0 |
| `blue:wan` | 7 | `netdev` on `wan` | 16–18 (ESS port 5) | 0 |

With a 100 MHz reference clock, each 4 MHz serial clock period takes
25 ticks. The driver sets `C = floor(P / 2) = 12`, so the clock stays
LOW for 120 ns and HIGH for 130 ns. The 16 ms frame interval spans
64,000 serial clock periods. Each interval count represents 16 periods,
so `R = 64000 / 16 = 4000`.

| Register | Value | Meaning |
| --- | --- | --- |
| `CG0` | `0x001800cb` | `P=25`, `C=12`, burst mode 1, serial clock enabled |
| `CG8` | `0x00fa0010` | `N=8`, `R=4000`, normal clock polarity |
| `CG11` | `0x03fffdfc` | Data on GPIO36, clock on GPIO40, strobe unrouted |
| `CG7` at initialization | `0x000000e6` | Invert slots 1, 2, 5, 6 and 7. Unused slot 0 has no LED child. |
| `CG7` with all three Ethernet LEDs on native sources | `0x00000006` | Only the two Wi-Fi bits need inversion. The ESS sources already assert LOW. |

Switching only `blue:lan-2` to manual brightness or timer sets CG7 bit 5
(`0x06` → `0x26`). Returning it to Ethernet offload clears that bit. [Driver routing and blink policy](leds-ipq.rst#output-routing)

An unlatched shift register displays intermediate bits during each transfer.
At 4 MHz, shifting eight bits takes 2 µs, leaving 15,998 µs idle between
transfers. A slower clock or a shorter frame interval can make inactive
LEDs glow. [Serial mode selection](leds-ipq.rst#serial-mode-selection)

### Qualcommax/IPQ807x example using AP-HK07 wiring

The WAX218 v2.1.1.3 FIT enables LEDC in `config@hk07`. Its `fdt@hk07` describes
these stock register settings. [v2.1.1.3 firmware](https://kb.netgear.com/000065000/)

| Stock register | AP-HK07 serial configuration in this FIT |
| --- | --- |
| `CG11 = 0x03ffffe1` | GPIO18 (`led0`) carries clock, GPIO19 (`led1`) carries data and GPIO20 (`led2`) carries strobe. The pinmux names GPIO20 `led_clr` and enables its pull-up. |
| `CG8 = 0x007d0820` | 16 clock slots, strobe at slot 0, inverted strobe polarity and a rising leading shift-clock edge. |

This example assumes **GPIO20 drives the 74HC164's active-low `/CLR`
(pin 9)**. The AP-HK01.2 guide calls the line `LED_CLR`. The AP-HK07
DTB confirms the SoC pinmux. The shift-register part and pin connection
on AP-HK07 remain unverified. [AP-HK01.2 hardware guide, p. 5](https://compex.com.sg/wp-content/uploads/2021/01/hk01.2-hwg-sl-003.pdf#page=5) · [TI SN74HC164 pin functions, p. 4](https://www.ti.com/lit/ds/symlink/sn74hc164.pdf#page=4)

Under that assumption the slot-0 LOW pulse clears the shift register
across the first rising shift-clock edge, using the timing measured on
IPQ4019. Shifting resumes after `/CLR` rises. Holding GPIO20 HIGH during
an SPI update keeps clear deasserted. [Measured strobe timing](ipq-ledc-registers.md#strobe-width-phase-and-repetition)

The stock 16-slot frame maps `pwr_led` to slot 14 (the second blink index).
The OpenWrt example below sends eight slots and puts the same LED in
slot 6. Both positions are the second bit from the end of the frame.
The shorter frame changes `CG8` to `0x007d0810` and keeps the strobe in
slot 0.

Qualcomm's IPQ8074 boot firmware sets PCNOC to 100 MHz. Using that clock
as the LEDC reference, the stock period count of 50 gives a 2 MHz serial
clock. The interval count of 2000 gives 32,000 serial clock periods, or
16 ms between frame starts. [IPQ8074 boot clock table](https://github.com/Smolder3955/ipq8074/blob/ed68915f52872d1682fd3b2dd2d15f30bb329ef1/BOOT.BF.3.3.1/boot_images/build/ms/bin/8074/flashless/SBL1_flashless.elf)

```dts
#include <dt-bindings/leds/common.h>

&tlmm {
	ledc_pins: ledc-state {
		clock-pins {
			pins = "gpio18";
			function = "led0";
			drive-strength = <8>;
			bias-pull-down;
		};

		data-pins {
			pins = "gpio19";
			function = "led1";
			drive-strength = <8>;
			bias-pull-down;
		};

		strobe-pins {
			pins = "gpio20";
			function = "led2";
			drive-strength = <8>;
			bias-pull-up;
		};
	};
};

&ledc {
	status = "okay";
	pinctrl-names = "default";
	pinctrl-0 = <&ledc_pins>;

	qcom,serial-clock-pin = <0>;
	qcom,serial-data-pin = <1>;
	qcom,serial-strobe-pin = <2>;
	qcom,serial-strobe-slot = <0>;
	qcom,serial-strobe-active-low;
	qcom,serial-shift-bits = <8>;
	qcom,serial-clock-hz = <2000000>;
	qcom,serial-frame-interval-us = <16000>;

	led_power_amber: led@6 {
		reg = <6>;
		function = LED_FUNCTION_POWER;
		color = <LED_COLOR_ID_AMBER>;
	};
};
```

### Verify the serial chain

1. Build the DTB and check the LED names, boot aliases, reference clock,
   serial pad assignments and frame length. After boot, select the `none`
   trigger and set each LED's `brightness` to zero, then to its
   `max_brightness` value. Confirm the physical label and polarity.
2. On a cascaded chain, toggle old GPIO offsets 7 and 8 individually to
   check the chip boundary. If an LED lights one slot early or late, count
   the shift edges and check the latch or clear edge. A separately wired
   74HC595 RCLK should rise after the last shift. The AP-HK07 clear pulse
   spans the first shift under the wiring assumption in its example.
3. Reapply the board's triggers and verify each Ethernet port and Wi-Fi
   indicator against its label.

## Migrate direct GPIO LEDs

1. Select the `gpio-leds` children whose pads have an eligible `ledN`
   function. Move only those children and release their pads from the old
   pinctrl groups. Keep any LED that needs the GPIO driver's automatic
   panic indication under `gpio-leds`. [Parallel-mode board candidates](#openwrt-parallel-mode-board-candidates)
2. Enable the LEDC node. Omit `qcom,serial-clock-pin` and all other serial
   settings, including `qcom,serial-frame-interval-us`, to select parallel mode.
3. Create a `led@N` child for each migrated lamp. Set `reg = <N>` to its
   `ledN` index and retain the `gpios` entry for its physical TLMM pad.
   In parallel mode on IPQ4019, the pad follows the source selected for
   output `N` regardless of its CG11 setting.
   Pair `GPIO_ACTIVE_LOW` with `active-low`, or use `GPIO_ACTIVE_HIGH`
   with the default active-high polarity.
4. Give each child two pinctrl states on that same pad, named `gpio` and
   `ledc` in that order. Set `pinctrl-0` to the GPIO state for manual
   brightness and software blinking. Set `pinctrl-1` to the `ledN` state
   with `output-enable` for hardware blinking or native activity. [Parallel output binding](leds-ipq.rst#parallel-output)
5. For IPQ4019 Ethernet offload, set each Ethernet LED's `trigger-sources`
   to its fixed DSA port and add `#trigger-source-cells = <0>` to that port.
   The LEDC finds the ESS through the port's parent switch. The `netdev`
   trigger offloads supported rules when its `device_name` matches the port. [Native activity backends](leds-ipq.rst#native-activity-backends)

### ASUS RT-AC42U direct-mode example with ESS offload

The Ethernet Switch Subsystem (ESS) asserts LOW for native Ethernet
indication. LAN1 and LAN4 are wired active-low, so their pads can use
this signal directly. Direct outputs bypass CG7. GPIO43 (LAN2) and
GPIO42 (LAN3) have no LEDC pin function. [ASUS LED wiring](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4019-rt-ac42u.dts#L107-L132) · [LEDC output routing](leds-ipq.rst#output-routing)

| LED class device | Original GPIO LED | TLMM pad → LEDC output | Fixed ESS port |
| --- | --- | --- | --- |
| `blue:lan-1` | `/leds/led-5` | GPIO45 → `led6` | `&swport1` (`lan1`) |
| `blue:lan-4` | `/leds/led-8` | GPIO49 → `led10` | `&swport4` (`lan4`) |

Append this fragment to `qcom-ipq4019-rt-ac42u.dts`. The original color,
function and enumerator give the migrated LEDs the names used by OpenWrt.
Shortening the TCSR window to `0x40` bytes covers its Wi-Fi setting at
offset `0x04` and frees the LEDC register window at `0x01957040`.

```dts
&{/leds} {
	/delete-node/ led-5;
	/delete-node/ led-8;
};

&{/soc/tcsr@1957000} {
	reg = <0x01957000 0x40>;
};

&tlmm {
	lan1_gpio: lan1-gpio-state {
		pins = "gpio45";
		function = "gpio";
	};

	lan1_ledc: lan1-ledc-state {
		pins = "gpio45";
		function = "led6";
		output-enable;
	};

	lan4_gpio: lan4-gpio-state {
		pins = "gpio49";
		function = "gpio";
	};

	lan4_ledc: lan4-ledc-state {
		pins = "gpio49";
		function = "led10";
		output-enable;
	};
};

&ledc {
	status = "okay";

	led@6 {
		reg = <6>;
		color = <LED_COLOR_ID_BLUE>;
		function = LED_FUNCTION_LAN;
		function-enumerator = <1>;
		active-low;
		gpios = <&tlmm 45 GPIO_ACTIVE_LOW>;
		pinctrl-names = "gpio", "ledc";
		pinctrl-0 = <&lan1_gpio>;
		pinctrl-1 = <&lan1_ledc>;
		trigger-sources = <&swport1>;
	};

	led@a {
		reg = <10>;
		color = <LED_COLOR_ID_BLUE>;
		function = LED_FUNCTION_LAN;
		function-enumerator = <4>;
		active-low;
		gpios = <&tlmm 49 GPIO_ACTIVE_LOW>;
		pinctrl-names = "gpio", "ledc";
		pinctrl-0 = <&lan4_gpio>;
		pinctrl-1 = <&lan4_ledc>;
		trigger-sources = <&swport4>;
	};
};

&swport1 { #trigger-source-cells = <0>; };
&swport4 { #trigger-source-cells = <0>; };
```

The ASUS board defaults already select `netdev` on `lan1` and `lan4` with
`link`, `tx` and `rx`. At the default 50 ms trigger interval, these rules
qualify for ESS offload. After OpenWrt applies the LED configuration, read
each LED's `device_name` and `offloaded`. The expected output is `lan1 1`
and `lan4 1`. [ASUS LED defaults](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/base-files/etc/board.d/01_leds#L15-L21)

```sh
for led in /sys/class/leds/blue:lan-1 /sys/class/leds/blue:lan-4; do
    printf '%s %s\n' "$(cat "$led/device_name")" "$(cat "$led/offloaded")"
done
```

### Verify the direct outputs

1. Build the DTB and check the LED names and boot aliases. For each LED,
   confirm that `gpios` and both pinctrl states use the TLMM pad corresponding
   to the `ledN` index in `reg`.
2. After boot, select `none` and write zero, then the `max_brightness`
   value, to `brightness`. Confirm the expected lamp turns off and on.
3. With a free blink generator, select `timer` and set `delay_on` and
   `delay_off` to 250 ms each. Check that the pad switches to `ledN` for
   hardware blinking and returns to GPIO with `none`. Reapply the board's
   triggers and check the Ethernet and Wi-Fi indicators.

### OpenWrt parallel-mode board candidates

These candidates have enabled `gpio-leds` children on eligible TLMM pads
without a competing active device. Counts include distinct revisions and
flash-size profiles. Hardware validation is pending. Native Ethernet also
needs a compatible provider and matching direct-output polarity. [Parallel output binding](leds-ipq.rst#parallel-output)

| OpenWrt image entries | Profiles examined | Profiles with eligible LEDs | Eligible LED channels |
| --- | ---: | ---: | ---: |
| IPQ40xx, enabled | 98 | 50 | 93 |
| IPQ807x, enabled | 42 | 3 | 8 |
| IPQ40xx, commented out | 10 | 4 | 8 |

#### IPQ40xx

The table groups profiles by eligible GPIO. Look up each GPIO's LEDC index
in the [pad mapping](#shared-pinmux-requirements).

| Eligible TLMM GPIOs | Enabled IPQ40xx image profiles |
| --- | --- |
| 45, 46, 47, 49, 61 | [Linksys EA8300](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4019-ea8300.dts#L53) |
| 37, 40, 46, 48 | [8devices Habanero DVK](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4019-habanero-dvk.dts#L71) |
| 39, 40, 46, 47 | [Aruba AP-303](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4029-ap-303.dts#L22) |
| 40, 44, 45, 46 | [Buffalo WTR-M2133HP](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4019-wtr-m2133hp.dts#L71) |
| 40, 45, 49, 61 | [ASUS RT-AC42U (RT-ACRH17, RT-AC2200)](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4019-rt-ac42u.dts#L74) |
| 46, 47, 49, 61 | [Linksys MR9000](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4019-mr9000.dts#L34) |
| 36, 39, 50 | [Wallystech DR40X9](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq40x9-dr40x9.dts#L77) |
| 45, 49, 50 | [AVM FRITZ!Repeater 1200](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4019-fritzrepeater-1200.dts#L65) |
| 46, 47, 48 | [Plasma Cloud PA2200](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4019-pa2200.dts#L65) |
| 46, 47, 49 | [Linksys MR6350](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4019-mr6350.dts#L25) |
| 46, 47, 61 | [Linksys MR8300](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4019-mr8300.dts#L39) |
| 36, 50 | [Qxwlan E2600AC c1](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4019-e2600ac.dtsi#L60), [Qxwlan E2600AC c2](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4019-e2600ac.dtsi#L60), [YYeTs LE1](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4019-le1.dts#L39) |
| 39, 45 | [AVM FRITZ!Box 7530 (also 7520)](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4019-fritzbox-7530.dts#L101) |
| 39, 50 | [P&W R619AC 128M](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4019-r619ac.dtsi#L53), [P&W R619AC 64M](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4019-r619ac.dtsi#L53) |
| 45, 46 | [OpenMesh A62](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4019-a62.dts#L74) |
| 46, 49 | [Aruba AP-365](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4029-ap-365.dts#L22), [Meraki Go GX20](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4029-gx20.dts#L39), [Meraki Z3](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4029-z3.dts#L39), [Meraki Z3C](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4029-z3c.dts#L39) |
| 49, 50 | [Extreme Networks WS-AP3915i](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4029-ws-ap3915i.dts#L45), [Extreme Networks WS-AP391x](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4029-ws-ap391x.dts#L46) |
| 60, 61 | [GL.iNet GL-B2200](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4019-gl-b2200.dts#L85) |
| 36 | [MikroTik hAP ac3](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4019-hap-ac3.dts#L147) |
| 48 | [ZTE MF18A](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4019-mf18a.dts#L48) |
| 49 | [Meraki MR20](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4029-meraki-underdog.dtsi#L32), [Meraki MR30H](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4029-mr30h.dts#L16), [Meraki MR33](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4029-meraki-insect.dtsi#L32), [Meraki MR70](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4029-meraki-underdog.dtsi#L32), [Meraki MR74](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4029-meraki-insect.dtsi#L32) |
| 58 | [ASUS RT-AC58U (RT-ACRH13)](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4018-rt-ac58u.dts#L92), [devolo Magic 2 WiFi next](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4018-magic-2-wifi-next.dts#L63), [EnGenius EAP1300 (also EAP1300EXT)](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4018-eap1300.dts#L57), [EZVIZ CS-W3-WD1200G EUP](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4018-cs-w3-wd1200g-eup.dts#L65), [MikroTik cAP ac](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4018-cap-ac.dts#L95), [MikroTik SXTsq 5 ac](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4018-sxtsq-5-ac.dts#L84), [MikroTik Wireless Wire Dish LHGG-60ad](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4019-lhgg-60ad.dts#L99), [Zyxel NBG6617](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4018-nbg6617.dts#L102) |
| 60 | [GL.iNet GL-S1300](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4029-gl-s1300.dts#L87), [NETGEAR RBR40](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4019-orbi.dtsi#L106), [NETGEAR RBR50](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4019-orbi.dtsi#L106), [NETGEAR RBS40](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4019-orbi.dtsi#L106), [NETGEAR RBS50](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4019-orbi.dtsi#L106), [NETGEAR SRR60](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4019-orbi.dtsi#L106), [NETGEAR SRS60](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4019-orbi.dtsi#L106) |
| 61 | [ZTE MF282Plus](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4019-mf282plus.dts#L54), [ZTE MF286D](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4019-mf286d.dts#L48), [ZTE MF289F](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4019-mf289f.dts#L51) |

Four more board trees have commented-out image entries. The EnGenius EAP2200
has five eligible LEDs on GPIO44–48. The EnGenius EMD1, EnGenius ENS620EXT
and Zyxel WRE6606 each have one on GPIO58.
[IPQ40xx image definitions](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/image/generic.mk)

The counts exclude GPIO50 on the Plasma Cloud PA2200 and EnGenius EAP2200
(PCIe wake) and GPIO61 on the Aruba AP-365 (NAND `qpic` state). [PA2200 PCIe wake](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4019-pa2200.dts#L179-L183) · [EAP2200 PCIe wake](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4019-eap2200.dts#L192-L195) · [AP-365 NAND pin group](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4029-aruba-glenmorangie.dtsi#L115-L125)

On the Zyxel NBG6617, split GPIO58 from the existing LED pin group,
keeping its 8 mA drive and disabled bias. The devolo Magic 2 WiFi next
WLAN LED and the ZTE MF18A power LED use `default-state = "keep"` and
would start off after conversion. [NBG6617 pinctrl](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4018-nbg6617.dts#L150-L157) · [Magic 2 WiFi next LED](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4018-magic-2-wifi-next.dts#L60-L66) · [MF18A LED](https://github.com/openwrt/openwrt/blob/7e7770d865450d7d4124e4599eefae9231ca62e1/target/linux/ipq40xx/dts/qcom-ipq4019-mf18a.dts#L45-L52)

#### Qualcommax/IPQ807x

| Enabled image profiles | GPIO18 / `led0` | GPIO19 / `led1` | GPIO20 / `led2` |
| --- | --- | --- | --- |
| [ASUS RT-AX89X B1 and B2](https://github.com/openwrt/openwrt/blob/709f56f4e5f9bddc1b76fd24268b792a99095190/target/linux/qualcommax/dts/ipq8074-rt-ax89x.dtsi#L58-L87) | 2.4 GHz | 5 GHz | 10G copper |
| [Compex WPQ873](https://github.com/openwrt/openwrt/blob/709f56f4e5f9bddc1b76fd24268b792a99095190/target/linux/qualcommax/dts/ipq8072-wpq873.dts#L47-L73) | System green | System blue | — |

All eight channels are active-high. On both ASUS revisions, release
GPIO18–20 from the `gpio-leds` default pinctrl group. Keep `phy0radio`
on GPIO18, `phy1radio` on GPIO19 and the `netdev` trigger for
`10g-copper` on GPIO20. [ASUS LED pinctrl](https://github.com/openwrt/openwrt/blob/709f56f4e5f9bddc1b76fd24268b792a99095190/target/linux/qualcommax/dts/ipq8074-rt-ax89x.dtsi#L318-L334) · [IPQ807x UCI defaults](https://github.com/openwrt/openwrt/blob/709f56f4e5f9bddc1b76fd24268b792a99095190/target/linux/qualcommax/ipq807x/base-files/etc/board.d/01_leds#L14-L19)

## QSDK reference configurations

Of 93 IPQ4019 and IPQ807x configurations surveyed, 36 enable LEDC, 51
disable it and six omit it. The sample comprises 44 QSDK 3.14/4.4 DTBs,
29 vendor 5.4.89 DTBs and 20 v2.1.1.3 FIT profiles, counting releases and
FIT profiles separately. All 36 enabled profiles select burst mode 1
(`CG0 = 0x00320193`) and frame interval count `R = 2000`.

| Reference design and source | Clock / data / strobe (TLMM GPIO) | Clocks per frame | CG6 / CG7 |
| --- | --- | ---: | --- |
| AP-DK04.1-C1 through -C5 (3.14 and 4.4), DB-DK02.1-C1 (3.14) | 40 / 36 / unrouted | 8 | `0x00000000` / `0x00000007` |
| AP-DK06.1-C1 (3.14 and 4.4) | 40 / 36 / unrouted | 8 | `0x00000080` / `0x00000006` |
| AP-HK01-C1 through -C4 (4.4) | 18 / 19 / 20 | 16 | `0x00000000` / `0xffffffff` |
| AP-HK01-C1 through -C6, AP-HK11-C1, AP-OAK02 and AP-OAK03 (5.4.89) | 18 / 19 / 20 | 16 | `0x00000000` / `0xffffffff` |
| AP-HK01-C1 through -C5, AP-HK07, AP-OAK02 and AP-OAK03 (v2.1.1.3 FIT) | 18 / 19 / 20 | 16 | `0xffffbfff` / `0xffffffff` |

AP-DK04.1 and AP-DK06.1-C1 share `CG8=0x007d0010` and `CG11=0x03fffdfc`.
Their CG1/CG2 selector values are `0x14720800/0x0000020d` and
`0x1a72004a/0x00000010` respectively. Slot 0 selects source 0 on the former
and 10 on the latter. AP-DK01.1, AP-DK05.1-C1 and AP-DK07.1 leave LEDC
disabled in the 3.14 and 4.4 profiles. [IPQ4019 common table](https://github.com/SpaceExplorationTechnologies/starlink-wifi/blob/1d585ee8909bf7bab4391c0c52d8a9d44137b3bb/qca/src/linux-4.4/arch/arm/boot/dts/qcom-ipq4019.dtsi#L483-L497) · [AP-DK04.1 pinmux](https://github.com/SpaceExplorationTechnologies/starlink-wifi/blob/1d585ee8909bf7bab4391c0c52d8a9d44137b3bb/qca/src/linux-4.4/arch/arm/boot/dts/qcom-ipq4019-ap.dk04.1.dtsi#L49-L61) · [AP-DK06.1-C1 override](https://github.com/SpaceExplorationTechnologies/starlink-wifi/blob/1d585ee8909bf7bab4391c0c52d8a9d44137b3bb/qca/src/linux-4.4/arch/arm/boot/dts/qcom-ipq4019-ap.dk06.1-c1.dts#L37-L41) · [QSDK 3.14 reference trees](https://github.com/feiying1460/qsdk/tree/ec07ab803ce12343772148a0555f00433e44fd63/qca/src/linux-3.14/arch/arm/boot/dts)

Enabled QSDK IPQ807x profiles use `CG8=0x007d0820` and `CG11=0x03ffffe1`
(GPIO20 strobe, idle HIGH, slot 0). The published AP-HK07 4.4 and 5.4.89 trees
disable LEDC. Nine FIT profiles enable it, including `config@hk07` and two
for AP-HK01-C1. The other eleven have the same register table and omit the
default LEDC pinctrl state. The 4.4 blink list starts with 5, 6, 7 and has
13 entries. The FIT uses six slots, 15 down to 10. Use the selected DTB to
map the lamp names. [IPQ807x common table](https://github.com/SpaceExplorationTechnologies/starlink-wifi/blob/1d585ee8909bf7bab4391c0c52d8a9d44137b3bb/qca/src/linux-4.4/arch/arm64/boot/dts/qcom/qcom-ipq807x-soc.dtsi#L1623-L1637) · [AP-HK01-C1 pinmux](https://github.com/SpaceExplorationTechnologies/starlink-wifi/blob/1d585ee8909bf7bab4391c0c52d8a9d44137b3bb/qca/src/linux-4.4/arch/arm64/boot/dts/qcom/qcom-ipq807x-hk01.dts#L218-L237) · [AP-HK07 in QSDK 4.4](https://github.com/SpaceExplorationTechnologies/starlink-wifi/blob/1d585ee8909bf7bab4391c0c52d8a9d44137b3bb/qca/src/linux-4.4/arch/arm64/boot/dts/qcom/qcom-ipq807x-hk07.dts#L763-L765) · [v2.1.1.3 firmware](https://kb.netgear.com/000065000/)

### Direct/parallel output

Among the 36 enabled profiles, 13 route clock and data, 22 also route a
strobe, and one 3.14 profile leaves routing unspecified. None selects direct
mode. To identify direct mode in a stock register table, look for
`CG0[2:1] = 0`. The TLMM pinmux identifies the connected pads. [5.4.89 AP-HK11-C1 pinmux](https://nest-open-source.googlesource.com/manifest_repos/kernel/+/979e58f5036ed916b6f745d83106bdfefe58341b/arch/arm64/boot/dts/qcom/ipq8074-hk11.c1.dts#124)

On IPQ4019, an unused serial pin with CG11 selector `3` drives LOW when
its pad is muxed to `ledN`. Switching to mode 0 connects that same pad to
the current native source, even with the serial clock disabled. [CG11 pin selection](ipq-ledc-registers.md#cg11--pin-signal-selection) · [Direct GPIO migration](#migrate-direct-gpio-leds) · [Parallel output binding](leds-ipq.rst#parallel-output)

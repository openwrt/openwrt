.. SPDX-License-Identifier: GPL-2.0-only

Qualcomm IPQ LED controller
===========================

In OpenWrt, ``CONFIG_LEDS_IPQ`` defaults to ``y`` on ``ipq40xx`` and ``n``
on ``qualcommax/ipq807x``. In LED mode the driver registers each enabled
child as an LED class device and drives a shift register or individual pins. For board DTS
examples and measured IPQ4019 timing, see the
`migration guide <ipq-ledc-migration.md>`_ and the
`register reference <ipq-ledc-registers.md>`_.

Controller description
----------------------

Map the 0x30 bytes starting at CG0. Supply one unnamed reference clock in
``clocks``. The driver enables it and holds its rate fixed for serial,
blink and PWM timing.

.. list-table::
   :header-rows: 1

   * - Compatible
     - CG0 address
     - Reference clock
   * - ``qcom,ipq4019-ledc``
     - ``0x01957040``
     - ``<&gcc GCC_TCSR_AHB_CLK>``
   * - ``qcom,ipq8074-ledc``
     - ``0x0193e040``
     - Board clock and timing await verification

On IPQ4019, enable the ``&ledc`` node supplied by ``qcom-ipq4019.dtsi``.
GCC keeps the shared TCSR gate enabled for other consumers.

For LED outputs, use ``#address-cells = <1>`` and ``#size-cells = <0>``.
Give each LED a unique ``reg`` within the selected mode's range. Active-high is the default. Set
``active-low`` for a lamp that lights at a LOW output level. Specifying both
``active-low`` and ``active-high`` is an error. LEDs start off unless
``default-state = "on"`` is set. Probe treats ``"keep"`` as off.

Serial mode selection
---------------------

Set ``qcom,serial-clock-pin`` to select serial output. Pin indices identify
TLMM functions such as ``led0``. The controller's default pinctrl state
connects each function to a suitable pad. Each LED child's ``reg``
is its slot in the shifted word, starting with slot 0 on the wire.
On IPQ4019, a pad muxed to an unused LEDC pin drives LOW in serial mode
because the driver leaves its CG11 selector at ``3``.

* ``qcom,serial-clock-pin`` and ``qcom,serial-data-pin`` select distinct pins
  in the range 0–11. Pin 0 is valid for either signal.
* ``qcom,serial-shift-bits`` sets the word length ``N`` to 1–32 slots.
* ``qcom,serial-clock-hz`` sets the requested clock rate. The driver rounds the
  period ``P`` to the nearest reference-clock tick (2–16384 ticks) and sets
  the inactive phase to ``floor(P / 2)``. The clock idles LOW and the shift
  register samples on the rising edge. Set ``qcom,serial-clock-idle-high``
  for an idle-HIGH clock and falling-edge sampling.
* ``qcom,serial-frame-interval-us`` requests the time between frame starts in
  microseconds. Omission or zero selects continuous transfers.
* For a separate strobe, supply both ``qcom,serial-strobe-pin`` (a third,
  distinct pin) and ``qcom,serial-strobe-slot`` (0 through ``N - 1``). The
  strobe pulses HIGH for one clock period per word. Add
  ``qcom,serial-strobe-active-low`` for a LOW pulse.

For a positive frame interval the driver rounds the duration to reference
clock ticks and computes ``R = round(frame_ticks / (16 * P))``.
It selects burst mode 1 if ``16 * R >= N + 3``. A shorter interval selects
continuous mode 2. The driver reads the first u32 of a supplied frame
interval. Probe fails if the value is unreadable or ``R > 262144``. Burst
frames start every ``16 * R * P`` reference ticks. Continuous words take
``N * P`` ticks.

Parallel output
---------------

Omit all serial properties to select direct output (mode 0). Each child's
``reg`` is its ``ledN`` pin index (0–11 on IPQ4019, 0–2 exposed on IPQ8074).
Give it one ``gpios`` entry and two
pinctrl states for the same physical pad, named ``gpio`` and ``ledc``. The first
selects the GPIO function. The second selects ``ledN`` with output enabled.
Use ``GPIO_ACTIVE_LOW`` with ``active-low`` and ``GPIO_ACTIVE_HIGH`` otherwise.
Each pad needs a single owner. In mode 0 on IPQ4019, ``ledN`` follows the
native source selected for output ``N`` with any CG11 value and either
value of the serial clock enable bit. Two pads muxed to the same ``ledN``
carry the same source.

Parallel LEDs use ``brightness_set_blocking``. Manual brightness and software
blinking use the GPIO descriptor. To connect a hardware source, the driver
releases the GPIO and selects the ``ledc`` state. On return it reacquires
the GPIO and sets the logical level before releasing the source. A mutex
protects these sleepable operations. If a mux or GPIO handoff fails, the
driver attempts to restore the previous pad state.

Output routing
--------------

All 32 serial slots support manual brightness and software triggers. Serial
slots 0–22 and all 12 parallel pins also have a source selector for hardware
blink or native activity. Serial slots 23–31 use software for blinking.
Sources 0–31 fit the selector. Routing a blink source (19–22) claims its
generator exclusively.

At probe the driver clears the source routes, software overrides and
generators, then applies pin routing and LED polarity. In serial mode it
enables transmission last. The first hardware blink request configures CG10.
Serial LEDs use ``brightness_set`` under an IRQ-safe spinlock. An ordinary
brightness change writes the logical level to CG6. Leaving hardware control
first disconnects the source and restores the LED's polarity, then writes
brightness and releases the generator or Ethernet channel.

For serial outputs CG7 applies the child's polarity to software brightness
and hardware blinking. The driver complements that bit while an active-low
ESS source (4–18) drives the LED. Direct outputs bypass CG7. A parallel LED
can use native Ethernet activity only when its wiring matches the source
polarity. For an active-low parallel LED the blink allocator assigns the
requested on-time to the generator's LOW phase.

Native activity backends
~~~~~~~~~~~~~~~~~~~~~~~~

Give each Ethernet LED one ``trigger-sources`` phandle to its fixed DSA user
port and set ``#trigger-source-cells = <0>`` on that port. The port nodes
identify the ESS switch that supplies the controller's native signals.
All offloaded ports on one LEDC belong to the same switch. The LEDC waits
for its provider at probe and keeps one device link for the lifetime of the
routes. LEDs used only for manual brightness or timers need no switch.
The ``netdev`` trigger offloads supported rules when ``device_name`` selects
the LED's port.
The IPQ4019 ESS backend allocates and shares channels. Its guide is
``Documentation/leds/qca8k-ipq4019-leds.rst`` in the ipq40xx target.
Ethernet activity comes directly from the switch. The four blink generators
remain available for timers, with or without a native provider.

Blinking and Wi-Fi
------------------

Four independent generators share one CG10 timebase. The first hardware
blink request selects a divider from the requested on/off times and the
controller clock rate. The driver writes both fields together and records
the divider. For dividers from 2 to 65536, it sets ``B = divider - 1``
and ``Q = floor(B / 2)`` to place the compare near the middle of the tick.

Later requests reuse the recorded divider if both phases fit within 5%
independently. The driver can retune CG10 while the requesting generator
runs if no other generator owns the divider.

The fifteen supported patterns provide nominal HIGH duty cycles of 25%,
33%, 50%, 67% or 75%, depending on the rate. For example, at 100 MHz with
divider 7814, a 250/250 ms timer and a 63/189 ms timer can run together.
A 125/375 ms timer needs a different divider. The driver restarts a
running generator only when the new CG9 pattern uses fewer ticks per
cycle. Longer patterns and duty-only changes take effect while it runs.
Repeating the current pattern skips the CG9 write.

A successful request reports each achieved phase rounded to milliseconds.
With both delays zero, the driver requests 250 ms on and 250 ms off. One
zero phase selects the LED core's steady-state handling. The LED core blinks
in software with the requested delays if all four generators are busy or the
timing does not fit the available divider. Writing either ``timer`` delay
or reactivating the trigger makes a new hardware request. The 5% tolerance
applies to the generator. Serial output samples it once per frame, so the
lamp can miss a short phase.

For ``phy0tpt`` and ``phy1tpt``, mac80211 measures throughput and chooses a
blink rate roughly once a second. When the requested timing fits, LEDC generates
the individual edges. Radio ``CORE_SW_OUTPUT`` sources 0–3 are separate
software-controlled signals. The ``netdev`` trigger's ``offloaded`` attribute
reports Ethernet activity offload only.

Clock-pin PWM
-------------

With ``CONFIG_PWM=y``, a board can dedicate the controller to one PWM on
the clock pin. Add ``#pwm-cells = <3>`` and ``qcom,serial-clock-pin``, and
mux the corresponding TLMM pad to its ``ledN`` function with
``output-enable``. Remove any inherited LED children, including disabled
ones, and any shift-register timing, data or strobe settings.

For example, ``pwms = <&ledc 0 40000 0>`` requests a
40 µs period (25 kHz) on channel 0. Include
``<dt-bindings/pwm/pwm.h>`` for ``PWM_POLARITY_INVERTED`` when the consumer
requires active-low pulses.

Mode 2 repeats the clock continuously while enabled. The period spans
1 to 16384 reference clock ticks. At 100 MHz this is 10 ns to 163.84 µs.
The driver rounds the period and active time down to whole ticks.
A toggling waveform needs at least two ticks. Both polarities support
steady 0% and 100% duty, including at the longest period.

At probe, the driver selects continuous mode with the clock disabled.
Consumers can apply PWM states from atomic context with
``pwm_apply_atomic()``. The driver writes new period and compare counts
together in CG0 with the clock enabled. It also updates CG8 if the clock
polarity changes. A pulse spanning an update can be shorter or longer
than requested.

Before disabling the clock, the driver selects the constant inactive level
(LOW for normal polarity, HIGH for inversed polarity) and busy-waits for
one full counter wrap, rounded up to 164 µs at 100 MHz. Changing polarity
while disabled also updates the held level.

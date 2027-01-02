<!-- SPDX-License-Identifier: GPL-2.0-only -->
# Qualcomm IPQ LED controller register reference

The IPQ4019 and IPQ8074 LED controllers share twelve 32-bit configuration
registers, CG0 through CG11.

| SoC | CG0 physical address | Register window |
| --- | --- | --- |
| IPQ4019 | `0x01957040` | `0x30` bytes |
| IPQ8074 | `0x0193e040` | `0x30` bytes |

Register `CGn` is at `address(CG0) + 4*n`. Bit ranges are inclusive.
Reserved register bits read zero and ignore writes.

## Clock and capacity

All timing formulas use the LEDC reference frequency `f_ref`. On IPQ4019
the 100 MHz reference comes from `pcnoc_clk_src` through `GCC_TCSR_AHB_CLK`.
Bit 0 at GCC offset `0x22004` (physical address `0x01822004`) gates the
clock. Clearing it stops the controller and makes its registers read zero.

| Resource | Capacity |
| --- | --- |
| Serial output slots | 32 (0–31) |
| Outputs with a native-source selector | 23 (0–22) |
| Source IDs | 32 five-bit encodings (0–31) |
| Blink generators | 4 (0–3), with a shared timebase |
| LEDC pin selectors | 13 (0–12), two bits each |

The serializer sends the word **least significant bit first**, starting at
slot 0 and ending at slot `N−1`. Strobe slots use the same order.

## Register overview

Defaults are for IPQ4019. Field defaults are right-aligned.

| Register | Offset | IPQ4019 address | Default value | Function |
| --- | --- | --- | --- | --- |
| CG0 | `0x00` | `0x01957040` | `0x00320192` | Serial clock, mode and enable |
| CG1 | `0x04` | `0x01957044` | `0x0a418820` | Source selectors for positions 0–5 |
| CG2 | `0x08` | `0x01957048` | `0x16a4a0e6` | Source selectors for positions 6–11 |
| CG3 | `0x0c` | `0x0195704c` | `0x2307b9ac` | Source selectors for positions 12–17 |
| CG4 | `0x10` | `0x01957050` | `0x016ad272` | Source selectors for positions 18–22 |
| CG5 | `0x14` | `0x01957054` | `0xffffffff` | Native-signal enable bitmap |
| CG6 | `0x18` | `0x01957058` | `0x00000000` | Software output / OR override bitmap |
| CG7 | `0x1c` | `0x0195705c` | `0x00000000` | Serial-output XOR polarity bitmap |
| CG8 | `0x20` | `0x01957060` | `0x007d0028` | Serial interval, length, strobe and clock polarity |
| CG9 | `0x24` | `0x01957064` | `0x00000000` | Four blink-generator control bytes |
| CG10 | `0x28` | `0x01957068` | `0x10482090` | Common blink timebase period and compare |
| CG11 | `0x2c` | `0x0195706c` | `0x03ffffe4` | Serial-mode pin routing |

## CG0 — serial timing and mode

| Bits | Mask | Default | Definition |
| --- | --- | --- | --- |
| 31 | `0x80000000` | `0` | Reserved |
| 30:17 | `0x7ffe0000` | `25` (`0x19`) | 14-bit serial clock compare `C_raw` (zero encodes 16384). For `C < P`, it sets the setup and hold times for DATA and [strobe](#strobe-timing). |
| 16:3 | `0x0001fff8` | `50` (`0x32`) | 14-bit serial period field `P_raw` (zero encodes 16384) |
| 2:1 | `0x00000006` | `1` | Mode `M` |
| 0 | `0x00000001` | `0` | Serial clock enable `E`. Direct mode and the blink timers operate independently of `E`. |

The compare count `C` and period `P` use the same 14-bit encoding. For
either field, store `count & 0x3fff` for a count of 1–16384 reference clocks.

```text
C = C_raw ?: 16384
P = P_raw ?: 16384
CG0 = (C_raw << 17) | (P_raw << 3) | (M << 1) | E
T_serial = P / f_ref
f_serial = f_ref / P
```

For `C < P`, the clock is inactive for `C` reference clocks and active
for `P−C`. `CG8[0]` selects the [clock polarity](#serial-clock-polarity).
For an even `P`, setting `C = P/2` gives a 50% duty cycle.

For `C < P`, the serializer drives DATA and strobe on the trailing clock
edge between slots. The peer samples both on the leading edge, with
`C / f_ref` of setup time and `(P - C) / f_ref` of hold time.

| Mode `M` | Function |
| --- | --- |
| 0 | Direct/parallel output. Each LEDC pin follows its native source with `E=0` or `E=1`. |
| 1 or 3 | Burst serial output. CG8 sets the interval between frame starts. |
| 2 | [Continuous clock and data](#mode-2-pwm-on-the-clock-and-data-pins). The word and strobe repeat every `N` clock periods. |

In serial modes, CG11 selects each pin's signal. Set `E=1` to start the
serial clock. To switch from continuous to burst mode, clear `E`, select
burst mode, then set `E` again. In continuous mode, `P` and `C` can change
together while `E` stays set. The cycle spanning the write can be shorter
or longer than either programmed period.

### Compare boundary cases

| Compare condition | Clock polarity 0 | Clock polarity 1 |
| --- | --- | --- |
| `C > P` | Constant LOW | Constant HIGH |
| `C = P`, continuous mode | Constant HIGH | Constant LOW |
| `C = P`, burst mode | Constant HIGH | One HIGH pulse of width `2*P/f_ref` per frame, LOW between pulses |

The equality pulse width depends only on `P`. Frame interval controls its
repetition. Data updates continue at `C=P`.

### Mode 2 PWM on the clock and data pins

In continuous mode (`CG0[2:0]=0x5`), CG11 routes the serial clock or the
repeating data word to a pin. Their timing is independent of the CG8 frame
interval and the CG10 blink timebase.

| Pin | PWM frequency | HIGH duty |
| --- | --- | --- |
| Serial clock (`C < P`) | `f_ref / P` | `(P - C) / P` for `CG8[0]=0`, `C / P` for `CG8[0]=1` |
| Serial data (one HIGH pulse per word) | `f_ref / (N * P)` | `k / N` for a single run of `k` HIGH slots and `N - k` LOW slots (`0 < k < N`) |

On the data pin, `k` counts consecutive HIGH slots after CG5 gating, CG6
override and CG7 inversion. An all-zero word holds the pin LOW. An all-one
word holds it HIGH.

## CG1–CG4 — native-source selection

Each output `n = 0..22` has one five-bit selector.

```text
register = CG(1 + floor(n / 6))
shift = 5 * (n % 6)
mask = 0x1f << shift
source_id = (register >> shift) & 0x1f
```

| Register | Output positions (low bits first) | Default source IDs (same order) | Reserved bits |
| --- | --- | --- | --- |
| CG1 | 0–5 | `0, 1, 2, 3, 4, 5` | 31:30 |
| CG2 | 6–11 | `6, 7, 8, 9, 10, 11` | 31:30 |
| CG3 | 12–17 | `12, 13, 14, 15, 16, 17` | 31:30 |
| CG4 | 18–22 | `18, 19, 20, 21, 22` | 31:25 |

Outputs 23–31 use software levels from CG6. The table lists the IPQ4019
native source IDs.

| Source IDs | Signal |
| --- | --- |
| 0–1 | `WIFI_2G_0` and `WIFI_2G_1`. Bits 0 and 1, respectively, of the 2.4 GHz radio's `CORE_SW_OUTPUT` at `0x0a082004`. |
| 2–3 | `WIFI_5G_0` and `WIFI_5G_1`. Bits 0 and 1, respectively, of the 5 GHz radio's `CORE_SW_OUTPUT` at `0x0a882004`. |
| 4–6 | ESS port 1, active-low signals 0–2 |
| 7–9 | ESS port 2, active-low signals 0–2 |
| 10–12 | ESS port 3, active-low signals 0–2 |
| 13–15 | ESS port 4, active-low signals 0–2 |
| 16–18 | ESS port 5, active-low signals 0–2 |
| 19–22 | Blink generators 0–3, respectively |
| 23–31 | Reserved. Tied LOW. |

Each radio bit drives its source HIGH when set and LOW when clear. For ESS
port `p` (1–5) and signal `s` (0–2), the source ID is `4 + 3*(p−1) + s`.

## CG5, CG6 and CG7 — serial data and polarity

Each register provides one bit per serial slot. **Direct/parallel outputs
bypass all three registers.**

| Register bit `n` | Default | Function |
| --- | --- | --- |
| CG5[n] | `1` | Gate the selected native signal. 1 passes the signal, 0 masks it. |
| CG6[n] | `0` | OR a software level into the signal. 1 forces HIGH before inversion. |
| CG7[n] | `0` | Invert the resulting serial level when set. |

All 32 serial slots use the same equation. `native[n]` is selected by
CG1–CG4 for slots 0–22 and tied LOW for slots 23–31.

```text
serial[n] = ((native[n] AND CG5[n]) OR CG6[n]) XOR CG7[n]
```

| Source | Active-low lamp, CG7 bit | Active-high lamp, CG7 bit |
| --- | --- | --- |
| Software or blink generator (HIGH means on) | 1 | 0 |
| ESS native source (LOW means on) | 0 | 1 |

## CG8 — interval, length and strobe

| Bits | Mask | Default | Definition |
| --- | --- | --- | --- |
| 31:30 | `0xc0000000` | `0` | Reserved |
| 29:12 | `0x3ffff000` | `2000` (`0x7d0`) | Frame interval count `R_raw`. Zero encodes 262144. |
| 11 | `0x00000800` | `0` | Strobe polarity, independent of clock polarity. 0 selects a HIGH pulse, idle LOW. 1 selects a LOW pulse, idle HIGH. |
| 10:6 | `0x000007c0` | `0` | Zero-based slot `S` (0–31) for the strobe pulse. |
| 5:1 | `0x0000003e` | `20` (`0x14`) | Frame length `N_raw`. Zero encodes 32 slots. |
| 0 | `0x00000001` | `0` | [Serial clock polarity](#serial-clock-polarity). 0 selects idle LOW. 1 selects idle HIGH and reverses the drive and sample edges. |

```text
R = R_raw ?: 262144
N = N_raw ?: 32
T_serial = P / f_ref
T_transfer = N * T_serial
T_frame_burst = 16 * R * T_serial
T_frame_continuous = N * T_serial
```

Frame interval is the time between frame starts. In burst mode, the idle
gap after `N` full clocks is `(16*R−N)*T_serial`. Continuous mode ignores
`R` and starts the next word immediately.

### Serial clock polarity

For `C < P`, the drive and sample edges apply to both DATA and strobe.

| CG8[0] | Clock idle / active | Serializer drives | Peer (deserializer) samples | LOW duration | HIGH duration |
| --- | --- | --- | --- | --- | --- |
| 0 | LOW / HIGH | Falling edge | Rising edge | `C / f_ref` | `(P - C) / f_ref` |
| 1 | HIGH / LOW | Rising edge | Falling edge | `(P - C) / f_ref` | `C / f_ref` |

Once the continuous clock has stopped, changing `CG8[0]` leaves the pin at
its held level. To hold the idle level after stopping, set `C > P` and the
desired clock polarity while `E=1`, allow the pin to settle, then clear `E`.

### Burst scheduling boundary

A burst needs three serial clock periods beyond the data length.

```text
16 * R >= N + 3
minimum_R = ceil((N + 3) / 16)
```

An interval below this minimum stalls the serializer. A valid interval
resumes transmission.

<a name="strobe-width-phase-and-repetition"></a>

### Strobe timing

In both serial modes, the strobe pulses once per frame in slot `S`.
For `C < P`, the pulse lasts one serial period (`P / f_ref`) and has the
same [setup and hold times as DATA](#cg0--serial-timing-and-mode).
If `S >= N`, the strobe stays idle.

## CG9 — four blink generators

Generator `j` (0–3) occupies the byte starting at bit `8*j` and drives
source `19+j`. All four generators can run concurrently.

The serializer samples each selected blink generator once per frame.
A blink phase shorter than the frame interval can fall between samples.

| Bits within byte | Byte mask | Default (each generator) | Definition |
| --- | --- | --- | --- |
| 7:5 | `0xe0` | `0` | Duty encoding `D`, 0–7 |
| 4:1 | `0x1e` | `0` | Frequency/pattern encoding `F`, 0–15 |
| 0 | `0x01` | `0` | Generator enable |

```text
byte = (D << 5) | (F << 1) | enable
byte_mask_in_CG9 = 0xff << (8*j)
```

| `F` | Pattern count `K = 6400 >> F` | Nominal HIGH duty `H` for `D=0..4` |
| --- | ---: | --- |
| 0 | 6400 | 50% |
| 1 | 3200 | 25% |
| 2 | 1600 | 33% |
| 3 | 800 | 67% |
| 4 | 400 | 75% |
| 5 | 200 | 50%, 25%, 33%, 67%, 75%, respectively |
| 6 | 100 | 50%, 25%, 33%, 67%, 75%, respectively |

Codes `F=0..4` fix the duty. Codes `F=5..6` select duty through `D`.
Codes `F>=7` or `D>=5` select implementation-defined fallback patterns.
For the patterns in the table, `H` is the percentage expressed as an
integer (for example, 25 for 25%).

```text
ticks_high = floor(K * H / 100) - 1
ticks_low  = (K - 1) - ticks_high
tick       = (B + 1) / f_ref             # B = CG10[15:0]
T_high     = ticks_high * tick
T_low      = ticks_low  * tick
f_blink    = f_ref / ((B + 1) * (K - 1))
HIGH duty  = ticks_high / (K - 1)
```

Each period spans `K−1` CG10 ticks. A running generator keeps its 16-bit
count when `F` or `D` changes. If the count has already passed the end of
a shorter period, the output can hold its level until the counter wraps
from `0xffff` to zero and reaches the next compare. A full wrap takes
65,536 CG10 ticks. Clearing enable and immediately writing the new enabled
pattern restarts the counter. At fixed `F`, moving the duty compare
behind the current count can extend the pulse into the next period.

Clearing a slot's CG5 bit masks the generator at that slot while the
generator keeps running. A direct active-low lamp lights during the LOW
phase.

## CG10 — common blink timebase

| Bits | Mask | Default | Definition |
| --- | --- | --- | --- |
| 31:16 | `0xffff0000` | `4168` (`0x1048`) | Compare count `Q`. Sets the phase of the shared blink tick. |
| 15:0 | `0x0000ffff` | `8336` (`0x2090`) | Period count `B`. The divider is `B+1`. |

```text
T_tick = (B + 1) / f_ref
f_tick = f_ref / (B + 1)
Δphase = (Q_new - Q_old) / f_ref    (mod T_tick, at fixed B)
```

The divider produces ticks when `B >= 1` and `0 <= Q < B`. Its range is
2–65536 reference clocks per tick. At the IPQ4019 default, `B+1 = 8337`
gives an 83.37 µs tick at 100 MHz. `Q=0` is valid for every nonzero `B`.

Increasing `Q` delays the tick by one reference clock per count, modulo
one tick. Changing `B` while a generator runs preserves its CG9 count
and can change the duration of the blink phase in progress.

The CG10 counter is 16 bits wide and advances on each reference clock.
If a write lowers `B` below the current count, the divider can miss the
new terminal count and delay the next tick until after the counter wraps
from `0xffff` to zero. A full wrap takes 65,536 reference clocks
(655.36 µs at 100 MHz). Subsequent ticks use the new divider.

At `Q >= B`, including `B=0`, the generators hold their counters and
output levels. Restoring `Q < B` resumes the remaining blink phase.
CG10 operates independently of serial timing.

## CG11 — pin signal selection

| Bits | Mask | Default | Definition |
| --- | --- | --- | --- |
| 31:26 | `0xfc000000` | `0` | Reserved |
| 25:6 | `0x03ffffc0` | `0xfffff` (`3` per selector) | Signal selectors 3–12 |
| 5:4 | `0x00000030` | `2` | Signal selector 2 |
| 3:2 | `0x0000000c` | `1` | Signal selector 1 |
| 1:0 | `0x00000003` | `0` | Signal selector 0 |

Pin `p` uses bits `CG11[2*p+1:2*p]`. When TLMM muxes a pad to that
LEDC pin, the IPQ4019 drives the following signals.

| Selector value | Parallel (`M=0`, either value of `E`) | Serial (`M=1–3`, `E=1`) |
| --- | --- | --- |
| 0 | Native source for `p` | Serial data |
| 1 | Native source for `p` | Serial clock |
| 2 | Native source for `p` | Serial strobe |
| 3 | Native source for `p` | Driven LOW |

Mode 0 bypasses CG11 and CG5–CG7. The pad drives HIGH or LOW as the
native source selected for position `p` in CG1–CG4 changes. With selector
`3`, entering serial mode drives the pad LOW even if it was HIGH. Returning
to mode 0 drives the current native source level.

IPQ4019 exposes `led0` through `led11` in TLMM. Pin index 12 has no
corresponding TLMM function. In serial modes, CG11 can swap the clock and
data pads while preserving serial bit order.

# The Siflower SF21 crypto engine

Siflower has published no documentation for this engine, and nothing here
comes from a datasheet: all of it was found by testing. The sections state
what the engine does, and where the cause of a fault is a guess, the text
says so. "Appendix: Evidence" says how it was tested and gives the
measurements behind each section; each fault's entry gives its own. The
driver's comments refer to the sections of this file by name.

In short: for AES requests of a kilobyte or more the engine is six to twelve
times faster than software, and for SHA-1 and SHA-2 four to five times from
4 KiB, but each request costs a round trip of 10 to 15 µs, so short requests
stay in software. A few faults come with particular lengths or under heavy
load. The driver sends those requests to software, pads the input that would
trigger others, checks every result the engine writes back, and resets the
engine and sends its requests again when it stalls. CCM encryption fails in
a way that cannot be worked around, so the engine never runs it: only its
CTR half goes to the engine, with the CBC-MAC in software.

## Structure

- **Cores.** The engine has four cryptographic cores: AES, SHA, MD5 and RSA.
  The AES core does three modes (CTR, GCM and CCM), and the SHA core does
  SHA-1 and SHA-2. The cores are independent and could run at once, but the
  DMA bus that feeds them allows that only at settings that break the
  engine. With one outstanding DMA read (one bus read in flight at a time),
  the driver's setting, the engine works on one packet at a time, whichever
  channels the packets come on: packets on different channels take turns.
  With more reads, different cores do run at once, but the bus then fails in
  other ways (see "DMA bus").
- **DMA block.** The engine sits behind a Synopsys XGMAC-style DMA block, as
  in the SoC's Ethernet MAC: four channels, each with a TX ring (descriptors
  pointing at key, IV, header and data buffers, each marked with its buffer
  type) and an RX ring (output buffers). A packet is one request. Each TX
  descriptor carries two buffers.
- **Channels.** Any request can use any channel, since each carries its own
  key, IV or hash state. Spreading one core's requests over several channels
  adds no speed at any bus setting tried, as each core works on one packet
  at a time. With more than one outstanding read it is also unsafe: two
  channels feeding one core with different algorithms stall, and with 3 or
  more reads reset the board. The driver puts SHA-1/SHA-2 on channel 0, AES
  on 1 and MD5 on 2, and leaves channel 3 idle: one channel per core, so a
  short AES packet waits behind at most one hash packet, not a queue of
  them.
- **Algorithm field.** The TX descriptor's CT field selects the algorithm,
  and the engine writes it back in the last RX descriptor: MD5 0, SHA-1 1,
  SHA-256 2, SHA-512 3, RSA-1024 4, RSA-2048 5, RSA-4096 6, AES-CTR 7,
  AES-CCM 8, AES-GCM 9. SHA-224 and SHA-384 use the CT of SHA-256 and
  SHA-512 with their own starting state. CM selects encryption or
  decryption. The driver does not use the RSA modes (see "Appendix: RSA").
- **Writeback.** The last RX descriptor of a packet comes back with OWN
  clear and: CM and CT as run, a verify bit (AEAD tag good), first and last
  descriptor flags, and LEN, the number of bytes written. For AEAD that is
  the text plus the 16-byte tag, in both directions.
- **Cost.** A request sent alone costs a round trip of about 10 to 15 µs
  whatever its length, so short requests are faster in software (see
  "Speed").

## What the engine needs from every packet

These hold always; breaking them gives wrong output or a stuck channel.

- **Output buffers start and end on an 8-byte bus word.** The engine writes
  whole bus words. An RX buffer that ends mid-word gets the rest of the word
  written past its end, and the output stream goes wrong after it. On this
  non-coherent SoC the driver aligns RX buffers to the cache line
  (`ARCH_DMA_MINALIGN`, 64 bytes), which also keeps cache maintenance from
  destroying neighbouring data. It maps memory for the engine to write only
  if every piece of it covers whole cache lines, in place too: unmapping
  invalidates every line a piece touches, and in a shared line that drops
  what another CPU wrote there meanwhile (seen with kTLS, whose records
  follow each other in a page). Anything else goes through a bounce buffer.
- **The alignment check uses DMA addresses, not CPU addresses.**
  `dma_map_sg()` may bounce a small unaligned buffer through swiotlb
  (`DMA_BOUNCE_UNALIGNED_KMALLOC`), which moves it to a different alignment.
- **Decryption output needs room for the tag.** The engine writes the tag
  after the plaintext on decryption too (see "Writeback"), so the output
  needs 16 more bytes than the text.
- **An AEAD tag must not start an RX descriptor.** When the text exactly
  fills a descriptor's buffers, the engine writes the tag past their end and
  ends the packet there. The driver keeps the tag from starting any RX
  buffer: its tail buffer always takes the last byte of text, and the whole
  block it is in, with the tag, and a bounce buffer split into several RX
  buffers is split so that the tag shares one with text.
- **AEAD tags are 16 bytes.** The engine writes and checks only full-size
  tags. A shorter tag is the first bytes of the full one (for CCM, B0 gives
  the length), so on encryption the driver keeps those. On decryption the
  engine's written tag is not the one to compare (the self-tests fail with
  it), so with a shorter tag the engine only decrypts, in CTR mode, through
  the kernel's `gcm_base()` or `ccm_base()` template, which computes the tag
  in software (suggested by Qingfang Deng; `tag_split=0` in debug builds
  runs it all in software).
- **Associated data is padded with zeroes to whole blocks.** For CCM it is
  preceded by its two-byte length. The driver writes only that two-byte form
  of the length, which ends at 0xfeff as per RFC 3610 (0xff00 and up mark
  the longer forms), so CCM associated data of 0xff00 bytes or more goes to
  software.
- **CTR input is padded with zeroes to whole blocks.** A CTR packet's length
  field counts whole blocks. If its input stops at the end of the text, the
  engine sometimes misbehaves (see "Short CTR input"). With the padding, the
  engine reports the padded length as the output length.
- **An RX buffer must be under 16 KiB.** The RX descriptor has 16 bits for
  each buffer's length, but the engine reads only the low 14. The driver
  splits output into buffers of at most 16 KiB less one cache line.
- **A TX buffer may be up to 8191 bytes,** all its 13-bit length field. The
  driver splits input into pieces of at most 4 KiB, the page size, as larger
  ones would save little.
- **AES output must be under 64 KiB.** The packet length field has 20 bits,
  but the AES core counts its output, the text and any tag, in 16. Longer
  AES requests go to software; an IP packet is never longer.
- **Hash packets of up to 64 KiB work.** Whether longer ones do is not
  known; the driver hashes longer requests as several packets of at most 64
  KiB.
- **Hash state.** The engine reads and writes the hash state in its own
  layout. The SHA-1 state sits 4 bytes into an 8-byte aligned buffer. The
  driver adds the final padding itself, so the engine only ever sees whole
  blocks.

## DMA bus

- **The register.** `SYSBUS_MODE` holds the limits on outstanding writes (bits
  27:24) and reads (bits 19:16), 4 bits each, so at most 15: the vendor
  header gives them 6 bits, but the register keeps nothing above. Below them
  are the burst lengths allowed: 4 to 256 beats (bits 1 to 7) and
  undefined-length bursts (bit 0). Bit 12, address-aligned beats (AAL), is
  kept too, but changed nothing seen.
- **One outstanding write.** With more, the engine loses or garbles its
  writebacks (lost GCM tags, results that do not match their requests) and
  stalls, even with one kind of request on one channel.
- **One outstanding read.** More reads let different cores run at once and
  make every hash but SHA-256 faster (see "Appendix: Evidence"), but they
  break the engine too: hashes come back wrong with no error, channels stall
  with their reads stuck, and with 3 or more reads, two channels feeding one
  core with different algorithms reset the board. The driver never feeds one
  core from two channels, but the other faults need no such load.
- **Bursts.** 16-beat and longer bursts gain nothing. Undefined-length
  bursts make mid-sized AES up to 11% faster, and they turn most CCM
  encryption aborts into wrong output with no error (see "CCM encryption");
  the driver never sends CCM encryption to the engine's CCM mode.
- **The driver's setting.** `0x01010007`: one outstanding write and read,
  and 4-beat, 8-beat and undefined-length bursts. The vendor's setting
  (`0x01010006`) is the same without undefined-length bursts.
- **Reset only with the bus idle.** Resetting the engine while its DMA has a
  bus read or write outstanding can hang the SoC. Stopping the channels is
  not enough: the driver waits for the bus-busy bits (bits 1:0 of the first
  global DMA debug register) to clear.

## Faults

Each entry gives what happens, how often, what it looks like and what the
driver does. "Stress test" means many requests in flight on all channels at
once. That is far heavier than normal use, but it makes rare faults show up
in minutes. The faults were found at the vendor's bus setting (`0x01010006`,
see "DMA bus"), except the board resets, which need other bus settings.
"Reproducing faults" in "Appendix: Evidence" gives the parameters that bring
out each one.

### How faults look

The driver catches faults by the writeback, by the channel registers, and by
its packet check, which compares every RX writeback with its request: the
first and last descriptor flags and, for AES, the length and CT.

| Form | Writeback | Registers | Caught by |
|---|---|---|---|
| Abort | last RX descriptor has only the first-descriptor flag, length 0; the output in the next request's descriptor, or TX descriptors still owned by the engine | | packet check, or the watchdog's check for a completion without an interrupt |
| Stall | none | channel status `0x184` or `0x104`, debug `..51` or `..50` | watchdog (5 s) |
| All-channel stall | none, on every channel | AES channel debug `0x002000..` | watchdog (5 s) |
| Wrong mode | right length, wrong CT | | packet check |
| Missing tag | CT right, verify bit set, length 16 short | | packet check |
| Wrong last block | all right | | **nothing**: the CTR and CCM padding prevents it |
| Wrong output | all right | | **nothing**: only CCM encryption with undefined-length bursts, which the driver never sends to the engine's CCM mode |
| Reboot | none | none: the console stops | **nothing**: the driver avoids the loads that cause it |

On any of these it catches, the driver resets the whole engine. Resetting
a channel's registers does not reset its DMA pointers, and one stuck packet
can hold up all the channels. First it starts nothing new and lets the other
channels finish what they have: for up to 20 ms, as long as one of them
completes a request every 2 ms. After the reset, it sends the requests still
on the engine again, in order, unless the engine may have written their
input: an in-place request with its output going straight to the destination
fails with `-EIO`, since an abort writes into the next request's buffers. A
hash request gets back the state its packet started from, which the engine
writes over. A request is sent again at most twice.

The packet check is what turns a GCM packet run as CTR, or a decryption with
a missing tag, into an error. Without it, the first would return wrong text
with no tag check, and the second would leave the engine to reject genuine
packets.

### GCM and CCM text of 1 to 8 bytes

- **What:** the channel stalls with no writeback, every time, for GCM and
  CCM, encryption and decryption. Nine to 63 bytes work.
- **Seen as:** a stall.
- **Driver:** such requests always go to software. The vendor driver has the
  same limit ("hw minimum acceptable ptext len", 9 bytes).

### GCM decryption of 161 to 168 bytes of text

- **What:** a decryption of ten whole blocks plus 1 to 8 bytes sometimes ends
  without its tag in the output. The length the engine reports is the text
  alone, though the tag checked out. Its text is right, but the engine is
  left in a bad state until it is reset:
  - the following decryptions fail their tag check although they are
    genuine;
  - a following CTR packet ran as GCM.
- **When:** only with the other channels busy (hashes) and several AES
  packets queued.
  - Hashes alongside, decryptions at 161 bytes only: about every 30 seconds.
  - The same with one request in flight per stream, GCM alone, or
    encryption: never seen.
  - In the normal mixed stress test: up to a few times an hour.
  - 160 and 169 to 400 bytes, and 64 to 159 bytes: clean.
  - At the driver's bus setting too: six in 10 minutes of decryptions at 161
    bytes with everything on the engine, each caught by the length check,
    never wrong output.
- **Seen as:** a missing tag.
- **Guess at the cause:** the output, eleven blocks plus 1 to 8 bytes,
  exactly fills some internal buffer when the tag is due. If the output DMA
  is held up by other bus traffic at that moment, the tag is lost and the
  engine's count goes wrong.
- **Driver:** these decryptions go to software. The length check stays, in
  case the window is wider than found.

### GCM encryption of 145 to 152 bytes of text

- **What:** every channel stops at once with all its packets in flight and
  nothing written back. The stuck packet on the AES channel is a GCM
  encryption of nine whole blocks plus 1 to 8 bytes, and the AES channel's
  debug register has bit 21 set (`0x002000..`). The other channels show
  their normal waiting state, so the AES channel seems to hold up the
  shared DMA block.
- **When:** only with the other channels busy.
  - In the full mixed stress test: about once every one to three hours.
    All four stalls in a 7.6-hour run were at 150 or 152 bytes.
  - All lengths 145 to 152, everything on the engine: about once per
    6 million GCM requests, a stall every few minutes.
  - 137 to 144 and 153 to 160 bytes: clean, about 15 million GCM requests
    each.
  - At the driver's bus setting too: three stalls in 10 minutes of 145 to
    152 bytes with everything on the engine, against four at the vendor's,
    and still a stall, never wrong output.
  - It does not come from mode changes: with AES modes kept apart on the
    channel, the stalls came as often.
  - With two or more outstanding bus reads and writes, a stall of the same
    look comes every few seconds, and there it hits GCM encryptions of any
    length from 278 bytes to 8 KiB (36 of 36 stuck packets were GCM
    encryptions). Siflower says requests over 1 KiB are more likely to hang
    (see "The vendor driver").
- **Seen as:** an all-channel stall.
- **Guess at the cause:** the output of such an encryption, its text and
  tag, is 161 to 168 bytes, the text length of the decryption fault above.
- **Driver:** these encryptions go to software. The watchdog still catches
  a stall, after 5 seconds, and resets the engine.

The three faults above share a shape: a last partial block of 1 to 8 bytes,
one bus word. With no whole blocks before it, it fails every time; with
nine (encryption) or ten (decryption), now and then under load.

### Short CTR input

- **What:** without the input padding, a CTR packet ending in a partial block
  sometimes has that block encrypted as zeroes in place of the last bytes of
  text: decrypting the output gave zeroes there. The late bytes then seem to
  land at the start of the next packet, which:
  - aborts;
  - or runs in the wrong mode. A GCM decryption run as CTR returns wrong text
    and skips the tag check, and the length it reports is still right.
- **When:** short CTR packets just past a block boundary (130 to 151 bytes in
  the faults seen), with the other channels busy. In the mixed stress test
  about every 15 minutes.
  - Putting CTR on a channel of its own made it every 20 seconds. That was
    before the padding; with it, AES on several channels has not been tried.
  - Keeping AES modes apart on the channel did not prevent it with hashes on
    the other channels, so the mode change itself is not the cause.
- **Seen as:** a wrong last block; or an abort or a wrong mode in the next
  packet.
- **Not stale data:** with the C908 DMA fix (see "CCM encryption") and no
  padding, it came twice in under 4 minutes of the mixed stress test (146
  and 152 bytes). In one, a decryption returned the bare keystream for its
  last 2 bytes: the engine took them as zeroes, not as old memory.
- **Driver:** pads CTR input to whole blocks with zeroes. Over 100 million
  requests of the same mix then ran clean, at the same speed.

### CCM encryption

- **What:** unpadded, the engine sometimes stops reading the plaintext
  partway through and ends the packet without output, or, more often,
  stalls without writing anything back. Now and then an encryption comes
  back with its last partial block wrong and no error.
- **When:** in the self-tests, several times per 1000 fuzz iterations. In the
  stress test, CCM alone: about once per 6000 requests with 8 in flight, and
  once per 100,000 with one at a time. So it happens even with nothing else
  on the engine. CCM decryption has not shown it. With text of at most
  1 KiB, a wrong last partial block came about once per 70,000 requests,
  at text lengths from about 80 to 960 bytes, differing only in the bytes
  after the last whole block, like the short-CTR fault.
- **Padding:** padding the text with zeroes to whole blocks, as for CTR,
  ends the stalls and the wrong blocks: none in 156 million requests,
  against about 2,200 expected. The engine takes the text length from B0,
  so it reads the zeroes but writes and reports only the text and the tag.
- **What remains:** aborts, about once per 127,000 padded requests with 8 in
  flight (1,214 in an hour of 154 million), whatever the key size, AAD or
  length. The engine skips the packet's last RX descriptor: it closes it
  empty (first-descriptor flag only, length 0) and either writes the
  packet's whole output, tag and all, into the next request's descriptor, or
  stops with some of the packet's TX descriptors still unread. The second
  kind raises no interrupt. Either way the other channels seem to stop too:
  with every algorithm running, the hash channels still had requests in
  flight 20 ms after an abort.
- **Bus setting:** these figures are for the vendor's bus setting. The
  bursts allowed do not change how often the event comes, only how it shows.
  With fixed-length bursts only it is an abort; with undefined-length
  bursts, alone or added, it is mostly an encryption wrong from its first
  byte, with the right length and no error, which nothing can catch. In 2
  minutes of CCM alone each, every encryption checked, about 2.6 million
  requests a run:
  - 4-beat bursts only: 14 aborts, none wrong; 8-beat only: 18; 16-beat
    only: 21; 4 and 8 (the vendor's): 20.
  - Undefined-length only: 1 abort and 20 wrong; with 4 and 8 too (the
    driver's): 3 aborts and 23 wrong.
  - Aligning the buffers does not help: at the driver's setting, with every
    piece the engine reads 64-byte aligned (`src_align=2`), 25 failures and
    1 abort in 3.98 million requests; with every piece aligned, output too
    (`aligned=1`), 62 failures and 7 aborts in 8.52 million, about the same
    rate as unaligned.
  - Waiting for the CPU's cache cleaning to reach memory does not help
    either. The C908 needs `th.sync.s` after a cache clean, or a device can
    read old data (about 1 in 140,000 Ethernet packets); with that fixed,
    CCM encryption failed as often: at the vendor's setting, 76 aborts in
    11.4 million requests (one per 150,000), and also 5 encryptions wrong
    with no error, which only failed decryptions showed; at the driver's, 4
    wrong and 1 abort in 565,000. Mateusz Trzesiński compared the same
    kernel with and without the fix and found no difference either.
- **Seen as:** an abort; with undefined-length bursts, mostly a wrong
  result with nothing to see.
- **Driver:** CCM encryption never goes to the engine's CCM mode. Its CTR
  half runs on the engine through the kernel's `ccm_base()` template, which
  does the CBC-MAC in software (`ccm_split=0` in debug builds runs it all in
  software). Debug builds can also send it to the engine whole
  (`ccm_encrypt`), padded, and then send the requests that an abort catches
  again; that is only safe at the vendor's bus setting.

### Board resets and freezes

- **What:** the whole SoC stops. Either the board resets itself at once,
  with nothing on the console (no oops, no panic, no watchdog wait), or it
  freezes until the watchdog reboots it 30 seconds later.
- **When:**
  - Resets: with 3 or more outstanding DMA reads, when two channels feed one
    core with different algorithms (SHA-256 with SHA-1 or SHA-512, CTR with
    GCM), within seconds, every time (see "DMA bus").
  - Freeze: resetting the engine while a bus transfer was still outstanding,
    once in about 300 forced resets under the stress test.
  - Resets: with CCM encryption on the engine (`ccm_encrypt`) at the
    driver's setting, five times in about 45 million requests, after 30
    seconds to 6 minutes, with and without the C908 DMA fix (see "CCM
    encryption"). None in hundreds of millions at the vendor's setting,
    including the same short-message test for 10 minutes (25.6 million).
- **Seen as:** a reboot.
- **Guess at the cause:** a bus transaction that never completes, or goes
  astray, and hangs the SoC's interconnect.
- **Driver:** keeps one outstanding read and write and one channel per core,
  never sends CCM encryption to the engine's CCM mode, and waits for the bus
  to go idle before resetting the engine. Nothing could catch these faults
  once they start.

## Speed

- **Large requests:** about 210 MB/s for CTR and GCM, 138 MB/s for CCM
  decryption, 176 to 202 MB/s for the hashes one at a time, and 256 to 298
  MB/s for them with many in flight ("Structure" in "Appendix: Evidence").
  Software manages 13 to 41 MB/s, except MD5 (140 MB/s).
- **Real workloads** (TCP through the board as a router, Linux 6.18.67,
  measured by Mateusz Trzesiński, with one CPU core doing all the VPN work):
  IPsec with rfc4106 GCM at 206 to 234 Mbit/s against 62 to 77 in software,
  rfc3686 CTR with HMAC-SHA1 at 111 to 118 against 70 to 75, rfc4309 CCM at
  99 sending and 188 receiving against 61 and 68, strongSwan with GCM at 212
  to 273 against 69 to 77, OpenVPN DCO with GCM at 203 to 274 against 72 to
  91, and kTLS with GCM at 718 to 765 against about 120. Results vary by 10
  to 20% from run to run. With 200-byte packets the engine does not help:
  about 25,000 packets a second either way. Under an rfc4309 flood of
  200-byte packets from four simple UDP senders (Linux 6.18.68; with iperf3
  as above, software gets 24 to 25 thousand), the receiver accepted 28 to 31
  thousand a second with software, 17 to 18 with the driver refusing packets
  while the engine's queue is full (the default), and 18 to 25 when they run
  in software instead (`sw_overflow`): the board then sends 25 to 31, but
  those overtake the queued ones by up to several thousand packets, and a
  replay window of 128 drops the late ones. No packet was corrupt.
- **Per request:** a hash sent alone takes about 10.2 µs (any hash, short
  messages) from the CPU taking the engine's interrupts, all on CPU 0 by
  default, and about 5 µs more from another CPU, which has to be woken:
  SHA-256 at 1 KiB, 13.6 µs against 18.8. With 8 in flight, a short AES
  request costs about 5.8 µs, and 10 to 15% more when tcrypt shares the
  interrupts' CPU.
- **Short CTR:** the engine does 16-byte CTR at 60% of its 64-byte rate
  (138,000 against 232,000 a second). Not explained; software takes these.
- **Software is faster below** (where the two cross):
  - CTR: 128 bytes (they cross near 96; the margin is for requests sent one
    at a time);
  - GCM: 48 bytes of text (near 37);
  - CCM decryption: 32 bytes of text (near 25; software 6% faster at 16
    bytes, the engine 49% at 64; software CCM is slower than software GCM);
  - SHA-1 and SHA-2: 512 bytes (between 330 and 690, with the two
    per-request times);
  - MD5: 4 KiB (between 3 and 4 KiB; software MD5 is quick).
- **CCM encryption** runs its CTR on the engine and the CBC-MAC in software
  ("CCM encryption"), from 128 bytes of text (they cross near 120; the split
  is 35% slower at 16 bytes and 13% at 64): 1.3 times the speed of
  all-software at 256 bytes, 1.7 at 1420 and 1.9 at 8 KiB (25 MB/s against
  13). The CBC-MAC then limits it; CCM decryption on the engine is still 5.5
  times faster at 8 KiB. When the engine's queue is full, a caller that
  cannot wait gets -ENOSPC as for the other modes, before any CBC-MAC is
  done.
- **Output layout:** output of 128 bytes or more that is not a whole number
  of 64-byte pieces goes straight to the destination up to its last partial
  block, and that block through a small tail buffer. Shorter output is faster
  bounced whole.

The driver comments give the measurements behind each limit. The debug
parameter `sw_faster=0` sends these requests to the engine too, to check the
limits. It does not override the "engine cannot" cases above.

## The vendor driver

The vendor driver is an out-of-tree OpenWrt package, `sf_crypto`, in two
places:

- Banana Pi's OpenWrt BSP for the board, as
  `package/kernel/siflower/sf_crypto`, off by default in the BSP's board
  configurations:
  <https://github.com/BPI-SINOVOIP/BPI-RV2-SF21H8898-OPENWRT-BSP>
- Siflower's own SDK for the SoC, as
  `Openwrt-master/package/kernel/siflower/sf_crypto`, a later copy of the
  same driver:
  <https://github.com/Siflower/Siflower_h8898_sw2500_sdk>

The driver's hash support is a separate package option, off by default. Its
help text says: "Due to hardware limitation, enabling this will limit AES to
single channel." Without the option, it sends each AES request to the channel
numbered after the CPU it runs on, spreading AES over all four channels.

The table below describes the BSP's copy.

| Finding | Vendor driver (BSP) |
|---|---|
| AEAD text of 1 to 8 bytes stalls | **Handled:** software below 9 bytes ("hw minimum acceptable ptext len") |
| Short requests are faster in software | 128-byte limit for CTR, GCM and CCM, only when `CONFIG_CRYPTO_MANAGER_DISABLE_TESTS` is set (the older kernels' name for self-tests off); no limit for hashes |
| AEAD tags are 16 bytes | **Handled:** shorter tags are computed in software, with the engine decrypting in CTR mode |
| Output buffers aligned | Bounces output it finds unaligned; its comment states the rules (8-byte start and end, `ARCH_DMA_MINALIGN` on non-coherent systems). It checks CPU addresses, not DMA addresses, so it misses output that swiotlb moved |
| Decryption writes the tag after the text | **Not handled:** it maps the destination directly when aligned, with no room for the tag |
| CTR output is padded to whole blocks | **Handled** on the output side (its comment says so); the input is not padded, so it is **affected** by the short-CTR fault |
| All AES on one channel | Only with hash support on, by its own help text. Off (the default), AES goes over all four channels, which made the short-CTR fault (it does not pad CTR input) far more frequent here |
| CCM encryption fails | **Not handled:** sent to the engine |
| GCM decryption of 161 to 168 bytes | **Not handled** (161 is above its 128-byte limit) |
| GCM encryption of 145 to 152 bytes | **Not handled** (above its 128-byte limit); the stall needs a reboot there |
| Wrong mode or missing tag | **Not handled:** it trusts the writeback's CT to decide what kind of request completed, so a GCM packet reported as CTR would be completed as a CTR request; it checks only the last-descriptor flag |
| Stalls | **Not handled:** no watchdog and no reset; a stall needs a reboot |
| Channel numbers | SHA 0, AES 1, "RSA" 2, MD5 3 |
| DMA bus settings | `0x01010006`, without the undefined-length bursts used here |
| Reset | None, so the DMA-idle wait does not arise |

The SDK's copy (as of November 2026) differs from the BSP's in three places:
the DMA tail pointers written under the ring lock, a new teardown order on
removal (the CSR reset asserted before the APP reset), and a fix to the
SHA-512 length; nothing changes how the engine is used. In that repository's
issue 3, Siflower confirmed that AES requests longer than 1024 bytes may
fail to complete; that RX buffer addresses and lengths must be 8-byte
aligned; and that development of the crypto engine has stopped and the
driver is no longer maintained.

## Open questions

- **Why nine and ten blocks:** why GCM fails at nine (encryption) or ten
  (decryption) whole blocks plus 1 to 8 bytes and not at other counts.
- **CCM encryption:** what makes the engine skip a descriptor; it does so
  even with one request at a time, at every burst setting and alignment
  tried. Sending the caught requests again would make it fit for the engine
  only at the vendor's setting, where every event is an abort.
- **More outstanding reads:** why they return wrong SHA-1 hashes, why their
  stalls so often stop inside a buffer that crosses a 4 KiB boundary, and
  why two channels feeding one core with different algorithms reset the
  board.
- **Short CTR:** why the engine does 16-byte CTR at only 60% of its 64-byte
  rate.
- **AES over several channels:** whether, with CTR input padded, AES spread
  over several channels runs clean; before the padding it made the short-CTR
  fault far more frequent.

## Acknowledgements

Thanks to Mateusz Trzesiński, who tested the driver on a BPI-RV2 with real
workloads (IPsec, strongSwan, OpenVPN DCO and kTLS; the figures in "Speed"),
and found and fixed three driver bugs that the stress test did not reach:
output that shared cache lines with other data, an unbounded request queue,
and swiotlb running out on IPsec's associated data. Thanks also to Qingfang
Deng, who wrote Siflower's driver for the engine, suggested running the CTR
half of CCM encryption on the engine and asked for the real-workload
measurements.

## Appendix: Evidence

How the engine was tested and how to reproduce each fault, then the
measurements and runs behind the conclusions above, by section.

### Method

Everything here was learned from the vendor driver, from the kernel's
self-tests and tcrypt, from a small `AF_ALG` program for the size limits,
and from a stress test written for this driver (`sf_crypto_stress`): hours
of AES, GCM, CCM and hash requests at once, every result checked. All of it
ran on a Banana Pi BPI-RV2 (SF21H8898) with Linux 6.18, and the rates and
speeds in this file come from that board. The stress test, the RSA probe
("Appendix: RSA") and the `AF_ALG` program are not part of the tree. They
are attached to the OpenWrt pull request that added the driver: a patch on
top of it, and the program's source.

### Reproducing faults

Each fault is reproduced by loading the driver (`sf_crypto`, built with
`CONFIG_CRYPTO_DEV_SIFLOWER_DEBUG`) with some of its debug parameters, then
the stress test (`sf_crypto_stress`, from the patch attached to the pull
request) with some of its own:

```sh
rmmod sf_crypto; insmod sf_crypto.ko sysbus_mode=0x01010006 <driver parameters>
insmod sf_crypto_stress.ko <stress test parameters>
```

The faults were found at the vendor's bus setting, `sysbus_mode=0x01010006`
as above, except where the table gives another.

| Fault | Driver parameters | Stress test parameters | Expect |
|---|---|---|---|
| AEAD 1 to 8 bytes | none: the driver always keeps these in software | | |
| GCM decryption 161 to 168 | `sw_faster=0 gcm_window=1` | `streams=0x1ff min_len=161 max_len=161` | a missing tag every 30 seconds or so |
| GCM encryption 145 to 152 | `sw_faster=0 gcm_window=1` | `streams=0x1ff min_len=145 max_len=152` | an all-channel stall every few minutes |
| CCM encryption | `ccm_encrypt=1 replay=0` | `streams=0x4 eio_ok=1` | an abort every few seconds |
| Short CTR input | `ctr_pad=0` | `streams=0x1ff`, for an hour | a wrong last block, or a wrong mode or abort in the next packet |
| CCM encryption, wrong output | `sysbus_mode=0x01010007 ccm_encrypt=1` | `streams=0x4 max_len=1024 verify_sw=1 eio_ok=1` | a wrong encryption every few seconds |
| Two outstanding reads | `sysbus_mode=0x01020007` | `streams=0x1ff eio_ok=1` | a wrong SHA-1 hash within a minute |
| Board reset | `sysbus_mode=0x01030007 sha1_chan=3` | `streams=0x28 same_data=1 min_len=8192 max_len=8192` | the board resets within seconds |

### Structure

- **Cores.** With 8 KiB messages, 32 requests in flight and the CPUs at
  least 61% idle:
  - With one outstanding read, any two or three algorithms side by side
    split the engine's time: their rates, as shares of their rates alone,
    added up to 98 to 106%. On channels 0, 1 and 2 they took turns packet by
    packet (CTR with MD5: 119.8 and 119.3 MB/s). Alone, SHA-1 and MD5 ran at
    288 to 298 MB/s, SHA-512 at 284 to 286, SHA-256 at 256, CTR at 203 and
    GCM at 193.
  - With two reads, AES with SHA-256 reached 171 to 176% (CTR 90% and
    SHA-256 86%), AES with MD5 141 to 145%, SHA-256 with MD5 158%, and CTR
    with SHA-256 and MD5 154%. Alone, SHA-1 ran at 374 MB/s, SHA-512 at 379
    and MD5 at 429, but SHA-256 (255), CTR (212) and GCM (206) hardly
    changed. SHA-1, SHA-256 and SHA-512 on channels 0 and 3 still split
    their time (100 to 101%): they share a core. Fifteen reads gave the same
    rates alone, and SHA-256 with MD5 their full rates, 200%.
  - Spreading CTR or GCM over channels 1 and 2, or 1 to 3, ran at 97 to 103%
    of their rate on one channel, with one read or two: there is one AES
    core.

### What the engine needs from every packet

- **Tag placement.** Before the driver kept the tag from starting a buffer,
  GCM and CCM of 32,640 and 65,280 bytes of text, which filled one and two
  descriptors of two 16,320-byte buffers exactly, failed every time: the
  engine closed a descriptor empty or put the whole length in one, and set
  the decryption bit in an encryption's writeback. 16,320 and 48,960 bytes,
  which end mid-descriptor, came back right.
- **RX buffer size.** Through `AF_ALG`, AEAD messages of 16,304 bytes came
  back right and messages of 16,305 bytes failed every time: their output
  with the tag, rounded up to the cache line, grows from 16,320 bytes
  (`0x3fc0`) to 16,384 (`0x4000`, 0 in 14 bits). Neither the stress test
  (9000 bytes at most) nor tcrypt (8 KiB) has buffers that large.
- **TX buffer size.** Pieces of up to 8191 bytes (`tx_max=8191`) ran 10
  minutes of the stress test clean (14.3 million requests), then an hour
  with every request over 4 KiB and half an hour more with aligned buffers:
  131.6 million requests, 90.2 million pieces over 4096 bytes, no failure
  and no reset.
- **AES output size.** Through `AF_ALG`, CTR of 65,520 bytes and GCM and CCM
  of 65,504 bytes of text came back right, and 16 bytes more (65,536 bytes
  of output) failed every time, whatever the associated data: an AEAD packet
  with 64 bytes of it and 65,504 of text, 65,568 bytes in all, was fine.
- **Hash packet size.** `AF_ALG` hands a hash to the driver in pieces of at
  most 16 pages, so hashes of 192 KiB through it, which came back right,
  were packets of 64 KiB.

### DMA bus

- **Writes.**
  - With 15 outstanding reads and writes (`0x1f1f0006` or `0x1f1f000f`,
    which the register keeps as `0x0f0f…`), the stress test with CTR padding
    stalled all channels every few seconds, lost GCM decryption tags at all
    lengths, and returned wrong SHA-1 hashes with no error, the first of
    them 1.5 seconds into a run, before any reset.
  - Two of each (`0x02020006`) were nearly as bad: 15 all-channel stalls and
    24 lost GCM tags in 3 minutes. GCM alone, on one channel, still stalled
    twice and got 8 writebacks that did not match their requests in 5
    minutes, while SHA-1 alone, every hash checked, ran clean (2 million
    requests in 5 minutes).
  - With one outstanding write, GCM alone ran clean with 2 outstanding reads
    (`0x01020006`, 4.4 million requests) and with 15 (`0x011f0006`, kept as
    `0x010f0006`: 4.9 million in 5 minutes), but with 2 writes and 1 read
    (`0x02010006`) a writeback failed to match its request within 20
    seconds.
- **Reads.**
  - In the full stress test with two reads (`0x01020007`), run for 9
    minutes, SHA-1 hashes came back wrong with no error 12 times, the first
    29 seconds in; no other algorithm failed. Each time channel 0 stopped at
    the same moment, its reads stuck, and the driver reset the engine when
    the 5 seconds without progress ran out. Once more, channels 0, 1 and 2
    all stopped with no wrong hash before. Without SHA-1, the same mix ran
    16 minutes clean, then channels 0, 1 and 2 all stopped at once, the
    reads stuck in a CTR input buffer that crossed a 4 KiB boundary, and the
    bus still busy 1 ms into the reset. With address-aligned beats as well
    (`0x01021007`), SHA-1 failed three times in the first minute, each with
    its stall.
  - Not stale data from the CPU either: with `th.sync.s` after each cache
    clean (see "CCM encryption"), two reads gave 19 wrong SHA-1 hashes in 10
    minutes of the full stress test, each followed by its stall, and no
    other failure.
  - With 3 or 15 reads (`0x01030007`, `0x010f0007`), SHA-256 on channel 0
    with SHA-1 or SHA-512 on channel 3 reset the board within seconds, each
    time, with no message, and CTR with GCM, both spread over channels 1 and
    2, within 10 seconds. One core fed from two channels with one algorithm
    (CTR over channels 1 and 2), and different cores on channels 2 and 3,
    ran clean. With two reads, SHA-256 on channel 0 with SHA-512 on channel
    3 stalled both channels within a second instead.
- **Bursts.**
  - Allowing 16-beat bursts (`0x0101000e`) or undefined-length bursts
    (`0x01010007`) alone ran clean for 10 minutes each (`0x01010007` later
    for 10 hours twice, the second time with the driver as submitted: 1.07
    and 1.09 billion requests, no failure and no reset) and passed 100
    rounds of the self-test fuzzing. Both together (`0x0101000f`) failed the
    fuzzing once, in round 41, before the CTR padding: a CTR decryption of
    152 bytes and the GCM decryption right after it came back wrong, which
    looks like the short-CTR fault; not retested since, as it is no faster
    than undefined-length bursts alone.
  - With two reads, every burst length (`0x010200ff`) gave the same rates as
    the driver's bursts, within 2 to 3%, and with 15 reads (`0x011f00ff`)
    GCM alone stalled once in 7 minutes, its reads stuck inside an input
    buffer that crossed a 4 KiB boundary.
  - In tcrypt (the engine at every size), undefined-length bursts made AES 5
    to 11% faster at some sizes from 256 to 1420 bytes and 1 to 3% at 4 and
    8 KiB, CTR of 128 bytes 6 to 8% slower, and everything else, CCM
    decryptions of 16 to 64 bytes and the hashes included, the same within
    3%; one run each, so small differences are noise. An earlier run (tcrypt
    on the CPU taking the interrupts) found CCM decryptions of 16 to 64
    bytes 8 to 11% slower, which this one did not repeat. 16-beat bursts,
    alone or added, made no difference.
- **Resets.** With a reset forced every 2 seconds under the full stress test
  (debugfs `reset`), the board froze after about 300 resets and the watchdog
  rebooted it. About half the resets found the bus still busy after the
  channels had stopped, for another 10 to 100 µs. Waiting for the bits to
  clear first, 900 resets ran clean.

### Speed

Measured with tcrypt (this driver at its own bus setting) on a kernel
without self-tests, tcrypt on CPU 1 and the engine's interrupts on CPU 0, as
most callers would run: 8 requests in flight for AES, one at a time for
hashes. Thousands of operations a second, engine against software, 128-bit
keys:

| | 16 B | 64 B | 256 B | 1420 B | 4 KiB | 8 KiB |
|---|---|---|---|---|---|---|
| CTR | 138 / 1196 | 232 / 381 | 250 / 102 | 121 / 18.6 | 51.4 / 6.5 | |
| GCM | 183 / 229 | 168 / 138 | 175 / 52.9 | 115 / 11.3 | 47.7 / 4.1 | 25.8 / 2.1 |
| CCM decryption | 168 / 178 | 161 / 108 | 171 / 42.0 | 78.6 / 8.9 | 31.9 / 3.2 | 16.8 / 1.6 |
| SHA-256 digest | 65.6 / 481 | 65.8 / 260 | 63.4 / 110 | | 32.9 / 8.8 | 21.5 / 4.4 |
| MD5 digest | 66.5 / 1541 | 66.4 / 921 | 63.8 / 409 | | 36.4 / 33.9 | 24.7 / 17.1 |

GCM shows encryption; decryption ran within 4% of it at every size, on the
engine and in software. tcrypt's cipher test stops at 4 KiB, so CTR has no 8
KiB figure; its hash test uses powers of two only, so the hashes have no
1420-byte figure. The hashes cross between 256 bytes and 1 KiB (SHA-256 at 1
KiB: 53,300 against 33,400) and MD5 between 2 and 4 KiB (at 2 KiB: 47,300
against 66,300). The driver as shipped, with these limits, came within 3% of
the faster of the two from 128 bytes up. Below that, where software does the
work, going through the driver cost 4 to 7%, and up to 14% for the smallest
requests (16-byte CTR: 1,029,000 against 1,196,000; 16-byte MD5: 1,361,000
against 1,537,000).

## Appendix: RSA

We looked into the engine's RSA core only to complete this description,
though it is of no use to the driver's users. It turned out slower than
software for private-key operations, the ones that would matter, and not
safe against timing side channels. Neither driver uses it: the vendor
driver's header defines its CT codes and two buffer types, and nothing in
the vendor's code uses them. Everything else here was found with a probe
(`rsa_probe` in debugfs, from the stress-test patch), which sends one packet
laid out as asked and checks the output in software.

The core computes M^E mod N, "raw" RSA, but reads the exponent's bits in
reverse order (see the exponent paragraph below).

- **Packet.** Three TX buffers, in this order: N (type 2), E (type 1) and
  the message (payload, type 6). N and E may swap places, but the message
  must come last. The packet length is the message length. CT 4, 5 and 6
  select 1024, 2048 and 4096 bits, so 3072-bit keys are not supported.
- **Sizes.** Each buffer must be exactly the key size: 128, 256 or 512
  bytes. These stall the channel until a reset:
  - a shorter E or message;
  - a CT that does not match the buffer size;
  - any other packet length;
  - any other buffer type for N or the message.
- **Byte order.** Big-endian, with the settings the driver already uses for
  everything else: the descriptor's endianness bit and the global
  endianness register. Each switch swaps bytes within 64-bit words. The
  descriptor bit swaps the input, and the register swaps the output.
- **Output.** One RX buffer of the key size, big-endian. The writeback
  shows the CT, the verify bit set and LEN equal to the key size.
- **Channels.** All four channels work, at the same speed. The vendor
  driver names channel 2 "RSA", but nothing ties the core to it.
- **Message.** The core reduces it modulo N first, so M may be N or larger.
  M = N gives 0, and M = N + 1 gives 1.
- **Modulus.** N must be odd: an even N gives all zeros, as Montgomery
  multiplication would.

**The exponent is read backwards.** The core starts at E's lowest bit and
treats it as the top bit. So it computes M^rev(E) mod N, where rev(E) is
E's bits mirrored within its bit length. For example, E = 0x82 gives
M^0x41, and any power of two gives M. Exponents that read the same both
ways, such as 3 and 65537, give the expected result. A driver would mirror
E, or the private exponent d, before sending it. The exponent must be odd,
as RSA exponents always are, so that the mirror keeps its length.

**Timing.** For RSA-1024, an exponentiation takes about 80 µs, plus about
8.5 µs per bit of E (a squaring) and 8.5 µs per 1-bit (a multiply).
Doubling the key size makes each step four times slower.

| Key size | E = 65537 | Full-length private exponent |
|---|---|---|
| 1024 | 0.23 ms | 12.5 ms |
| 2048 | 0.40 ms | 50.7 ms |
| 4096 | 0.78 ms | 200.6 ms |

- **Not constant time.** At the same length, E = 0xffff took 311 µs and
  E = 0x8001 took 196 µs. For the seven full-length random exponents run,
  the time was 8.58 ms + 7.96 µs per 1-bit, within 11 µs. So the time
  gives a private key's count of 1-bits exactly.
  - Neither flag the descriptor has to spare changes this: not CM, and
    not TDES2 bit 30, which the vendor header calls `SC` and neither
    driver sets. With either or both, the two exponents still took 310 and
    195 µs, the results stayed right, and a random exponent with SC set
    fell on the same line.
- **Short moduli are slow.** An N shorter than the key size adds about
  9.6 ns × 2^(key bits) / N. That fits the core computing a Montgomery
  constant by repeated subtraction.
  - Nothing for a full-length N.
  - 0.75 ms for N two bytes short (1008 bits).
  - 206 ms for N three bytes short (1000 bits).
  - Four bytes short would pass the driver's 5-second stall timeout.

**Against the CPU.** OpenSSL 3.5 on one CPU core (`openssl speed`):

| Key size | Public op, CPU | Public op, engine | Private op, CPU | Private op, engine |
|---|---|---|---|---|
| 1024 | 0.11 ms | 0.23 ms | 2.5 ms | 12.5 ms |
| 2048 | 0.36 ms | 0.40 ms | 14.6 ms | 50.7 ms |
| 4096 | 1.30 ms | 0.78 ms | 90 ms | 201 ms |

- **Private operations are 2 to 5 times slower on the engine.** OpenSSL
  uses the CRT, two exponentiations at half the size, which is about a
  quarter of the work. The engine cannot do that. Half-size primes in
  full-size buffers would hit the short-modulus slowdown, and no CT has a
  smaller size.
- **Public operations are only faster at 4096 bits.** The engine's times
  are measured from submission to completion, so a driver would add its
  own overhead on top.

The core would be of little use here. In-kernel RSA users (module
signatures, keyrings, IMA) are rare and not speed-critical. Userspace TLS
does its own RSA, and mainline Linux gives userspace no way to reach a
kernel RSA driver (`AF_ALG` has no public-key support). Private keys would
also be hard to justify on an engine that is slower than the CPU and leaks
the key's 1-bit count through its timing.

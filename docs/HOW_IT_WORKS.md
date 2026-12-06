# How it works

This is the technical story: what the WCN3990 offers, what failed, what worked, and the rules learned the hard
way. Numbers are from one Xiaomi Mi 9 (`cepheus`, SM8150) with Wi-Fi firmware `WLAN.HL.3.0.c2-00350` and the
InfiniR 4.14.355 kernel. Addresses and values are specific to that combination.

## The problem

Analog FPV is FM video: roughly 6-8 MHz of RF bandwidth, constant envelope. Signal strength alone carries no
picture; you need the phase. Decoding it takes complex (I/Q) samples at about 20 MS/s or more, or at least a
frequency discriminator at 10+ MS/s. kepyur gets 20-40 MS/s of I/Q from an RTL8812BU/8822 because those chips
have a logic-analyser tap on their ADC and wifi-sdr runs a small program on the chip to ship the samples over USB.

The Mi 9's Wi-Fi is a Qualcomm WCN3990 (FastConnect 5900): 2x2 802.11ac, attached over the SoC bus (SNOC), with
its firmware running on a Hexagon DSP. Out of the box the host gets decoded 802.11 frames, RSSI and, at most,
spectral-scan FFT reports. No raw samples.

## Dead ends (briefly, they may save you time)

- **Spectral scan.** qcacld's spectral-scan vendor command (start 154 / stop 155) does work at driver level on
  this chip and delivers FFT reports (`nysv` header, `struct spectral_samp_msg`, 32-2048 bins). But it is
  one-shot per start and runs at hundreds to a few thousand reports per second: 100-1000x too slow for video.
  Good for finding a VTX, useless for the picture. It also became unreliable (`-EPERM`/`-ENOMEM`) depending on
  driver init order.
- **Firmware patching.** `wlanmdsp.mbn` is a stripped Hexagon ELF (Ghidra imports it; it keeps hundreds of
  function-name strings, which made the reverse engineering possible). The image has a Qualcomm MBN v6 hash
  segment: SHA-384 per segment plus an RSA-2048 signature and certificate chain. Changing even one unused byte
  stops the firmware from booting (`Root PD crashed`). Recomputing the hashes is easy, the signature is not:
  production secure boot. So no firmware changes; everything below runs the stock image.
- **Slope detection** (detune so FM becomes AM, read RSSI fast) was considered and never tried: no fast enough
  RSSI path.
- **Tracer modes of the debug-capture block** give state-trace records, not samples. The PAPRD capture mode
  (`CTL1 0x1241`) gave 384 bytes of `0x0badda1a` filler. `CTL1 0x41` with some settings resets the SoC.
- **40 MHz monitor mode** widens the captured band to at least ±18 MHz, but the re-trigger cycle breaks in it
  (about 10 MS/s with frequent run-outs). Not used.

## The route that worked: a kernel module

The InfiniR kernel loads unsigned modules (no `CONFIG_MODULE_SIG`, and its `load_module()` ignores vermagic and
modversions). That gives full kernel access to the Wi-Fi subsystem's memory, IOMMU and driver. `kmod/wcss`
provides:

- **Register access** to the WCSS window at 0x18800000. Only the copy-engine block (0x240000-0x24cfff) and
  shadow registers are safe from the application processor; reading MAC (0x25xxxx) or PHY (0x3xxxxx) registers
  directly resets the SoC (a PS_HOLD reset from the TrustZone, not a kernel panic; nothing in pstore).
- **A 32 MB DMA buffer** allocated on the icnss device, so it is inside the WLAN SMMU domain and the chip's bus
  masters can write it. The domain uses `fast_smmu_dma_ops`: only 0xa0000000-0xb0000000 is mapped, `map_sg` is
  unimplemented.
- **An alias ring**: a 64 MB coherent allocation whose page-table entries are re-pointed at a 16 MB ring inside
  the buffer (four times). A long linear DMA into the alias wraps through the ring.
- **An SMMU fault hook** that reports faults as handled (the transaction is terminated). Unhandled, the kernel
  would `BUG()`.
- **Raw WMI commands** through qcacld's own functions (found with kallsyms).

### Reaching the radio's registers without touching them

Two firmware facilities make it possible to configure PHY/MAC registers we may not access directly:

1. **Copy engine 7 (CE7)** is a host DMA engine. With the "high" address bits set to 0x10 it reaches physical
   DDR through the WCSS, including the firmware's MSA region at 0x8bc04000 (other DDR, modem memory or registers
   reset the SoC).
2. **Retention tables.** The firmware keeps (register, value) restore tables in MSA memory and replays them into
   the hardware (table 0 MAC, table 2 PHY, table 3 a second-chain PHY mirror at PA 0x8bc0a1c0). They can be read
   with the driver's athdiag path (`/proc/cld/athdiagpfs`, the `adr` helper) and written with CE7. An RX
   chain-mask change (WMI `pdev set_param` RX_CHAIN_MASK, alternating 1 and 3) makes the firmware replay table 3.

So: write our own (register, value) pairs over table 3 with CE7, send a chain-mask change, and the firmware writes
our values into the hardware for us.

### The capture block

The firmware strings name a PHY debug-to-memory engine (PHYDBG2AXI: `MAC_TRC_REG_PHYDBG2AXI_0..3` at
0x2500d4-0x2500e0, `BB_PHYDBG_CONTROL1..5` at 0x3405c8...). The firmware uses it for calibration captures.
Configured with `CONTROL1 = 0x1245`, an address in our alias, a length and the right source/mode bits
(`kmod/wcss/wstream.h`, `ws_inject`), it streams **raw baseband I/Q**:

- **Format**: 16-byte "beats", each two 64-bit words of three 20-bit fields. Fields alternate between a sample
  and a tag (AGC/state, changing now and then). A sample is I = bits 0-9, Q = bits 10-19, two's complement. A
  capture starts in either phase.
- **Rate**: 40.04 M beats/s = 120 MS/s complex, 640 MB/s, passband about ±10.8 MHz around the channel centre
  on a 20 MHz channel.
- **Verification**: before any VTX, an 802.11 long-training-field matched filter found hundreds of Wi-Fi
  preambles in a capture on a channel with an access point and none on an empty channel, with the correct
  spectrum orientation and packet frequency offsets of ±30-60 kHz. So it is the live antenna signal.

### Making it continuous

- One capture is limited by its AXI length (max 64 MB, ~101 ms).
- Replaying table 3 **restarts a running capture** at the ring start. A start after a capture has run to its end
  fails once, then works.
- The firmware saves live registers back into table 3 on each replay, so the table is re-injected before every
  trigger.
- The WMI call takes 25-85 ms, so the receiver triggers ~15 ms into each burst: bursts of ~65 ms, 99.7% duty.
  60 s, 889 restarts, no reset in the long test.
- **Reading the ring**: each 64 KB block (and each 1 KB piece of it) ends in a 16-byte sentinel written through
  an uncached view. A block is done when its sentinel is overwritten; a restart shows as block 0 being
  overwritten while waiting elsewhere. Data is read through a second, cacheable mapping after `dc civac`
  (7 GB/s versus 0.9 GB/s uncached). On a restart, the part of the interrupted block written so far is kept, so
  the true restart gap is about 4-7 µs.

## Sample loss and the time-base corrector

The capture loses samples **inside** bursts too: 5-140 samples (at 40 MS/s) at a time, always missing, never
extra, at repeatable times after each start and many in the first 3.5 ms. Most likely the debug FIFO overflows
while its bus writes stall.

- **Unpacking per 64-bit word.** Losing an odd number of 20-bit fields swaps sample and tag positions
  mid-block. The first unpacker decided the layout per 64 KB block and turned those stretches into garbage
  (white streaks, ~3 per field). `fpvrx` now reads each 64-bit word on its own by following the tag, so a lost
  field costs exactly that field.
- **Time-base corrector** (`rx/tbc.h`), between the FM discriminator and the video decoder. It follows a
  smoothed horizontal-sync grid (edge jitter ~0.2 samples rms). When syncs arrive early by r samples (1-320) and
  the next sync confirms it, it inserts r samples at the sharpest spike between the two syncs (the FM phase break
  where the cut happened), filled from two lines earlier (same picture, and in NTSC the same colour-subcarrier
  phase). Fractions of a sample are handled with an 8-tap fractional delay. Even 1.5 lost samples matter: 75 ns
  is about 100° of NTSC chroma phase, i.e. colour bands for several lines.
- Result on the live VTX: decoder re-phases dropped from 278 per 941 fields to about 1 per 4000. The measured line
  period moved from 63.539 µs (losses made lines look short) to the camera's real 63.554 µs.

## Decoding and display

- `fpvrx` sums the 120 MS/s stream in threes to 40 MS/s and shifts the VTX carrier to zero (the shift is known
  from the channel choice and refined from the signal's mean frequency while searching).
- **kepyur's FrontEnd** does the rest: FM discriminator, sync separation, PAL/NTSC detection, colour decoding.
- Threads: capture is SCHED_FIFO on one big core and busy-polls; demodulation and decoding run at nice -15.
  Making those SCHED_FIFO too starved the kernel's per-CPU workers that the re-trigger's WMI path needs, and the
  capture broke. The frame buffer uses a priority-inheritance mutex.
- Under thermal throttling (big cores at 1.5 GHz after hours) two things fell behind and were fixed: the TBC's
  `std::deque`s (now fixed rings) and a periodic carrier re-measurement (now only while searching).
- Pictures go out on TCP port 5800 as 32-line strips as soon as they are decoded. Receiver latency (sample in to
  strip out): 0.6 ms mean, under 2 ms max.
- The app (`app/`) uploads only the new rows into an OpenGL texture and draws with swap interval 0, so only the
  newest picture is queued. Android's composition then adds ~25 ms (next vsync plus one refresh), measured with
  `dumpsys SurfaceFlinger --latency`; an earlier Canvas version measured 40.7 ms.
- DVR: the same texture is drawn into a MediaCodec H.264 encoder surface (EGL_RECORDABLE config) and muxed to
  MP4 through MediaStore.

## Tuning

- The chip only tunes to Wi-Fi channel centres, in monitor mode with `iw dev wlan0 set freq`. FPV channels are
  reached by tuning to the nearest centre and shifting digitally; within ±6 MHz is fine, 7-8 MHz marginal,
  beyond that the signal leaves the ~±10.8 MHz capture band.
- The phone's regulatory domain is self-managed (`iw reg set` is ignored). With the country forced to GB
  (`cmd wifi force-country-code enabled GB`, only possible with Wi-Fi up in normal mode) the chip also accepts
  5500-5720 and 5845/5865 MHz. The firmware's table 3 is identical on every channel checked, so one restore
  table serves all.

## Safety rules

Learned from crashes; the receiver enforces them.

- **Never touch the WCSS registers while `wlan0` is down.** The subsystem is powered off and any access resets
  the SoC. The receiver only uses CE7 when `wlan0` has been up in monitor mode for at least 3 seconds.
- **Restore the firmware's table 3 before anything starts a vdev** (link down/up, channel change). Channel start
  runs a calibration that uses the same capture block; with our entries in the table it times out and the
  firmware asserts (it restarts itself, but the receiver has to recover).
- **Never set the channel the interface is already on.** `iw set freq` to the current channel fails with -110
  and once hung for 17 s.
- Link down/up re-creates the monitor vdev; only a channel set actually tunes.
- Never unmap IOVA the hardware may still use (stale entries fault, and that fault is fatal) and never flush the
  SMMU TLB without the subsystem's power vote (reset).
- Occasionally a CE7 write into MSA resets the SoC anyway; cause unknown.

## Porting notes

What would have to be re-checked on another phone or firmware:

- The kernel must load your module (or you build a kernel that does).
- The WCSS register window, copy-engine layout and the icnss device name (`kmod/wcss/wcss.c`).
- The MSA address of the retention table you inject into and its original contents (`ws_restore_table3`): dump
  it with `adr` on every channel you will use.
- The capture-block register addresses and the mode value (`0x1245`), and the beat format.
- That the RX chain-mask command still makes the firmware replay the table.
- Where register access resets the SoC. Expect resets while finding out.

Newer chips (Wi-Fi 6/7 generations) have different firmware, debug blocks and memory layouts; the approach may
transfer, the specifics will not.

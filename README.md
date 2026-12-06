# mi9-wifi-fpv

A rooted **Xiaomi Mi 9** receives **5.8 GHz analog FPV video with its own Wi-Fi chip** (Qualcomm WCN3990):
no USB dongle or extra hardware. A kernel module and the Wi-Fi firmware's own debug features stream raw radio
samples into memory. A receiver on the phone turns them into a picture, and a small Android app shows it full
screen, with channel selection and DVR.

It is the same idea as [kepyur](https://github.com/gilankpam/kepyur), which does it with an RTL8812BU USB adapter,
and it uses kepyur's analog video decoder. The difference is where the samples come from: here, the phone's
built-in Wi-Fi chip.

![Simulated NTSC colour bars decoded by the receiver](docs/images/sim_ntsc_bars.png)

*Simulated colour bars in the chip's capture format, decoded by `fpvrx`. Over the air it has been tested with
one real 25 mW VTX on 5740 MHz (NTSC camera, Betaflight OSD).*

![The app receiving a real 25 mW VTX on 5740 MHz](docs/images/app_live.png)

*Live: the app receiving a 25 mW VTX on 5740 MHz through the phone's own Wi-Fi chip (NTSC, Betaflight OSD; status line at the top, channel / DVR / Wi-Fi buttons on the right).*

## What it is not

Read this first; it saves disappointment.

- **Not rootless.** It needs root (KernelSU), a kernel that loads unsigned modules, and an unlocked bootloader.
  An Android app cannot reach the radio without root; there is no API for it.
- **Not portable as is.** It works on one phone model (Mi 9, `cepheus`) with one Wi-Fi firmware build and one
  kernel (versions below). Register addresses, the firmware table it patches and the memory layout are specific to
  that combination. Other WCN3990 phones (Snapdragon 845/855 era) are the only plausible ports, and each would need
  re-checking. Newer Qualcomm chips need the research redone from scratch.
- **Not digital FPV.** Analog NTSC/PAL only. HDZero, DJI, Walksnail and the like are not decoded.
- **Not a general-purpose SDR.** It captures about 21 MHz around a Wi-Fi channel centre, with short gaps the
  receiver repairs for video. No transmit.
- **Not every FPV channel.** The chip only tunes to Wi-Fi channel centres; the receiver shifts digitally from
  the nearest one (up to about ±8 MHz). See the channel table.
- **Not a better receiver than goggles.** The phone's internal Wi-Fi antennas only, single chain, tested on the
  bench at short range. Range and sensitivity are unknown.
- **Not stable in the "product" sense.** It relies on undocumented debug features. Mistakes can crash the Wi-Fi
  firmware (it restarts by itself) or reset the whole phone. The receiver avoids the cases found so far, but
  this is an experiment.

## How it works (short version)

Full details, including the dead ends, are in [docs/HOW_IT_WORKS.md](docs/HOW_IT_WORKS.md).

1. **No firmware patching.** The Wi-Fi firmware (`wlanmdsp.mbn`) is RSA-signed; any modified image fails to
   boot. Everything here works with the stock firmware.
2. **A kernel module (`kmod/wcss`)** allocates a DMA buffer inside the Wi-Fi subsystem's IOMMU domain, maps a
   64 MB "alias" that wraps four times through a 16 MB ring, and can send raw firmware (WMI) commands.
3. **The capture.** The firmware keeps tables of (register, value) pairs that it replays into the radio hardware.
   Using the chip's copy engine, the receiver overwrites one table with a configuration for the PHY debug-capture
   block (PHYDBG2AXI), pointed at our ring. A harmless firmware command (an RX chain-mask change) makes the
   firmware replay the table, and the capture block starts streaming raw I/Q: **120 MS/s complex, about ±10.8 MHz
   around the channel centre, 640 MB/s** into phone RAM.
4. **Continuous stream.** One capture runs for at most ~100 ms. The receiver re-triggers it every ~65 ms
   (re-injecting the table each time, because the firmware overwrites it), giving 99.7% duty. A sentinel in each
   64 KB block shows what has been written; data is read through a cached view after cache invalidation.
5. **Repairing the gaps.** The capture also drops a few to ~140 samples now and then inside a burst (likely a
   FIFO overflow). A time-base corrector (`rx/tbc.h`) follows the video's line-sync grid, spots each loss from how
   early the next sync arrives, and puts that many samples back where the line was cut. Even one lost sample
   matters, because it shifts NTSC colour.
6. **Decoding.** The 120 MS/s stream is summed down to 40 MS/s and fed to **kepyur's analog decoder** (FM
   discriminator, sync, PAL/NTSC detection, colour). Pictures go out over a local TCP socket in 32-line strips.
7. **Display.** The app draws the strips with OpenGL, keeping only the newest picture, and can record it with the
   phone's hardware H.264 encoder.

## Measured results

All on the bench, one 25 mW VTX on 5740 MHz at short range, NTSC camera.

| | |
|---|---|
| Lock | NTSC, colour on, 59.9 fields/s, line period 63.554 µs |
| Picture stability | ~1 decoder re-phase per 4000 fields (was 278 per 941 before the gap repair) |
| Colour (simulated 75% bars) | hue within 0.1° on all bars, saturation within ~9%; with capture gaps, 99% of lines within 3° |
| Receiver latency | 0.6 ms mean, under 2 ms max (sample in → picture strip handed to the app) |
| Display latency | ~25 ms (Android composition on the 60 Hz panel, measured with SurfaceFlinger) |
| DVR | H.264 MP4, 720×480, ~58 fps, 12 Mbit/s; receiver latency while recording 0.7-0.8 ms mean |
| CPU | about two cores: one big core busy-polls the capture; demodulation needs ~80% of a core at 1.5 GHz (thermally throttled) |
| Channel change | under 1 s to retune, picture back within ~1.5 s |

Not measured: range, sensitivity, behaviour with several VTXs nearby, long-term heat.

## Channels

Wi-Fi channel centres the chip tunes to (with the country set to GB, which the setup does): 5180-5320,
5500-5720 and 5745-5865 MHz in 20 MHz steps. "Good" means within 6 MHz of a centre, "marginal" 7-8 MHz.

| Status | Channels |
|---|---|
| Good | A1-A8, B3-B8, E1-E4, F1-F7, R1, R2, R4-R6, L7, L8 |
| Marginal | B2, L6 |
| Out of reach | B1, R3 (5732/5733 fall between 5720 and 5745), E5-E8, F8, R7, R8 (above 5865), L1-L5 |

Only 5740 MHz (F1) has been tested over the air. Exact-centre channels (e.g. A7 = 5745) are the best case.
The receiver only listens; the country setting just unlocks more channel centres for tuning.

## Requirements

- Xiaomi Mi 9 (`cepheus`, Snapdragon 855 / SM8150, WCN3990), unlocked bootloader.
- Tested software, exactly:
  - Android 16 custom ROM with kernel `4.14.355-openela-InfiniR_cepheus_v2.02_A16_KSUN`
    (InfiniR v2.02, KernelSU-Next v3.2.0-legacy, no module signing; its `load_module()` ignores vermagic and
    modversions),
  - Wi-Fi firmware `WLAN.HL.3.0.c2-00350` (`wlanmdsp.mbn`, 4,054,436 bytes), qcacld driver v5.2.022.11P.
  Check your firmware version with `cat /sys/kernel/wifi/wlan/fw/1/version` (expect `FW:3.0.0.2.350.0 ...`).
  A different firmware build very likely needs the table address and restore values re-checked
  (`kmod/wcss/wstream.h`, `adr` helper).
- KernelSU (Next) with root granted to the shell user (`com.android.shell`) and, later, to the app.
- A PC with adb and a POSIX shell (Linux, or Git Bash on Windows), plus for building: a Linux or WSL machine
  with clang/LLVM, `gcc-aarch64-linux-gnu`, `g++-aarch64-linux-gnu`, g++, git, and the Android SDK
  (build-tools 35, platform 35, JDK).

## Build

```sh
# kernel module + phone helpers (see kmod/README.md: needs the kernel source and the phone's /proc/config.gz)
adb shell "su -c 'zcat /proc/config.gz'" > kmod/kconfig
bash kmod/setup.sh                 # one time, ~30-40 min
NOVERS=1 bash kmod/build.sh wcss
kmod/wcss/build-tools.sh

# receiver (fetches kepyur at the tested commit)
rx/fetch-kepyur.sh
rx/build.sh all                    # rx/out/fpvrx (phone), rx/out/fpvrx_x86 + rx/out/simbeats (PC tools)

# viewer app
ANDROID_SDK=/path/to/android-sdk app/build.sh    # rx/out/mi9fpv.apk
```

## Use

From the PC, phone on adb:

```sh
tools/fpv start        # push everything, set the chip up (~30 s after a reboot), start the receiver, open the app
```

The first time, grant the **Mi9 FPV** app root in the KernelSU manager. After that the app is enough: opening it
starts the receiver (and the setup after a reboot) by itself.

In the app:

- **CH**: channel picker (bands A B E F R L; green reachable, amber marginal, grey out of reach). The choice is
  remembered across reboots.
- **REC**: DVR to `Movies/Mi9FPV` (shows in the gallery). `tools/fpv dvr` copies recordings to the PC.
- **Wi-Fi**: back to normal Wi-Fi (see below).
- Tap the picture to hide the status line.

Other PC commands: `tools/fpv stop | log | shot | ch F4 | ch 5800 | rec 2 | test | view | wifi` (see the top of
`tools/fpv`). `rec` saves 40 MS/s I/Q for offline decoding with `rx/out/fpvrx_x86 --file`.

The receiver serves pictures on TCP port 5800 on all interfaces (in monitor mode the phone is normally on no
network; keep that in mind if you change that).

### Normal Wi-Fi and FPV are exclusive

While receiving, the Wi-Fi chip is in monitor mode and normal Wi-Fi is off. The app's **Wi-Fi** button (or
`tools/fpv wifi`) stops the receiver, returns the chip to normal mode, re-enables Wi-Fi, and undoes the
FPV-only settings (forced country, keep-awake). Opening the app again switches back to FPV (~30 s).

### Testing without a VTX

```sh
rx/out/simbeats bars.beats 2 --ntsc --offset -5e6 --snr 25      # simulated VTX in the chip's format
rx/out/fpvrx_x86 --file bars.beats --fast --serve 0 --frames f.rgba 60
python3 tools/frames2png.py f.rgba frame 30                      # -> frame_030.png
python3 tools/barcheck.py f.rgba                                 # colour accuracy against the reference bars
```

## Safety, legal, warranty

- This modifies how your phone's Wi-Fi hardware runs, from a root shell and a kernel module. It can crash the
  Wi-Fi firmware, reboot the phone, and in the worst case leave Wi-Fi not starting until you undo changes. Use a
  phone you can afford to experiment on. Root and an unlocked bootloader also weaken the phone's security and
  can upset banking and other integrity-checking apps.
- The receiver only listens (monitor mode). Forcing the Wi-Fi country code changes which channels the chip may
  use; check what is allowed where you are, and note that normal Wi-Fi is switched back to the automatic country
  when you leave FPV mode.
- Receiving analog video is legal in most places; transmitting it (your VTX) has its own rules and licences.
- No warranty of any kind (GPL-2.0, sections 11-12).

Not affiliated with, endorsed by or supported by Xiaomi or Qualcomm. Product names are used only to describe
compatibility. No firmware or other vendor binaries are included in this repository.

## Credits

- **[kepyur](https://github.com/gilankpam/kepyur)** by gilankpam: the analog video decoder used here (FM
  discriminator, sync, PAL/NTSC, colour), the colour-bar test generator used by the simulator, and the idea of
  turning a Wi-Fi chip into an FPV receiver. kepyur builds on [wifi-sdr](https://github.com/snokvist/wifi-sdr)
  and its decoder includes work from [fpvDROID](https://github.com/Auburn/fpvDROID).
- Qualcomm's open-source **qcacld-3.0** WLAN driver: reading it is how the WMI commands, the athdiag path and
  the monitor-mode details were found.
- The InfiniR kernel for the Mi 9 and **KernelSU-Next**, which make loading a module possible.

## Licence

GPL-2.0-only (see [LICENSE](LICENSE)). `fpvrx` compiles in kepyur's GPL-2.0 decoder, and the kernel module is
GPL, so the project uses the same licence throughout.

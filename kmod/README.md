# kmod: the wcss kernel module and its helpers

`wcss.ko` gives user space (root) what the receiver needs from the WLAN subsystem (WCSS) of the SM8150:

- `pread`/`pwrite` of the WCSS register window at 0x18800000 (only the copy-engine registers
  0x240000-0x24cfff are safe from the application processor: other blocks reset the SoC, see
  [docs/HOW_IT_WORKS.md](../docs/HOW_IT_WORKS.md#safety-rules)),
- a 32 MB coherent DMA buffer allocated on the icnss device, so it lives in the WLAN SMMU domain and the chip's
  own bus masters can write into it,
- an "alias": a 64 MB IOVA range whose page-table entries point four times at a 16 MB ring in that buffer, so one
  long linear DMA wraps through a ring,
- an SMMU fault handler that terminates bad transactions instead of letting the kernel `BUG()`,
- raw WMI command send through qcacld (symbols found with kallsyms), used to make the firmware replay its
  register tables.

Interface details are in the comment at the top of `wcss/wcss.c`; `wcss/wstream.h` is the user-space side
the receiver uses.

## Target kernel

Built and tested only against `4.14.355-openela-InfiniR_cepheus_v2.02_A16_KSUN` (InfiniR v2.02 for the Mi 9,
KernelSU-Next, source: github.com/raystef66/kernel_xiaomi_cepheus, branch `16.0`, commit `6ad047b70`).
That kernel has `CONFIG_MODULES=y`, no module signing, and its `load_module()` ignores modversions and
vermagic (every module is force-loaded and the kernel tainted `F`/`O`). Nothing protects against an ABI
mismatch, so build against the exact source and config of the kernel you run.

## Build (Linux or WSL, Ubuntu 24.04)

```sh
# 1. the running kernel's config, from the phone (KernelSU root for the shell user)
adb shell "su -c 'zcat /proc/config.gz'" > kmod/kconfig
# 2. one time: packages, kernel source + KernelSU-Next, full kernel build for Module.symvers (~30-40 min)
bash kmod/setup.sh            # MI9K=~/mi9k by default (source in $MI9K/kernel, build in $MI9K/out)
# 3. the module (NOVERS=1 strips __versions; the kernel force-loads it anyway)
NOVERS=1 bash kmod/build.sh wcss
# 4. the static aarch64 helpers (cap, dmn, adr)
kmod/wcss/build-tools.sh
```

`LOCALVERSION=` (empty, set in `env.sh`) is required, otherwise the release string gets a `+` and the
vermagic differs. `bash setup.sh prepare` only runs `modules_prepare` (faster, no symbol CRCs).

## Helpers (run on the phone as root, pushed to /data/local/tmp by `tools/fpv`)

- `cap alloc SIZE | info | fill PAT | scan | dump | alias IOVA LEN RINGOFF RINGLEN | unalias`: buffer and alias
  management (`tools/setup.sh` runs `cap alloc 0x2000000` and `cap alias 0 0x4000000 0x1000000 0x1000000`).
- `dmn CMD ARGS...`: runs CMD fully detached (double fork, setsid), so the receiver survives the adb shell.
- `adr MEMTYPE OFFSET LEN OUTFILE`: reads firmware RAM through `/proc/cld/athdiagpfs` (read only). Memtype 1 is
  the MSA heap at PA 0x8bc04000; `adr 1 0x61c0 192 t3.bin` dumps retention table 3, which the receiver relies on.
  Useful when checking another firmware build.

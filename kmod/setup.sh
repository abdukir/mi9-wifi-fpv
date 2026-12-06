#!/bin/bash
# One-time setup (Linux / WSL, Ubuntu 24.04): toolchain packages, kernel source, configured
# + fully built kernel tree in $KOUT (needed for Module.symvers = real symbol CRCs).
#   bash setup.sh            # everything
#   bash setup.sh prepare    # only modules_prepare (no CRCs; modules then need force-load)
set -e
source "$(dirname "${BASH_SOURCE[0]}")/env.sh"

if ! command -v clang >/dev/null || ! command -v arm-linux-gnueabi-gcc >/dev/null; then
  sudo DEBIAN_FRONTEND=noninteractive apt-get install -y \
    clang lld llvm flex bison bc cpio kmod libssl-dev libelf-dev build-essential \
    gcc-aarch64-linux-gnu gcc-arm-linux-gnueabi
fi

mkdir -p "$MI9K"
if [ ! -d "$KSRC/.git" ]; then
  git clone --depth 1 -b 16.0 https://github.com/raystef66/kernel_xiaomi_cepheus.git "$KSRC"
fi
# KernelSU-Next is a gitlink without a .gitmodules entry -> fetch the pinned commit by hand.
if [ ! -f "$KSRC/KernelSU-Next/kernel/Kconfig" ]; then
  KSU_SHA=$(git -C "$KSRC" ls-tree HEAD KernelSU-Next | awk '{print $3}')   # 00cb93e0bc8b...
  rm -rf "$KSRC/KernelSU-Next"; mkdir -p "$KSRC/KernelSU-Next"
  git -C "$KSRC/KernelSU-Next" init -q
  git -C "$KSRC/KernelSU-Next" fetch -q --depth 1 https://github.com/KernelSU-Next/KernelSU-Next.git "$KSU_SHA"
  git -C "$KSRC/KernelSU-Next" checkout -q FETCH_HEAD
fi

mkdir -p "$KOUT"
cp "$KCONFIG_SRC" "$KOUT/.config"
"${KMAKE[@]}" olddefconfig
echo "kernelrelease: $("${KMAKE[@]}" -s kernelrelease)"

if [ "$1" = prepare ]; then
  "${KMAKE[@]}" -j"$(nproc)" modules_prepare
else
  # Full build -> $KOUT/Module.symvers with the CRCs of every exported symbol.
  "${KMAKE[@]}" -j"$(nproc)" Image modules
  ls -l "$KOUT/Module.symvers"
fi

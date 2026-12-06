# Common build environment for out-of-tree modules for the running
# 4.14.355-openela-InfiniR_cepheus_v2.02_A16_KSUN kernel (Xiaomi Mi 9 "cepheus").
# Sourced by setup.sh / build.sh (Linux or WSL; tested on Ubuntu 24.04).

MI9K="${MI9K:-$HOME/mi9k}"
KSRC="${KSRC:-$MI9K/kernel}"          # raystef66/kernel_xiaomi_cepheus @ 16.0 (6ad047b70)
KOUT="${KOUT:-$MI9K/out}"             # O= build dir (.config from $KCONFIG_SRC, Module.symvers)
KMOD_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJ_DIR="$(dirname "$KMOD_DIR")"
KCONFIG_SRC="${KCONFIG_SRC:-$KMOD_DIR/kconfig}"  # the running kernel's /proc/config.gz, unpacked (see kmod/README.md)

# LOCALVERSION= (empty) stops scripts/setlocalversion from appending "+" for the
# git tree, so the release string is exactly 4.14.355-openela-InfiniR_cepheus_v2.02_A16_KSUN.
KMAKE=(make -C "$KSRC" O="$KOUT" ARCH=arm64 LOCALVERSION= LLVM=1
       CC=clang LD=ld.lld AR=llvm-ar NM=llvm-nm
       OBJCOPY=llvm-objcopy OBJDUMP=llvm-objdump STRIP=llvm-strip
       CLANG_TRIPLE=aarch64-linux-gnu-
       CROSS_COMPILE=aarch64-linux-gnu-
       CROSS_COMPILE_COMPAT=arm-linux-gnueabi-)

#!/bin/bash
# build-tools.sh: the small static aarch64 helpers that run on the phone next to wcss.ko
#   cap  - allocate / inspect the DMA buffer and the SMMU alias ring (used by tools/setup.sh)
#   dmn  - start a command fully detached (used by tools/fpvbg.sh)
#   adr  - read firmware RAM through qcacld's athdiag proc file (research: dump retention tables)
# Needs gcc-aarch64-linux-gnu (any static-capable aarch64 C compiler works; set CC to override).
set -e
cd "$(dirname "$0")"
CC=${CC:-aarch64-linux-gnu-gcc}
for t in cap dmn adr; do $CC -O2 -static -o $t $t.c; done
ls -la cap dmn adr

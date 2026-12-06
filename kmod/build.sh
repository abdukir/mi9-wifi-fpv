#!/bin/bash
# Build an out-of-tree module against the prepared InfiniR tree (Linux / WSL).
#   bash build.sh [module_dir] [clean]      default module_dir: wcss
# Result: <module_dir>/<name>.ko  (with __versions from $KOUT/Module.symvers)
# Set NOVERS=1 to strip __versions (=> kernel force-loads it, taint 'F').
set -e
source "$(dirname "${BASH_SOURCE[0]}")/env.sh"
M="$(cd "$KMOD_DIR/${1:-wcss}" && pwd)"
if [ "$2" = clean ]; then "${KMAKE[@]}" M="$M" clean; exit; fi
"${KMAKE[@]}" -j"$(nproc)" M="$M" modules
for ko in "$M"/*.ko; do
  [ "$NOVERS" = 1 ] && llvm-objcopy --remove-section=__versions "$ko"
  llvm-strip --strip-debug "$ko"
  echo "== $ko"; modinfo "$ko" | grep -E 'vermagic|parm|license'
done

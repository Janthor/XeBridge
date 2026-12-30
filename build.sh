#!/bin/bash
# build.sh [layer] [native] [pe]     builds the parts named (default: layer) and installs them where the run scripts look
#   layer: the Vulkan layer    native: libxess.so and the unixlib    pe: the Wine side (vulkan-1.dll, xess_rt.exe)
# In a git worktree nothing is installed: rt/ exists only in the main checkout.
set -e
cd "$(dirname "$0")"
for part in "${@:-layer}"; do case $part in
  layer) sh src/layer/build.sh ;;
  native)
    (cd src/native && gcc -O2 -fPIC -shared -Wall -Wno-unused-function -Wno-format-truncation -o libxess.so bridge.c -ldl -lpthread)
    (cd src/unix && gcc -O2 -fPIC -shared -o xessb_unix.so xessb_unix.c -ldl)
    if [ -d rt ]; then cp src/unix/xessb_unix.so rt/; fi ;;
  pe)
    llvm=$(sh release/deps.sh llvm)
    PATH=$llvm/bin:$PATH sh src/pe/build.sh
    if [ -d rt ]; then cp src/pe/xessb_unix.dll src/pe/vulkan-1.dll src/pe/xess_rt.exe rt/; fi ;;
  *) echo "unknown part: $part" >&2; exit 2 ;;
esac; done
echo "built: ${*:-layer}"

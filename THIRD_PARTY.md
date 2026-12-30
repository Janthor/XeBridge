# Third-party components

XeBridge's own code is under the MIT License ([LICENSE](LICENSE)). Everything listed here keeps its own license. The license texts are in [`release/licenses/`](release/licenses/) in the repository and in `licenses/` in the release package; the ones of xess-xmx's pieces are next to them, in `xmx/`.

XeBridge is not affiliated with or endorsed by Intel, AMD, NVIDIA, or any project listed here.

## In the release package

### Wine, vkd3d-proton and DXVK

Taken unmodified from the official binary archive of [Proton-CachyOS](https://github.com/CachyOS/proton-cachyos) `cachyos-11.0-20261204-slr`; only the files named in `release/runtime-files.txt` are kept.

The source of the Wine and vkd3d-proton binaries (LGPL) is attached to the same release as the package, as `xebridge-source-cachyos-11.0-20261204-slr.tar.xz` (`release/get-source.sh` makes it). You may replace any of these files in the installed `wine/` folder with your own build.

| Component | Package files | License | Texts (`licenses/`) |
|---|---|---|---|
| [Wine](https://github.com/CachyOS/wine-cachyos), commit `deb9b85`, with Proton-CachyOS's `patches/wine` | `wine/` (except the three DLLs below), the `.inf` files and registry of `pfx/` | LGPL 2.1 or later | `wine/LICENSE`, `wine/COPYING.LIB` |
| [vkd3d-proton](https://github.com/HansKristian-Work/vkd3d-proton), commit `91320c7` | `d3d12.dll`, `d3d12core.dll` | LGPL 2.1 or later | `vkd3d-proton/COPYING`, `vkd3d-proton/LICENSE`, `vkd3d-proton/AUTHORS` |
| [DXVK](https://github.com/doitsujin/dxvk), `v3.2.1-9-g882df46`, with Proton-CachyOS's `patches/dxvk` | `dxgi.dll` | zlib/libpng | `dxvk/LICENSE` |
| Proton's files of the prefix (Valve) | the registry of `pfx/` | BSD 3-Clause | `proton/LICENSE` |

Code of others compiled into those binaries:

| Component | In | License | Texts (`licenses/`) |
|---|---|---|---|
| musl (math functions) | Wine's `ntdll`, `msvcrt`, `ucrtbase` | MIT | `wine/musl-COPYRIGHT` |
| LibTomCrypt | Wine's `ntdll` | public domain or WTFPL | `wine/libtomcrypt-LICENSE` |
| libpng | Wine's `user32` | PNG Reference Library License 2 | `wine/libpng-LICENSE` |
| zlib | Wine's `user32`, `wininet` | zlib | `wine/zlib-LICENSE` |
| compiler-rt (LLVM) | Wine's DLLs | University of Illinois/NCSA or MIT | `wine/compiler-rt-LICENSE.TXT` |
| AMD FidelityFX Super Resolution 1 | Wine's `win32u.so` | MIT | `amd-fsr1/LICENSE.txt` |
| Unicode data | `wine/share/wine/nls/` | Unicode License v3 | `unicode/LICENSE.txt` |
| Wine's fonts (Tahoma is based on Bitstream Vera) | `wine/share/wine/fonts/` | LGPL 2.1 or later | `wine/COPYING.LIB`, `fonts/DejaVu-LICENSE` (the Vera notice) |
| dxil-spirv | `d3d12core.dll` | MIT | `vkd3d-proton/dxil-spirv-LICENSE` |
| dxbc-spirv | `d3d12core.dll`, `dxgi.dll` | MIT | `vkd3d-proton/dxbc-spirv-LICENSE`, `dxvk/dxbc-spirv-LICENSE` |
| libdisplay-info | `dxgi.dll` | MIT | `dxvk/libdisplay-info-LICENSE` |
| SPIRV-Headers, Vulkan-Headers (Khronos) | `d3d12core.dll`, `dxgi.dll` | MIT, or Apache 2.0 | `khronos/` |
| mingw-w64 runtime (and GCC's libraries, under the GCC Runtime Library Exception) | `d3d12.dll`, `d3d12core.dll`, `dxgi.dll` | mingw-w64 runtime licenses | `mingw-w64/` |

### xess-xmx

From [xess-xmx-linux](https://github.com/HHHHanasak1/xess-xmx-linux) `20261213` (Copyright (c) 2026 HHHHanasak1, MIT: `xmx/LICENSE`; its own list: `xmx/THIRD_PARTY.md`), unmodified:

| Component | Package files | License | Texts |
|---|---|---|---|
| XMX Vulkan layer and scripts | `xmx/layer/`, `xmx/xmx-stock.sh`, `xmx/tools/cm-compile.sh` | MIT | `xmx/LICENSE` |
| BLAKE3 | compiled into `xmx/layer/libVkLayer_xess_xmx.so` | CC0 1.0 or Apache 2.0 | `xmx/layer/third_party/blake3/` |
| [Mesa](https://mesa3d.org) 26.3.2 Intel Vulkan driver, with the fixes xess-xmx lists in its `THIRD_PARTY.md` | `xmx/lib/mesa-stock-26.3.2/libvulkan_intel.so` | MIT; Berkeley SoftFloat (BSD 3-Clause) and xxHash (BSD 2-Clause) inside | `xmx/patches/mesa-license/`, `licenses/mesa/` |
| [SPIRV-Tools](https://github.com/KhronosGroup/SPIRV-Tools) `vulkan-sdk-1.4.350.1` | `xmx/lib/bundled/libSPIRV-Tools.so` and its copy in `xmx/lib/deps/` | Apache 2.0 | `xmx/lib/bundled/LICENSE.SPIRV-Tools`, `xmx/lib/bundled/SOURCES.txt` |

### In XeBridge's own binaries

| Component | Where | License | Texts |
|---|---|---|---|
| xess-xmx's low latency wait, unmodified | `src/pe/xess_xmx/`, compiled into `rt/xess_rt.exe` | MIT, HHHHanasak1 | `src/pe/xess_xmx/LICENSE`, `xmx/LICENSE` |
| `vkwrap.c` of xess-xmx, ported | `src/pe/vkbridge.c`, compiled into `rt/vulkan-1.dll` | MIT, HHHHanasak1 | the notice in the file, `xmx/LICENSE` |
| AMD FidelityFX Super Resolution 1 (RCAS), changed | `src/layer/sharpen.comp`, compiled into the Vulkan layer | MIT, AMD | `amd-fsr1/LICENSE.txt` |
| DejaVu Sans Mono glyphs | `src/layer/font.inc`, compiled into the Vulkan layer | Bitstream Vera; DejaVu's changes are public domain | `fonts/DejaVu-LICENSE` |
| Vulkan headers (Khronos) | `inc/` | Apache 2.0 or MIT | `khronos/MIT.txt` |
| XeSS and XeLL SDK headers (Intel), from [intel/xess](https://github.com/intel/xess) commit `de0fb9c` | downloaded to build, not in the repository | MIT, Copyright (c) 2026 Intel Corporation | the notice in each header |
| XeSS-FG SDK headers (Intel) | downloaded to build; never in the repository or the package | Intel's proprietary license | |
| mingw-w64 runtime and LLVM's libc++ and compiler-rt, from llvm-mingw `20261215` | the Windows binaries in `rt/` | mingw-w64 runtime licenses; Apache 2.0 with LLVM Exceptions | `mingw-w64/` |

## Downloaded by `install.sh`, not shipped by us

| Component | From | License |
|---|---|---|
| `igdext64.dll`, built on [dxvk-igdext](https://github.com/GameTechDev/dxvk-igdext) (Intel) with Intel's D3D extension SDK headers and an interface header adapted from DXVK | [xess-xmx-linux](https://github.com/HHHHanasak1/xess-xmx-linux) release `20261213`; never modified | MIT; zlib/libpng for the DXVK header (`xmx/shim/` in the package) |
| `ControlLib.dll` | the same release; never modified | MIT (`xmx/LICENSE` in the package) |
| Intel Graphics Compiler 2.10.10 | [intel/intel-graphics-compiler](https://github.com/intel/intel-graphics-compiler) releases | MIT |
| ocloc 25.18.33578.6 | [intel/compute-runtime](https://github.com/intel/compute-runtime) releases | MIT |
| `libxess.dll`, `libxess_fg.dll`, `libxell.dll` (XeSS SDK 3.0.2) | [intel/xess](https://github.com/intel/xess) releases, after you accept the license; never modified | [Intel Simplified Software License](https://github.com/intel/xess/blob/v3.0.2/LICENSE.txt) |

`igdext64.dll` and `ControlLib.dll` are built with Microsoft's compiler and carry parts of its C/C++ runtime, so the package does not redistribute them.

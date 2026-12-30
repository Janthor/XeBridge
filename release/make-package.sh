#!/bin/bash
# make-package.sh OUT [PROTON_ARCHIVE]
# Makes OUT/xebridge-VERSION.tar.xz: our binaries (./build.sh layer native pe first), the Wine runtime and prefix
# (make-runtime.sh) and the pieces of xess-xmx, unmodified. No Intel DLL or header goes in, nor xess-xmx's igdext64.dll
# and ControlLib.dll, which carry parts of Microsoft's runtime: install.sh downloads them all.
# The Proton archive is taken from PROTON_ARCHIVE, else from deps/, and downloaded there if missing.
# VERSION defaults to git describe. Needs what make-runtime.sh needs, and unzip.
set -euo pipefail

die() { echo "make-package: $*" >&2; exit 1; }
[ $# = 1 ] || [ $# = 2 ] || die "usage: make-package.sh OUT [PROTON_ARCHIVE]"
root=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p "$1" "$root/deps"
out=$(cd "$1" && pwd)
archive=${2:-$root/deps/proton.tar.xz}
version=${VERSION:-$(git -C "$root" describe --tags --always --dirty 2>/dev/null || echo dev)}

built=(src/layer/libVkLayer_xessb.so src/layer/VkLayer_xessb.json src/native/libxess.so src/unix/xessb_unix.so
       src/pe/vulkan-1.dll src/pe/xess_rt.exe src/pe/xessb_unix.dll)
for f in "${built[@]}"; do [ -f "$root/$f" ] || die "$f is missing: ./build.sh layer native pe"; done
zip=$(sh "$root/release/deps.sh" xmx)/xess-xmx-linux-20261213.zip

work=$out/.package.$$
trap 'rm -rf "$out/.package.$$"' EXIT
pkg=$work/xebridge
mkdir -p "$pkg"
bash "$root/release/make-runtime.sh" "$pkg" "$archive"

mkdir -p "$pkg/lib" "$pkg/layer" "$pkg/rt" "$pkg/ngx"
cp "$root/src/layer/libVkLayer_xessb.so" "$root/src/layer/VkLayer_xessb.json" "$pkg/layer/"
cp "$root/src/native/libxess.so" "$pkg/lib/"
cp "$root/src/unix/xessb_unix.so" "$root/src/pe/vulkan-1.dll" "$root/src/pe/xess_rt.exe" "$root/src/pe/xessb_unix.dll" \
  "$pkg/rt/"
ln -s ../layer/libVkLayer_xessb.so "$pkg/ngx/libnvidia-ngx.so.1"
cp "$root/release/install.sh" "$root/release/uninstall.sh" "$root/release/xebridge" "$root/release/downloads.txt" \
  "$pkg/"
chmod +x "$pkg/install.sh" "$pkg/uninstall.sh" "$pkg/xebridge"
echo "$version" > "$pkg/VERSION"
# ours, then what every third-party piece asks to travel with it (THIRD_PARTY.md says whose is whose)
cp "$root/LICENSE" "$root/THIRD_PARTY.md" "$pkg/"
cp -r "$root/release/licenses" "$pkg/"

# ---- xess-xmx: xmx/ keeps its layout, which xmx-stock.sh and the driver's run path ($ORIGIN/../deps) expect
x=xess-xmx-linux-20261213
pieces=(xmx-stock.sh layer/libVkLayer_xess_xmx.so layer/VkLayer_xess_xmx.json layer/third_party/blake3/LICENSE_A2
        layer/third_party/blake3/LICENSE_CC0 lib/mesa-stock-26.3.2/libvulkan_intel.so lib/bundled/libSPIRV-Tools.so
        lib/bundled/LICENSE.SPIRV-Tools lib/bundled/SOURCES.txt tools/cm-compile.sh LICENSE THIRD_PARTY.md
        shim/LICENSE.md shim/dxvk-igdext_third-party-programs.md patches/mesa-license/license.rst
        patches/mesa-license/licenses/MIT)
unzip -q "$zip" "${pieces[@]/#/$x/}" -d "$work"
for f in "${pieces[@]}"; do
  mkdir -p "$(dirname "$pkg/xmx/$f")"
  cp "$work/$x/$f" "$pkg/xmx/$f"
done
chmod +x "$pkg/xmx/xmx-stock.sh" "$pkg/xmx/tools/cm-compile.sh"
mkdir -p "$pkg/xmx/lib/deps"
cp "$work/$x/lib/bundled/libSPIRV-Tools.so" "$pkg/xmx/lib/deps/"
# a relative library_path is taken from the manifest's folder: nothing to rewrite at install
cat > "$pkg/xmx/intel_icd.x86_64.json" <<'JSON'
{"file_format_version": "1.0.1", "ICD": {"library_path": "./lib/mesa-stock-26.3.2/libvulkan_intel.so", "library_arch": "64", "api_version": "1.4.348"}}
JSON

found=$(find "$pkg" -iname 'libxe*.dll' -o -iname 'xess*.h' -o -iname 'xefg*.h' -o -iname 'xell*.h')
[ -z "$found" ] || die "Intel files in the package: $found"
found=$(find "$pkg" -iname igdext64.dll -o -iname ControlLib.dll)
[ -z "$found" ] || die "DLLs that install.sh downloads are in the package: $found"
# (debug information and __FILE__ are where a build folder gets in; the links are not followed)
! grep -rlF -e "${HOME%/}/" "$pkg" >&2 || die "the files above name this machine's home folder"

# a tar: the prefix's relative links must stay links
file=$out/xebridge-$version.tar.xz
XZ_OPT=-T0 tar -C "$work" --sort=name --owner=0 --group=0 --numeric-owner -cJf "$file.part" xebridge
mv "$file.part" "$file"
echo "make-package: $file ($(du -h "$file" | cut -f1), $(du -sh "$pkg" | cut -f1) unpacked)"

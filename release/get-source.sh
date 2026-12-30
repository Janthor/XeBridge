#!/bin/sh
# get-source.sh OUT: the source of the Wine and vkd3d-proton binaries in the package (LGPL), as
# OUT/xebridge-source-VERSION.tar.xz, to be attached to the release next to the package.
# They are built by proton-cachyos VERSION, from the two commits its tree names (checked below) and, for Wine, its
# patches/wine; its build files go in too, and the libxkbcommon it builds for Wine's Wayland driver, newer than the
# one in its SDK. DXVK (zlib) needs no source. Needs git, tar and xz, and about 1 GB.
set -eu
VERSION=cachyos-11.0-20261204-slr    # the Proton build make-runtime.sh takes the runtime from
PROTON=e4b9e4a2085d61d6178b0e14016d758e222f70a4    # the commit of that tag
WINE=deb9b85fce70bf6198128499891cea28a2641978
VKD3D=91320c71a02fcd8852d427c73c8e7cd2351cdb14
XKBCOMMON=dd642359f8d43c09968e34ca7f1eb1121b2dfd70

die() { echo "get-source: $*" >&2; exit 1; }
[ $# = 1 ] || die "usage: get-source.sh OUT"
mkdir -p "$1"
out=$(cd "$1" && pwd)
work=$(mktemp -d "$out/.source.XXXXXX")
trap 'rm -rf "$work"' EXIT
dir=$work/xebridge-source-$VERSION
mkdir -p "$dir"

fetch() {    # folder, repository, commit: git checks the contents against the hash
  git init -q "$1"
  git -C "$1" fetch -q --depth 1 "$2" "$3"
  git -C "$1" -c advice.detachedHead=false checkout -q FETCH_HEAD
  [ "$(git -C "$1" rev-parse HEAD)" = "$3" ] || die "$2 gave another commit than $3"
}
named() { git -C "$work/proton" ls-tree HEAD "$1" | awk '{print $3}'; }    # the commit of a submodule

fetch "$work/proton" https://github.com/CachyOS/proton-cachyos "$PROTON"
[ "$(named wine)" = "$WINE" ] && [ "$(named vkd3d-proton)" = "$VKD3D" ] &&
  [ "$(named steamrtdeps/libxkbcommon)" = "$XKBCOMMON" ] || die "the commits here are not $VERSION's"
fetch "$dir/wine" https://github.com/CachyOS/wine-cachyos "$WINE"
fetch "$dir/vkd3d-proton" https://github.com/HansKristian-Work/vkd3d-proton "$VKD3D"
git -C "$dir/vkd3d-proton" submodule update -q --init --recursive --depth 1
mkdir "$dir/proton-cachyos"
git -C "$work/proton" archive HEAD Makefile Makefile.in configure.sh make docker patches/wine .gitmodules README.md \
  LICENSE LICENSE.proton dist.LICENSE 'steamrtdeps/*.mk' | tar -x -C "$dir/proton-cachyos"
fetch "$dir/proton-cachyos/steamrtdeps/libxkbcommon" https://github.com/xkbcommon/libxkbcommon "$XKBCOMMON"
cat > "$dir/README.txt" <<TXT
Source of the Wine and vkd3d-proton binaries shipped in the XeBridge package, as built into Proton-CachyOS
$VERSION (https://github.com/CachyOS/proton-cachyos, commit $PROTON).

wine/            https://github.com/CachyOS/wine-cachyos, commit $WINE
                 the build applies proton-cachyos/patches/wine on top, in name order (patch -Np1)
vkd3d-proton/    https://github.com/HansKristian-Work/vkd3d-proton, commit $VKD3D, with its submodules
proton-cachyos/  the files of that build that compile and install the two (make wine, make vkd3d-proton)
                 steamrtdeps/libxkbcommon: https://github.com/xkbcommon/libxkbcommon, commit $XKBCOMMON

To build the x86_64 files, in the SDK image of that build (STEAMRT_IMAGE in proton-cachyos/Makefile.in), which has
the compilers, the tools and the system libraries. Start in this folder, with podman or docker:

    podman run --rm -it -v "\$PWD:\$PWD" -w "\$PWD" registry.gitlab.steamos.cloud/proton/steamrt4/sdk/x86_64:4.0.20260714.251823-0 bash

    cd proton-cachyos
    ln -s ../wine ../vkd3d-proton .
    mkdir meson && ln -s "\$(command -v meson)" meson/meson.py
    mkdir ../build && cd ../build
    make -j\$(nproc) -f ../proton-cachyos/Makefile.in SRCDIR=../proton-cachyos CONTAINER=1 \\
      BASE_SOURCE_DATE_EPOCH=\$(stat -c %Y ../README.txt) 'ARCHS=x86_64-windows x86_64-unix' \\
      WITHOUT_TTS=1 WITHOUT_NVIDIA_LIBS=1 WITHOUT_EXTRAS=1 WITHOUT_VKLAYERS=1 WITHOUT_STEAM_AUDIO=1 \\
      WINE_DEPENDS=libxkbcommon WINE_x86_64_DEPENDS= LIBXKBCOMMON_DEPENDS= VKD3D_PROTON_HOST_DEPENDS= \\
      'WINE_x86_64_AUTOCONF_ARGS=--enable-archs=x86_64 --enable-win64 --without-gstreamer --without-ffmpeg --without-pcap' \\
      wine-x86_64 vkd3d-proton-x86_64

The variables leave out the parts of Proton that are not here: none of them goes into the files in the package.

TXT

file=$out/xebridge-source-$VERSION.tar.xz
tar -C "$work" --exclude=.git --sort=name --owner=0 --group=0 --numeric-owner \
  --mtime="@$(git -C "$work/proton" log -1 --format=%ct)" -cf - "xebridge-source-$VERSION" | xz -T0 > "$file.part"
mv "$file.part" "$file"
echo "get-source: $file ($(du -h "$file" | cut -f1))"

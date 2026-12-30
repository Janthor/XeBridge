#!/bin/sh
# deps.sh xess|llvm|xmx: prints the folder of a build dependency. It is taken from this checkout or the main one when either
# has it, and otherwise downloaded into deps/ (not in git), each file checked against its SHA-256.
#   xess: the XeSS SDK headers, as <folder>/xess/{xess,xess_fg,xell}/. XeSS-FG's are proprietary: never commit or ship them
#   llvm: llvm-mingw, which builds the Wine side
#   xmx: the folder of the xess-xmx release zip, whose pieces go into the package (make-package.sh)
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
if main=$(git -C "$root" rev-parse --path-format=absolute --git-common-dir 2>/dev/null); then main=${main%/.git}; else main=$root; fi

have() {    # folder, file it must hold
  for d in "$root/$1" "$main/$1"; do
    if [ -f "$d/$2" ]; then echo "$d"; exit 0; fi
  done
}
fetch() {    # file, url, sha256
  curl -sSfL --retry 3 -o "$1" "$2"
  echo "$3  $1" | sha256sum -c --quiet - >&2
}
tmpdir() {    # inside deps/, so that the final mv is atomic: an interrupted download leaves nothing that is used
  mkdir -p "$root/deps"
  tmp=$(mktemp -d "$root/deps/tmp.XXXXXX")
  trap 'rm -rf "$tmp"' EXIT
}

case ${1-} in
xess)
  rev=de0fb9c1c510661c571164e1418ceca8101dab69    # intel/xess: the 3.0.2 API, with the XeSS and XeLL headers under MIT
  have ref/ffxfg/inc xess/xell/xell.h
  have deps/xess xess/xell/xell.h
  tmpdir
  while read -r f sum; do
    mkdir -p "$tmp/xess/${f%/*}"
    fetch "$tmp/xess/$f" "https://raw.githubusercontent.com/intel/xess/$rev/inc/$f" "$sum"
  done <<LIST
xess/xess.h d6f09f2dfa7050c09c679fbada2281cef421cdb14a51afd94efd9ac366d71677
xess/xess_vk.h 60d677e15444d92af78c6751c0d1e94deac27d92640894495ed82030bd7c2e72
xess_fg/xefg_swapchain.h 39f20fc1eef0b5d3fd41e25a2c5c04734d1a2cbdcf3f3da1c86cefef181ce976
xess_fg/xefg_swapchain_d3d12.h 1aa9a1c31214aaefb2c4ca4fd3bce29a166c8384148466d69f679ea554cf2dbc
xell/xell.h d6d713a708b546a7189277923f28c9b7f746eb033f1ebc80ba76c9f57a93b398
xell/xell_d3d12.h d948779f3cd9f0e31652377346017b9feffea5d1a64346149c048b218e2bd84b
LIST
  mv "$tmp" "$root/deps/xess"
  echo "$root/deps/xess" ;;
llvm)
  name=llvm-mingw-20261215-ucrt-ubuntu-22.04-x86_64
  have "tc/$name" bin/x86_64-w64-mingw32-clang
  have "deps/$name" bin/x86_64-w64-mingw32-clang
  tmpdir
  echo "downloading $name (84 MB)" >&2
  fetch "$tmp/llvm.tar.xz" "https://github.com/mstorsjo/llvm-mingw/releases/download/20261215/$name.tar.xz" \
    7f4e94c4c3a22644d55d161c15c3c0cb4aae2373a83af87e460bb8c0af7058be
  tar -xf "$tmp/llvm.tar.xz" -C "$tmp"
  mv "$tmp/$name" "$root/deps/$name"
  echo "$root/deps/$name" ;;
xmx)
  name=xess-xmx-linux-20261213.zip
  have deps/xmx "$name"
  tmpdir
  echo "downloading $name (34 MB)" >&2
  fetch "$tmp/$name" "https://github.com/HHHHanasak1/xess-xmx-linux/releases/download/20261213/$name" \
    ffbc73c67ea4ff13efe4d316434d1936f70012c016bfe34a9cf21979540131e1
  mv "$tmp" "$root/deps/xmx"
  echo "$root/deps/xmx" ;;
*) echo "usage: deps.sh xess|llvm|xmx" >&2; exit 2 ;;
esac

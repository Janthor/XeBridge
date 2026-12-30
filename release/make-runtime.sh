#!/bin/bash
# make-runtime.sh [--full] OUT [ARCHIVE]
# Makes OUT/wine (the Wine runtime) and OUT/pfx (a new Wine prefix for it) from the official Proton-CachyOS archive,
# taking the files named in runtime-files.txt. Without ARCHIVE it is downloaded to OUT. --full takes every 64-bit file,
# as the reference trace-runtime.py compares against (not for packaging).
# Needs bash, curl, tar, xz, awk and coreutils. No Wine is run and no GPU is used.
set -euo pipefail

NAME=proton-cachyos-11.0-20261204-slr-x86_64
URL=https://github.com/CachyOS/proton-cachyos/releases/download/cachyos-11.0-20261204-slr/$NAME.tar.xz
SHA256=16c7ce58c51379210e80c6ea90df688b86bcae7bfe3824acf7d558446a2b5cf9

die() { echo "make-runtime: $*" >&2; exit 1; }
full=0
[ "${1:-}" != --full ] || { full=1; shift; }
[ $# = 1 ] || [ $# = 2 ] || die "usage: make-runtime.sh [--full] OUT [ARCHIVE]"
here=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$1"
out=$(cd "$1" && pwd)
[ ! -e "$out/wine" ] && [ ! -e "$out/pfx" ] || die "$out/wine or $out/pfx is already there"

archive=${2:-$out/$NAME.tar.xz}
if [ ! -f "$archive" ]; then
  curl -fL --retry 3 -o "$archive.part" "$URL"
  mv "$archive.part" "$archive"
fi
echo "$SHA256  $archive" | sha256sum -c --quiet || die "$archive is not the expected file"

tmp=$(mktemp -d "$out/.extract.XXXXXX")
trap 'rm -rf "$tmp"' EXIT
if ((full)); then
  files=(bin lib/wine/x86_64-unix lib/wine/x86_64-windows lib/wine/i386-unix/wine64 lib/wine/i386-unix/wine64-preloader
         lib/wine/vkd3d-proton/x86_64-windows
         lib/wine/dxvk/x86_64-windows share/wine)
else
  mapfile -t files < <(grep -v -e '^#' -e '^$' "$here/runtime-files.txt")
fi
{ printf "$NAME/files/%s\n" "${files[@]}"
  printf "$NAME/files/share/default_pfx/%s\n" system.reg user.reg userdef.reg drive_c/windows/inf \
         drive_c/windows/system32/DriverStore
} > "$tmp/members"
tar -xJf "$archive" -C "$tmp" -T "$tmp/members" # fails if a listed file is not in the archive
src=$tmp/$NAME/files
def=$src/share/default_pfx

# the prefix: Proton's clean registry, the folders Windows programs expect, and links into ../wine for the DLLs
pfx=$out/pfx
win=$pfx/drive_c/windows
s32=$win/system32
store=DriverStore/FileRepository
mkdir -p "$s32/drivers" "$s32/$store/igd_faux.inf_1" "$win/inf" "$win/temp" "$pfx/drive_c/ProgramData" \
  "$pfx/drive_c/Program Files/Common Files" "$pfx/drive_c/users/Public" \
  "$pfx/drive_c/users/steamuser/AppData/Local/Temp" "$pfx/drive_c/users/steamuser/AppData/Roaming"
# where the xess-xmx package's igdext64.dll goes (INTC_ALT_DRIVER_EXTENSIONS_PATH); ControlLib.dll goes to system32
mkdir -p "$s32/driverstore/filerepository/igd_faux.inf_1"
cp "$def/user.reg" "$def/userdef.reg" "$pfx/"
# system.reg without the 32-bit view and the COM and file type classes, which the bridge does not use: wineserver holds
# the whole registry in RAM. A header starts a section only after a blank line, and a blank line is written only before
# a line that stays
awk '
  /^$/ { blank++; next }
  blank && /^\[/ {
    w = index($0, "Wow6432Node") > 0
    c = $0 ~ /^\[Software\\\\Classes(\\|\])/
    wow += w; classes += c; drop = w || c
  }
  !drop { for (; blank; blank--) print ""; print }
  { blank = 0 }
  END { exit !(wow && classes) }
' "$def/system.reg" > "$pfx/system.reg" ||
  die "system.reg: no Wow6432Node or no Software\\Classes section to take out, or awk failed"
echo disable > "$pfx/.update-timestamp" # Wine would else rebuild the prefix from wine.inf, with what was left out
for d in input winebus winehid wineusb winexinput; do
  cp "$def/drive_c/windows/inf/$d.inf" "$win/inf/"
  [ ! -d "$def/drive_c/windows/system32/$store/$d.inf_1" ] ||
    cp -r "$def/drive_c/windows/system32/$store/$d.inf_1" "$s32/$store/"
done
rm -rf "$src/share/default_pfx"
chmod -R u+w "$src" "$pfx"
mv "$src" "$out/wine"

link() { ln -sfn "$(realpath -s --relative-to="$2" "$1")" "$2/$(basename "$1")"; }
# later folders win: vkd3d-proton's d3d12 and DXVK's dxgi over Wine's (with --full both are there)
for d in x86_64-windows vkd3d-proton/x86_64-windows dxvk/x86_64-windows; do
  for f in "$out/wine/lib/wine/$d"/*; do
    case $f in
      *.a) ;;
      *.sys) link "$f" "$s32/drivers" ;;
      */igd10iumd64.dll) link "$f" "$s32/$store/igd_faux.inf_1" ;;
      *) link "$f" "$s32" ;;
    esac
  done
done

! grep -rqF -e "$HOME/" "$pfx" || die "the prefix names this machine's home folder"
echo "make-runtime: $out/wine ($(du -sh "$out/wine" | cut -f1)) and $out/pfx ($(du -sh "$pfx" | cut -f1))"

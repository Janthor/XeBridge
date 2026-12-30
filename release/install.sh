#!/bin/bash
# install.sh [--intel-dlls DIR] [--compiler DIR]
# Installs XeBridge from this unpacked package into ~/.local/share/xebridge, without root. Downloads Intel's
# compiler, two DLLs of xess-xmx and, after you accept Intel's license, the XeSS SDK DLLs (downloads.txt); every file is
# checked against its SHA-256. Run it again, from a newer package too, to update. Nothing changes unless all worked.
#   --intel-dlls DIR   take libxess.dll, libxess_fg.dll and libxell.dll (SDK 3.0.2) from DIR instead of downloading
#   --compiler DIR     take the compiler from DIR (the igc/ folder of an xess-xmx package) instead of downloading
set -euo pipefail

src=$(cd -- "$(dirname -- "$0")" && pwd -P)
dest=$HOME/.local/share/xebridge
new=$dest.new old=$dest.old
link=$HOME/.local/bin/xebridge
dlls=(libxess.dll libxess_fg.dll libxell.dll)
# the two DLLs of xess-xmx that the package does not carry, where they go
xmx=(pfx/drive_c/windows/system32/driverstore/filerepository/igd_faux.inf_1/igdext64.dll
     pfx/drive_c/windows/system32/ControlLib.dll)

die() { echo "install: $*" >&2; exit 1; }
ask() { local r; printf '%s [y/N] ' "$1"; read -r r || r=; echo; [[ $r == [yY] || $r == [yY][eE][sS] ]]; }
has() { command -v "$1" >/dev/null 2>&1; }

from_dlls= from_cc=
while [ $# -gt 0 ]; do
  case $1 in
    --intel-dlls) [ $# -gt 1 ] || die "--intel-dlls needs a folder"; from_dlls=$2; shift ;;
    --compiler) [ $# -gt 1 ] || die "--compiler needs a folder"; from_cc=$2; shift ;;
    -h|--help) sed -n '2,7s/^# \{0,1\}//p' "$0"; exit 0 ;;
    *) die "unknown option: $1 (see --help)" ;;
  esac
  shift
done

# ---- everything that can rule this machine out, before any download
[ "$(id -u)" != 0 ] || die "run it as your own user, not as root"
[ "$(uname -m)" = x86_64 ] || die "XeBridge is for x86_64"
for t in tar sha256sum ldd dd; do has $t || die "$t is needed"; done
[ "$src" != "$(realpath -m "$dest")" ] || die "this is the installed copy: run install.sh from an unpacked package"
for f in downloads.txt xebridge uninstall.sh lib/libxess.so layer/libVkLayer_xessb.so rt/xess_rt.exe wine \
         pfx/system.reg xmx/xmx-stock.sh xmx/layer/libVkLayer_xess_xmx.so xmx/lib/mesa-stock-26.3.2/libvulkan_intel.so; do
  [ -e "$src/$f" ] || die "$f is missing: unpack the whole package and run its install.sh"
done
for f in xmx/lib/mesa-stock-26.3.2/libvulkan_intel.so xmx/layer/libVkLayer_xess_xmx.so layer/libVkLayer_xessb.so; do
  bad=$(LC_ALL=C ldd -r "$src/$f" 2>&1 | grep -E 'not found|undefined symbol' || true)
  [ -z "$bad" ] || die "this system cannot load $f. It needs glibc 2.38 and libwayland-client 1.24 or newer:
$bad"
done

gpu=
for d in "${XESSB_SYSFS_DRM:-/sys/class/drm}"/renderD*/device; do # (the variable is for the test)
  v= i=
  if [ -r "$d/vendor" ]; then read -r v < "$d/vendor"; fi
  if [ -r "$d/device" ]; then read -r i < "$d/device"; fi
  # Battlemage, Lunar Lake, Panther Lake and Wildcat Lake, as the layer checks (sr_static_off)
  case "$v $i" in "0x8086 0xe2"??|"0x8086 0x64"[2-9a-f]?|"0x8086 0xb0"[89a-f]?|"0x8086 0xfd8"?) gpu=$i ;; esac
done
if [ -z "$gpu" ]; then
  echo "No supported GPU found. XeSS needs an Intel Arc B-series (Battlemage), Lunar Lake or Panther Lake GPU;"
  echo "on anything else games start and run as without XeBridge."
  ask "Install anyway?" || die "nothing was installed"
fi

# ---- the state of an earlier install
if [ -d "$old" ] && [ ! -e "$dest" ]; then mv "$old" "$dest"; fi # (an update killed between its two renames)
[ ! -e "$dest" ] || [ -f "$dest/.installed" ] || die "$dest exists and is not a XeBridge install: move it away"
! grep -qsF "$dest/" /proc/[0-9]*/maps || die "close the games started with xebridge first"

declare -A sum url
while read -r k s u; do
  case $k in ''|\#*) continue ;; esac
  sum[$k]=$s url[$k]=$u
done < "$src/downloads.txt"
good() { echo "${sum[$1]}  $2" | sha256sum -c --status - 2>/dev/null; } # name, file
fetch() { # name, file
  echo "downloading ${url[$1]##*/}"
  if has curl; then curl -fL --retry 3 --progress-bar -o "$2" "${url[$1]}"
  elif has wget; then wget -q -O "$2" "${url[$1]}"
  else die "curl or wget is needed"; fi || die "download failed: ${url[$1]}. Nothing was installed or changed."
  good "$1" "$2" || die "${url[$1]##*/} is not the expected file (SHA-256 differs). Nothing was installed or changed."
}
unpack() { # <zip> <folder> <names in downloads.txt>: those members, without their folder
  local zip=$1 dir=$2 members=() f
  shift 2
  for f; do members+=("${url[$f]}"); done
  mkdir -p "$dir"
  if has unzip; then unzip -q -j "$zip" "${members[@]}" -d "$dir"
  elif has bsdtar; then bsdtar -xf "$zip" -C "$dir" --strip-components 1 "${members[@]}"
  else python3 -I -c 'import os, sys, zipfile
z = zipfile.ZipFile(sys.argv[1])
for n in sys.argv[3:]:
    open(os.path.join(sys.argv[2], os.path.basename(n)), "wb").write(z.read(n))' "$zip" "$dir" "${members[@]}"
  fi || die "cannot unpack ${zip##*/}"
}

# (the removals spell the folder out, so that none of them can ever expand to something else)
cleanup() {
  rm -rf "$HOME/.local/share/xebridge.new"
  if [ -d "$old" ] && [ ! -e "$dest" ]; then mv "$old" "$dest"; fi
}
trap cleanup EXIT
trap 'exit 130' INT TERM HUP
rm -rf "$HOME/.local/share/xebridge.new" "$HOME/.local/share/xebridge.old"
tmp=$new/.dl # (what is downloaded; removed with the staging folder, or just before it goes in)
mkdir -p "$tmp"

# ---- where Intel's DLLs come from. The license is asked for now, before any long download
dll_dir=
if [ -n "$from_dlls" ]; then
  dll_dir=$from_dlls
  for f in "${dlls[@]}"; do good "$f" "$dll_dir/$f" || die "$dll_dir/$f is missing or is not the one of XeSS SDK 3.0.2"; done
else
  dll_dir=$dest/rt # an update takes the ones already there
  for f in "${dlls[@]}"; do good "$f" "$dest/rt/$f" || dll_dir=; done
fi
xmx_dir=$dest # likewise
for f in "${xmx[@]}"; do good "${f##*/}" "$dest/$f" || xmx_dir=; done
if [ -z "$dll_dir" ] || [ -z "$xmx_dir" ]; then
  has unzip || has bsdtar || has python3 || die "unzip, bsdtar or python3 is needed"
fi
if [ -z "$dll_dir" ]; then
  fetch license "$tmp/LICENSE.txt"
  cat "$tmp/LICENSE.txt"
  echo
  echo "Above: the license of Intel's XeSS SDK. XeBridge needs three of its DLLs, downloaded from Intel's GitHub."
  ask "Do you accept Intel's license?" || die "license not accepted: nothing was installed"
fi

# ---- the package, then what it does not carry
cp -a "$src/." "$new/"
mkdir -p "$new/cache"

deb() { # <deb file> <folder>: unpacks a Debian package without dpkg or ar
  local at=8 head name size total
  total=$(stat -c %s "$1")
  while [ "$at" -lt "$total" ]; do
    head=$(dd if="$1" bs=1 skip="$at" count=60 status=none)
    name=${head:0:16} name=${name%% *} name=${name%/}
    size=${head:48:10} size=${size%% *}
    if [[ $name == data.tar.* ]]; then
      mkdir -p "$2"
      head -c $((at + 60 + size)) "$1" | tail -c "$size" > "$tmp/$name"
      tar -xf "$tmp/$name" -C "$2" || die "cannot unpack $name (is xz or zstd installed?)"
      return
    fi
    at=$((at + 60 + size + size % 2))
  done
  die "$1 is not a Debian package"
}
igc=$new/xmx/igc
want="${sum[igc]} ${sum[ocloc]}"
mkdir -p "$igc"
if [ -n "$from_cc" ]; then
  [ -d "$from_cc/igc/local/lib" ] && [ -d "$from_cc/neo/bin" ] || die "$from_cc has no igc/local/lib and neo/bin"
  cp -a "$from_cc/igc" "$from_cc/neo" "$igc/"
elif [ -f "$dest/xmx/igc/.version" ] && [ "$(< "$dest/xmx/igc/.version")" = "$want" ]; then
  cp -a "$dest/xmx/igc/." "$igc/"
else
  for n in igc ocloc; do
    fetch $n "$tmp/$n.deb"
    deb "$tmp/$n.deb" "$tmp/$n"
  done
  mv "$tmp/igc/usr" "$igc/igc"
  mv "$tmp/ocloc/usr" "$igc/neo"
  echo "$want" > "$igc/.version"
fi
ocloc=$(echo "$igc"/neo/bin/ocloc*)
[ -x "$ocloc" ] || die "no ocloc in the compiler"

if [ -z "$xmx_dir" ]; then
  fetch xmx "$tmp/xmx.zip"
  unpack "$tmp/xmx.zip" "$tmp/xmx-dlls" "${xmx[@]##*/}"
fi
for f in "${xmx[@]}"; do
  n=${f##*/} from=$tmp/xmx-dlls/${f##*/}
  [ -z "$xmx_dir" ] || from=$xmx_dir/$f
  cp "$from" "$new/$f"
  good "$n" "$new/$f" || die "$n is not the one of xess-xmx"
done

if [ -z "$dll_dir" ]; then
  fetch sdk "$tmp/sdk.zip"
  dll_dir=$tmp/sdk
  unpack "$tmp/sdk.zip" "$dll_dir" "${dlls[@]}"
  cp "$tmp/LICENSE.txt" "$new/rt/XeSS-SDK-LICENSE.txt"
elif [ -f "$dll_dir/XeSS-SDK-LICENSE.txt" ]; then
  cp "$dll_dir/XeSS-SDK-LICENSE.txt" "$new/rt/"
fi
for f in "${dlls[@]}"; do
  cp "$dll_dir/$f" "$new/rt/$f"
  good "$f" "$new/rt/$f" || die "$f is not the one of XeSS SDK 3.0.2"
done

# ---- all there: in it goes
rm -rf "$HOME/.local/share/xebridge.new/.dl"
: > "$new/.installed"
if [ -e "$dest" ]; then mv "$dest" "$old"; fi
mv "$new" "$dest"
rm -rf "$HOME/.local/share/xebridge.old"

if { [ ! -e "$link" ] && [ ! -L "$link" ]; } || [ "$(readlink "$link")" = "$dest/xebridge" ]; then
  mkdir -p "${link%/*}"
  ln -sfn "$dest/xebridge" "$link"
else
  echo "install: $link is not ours, left alone" >&2
fi
echo
echo "XeBridge is installed in $dest"
echo "Steam launch options of a game:    xebridge %command%"
echo "If Steam does not find it, use:    ~/.local/share/xebridge/xebridge %command%"
echo "To remove it:                      ~/.local/share/xebridge/uninstall.sh"

#!/bin/bash
# uninstall.sh: removes what install.sh created, and asks before deleting your settings and the compiled kernels
set -euo pipefail

dest=$HOME/.local/share/xebridge
link=$HOME/.local/bin/xebridge

die() { echo "uninstall: $*" >&2; exit 1; }
ask() { local r; printf '%s [y/N] ' "$1"; read -r r || r=; echo; [[ $r == [yY] || $r == [yY][eE][sS] ]]; }

[ -f "$dest/.installed" ] || [ -f "$dest.old/.installed" ] || die "XeBridge is not installed in $dest"
! grep -qsF "$dest/" /proc/[0-9]*/maps || die "close the games started with xebridge first"

# (the removals spell the folder out, so that none of them can ever expand to something else)
if [ "$(readlink "$link" || true)" = "$dest/xebridge" ]; then rm "$HOME/.local/bin/xebridge"; fi
rm -rf "$HOME/.local/share/xebridge" "$HOME/.local/share/xebridge.new" "$HOME/.local/share/xebridge.old"
echo "removed $dest"

if [ -d "$HOME/.config/xessb" ] && ask "Delete your XeBridge settings in $HOME/.config/xessb?"; then
  rm -rf "$HOME/.config/xessb"
fi
# written by the XMX layer while games run; an xess-xmx installed on its own uses the same folder
cache=${XDG_CACHE_HOME:-$HOME/.cache}/xess-xmx
if [ -d "$cache" ] && ask "Delete the compiled XeSS kernels in $cache (shared with xess-xmx, if you also use it)?"; then
  rm -rf "${XDG_CACHE_HOME:-$HOME/.cache}/xess-xmx"
fi

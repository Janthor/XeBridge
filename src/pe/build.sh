#!/bin/sh
# Wine-side pieces: xessb_unix.dll, vulkan-1.dll, xess_rt.exe (needs llvm-mingw in PATH)
set -e
cd "$(dirname "$0")"
xess=$(sh ../../release/deps.sh xess)
# Wine loads a unixlib only for a DLL marked builtin: this DOS stub, e_lfanew 0x80 and the mark at 0x40
{ printf 'MZ'; head -c 58 /dev/zero; printf '\200\0\0\0Wine builtin DLL'; head -c 48 /dev/zero; } > stub.bin
x86_64-w64-mingw32-gcc -O2 -shared xb.c xb.def -Wl,/stub:stub.bin -o xessb_unix.dll -Wl,--out-implib,libxessb_unix.dll.a
rm stub.bin
x86_64-w64-mingw32-gcc -O2 -shared -I../../inc -include string.h vkbridge.c vkbridge.def -o vulkan-1.dll -L. -lxessb_unix
x86_64-w64-mingw32-clang -O2 -c rt.c -o rt.o -I../../inc
x86_64-w64-mingw32-clang++ -O2 -std=c++17 -c fg.cpp -o fg.o -I"$xess"
x86_64-w64-mingw32-clang++ -O2 -std=c++17 -c xell.cpp -o xell.o -I"$xess"
x86_64-w64-mingw32-clang++ -O2 -std=c++17 -c fake_dxgi.cpp -o fake_dxgi.o
x86_64-w64-mingw32-clang++ -O2 -std=c++17 -c share.cpp -o share.o
x86_64-w64-mingw32-clang++ -static -o xess_rt.exe rt.o fg.o xell.o fake_dxgi.o share.o libxessb_unix.dll.a -ld3d12 -ldxgi -luuid -Wl,--image-base=0x6ffd00000000 -Wl,--dynamicbase  # base away from 0x140000000: native recomps map their guest memory there

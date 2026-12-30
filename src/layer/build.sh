#!/bin/sh
cd "$(dirname "$0")" || exit
xess=$(sh ../../release/deps.sh xess) || exit
# -z defs: a library it uses and does not name (libm was one) fails the build, not the game that lacks it
# inc/: the Vulkan headers in git, newer than an old distribution's. stdbool.h: the XeSS headers need it before C23
# -ffile-prefix-map: the debug information would else name the folders of whoever builds
root=$(cd ../.. && pwd)
gcc -g -ffile-prefix-map="$root"=. -ffile-prefix-map="$xess"=xess -O2 -fPIC -shared -Wall -fvisibility=hidden -Wl,-z,defs \
  -include stdbool.h -I../../inc -I"$xess/xess" *.c -o libVkLayer_xessb.so -ldl -lpthread -lm

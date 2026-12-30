#!/bin/sh
# builds the latency app, its shaders and the probe layer, all next to the sources
set -e
cd "$(dirname "$0")"
for s in scene upscale; do
    glslangValidator --quiet -V --target-env vulkan1.2 -I. --vn ${s}_spv -o $s.spv.h $s.comp >/dev/null
    if command -v spirv-val >/dev/null; then
        glslangValidator --quiet -V --target-env vulkan1.2 -I. -o $s.spv $s.comp >/dev/null
        spirv-val --target-env vulkan1.2 $s.spv
        rm $s.spv
    fi
done
gcc -g -O2 -Wall -I../../inc app.c -o app -lSDL3 -lvulkan -lm
gcc -g -O2 -fPIC -shared -Wall -fvisibility=hidden -I../../inc probe.c -o libVkLayer_latprobe.so -lpthread
echo "built: tests/latency"

#!/bin/sh
# Build vulkan_layer_probe (app, test layers, dependency DLL, null ICD) for
# x64 and x86 into $1 (default: ./vkprobe_build). Needs the mingw-w64 cross
# compilers and the Khronos Vulkan headers ($VULKAN_INCLUDE, default
# /opt/homebrew/include).
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=${1:-vkprobe_build}
INC=${VULKAN_INCLUDE:-/opt/homebrew/include}
mkdir -p "$OUT"
for bits in 64 32; do
    if [ "$bits" = 64 ]; then CC=x86_64-w64-mingw32-gcc; KILL=; else CC=i686-w64-mingw32-gcc; KILL=-Wl,--kill-at; fi
    FLAGS="-O0 -static -idirafter $INC"
    L="$OUT/layers$bits"
    mkdir -p "$L"
    $CC $FLAGS -shared $KILL -o "$L/vk_probe_dep.dll" "$HERE/vulkan_layer_probe_dep.c" -Wl,--out-implib,"$L/libvk_probe_dep.a"
    $CC $FLAGS -shared $KILL -DTAG='"a"' -DWITH_DEP -o "$L/vk_probe_layer_a.dll" "$HERE/vulkan_layer_probe_layer.c" "$L/libvk_probe_dep.a"
    for tag in b i n; do
        $CC $FLAGS -shared $KILL -DTAG="\"$tag\"" -o "$L/vk_probe_layer_$tag.dll" "$HERE/vulkan_layer_probe_layer.c"
    done
    $CC $FLAGS -shared $KILL -DTAG='"v1"' -DNO_NEGOTIATE -o "$L/vk_probe_layer_v1.dll" "$HERE/vulkan_layer_probe_layer.c"
    rm -f "$L/libvk_probe_dep.a"
    $CC $FLAGS -shared $KILL -o "$OUT/vk_probe_null_icd$bits.dll" "$HERE/vulkan_layer_probe_icd.c"
    $CC $FLAGS -o "$OUT/vulkan_layer_probe$bits.exe" "$HERE/vulkan_layer_probe.c" -ladvapi32
done

#!/usr/bin/env bash
# Build only the optional FTE wrapper; the driver and official snippet are installed separately.
set -euo pipefail
if [[ $# != 3 ]]; then
    echo "usage: bash $0 <NVIDIA/DLSS SDK root> <Vulkan include dir> <output .so>" >&2
    exit 2
fi
sdk=$1
vk=$2
out=$3
src=$(cd -- "$(dirname -- "$0")" && pwd)
"${CC:-cc}" -std=gnu11 -O2 -fPIC -fvisibility=hidden -Wall -Wextra -Werror -Wno-missing-field-initializers -I"$vk" -isystem "$sdk/include" -shared \
    -Wl,--exclude-libs,ALL,-z,defs "$src/ngx_sr.c" "$sdk/lib/Linux_x86_64/libnvsdk_ngx.a" \
    -lstdc++ -ldl -pthread -o "$out"

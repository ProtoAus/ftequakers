#!/bin/sh
# FTESurf Patch 2700: engine/vk/vk_latewarp2.comp -> vk_latewarp2_spv.h (glslangValidator; Vulkan 1.2, SPIR-V 1.5)
set -e
cd "$(dirname "$0")/../engine/vk"
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
glslangValidator --quiet --target-env vulkan1.2 -g0 -o "$tmp/s.spv" vk_latewarp2.comp
command -v spirv-opt >/dev/null && spirv-opt -O "$tmp/s.spv" -o "$tmp/o.spv" && mv "$tmp/o.spv" "$tmp/s.spv"
spirv-val --target-env vulkan1.2 "$tmp/s.spv"
{
	echo "/*vk_latewarp2.comp, compiled: tools/vk_latewarp2_spv.sh. Do not edit.*/"
	echo "static const uint32_t vklw2_spv[] = {"
	od -An -v -tx4 -w32 "$tmp/s.spv" | sed 's/ \([0-9a-f]\{8\}\)/0x\1,/g; s/^/\t/'
	echo "};"
} > vk_latewarp2_spv.h
wc -c < "$tmp/s.spv"

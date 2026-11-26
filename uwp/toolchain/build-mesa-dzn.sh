#!/bin/sh
# Cross-build Mesa's Dozen Vulkan driver (vulkan_dzn.dll) for the UWP port.
# Usage: build-mesa-dzn.sh <mesa source (tested: 26.2.5)> <build dir> [uwp-implibs dir]
# Run after the RPCS3 CMake configure step, which creates uwp-implibs (see meson-cross-uwp.ini).
# With the third argument, meson-cross-uwp.ini is written for this checkout and that directory
# (its paths are the original developer's) next to the build directory and used instead.
set -e
tc=$(dirname "$(realpath "$0")")
cross="$tc/meson-cross-uwp.ini"
if [ -n "$3" ]; then
	implibs=$(realpath "$3")
	cross=$(realpath -m "$2").cross.ini
	sed -e "s|/home/claude/RPCS3/rpcs3/uwp/toolchain|$tc|g" -e "s|/home/claude/uwp-port/build/uwp-implibs|$implibs|g" \
		"$tc/meson-cross-uwp.ini" > "$cross"
fi
# Port patch (also adds dzn_trace.c to meson.build): expose VK_EXT_shader_uniform_buffer_unsized_array (RPCS3 shader interpreter needs it).
git -C "$1" apply --check "$tc/mesa-dzn-uwp.patch" 2>/dev/null && git -C "$1" apply "$tc/mesa-dzn-uwp.patch"
# Sampled depth images (D16/D32 + SAMPLED) as typeless resources when D3D12 has no castable-format list (Xbox).
git -C "$1" apply --check "$tc/mesa-dzn-depth-typeless.patch" 2>/dev/null && git -C "$1" apply "$tc/mesa-dzn-depth-typeless.patch"
# Reuse command buffers' internal D3D12 buffers through a device pool (DZN_NO_BUFPOOL turns it off).
git -C "$1" apply --check "$tc/mesa-dzn-bufpool.patch" 2>/dev/null && git -C "$1" apply "$tc/mesa-dzn-bufpool.patch"
# Keep D3D12 PSOs across runs in an ID3D12PipelineLibrary file named by DZN_PSO_LIBRARY (RPCS3 sets it per game).
git -C "$1" apply --check "$tc/mesa-dzn-psolib.patch" 2>/dev/null && git -C "$1" apply "$tc/mesa-dzn-psolib.patch"
# Skip empty image-to-image copies (zero-sized boxes break the D3D12 command list on the Xbox).
git -C "$1" apply --check "$tc/mesa-dzn-empty-copy.patch" 2>/dev/null && git -C "$1" apply "$tc/mesa-dzn-empty-copy.patch"
# Clip image-to-image copies to the images (RPCS3 overshoots after a resolution scale change; D3D12 on the Xbox then fails Close()).
git -C "$1" apply --check "$tc/mesa-dzn-copy-clamp.patch" 2>/dev/null && git -C "$1" apply "$tc/mesa-dzn-copy-clamp.patch"
# D3D12 command-list call tracer (logs the last calls when a command list fails to close).
cp "$tc/mesa-dzn_trace.c" "$1/src/microsoft/vulkan/dzn_trace.c"
cp "$tc/mesa-dzn_trace_macros.h" "$1/src/microsoft/vulkan/dzn_trace_macros.h"
meson setup --wipe "$2" "$1" --cross-file "$cross" --buildtype=release \
	-Dvulkan-drivers=microsoft-experimental -Dgallium-drivers= -Dopengl=false -Dgles1=disabled -Dgles2=disabled \
	-Degl=disabled -Dglx=disabled -Dplatforms=windows -Dllvm=disabled -Dzlib=disabled -Dzstd=disabled \
	-Dexpat=disabled -Dbuild-tests=false -Dmicrosoft-clc=disabled -Dspirv-to-dxil=false -Dvideo-codecs=
ninja -C "$2"

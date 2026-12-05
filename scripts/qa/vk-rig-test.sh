#!/usr/bin/env bash
# GeneralsX @feature Vulkan 03/12/2026 Build and run the desktop test rig for
# the native Vulkan backend (see vk-rig-test.cpp). Windows + Git Bash + a
# mingw-w64 g++ on PATH (or in CXX), and the Vulkan SDK for its headers and
# validation layer.
#
#   scripts/qa/vk-rig-test.sh [output-dir]
#   scripts/qa/vk-rig-test.sh output-dir --replay frame.gxf...
#
# The second form draws frame files (gx_frame_record.cpp), such as ones the
# game recorded on the headset, instead of the test cases.
#
# GXVK_THREAD  0: without the backend's recording thread (debug.gxvk.thread on
#              the headset), which is on unless this says otherwise. The
#              pictures must come out the same both ways, and the validation
#              layer watches what each thread touches.
# VULKAN_SDK   SDK root (default E:/VulkanSDK/1.4.363.0)
# CXX          compiler (default g++)
# Captured frames (PNG) and the binary go to the output directory
# (default: build/vk-rig under the repository, which git ignores).
set -euo pipefail

root="$(cd "$(dirname "$0")/../.." && pwd)"
out="${1:-$root/build/vk-rig}"
sdk="${VULKAN_SDK:-E:/VulkanSDK/1.4.363.0}"
cxx="${CXX:-g++}"
layer="$root/Core/Libraries/Source/d3d8gles"

mkdir -p "$out"
[ -f "$sdk/Include/vulkan/vulkan.h" ] || { echo "Vulkan SDK headers not found under $sdk" >&2; exit 2; }

# The layer is one translation unit (it includes the backend at its end).
# GX_NO_GLES: no GLES backend on the desktop. Vulkan is not linked at all (the
# backend opens it at run time); glslang is linked straight against its DLLs,
# which avoids needing import libraries built for this compiler.
"$cxx" -std=c++20 -O1 -g -Wall -Wno-unknown-pragmas \
	-DGX_NO_GLES -DGX_VULKAN -DGXVK_GLSLANG \
	-I "$layer/include" -I "$layer/src" -I "$sdk/Include" -I "$root/GeneralsMD/Code/Main" \
	"$layer/src/d3d8gles.cpp" "$root/scripts/qa/vk-rig-test.cpp" \
	"$sdk/Bin/glslang.dll" "$sdk/Bin/glslang-default-resource-limits.dll" \
	-static-libgcc -static-libstdc++ -pthread \
	-o "$out/vk-rig-test.exe"

# Validation on and fatal. Only the SDK's layers: the overlay layers that
# game launchers and capture tools install machine-wide stay out of the run.
export PATH="$(cygpath -u "$sdk/Bin"):$PATH" # glslang.dll, the GLSL compiler
export GXVK_VALIDATION=1
export VK_LAYER_VALIDATE_SYNC=1 # synchronization validation as well
export VK_ADD_LAYER_PATH="$sdk/Bin"
export VK_LOADER_LAYERS_DISABLE='~implicit~'
"$out/vk-rig-test.exe" "$out" "${@:2}"

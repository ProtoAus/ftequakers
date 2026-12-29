# AMD FSR 3.1.4 upscaler (Vulkan)

Files from AMD's FidelityFX SDK, MIT licence (LICENSE.txt), built into the engine by `vk/vk_fsr3.cpp`:

- `include/`, `src/`: SDK v1.1.4 (c6efa6bf7f20), only what the FSR 3.1 upscaler and its Vulkan backend need. No frame generation.
- `ffx-api/`: headers of FSR SDK 2.4, unchanged. `vk/vk_fsr4.cpp` uses them to call AMD's own DLLs, which are not part of this repository and must not be added to it.
- `fsr3_shaders.h`: SPIR-V made from `src/backends/vk/shaders` by `tools/fsr/build-shaders.py`. Run that after changing a shader or updating the SDK, and commit the result.

## Changes to AMD's files

Lines marked `FTE` in the source. In short:

- `#include <FidelityFX/...>` became relative paths, so no build system needs an include path.
- `ffx_types.h`: context 256K (names are `wchar_t`, 4 bytes on Linux), 8 queued frames (the engine takes up to 8), smaller resource and pass limits.
- `ffx_vk.cpp`: no C++ runtime library (mutex, string conversion), no frame generation, no bindless tables, no debug labels. It uses the engine's pipeline cache. `GetDeviceCapabilitiesVK` reports only what the engine enabled, which is 16-bit maths at most, and fixed wave sizes. So every card runs the same shaders: no lookup-table Lanczos and no forced wave64. The effect context table is aligned as its type asks (`alignas(32)`); a new compiler's code crashed on AMD's layout.
- `ffx_fsr3upscaler_callbacks_glsl.h`: `rw_luma_history` is declared in its texture's format.
- `ffx_fsr3upscaler.cpp`: no pipelines for the debug view or the generated reactive mask.

16-bit shaders exist for the passes AMD's `ffx_fsr3upscaler_shaderblobs.cpp` uses them for, and no others: the 16-bit luma pyramid reads every pixel as black.

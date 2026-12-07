# Experimental Vulkan Super Resolution and DLAA

This branch tests NVIDIA NGX Super Resolution only. It does not implement Frame Generation or DLSS 5 3D-Guided Neural Rendering. Native Super Resolution (Quality), DLAA, missing-module fallback, resize, and renderer restart were exercised on Linux/Wayland on an RTX 2080 SUPER. The Windows x64 engine cross-build passed; building and running the Windows bridge is the next test. Base engine: `b01a63181accbe116edee3a7ebd92bc9f72d9cd4` (the exact tested base, not rebased to current main).

## Windows x64 smoke test

1. Use a separate, offline copy of a working World of Surf game install. The branch contains source, not game data, vendor DLLs or a compiled test client. Use the matching prebuilt test client if it was supplied separately, or build the branch's Vulkan client using the engine's normal Win64 build (`make -C engine FTE_TARGET=win64 m-rel` in a configured MinGW build environment with the engine dependencies and Vulkan headers). Copy `engine/release/fteqw64.exe` into the game copy as `ftesurf-vk-dlss.exe`; leave the stock executable alone.
2. Obtain the [NVIDIA DLSS SDK v310.9.16](https://github.com/NVIDIA/DLSS/releases/tag/v310.9.16) and Vulkan headers. In an **x64 Native Tools Command Prompt for Visual Studio 2022**, from the repository root, adjust these example paths:

   ```bat
   mkdir "C:\WOS-test\ngx"
   tools\dlss\build-sr-windows.cmd "C:\SDKs\DLSS-310.9.16" "C:\SDKs\Vulkan\Include" "C:\WOS-test\ngx\fte-ngx-sr.dll" && copy "C:\SDKs\DLSS-310.9.16\lib\Windows_x86_64\rel\nvngx_dlss.dll" "C:\WOS-test\ngx\"
   dumpbin /exports "C:\WOS-test\ngx\fte-ngx-sr.dll"
   ```

   Require a fresh x64 DLL exporting `FTE_NGX_GetAPI`, and use only the original NVIDIA-signed SR runtime beside it. MinGW is used for the engine, **not** to link NVIDIA's MSVC static library into the bridge. Do not download a bridge from an untrusted source.
3. Launch the test executable directly, not through the updater. Use absolute paths and no ReShade, proxy DLLs, or alternate Vulkan layers for this check:

   ```bat
   cd /d "C:\WOS-test"
   ftesurf-vk-dlss.exe -basedir "C:\WOS-test" -nohome -noupdate -condebug -window -vkdlss-module "C:\WOS-test\ngx\fte-ngx-sr.dll" -vkdlss-runtime "C:\WOS-test\ngx" +set cfg_save_auto 0 +set vid_renderer vk +set vid_multisample 0 +set vk_motion_preview 0 +set r_renderscale 1 +set r_taa 0 +set r_fxaa 0 +set lobby_enable 0 +set sv_public 0
   ```

   Load a local map. Confirm `vk_dlss 1` gives a `[DLSS SR] Quality iw×ih -> ow×oh` line with lower input resolution, and `vk_dlss 2` gives `DLAA` with equal input/output dimensions. In both modes require a correctly displayed scene. `vk_dlss 0` must restore normal rendering. Try one resize and `vid_restart`. Test without the module arguments (or with the module path deliberately nonexistent): Vulkan must still work. Test on SDR first and record the OS, GPU/driver, input/output and first build/runtime error or result. Share only redacted excerpts from a fresh run. `FTE_NGX_LOG=1` sends detailed module logs to stderr.

## Linux x86-64

Build the engine with its normal Linux Vulkan target. Build the optional companion with `bash tools/dlss/build-sr-linux.sh <DLSS-SDK-root> <Vulkan-include-dir> <output.so>`, using an official SDK. Copy its `lib/Linux_x86_64/rel/libnvidia-ngx-dlss.so.310.9.16` beside the companion and make the `libnvidia-ngx-dlss.so` symlink in that directory. Pass the module and runtime directory with the same two absolute path switches. `wlvk` is the tested renderer; `xvk` was not runtime-tested for NGX here.

## Limits

The mode defaults to off. It works only in eligible single-sample Vulkan main views; OpenGL and unsupported views retain the regular renderer. Motion is camera-only, so fast turns, moving models, the viewmodel and transparent or special materials need more quality work. This branch is for testing, not a player release. The vendor SDK and its runtime are not in the source tree; review their terms and the engine's GPL obligations before distributing a compiled bridge or NVIDIA DLLs.

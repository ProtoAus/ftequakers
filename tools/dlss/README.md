# Optional DLSS on Vulkan (bring your own files)

World of Surf can run NVIDIA DLSS Super Resolution and DLAA on its Vulkan renderer. It is an optional tech demo: neither the game nor this repository includes NVIDIA's files, and without them nothing is loaded and nothing changes. There is no Frame Generation.

You need an NVIDIA RTX card, the Vulkan renderer and `vid_multisample 0`.

## Setting it up

1. Make a folder called `dlss` beside the game's executable.
2. Put two files in it:

   | | Windows x64 | Linux x86-64 |
   |---|---|---|
   | The companion, built from `ngx_sr.c` here | `fte-ngx-sr.dll` | `fte-ngx-sr.so` |
   | NVIDIA's runtime, from the [DLSS SDK v310.9.16](https://github.com/NVIDIA/DLSS/releases/tag/v310.9.16) | `nvngx_dlss.dll` | `libnvidia-ngx-dlss.so.310.9.16`, and a symlink to it named `libnvidia-ngx-dlss.so` |

3. Start the game on Vulkan and set `vk_dlss`:

   | `vk_dlss` | Mode |
   |---|---|
   | 0 | Off (the default) |
   | 1 | Quality |
   | 2 | DLAA: full size, anti-aliasing only |
   | 3 | Balanced |
   | 4 | Performance |
   | 5 | Ultra Performance |

   The console prints a `[DLSS SR]` line with the input and output sizes, or the reason DLSS is not running.

DLSS replaces `r_taa`, `r_fxaa` and `r_upscale` for the main view while it runs. To use files from somewhere else, start the game with `-vkdlss-module <companion>` and `-vkdlss-runtime <folder>`, both absolute paths.

## Building the companion

It is a small bridge between the engine and NVIDIA's static library, so it has to be built against the SDK. Only use a companion you built yourself or got from someone you trust: it is a library the game loads.

Linux:

```sh
bash tools/dlss/build-sr-linux.sh <DLSS SDK folder> <Vulkan include folder> <game folder>/dlss/fte-ngx-sr.so
```

Windows, in an **x64 Native Tools Command Prompt for Visual Studio 2022** (MinGW builds the engine but cannot link NVIDIA's library):

```bat
tools\dlss\build-sr-windows.cmd "C:\SDKs\DLSS-310.9.16" "C:\SDKs\Vulkan\Include" "C:\WorldofSurf\dlss\fte-ngx-sr.dll"
```

The companion's interface has a version number (`engine/vk/vk_dlss_api.h`). The engine refuses a companion built for another version and says so.

## Limits

- Main view only, and not with MSAA. Views it cannot handle use the ordinary renderer.
- Motion vectors cover the camera, not moving models, so other players can ghost.
- `FTE_NGX_LOG=1` in the environment sends the companion's detailed log to stderr.

NVIDIA's SDK and runtime have their own licence, and the engine is under the GPL. Read both before giving anyone a compiled companion or NVIDIA's files.

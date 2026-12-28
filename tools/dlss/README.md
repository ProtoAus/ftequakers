# Optional DLSS on Vulkan (bring your own files)

World of Surf has two independent experimental Vulkan effects: **DLSS SR** (upscaling or DLAA) and **DLSS 5 NR** (Neural Rendering). Both default to Off. Neither includes Frame Generation. No NVIDIA software is bundled here.

## Where do I get the files?

**CachyOS / Linux x86-64:** [set up native DLSS](#native-linux-setup) for DLAA and Super Resolution in the Linux game. For Neural Rendering there is [one command](#neural-rendering-on-linux-proton) that sets up the Windows game under Proton. No Windows PC, full engine checkout or NVIDIA developer account needed.

**Windows x64:** try the [guided setup](#guided-setup-windows-x64) first. For manual installation use **Settings → Graphics → Get DLSS files** or the links below. The runtime buttons ask for confirmation before opening a download in your browser. The game never runs an installer.

**First, check the companion.** `fte-ngx-sr.dll` (Windows) or `fte-ngx-sr.so` (Linux) is the game's bridge, **not** an NVIDIA download. This repository provides [its source](ngx_sr.c) and build tools, not a prebuilt binary. If you don't have it, follow [the Windows NR build guide](#make-the-drop-in-folder-locally) or [the SR-only instructions](#building-the-companion) below. For NR you need the updated companion. Don't download an unrelated DLL with the same name.

| Choose the effect you want | Official runtime | What to put in `dlss` beside the executable |
|---|---|---|
| Neural Rendering, Windows x64 | [NVIDIA RTX Remix NR archive](https://d1oqksizpb0e3d.cloudfront.net/rtx-remix-ngx_sdk_dlnr@2.7z) (351 MiB) | Extract `lib/Windows_x86_64/rel/nvngx_dlssnr.dll` with [7-Zip](https://www.7-zip.org/) or equivalent. Use the release DLL, not the development or ARM build. |
| Super Resolution or DLAA, Windows x64 | [NVIDIA GitHub: nvngx_dlss.dll](https://raw.githubusercontent.com/NVIDIA/DLSS/v310.9.16/lib/Windows_x86_64/rel/nvngx_dlss.dll) (56 MiB) | `nvngx_dlss.dll` |
| Super Resolution or DLAA, Linux x86-64 | [NVIDIA GitHub: libnvidia-ngx-dlss.so.310.9.16](https://raw.githubusercontent.com/NVIDIA/DLSS/v310.9.16/lib/Linux_x86_64/rel/libnvidia-ngx-dlss.so.310.9.16) (57 MiB) | Keep the versioned file, then run `ln -s libnvidia-ngx-dlss.so.310.9.16 libnvidia-ngx-dlss.so` inside `dlss`. |

You don't need a copy of another game. You can use either effect independently. See [NVIDIA's SR licence](https://github.com/NVIDIA/DLSS/blob/v310.9.16/LICENSE.txt) and `LICENSE.txt` inside the NR archive before use. The NR URL comes from the RTX Remix [package list](https://github.com/NVIDIAGameWorks/dxvk-remix/blob/main/packman-external.xml) and [download host configuration](https://github.com/NVIDIAGameWorks/dxvk-remix/blob/main/scripts-common/packman/config.packman.xml).

## Native Linux setup

**For a fast RTX card, try Render scale 1x first.** It keeps the scene at full resolution and only smooths edges. If you need more frames, lower it to 0.67x. Neither is DLSS 5 Neural Rendering.

1. Close World of Surf. Use a current NVIDIA driver, Vulkan and the native Linux game (0.2.7 or newer). On CachyOS you need `python`, `gcc`, `bash` and `curl`. The helper does not install system packages.
2. [Save setup-linux.py](https://raw.githubusercontent.com/ProtoAus/ftequakers/main/tools/dlss/setup-linux.py) to Downloads. You can [inspect the code](setup-linux.py) first. Run it from a terminal **without sudo**:

   ```sh
   python3 -I ~/Downloads/setup-linux.py
   ```

3. Select the folder containing `ftesurf64` (no `.exe`) and confirm. You can also pass the folder as an argument. If you run from inside the game folder, it selects that folder. The helper downloads the NVIDIA runtime (57 MiB) plus about 3 MiB of build inputs, checks pinned SHA-256 hashes and builds only the companion. It does not change graphics settings.
4. Launch the game on Vulkan. In **Settings → Graphics**, set **NVIDIA DLSS** to **On** and pick a **Render scale**: lower for more FPS, 1x for smooth edges only. 0.2.11 and older have named modes instead, and need **Anti-aliasing** set to **Off** by hand. In a map the row says **Active** or why not, and the console prints a `[DLSS SR]` line with the render sizes.

If you already downloaded the Linux runtime, add `--runtime ~/Downloads/libnvidia-ngx-dlss.so.310.9.16`. Use `--check` to check local files without downloading. This checks the companion against its local build receipt, not against an NVIDIA signature. The installer refuses different files. To undo a fresh install, close the game and remove only the files it added under `dlss/`: `fte-ngx-sr.so`, `fte-ngx-sr.so.sha256`, `libnvidia-ngx-dlss.so.310.9.16` and `LICENSE-DLSS.txt`.

## Neural Rendering on Linux (Proton)

NVIDIA ships DLSS 5 Neural Rendering as a Windows DLL only, so the Linux game can't use it. [setup-proton-nr.py](setup-proton-nr.py) sets up the Windows game under Proton instead, in a folder of its own. **Experimental:** the game, the companion and DLSS SR are tested this way on an RTX 2080 SUPER, but Neural Rendering itself still needs a report from a card that supports it (RTX 50 series).

```sh
curl -fLO https://raw.githubusercontent.com/ProtoAus/ftequakers/main/tools/dlss/setup-proton-nr.py && python3 -I setup-proton-nr.py
```

1. Run it as yourself, **without sudo**. On CachyOS or Arch it offers to install the packages it lacks (`umu-launcher`, `clang`, `lld`, `mingw-w64-crt`, `mingw-w64-headers`, `7zip`).
2. It lists the downloads (about 450 MiB from World of Surf and NVIDIA), asks once, checks each file's SHA-256 and compiles the companion on your PC. Everything goes into `~/Games/WorldofSurf-NR`; add another folder to the command to change that.
3. Start **World of Surf (Neural Rendering)** from your app menu. It starts on Vulkan with Neural Rendering on Full. Change it in **Settings → Graphics**, where the line under **DLSS 5 NR** says **Active** or why not.

Your Steam libraries are found by themselves, so Counter-Strike: Source and Half-Life 2 textures work. The menu entry also updates the game when a new version is out. Settings, saves and sign-in are separate from your Linux install, which stays as it is. Run the script again to repair it, or with `--check` to only look. To remove it, delete the folder and `~/.local/share/applications/worldofsurf-nr.desktop`.

If it doesn't start or stays off, `proton.log` in that folder and `game/ftesurf/logs/qconsole.log` have the reason (look for `[DLSS NR]`).

### You added the Windows game to Steam yourself

That works too. It only lacks the three DLSS files, and one of them (`fte-ngx-sr.dll`) has to be built on your PC. The same script does it for the copy you have:

```sh
curl -fLO https://raw.githubusercontent.com/ProtoAus/ftequakers/main/tools/dlss/setup-proton-nr.py && python3 -I setup-proton-nr.py --files "/path/to/the folder with ftesurf64.exe"
```

1. Close the game and run the command. Add `--check` to only see what is missing or different.
2. In Steam open the game's **Properties → Compatibility** and pick **Proton-CachyOS** or **GE-Proton**. No launch options are needed. Don't set `PROTON_DISABLE_NVAPI` or `PROTON_HIDE_NVIDIA_GPU`.
3. In the game: **Settings → Graphics → DLSS 5 NR → Full**. If that row says **Vulkan only**, pick **Vulkan** under **Renderer** and restart video. Newer versions pick Vulkan by themselves when `nvngx_dlssnr.dll` is there and you never chose a renderer.
4. Load a map and [check that it does something](#is-it-doing-anything).

## Guided setup (Windows x64)

1. Close the game. [Download the engine source ZIP for patch 2672](https://github.com/ProtoAus/ftequakers/archive/refs/tags/patch-2672.zip) or use a trusted checkout of this repository. Extract the **whole ZIP** somewhere outside the game. You do not need to build the engine.
2. Open `tools\dlss` in the extracted folder. Double-click [`setup-windows.cmd`](setup-windows.cmd) and pick the game directory containing `ftesurf64.exe`, or drag that directory onto the script. Do not run as administrator.
3. Choose **Both**, **NR only** or **SR only**, check the download summary, then confirm. The helper can fetch the runtimes itself; don't download them separately first.
4. Start the game on Vulkan and open **Settings → Graphics**. Nothing is enabled automatically. [Try NR](#try-neural-rendering-windows-x64) or [turn on DLSS](#super-resolution--dlaa-windows-x64-or-linux-x86-64).

- Requires [PowerShell 7.4+](https://aka.ms/powershell) in Program Files. For NR or a first companion build also install [7-Zip](https://www.7-zip.org/) there.
- **No companion yet?** The helper finds Visual Studio 2022 or its [Build Tools](https://visualstudio.microsoft.com/vs/older-downloads/) with **Desktop development with C++** and the Windows SDK. It fetches pinned headers and the NGX library, builds the two-effect companion and tests its interface locally. This uses the full 351 MiB NR archive for its headers even when only installing SR. If you already have the archive, the command below reuses it. For a smaller SR-only developer build see [Building the companion](#building-the-companion).
- **Already have a trusted companion?** No compiler is needed. Setup leaves it alone. If the game says to update the companion, move the old `dlss/fte-ngx-sr.dll` somewhere safe with the game closed, then run setup again. Do not use an unknown DLL.
- The helper checks pinned SHA256 values before extracting, verifies the NVIDIA signature on each selected runtime and leaves the licence notices in `dlss`. It never replaces different files. To update a different version, back it up outside `dlss` first. A pre-existing companion is not automatically executed or verified. This setup is experimental and for personal use, not redistribution.

From the VS 2022 x64 Native Tools prompt, to reuse an existing archive and build the companion on a fresh install:

```bat
pwsh -NoProfile -File tools\dlss\setup-windows.ps1 -GameDir "C:\WorldofSurf" -Effect Both -BuildCompanion -NrArchive "C:\Downloads\rtx-remix-ngx_sdk_dlnr@2.7z"
```

Omit `-BuildCompanion` for a runtime-only install. Add `-WhatIf` to preview without downloading or writing. To uninstall, close the game and move the optional files you added out of `dlss`. Do not remove someone else's files.

## Try Neural Rendering (Windows x64)

1. Close the game. Copy the `dlss` folder beside the executable, **not** under `ftesurf` or a map folder. Already using SR? Back up your old companion, replace it with the NR-capable one and keep `nvngx_dlss.dll`.

   ```text
   dlss/
     fte-ngx-sr.dll      updated companion (supports both effects)
     nvngx_dlssnr.dll    NVIDIA Neural Rendering runtime, x64 release
     nvngx_dlss.dll      optional, only for SR / DLAA
   ```

2. Restart on Vulkan. In **Settings → Graphics**, choose **DLSS 5 NR → Subtle**, **Medium** or **Full**. Search `NVIDIA` to find all three green settings. No console commands needed.
3. For a quick comparison assign **Compare DLSS NR (hold)** under **Settings → Key bindings**. Hold that key during a run to see the original picture, then release to restore the effect. SR and your chosen intensity stay unchanged. NR continues processing for an instant switch, so turn NR Off instead if you're measuring performance.
4. Load a map. `Ready` means the driver offered the feature. `Active` means NVIDIA's library accepted the last frame, not that you can see a difference: [check that](#is-it-doing-anything). Otherwise look under the setting for the reason. After replacing files, restart the game. Off goes back to the normal image without changing SR or your render scale.

Use an RTX GPU and driver that support Neural Rendering, not just upscaling. The Windows x64 runtime is **not** a Linux `.so`. Only use trusted builds and authentic NVIDIA release binaries you have permission to use. Don't rename an SR DLL or install injectors. The game never downloads these files or searches unrelated games for them. An old SR companion will still work for SR, but cannot run NR.

### Is it doing anything?

Pick **Full** first. One [independent test](https://github.com/deepbeepmeep/WanGP/issues/2432) found that Full changes the picture by about 2 to 4% on average. Subtle asks for a third of that, which is hard to see even side by side. NR takes a few milliseconds a frame: a drop from 1000 to 190 fps is 4 ms.

Two seconds after you enter a map or change the setting, the console (and `ftesurf/logs/qconsole.log` with `-condebug`) says what reaches the screen:

```text
[DLSS NR] Full (intensity 1.00 of 1), Model A, network 0, on 2560x1440 (history reset)
[DLSS NR] Full, Model A, network 0: changes the picture by 3.1% on average, 14.0% at most (vk_dlss_nr_split 0.5 shows both)
```

**DLSS 5 NR model** (A, B or C) appears under DLSS 5 NR while it runs: three looks from NVIDIA's file, the same three as in RTX Remix. Which one suits depends on the map, so compare them there; the percentage under DLSS 5 NR goes with the chosen one. If it says **Run the DLSS setup again**, `fte-ngx-sr.dll` is older than this choice. `vk_dlss_nr_network` in the console picks NVIDIA's network: `0` their default, `1` their first one, `2` the light one that RTX Remix uses. Compare the frame rate as well as the picture.

`vk_dlss_nr_split 0.5` in the console shows the original left of a white line and Neural Rendering right of it, in one picture, for a screenshot. `0` turns that off. If the line says **the picture stays the same**, NR runs without an effect: please send us the log. These need a version newer than 0.2.17.

### Make the drop-in folder locally

From the x64 Native Tools Command Prompt for Visual Studio 2022, with the [DLSS SDK v310.9.16](https://github.com/NVIDIA/DLSS/tree/v310.9.16), Vulkan headers and NVIDIA's separate [NR package](https://d1oqksizpb0e3d.cloudfront.net/rtx-remix-ngx_sdk_dlnr@2.7z) extracted and their terms reviewed:

```bat
tools\dlss\prepare-nr-windows.cmd "C:\SDKs\DLSS-310.9.16" "C:\SDKs\Vulkan\Include" "C:\SDKs\NR" "C:\Temp\MyNRBuild"
```

The last path must not exist. This checks the NVIDIA runtime signature, builds the companion, then prepares `MyNRBuild\dlss` with the two DLLs and licence notices. It does not change your game. The NR package is the `ngx_sdk_dlnr` dependency in [RTX Remix](https://github.com/NVIDIAGameWorks/dxvk-remix/blob/main/packman-external.xml); it must have `include\nvsdk_ngx_helpers_dlssnr_vk.h` and `lib\Windows_x86_64\rel\nvngx_dlssnr.dll`. To build just the companion, add the NR package root as a fourth argument to `build-sr-windows.cmd` below.

`vk_dlss_nr` is 0/1/2/3 for Off/Subtle/Medium/Full, `vk_dlss_nr_model` 0/1/2 for Model A/B/C. Check `vk_dlss_nr_status` and `vk_dlss_status` separately. This integration needs validation on supported Windows hardware; a successful SDK compile or a diagnostic companion is not an image-quality test.

## Super Resolution / DLAA (Windows x64 or Linux x86-64)

You need an NVIDIA RTX card and the Vulkan renderer. `vid_multisample` is not used while DLSS runs.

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
   | 1 | On: the scene is drawn at `r_renderscale` and DLSS enlarges it to the window |

   `r_renderscale` (**Render scale** in Settings) can be anything from 0.33 to 1. 1 is full size, so DLSS only smooths edges (DLAA). In 0.2.11 and older `vk_dlss` has fixed sizes instead: 1 Quality (0.67), 2 DLAA (1), 3 Balanced (0.58), 4 Performance (0.5), 5 Ultra Performance (0.33).

   The console prints a `[DLSS SR]` line with the input and output sizes, or the reason DLSS is not running.

SR replaces `r_taa`, `r_fxaa` and `r_upscale` for the main view while it runs. To use files from somewhere else, start the game with `-vkdlss-module <companion>` and `-vkdlss-runtime <folder>`, both absolute paths.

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

The engine requests ABI 5 (ABI 4 plus the choice of NR model and network) first, then ABI 4 (SR and NR, with camera jitter), then ABI 2 (SR only). With an ABI 4 companion NR works, with Model A only. A companion built against the earlier ABI 3 experiment still offers SR but **must be rebuilt for NR**. The new companion supports ABI 2 for older engines. See `engine/vk/vk_dlss_api.h`.

NR gets render-resolution motion, depth and jitter even when SR supplies full-resolution colour. Two extra FP16 draws prepare a bounded SDR input and apply the change to the original scene, retaining highlights for the game's exposure and bloom. This is an experimental colour transform, not a promise of HDR display support. Changing SR quality or NR intensity resets NR history without recreating it at an unchanged display size.

### Windows companion build and ABI smoke test

From the VS 2022 x64 Native Tools prompt with the guided setup prerequisites, use `pwsh -NoProfile -File tools\dlss\ci-windows.ps1` to build in temporary storage, load the resulting DLL and exercise its API with both runtimes missing. No GPU needed. To keep a tested local copy, pass `-OutputDll` with a **new absolute DLL path**. The optional `-NrArchive` input is the original NVIDIA archive. `pwsh -NoProfile -File tools\dlss\test-setup.ps1` exercises the local file checks and rollback offline.

The manual [Windows check](../../.github/workflows/dlss-windows.yml) does not run on push and never publishes binaries. **Do not enable a hosted run unless NVIDIA has authorized this use of both SDKs.** See section 3 of each NVIDIA RTX licence supplement concerning cloud services. The local build does not require GitHub Actions.

### Checking NR parameters without a GPU

On Linux with both sets of headers, compile the companion and inline SDK helper against a small test double. Section garbage collection removes the unused SDK calls. The test checks the actual parameter names and values received at evaluation, including clearing jitter after a jittered frame. It does not load a model.

```sh
cc -std=gnu11 -O2 -ffunction-sections -fdata-sections -Wl,--gc-sections \
  -I"$VULKAN_SDK/include" -isystem "$DLSS_SDK/include" -isystem "$NR_SDK/include" \
  tools/dlss/test-nr-params.c -o check-nr-params
./check-nr-params
```

## Limits

- Main view only, and not with MSAA. Views it cannot handle use the ordinary renderer.
- Motion vectors cover the camera, not moving models, so other players can ghost.
- `FTE_NGX_LOG=1` in the environment sends the companion's detailed log to stderr.

### Before distributing anything

This is a personal build path, not clearance to mirror a runtime or ship a compiled companion. The [SR SDK licence](https://github.com/NVIDIA/DLSS/blob/v310.9.16/LICENSE.txt) and the NR archive's `LICENSE.txt` cover incorporated object code under conditions (§§1–2), prohibit standalone SDK distribution (§4b), and restrict imposing open-source terms on the SDK (§4e). Review those terms alongside the engine's GPL before packaging anything. The RTX supplement also limits cloud use (§3) and requires [notice to NVIDIA](https://developer.nvidia.com/sw-notification) before commercial release (§4). Direct players to the original downloads until distribution terms are resolved.

# AMD FSR 4 on Vulkan

FSR 1 and FSR 3.1 are built into the game and need nothing extra. **FSR 4** is AMD's machine learning version. It needs the 64-bit Windows game, Vulkan and two files from AMD. AMD lists the Radeon RX 9000, 7000 and discrete RX 6000 cards and some Ryzen chips as supported. **Experimental:** nobody has confirmed it on a real Radeon yet.

## The easy way

1. **Settings, Graphics** in the main menu, with **Renderer** on Vulkan.
2. **Get FSR 4**: click **Install**. The game downloads both files (36 MB) from AMD's GitHub, checks their SHA-256 and puts them in the `fsr` folder next to the game.
3. Click **Turn on**. It picks FSR 4, sets Anti-aliasing to Off and restarts video.

The row is only there when your graphics card is a Radeon and the files are missing. The line under **Upscaler** says what really runs. On a card without FSR 4, AMD's files run FSR 3.1 instead.

## By hand

Put both files in a folder named `fsr` next to `ftesurf64.exe`, then start the game and pick FSR 4 under Upscaler. Anti-aliasing must be Off.

| File, FSR SDK 2.4.0 | SHA-256 |
|---|---|
| [amd_fidelityfx_loader_vk.dll](https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/7539ae8b6568ad29ed78a753404351daf3b5cca7/Kits/FidelityFX/signedbin/amd_fidelityfx_loader_vk.dll) | `38a56a01fb3565c0757d9f5c1e4e69de4b65e5f2e5769b323b200dc1f142bab9` |
| [amd_fidelityfx_upscaler_vk.dll](https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/7539ae8b6568ad29ed78a753404351daf3b5cca7/Kits/FidelityFX/signedbin/amd_fidelityfx_upscaler_vk.dll) | `4a7e895af6e0b615d40a84d59eb8c2b1054ad91cdd0c739567940270d51bdab7` |

To remove FSR 4, close the game and delete the `fsr` folder.

These are AMD's files, under [AMD's licence](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/blob/7539ae8b6568ad29ed78a753404351daf3b5cca7/Kits/FidelityFX/docs/license.md). They are not in this repository.

## If it doesn't work

Type `vk_fsr_status` and `vk_fsr4_status` in the console. They say what runs and what is missing. A bug report should have both lines, your card and your driver version.

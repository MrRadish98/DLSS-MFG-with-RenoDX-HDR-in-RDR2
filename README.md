# DLSS-G for RDR2 (ReShade addon)

Adds **NVIDIA DLSS Frame Generation** (2x, and 3x/4x on RTX 50) to **Red Dead Redemption 2 on Vulkan**.
It is built to run **together with RenoDX's `renodx-rdr2vk` HDR addon**.

> **Status: experimental, not yet tested in-game.** The code passes a full compile-and-link check (MinGW) and follows NVIDIA's Streamline
> "manual hooking" guide step by step. It has not been run on a real RTX GPU in RDR2 yet. Expect to
> read `ReShade.log` and adjust settings. Story mode only: never use ReShade addons in Red Dead Online.

## Requirements

| | |
|---|---|
| GPU | GeForce RTX 40 or 50 series (DLSS-G does not run on RTX 20/30). 3x and above need RTX 50. |
| Driver | A current NVIDIA driver, with **hardware-accelerated GPU scheduling** turned on in Windows. |
| ReShade | **6.8.0 or newer, "with full add-on support"**, installed for **Vulkan**. |
| Game settings | Graphics API **Vulkan**. Upscaling **DLSS** (any quality). In-game **V-Sync off** (DLSS-G does not support V-Sync on Vulkan). |
| Streamline | The runtime DLLs from NVIDIA's [Streamline SDK](https://github.com/NVIDIA-RTX/Streamline/releases) 2.14.x (the install script fetches them). |

DLSS-G takes its depth buffer and motion vectors from the game's own DLSS upscaler.
**With DLSS off in the game menu there is nothing to generate from, and the addon does nothing.**

## Install

1. Install ReShade (full add-on support) for `RDR2.exe` and pick **Vulkan**.
2. Get `dlssg-rdr2.addon64`. Either take it from a build (see *Building*), or download the `dlssg-rdr2` artifact from this repository's GitHub Actions run.
3. Run the install script from the same folder. It copies the addon and puts the Streamline DLLs in `<game>\dlssg-rdr2\`:
   ```powershell
   powershell -ExecutionPolicy Bypass -File .\install.ps1 -GameDir "D:\SteamLibrary\steamapps\common\Red Dead Redemption 2"
   ```
   To do it by hand instead, copy these files from the Streamline SDK zip (`bin\x64\`, **not** the `development` folder) into `<game>\dlssg-rdr2\`:
   `sl.interposer.dll`, `sl.common.dll`, `sl.dlss_g.dll`, `sl.reflex.dll`, `sl.pcl.dll`, `nvngx_dlssg.dll`.
4. Optional: install `renodx-rdr2vk.addon64` the usual way (next to `RDR2.exe`) and follow the instructions of the RenoDX build you use:
   * **RenoDX beta** (issue #630): Windows HDR on, game HDR **off**, borderless window works. Borderless is also the safest mode for frame generation.
   * **RenoDX main build**: exclusive fullscreen and game HDR on.
   The beta turns the game's SDR output into HDR itself. That path has not been tested with this addon yet; if colours look washed out or the game crashes at start, send `ReShade.log`.
5. Start the game. Open the ReShade menu (Home, or End if you moved it off the Rockstar overlay key as RenoDX recommends), go to **Add-ons** and expand **DLSS-G for RDR2**. The status block shows each stage.

Toggle frame generation in game with **F9** (set by `ToggleKey`).

## How it works

```
                 without the addon                         with the addon
RDR2 ─► vulkan-1 ─► ReShade(+RenoDX) ─► driver     RDR2 ─► [hooks] ─► Streamline DLSS-G ─► vulkan-1 ─► ReShade(+RenoDX) ─► driver
                                                               ▲
                                          NGX DLSS call ───────┘ depth + motion vectors + jitter
```

* **Vulkan loader hooks** (`vk_hooks.cpp`). ReShade loads the addon inside the game's `vkCreateInstance`. The addon then hooks `vulkan-1.dll`. Only calls coming from `RDR2.exe` are redirected; Streamline, NGX, ReShade and other addons get the untouched functions.
* **Device setup** (`sl_bridge.cpp`). This uses Streamline 2.14 in *manual hooking* mode. `slInit` runs before the game creates its device. The game's `vkCreateDevice` then gets the queues, extensions and features DLSS-G, Reflex and PCL ask for (`slGetFeatureRequirements`). That includes a native optical-flow queue on RTX 40/50 when available. After that, `slSetVulkanInfo` is called.
* **Swap chain**. `vkCreateSwapchainKHR`, `vkAcquireNextImageKHR`, `vkQueuePresentKHR` and the rest go through Streamline's proxies. That is the same place a game with built-in DLSS-G puts them. Streamline then calls `vulkan-1.dll`, so ReShade and RenoDX see the real swap chain and every frame, exactly as in a game that ships DLSS-G.
* **Inputs** (`ngx_hooks.cpp`, `input_copy.cpp`). RDR2 calls NVIDIA NGX for DLSS upscaling. The addon hooks `_nvngx.dll` to read the depth buffer, motion vectors, jitter, motion-vector scale and DLSS flags. A small compute pass copies depth and motion vectors into addon-owned images right after the DLSS call. They are then tagged for DLSS-G together with the camera constants.
* **Latency**. Reflex is required by DLSS-G. PCL markers and Reflex sleep are placed around the game's present.

### Why it works with RenoDX (rdr2vk)

`renodx-rdr2vk` replaces RDR2's tonemap and output shaders in Vulkan pipelines. It does not touch the swap chain or NGX.
DLSS-G sits **in front of** ReShade, so:
* RenoDX's shaders still render the game's frame, into the image DLSS-G hands the game. That image has the game's own HDR10 format.
* DLSS-G interpolates the final HDR10 frames and presents through ReShade. ReShade effects and the overlay are applied to every shown frame, real and generated.
* RenoDX's pipeline-layout changes also apply to Streamline's internal layouts. This happens in every native DLSS-G game running RenoDX too.

The addon refuses to run if another Streamline is already in the process (OptiScaler FG, other FG addons). Use one frame generation mod at a time.

## Settings

All settings live in `ReShade.ini`, section `[DLSSG_RDR2]`. Most can be changed in the ReShade overlay.

| Key | Default | Meaning |
|---|---|---|
| `Enabled` | 1 | Master switch (restart). |
| `FrameGeneration` | 1 | DLSS-G on/off at runtime. |
| `Multiplier` | 2 | 2 = 2x, 3 = 3x, 4 = 4x (3x+ needs RTX 50). |
| `ReflexMode` | 1 | 1 = On, 2 = On + Boost. |
| `ReflexSleep` | 1 | Reflex sleep after each present (lower latency). |
| `ReflexFpsLimit` | 0 | Cap on rendered FPS through Reflex (0 = off). |
| `InputMode` | 0 | 0 = copy (recommended), 1 = tag game images and copy right away, 2 = tag game images and read them at present. |
| `InputLayout` | 5 | Vulkan layout of the DLSS inputs: 5 = SHADER_READ_ONLY_OPTIMAL, 1 = GENERAL, 4 = DEPTH_STENCIL_READ_ONLY_OPTIMAL. |
| `DepthInverted` | -1 | -1 = from the game's DLSS flags, 0 = normal, 1 = inverted (reversed-Z). |
| `CameraFOV`, `CameraNear`, `CameraFar` | 60, 0.05, 15000 | Used for the approximate projection DLSS-G asks for. |
| `MenuDetection` | 1 | Let DLSS-G pause in full screen menus. |
| `ShowOnlyGenerated` | 0 | Debug view. |
| `QueueParallelism` | 0 | 1 = DLSS-G blocks no client queues (experimental). |
| `ToggleKey` | 0x78 | Virtual key code for the toggle (F9). 0 = none. |
| `NativeOpticalFlow` | 1 | Use the GPU's optical flow queue when present (restart). |
| `StreamlineDir` | `dlssg-rdr2` | Folder with the Streamline DLLs, relative to the game folder (restart). |
| `StreamlineLogLevel` | 1 | 0 off, 1 default, 2 verbose; the log is written into that folder (restart). |
| `VerifySignature` | 1 | Only load Streamline DLLs signed by NVIDIA (restart). |
| `AllowOTA` | 0 | Let Streamline download newer NVIDIA plugins (restart). |
| `GameModules` | `RDR2.exe` | Modules whose Vulkan calls are routed through Streamline (restart). |

## Troubleshooting

Look in `ReShade.log` (next to `RDR2.exe`) for lines starting with `[DLSSG]`, and in the Streamline log in `<game>\dlssg-rdr2\`.

| Symptom | What to check |
|---|---|
| "Streamline files missing" | The six DLLs are not in `<game>\dlssg-rdr2\`. |
| "DLSS-G unavailable" | GPU older than RTX 40, outdated driver, or hardware-accelerated GPU scheduling off. |
| "DLSS inputs: none this frame" during gameplay | Set the game's upscaling to DLSS. |
| DLSS-G status "Reflex not detected" | Update the driver. Make sure no other Reflex/latency tool is injecting (e.g. a separate NVAPI hook). |
| DLSS-G status "camera constants invalid" | Report the log; try `DepthInverted=0/1` and different `CameraFOV`. |
| Generated frames show garbage or smearing | Try `InputMode=1` or `2`, then `InputLayout=1`. Make sure the in-game motion blur is off. |
| HUD/subtitles shimmer in generated frames | Expected: RDR2 gives no HUD-free image, so DLSS-G interpolates the HUD too. |
| Crash entering exclusive fullscreen | Use borderless (works with the RenoDX beta, which needs game HDR off). Report the log. |
| Game does not start | Set `Enabled=0` to confirm it is this addon, then send `ReShade.log`. |

## Known limitations

* **No HUD-less buffer.** RDR2 does not render the scene without UI anywhere DLSS-G could use, so the HUD is interpolated with the scene.
* **Camera matrices are approximated.** RDR2 does not give its camera to DLSS. DLSS-G gets a projection built from `CameraFOV/Near/Far` and "no camera change" between frames. Camera motion comes only from the motion vectors, the same approach most injected frame generation uses.
* **No V-Sync** with DLSS-G on Vulkan (NVIDIA limitation). Use `ReflexFpsLimit` or G-SYNC.
* The game's DLSS must be on. DLAA works if you force it through a DLSS override (the game still calls DLSS).

## Building

The addon calls C++ interfaces of ReShade and NVIDIA NGX, so it **must be built with MSVC (x64)**.

* **GitHub**: push the repository and the `build` workflow produces `dlssg-rdr2.addon64` as an artifact. Pushing a `v*` tag also creates a release zip.
* **Locally** (Visual Studio 2022 or newer, CMake 3.24+):
  ```
  cmake -S . -B build -A x64
  cmake --build build --config Release
  ```
  The output is `build\Release\dlssg-rdr2.addon64`.

CMake downloads the Streamline 2.14.16 headers (incl. NGX headers), Vulkan-Headers and MinHook. The ReShade 6.8.0 API headers and the matching Dear ImGui header are in `third_party/`.
The SPIR-V for the copy shader is pre-generated in `src/shaders/copy_inputs_spv.h`. Rebuild it with `scripts/compile_shaders.ps1` (or `.sh`) after editing `shaders/copy_inputs.comp`.

## Credits

* [ReShade](https://github.com/crosire/reshade) by crosire, the addon API.
* [RenoDX](https://github.com/clshortfuse/renodx) (rdr2vk by Musa), the HDR mod this is meant to sit beside.
* [NVIDIA Streamline](https://github.com/NVIDIA-RTX/Streamline) and DLSS Frame Generation.
* [MinHook](https://github.com/TsudaKageyu/minhook) by Tsuda Kageyu.

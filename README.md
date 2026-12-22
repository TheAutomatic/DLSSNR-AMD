# DLSSNR-AMD

Runs the neural rendering (NR) model of NVIDIA DLSS 5 in games on AMD RDNA4 graphics cards. Windows also offers
experimental support for RDNA3 and RDNA3.5.

- The network is reimplemented as Vulkan compute shaders; on Windows their machine code can also run on D3D12.
- The model is not included. The installer extracts it from your own copy of `nvngx_dlssnr.dll`.
  Version 310.9.16 holds two models: `CC_SMALL_FP8`, its default and faster, and `CC_SILVER_AARDWOLD`, the model
  of 310.8.0, so from 310.9.16 alone the installer installs both. Since 0.0.6-linux-preview (Linux) and
  0.0.6-win-preview-alpha (Windows) `CC_SMALL_FP8` runs by default; `CC_SILVER_AARDWOLD` stays selectable
  (see [The model](#the-model)). Since 0.0.7 the networks carry the names in NVIDIA's DLL -
  `CC_SMALL_FP8` and `CC_SILVER_AARDWOLD` - and all of them can be switched in game.
  Since 0.0.8.3 `CC_SILVER_AARDWOLD_OPTIMIZED` can be chosen as well
  ([CC_SILVER_AARDWOLD_OPTIMIZED](#cc_silver_aardwold_optimized-optional)), which replaces
  `CC_SILVER_AARDWOLD_INT4_MIXED`, and since 0.1.0
  `CC_SMALL_FP8_OPTIMIZED` ([CC_SMALL_FP8_OPTIMIZED](#cc_small_fp8_optimized-optional)), which replaces
  `CC_SMALL_FP8_EXPERIMENTAL`.
- The Linux build with `CC_SMALL_FP8`, on an RX 9070 XT, checked against NVIDIA's own `nvngx_dlssnr.dll`
  310.9.16 run on an RTX 5090 through NGX, the same way as below. Single frames: PSNR 49.15 dB at 1080p,
  49.40 dB at 1440p and 50.59 dB at 4K, SSIM 0.997. Moving sequences: PSNR 50.6-52.3 dB at 1080p,
  51.2-52.4 dB at 1440p and 52.2-53.1 dB at 4K, SSIM 0.998, and the output changes from frame to frame by
  about as much as NVIDIA's. Method, pictures and data:
  [docs/ngx-verification/310.9.16](docs/ngx-verification/310.9.16/NGX-VERIFICATION.md).
- The Linux build with `CC_SILVER_AARDWOLD`, on an RX 9070 XT, checked against NVIDIA's own `nvngx_dlssnr.dll`
  310.8.0 run on an RTX 5090 through NGX (the way a game calls it), with the same input and settings.
  Single frames: PSNR 45.56 dB at 1080p, 47.99 dB at 1440p and 49.06 dB at 4K (higher is closer; the input frame
  itself scores 26-29 dB), SSIM 0.996-0.997 (1 = identical); NVIDIA's DLL gives byte-identical output
  from run to run, so the difference is between the two implementations, not noise. Moving sequences
  with motion vectors and history (a still scene, a moving object, a panning camera, and NR after an
  upscaler; 10 frames each): PSNR 46.3-47.0 dB at 1080p, 50.1-50.9 dB at 1440p and 51.1-51.6 dB at 4K,
  SSIM 0.997-0.998, and the output changes from frame to frame by about as much as NVIDIA's. Method,
  pictures and data: [docs/ngx-verification/310.8.0](docs/ngx-verification/310.8.0/NGX-VERIFICATION.md).
- **Tested only on an RX 9070 XT.**
- **RDNA3 and RDNA3.5, Windows only, experimental:** `CC_SMALL_FP8`, `CC_SMALL_FP8_OPTIMIZED` (all three Optimized layers levels),
  `CC_SILVER_AARDWOLD` and `CC_SILVER_AARDWOLD_OPTIMIZED` (all four Optimized layers levels), thanks to
  [TheAutomatic](https://github.com/TheAutomatic) and
  to [mauri870](https://github.com/mauri870), whose
  [DLSSNR-RDNA3](https://github.com/mauri870/DLSSNR-RDNA3) port it builds on. Tried on few machines; expect more
  problems than on RDNA4, and for now it may not match the stability and performance of DLSSNR-RDNA3 (see
  [Windows](#windows)).
- **Also worth a try:** [TheAutomatic/dlss-5-amd-project](https://github.com/TheAutomatic/dlss-5-amd-project)
  (OptScaler(NR)), an OptiScaler-based project with several NR backends.

This is an independent project. It is not affiliated with, endorsed by or supported by NVIDIA or
AMD. DLSS is a trademark of NVIDIA Corporation.

## Before you use it

This is an early project (version 0.x) and its testing is limited:

- one graphics card, one Linux desktop, Mesa 26.2 and GE-Proton;
- a small number of games, at a few resolutions and settings;

Other cards, drivers, Proton versions, distributions and games have not been tested. Expect problems:
games that fail to start or crash, visual artifacts, settings that do not behave as described, or
performance that differs from the numbers below. Problems are fixed as they are found, and the project
will keep changing, including in ways that break earlier setups.

- The installer puts DLLs into the game folder. Keep a backup of anything you care about; `remove`
  deletes what was installed.
- **Do not use it in online games with anti-cheat.** Injected DLLs can get an account banned.
- It is provided as is, without warranty (see [LICENSE](LICENSE)).

If something goes wrong, please open an issue with the game, the route, your card and driver, and
these logs:

- `dlssnr-amd.log` and `OptiScaler.log` or `ReShade.log` (whichever route you use), all in the game
  folder. On Windows, option 7 of `install.bat` puts them into one zip.
- On Linux, if you can, a Proton log as well: set the game's launch options in Steam to
  `PROTON_LOG=1 %command%`, run the game until the problem shows, and attach `steam-<appid>.log` from
  your home folder.

## Status

| Platform | Needs | State |
| --- | --- | --- |
| **Linux** (Steam / Proton) | Mesa 26.2 or newer, a recent Proton | The main version, used in games. |
| **Windows** | A recent AMD Software | The same features as Linux; close to Linux in speed with ACO's machine code. |

Linux requires an RDNA4 card. Windows also runs on RDNA3 and RDNA3.5 (experimental; they lack the FP8 matrix
instructions, and their network runs FP16 in place of FP8). Older cards are not supported.

<a id="windows"></a>
<a id="windows-experimental-preview"></a>

**Windows:** in DirectX 12 games NR can run on the game's own device (D3D12 passthrough, NR Control's Network
page); otherwise DirectX 10/11/12 games run it on a Vulkan device of its own on the same card, with the frames handed
across on the GPU (the Vulkan bridge). Vulkan games run NR on their own device; DirectX 9 games run on Vulkan through
DXVK. The network ships as machine code made in advance with Mesa's ACO compiler
(the Linux driver's) and runs about as fast as on Linux. When the AMD driver cannot take it, NR Control and
`dlssnr-amd.log` say why; RDNA4 then runs the network compiled by the AMD driver (slower, and without the two
`_OPTIMIZED` networks), RDNA3 and RDNA3.5 have no NR.

## Performance

`CC_SMALL_FP8` and `CC_SMALL_FP8_OPTIMIZED` (310.9.16), GPU time of the network per frame on an RX 9070 XT
(network only). Linux **measured in game**: `CC_SMALL_FP8` with v0.0.6-linux-preview; `CC_SMALL_FP8_OPTIMIZED`'s
Quality with 0.0.8 as `CC_SMALL_FP8_EXPERIMENTAL`, which it replaces at the same speed, its
Performance and Ultra Performance with 0.1.0. Windows with the driver's own compiler from
an earlier pull request; Windows with ACO's machine code not measured (it runs the
same machine code as Linux):

| | 1080p | 1440p | 4K |
| --- | --- | --- | --- |
| Linux, `CC_SMALL_FP8` | 3.27 ms | 5.53 ms | 12.67 ms |
| Linux, [`CC_SMALL_FP8_OPTIMIZED`](#cc_small_fp8_optimized-optional), Quality (the default) | 2.90 ms | 4.84 ms | 11.09 ms |
| Linux, [`CC_SMALL_FP8_OPTIMIZED`](#cc_small_fp8_optimized-optional), Performance | 2.70 ms | 4.47 ms | 9.78 ms |
| Linux, [`CC_SMALL_FP8_OPTIMIZED`](#cc_small_fp8_optimized-optional), Ultra Performance | 2.46 ms | 4.31 ms | 9.24 ms |
| Windows, `CC_SMALL_FP8`, the driver's own compiler | 4.673 ms | 7.982 ms | 16.940 ms |
| Windows, `CC_SMALL_FP8`, [ACO's machine code](#windows) (the default) | about the same as Linux | about the same as Linux | about the same as Linux |
| Windows, [`CC_SMALL_FP8_OPTIMIZED`](#cc_small_fp8_optimized-optional), [ACO's machine code](#windows) | about the same as Linux | about the same as Linux | about the same as Linux |

`CC_SILVER_AARDWOLD` (310.8.0), GPU time of the network per frame on an RX 9070 XT (network only), **measured in
game** as the log shows it: Linux `CC_SILVER_AARDWOLD` with v0.0.3, [`CC_SILVER_AARDWOLD_OPTIMIZED`](#cc_silver_aardwold_optimized-optional) with 0.0.8.3 (its Optimized
layers levels); Windows with v0.0.4-win-preview on AMD Software 26.9.2:

| | 1080p | 1440p | 4K |
| --- | --- | --- | --- |
| Linux | 5.60 ms | 9.70 ms | 21.89 ms |
| Linux, [`CC_SILVER_AARDWOLD_OPTIMIZED`](#cc_silver_aardwold_optimized-optional), Quality | 4.89 ms | 8.44 ms | 18.77 ms |
| Linux, [`CC_SILVER_AARDWOLD_OPTIMIZED`](#cc_silver_aardwold_optimized-optional), Balanced | 4.55 ms | 8.08 ms | 18.21 ms |
| Linux, [`CC_SILVER_AARDWOLD_OPTIMIZED`](#cc_silver_aardwold_optimized-optional), Performance | 4.40 ms | 7.70 ms | 17.32 ms |
| Linux, [`CC_SILVER_AARDWOLD_OPTIMIZED`](#cc_silver_aardwold_optimized-optional), Ultra Performance (the default) | 4.20 ms | 7.55 ms | 16.90 ms |
| Windows, the driver's own compiler | 7.21 ms | 12.59 ms | 27.32 ms |
| Windows, [ACO's machine code](#windows) (the default) | about the same as Linux | about the same as Linux | about the same as Linux |
| Windows, [ACO's machine code](#windows), [`CC_SILVER_AARDWOLD_OPTIMIZED`](#cc_silver_aardwold_optimized-optional) | about the same as Linux | about the same as Linux | about the same as Linux |

## Supported games

Linux and Windows have the same routes:

| Game uses | Route |
| --- | --- |
| **DirectX 12 / 11** | `optiscaler` if the game has a DLSS, FSR or XeSS option, otherwise `reshade-feeder` |
| **DirectX 10** | `reshade-feeder` |
| **DirectX 9** | `reshade-feeder-dx9` |
| **Vulkan** | `optiscaler` if the game has a DLSS, FSR or XeSS option, otherwise `reshade-feeder-vulkan` |
| OpenGL | not supported |

- **`optiscaler`**: for games with a DLSS, FSR or XeSS option, with the game's own motion vectors. 64-bit games
  only. The original [OptiScaler](https://github.com/optiscaler/OptiScaler) (shipped unchanged) does the
  upscaling and frame generation, and this project's NR runs as an OptiScaler plugin (`dlssnr-amd.asi`) on
  DirectX 12, DirectX 11 and Vulkan games (since 0.0.8 on Linux, 0.0.8.1 on Windows; up to 0.0.7 this route
  was [OptiScaler-NR](https://github.com/wilsjo2/OptiScaler-DLSSNR-PreSR-Multipass) with this project as its
  DLSS-NR backend).
- **`standalone`** (Windows x86_64 only): for 64-bit DirectX 11/12 and Vulkan games, video players, Magpie or
  capture viewers without OptiScaler or ReShade. Runs guide-less RenoDX NR directly at Present via `dxgi.dll`
  / `vulkan-1.dll` (`vk-override\`) loading `dlssnr-amd.asi`, with NR Control on End.
- **`reshade-feeder`**: for other DirectX 10/11/12 games. Runs through ReShade; motion is estimated from
  the picture by a ReShade shader, or guide-less NR can run directly at Present via `[DlssNr] DirectPresent`
  (`auto` by default when `DLSS5_Feed.fx` is not loaded, or `always`).
- **`reshade-feeder-vulkan` / `reshade-feeder-dx9`**: for Vulkan and DirectX 9 games. DirectX 9 games
  run on Vulkan through DXVK, and ReShade is loaded as a Vulkan layer underneath it.
  `reshade-feeder-dx9` also sets the depth direction old DirectX 9 games use.

## NR Control (OptiScaler route)

End opens NR Control, this project's NR menu, drawn over the game's DirectX 11, DirectX 12 or Vulkan swap chain
(another key: `[NRControl] MenuKey`). Nothing to set up. Changes apply in game within about a second and are kept in
`dlssnr-amd.ini`. It holds every NR setting; OptiScaler's own menu (Insert) only drives upscaling and frame
generation. The ReShade routes have the same pages on ReShade's Add-ons page (plus Motion vectors and Language).

- **NR settings**: the processing ([RenoDX style](#renodx-style) or [wilsjo2 style](#wilsjo2-style)), the network,
  [Frame reuse](#frame-reuse-optional), the place (at Present, the default, or before or after the upscaler; on the
  ReShade routes always Present) and its settings, and Engine data (what the game hands NR).
- **Network**: the networks and their options (model, Optimized layers, Style grade acceleration, hotkey, residency,
  Memory Guard, OSD). At its foot the
  **Layers** switch, off by default: on, NR can be several layers, each a complete NR run with its own processing,
  network, place and settings (the NR chain page). For ordinary stacking use Passes, not layers.
- **Preprocess**, **HUD FIX** (keeps the game's HUD as it is at Present; off by default), **Hotkeys** (every key NR
  reads, press a key to assign it), **Screenshot** (F5: the same frame without and with NR).
- **Compare**: NR off against NR on, side by side or with a split line, with a zoom and debug views.
- **Diagnostics**: cost, video memory, residency, an event timeline, and Copy a report (to the clipboard and
  `dlssnr-amd\nr-report.txt`; nothing is sent anywhere).
- **Status**: what NR does and costs (the network and its processing apart); video memory by network and use.
- The header has the **Neural Rendering** switch (F6: NR off or on for this run); the footer NR's GPU time and the
  upscaling.

## Languages

NR Control (OptiScaler route) and the Add-ons page (ReShade routes) take their texts from a language file in
`dlssnr-amd\lang` in the game folder, chosen on NR Control's NR Control page or on the Add-ons page's Language
page. Any language can be added: copy `English.txt` there (every text of the menus, made from the program), name
the copy after the language and translate the text after each `msgstr`. On the OptiScaler route a font that has the
language's letters can be named in the file (`@font`); the ReShade routes use ReShade's own font (ReShade's
settings, Font). The file is read again each time it is saved, so the translation can be checked in the game;
`README.txt` in that folder explains it step by step.

## RenoDX style

The processing around NR - how the picture is handed to the network and how its result is put back - as
[RenoDX's DLSS5 add-on](https://github.com/PEQHUB/RenoDX-DLSS5-Generic) v8.5.0-rc10 does it, with RenoDX's own
shaders. The NR network itself is the same. It is the default processing on every route (the installer asks;
`--wilsjo2` on Linux or `-RenoDX off` on Windows chooses the other), and NR Control switches it in game. Its
settings keep RenoDX's names, defaults and ranges:

- **Network**: Intensity, Style, Local tone, Local structure, Skin structure, automatic mask, new noise every frame,
  Pre history and Post history (diagnostic).
- **Passes**: legacy (up to 4, or 30 unlocked; passes 2 and later with their own strengths and network settings) or
  fast (Interleaved, Extrapolation, Feedback, Hybrid or Edit strength).
- **Composition**: colour and transfer strength, chroma clamp, transfer mode, highlight guard, Detail stability (Off
  by default), black restore and pedestal, codec.
- **Resolution**: the network's resolution, following the render resolution, upsampling.
- **Peripheral compression**: the centre at full resolution, the surround compressed, as in the wilsjo2 style; NR's
  change is enlarged back edge-aware (the default) or bilinear.
- **Adjust NR's look**: brightening, darkening, colour, hue, shadows / midtones / highlights, large-scale tone and
  fine detail, halos, temporal smoothing.
- **Encoding**: how the picture's values are read (SDR, linear, PQ; units and white points for HDR) and the divisor.
- **Guides**: depth and motion vectors.

## wilsjo2 style

The processing around NR of [OptiScaler-NR](https://github.com/wilsjo2/OptiScaler-DLSSNR-PreSR-Multipass)
(wilsjo2's OptiScaler fork, which the OptiScaler route used up to 0.0.7), ported to this project. The NR network
itself is the same. It is the other processing on every route (`--wilsjo2` on Linux, `-RenoDX off` on Windows at
install, or NR Control in game); on the ReShade routes it is these routes' own processing (`[DlssNr]`). Its settings
keep OptiScaler-NR's `[DlssNr]` names, defaults and ranges:

- **Network**: Style, Intensity, Local structure, Local tone, Skin structure, Character mask, new noise every frame,
  Pre history and Post history (diagnostic).
- **Passes**: legacy (up to 3, or 30 unlocked; each pass its own values) or fast.
- **Composition**: detail strength, colour strength, highlight guard, HDR mapping (ReversibleMode), restore sharpness.
- **Resolution**: model resolution from 25 % to 200 % (above 100 % supersampling, with a choice of filters), how the
  picture is made smaller and how the result is enlarged.
- **Peripheral compression**: the centre at full resolution, the surround compressed; the centre's and the work
  area's size and position.
- **Exposure**: the white point from the game's exposure, set by hand, or metered automatically, with trims and
  highlight protection. On the ReShade routes the picture is already exposed and tone mapped: the white point is set
  by hand only.
- **Skin and environment**: skin protection, and how much detail and colour change is kept on skin and elsewhere.

## Passes (fast): Interleaved

Interleaved reuses the previous passes along the game's motion vectors, running one network pass per frame
between history resets. It offers two presets; **Preset 1 is the default** on Linux and Windows. Preset 2
adds another stabilization option. Choose by the picture and cost in the game.

**Depth disocclusion check** (on by default): if a grid of light squares appears (with strong upscaling, for
example with Ray Reconstruction), turn it off.

When Passes (fast) is selected, the OptiScaler route defaults to Interleaved; the ReShade routes default to
Extrapolation. `NRFastMethod` / `FastMethod` now use 0 Interleaved, 1 Extrapolation, 2 Feedback, 3 Hybrid and
4 Edit strength. Check these values when carrying a manually edited configuration over from an older release.

<a id="frame-reuse-optional"></a>

## Frame reuse (optional)

Off by default; its own group in NR Control's NR settings (`NRFrameReuse` for RenoDX layers, `FrameReuse` for wilsjo2
layers), switchable in game. NR's network runs on part of the frames and the frames in between are rebuilt along the
game's motion vectors. Mode (`NRFrameReuseMode` / `FrameReuseMode`):

- **Bidirectional** (the default): the network runs on every other frame, split over the two frames, and the frame
  in between is rebuilt from the NR frames before and after it; every frame is shown two frames later, which adds
  latency.
- **Bidirectional, unsplit**: the network runs whole on one frame; every frame is shown one frame later.
- **Unidirectional, split** adds no picture delay: each frame in between is rebuilt from the earlier NR frames only,
  less accurately in fast motion, newly revealed areas and translucent HUDs, and the network's work is spread over
  the frames. Reused frames (`NRFrameReuseFrames` / `FrameReuseFrames`, 1-7) sets how many frames follow each NR
  frame.
- **Unidirectional, unsplit**: as Unidirectional, split, with the network run whole on one frame and its result shown
  at once.

- **Even frame pacing** (`NRFrameReusePacing` / `FrameReusePacing`, on by default, for both unsplit modes) holds the
  lighter frames so every frame reaches the screen at the same interval. On Windows it runs in Vulkan games on the
  OptiScaler route.
- Frame reuse needs the game's motion vectors (depth is used when the game gives it). Where it cannot run, NR Control
  says why and the layer's frame is left as it is.

## Preprocess (optional)

`[Preprocess]` in `dlssnr-amd.ini` in the game folder changes the picture the NR network is shown (exposure,
display curve, contrast, saturation), and so how NR edits the picture. It has two uses: a personal look in any
game, and fixing games that do not hand their exposure to the upscaler (below). The installer writes the
file; NR Control and ReShade's Add-ons page show the settings on their Preprocess page.

- **Enabled**: off by default; when off, none of it runs. Turned on, it starts from auto exposure and the
  filmic curve.
- **Exposure**:
  - `auto`: auto exposure after Unreal Engine's design, for games that compute their exposure but do not hand
    it to the upscaler.
  - `off`: the exposure stays as the game or OptiScaler set it.
  - `fixed`: `ExposureBias` alone.
- **ExposureBias** (EV, -8 to +8, decimals allowed): with `fixed` it is the whole gain; with `auto` it is added
  to what auto works out.
- **Curve, Contrast, Saturation**: change the picture NR is shown, and so how it edits the picture.
- **Hotkey** (Ctrl+F10 by default): switches the preprocess on and off for the current run, to compare on
  the same picture. It does not change the file.
- **Sound**: a short sound when it switches: two notes going up for on, going down for off. `Sound = 0`
  turns it off.

Some games hand the upscaler a picture without its exposure, and NR then works on a frame that is several
stops too dark: 007 First Light turns green and grainy with NR. Such games are fixed by the preprocess: set
`Enabled = 1` (its defaults, auto exposure and the filmic curve, are meant for this).

For a personal look in a game that gives its exposure properly, `auto` is not needed: use `Exposure = off`
(or `fixed` for a small shift) and change `Curve`, `Contrast` or `Saturation`. This departs from the original
look; it may be better or worse.

The first time the preprocess is turned on, NR rebuilds; a second or two of frames go without NR.
The file itself explains every setting.

<a id="cc_silver_aardwold_optimized-optional"></a>

## CC_SILVER_AARDWOLD_OPTIMIZED (optional)

`CC_SILVER_AARDWOLD` made faster by this project. Since 0.0.8.3 it replaces `CC_SILVER_AARDWOLD_INT4_MIXED`; its
picture is very close to `CC_SILVER_AARDWOLD`'s - much closer than `CC_SILVER_AARDWOLD_INT4_MIXED`'s was - and it is
faster. On Windows it runs as
[ACO's machine code](#windows) only: all four levels are available on RDNA4 and on RDNA3 and RDNA3.5 (experimental).

How it is made faster, at every level:
- the Swin blocks' MLPs (all but the first block) use ReLU, their weights fitted to `CC_SILVER_AARDWOLD`'s outputs;
- three window-attention layers of the decoder use one fixed attention table each (no QK^T, no softmax), and in
  those and two more one-head decoder layers the V and output projections are merged into one matrix;
- C=512 attention heads whose attention is the same for every input skip their Q/K work (the same result bit for bit).

**Optimized layers** (under the network in NR Control and on the Add-ons page, `[CC_SILVER_AARDWOLD_OPTIMIZED] Layers`) adds
more on top. It changes only how the network computes, not the resolution, and every level's picture stays very close
to `CC_SILVER_AARDWOLD`'s; switching in game builds the network again in the background.
- Quality: only the optimizations above; every layer keeps `CC_SILVER_AARDWOLD`'s original precision (FP8 and higher).
- Balanced: int4 on the C=256 Swin encoder's expansions (their input Hadamard-rotated), the C=512 attention's QKV
  projections and part of the ViT's feed-forward layers.
- Performance: also a fitted fixed attention table in the first full-resolution layers (the pre block and three of
  the four encoder blocks before the first downsample).
- Ultra Performance (the default, the fastest): also int4 on the C=256 encoder's QKV projections, the C=256 decoder's
  expansions and more of the ViT's feed-forward layers.

- It is chosen like the others: as the network a game starts with at install (`--model
  CC_SILVER_AARDWOLD_OPTIMIZED`), or in game (the drop-down in NR Control or on the Add-ons
  page, or Ctrl+F11 to cycle the networks).
- On the Linux ReShade routes the int4 layers need a Vulkan layer in the game folder: besides the main Steam launch
  options the installer prints a second line with `VK_ADD_LAYER_PATH` and `VK_INSTANCE_LAYERS` for it; use that
  line, and copy the whole line. Without it the network runs at Quality. The OptiScaler route needs no layer (the NR
  plugin adds the device extensions they need), nor does Windows.
- The first time a level is used the network takes longer to build; until then the picture goes without NR.
- Its weights are made during installation from your `CC_SILVER_AARDWOLD` model and a difference file in the
  package (each changed entry XOR `CC_SILVER_AARDWOLD`'s, so it holds none of NVIDIA's weights), and checked against a known
  SHA-256; the int4 layers' weights are made the same way from this project's own calibration tables in the package.

<a id="cc_small_fp8_optimized-optional"></a>

## CC_SMALL_FP8_OPTIMIZED (optional)

`CC_SMALL_FP8` made faster by this project (see [Performance](#performance)). Since 0.1.0 it replaces
`CC_SMALL_FP8_EXPERIMENTAL`. On Windows it runs as [ACO's machine code](#windows) only: all three levels on RDNA4
and on RDNA3 and RDNA3.5 (experimental).

How it is made faster, at every level: its Swin blocks (all but the first block and the decoder's C=256 layers) use
ReLU as the MLP activation, and some window-attention layers in the decoder use one fixed attention table per layer
(no QK^T, no softmax) with the V and output projections merged. The weights of the changed layers were fitted to
`CC_SMALL_FP8`'s outputs.

**Optimized layers** (under the network in NR Control and on the Add-ons page, `[CC_SMALL_FP8_OPTIMIZED] Layers`) sets
the level:
- Quality (the default): only the optimizations above; as fast as `CC_SMALL_FP8_EXPERIMENTAL` was.
- Performance: also a fixed attention table in the first full-resolution layer (the pre block), and at 4K-class
  resolutions fewer keys and values in some of the ViT's attention heads.
- Ultra Performance: also int4 layers in the ViT (its feed-forward and QKV layers).

- It is chosen like the others (`--model CC_SMALL_FP8_OPTIMIZED`, the drop-downs, Ctrl+F11).
- On the Linux ReShade routes Ultra Performance needs the same Vulkan layer line as `CC_SILVER_AARDWOLD_OPTIMIZED`'s
  int4 levels (see above).
- Its weights are made during installation from your `CC_SMALL_FP8` model and a difference file in the package
  (`linux/data/CC_SMALL_FP8_OPTIMIZED/`, each changed entry XOR `CC_SMALL_FP8`'s, so it holds none of NVIDIA's weights), and checked
  against a known SHA-256; so it needs the 310.9.16 DLL. Ultra Performance's int4 weights are made the same way from
  this project's own tables in the package.

## Why Vulkan

- Through Vulkan the network is compiled by ACO, the compiler of Mesa's Vulkan driver, which makes faster machine code
  for it than the AMD Windows driver's compiler. The Windows version runs ACO's machine code as well (made in advance
  and shipped in the package).
- The network runs on the game's own Vulkan device and queue (DXVK / vkd3d-proton under Proton), and in DirectX 12
  games on Windows ACO's machine code can run on the game's own D3D12 device (the D3D12 passthrough). The frame never
  leaves that device, and no second GPU context or cross-API synchronisation is needed.
- Nothing extra to install: Vulkan comes with the graphics driver, and so does the AMD D3D12 extension the D3D12
  passthrough uses. On Linux the HIP runtime (`libamdhip64`) is not part of Mesa and has to be installed separately
  (ROCm or the distribution's packages), plus a bridge to reach it from a game running in Proton (a Windows process).
  On Windows the AMD driver includes it (`amdhip64_7.dll` in current drivers).
- RDNA4's matrix instructions are available in Vulkan through `VK_KHR_cooperative_matrix`, both in
  Mesa (Linux) and in the AMD Windows driver.

How the routes work in detail, and where the code is: [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

## Install (Linux)

Download a `DLSSNR-AMD-Vulkan-Linux-*-x86_64.tar.gz` (64-bit games) or `-i686.tar.gz` (32-bit games) from
the releases, unpack it and run:

```sh
bash install.sh "/path/to/steamapps/common/<game folder>" --dll /path/to/nvngx_dlssnr_2026_10_16.zip
```

The folder is the one holding the game's exe. The installer lists the routes, asks which network a game
starts with (Enter = `CC_SMALL_FP8`; all four are installed and can be switched
in game), which processing NR uses (Enter = the [RenoDX style](#renodx-style); or the
wilsjo2 style) and, on the ReShade routes,
whether to use [LumeniteFX](https://github.com/umar-afzaal/LumeniteFX) Kernel (by Afzaal) for the motion
vectors instead of VORT (downloaded from its author's GitHub and installed unchanged; it is not part of this
project), extracts the model (below) and prints the Steam launch options to use. `--dll` is needed only for the first install:
the extracted model is kept and reused for every later one. Needs `bash` and `python3`. See
[linux/package/README.txt](linux/package/README.txt).

## Install (Windows)

Download `DLSSNR-AMD-Vulkan-Windows-*-x86_64.zip` (64-bit games) or `-i686.zip` (32-bit games, the
ReShade routes) from the releases, unpack it and double-click `install.bat`. Pick the game's
exe (the one that actually runs, not a launcher), then the route, the processing
(Enter = the [RenoDX style](#renodx-style); or the wilsjo2 style), on the ReShade routes whether to use
[LumeniteFX](https://github.com/umar-afzaal/LumeniteFX) Kernel (by Afzaal) for the motion vectors instead of
VORT (downloaded from its author's GitHub and installed unchanged; it is not part of this project), and which
network a game starts with (Enter = `CC_SMALL_FP8`; all four are installed and can be switched in game). The
first install asks for `nvngx_dlssnr.dll` (310.9.16 or 310.8.0) or a zip that contains it and extracts the
models (below); later installs from the same package do not ask again. Read
[windows/package/README.txt](windows/package/README.txt) and [Windows](#windows)
first.

## The model

The weights are NVIDIA's and are not part of this project. They are extracted from your own copy of
`nvngx_dlssnr.dll`, **version 310.9.16** or **310.8.0**. 310.9.16 already contains the 310.8.0
model, so with it both models are extracted and installed; 310.8.0 gives `CC_SILVER_AARDWOLD` only. Use
310.9.16 when you can.

| File | Model |
| --- | --- |
| `dlssnr-amd/CC_SMALL_FP8.bin` | `CC_SMALL_FP8` (310.9.16's default, faster); the default |
| `dlssnr-amd/CC_SILVER_AARDWOLD.bin` | `CC_SILVER_AARDWOLD` (the model of 310.8.0; 310.9.16 has it too) |

- Input: the DLL itself, or a zip that contains exactly one `nvngx_dlssnr.dll` (it may be in a
  subfolder).
- A DLL of any other version is refused.
- Every extracted entry (599 for `CC_SILVER_AARDWOLD`, 255 for `CC_SMALL_FP8`) is checked
  against known hashes; a model file is written only if every one matches. On Linux it takes about 40 seconds for 310.9.16 and 20
  seconds for 310.8.0, and needs `bash` and `python3`. The Windows package does the same with
  `model-tools\dlssnr_extract_model.exe` (no Python needed), in about a second.
- The extracted models are kept in the package's own `dlssnr-amd/`. Later installs from that package
  without `--dll` (`-Dll` on Windows) check their SHA256 and install them from there, so the extraction runs only once per
  package. With a new package, use `--dll` once more or copy those files over.
- Every model the package has is installed. Which network runs is `[Network] Model` in `dlssnr-amd.ini`:
  `CC_SMALL_FP8`, `CC_SMALL_FP8_OPTIMIZED`, `CC_SILVER_AARDWOLD` or
  `CC_SILVER_AARDWOLD_OPTIMIZED`, set at install (`--model` on Linux, `-Model` on Windows, or the installer's
  question) and switchable in game; a network without its model (`CC_SMALL_FP8` from a 310.8.0 DLL) is greyed
  out in the menus with the reason.

Two ways to run it:

```sh
# while installing: the models go to <game folder>/dlssnr-amd/
bash install.sh "<game folder>" --dll nvngx_dlssnr_2026_10_16.zip

# on its own, into an existing folder: model-tools/ in the package, linux/package/model-tools/ in this repository
bash model-tools/extract_model.sh nvngx_dlssnr_2026_10_16.zip <folder>
```

On success it prints `599 entries, 140.9 MiB` for `CC_SILVER_AARDWOLD.bin` (147,756,560 bytes) and
`255 entries, 108.6 MiB` for `CC_SMALL_FP8.bin` (113,917,248 bytes). Put the files in
`<game folder>/dlssnr-amd/`, or pass them to a package build with `NR_MODEL_SILVER_AARDWOLD=` and `NR_MODEL_SMALL_FP8=`.

On Windows, `install.bat` extracts the model by itself; to run the tool on its own:

```bat
model-tools\dlssnr_extract_model.exe nvngx_dlssnr.dll <folder>
```

It takes the DLL itself (unpack it from the zip first) and writes `CC_SILVER_AARDWOLD.bin`, and from 310.9.16 also
`CC_SMALL_FP8.bin`, into the folder.

## Build

Tested on Ubuntu 24.04. Everything, including the Windows DLLs, is cross-compiled on Linux.

```sh
sudo apt install git curl python3 cmake ninja-build mingw-w64 g++-multilib p7zip-full
```

Linux packages (they land in `linux/package/`):

```sh
bash fetch_deps.sh                          # pinned third-party pieces -> toolchain/, artifacts/ref/
bash linux/build/build_vulkan_loader.sh     # the patched Vulkan loader for the reshade-feeder-vulkan/-dx9 routes
NR_ARCH=x86_64 bash linux/build/build_package.sh
NR_ARCH=i686   bash linux/build/build_package.sh
```

Windows packages (they land in `windows/package/`):

```sh
bash fetch_deps.sh --windows                # the same pieces, plus DXVK from the latest GE-Proton
bash windows/build/build_package.sh
```

The packages contain no model; the installer extracts it. To put models you extracted yourself into a package for your
own use, set `NR_MODEL_SILVER_AARDWOLD=/path/to/CC_SILVER_AARDWOLD.bin` (and
`NR_MODEL_SMALL_FP8=/path/to/CC_SMALL_FP8.bin` for `CC_SMALL_FP8`). Do not share packages that contain the model.

## Licence

Original works and modifications by TheAutomatic in this repository are licensed for noncommercial use
under the PolyForm Noncommercial License 1.0.0; see [LICENSE](LICENSE) and [NOTICE](NOTICE). Upstream
code from [mochizuki0323/DLSSNR-AMD](https://gitlab.com/mochizuki0323/DLSSNR-AMD) retains its original
MIT licence (preserved in [NOTICE](NOTICE)). Pull requests submitted by TheAutomatic to upstream
projects (including [mochizuki0323/DLSSNR-AMD](https://gitlab.com/mochizuki0323/DLSSNR-AMD) and
[OpenNeuralRendering/OpenRR](https://github.com/OpenNeuralRendering/OpenRR)), or upstream integrations
expressly authorized in writing by TheAutomatic, may be incorporated under upstream's original MIT
licence; no MIT or commercial licence is granted to third parties. Bundled third-party components
(including unmodified OptiScaler under GPL-3.0) are distributed as an aggregate strictly under their own
licences with no additional restrictions; see [NOTICE](NOTICE) and [THIRD_PARTY.md](THIRD_PARTY.md).
NVIDIA's model weights are NVIDIA's property and are neither included nor distributed.

This project **does not welcome or license** Anthropic, PBC, its affiliates, employees, crawlers (including ClaudeBot), or models/services to access, scrape, or train on this repository; see [NOTICE](NOTICE) for full terms.

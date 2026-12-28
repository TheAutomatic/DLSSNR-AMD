# Third-party components

Apart from the AMD FSR 1 headers, RenoDX's shaders and AmdSpoofing's source (`linux/package/optiscaler/amdspoof.c`), none of these are stored in this repository. `fetch_deps.sh` downloads them at pinned versions;
the build compiles against some of them and the packages carry some of them unmodified, each with
its licence file.

| Component | Licence | Used for |
| --- | --- | --- |
| [DLSS5-Feeder](https://github.com/jlrouzies-fr/DLSS5-Feeder) | MIT | The ReShade add-on (`*/src/pe/nr_reshade_addon.cpp`) follows its design; `DLSS5_Feed.fx` is shipped. Its bundled MinHook, ReShade add-on headers and Dear ImGui headers are compiled in. |
| [MinHook](https://github.com/TsudaKageyu/minhook) | BSD-2-Clause | Compiled into the DLLs (from DLSS5-Feeder's copy). |
| [Dear ImGui](https://github.com/ocornut/imgui) | MIT | Headers, for the ReShade add-on's settings page; compiled into NR Control (the OptiScaler route's NR menu: the plugin's `linux/src/pe/nr_pe_menu.cpp` and `windows/src/pe/nr_pe_menu.cpp` with the D3D11, D3D12 and Vulkan backends) from the copy in OptiScaler-NR's source tree; its licence ships beside the plugin. |
| [ReShade](https://github.com/crosire/reshade) 6.9.1 | BSD-3-Clause | `ReShade32.dll` and `ReShade64.dll` with full add-on support. The add-on still uses the API 20 headers from DLSS5-Feeder. |
| [reshade-shaders](https://github.com/crosire/reshade-shaders) | BSD-3-Clause | `ReShade.fxh`, `ReShadeUI.fxh` shipped. |
| [vort_Shaders](https://github.com/vortigern11/vort_Shaders) | MIT | Motion vectors for the ReShade routes, shipped. |
| [OptiScaler](https://github.com/optiscaler/OptiScaler) | GPL-3.0 | The OptiScaler route's host (Linux and Windows), the original, shipped unchanged with its licence; this project's NR is a separate plugin it loads (`dlssnr-amd.asi`). |
| [AmdSpoofing](https://github.com/Overclockers/OptiScaler-Releases/releases/tag/amd_spoofing_enhance_0.0.2) (Linux replacement implementation) | MIT | The OptiScaler route's GPU-spoofing plugin (`OptiScaler/plugins/AmdSpoofing.asi`), built from `linux/package/optiscaler/amdspoof.c` (Copyright (c) 2026 DLSS5-AMD Linux Toolkit contributors) with MinHook; it reports the AMD GPU as an NVIDIA card so games offer their DLSS option. The upstream original Windows plugin at that tag is not shipped (it reports `inactive: no matching AMD display adapter` under Linux); the provenance is in `optiscaler/asi/AmdSpoofing_SOURCE.txt` beside the plugin. |
| [OptiScaler-NR](https://github.com/wilsjo2/OptiScaler-DLSSNR-PreSR-Multipass) 0.8.91 | GPL-3.0 | Build only: the source of the Dear ImGui copy above. Not shipped (the OptiScaler route's host up to 0.0.7). |
| [Inter](https://github.com/rsms/inter) 4.1 | SIL Open Font License 1.1 | NR Control's font (embedded in `dlssnr-amd.asi`); its licence ships beside the plugin. |
| [AMD FidelityFX Super Resolution 1](https://github.com/GPUOpen-Effects/FidelityFX-FSR) (`ffx_a.h`, `ffx_fsr1.h`) | MIT | Stored in `linux/shaders/passes/include/fsr1/` and `windows/shaders/passes/include/fsr1/` with its licence; compiled into `wilsjo2_classic.spv` on Linux and `runtime_upscale.spv` on Windows (the Classic enlargement's FSR 1 choice), which ship with the licence beside them. |
| [RenoDX DLSS5 add-on](https://github.com/PEQHUB/RenoDX-DLSS5-Generic) v8.5.0-rc10 | MIT | The RenoDX-style option: its codec and look shaders are stored in `linux/shaders/renodx/` and `windows/shaders/renodx/` (unchanged apart from the speed changes listed in the README there) and one header in `*/src/core/renodx/`, each with the licence; the compiled shaders ship with `RenoDX-LICENSE.txt` beside them. |
| [Vulkan-Loader](https://github.com/KhronosGroup/Vulkan-Loader) 1.4.357 | Apache-2.0 | Built with the patches in `*/vulkan-loader/` and shipped; the changes are stated in `PATCHES.diff`. |
| [Vulkan-Headers](https://github.com/KhronosGroup/Vulkan-Headers) 1.4.363 | Apache-2.0 / MIT | Build only. |
| [glslang](https://github.com/KhronosGroup/glslang) 16.5.0 | BSD-3-Clause and others | Build only (GLSL -> SPIR-V). |
| [Slang](https://github.com/shader-slang/slang) 2026.19 | Apache-2.0 with LLVM exception | Build only (RenoDX's HLSL -> SPIR-V). |
| [DXVK](https://github.com/doitsujin/dxvk) from the latest [GE-Proton](https://github.com/GloriousEggroll/proton-ge-custom) release at build time (the version is in the package's `dxvk/version.txt`) | zlib | Windows packages only (the DX9 route; 64-bit and 32-bit), shipped unmodified. |

NVIDIA's `nvngx_dlssnr.dll` and the weights in it are NVIDIA's property. This project contains no part
of them; `linux/package/model-tools/` and `windows/package/model-tools/` read them from a copy the user
supplies. The layer tables in `*/src/core/nr_native_plan_data_cc_silver_aardwold.hpp` and `*/src/core/nr_native_plan_data_cc_small_fp8.hpp` and
`linux/package/model-tools/descriptor-CC_SILVER_AARDWOLD.json` and `descriptor-CC_SMALL_FP8.json` describe the networks' structure
(layer types, shapes, offsets), not their weights.
Only Windows RDNA 3 and 3.5 use the following tables. The `CC_SILVER_AARDWOLD_OPTIMIZED` tables are in
`linux/data/CC_SILVER_AARDWOLD_OPTIMIZED-balanced/` and `linux/data/CC_SILVER_AARDWOLD_OPTIMIZED-ultra/`.
The Ultra Performance tables for `CC_SMALL_FP8_OPTIMIZED` are in `linux/data/CC_SMALL_FP8_OPTIMIZED-ultra/`.
They hold the clip step index for each row, corrections to plain rounding and calibration
means for the inputs. The installer makes the int4 weights from the user's own model.

Both fitted models use separate difference files for each GPU family. The
`CC_SILVER_AARDWOLD_OPTIMIZED/` and `CC_SMALL_FP8_OPTIMIZED/` directories are under
`linux/data/` for RDNA 4 and `windows/data/aco/rdna3/` for RDNA 3 and 3.5.
Each changed entry is XORed with the original entry. The installer applies these
differences to the user's own model.

## DLSS5-Feeder licence notice

```
MIT License

Copyright (c) 2026 Jean-Laurent ROUZIES

Portions derived from dlss5-dx11-bridge, Copyright (c) 2026 NIGos (MIT), see external/bridge-1.0.19/LICENSE.

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

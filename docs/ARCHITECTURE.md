# Architecture

The technical side of the project: how each route reaches the game, why it is Vulkan, and where the
code is. For installing and using it, see the [README](../README.md).

## The network

The NR network of DLSS 5 (`nvngx_dlssnr.dll`: `CC_SMALL_FP8`, 310.9.16's default, and `CC_SILVER_AARDWOLD`, the
model of 310.8.0, which 310.9.16 also contains) is reimplemented as Vulkan compute shaders in GLSL. Both models
use the same layer types and the same shaders; they differ in the layer table and the weights. The
shaders do FP8 matrix multiplication through `VK_KHR_cooperative_matrix` and `VK_EXT_shader_float8`,
which compile to the RDNA4 WMMA instructions. Precision follows the original operation by operation: FP8
where NVIDIA's kernels use FP8, FP16/FP32 everywhere else. The output is close to NVIDIA's but not
bit-identical. The weights are read from the user's own DLL at install time
(`linux/package/model-tools/`); nothing from NVIDIA is in this repository.

## Routes into a game

The network is Vulkan compute, so it has to run on a Vulkan device. On Linux it runs on the **game's own**
one: its passes are recorded into the game's command stream, between the game's work and the frame's
presentation, with no second device, no copy between APIs and no cross-API synchronisation. Every
route below is a way of getting from a game's graphics API to that Vulkan device and to the frame's
colour, depth and motion vectors.


**D3D12 and D3D11 on Linux.** Under Proton these games already run on Vulkan: vkd3d-proton translates
D3D12 and DXVK translates D3D10/11. Both expose interop interfaces that hand over the underlying
`VkDevice`, queue, command buffers and images. The network's shaders are recorded straight into the
game's own command buffer, at the point where the frame is processed.

**`optiscaler` route (Linux since 0.0.8, Windows since 0.0.8.1).** The original [OptiScaler](https://github.com/optiscaler/OptiScaler)
(shipped unchanged) hooks the game's DLSS/FSR/XeSS upscaler and does the upscaling and frame
generation. Our NR is an OptiScaler plugin, `dlssnr-amd.asi` (`linux/src/pe/nr_asi_main.cpp`), which OptiScaler
loads from `OptiScaler/plugins/` (`[Plugins] LoadAsiPlugins = true`). Every upscaler input of OptiScaler ends in its
exported `NVSDK_NGX_D3D12_EvaluateFeature` (and the D3D11 / Vulkan ones); the plugin wraps those exports, so it
sees the game's colour, depth, motion vectors, exposure, jitter and reset without byte signatures, and runs the
NR chain's layers before the upscaler (on a copy of the colour it hands the upscaler instead), after it (on its
output) or at the game's Present (on the back buffer, before OptiScaler's frame generation). D3D12 games record
into the game's command list through vkd3d-proton's interop, D3D11 games into a command buffer of ours behind
DXVK's work, Vulkan games into the game's own command buffer. The wilsjo2 style
(`linux/src/core/nr_wilsjo2.cpp`, `linux/shaders/wilsjo2/`) and HUD FIX (`linux/src/pe/nr_asi_hudcap.cpp`) are part
of the plugin; NR Control is drawn by it too (`linux/src/pe/nr_pe_menu.cpp`).

**`optiscaler` route (Windows).** The same plugin (`windows/src/pe/nr_asi_main.cpp`) in the original OptiScaler.
The game's D3D is not translated there, so NR runs either on the game's own D3D12 device (the D3D12 passthrough,
below) or on a Vulkan device of its own with the frames handed across (the Vulkan bridge, under Windows below).
The motion vectors and depth are the engine's own, not estimated as in the ReShade routes.

**`reshade-feeder` route.** For games without an upscaler to hook, a ReShade add-on (the design follows
[DLSS5-Feeder](https://github.com/jlrouzies-fr/DLSS5-Feeder)) takes the back buffer, depth from
ReShade and motion vectors computed by the vort_Shaders motion-estimation effect, and runs the
network on it through the same DXVK / vkd3d-proton interop. ReShade is installed as `dxgi.dll`.

**`reshade-feeder-dx9` / `reshade-feeder-vulkan` routes.** D3D9 is the hard case. ReShade's D3D9 backend only gives an add-on D3D9
objects, and D3D9 has no compute shaders at all, so there is nothing to run the network on. Under
Proton, though, a D3D9 game's `d3d9.dll` is DXVK, which renders it with Vulkan. So the route loads
ReShade not into D3D9 but as a **Vulkan layer underneath DXVK**: ReShade then sees a Vulkan game, and
the add-on gets a real `VkDevice`. That needs three pieces of plumbing:

- A Vulkan loader that loads layers. Wine's own `vulkan-1.dll` does not, so the route ships the
  Khronos loader built for Windows with three small patches (`linux/vulkan-loader/`): it reads its
  driver and layer manifests from a `vk-override/` folder next to itself (under Wine every process
  looks elevated, so the stock loader ignores the `VK_*` environment variables), it never calls DXGI
  (its DXGI-based adapter sorting deadlocks inside DXVK's `dxgi.dll`), and it zeroes the padding of
  `vkGetDeviceQueue2`'s argument (Wine 11 compares the whole struct).
- A `winevulkan.dll` forwarder. DXVK loads `winevulkan.dll` directly, ReShade looks for
  `vulkan-1.dll`; a forwarder whose exports all point at our `vulkan-1.dll` gives both the same loader
  instance. The real `winevulkan.dll` is then loaded by the loader as the driver, by its full path.
- A depth setting. Old D3D9 games use conventional depth, not reversed-Z; `reshade-feeder-dx9` installs a
  ReShade preset with `RESHADE_DEPTH_INPUT_IS_REVERSED=0`, otherwise it is the `reshade-feeder-vulkan` route.

Native Vulkan games use the same route: ReShade as a layer under the game's own Vulkan device.

**NR Control.** On Linux, the OptiScaler route's NR menu (End) is drawn by the plugin
(`linux/src/pe/nr_pe_menu.cpp`, menu contents in `linux/src/ui/nr_control_ui.hpp` and `nr_control_pages.hpp`, shared
with the ReShade Add-ons page) over the game's DXGI swap chain (D3D11 / D3D12 games) or its Vulkan swap chain, in
the swap chain's encoding. `nr_present_probe.exe` finds DXGI's methods in a process of its own (no D3D device or swap
chain is made inside the game's). Settings go through `dlssnr-amd.ini`, status through
`dlssnr-amd/control.bin` (`linux/src/core/nr_control_shared.hpp`). The Windows plugin draws the same menu; see Windows
below.

**RenoDX style.** A layer with the RenoDX processing wraps the network in RenoDX's DLSS5 processing on every
route (`linux/src/core/nr_renodx.cpp`): RenoDX's encode, look and resolve shaders (`linux/shaders/renodx`,
compiled by Slang as RenoDX builds its Vulkan path), with the network as the model in between. Passes (fast)
(`linux/shaders/renodx-fast`, `linux/src/core/nr_fast_passes.hpp`) and Preprocess (`linux/shaders/renodx-prep`)
run inside it.

**Frame reuse.** With it on, a layer runs the network on part of the frames (`linux/src/core/nr_frame_reuse.cpp`,
shaders in `linux/shaders/frame-reuse/`); the frames in between are rebuilt from NR's edits (answer minus input)
carried along the game's motion vectors. Its Mode:

- **Bidirectional** (at the Present): the network runs on every other frame. Its passes are split: the first part is
  recorded into that frame's command stream, the rest into a secondary command buffer that the next frame's recording
  runs first, so every frame carries about half of the network. The frame in between is rebuilt from the NR frames
  before and after it: their edits are carried from both sides (`compose.comp`), merged, and the uncovered places
  filled from trusted neighbours; a temporal filter (`display.comp`) steadies the shown edit. Every frame is therefore
  shown two frames later; the frame generation the plugin follows gets its inputs delayed to match
  (`linux/src/pe/nr_asi_main.cpp`, `nr_asi_hudcap.cpp`).
- **Bidirectional, unsplit**: as Bidirectional, with the network run whole on its frame; every frame is shown one
  frame later.
- **Unidirectional, split** (every placement): no picture delay. Every frame shows its own colour plus the newest
  finished NR edits, carried from the earlier NR frames only (`uni.comp`); the network is spread over the Reused
  frames after each NR frame, balanced on GPU timestamps.
- **Unidirectional, unsplit**: as Unidirectional, split, with the network run whole on one frame and its result
  shown at once.

Even frame pacing (the unsplit modes) holds the game's presents and shows them on an even grid; while a present is
held, the unsplit network goes to the GPU in parts and the held present is shown between them
(`linux/src/pe/nr_asi_main.cpp`, `nr_present_pieces.hpp`, `nr_frame_latency.hpp`, `nr_ffx_pacing.hpp`; the ReShade
route in `nr_reshade_addon.cpp`). On Windows the D3D12 passthrough has its own frame reuse host
(`windows/src/pe/nr_frame_reuse_d3d12.cpp`), running the same shaders as ACO machine code.

**Windows.** A native D3D game on Windows has no Vulkan device underneath it. DirectX 10/11/12 games
keep the system's D3D, and the network runs on a Vulkan device of its own, created on the adapter the
game renders with (matched by LUID; `windows/src/pe/nr_pe_bridge.hpp`). The frame crosses over in D3D
textures created as shared and imported into Vulkan, and the two sides are ordered on the GPU by a
shared D3D fence imported as a Vulkan timeline semaphore:

- D3D12, OptiScaler route: the evaluate call sits in the middle of the game's command list. The list
  is cut there (`nr_pe_d3d12split.cpp`): ExecuteCommandLists submits the part before it, the copies into
  the shared textures and a fence signal; the network runs on the Vulkan queue after that value and
  signals the next; the rest of the list runs after it, with the state it had at the cut replayed.
  A list the cut cannot follow (open queries or render passes, predication, bundles it has not seen)
  runs whole, without NR, for that frame.
- D3D12 and D3D11 in the ReShade route, D3D11 in the OptiScaler route: the work is ordered on the
  queue (D3D12) or on the immediate context through `ID3D11DeviceContext4` and a shared `ID3D11Fence`.
  OptiScaler runs the upscaler of DX11 games on a D3D12 device of its own (the installer sets
  `Dx11Upscaler=ffx_12`), and NR runs there.
- D3D10 has no fences: its shared textures carry a keyed mutex. Depth is not handed over yet: the D3D11
  path converts it with a compute shader, which D3D10 does not have, and a pixel-shader copy is not
  implemented.

D3D9 shares neither textures nor fences, so DX9 games run on DXVK with ReShade as a Vulkan layer
underneath it, as on Linux.

NR Control on Windows has no Vulkan swap chain to sit on in D3D games: the plugin hooks DXGI's `Present`, `Present1`
and `SetColorSpace1` in the system's `dxgi.dll` (`windows/src/pe/nr_pe_menu.cpp`), below OptiScaler's own
swap chain wrapper, so the menu lands on the frame after OptiScaler's menu and frame generation. The
addresses come from `dlssnr-amd\nr_present_probe.exe`, which makes D3D12 and D3D11 swap chains in a
process of its own and writes each method as a module path and offset: a swap chain made inside the game
would be seen, and kept, by the hooks OptiScaler has there. While open (and, closed, while the OSD of the
running network is due), the menu is drawn with Dear ImGui (D3D11 or D3D12 backend, on the swap chain's
device) into an 8-bit image of its own and laid over the back buffer in the swap chain's encoding (SDR,
scRGB or HDR10, from `SetColorSpace1` and the format). Its contents are Linux's (`windows/src/ui/nr_control_ui.hpp`); status comes from the plugin in
the same process, settings go through `dlssnr-amd.ini`, and keyboard and mouse come from the game window.

**D3D12 passthrough.** In D3D12 games the network can run on the game's own D3D12 device: the same ACO machine
code as on the Vulkan bridge, made into pipelines by AMD's driver through its D3D12 extension
(`windows/src/pe/nr_d3d12_passthrough*.cpp`, the RenoDX stage in `nr_renodx_d3d12.cpp`, the kernels around the
network in `windows/data/aco/rdna4/d3d12_outer.nra` and `rdna3/`, made by `windows/build/build_d3d12_outer_aco.py`). NR's
work never changes the game's descriptor heap bindings; what the passthrough cannot serve (a game-folder
`d3d12.dll`, wrapped or compute command lists) goes through the Vulkan bridge.

**32-bit games (Windows).** The ReShade routes have a 32-bit add-on (`dlssnr_amd.addon32`, built by
`windows/build/x86/build32.sh`) with the same networks and ACO machine code, in a package of its own.

The Windows version runs the same network through AMD's Windows shader compiler, which produces slower
code for the largest kernels than Mesa's ACO does on Linux. It imports machine code made by ACO for the Linux
shaders instead, always first (`windows/data/aco/rdna4/records`; the int4 levels' in `windows/data/aco/rdna4/int4`;
RDNA3 and RDNA3.5 run a network of their own, `windows/shaders/rdna3`, from `windows/data/aco/rdna3` only), through
`VK_KHR_pipeline_binary`: the driver compiles a shader with the same interface to get its pipeline
container, ACO's code is put into that container (`windows/src/core/nr_pal_binary.hpp`,
`nr_pipeline_binary.hpp`), and the imported binaries are kept in `dlssnr-amd\aco-cache`. Whether AMD's
driver runs the GPU is asked of AMD's driver itself, by the adapter's LUID
(`windows/src/core/nr_driver_identity.hpp`), not of the Vulkan loader: OptiScaler's GPU spoofing changes
what the loader reports.

## Why Vulkan

- Through Vulkan the shaders are compiled by ACO, the compiler of Mesa's Vulkan driver, which makes faster machine code
  for this network than the AMD Windows driver's compiler; this is the main reason, and why the Windows version runs
  ACO's machine code as well.
- OptiScaler, ReShade and every add-on are Windows DLLs loaded into the game's process; on Linux that process is a
  Wine/Proton process. Vulkan is there already, because DXVK and vkd3d-proton are how the game draws. HIP would need
  ROCm installed and a bridge from the Wine process to the Linux runtime.
- With Vulkan the network records into the game's own command buffers on the game's own device, and in D3D12 games on
  Windows ACO's machine code can run on the game's own D3D12 device (the D3D12 passthrough). HIP would need its own
  context next to the game's device, the frame's images imported or copied into it, and synchronisation between the
  two APIs every frame.
- The AMD Windows driver exposes the same Vulkan extensions (`VK_KHR_cooperative_matrix`, `VK_EXT_shader_float8`), so
  the Windows version runs the same shaders, as the machine code ACO makes for Linux, loaded through
  `VK_KHR_pipeline_binary`.
- Cooperative matrices with FP8 operands compile to the RDNA4 WMMA instructions, which is where the network's time goes.
  The network is one sequential chain of about 150 layers (only one adjacent pair is independent), so HIP streams or
  graphs would have nothing to run in parallel.

## Layout


```
linux/                 the Linux version (the reference implementation)
  src/core/              network runtime: graph, Vulkan helpers, planner
  src/pe/                the Windows DLLs as run under Proton: the OptiScaler plugin with NR Control, ReShade add-on
  src/layer/             the int4 levels' Vulkan layer (ReShade routes)
  src/ui/                menu contents shared by NR Control and the ReShade add-on
  shaders/rdna4/         the network (pipelines.json lists every pipeline and its defines)
  shaders/passes/        the passes around it (motion estimation, depth, alpha)
  shaders/renodx/        RenoDX's shaders for the RenoDX style (MIT, with its licence)
  shaders/renodx-fast/   Passes (fast); shaders/renodx-prep/: Preprocess
  shaders/frame-reuse/   frame reuse
  shaders/wilsjo2/       the wilsjo2 style and HUD FIX
  build/                 build_network.py, build_package.sh, build_asi.sh, ...
  package/               installer, README and model-tools/ (model extraction)
  vulkan-loader/         patches for the Khronos loader used by the reshade-feeder-vulkan/-dx9 routes
windows/               a separate copy for the AMD Windows driver, changed on its own
  src/pe/nr_pe_menu.cpp  NR Control on Windows (DXGI Present hook, D3D11/D3D12 drawing)
  shaders/rdna3/         RDNA3's network sources (build/build_aco_network.py builds the SPIR-V its ACO records were
                         made from; build/check_aco_network.py checks a build against them)
  data/aco/              ACO machine code, one folder per architecture: rdna4/ (the Linux network's records/, int4/: the
                         int4 levels' records) and rdna3/, each with the D3D12 passthrough's kernels (d3d12_outer.nra);
                         build/build_aco_records.py makes the records, build/build_d3d12_outer_aco.py the kernels
  build/x86/             the 32-bit ReShade add-on
fetch_deps.sh          pinned third-party downloads
```

`linux/` and `windows/` share no files on purpose: workarounds for the Windows driver never
touch the Linux version.

The host code and the shaders must be built with the same defines (`*/build/arch/rdna4.sh`); the
runtime refuses a shader folder that disagrees.

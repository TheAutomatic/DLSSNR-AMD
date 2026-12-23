#!/usr/bin/env bash
# Build the Windows-side package (cross-compiled PE, run under Proton):
#   dlssnr-amd/          the network: model, shaders (linux/build/assemble_product_data.sh)
#   reshade/             the ReShade add-on route (Feeder-style motion vectors)
#   vulkan/              ReShade as a Vulkan layer, for Vulkan and D3D9 games
#   optiscaler/          OptiScaler (the official nightly, unmodified) and our NR plugin for it (x86_64 only)
#   model-tools/         rebuilds the model from nvngx_dlssnr.dll at install time
#   CC_SMALL_FP8_OPTIMIZED/        makes CC_SMALL_FP8_OPTIMIZED's weights from CC_SMALL_FP8's at install time
#   CC_SILVER_AARDWOLD_OPTIMIZED/  makes CC_SILVER_AARDWOLD_OPTIMIZED's weights from CC_SILVER_AARDWOLD's at install time
#   install.sh, README.txt
#
#   NR_ARCH=x86_64|i686 bash linux/build/build_package.sh [build dir]
#   NR_MODEL_SILVER_AARDWOLD=CC_SILVER_AARDWOLD.bin  put this model in the package (made from your own DLL by
#                       linux/package/model-tools/extract_model.sh); without it
#                       install.sh needs --dll
#   NR_MODEL_SMALL_FP8=CC_SMALL_FP8.bin  with NR_MODEL_SILVER_AARDWOLD: CC_SMALL_FP8 too (from the 310.9.16 DLL)
#   NR_VERSION=...      override the version (default: from the git tags, linux/build/version.sh)
#   NR_LANG_EXTRA=<dir> test packages only: extra language files (and fonts/) into dlssnr-amd/lang
#   NR_SIGN=1           the package's Windows binaries signed (self-signed, linux/build/sign_pe.py)
#
# Packages also carry int4/, CC_SILVER_AARDWOLD_OPTIMIZED's int4 layers, which install.sh adds: the ReShade add-on
# built again with NR_INT4=1 (this script with NR_INT4=1 NR_PROGRAMS_ONLY=1), the network with them, their data, the
# Vulkan layer and the install-time weights generator (build_int4.sh).
set -euo pipefail
model=${NR_MODEL_SILVER_AARDWOLD:+$(realpath -- "$NR_MODEL_SILVER_AARDWOLD")}
model_small_fp8=${NR_MODEL_SMALL_FP8:+$(realpath -- "$NR_MODEL_SMALL_FP8")}
cd -- "$(dirname -- "$0")/../.."
bash linux/build/check_paths.sh   # UTF-8 paths only in the Windows code (a game folder with any letters)
bash linux/build/check_imgui.sh   # ReShade's ImGui is MSVC's: no ImVec2-returning call from the add-on's code
arch=${NR_ARCH:-x86_64}
case "$arch" in x86_64|i686) ;; *) echo "NR_ARCH must be x86_64 or i686" >&2; exit 2;; esac
if [[ "$arch" == i686 ]]; then default_out=artifacts/package-build/nr32; bits=32; else default_out=artifacts/package-build/nr; bits=64; fi
out=$(realpath -m -- "${1:-$default_out}")
case "$out" in "$(pwd)"/*) ;; *) echo 'build directory must be in the project' >&2; exit 2;; esac
mkdir -p -- "$out"

cxx=${NR_MINGW:-$arch-w64-mingw32-g++}
cc=${NR_MINGW_CC:-$arch-w64-mingw32-gcc}
source linux/build/parallel.sh
command -v "$cxx" >/dev/null || { echo "no mingw cross compiler ($cxx)" >&2; exit 1; }
minhook=artifacts/ref/DLSS5-Feeder/external/minhook
reshade_inc=artifacts/ref/DLSS5-Feeder/external/reshade/include
for dir in "$minhook" "$reshade_inc" artifacts/ref/reshade-shaders artifacts/ref/vort_Shaders; do
    [[ -d "$dir" ]] || { echo "missing reference tree: $dir" >&2; exit 1; }
done
source linux/build/arch/rdna4.sh

# ---- compile ----------------------------------------------------------------
common=(-std=c++17 -O2 -DNDEBUG -Itoolchain/Vulkan-Headers/include -Ilinux/src -Ilinux/src/core -Ilinux/src/layer -Ilinux/src/pe -I"$out")
# (NR_RESHADE_ROUTE: these are the ReShade add-on's objects, all of them - the route's defaults, nr_fast_passes.hpp)
common+=(-DNR_RESHADE_ROUTE=1)
[[ "${NR_INT4:-0}" == 1 ]] && common+=(-DNR_INT4=1)   # the build of the programs with the int4 layers (int4/ below)
par "$cxx" "${common[@]}" "${NR_PRODUCT_DEFINES[@]}" -c linux/src/core/nr_runtime.cpp -o "$out/nr_runtime.o"
par "$cxx" "${common[@]}" -c linux/src/core/nr_native_plan.cpp -o "$out/nr_native_plan.o"
par "$cxx" "${common[@]}" -c linux/src/core/nr_renodx.cpp -o "$out/nr_renodx.o"
par "$cxx" "${common[@]}" -c linux/src/core/nr_frame_reuse.cpp -o "$out/nr_frame_reuse.o"   # NRFrameReuse
par "$cxx" "${common[@]}" -c linux/src/core/nr_wilsjo2.cpp -o "$out/nr_wilsjo2.o"   # its Stage: HUD FIX on this route
par "$cxx" "${common[@]}" -c linux/src/pe/nr_pe_log.cpp -o "$out/log.o"
par "$cxx" "${common[@]}" -c linux/src/pe/nr_pe_interop.cpp -o "$out/interop.o"
par "$cxx" "${common[@]}" -c linux/src/pe/nr_vram_ledger.cpp -o "$out/vram_ledger.o"
par "$cxx" "${common[@]}" -I"$minhook/include" -c linux/src/pe/nr_pe_vkdevice.cpp -o "$out/vkdevice.o"
par "$cxx" "${common[@]}" -c linux/src/pe/nr_pe_session.cpp -o "$out/session.o"
par "$cxx" "${common[@]}" -c linux/src/pe/nr_pe_config.cpp -o "$out/config.o"
par "$cxx" "${common[@]}" -c linux/src/pe/nr_screenshot.cpp -o "$out/screenshot.o"
# ReShade's headers include <Windows.h>; the case shim maps that onto mingw's.
par "$cxx" "${common[@]}" -Ilinux/src/pe/reshade_compat -I"$reshade_inc" -I"$minhook/include" \
    -Iartifacts/ref/DLSS5-Feeder/external/imgui -Ilinux/src/ui -c linux/src/pe/nr_reshade_addon.cpp -o "$out/reshade_addon.o"
for unit in hook buffer trampoline; do
    par "$cc" -O2 -I"$minhook/include" -I"$minhook/src" -c "$minhook/src/$unit.c" -o "$out/mh_$unit.o"
done
hde=hde64; [[ "$arch" == i686 ]] && hde=hde32
par "$cc" -O2 -I"$minhook/include" -I"$minhook/src" -c "$minhook/src/hde/$hde.c" -o "$out/mh_$hde.o"
ldflags=(-ld3d12 -ldxgi -ldwmapi -lgdi32 -lole32 -static -static-libgcc -static-libstdc++)
[[ "$arch" == i686 ]] && ldflags+=(-Wl,--kill-at)   # undecorated stdcall exports

# ---- Vulkan entry points ------------------------------------------------------
# The DLLs must not import vulkan-1.dll: a static import loads winevulkan when
# the DLL loads, before the game has set up its own graphics stack (Monster
# Hunter Wilds dies from that). Every vk* call goes through a pointer instead,
# filled by nr_vk_load() once the game has loaded Vulkan. The symbol list is
# whatever a trial link reports as undefined, so it cannot go stale.
par_wait
runtime_objs=("$out/session.o" "$out/config.o" "$out/screenshot.o" "$out/interop.o" "$out/vram_ledger.o" "$out/log.o" "$out/vkdevice.o"
              "$out/nr_runtime.o" "$out/nr_native_plan.o" "$out/nr_renodx.o" "$out/nr_frame_reuse.o" "$out/nr_wilsjo2.o")
undefined=$({ "$cxx" -shared -o /dev/null "$out/reshade_addon.o" "${runtime_objs[@]}" \
    "$out"/mh_*.o "${ldflags[@]}" 2>&1 || true; } |
    grep -o "undefined reference to \`_*vk[A-Za-z0-9_@]*'" | sed "s/.*\`//; s/'//" | sort -u)
plain() { echo "$1" | sed 's/^_//; s/@[0-9]*$//'; }
{
    echo '// Generated by linux/build/build_package.sh.'
    echo '    .text'
    for sym in $undefined; do
        base=$(plain "$sym")
        if [[ "$arch" == i686 ]]; then
            label="_${sym#_}"
            printf '    .globl %s\n%s:\n    jmp *_nr_vk_p_%s\n' "$label" "$label" "$base"
        else
            printf '    .globl %s\n%s:\n    jmp *nr_vk_p_%s(%%rip)\n' "$sym" "$sym" "$base"
        fi
    done
    echo '    .data'
    for sym in $undefined; do
        base=$(plain "$sym")
        if [[ "$arch" == i686 ]]; then
            printf '    .globl _nr_vk_p_%s\n    .align 4\n_nr_vk_p_%s:\n    .long _nr_vk_unresolved\n' "$base" "$base"
        else
            printf '    .globl nr_vk_p_%s\n    .align 8\nnr_vk_p_%s:\n    .quad nr_vk_unresolved\n' "$base" "$base"
        fi
    done
} > "$out/vulkan_lazy.s"
{
    echo '// Generated by linux/build/build_package.sh.'
    echo '#include <windows.h>'
    echo 'long nr_vk_unresolved(void) { return -3; }   // VK_ERROR_INITIALIZATION_FAILED'
    for sym in $undefined; do printf 'extern void* nr_vk_p_%s;\n' "$(plain "$sym")"; done
    printf 'static const char* const nr_vk_names[] = {'
    for sym in $undefined; do printf '"%s", ' "$(plain "$sym")"; done
    echo '};'
    printf 'static void** const nr_vk_slots[] = {'
    for sym in $undefined; do printf '&nr_vk_p_%s, ' "$(plain "$sym")"; done
    echo '};'
    # device-level commands (their first parameter a VkDevice, VkQueue or VkCommandBuffer): the rest take the
    # loader's instance / physical-device objects and stay the loader's in nr_vk_device_direct
    instance_level='^vk(CreateInstance|DestroyInstance|EnumerateInstance.*|EnumeratePhysicalDevice.*|GetPhysicalDevice.*|CreateDevice|EnumerateDevice.*|GetInstanceProcAddr|GetDeviceProcAddr|Create.*SurfaceKHR|DestroySurfaceKHR|.*DebugUtils.*|.*DebugReport.*)$'
    printf 'static const unsigned char nr_vk_device_level[] = {'
    for sym in $undefined; do
        if [[ "$(plain "$sym")" =~ $instance_level ]]; then printf '0, '; else printf '1, '; fi
    done
    echo '};'
    cat <<'C'
#define NR_VK_COUNT (sizeof nr_vk_names / sizeof nr_vk_names[0])
static HMODULE nr_vk_from;
const char* nr_vk_source = "none";      /* the DLL the entry points came from, for the log */
int nr_vk_missing;                       /* entry points that DLL does not export (they return an error, or do nothing) */
const char* nr_vk_first_missing = "";
static int nr_vk_complete(HMODULE m) {
    for (unsigned i = 0; i < NR_VK_COUNT; ++i) if (!GetProcAddress(m, nr_vk_names[i])) return 0;
    return 1;
}
/* Safe to call again: it changes nothing unless the DLL to take the entry points from has changed.
   vkd3d-proton and DXVK call Wine's winevulkan.dll directly, never vulkan-1.dll, so the instance, device and command
   buffers they hand over are winevulkan's own objects. Proton's vulkan-1.dll only forwards to winevulkan.dll, which
   makes the two the same; with a native Khronos vulkan-1.dll (Proton's nativevulkanloader option, which Steam sets
   for some games) the loader takes those objects for its own and the first call crashes. So winevulkan.dll when it
   is in the process and exports every entry point; the winevulkan.dll forwarder of this package's Vulkan routes
   exports only a few and leaves those routes on vulkan-1.dll, the loader the game's device was made through. */
static int nr_vk_loader;
/* ReShade Vulkan handles belong to the loader, even when its Wine driver is also loaded. */
void nr_vk_use_loader(int yes) { nr_vk_loader = yes; }
void nr_vk_load(void) {
    HMODULE m = GetModuleHandleW(L"winevulkan.dll");
    int wine = !nr_vk_loader && m && nr_vk_complete(m);
    if (!wine) {
        m = GetModuleHandleW(L"vulkan-1.dll");
        if (!m) m = LoadLibraryW(L"vulkan-1.dll");
    }
    if (!m || m == nr_vk_from) return;
    nr_vk_from = m;
    nr_vk_source = wine ? "winevulkan.dll" : "vulkan-1.dll";
    nr_vk_missing = 0;
    nr_vk_first_missing = "";
    for (unsigned i = 0; i < NR_VK_COUNT; ++i) {
        void* p = (void*)GetProcAddress(m, nr_vk_names[i]);
        if (!p) {
            p = (void*)nr_vk_unresolved;
            if (!nr_vk_missing++) nr_vk_first_missing = nr_vk_names[i];
        }
        *nr_vk_slots[i] = p;
    }
}
/* ReShade's Vulkan layer drops a device from its table before it tells the add-ons the device is going (its
   vkDestroyDevice): a call of ours through the loader then lands in ReShade's hooks of that device and crashes there.
   While the add-on frees NR's objects of that device, its device-level entry points are the driver's own - the
   winevulkan.dll the loader took as its driver (not this package's forwarder of the same name: the one that exports
   the device functions itself). nr_vk_device_direct(0, 0) puts the loader's back. 1: switched, 0: nothing to switch
   (the entry points are the driver's already), -1: needed but the driver's functions were not found. */
#include <tlhelp32.h>
static void* nr_vk_saved[NR_VK_COUNT];
static int nr_vk_direct_on;
int nr_vk_device_direct(void* device, int on) {
    if (!on) {
        if (nr_vk_direct_on)
            for (unsigned i = 0; i < NR_VK_COUNT; ++i) *nr_vk_slots[i] = nr_vk_saved[i];
        nr_vk_direct_on = 0;
        return 1;
    }
    if (nr_vk_direct_on) return 1;
    if (!device || nr_vk_from == GetModuleHandleW(L"winevulkan.dll")) return 0;
    HMODULE driver = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, 0);
    if (snap == INVALID_HANDLE_VALUE) return -1;
    MODULEENTRY32W me; me.dwSize = sizeof me;
    for (BOOL more = Module32FirstW(snap, &me); more && !driver; more = Module32NextW(snap, &me))
        if (!lstrcmpiW(me.szModule, L"winevulkan.dll") && GetProcAddress(me.hModule, "vkDestroyImage"))
            driver = me.hModule;
    CloseHandle(snap);
    if (!driver) return -1;
    typedef void* (__stdcall *gdpa_t)(void*, const char*);   /* PFN_vkGetDeviceProcAddr (VKAPI_CALL = __stdcall) */
    gdpa_t gdpa = (gdpa_t)(void*)GetProcAddress(driver, "vkGetDeviceProcAddr");
    if (!gdpa || !gdpa(device, "vkDestroyImage")) return -1;
    for (unsigned i = 0; i < NR_VK_COUNT; ++i) {
        nr_vk_saved[i] = *nr_vk_slots[i];
        void* p = nr_vk_device_level[i] ? gdpa(device, nr_vk_names[i]) : 0;
        if (p) *nr_vk_slots[i] = p;
    }
    nr_vk_direct_on = 1;
    return 1;
}
C
} > "$out/vulkan_lazy.c"
"$cc" -c "$out/vulkan_lazy.s" -o "$out/vulkan_lazy_s.o"
"$cc" -O2 -c "$out/vulkan_lazy.c" -o "$out/vulkan_lazy_c.o"
echo "vulkan entry points resolved at run time: $(echo "$undefined" | grep -c .)"
lazy=("$out/vulkan_lazy_s.o" "$out/vulkan_lazy_c.o")

# ---- link ---------------------------------------------------------------------
"$cxx" -shared -o "$out/dlssnr_amd.addon$bits" "$out/reshade_addon.o" "${runtime_objs[@]}" \
    "${lazy[@]}" "$out"/mh_*.o "${ldflags[@]}"
[[ -n "${NR_PROGRAMS_ONLY:-}" ]] && exit 0

# ---- package ------------------------------------------------------------------
pkg="$out/package"
rm -rf -- "$pkg"; mkdir -p -- "$pkg"
bash linux/build/assemble_product_data.sh "$pkg" ${model:+--silver-aardwold-model "$model"} \
    ${model:+${model_small_fp8:+--small-fp8-model "$model_small_fp8"}}
# NR_LANG_EXTRA=<dir> (test packages only): its language files (*.txt) into dlssnr-amd/lang and its fonts with their
# licences (fonts/) into dlssnr-amd/lang/fonts, for a language file's @font = fonts/<file> (as the Windows package)
if [[ -n "${NR_LANG_EXTRA:-}" ]]; then
    [[ -d "$NR_LANG_EXTRA" ]] || { echo "NR_LANG_EXTRA: no such folder: $NR_LANG_EXTRA" >&2; exit 1; }
    cp -- "$NR_LANG_EXTRA"/*.txt "$pkg/dlssnr-amd/lang/"
    [[ -d "$NR_LANG_EXTRA/fonts" ]] && cp -r -- "$NR_LANG_EXTRA/fonts" "$pkg/dlssnr-amd/lang/"
fi

# model-tools/: what install.sh --dll runs to rebuild the model from the DLL.
mt="$pkg/model-tools"
mkdir -p -- "$mt"
cp -- linux/package/model-tools/* "$mt/"

# reshade/: copied into the game folder as-is (ReShade as dxgi.dll).
rs="$pkg/reshade"
mkdir -p -- "$rs/reshade-shaders/Shaders" "$rs/reshade-shaders/Textures"
cp -- "$out/dlssnr_amd.addon$bits" "$rs/"
cp -- artifacts/ref/DLSS5-Feeder/shaders/DLSS5_Feed.fx "$rs/reshade-shaders/Shaders/"
cp -- artifacts/ref/DLSS5-Feeder/LICENSE "$rs/reshade-shaders/Shaders/DLSS5_Feed-LICENSE.txt"
cp -- artifacts/ref/reshade-shaders/Shaders/ReShade.fxh artifacts/ref/reshade-shaders/Shaders/ReShadeUI.fxh \
      "$rs/reshade-shaders/Shaders/"
cp -r -- artifacts/ref/vort_Shaders/Shaders/. "$rs/reshade-shaders/Shaders/"
cp -r -- artifacts/ref/vort_Shaders/Textures/. "$rs/reshade-shaders/Textures/"
cp -- artifacts/ref/vort_Shaders/LICENSE "$rs/reshade-shaders/Shaders/vort-LICENSE.txt"
# Wine's d3dcompiler_47 (vkd3d-shader) rejects `[fastopt]` and nested unrolls;
# the shipped copies are patched for it.
python3 linux/build/patch_reshade_effects.py "$rs/reshade-shaders/Shaders"
[[ -f "artifacts/ref/reshade-6.8.0/ReShade$bits.dll" ]] || { echo "missing artifacts/ref/reshade-6.8.0/ReShade$bits.dll" >&2; exit 1; }
cp -- "artifacts/ref/reshade-6.8.0/ReShade$bits.dll" "$rs/dxgi.dll"
cp -- artifacts/ref/reshade-6.8.0/ReShade-LICENSE.md "$rs/ReShade-LICENSE.md"
# OverlayCollapsed: ReShade's built-in Generic Depth add-on folded in the Add-ons tab (its list can be very long); a
# built-in add-on named there starts folded
cat > "$rs/ReShade.ini" <<'INI'
[GENERAL]
EffectSearchPaths=.\reshade-shaders\Shaders\**
TextureSearchPaths=.\reshade-shaders\Textures\**
PresetPath=.\ReShadePreset.ini
PerformanceMode=0
[OVERLAY]
TutorialProgress=4
[ADDON]
AddonPath=.\
OverlayCollapsed=Generic Depth
INI
cat > "$rs/ReShadePreset.ini" <<'INI'
PreprocessorDefinitions=DLSS5_MV_PROVIDER=2,V_MV_MODE=1,V_ENABLE_MOT_BLUR=0,V_ENABLE_TAA=0
Techniques=vort_MotionEffects@vort_Motion.fx,DLSS5_Feed@DLSS5_Feed.fx
TechniqueSorting=vort_MotionEffects@vort_Motion.fx,DLSS5_Feed@DLSS5_Feed.fx
INI

# vulkan/: ReShade as a Vulkan layer, through the patched Khronos loader and a
# winevulkan.dll forwarder (linux/build/build_vulkan_loader.sh). Used for Vulkan
# games and for D3D9 games, whose d3d9 is DXVK under Proton.
vl=artifacts/vulkan-loader/$arch
[[ -f "$vl/vulkan-1.dll" && -f "$vl/winevulkan.dll" ]] || { echo "missing $vl (run linux/build/build_vulkan_loader.sh)" >&2; exit 1; }
vk="$pkg/vulkan"
mkdir -p -- "$vk/vk-override/implicit_layer" "$vk/vk-override/explicit_layer"
cp -- "$vl/vulkan-1.dll" "$vl/winevulkan.dll" "$vl/PATCHES.diff" "$vk/"
cp -- "$vl/LICENSE.txt" "$vk/Vulkan-Loader-LICENSE.txt"
cp -- "artifacts/ref/reshade-6.8.0/ReShade$bits.dll" "$vk/ReShade$bits.dll"
cat > "$vk/vk-override/nr-icd.json" <<'JSON'
{ "file_format_version": "1.0.0", "ICD": { "library_path": "C:\\windows\\system32\\winevulkan.dll", "api_version": "1.3.0" } }
JSON
touch "$vk/vk-override/explicit_layer/.keep"
cat > "$vk/vk-override/implicit_layer/ReShade$bits.json" <<JSON
{
  "file_format_version": "1.0.0",
  "layer": {
    "name": "VK_LAYER_reshade",
    "type": "GLOBAL",
    "library_path": "..\\\\..\\\\ReShade$bits.dll",
    "api_version": "1.3.0",
    "implementation_version": "1",
    "description": "ReShade",
    "functions": {
      "vkGetInstanceProcAddr": "vkGetInstanceProcAddr",
      "vkGetDeviceProcAddr": "vkGetDeviceProcAddr",
      "vkNegotiateLoaderLayerInterfaceVersion": "vkNegotiateLoaderLayerInterfaceVersion"
    },
    "disable_environment": { "DISABLE_RESHADE": "1" }
  }
}
JSON
# Old D3D9 games are not reversed-Z.
sed 's/^PreprocessorDefinitions=.*/&,RESHADE_DEPTH_INPUT_IS_REVERSED=0/' "$rs/ReShadePreset.ini" > "$vk/ReShadePreset-d3d9.ini"

# optiscaler/ (x86_64 only): OptiScaler as released - the official nightly this package was tested with, unpacked from its
# archive, every file unmodified (optiscaler/release) - with its licence (GPL-3.0, from its source tree at that commit);
# and our NR as an OptiScaler plugin (optiscaler/asi): dlssnr-amd.asi, installed into OptiScaler\plugins, which runs NR
# on the game's own upscaler call and draws NR Control, and NR Control's swap-chain probe (into dlssnr-amd\; the
# wilsjo2 processing's shaders are in dlssnr-amd\shaders\wilsjo2 for every route, assemble_product_data.sh). The plugin
# is built with the int4 layers (it adds the device extensions they need itself: no Vulkan layer on this route).
if [[ "$arch" == x86_64 ]]; then
    opti_7z=${NR_OPTI_ARCHIVE:-artifacts/ref/downloads/OptiScaler_v10.0.0-pre1_20261127_a1e0e193.7z}
    opti_license=${NR_OPTI_LICENSE:-artifacts/ref/optiscaler-nightly-20261127/LICENSE}
    [[ -f "$opti_7z" && -f "$opti_license" ]] || { echo "missing $opti_7z or $opti_license" >&2; exit 1; }
    if [[ -z "${NR_OPTI_ARCHIVE:-}" ]]; then   # the archive the package was tested with
        [[ "$(sha256sum -- "$opti_7z" | cut -d' ' -f1)" == 272f073566fa2634e2c9827abcc496d5b3f3e9b4575b9520e472f4fda3d575f7 ]] ||
            { echo "$opti_7z is not the tested OptiScaler nightly-20261127" >&2; exit 1; }
    fi
    command -v 7z >/dev/null || { echo "7z is needed to unpack $opti_7z" >&2; exit 1; }
    rm -rf -- "$pkg/optiscaler"
    mkdir -p -- "$pkg/optiscaler/release" "$pkg/optiscaler/asi"
    7z x -y -o"$pkg/optiscaler/release" -- "$opti_7z" > /dev/null
    [[ -f "$pkg/optiscaler/release/OptiScaler.dll" && -f "$pkg/optiscaler/release/OptiScaler.ini" &&
       -d "$pkg/optiscaler/release/OptiScaler" ]] || { echo "$opti_7z is not laid out as OptiScaler v10" >&2; exit 1; }
    cp -- "$opti_license" "$pkg/optiscaler/OptiScaler_LICENSE.txt"
    # Where OptiScaler's source is (GPL-3.0: directions to the corresponding source beside the binaries): the commit and
    # the release archive fetch_deps.sh takes; an NR_OPTI_ARCHIVE of one's own: the repository only.
    {
        echo "OptiScaler (optiscaler/release) is shipped unmodified under the GNU General Public License v3.0 (OptiScaler_LICENSE.txt)."
        echo "Its source: https://github.com/optiscaler/OptiScaler"
        if [[ -z "${NR_OPTI_ARCHIVE:-}" ]]; then
            opti_commit=$(sed -n 's|.*raw\.githubusercontent\.com/optiscaler/OptiScaler/\([0-9a-f]\{40\}\)/LICENSE.*|\1|p' fetch_deps.sh | head -1)
            opti_url=$(sed -n 's|.*\(https://github\.com/optiscaler/[^ ]*\.7z\).*|\1|p' fetch_deps.sh | head -1)
            [[ -n "$opti_commit" && -n "$opti_url" ]] || { echo "fetch_deps.sh names no OptiScaler commit / archive" >&2; exit 1; }
            echo "The source of this build: https://github.com/optiscaler/OptiScaler/tree/$opti_commit"
            echo "The release archive it was unpacked from: $opti_url"
        fi
    } > "$pkg/optiscaler/OptiScaler_SOURCE.txt"
    # stamped with the package's version (its log line and NR Control's title), not the bare commit
    NR_STAMP=$(bash linux/build/version.sh) bash linux/build/build_asi.sh artifacts/optiscaler/asi > /dev/null
    cp -- artifacts/optiscaler/asi/dlssnr-amd.asi artifacts/optiscaler/asi/nr_present_probe.exe "$pkg/optiscaler/asi/"
    # the notices of what dlssnr-amd.asi has compiled in: NR Control's font (Inter, SIL OFL 1.1) and Dear ImGui (MIT)
    cp -- "${NR_MENU_FONT_LICENSE:-toolchain/fonts/inter-4.1/LICENSE.txt}" "$pkg/optiscaler/asi/Inter-LICENSE.txt"
    cp -- "${NR_IMGUI_ROOT:-toolchain/imgui-nr}/LICENSE.txt" "$pkg/optiscaler/asi/DearImGui-LICENSE.txt"
    cmp -s <(cd artifacts/optiscaler/asi/shaders/wilsjo2 && sha256sum -- *.spv) <(cd "$pkg/dlssnr-amd/shaders/wilsjo2" && sha256sum -- *.spv) ||
        { echo "the plugin's wilsjo2 shaders are not dlssnr-amd/shaders/wilsjo2's" >&2; exit 1; }
    cp -- linux/package/optiscaler/patch_ini.py "$pkg/optiscaler/"
    # vulkan-1.dll for the game folder, its exports forwarded to winevulkan.dll (linux/vulkan-loader/vulkan1_forwarder.c)
    "$cc" -shared -o "$pkg/optiscaler/vulkan-1.dll" linux/vulkan-loader/vulkan1_forwarder.c \
        linux/vulkan-loader/vulkan1_forwarder.def
fi

# dlssnr-amd.ini, put in place at install (the text the programs write themselves, linux/package/make_ini.py)
python3 linux/package/make_ini.py linux/src/pe/nr_pe_config.cpp "$pkg/ini" > /dev/null

# int4/: the int4 layers of CC_SILVER_AARDWOLD_OPTIMIZED and CC_SMALL_FP8_OPTIMIZED. The int4 build of the programs that
# differ, dlssnr-amd/int4/layer (the Vulkan layer), CC_SILVER_AARDWOLD_OPTIMIZED's levels with int4 layers (network,
# quantisers, recovery tables, settings), the weights generator and the SHA-256 of what it must make
# from CC_SILVER_AARDWOLD_OPTIMIZED's weights (linux/data/CC_SILVER_AARDWOLD_OPTIMIZED-balanced/<arch>/CC_SILVER_AARDWOLD_OPTIMIZED_INT4.bin.sha256, checked by install.sh).
# i686: no OptiScaler route, so only the add-on; the layer comes in both widths (build_int4.sh NR_LAYER32).
if [[ "$arch" == x86_64 || "$arch" == i686 ]]; then
    i4="$pkg/int4"
    NR_INT4=1 NR_PROGRAMS_ONLY=1 bash linux/build/build_package.sh "$out/int4"
    layer32=0; [[ "$arch" == i686 ]] && layer32=1
    NR_LAYER32=$layer32 bash linux/build/build_int4.sh "$out/int4/parts" > /dev/null
    mkdir -p -- "$i4/reshade" "$i4/dlssnr-amd"
    cp -- "$out/int4/dlssnr_amd.addon$bits" "$i4/reshade/"
    mkdir -p -- "$i4/dlssnr-amd/int4"
    cp -r -- "$out/int4/parts/layer" "$i4/dlssnr-amd/int4/layer"
    for n in CC_SILVER_AARDWOLD_OPTIMIZED-balanced CC_SILVER_AARDWOLD_OPTIMIZED-performance CC_SILVER_AARDWOLD_OPTIMIZED-ultra; do
        cp -r -- "$out/int4/parts/$n" "$i4/dlssnr-amd/$n"
    done
    # CC_SMALL_FP8_OPTIMIZED's int4 layers (Ultra Performance): dlssnr-amd/CC_SMALL_FP8_OPTIMIZED-ultra and the SHA-256
    # of the weights the generator (--network CC_SMALL_FP8_OPTIMIZED) must make from CC_SMALL_FP8_OPTIMIZED's
    # (linux/data/CC_SMALL_FP8_OPTIMIZED-ultra/<arch>/CC_SMALL_FP8_OPTIMIZED_INT4.bin.sha256)
    cp -r -- "$out/int4/parts/CC_SMALL_FP8_OPTIMIZED-ultra" "$i4/dlssnr-amd/CC_SMALL_FP8_OPTIMIZED-ultra"
    cp -- "linux/data/CC_SMALL_FP8_OPTIMIZED-ultra/$NR_GPU_ARCH/CC_SMALL_FP8_OPTIMIZED_INT4.bin.sha256" "$i4/CC_SMALL_FP8_OPTIMIZED_INT4.bin.sha256"
    # ... and of the 1440p-class frames' (--sink, from CC_SMALL_FP8_OPTIMIZED-ultra/vit-sink)
    cp -- "linux/data/CC_SMALL_FP8_OPTIMIZED-ultra/$NR_GPU_ARCH/CC_SMALL_FP8_OPTIMIZED_INT4_SINK.bin.sha256" "$i4/CC_SMALL_FP8_OPTIMIZED_INT4_SINK.bin.sha256"
    cp -- "$out/int4/parts/dlssnr-int4-weights" "$i4/"
    cp -- "linux/data/CC_SILVER_AARDWOLD_OPTIMIZED-balanced/$NR_GPU_ARCH/CC_SILVER_AARDWOLD_OPTIMIZED_INT4.bin.sha256" "$i4/CC_SILVER_AARDWOLD_OPTIMIZED_INT4.bin.sha256"
    # RDNA3 / RDNA3.5 INT4 shaders go directly into dlssnr-amd/rdna3/ (install.sh copies dlssnr-amd/ recursively,
    # keeping compat.json layoutSchema 1 intact).
    for n in CC_SILVER_AARDWOLD_OPTIMIZED-balanced CC_SILVER_AARDWOLD_OPTIMIZED-performance CC_SILVER_AARDWOLD_OPTIMIZED-ultra \
             CC_SMALL_FP8_OPTIMIZED-ultra; do
        mkdir -p -- "$pkg/dlssnr-amd/rdna3/$n"
        cp -r -- "$out/int4/parts/rdna3/$n/shaders" "$pkg/dlssnr-amd/rdna3/$n/shaders"
    done
fi
# CC_SMALL_FP8_OPTIMIZED/: what install.sh makes CC_SMALL_FP8_OPTIMIZED's weights with - the difference of its fitted
# weights from CC_SMALL_FP8's (linux/data/CC_SMALL_FP8_OPTIMIZED: each changed entry XOR CC_SMALL_FP8's, so it holds none
# of NVIDIA's weights; Performance's own entries added as "performance/<name>"), the program that applies it, and the
# SHA-256 of the result. Its shaders are in dlssnr-amd/CC_SMALL_FP8_OPTIMIZED/ (Quality) and
# dlssnr-amd/CC_SMALL_FP8_OPTIMIZED-performance/.
mkdir -p -- "$pkg/CC_SMALL_FP8_OPTIMIZED"
cp -- linux/data/CC_SMALL_FP8_OPTIMIZED/CC_SMALL_FP8_OPTIMIZED.delta linux/data/CC_SMALL_FP8_OPTIMIZED/CC_SMALL_FP8_OPTIMIZED.bin.sha256 \
    linux/build/delta_weights.py "$pkg/CC_SMALL_FP8_OPTIMIZED/"
# CC_SILVER_AARDWOLD_OPTIMIZED/: the same for CC_SILVER_AARDWOLD_OPTIMIZED, from CC_SILVER_AARDWOLD's weights
# (linux/data/CC_SILVER_AARDWOLD_OPTIMIZED). Its shaders are in dlssnr-amd/CC_SILVER_AARDWOLD_OPTIMIZED/; its int4 layers'
# weights are made from the result (int4/ above).
mkdir -p -- "$pkg/CC_SILVER_AARDWOLD_OPTIMIZED"
cp -- linux/data/CC_SILVER_AARDWOLD_OPTIMIZED/CC_SILVER_AARDWOLD_OPTIMIZED.delta \
    linux/data/CC_SILVER_AARDWOLD_OPTIMIZED/CC_SILVER_AARDWOLD_OPTIMIZED.bin.sha256 linux/build/delta_weights.py \
    "$pkg/CC_SILVER_AARDWOLD_OPTIMIZED/"
cp -- linux/package/install.sh linux/package/README.txt linux/package/lumenite.py LICENSE NOTICE "$pkg/"
chmod +x "$pkg/install.sh" "$mt/extract_model.sh"
# compat.json: what this package is, for a tool that installs it (an outside launcher recognises the package by it).
# layoutSchema goes up when the package's folder layout changes. Nothing of NR reads it.
printf '{\n  "component": "dlssnr",\n  "layoutSchema": 1,\n  "minLauncherVersion": "2.2.0-alpha2"\n}\n' > "$pkg/compat.json"

# NR_SIGN=1: every Windows binary without a signature of its own signed with a self-signed certificate made for this
# build (linux/build/sign_pe.py; some games load only signed DLLs and do not ask by whom)
[[ "${NR_SIGN:-0}" == 1 ]] && python3 linux/build/sign_pe.py "$pkg"

# No build step's leftovers in the package (Python bytecode).
left=$(find "$pkg" \( -name __pycache__ -o -name '*.pyc' \) -print)
[[ -z "$left" ]] || { echo "Python bytecode in the package:" >&2; echo "$left" >&2; exit 1; }

# ---- archive ------------------------------------------------------------------
version=$(bash linux/build/version.sh)
archive="DLSSNR-AMD-Vulkan-Linux-$version-$arch.tar.gz"
tar -C "$pkg" -czf "$out/$archive" .
# The finished package goes beside the installer sources in linux/package/ (not in git).
mv -f -- "$out/$archive" "linux/package/$archive"   # one copy only; package-build/ is scratch
du -sh -- "$pkg"
sha256sum -- "linux/package/$archive"

if [[ "$arch" == x86_64 ]]; then
    # Slim RedOtter launcher hot-update package (omits optiscaler/release/).
    pkg_launcher="$out/package-launcher-x86_64"
    rm -rf -- "$pkg_launcher"; cp -a --reflink=auto -- "$pkg" "$pkg_launcher"
    rm -rf -- "$pkg_launcher/optiscaler/release" "$pkg_launcher/optiscaler/OptiScaler_LICENSE.txt" "$pkg_launcher/optiscaler/OptiScaler_SOURCE.txt"
    launcher_archive="RedOtter-dlssnr-linux64-$version.tar.gz"
    tar -C "$pkg_launcher" -czf "$out/$launcher_archive" .
    mv -f -- "$out/$launcher_archive" "linux/package/$launcher_archive"
    du -sh -- "$pkg_launcher"
    sha256sum -- "linux/package/$launcher_archive"
fi

#!/usr/bin/env bash
# Build the Windows package (64-bit games on the AMD Windows driver):
#   dlssnr-amd/     the network: Windows shaders (windows/build/assemble_product_data.sh), and in aco/ the
#                   same network as ACO's machine code (ACO Mode, always tried first), one folder per architecture:
#                   rdna4/ for RDNA 4 and rdna3/ for RDNA 3 and 3.5. The latter has separate
#                   directories for the optimized network levels.
#   model-tools/    dlssnr_extract_model.exe: install.ps1 makes the model from the user's nvngx_dlssnr.dll;
#                   dlssnr-int4-weights.exe: and the int4 layers' weights from the optimized networks'
#   CC_SMALL_FP8_OPTIMIZED/        its weights as a difference from CC_SMALL_FP8's (install.ps1 applies it)
#   CC_SILVER_AARDWOLD_OPTIMIZED/  its weights as a difference from CC_SILVER_AARDWOLD's (the same)
#   optiscaler/     OptiScaler (the official nightly, unmodified) and our NR plugin for it
#   reshade/        ReShade + our add-on: dxgi.dll in DX10/11/12 games, a Vulkan layer otherwise
#   dxvk/           D3D9 -> Vulkan, for the DX9 route only
#   vulkan/         the Khronos loader the Vulkan-layer routes put beside the game
#   install.bat, install.ps1, README.txt
#
#   [NR_MODEL_SILVER_AARDWOLD=CC_SILVER_AARDWOLD.bin [NR_MODEL_SMALL_FP8=CC_SMALL_FP8.bin]] [NR_INT4=0] [NR_LANG_EXTRA=<dir>] [NR_SIGN=1] bash windows/build/build_package.sh [build dir]
#
# The package carries no model: install.ps1 extracts it from the user's nvngx_dlssnr.dll on the first
# install. NR_MODEL_SILVER_AARDWOLD puts a CC_SILVER_AARDWOLD.bin you made yourself into the package (for your own use
# only), and with it NR_MODEL_SMALL_FP8 a CC_SMALL_FP8.bin (from the 310.9.16 DLL).
#
# NR_INT4 (default 1) includes the RDNA 3 and 3.5 levels that use int4.
# install.ps1 selects the optimized weights by GPU family. The available networks depend
# on the models extracted from the user's DLL. Both optimized networks require ACO Mode.
#
# D3D10/11/12 games keep the system's own D3D: the network runs on a Vulkan device of its own and the
# frame crosses over through shared textures and a shared fence (windows/src/pe/nr_pe_bridge.hpp).
# Only DX9 games are translated (DXVK), because D3D9 shares neither textures nor fences.
set -euo pipefail
model=""
if [[ -n "${NR_MODEL_SILVER_AARDWOLD:-}" ]]; then
    [[ -f "$NR_MODEL_SILVER_AARDWOLD" ]] || { echo "NR_MODEL_SILVER_AARDWOLD: no such file: $NR_MODEL_SILVER_AARDWOLD" >&2; exit 1; }
    model=$(realpath -- "$NR_MODEL_SILVER_AARDWOLD")
fi
model_small_fp8=""
if [[ -n "$model" && -n "${NR_MODEL_SMALL_FP8:-}" ]]; then
    [[ -f "$NR_MODEL_SMALL_FP8" ]] || { echo "NR_MODEL_SMALL_FP8: no such file: $NR_MODEL_SMALL_FP8" >&2; exit 1; }
    model_small_fp8=$(realpath -- "$NR_MODEL_SMALL_FP8")
fi
cd -- "$(dirname -- "$0")/../.."
bash windows/build/check_paths.sh   # UTF-8 paths only (a game folder with any letters)
bash windows/build/check_imgui.sh   # ReShade's ImGui is MSVC's: no ImVec2-returning call from the add-on's code
python3 windows/build/check_outer_aco.py > /dev/null
out=$(realpath -m -- "${1:-artifacts/windows/package-build}")
case "$out" in "$(pwd)"/*) ;; *) echo 'build directory must be in the project' >&2; exit 2;; esac
mkdir -p -- "$out"

cxx=x86_64-w64-mingw32-g++
cc=x86_64-w64-mingw32-gcc
command -v "$cxx" >/dev/null || { echo "no mingw cross compiler ($cxx)" >&2; exit 1; }
minhook=artifacts/ref/DLSS5-Feeder/external/minhook
reshade_inc=artifacts/ref/DLSS5-Feeder/external/reshade/include
dxvk=${NR_DXVK:-artifacts/ref/dxvk-ge}   # DXVK from the latest GE-Proton release (fetch_deps.sh --windows)
opti_7z=${NR_OPTI_ARCHIVE:-artifacts/ref/downloads/OptiScaler_v10.0.0-pre1_20261127_a1e0e193.7z}
opti_license=${NR_OPTI_LICENSE:-artifacts/ref/optiscaler-nightly-20261127/LICENSE}
for dir in "$minhook" "$reshade_inc" artifacts/ref/reshade-shaders artifacts/ref/vort_Shaders \
           "$dxvk/x86_64-windows"; do
    [[ -d "$dir" ]] || { echo "missing: $dir" >&2; exit 1; }
done
for f in "$opti_7z" "$opti_license" artifacts/ref/reshade-6.9.1/ReShade64.dll; do
    [[ -f "$f" ]] || { echo "missing: $f" >&2; exit 1; }
done
source windows/build/arch/rdna4.sh
source windows/build/parallel.sh

# ---- the ReShade add-on -----------------------------------------------------------------------
stamp=$(bash windows/build/version.sh)
python3 windows/build/generate_device_chain.py toolchain/Vulkan-Headers "$out/nr_device_chain_sizes.hpp"
common=(-std=c++17 -O2 -DNDEBUG -DNR_BUILD_STAMP="\"$stamp\"" -Itoolchain/Vulkan-Headers/include -Iwindows/src
        -Iwindows/src/core -Iwindows/src/pe -I"$out")
# (NR_RESHADE_ROUTE: these are the ReShade add-on's objects, all of them - the route's defaults, nr_fast_passes.hpp)
common+=(-DNR_RESHADE_ROUTE=1)
[[ "${NR_INT4:-1}" == 1 ]] && common+=(-DNR_INT4=1)
par "$cxx" "${common[@]}" "${NR_PRODUCT_DEFINES[@]}" -c windows/src/core/nr_runtime.cpp -o "$out/nr_runtime.o"
# ReShade's headers include <Windows.h>; the case shim maps that onto mingw's.
par "$cxx" "${common[@]}" -idirafter windows/src/pe/reshade_compat -I"$reshade_inc" -I"$minhook/include" \
    -Iartifacts/ref/DLSS5-Feeder/external/imgui -Iwindows/src/ui -c windows/src/pe/nr_reshade_addon.cpp -o "$out/reshade_addon.o"
par "$cxx" "${common[@]}" -c windows/src/core/nr_native_plan.cpp -o "$out/nr_native_plan.o"
par "$cxx" "${common[@]}" -c windows/src/core/nr_renodx.cpp -o "$out/nr_renodx.o"
par "$cxx" "${common[@]}" -c windows/src/core/nr_wilsjo2.cpp -o "$out/nr_wilsjo2.o"   # its Stage: HUD FIX and the wilsjo2 layers
par "$cxx" "${common[@]}" -c windows/src/pe/nr_vram_ledger.cpp -o "$out/vram_ledger.o"
par "$cxx" "${common[@]}" -c windows/src/pe/nr_pe_log.cpp -o "$out/log.o"
par "$cxx" "${common[@]}" -c windows/src/pe/nr_pe_crash.cpp -o "$out/crash.o"
par "$cxx" "${common[@]}" -c windows/src/pe/nr_pe_interop.cpp -o "$out/interop.o"
par "$cxx" "${common[@]}" -I"$minhook/include" -c windows/src/pe/nr_pe_vkdevice.cpp -o "$out/vkdevice.o"
par "$cxx" "${common[@]}" -c windows/src/pe/nr_pe_session.cpp -o "$out/session.o"
par "$cxx" "${common[@]}" -c windows/src/pe/nr_pe_bridge.cpp -o "$out/bridge.o"
par "$cxx" "${common[@]}" -c windows/src/pe/nr_pe_d3d12split.cpp -o "$out/d3d12split.o"
par "$cxx" "${common[@]}" -c windows/src/pe/nr_pe_config.cpp -o "$out/config.o"
par "$cxx" "${common[@]}" -c windows/src/pe/nr_screenshot.cpp -o "$out/screenshot.o"
par "$cxx" "${common[@]}" -c windows/src/core/nr_frame_reuse.cpp -o "$out/nr_frame_reuse.o"   # NRFrameReuse (the session's)
for unit in hook buffer trampoline; do
    par "$cc" -O2 -I"$minhook/include" -I"$minhook/src" -c "$minhook/src/$unit.c" -o "$out/mh_$unit.o"
done
par "$cc" -O2 -I"$minhook/include" -I"$minhook/src" -c "$minhook/src/hde/hde64.c" -o "$out/mh_hde64.o"
# the Linux network sets the ACO records belong to (linux/build/build_network.py; copied into the package below), beside
# the compiler runs
rm -rf -- "$out"/aco-shaders "$out"/aco-shaders-*
par python3 linux/build/build_network.py rdna4 --out "$out/aco-shaders" > /dev/null
for n in CC_SMALL_FP8_OPTIMIZED CC_SILVER_AARDWOLD_OPTIMIZED; do
    par python3 linux/build/build_network.py rdna4 --network "$n" --out "$out/aco-shaders-$n" > /dev/null
done
par_wait
ldflags=(-ld3d12 -ld3d11 -ldxgi -ldwmapi -lgdi32 -lole32 -static -static-libgcc -static-libstdc++)

# No static import of vulkan-1.dll (it would load before the game set up its graphics): windows/build/vulkan_lazy.sh.
objs=("$out/reshade_addon.o" "$out/session.o" "$out/bridge.o" "$out/d3d12split.o" "$out/config.o" "$out/screenshot.o" "$out/interop.o"
      "$out/vram_ledger.o" "$out/log.o" "$out/crash.o" "$out/vkdevice.o" "$out/nr_runtime.o" "$out/nr_native_plan.o"
      "$out/nr_renodx.o" "$out/nr_frame_reuse.o" "$out/nr_wilsjo2.o" "$out"/mh_*.o)
bash windows/build/vulkan_lazy.sh "$out" "$cxx" -shared "${objs[@]}" "${ldflags[@]}" > /dev/null
"$cxx" -shared -o "$out/dlssnr_amd.addon64" "${objs[@]}" "$out/vulkan_lazy_s.o" "$out/vulkan_lazy_c.o" "${ldflags[@]}"

# ---- the other binaries -------------------------------------------------------------------------
NR_INT4=${NR_INT4:-1} bash windows/build/build_asi.sh artifacts/windows/asi > /dev/null
bash windows/build/build_vulkan_loader.sh > /dev/null
bash windows/build/x86/build32.sh "$minhook" "$out/x86" > /dev/null
NR_ARCH=i686 bash windows/build/build_vulkan_loader.sh > /dev/null

# ---- package ------------------------------------------------------------------------------------
pkg="$out/package"
rm -rf -- "$pkg"; mkdir -p -- "$pkg"
if [[ -n "$model" ]]; then
    bash windows/build/assemble_product_data.sh "$pkg" --silver-aardwold-model "$model" ${model_small_fp8:+--small-fp8-model "$model_small_fp8"}
else
    bash windows/build/assemble_product_data.sh "$pkg"
fi
# NR_LANG_EXTRA=<dir> (test packages only): its language files (*.txt) into dlssnr-amd/lang and its fonts with their
# licences (fonts/) into dlssnr-amd/lang/fonts, for a language file's @font = fonts/<file>
if [[ -n "${NR_LANG_EXTRA:-}" ]]; then
    [[ -d "$NR_LANG_EXTRA" ]] || { echo "NR_LANG_EXTRA: no such folder: $NR_LANG_EXTRA" >&2; exit 1; }
    cp -- "$NR_LANG_EXTRA"/*.txt "$pkg/dlssnr-amd/lang/"
    [[ -d "$NR_LANG_EXTRA/fonts" ]] && cp -r -- "$NR_LANG_EXTRA/fonts" "$pkg/dlssnr-amd/lang/"
fi
# dlssnr-amd/aco/: the network as ACO's machine code, used wherever the driver takes it (ACO Mode; no setting), one
# folder per architecture as in windows/data/aco. rdna4/: one record per pipeline (windows/data/aco/rdna4/records), the
# Linux network the records were made from (linux/build/build_network.py; a record is found by its SPIR-V's hash), the
# template aliases and the D3D12 route's outer kernels.
aco="$pkg/dlssnr-amd/aco"
mkdir -p -- "$aco/rdna4/records"
cp -r -- "$out/aco-shaders" "$aco/rdna4/shaders"
cp -- windows/data/aco/rdna4/records/*.nrp "$aco/rdna4/records/"
cp -- windows/data/aco/rdna4/d3d12_outer.nra "$aco/rdna4/"
cp -- windows/data/aco/rdna4/shell-aliases.txt "$aco/rdna4/"
# Both optimized networks use RDNA 4 records alongside the default network.
for n in CC_SMALL_FP8_OPTIMIZED CC_SILVER_AARDWOLD_OPTIMIZED; do
    mkdir -p -- "$pkg/dlssnr-amd/$n"
    cp -r -- "$out/aco-shaders-$n" "$pkg/dlssnr-amd/$n/shaders"
done
# RDNA3 and RDNA3.5 (nr_gpu_arch.hpp): their own network as ACO's machine code only (windows/data/aco/rdna3/records, one
# record a pipeline), and in place of its SPIR-V the stand-ins the runtime takes for it (rdna3/shaders,
# rdna3/CC_SMALL_FP8_OPTIMIZED/shaders, rdna3/CC_SILVER_AARDWOLD_OPTIMIZED/shaders: each pipeline's interface shell
# naming its record, nr_pipeline_binary.hpp record_reference, with the network's marker files) and the templates
# (shells: small shaders with the network's interfaces) the driver compiles for the containers. CC_SMALL_FP8_OPTIMIZED
# and CC_SILVER_AARDWOLD_OPTIMIZED (at Quality) have their records with the default ones.
mkdir -p -- "$aco/rdna3/records" "$aco/rdna3/CC_SMALL_FP8_OPTIMIZED" "$aco/rdna3/CC_SMALL_FP8_OPTIMIZED-performance" "$aco/rdna3/CC_SILVER_AARDWOLD_OPTIMIZED"
cp -r -- windows/data/aco/rdna3/shaders "$aco/rdna3/shaders"
cp -r -- windows/data/aco/rdna3/CC_SMALL_FP8_OPTIMIZED/shaders "$aco/rdna3/CC_SMALL_FP8_OPTIMIZED/shaders"
cp -r -- windows/data/aco/rdna3/CC_SMALL_FP8_OPTIMIZED-performance/shaders "$aco/rdna3/CC_SMALL_FP8_OPTIMIZED-performance/shaders"
cp -r -- windows/data/aco/rdna3/CC_SILVER_AARDWOLD_OPTIMIZED/shaders "$aco/rdna3/CC_SILVER_AARDWOLD_OPTIMIZED/shaders"
cp -- windows/data/aco/rdna3/records/*.nrp "$aco/rdna3/records/"
cp -- windows/data/aco/rdna3/d3d12_outer.nra "$aco/rdna3/"
cp -r -- windows/data/aco/rdna3/shells "$aco/rdna3/shells"
cp -- windows/data/aco/rdna3/shell-aliases.txt "$aco/rdna3/"
if [[ "${NR_INT4:-1}" == 1 ]]; then
    # The RDNA 3 levels use the original tables and the gfx11 shaders below.
    for n in CC_SILVER_AARDWOLD_OPTIMIZED-balanced CC_SILVER_AARDWOLD_OPTIMIZED-performance CC_SILVER_AARDWOLD_OPTIMIZED-ultra; do
        mkdir -p -- "$pkg/dlssnr-amd/$n"
        cp -r -- linux/data/CC_SILVER_AARDWOLD_OPTIMIZED-balanced/rdna4/{vit,swin,settings.txt} "$pkg/dlssnr-amd/$n/"
        [[ $n == *-ultra ]] && cp -r -- linux/data/CC_SILVER_AARDWOLD_OPTIMIZED-ultra/rdna4/. "$pkg/dlssnr-amd/$n/"
    done
    # gfx11 uses both sets of CC_SMALL_FP8_OPTIMIZED INT4 tables, including the 1440p padding case.
    mkdir -p -- "$pkg/dlssnr-amd/CC_SMALL_FP8_OPTIMIZED-ultra"
    cp -r -- linux/data/CC_SMALL_FP8_OPTIMIZED-ultra/rdna4/{vit,vit-sink,settings.txt} "$pkg/dlssnr-amd/CC_SMALL_FP8_OPTIMIZED-ultra/"
    # RDNA3's int4 levels (the same tables as above): their gfx11 records (aco/rdna3/int4/records, the iu4 rewrite of
    # the NR_I4_MMA2 pairs made with them) and the stand-ins naming them, one folder a level as dlssnr-amd's
    mkdir -p -- "$aco/rdna3/int4"
    cp -r -- windows/data/aco/rdna3/int4/records "$aco/rdna3/int4/records"
    for lv in CC_SILVER_AARDWOLD_OPTIMIZED-balanced CC_SILVER_AARDWOLD_OPTIMIZED-performance CC_SILVER_AARDWOLD_OPTIMIZED-ultra CC_SMALL_FP8_OPTIMIZED-ultra; do
        mkdir -p -- "$aco/rdna3/$lv"
        cp -r -- "windows/data/aco/rdna3/$lv/shaders" "$aco/rdna3/$lv/shaders"
    done
    "$cxx" "${common[@]}" "${NR_PRODUCT_DEFINES[@]}" -c windows/src/tools/nr_int4_weights.cpp -o "$out/int4_weights.o"
    # The generator stops before device creation. Vulkan calls abort if this contract is broken.
    syms=$({ "$cxx" -static -municode -o /dev/null "$out/int4_weights.o" "$out/nr_native_plan.o" 2>&1 || true; } |
           grep -o "undefined reference to .vk[A-Za-z0-9_]*" | sed "s/.*to .//" | sort -u)
    { echo '#include <stdlib.h>'; for s in $syms; do echo "void $s(void) { abort(); }"; done; } > "$out/int4_vkstub.c"
    "$cc" -O2 -c "$out/int4_vkstub.c" -o "$out/int4_vkstub.o"
    "$cxx" -static -municode -o "$out/dlssnr-int4-weights.exe" "$out/int4_weights.o" "$out/nr_native_plan.o" "$out/int4_vkstub.o"
    mkdir -p -- "$pkg/model-tools"
    cp -- "$out/dlssnr-int4-weights.exe" "$pkg/model-tools/"
    cp -- linux/data/CC_SILVER_AARDWOLD_OPTIMIZED-balanced/rdna4/CC_SILVER_AARDWOLD_OPTIMIZED_INT4.bin.sha256 "$pkg/model-tools/CC_SILVER_AARDWOLD_OPTIMIZED_INT4.bin.sha256"
    cp -- linux/data/CC_SMALL_FP8_OPTIMIZED-ultra/rdna4/CC_SMALL_FP8_OPTIMIZED_INT4.bin.sha256 "$pkg/model-tools/CC_SMALL_FP8_OPTIMIZED_INT4.bin.sha256"
    cp -- linux/data/CC_SMALL_FP8_OPTIMIZED-ultra/rdna4/CC_SMALL_FP8_OPTIMIZED_INT4_SINK.bin.sha256 "$pkg/model-tools/CC_SMALL_FP8_OPTIMIZED_INT4_SINK.bin.sha256"
fi
# Every network kernel ACO Mode gets with cooperative matrices has its template among the native shaders (its own name or
# its line in shell-aliases.txt, as nr_pipeline_binary.hpp create_aco looks for it): without one the driver compiles the
# Linux SPIR-V for the container, and AMD's Windows driver fails on its cooperative-matrix loops (the Windows build
# unrolls them in its own copies). A kernel without cooperative matrices can omit the template.
# Also check that every RDNA 4 network SPIR-V has its <fnv64>.nrp record, its push_bytes fits the PAL limit, and any
# block-routed fswin32* kernel with NR_TCHAIN push bytes (>80) is recognised by tchain_kern() in nr_graph.cpp.
python3 - "$pkg/dlssnr-amd" windows/src/core/nr_graph.cpp <<'PY'
import re, struct, sys
from pathlib import Path
d = Path(sys.argv[1]); graph_src = Path(sys.argv[2]).read_text(); aco = d / 'aco' / 'rdna4'
aliases = dict(line.split() for line in (aco / 'shell-aliases.txt').read_text().splitlines() if line.strip())
dirs = [aco / 'shell', d / 'shaders', d / 'shaders' / 'temporal']
def fnv64(data):
    h = 1469598103934665603
    for b in data: h = ((h ^ b) * 1099511628211) & 0xffffffffffffffff
    return h
def template(name):   # as nr_pipeline_binary.hpp create_aco looks for it
    for n in filter(None, (name, aliases.get(name))):
        for t in dirs:
            if (name.startswith('temporal_') and (t / 'temporal' / n).is_file()) or (t / n).is_file():
                return True
    return False
def cooperative_matrix(data):   # OpCapability CooperativeMatrixKHR in the module's header
    w = struct.unpack(f'<{len(data) // 4}I', data); p = 5
    while p < len(w) and w[p] >> 16:
        if w[p] & 0xffff == 17 and w[p + 1] == 6022: return True
        if w[p] & 0xffff == 54: break
        p += w[p] >> 16
    return False
m = re.search(r'static bool tchain_kern\(const std::string&[^)]*\)\s*\{.*?\n\}', graph_src, re.S)
if not m:
    raise SystemExit('ACO Mode gate: tchain_kern() not found in windows/src/core/nr_graph.cpp')
tchain_body = m.group(0)
missing, missing_rec, bad_push = [], [], []
for root in [aco / 'shaders'] + sorted(p / 'shaders' for p in d.glob('CC_*')):
    routed = {}
    rf = root / 'block-routes.txt'
    if rf.is_file():
        for line in rf.read_text().splitlines():
            parts = line.split()
            if not parts or ':' not in parts: continue
            suf = parts[0]
            for k in parts[1:parts.index(':')]: routed[k + suf] = suf
    for f in sorted(root.rglob('*.spv')):
        if not f.name.startswith(('g_', 'temporal_pre_fp32', 'temporal_post_fp32')): continue   # network_path
        data = f.read_bytes()
        if b'nr-aco-record ' in data: continue
        rec_path = aco / 'records' / f'{fnv64(data):016x}.nrp'
        if not rec_path.is_file():
            missing_rec.append(f'{f.relative_to(d)} ({rec_path.name})')
        else:
            rec_pb = struct.unpack_from('<I', rec_path.read_bytes(), 48)[0]
            if rec_pb > 128 or rec_pb % 4:
                bad_push.append(f'{f.relative_to(d)}: record push_bytes={rec_pb}')
            elif f.name.startswith('g_fswin32') and rec_pb > 80:
                kern = f.name[2:-4]
                suf = routed.get(kern)
                if suf and f'"{kern}"' not in tchain_body and f'"{suf}"' not in tchain_body:
                    bad_push.append(f'{f.relative_to(d)}: record push_bytes={rec_pb} (>80), '
                                    f'but routed kernel {kern} (suffix {suf}) is not handled in tchain_kern()')
        if not template(f.name) and cooperative_matrix(data):
            missing.append(str(f.relative_to(d)))
if missing:
    raise SystemExit('ACO Mode: cooperative-matrix kernels without a template among the native shaders '
                     '(windows/data/aco/rdna4/shell-aliases.txt):\n  ' + '\n  '.join(missing))
if missing_rec:
    raise SystemExit('ACO Mode: RDNA 4 network SPIR-V without matching .nrp records:\n  ' + '\n  '.join(missing_rec))
if bad_push:
    raise SystemExit('ACO Mode: RDNA 4 push_bytes / tchain_kern mismatch:\n  ' + '\n  '.join(bad_push))
PY
# model-tools/: the extractor install.ps1 runs when the package has no model.
bash windows/package/model-tools/build_extract_model.sh "$out/extract" > /dev/null
mkdir -p -- "$pkg/model-tools"
cp -- "$out/extract/dlssnr_extract_model.exe" "$pkg/model-tools/"

# dxvk/: D3D9 (and the DXGI it was installed with) for the DX9 route, as GE-Proton ships them.
mkdir -p -- "$pkg/dxvk"
for f in dxgi.dll d3d9.dll; do cp -- "$dxvk/x86_64-windows/$f" "$pkg/dxvk/"; done
mkdir -p -- "$pkg/dxvk/x86"
for f in dxgi.dll d3d9.dll; do cp -- "$dxvk/i386-windows/$f" "$pkg/dxvk/x86/"; done
cat "$dxvk/version" > "$pkg/dxvk/version.txt"
cp -- artifacts/ref/dxvk/LICENSE "$pkg/dxvk/LICENSE.txt"

# vulkan/: the Khronos loader the DX9 and Vulkan routes put beside the game (windows/build/build_vulkan_loader.sh):
# never calls DXGI, and finds ReShade's layer manifest beside itself.
mkdir -p -- "$pkg/vulkan"
cp -- artifacts/windows/vulkan-loader/x86_64/vulkan-1.dll "$pkg/vulkan/"
cp -- artifacts/windows/vulkan-loader/x86_64/LICENSE.txt "$pkg/vulkan/Vulkan-Loader-LICENSE.txt"
cp -- artifacts/windows/vulkan-loader/x86_64/PATCHES.diff "$pkg/vulkan/Vulkan-Loader-PATCHES.diff"
mkdir -p -- "$pkg/vulkan/x86"
cp -- artifacts/windows/vulkan-loader/i686/vulkan-1.dll "$pkg/vulkan/x86/"
cp -- artifacts/windows/vulkan-loader/i686/LICENSE.txt "$pkg/vulkan/x86/Vulkan-Loader-LICENSE.txt"
cp -- artifacts/windows/vulkan-loader/i686/PATCHES.diff "$pkg/vulkan/x86/Vulkan-Loader-PATCHES.diff"

# reshade/: ReShade 6.9.1 (add-on build): installed as dxgi.dll in DX10/11/12 games, and as a Vulkan layer
# (vk-override/, found through that loader) for DX9 and Vulkan games.
rs="$pkg/reshade"
mkdir -p -- "$rs/reshade-shaders/Shaders" "$rs/reshade-shaders/Textures" "$rs/vk-override/implicit_layer"
cp -- "$out/dlssnr_amd.addon64" artifacts/ref/reshade-6.9.1/ReShade64.dll "$rs/"
cp -- "$out/x86/dlssnr_amd.addon32" artifacts/ref/reshade-6.9.1/ReShade32.dll "$rs/"
cp -- artifacts/ref/reshade-6.9.1/ReShade-LICENSE.md "$rs/ReShade-LICENSE.md"
cat > "$rs/vk-override/implicit_layer/ReShade64.json" <<'JSON'
{
  "file_format_version": "1.0.0",
  "layer": {
    "name": "VK_LAYER_reshade",
    "type": "GLOBAL",
    "library_path": "..\\..\\ReShade64.dll",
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
sed 's/ReShade64.dll/ReShade32.dll/' "$rs/vk-override/implicit_layer/ReShade64.json" > "$rs/vk-override/implicit_layer/ReShade32.json"
cp -- artifacts/ref/DLSS5-Feeder/shaders/DLSS5_Feed.fx "$rs/reshade-shaders/Shaders/"
cp -- artifacts/ref/DLSS5-Feeder/LICENSE "$rs/reshade-shaders/Shaders/DLSS5_Feed-LICENSE.txt"
cp -- artifacts/ref/reshade-shaders/Shaders/ReShade.fxh artifacts/ref/reshade-shaders/Shaders/ReShadeUI.fxh \
      "$rs/reshade-shaders/Shaders/"
cp -r -- artifacts/ref/vort_Shaders/Shaders/. "$rs/reshade-shaders/Shaders/"
cp -r -- artifacts/ref/vort_Shaders/Textures/. "$rs/reshade-shaders/Textures/"
cp -- artifacts/ref/vort_Shaders/LICENSE "$rs/reshade-shaders/Shaders/vort-LICENSE.txt"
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
# Old D3D9 games are not reversed-Z.
sed 's/^PreprocessorDefinitions=.*/&,RESHADE_DEPTH_INPUT_IS_REVERSED=0/' "$rs/ReShadePreset.ini" > "$rs/ReShadePreset-d3d9.ini"
for f in "$rs/ReShade.ini" "$rs/ReShadePreset.ini" "$rs/ReShadePreset-d3d9.ini"; do sed -i 's/$/\r/' "$f"; done

# optiscaler/: OptiScaler as released - the official nightly this package was tested with, unpacked from its archive,
# every file unmodified (optiscaler/release) - with its licence (GPL-3.0, from its source tree at that commit); and our
# NR as an OptiScaler plugin (optiscaler/asi): dlssnr-amd.asi, installed into OptiScaler\plugins, which runs NR on the
# game's own upscaler call and draws NR Control, with NR Control's swap-chain probe (into dlssnr-amd\) and the notices of
# what the plugin has compiled in (NR Control's font Inter, SIL OFL 1.1; Dear ImGui, MIT).
if [[ -z "${NR_OPTI_ARCHIVE:-}" ]]; then   # the archive the package was tested with
    [[ "$(sha256sum -- "$opti_7z" | cut -d' ' -f1)" == 272f073566fa2634e2c9827abcc496d5b3f3e9b4575b9520e472f4fda3d575f7 ]] ||
        { echo "$opti_7z is not the tested OptiScaler nightly-20261127" >&2; exit 1; }
fi
command -v 7z >/dev/null || { echo "7z is needed to unpack $opti_7z" >&2; exit 1; }
op="$pkg/optiscaler"
mkdir -p -- "$op/release" "$op/asi"
7z x -y -o"$op/release" -- "$opti_7z" > /dev/null
[[ -f "$op/release/OptiScaler.dll" && -f "$op/release/OptiScaler.ini" && -d "$op/release/OptiScaler" ]] ||
    { echo "$opti_7z is not laid out as OptiScaler v10" >&2; exit 1; }
cp -- "$opti_license" "$op/OptiScaler_LICENSE.txt"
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
} > "$op/OptiScaler_SOURCE.txt"
cp -- artifacts/windows/asi/dlssnr-amd.asi artifacts/windows/asi/nr_present_probe.exe "$op/asi/"
cp -- "${NR_MENU_FONT_LICENSE:-toolchain/fonts/inter-4.1/LICENSE.txt}" "$op/asi/Inter-LICENSE.txt"
cp -- "${NR_IMGUI_ROOT:-toolchain/imgui-nr}/LICENSE.txt" "$op/asi/DearImGui-LICENSE.txt"
cmp -s <(cd artifacts/windows/asi/shaders/wilsjo2 && sha256sum -- *.spv) <(cd "$pkg/dlssnr-amd/shaders/wilsjo2" && sha256sum -- *.spv) ||
    { echo "the plugin's wilsjo2 shaders are not dlssnr-amd/shaders/wilsjo2's" >&2; exit 1; }

# standalone/ (x86_64 only; removed from package-i686 below): DX11 / DX12 / Vulkan apps without OptiScaler or ReShade.
# Reuses optiscaler\asi\dlssnr-amd.asi, nr_present_probe.exe and font/ImGui licences (no duplication here).
st="$pkg/standalone"
mkdir -p -- "$st/vk-override/implicit_layer"
cp -- artifacts/windows/asi/dxgi-standalone.dll "$st/dxgi.dll"
cat > "$st/vk-override/implicit_layer/dlssnr_standalone.json" <<'JSON'
{
  "file_format_version": "1.0.0",
  "layer": {
    "name": "VK_LAYER_DLSSNR_standalone",
    "type": "GLOBAL",
    "library_path": "..\\..\\dlssnr-amd.asi",
    "api_version": "1.3.0",
    "implementation_version": "1",
    "description": "DLSSNR-AMD standalone layer",
    "functions": {
      "vkGetInstanceProcAddr": "NR_Layer_GetInstanceProcAddr",
      "vkNegotiateLoaderLayerInterfaceVersion": "vkNegotiateLoaderLayerInterfaceVersion"
    },
    "disable_environment": { "NR_DISABLE_VK_STANDALONE": "1" }
  }
}
JSON

# One delta and checksum per network and GPU family.
for n in CC_SMALL_FP8_OPTIMIZED CC_SILVER_AARDWOLD_OPTIMIZED; do
    mkdir -p -- "$pkg/$n"
    cp -- "linux/data/$n/$n.delta" "linux/data/$n/$n.bin.sha256" "$pkg/$n/"
    mkdir -p -- "$pkg/$n/rdna3"
    cp -- "windows/data/aco/rdna3/$n/$n.delta" "windows/data/aco/rdna3/$n/$n.bin.sha256" "$pkg/$n/rdna3/"
done
# Use the runtime PCI table for Win32_VideoController device IDs.
grep -oE "\{0x[0-9a-f]{4}, GpuArch::rdna[1-4]\}" windows/src/core/nr_gpu_arch_ids.hpp | sed -E "s/\{0x(....), GpuArch::(rdna.)\}/\1 \2/" > "$pkg/model-tools/gpu-ids.txt"

# dlssnr-amd.ini, put in place at install: the text the programs write themselves (windows/package/make_ini.py),
# with the line ends a Windows program writes.
# [Network] Model CC_SMALL_FP8; install.ps1 writes the network chosen at install.
python3 windows/package/make_ini.py windows/src/pe/nr_pe_config.cpp "$pkg/ini" > /dev/null
sed -i 's/$/\r/' "$pkg/ini/"*.ini

cp -- windows/package/install.bat windows/package/README.txt LICENSE NOTICE "$pkg/"
# Windows PowerShell 5.1 reads a script without a byte-order mark in the ANSI code page: one UTF-8 BOM each (a
# second one would be text, and the script's first line a command), any BOM of the source dropped first.
printf '\xef\xbb\xbf' > "$pkg/install.ps1"; sed '1s/^\xEF\xBB\xBF//' windows/package/install.ps1 >> "$pkg/install.ps1"
printf '\xef\xbb\xbf' > "$pkg/README.txt"; sed '1s/^\xEF\xBB\xBF//; s/$/\r/' windows/package/README.txt >> "$pkg/README.txt"
for f in install.ps1 README.txt; do
    [[ "$(head -c 6 "$pkg/$f" | od -An -tx1 | tr -d ' \n')" == efbbbf* && "$(head -c 6 "$pkg/$f" | od -An -tx1 | tr -d ' \n')" != efbbbfefbbbf ]] ||
        { echo "$pkg/$f: not exactly one UTF-8 BOM" >&2; exit 1; }
done
sed -i 's/$/\r/' "$pkg/install.bat"
# compat.json: what this package is, for a tool that installs it (an outside launcher recognises the package by it).
# layoutSchema goes up when the package's folder layout changes (2: aco/rdna4/ and aco/rdna3/;
# 3: 0.1.2 adds CC_*_OPTIMIZED/rdna3/, model-tools/gpu-ids.txt, and RDNA4 *_RDNA4.bin split). Nothing of NR reads it.
printf '{\n  "component": "dlssnr",\n  "layoutSchema": 3,\n  "minLauncherVersion": "2.3.8-alpha1"\n}\n' > "$pkg/compat.json"

# Two packages, as Linux has them: x86_64 (64-bit games, every route) and i686 (32-bit games: the ReShade routes). The
# i686 one is the same folder without OptiScaler (64-bit only) and with the 32-bit loader, DXVK, ReShade and add-on in
# the places the 64-bit ones take; each install.ps1 knows its games ($PackageBits) and names the other package for an
# exe of the other kind.
pkg32="$out/package-i686"
rm -rf -- "$pkg32"; cp -a --reflink=auto -- "$pkg" "$pkg32"
rm -rf -- "$pkg32/optiscaler" "$pkg32/standalone"
rm -f -- "$pkg32/ini/dlssnr-amd-standalone.ini"
for f in dxgi.dll d3d9.dll; do mv -f -- "$pkg32/dxvk/x86/$f" "$pkg32/dxvk/$f"; done
for f in vulkan-1.dll Vulkan-Loader-LICENSE.txt Vulkan-Loader-PATCHES.diff; do mv -f -- "$pkg32/vulkan/x86/$f" "$pkg32/vulkan/$f"; done
rmdir -- "$pkg32/dxvk/x86" "$pkg32/vulkan/x86"
rm -f -- "$pkg32/reshade/ReShade64.dll" "$pkg32/reshade/dlssnr_amd.addon64" "$pkg32/reshade/vk-override/implicit_layer/ReShade64.json"
sed -i 's/^\$PackageBits = 64$/$PackageBits = 32/' "$pkg32/install.ps1"
grep -q '^\$PackageBits = 32' "$pkg32/install.ps1" || { echo "$pkg32/install.ps1: \$PackageBits not set to 32" >&2; exit 1; }
rm -rf -- "$pkg/dxvk/x86" "$pkg/vulkan/x86"
rm -f -- "$pkg/reshade/ReShade32.dll" "$pkg/reshade/dlssnr_amd.addon32" "$pkg/reshade/vk-override/implicit_layer/ReShade32.json"
grep -q '^\$PackageBits = 64' "$pkg/install.ps1" || { echo "$pkg/install.ps1: \$PackageBits is not 64" >&2; exit 1; }

# NR_SIGN=1: every Windows binary without a signature of its own signed with a self-signed certificate made for this
# build (windows/build/sign_pe.py; some games load only signed DLLs and do not ask by whom)
[[ "${NR_SIGN:-0}" == 1 ]] && python3 windows/build/sign_pe.py "$pkg" && python3 windows/build/sign_pe.py "$pkg32"

# The ACO data holds one folder per architecture and nothing beside them; no build step's leftovers (Python bytecode).
for p in "$pkg" "$pkg32"; do
    [[ "$(ls -A -- "$p/dlssnr-amd/aco" | tr '\n' ' ')" == "rdna3 rdna4 " ]] ||
        { echo "$p/dlssnr-amd/aco: holds $(ls -A -- "$p/dlssnr-amd/aco" | tr '\n' ' '), want rdna4/ and rdna3/ only" >&2; exit 1; }
done
left=$(find "$pkg" "$pkg32" \( -name __pycache__ -o -name '*.pyc' \) -print)
[[ -z "$left" ]] || { echo "Python bytecode in the package:" >&2; echo "$left" >&2; exit 1; }

# Slim RedOtter launcher hot-update package (RedOtter-dlssnr-win64-<ver>.zip): drops the bundled
# OptiScaler runtime (optiscaler/release/) so automatic launcher updates stay small while preserving
# optiscaler/asi (dlssnr-amd.asi), shaders/ACO, standalone, reshade, dxvk, vulkan, model-tools,
# CC_*_OPTIMIZED, and compat.json, and bundles the 8 signed 32-bit compat files from $pkg32 so RedOtter
# downloads only one Windows archive. Derived after sign_pe.py and layout/bytecode gates so it inherits
# signed binaries, layoutSchema 3 compat.json, clean aco/{rdna3,rdna4}, and zero Python bytecode.
pkg_launcher="$out/package-launcher-x86_64"
rm -rf -- "$pkg_launcher"; cp -a --reflink=auto -- "$pkg" "$pkg_launcher"
rm -rf -- "$pkg_launcher/optiscaler/release" "$pkg_launcher/optiscaler/OptiScaler_LICENSE.txt" "$pkg_launcher/optiscaler/OptiScaler_SOURCE.txt"
mkdir -p -- "$pkg_launcher/reshade/vk-override/implicit_layer" "$pkg_launcher/dxvk/x86" "$pkg_launcher/vulkan/x86"
cp -- "$pkg32/reshade/ReShade32.dll" "$pkg32/reshade/dlssnr_amd.addon32" "$pkg_launcher/reshade/"
cp -- "$pkg32/reshade/vk-override/implicit_layer/ReShade32.json" "$pkg_launcher/reshade/vk-override/implicit_layer/"
cp -- "$pkg32/dxvk/d3d9.dll" "$pkg32/dxvk/dxgi.dll" "$pkg_launcher/dxvk/x86/"
cp -- "$pkg32/vulkan/vulkan-1.dll" "$pkg32/vulkan/Vulkan-Loader-LICENSE.txt" "$pkg32/vulkan/Vulkan-Loader-PATCHES.diff" "$pkg_launcher/vulkan/x86/"
for rel in \
    reshade/ReShade32.dll \
    reshade/dlssnr_amd.addon32 \
    reshade/vk-override/implicit_layer/ReShade32.json \
    dxvk/x86/d3d9.dll \
    dxvk/x86/dxgi.dll \
    vulkan/x86/vulkan-1.dll \
    vulkan/x86/Vulkan-Loader-LICENSE.txt \
    vulkan/x86/Vulkan-Loader-PATCHES.diff; do
    [[ -f "$pkg_launcher/$rel" ]] || { echo "$pkg_launcher: missing bundled 32-bit compat file: $rel" >&2; exit 1; }
done

# ---- archive ------------------------------------------------------------------------------------
# A version that already says preview or alpha (v0.0.4-win-preview, v0.1.1-alpha) gets no -preview.
preview=-preview; [[ "$stamp" == *preview* || "$stamp" == *alpha* ]] && preview=
archive_targets=(
    "DLSSNR-AMD-Vulkan-Windows-$stamp$preview-x86_64|$pkg"
    "DLSSNR-AMD-Vulkan-Windows-$stamp$preview-i686|$pkg32"
    "RedOtter-dlssnr-win64-$stamp|$pkg_launcher"
)
if command -v 7z >/dev/null; then
    for entry in "${archive_targets[@]}"; do
        name=${entry%%|*}
        dir=${entry#*|}
        rm -f -- "$out/$name.zip"
        ( cd "$dir" && 7z a -tzip -mm=Deflate -mx=6 -mmt="$NR_JOBS" -bd "$out/$name.zip" . > /dev/null )
    done
else
    # all three zips at once (windows/build/parallel.sh's par: one compressor each)
    zip_py='
import os, sys, zipfile
root, dst = sys.argv[1], sys.argv[2]
with zipfile.ZipFile(dst, "w", zipfile.ZIP_DEFLATED, compresslevel=6) as z:
    for d, _, files in sorted(os.walk(root)):
        for f in sorted(files):
            full = os.path.join(d, f)
            z.write(full, os.path.relpath(full, root))
'
    for entry in "${archive_targets[@]}"; do
        name=${entry%%|*}
        dir=${entry#*|}
        rm -f -- "$out/$name.zip"
        par python3 -c "$zip_py" "$dir" "$out/$name.zip"
    done
    par_wait
fi
for entry in "${archive_targets[@]}"; do
    name=${entry%%|*}
    dir=${entry#*|}
    mv -f -- "$out/$name.zip" "windows/package/$name.zip"
    du -sh -- "$dir"
    sha256sum -- "windows/package/$name.zip"
done

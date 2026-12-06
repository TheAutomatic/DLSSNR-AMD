#!/usr/bin/env bash
# The RenoDX-style option's shaders (windows/shaders/renodx, RenoDX's own; its README lists our speed changes) ->
# SPIR-V, the way RenoDX builds its Vulkan path: Slang with RENODX_VULKAN defined (its vk_binding.hlsli: t0..t3 -> bindings 0..3,
# u0/u1 -> 4/5, the cbuffer as push constants). legacy_reduce/apply have no Vulkan build upstream and declare
# their second UAV without VK_BINDING; the same numbering comes from -fvk-u-shift for those two only.
#   build_renodx.sh <out dir>        NR_SLANGC overrides the compiler (default toolchain/slang-2026.19)
set -euo pipefail
cd -- "$(dirname -- "$0")/../.."
out=$(realpath -m -- "${1:?usage: build_renodx.sh <out dir>}")
slangc=${NR_SLANGC:-toolchain/slang-2026.19/bin/slangc}
src=windows/shaders/renodx
tmp=$(mktemp -d "${TMPDIR:-/tmp}/renodx.XXXXXX")
trap 'rm -rf -- "$tmp"' EXIT
mkdir -p -- "$out"
for k in v6_linearize v6_autoscale v6_exposure_scale v6_encode v6_resolve v6_pedestal_reduce v6_pedestal_reduce_unshaped \
         v6_commit v6_commit_exposure v6_resolve_commit v6_resolve_commit_up \
         legacy_encode legacy_decode legacy_decode_up legacy_reduce legacy_reduce_unshaped legacy_apply legacy_decode_reduce look_compose \
         look_upsample look_band; do
    printf '#define RENODX_VULKAN 1\n#include "%s.cs_5_1.hlsl"\n' "$k" > "$tmp/vk_$k.comp.slang"
    shift_args=()
    case $k in legacy_reduce*|legacy_apply) shift_args=(-fvk-t-shift 0 all -fvk-u-shift 4 all);; esac
    "$slangc" "$tmp/vk_$k.comp.slang" -I "$src" -target spirv -profile glsl_460 -entry main -stage compute -O2 \
        "${shift_args[@]}" -o "$out/renodx_$k.spv" 2> "$tmp/log" || { cat "$tmp/log" >&2; exit 1; }
done
# The resolve when [Preprocess] made the proxy: the same three programs built with NR_PREP_RESOLVE (v6_common.hlsli takes
# the ratio behind Preprocess's curve, windows/shaders/renodx-prep/prep_resolve.hlsli, ours); without it they are the above.
for k in v6_resolve v6_resolve_commit v6_pedestal_reduce_unshaped; do
    printf '#define RENODX_VULKAN 1\n#define NR_PREP_RESOLVE 1\n#include "%s.cs_5_1.hlsl"\n' "$k" > "$tmp/vk_${k}_prep.comp.slang"
    "$slangc" "$tmp/vk_${k}_prep.comp.slang" -I "$src" -I windows/shaders/renodx-prep -target spirv -profile glsl_460 \
        -entry main -stage compute -O2 -o "$out/renodx_${k}_prep.spv" 2> "$tmp/log" || { cat "$tmp/log" >&2; exit 1; }
done
# NRSpatialCompression (peripheral compression, ours): the programs that map between the frame and the network's grid,
# built with NR_FOVEATE (fov_map.hlsli: the packed layout after their constants) as renodx_<k>_fov.spv; without it they
# are the above, byte for byte
for k in v6_encode v6_resolve_commit_up v6_pedestal_reduce_unshaped legacy_encode legacy_decode_up legacy_reduce_unshaped \
         legacy_decode_reduce look_compose look_upsample; do
    printf '#define RENODX_VULKAN 1\n#define NR_FOVEATE 1\n#include "%s.cs_5_1.hlsl"\n' "$k" > "$tmp/vk_${k}_fov.comp.slang"
    shift_args=()
    case $k in legacy_reduce*|legacy_apply) shift_args=(-fvk-t-shift 0 all -fvk-u-shift 4 all);; esac
    "$slangc" "$tmp/vk_${k}_fov.comp.slang" -I "$src" -target spirv -profile glsl_460 -entry main -stage compute -O2 \
        "${shift_args[@]}" -o "$out/renodx_${k}_fov.spv" 2> "$tmp/log" || { cat "$tmp/log" >&2; exit 1; }
done
printf '#define RENODX_VULKAN 1\n#define NR_PREP_RESOLVE 1\n#define NR_FOVEATE 1\n#include "v6_pedestal_reduce_unshaped.cs_5_1.hlsl"\n' \
    > "$tmp/vk_v6_pedestal_reduce_unshaped_prep_fov.comp.slang"
"$slangc" "$tmp/vk_v6_pedestal_reduce_unshaped_prep_fov.comp.slang" -I "$src" -I windows/shaders/renodx-prep -target spirv \
    -profile glsl_460 -entry main -stage compute -O2 -o "$out/renodx_v6_pedestal_reduce_unshaped_prep_fov.spv" 2> "$tmp/log" ||
    { cat "$tmp/log" >&2; exit 1; }
# Preprocess on the RenoDX path (windows/shaders/renodx-prep, ours, glslang like every other pass): prep_math.glsl
glslang=${NR_GLSLANG:-toolchain/glslang/bin/glslang}
# renodx_prep_fused.spv: Preprocess with RenoDX's SDR encode and decode folded in
"$glslang" -V --target-env vulkan1.3 -DPREP_FUSED -Iwindows/shaders/renodx-prep windows/shaders/renodx-prep/renodx_prep.comp \
    -o "$out/renodx_prep_fused.spv" > "$tmp/log" || { cat "$tmp/log" >&2; exit 1; }
for k in renodx_prep renodx_prep_encode renodx_debug; do
    "$glslang" -V --target-env vulkan1.3 -Iwindows/shaders/renodx-prep windows/shaders/renodx-prep/$k.comp -o "$out/$k.spv" \
        > "$tmp/log" || { cat "$tmp/log" >&2; exit 1; }
done
# NRSpatialCompression: the packed grid's Preprocess encode and debug views (NR_FOVEATE), the packed guides
for k in renodx_prep_encode renodx_debug; do
    "$glslang" -V --target-env vulkan1.3 -DNR_FOVEATE -Iwindows/shaders/renodx-prep windows/shaders/renodx-prep/$k.comp \
        -o "$out/${k}_fov.spv" > "$tmp/log" || { cat "$tmp/log" >&2; exit 1; }
done
"$glslang" -V --target-env vulkan1.3 -Iwindows/shaders/renodx-prep windows/shaders/renodx-prep/renodx_fov_guides.comp \
    -o "$out/renodx_fov_guides.spv" > "$tmp/log" || { cat "$tmp/log" >&2; exit 1; }
# Single-pass strengthening, shared by the two routes' RenoDX Stage.
# (a dynamic resolution) last frame's Interleaved / fast-pass state carried into a new frame size (ours): three formats
for v in "16f:" "32f:-DCARRY_32F" "r32f:-DCARRY_R32F"; do
    "$glslang" -V --target-env vulkan1.3 ${v#*:} linux/shaders/renodx-fast/il_carry.comp -o "$out/renodx_il_carry${v%%:*}.spv" \
        > "$tmp/log" || { cat "$tmp/log" >&2; exit 1; }
done
for k in st_fb_in st_prep st_box st_apply il il0 il_mv il_pp; do
    "$glslang" -V --target-env vulkan1.3 -Iwindows/shaders/renodx-fast windows/shaders/renodx-fast/$k.comp -o "$out/renodx_$k.spv" \
        > "$tmp/log" || { cat "$tmp/log" >&2; exit 1; }
done
# Interleaved with the Style grade in closed form ([Network] Style Grade Acceleration)
for k in il il0; do
    "$glslang" -V --target-env vulkan1.3 -DNR_STYLE_GRADE_CLOSED -Iwindows/shaders/renodx-fast windows/shaders/renodx-fast/$k.comp \
        -o "$out/renodx_${k}_ga.spv" > "$tmp/log" || { cat "$tmp/log" >&2; exit 1; }
done
echo "$out: $(ls "$out"/renodx_*.spv | wc -l) RenoDX shaders"

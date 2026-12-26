#pragma once
// Shared Interleaved (il.comp) pc.flags bit definitions across all 4 host paths
// (Vulkan RenoDX, D3D12 RenoDX, Vulkan wilsjo2, D3D12 wilsjo2).
#include <cstdint>

namespace nr::il_flags {

inline constexpr uint32_t kMove          = 1u << 0;    // 1: move history along MV
inline constexpr uint32_t kFreshHist     = 1u << 1;    // 2: fresh 1-frame history (il_hist)
inline constexpr uint32_t kTrust         = 1u << 2;    // 4: 3x3 luma fit trust test
inline constexpr uint32_t kVTrust        = 1u << 3;    // 8: MV disocclusion test
inline constexpr uint32_t kStableApply   = 1u << 4;    // 16: preset 2 stable low-freq apply
inline constexpr uint32_t kJudge         = 1u << 5;    // 32: network self-judge in step 1
inline constexpr uint32_t kFill          = 1u << 6;    // 64: push-pull pyramid fill
inline constexpr uint32_t kBox           = 1u << 7;    // 128: 3x3 neighbourhood box test
inline constexpr uint32_t kDepthDilation = 1u << 8;    // 256: depth-guided MV dilation
inline constexpr uint32_t kDepthDisocc   = 1u << 9;    // 512: depth disocclusion check
inline constexpr uint32_t kDepthInverted = 1u << 10;   // 1024: reversed-Z depth
inline constexpr uint32_t kGraded        = 1u << 11;   // 2048: Style/Intensity graded in il.comp
inline constexpr uint32_t kSplat         = 1u << 12;   // 4096: forward depth splat (il_ag mode 1)
inline constexpr uint32_t kJFill         = 1u << 13;   // 8192: joint bilateral fill (il_ag mode 3)
inline constexpr uint32_t kCtxValid      = 1u << 14;   // 16384: half-res outline context valid (il_ag mode 2)
inline constexpr uint32_t kLogicalAux    = 1u << 15;   // 32768: DepthCur/DepthPrev/MvPrev indexed at logical pc.size
inline constexpr uint32_t kTrustMode1    = 1u << 16;   // 65536: mode 1 reads Trust written by mode 0
inline constexpr uint32_t kStableDepth   = 1u << 17;   // 131072: preset 2 depth-aware low-freq
inline constexpr uint32_t kDebugTrust    = 1u << 18;   // 262144: NR_IL_DEBUG=1 (low-trust red)
inline constexpr uint32_t kVLinLocal     = 1u << 19;   // 524288: MV gradient prediction (local)
inline constexpr uint32_t kVLinGlobal    = 1u << 20;   // 1048576: MV gradient prediction (source + mean)
inline constexpr uint32_t kDebugRgb      = 1u << 21;   // 2097152: NR_IL_DEBUG=2 (MV/Box/Depth RGB)
inline constexpr uint32_t kDebugDepth    = 1u << 22;   // 4194304: NR_IL_DEBUG=3 (depth map)
inline constexpr uint32_t kVPrev1        = 1u << 23;   // 8388608: compare against MvPrev only
inline constexpr uint32_t kVPrev2        = 1u << 24;   // 16777216: compare against best of MvPrev and MV
inline constexpr uint32_t kEdge          = 1u << 25;   // 33554432: fill newly entered screen-edge strips
inline constexpr uint32_t kBilFill       = 1u << 26;   // 67108864: depth-aware bilateral pyramid fill (mode 4)
inline constexpr uint32_t kProxySrv      = 1u << 27;   // 134217728: read Proxy from read-only SRV binding 48
inline constexpr uint32_t kKeepProxy     = 1u << 28;   // 268435456: keep Proxy untouched, write Base
inline constexpr uint32_t kPyr0          = 1u << 29;   // 536870912: mode 0 writes pyramid level 0
inline constexpr uint32_t kDFill         = 1u << 30;   // 1073741824: mode 0 writes depth pyramid level 0

}  // namespace nr::il_flags

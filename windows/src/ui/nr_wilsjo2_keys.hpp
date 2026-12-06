#pragma once
// A wilsjo2 layer's keys for NR Control (the .asi's [LayerN] section with Processing = wilsjo2): name (the fork's [DlssNr]
// name, as nr_wilsjo2.cpp parse_key reads it), kind, range, default, group, label, help and combo items - the table
// shape of nr_renodx_keys.hpp. Ranges and defaults as the fork's [DlssNr]; only
// the keys the wilsjo2 processing runs so far.
#include "nr_renodx_keys.hpp"
#include "nr_wilsjo2_shared_keys.hpp"

namespace nr::wilsjo2_keys {
using renodx_keys::Key;
using renodx_keys::kBool;
using renodx_keys::kFloat;
using renodx_keys::kText;
using renodx_keys::kUint;
inline constexpr Key kKeys[] = {
    {"Style", kUint, 0, 0.0f, 2.0f, 0.0f, "Network", "Style", "Style.", "Standard\0Natural\0Cinematic\0"},
    {"Intensity", kFloat, 2, 0.0f, 2.0f, 1.0f, "Network", "Intensity", "Intensity. Enhancement strength.", nullptr},
    {"LocalStructure", kFloat, 2, 0.0f, 2.0f, 1.0f, "Network", "Local structure", "LocalStructure.", nullptr},
    {"LocalTone", kFloat, 2, 0.0f, 2.0f, 1.0f, "Network", "Local tone", "LocalTone.", nullptr},
    {"SkinStructure", kFloat, 2, -1.0f, 2.0f, -1.0f, "Network", "Skin structure", "SkinStructure. -1: follows Local structure.", nullptr},
    {"AutoMask", kBool, 0, 0.0f, 0.0f, 1.0f, "Network", "Character mask", "AutoMask.", nullptr},
    {"NoiseEveryFrame", kBool, 0, 0.0f, 0.0f, 1.0f, "Network", "New noise every frame", "NoiseEveryFrame (ours). A new noise seed for the network every frame, as NVIDIA's DLL does (default). Off: the same seed every frame.", nullptr},
    {"PreHistory", kBool, 0, 0.0f, 0.0f, 1.0f, "Network", "Pre history", "PreHistory (ours). The network's input block also reads its previous answer, moved along the motion vectors, as NVIDIA's DLL does (default). Off: it sees this frame only. Without motion vectors there is no history either way (diagnostic).", nullptr},
    wilsjo2_keys::kPostHistory,
    {"TransferStrength", kFloat, 2, 0.0f, 2.0f, 1.0f, "Composition", "Detail strength", "TransferStrength. How much of the network's detail change is kept.", nullptr},
    {"ColourStrength", kFloat, 2, 0.0f, 2.0f, 1.0f, "Composition", "Colour strength", "ColourStrength. How much of the network's colour change is kept.", nullptr},
    {"MaxRatio", kFloat, 2, 1.0f, 8.0f, 2.0f, "Composition", "Highlight guard", "MaxRatio. The most a pixel's brightness may change, either way.", nullptr},
    {"ReversibleMode", kUint, 0, 0.0f, 4.0f, 0.0f, "Composition", "HDR mapping", "ReversibleMode. The highlight curve the network sees HDR through, and whether its answer is composed onto the frame or replaces it.", "Soft knee\0Neutwo\0Neutwo, replace\0Hybrid\0Hybrid, replace\0"},
    {"ReplaceDetailStrength", kFloat, 2, 0.0f, 2.0f, 0.0f, "Composition", "Restore sharpness", "ReplaceDetailStrength. Detail restoration in the replace modes.", nullptr},
    {"WorkingScale", kFloat, 2, 0.25f, 2.0f, 1.0f, "Resolution", "Model resolution", "WorkingScale. The network's resolution as a fraction of the frame's: below 1 faster, its answer enlarged back; above 1 (supersampling) the frame is enlarged for the network and its answer brought back, slower (the network's cost grows with the area).", nullptr},
    {"Downscale", kUint, 0, 0.0f, 1.0f, 0.0f, "Resolution", "Downscale (below 100 %)", "Downscale. Below 100 % only: how the frame is brought to the network's resolution - area after encoding (the original's), or bilinear before encoding.", "Area after encoding\0Bilinear before encoding\0"},
    {"ScalingDownscaler", kUint, 0, 0.0f, 7.0f, 4.0f, "Resolution", "Supersampling filter", "ScalingDownscaler. Above 100 % only: the filter that brings the answer back to the frame's size (FSR 1: both ways as OptiScaler runs it, which is a bilinear resample; the others enlarge the frame bicubically).", "FSR 1\0Bicubic\0Catmull-Rom\0Lanczos 2\0Lanczos 3\0Kaiser 2\0Kaiser 3\0MAGIC\0"},
    {"Transfer", kUint, 0, 0.0f, 4.0f, 1.0f, "Resolution", "Enlargement", "Transfer. Below 100 % only: how the network's answer is brought back to the frame.", "Bilinear\0Matched residual\0Lighting + colour\0Edge-aware lighting + colour\0Classic\0"},
    {"ClassicScaler", kUint, 0, 0.0f, 3.0f, 1.0f, "Resolution", "Classic scaler", "ClassicScaler. Enlargement Classic: the scaler.", "Bilinear\0Catmull-Rom\0Lanczos3\0FSR 1\0"},
    {"SpatialCompression", kBool, 0, 0.0f, 0.0f, 0.0f, "Peripheral compression", "Peripheral compression", "SpatialCompression. The network sees the centre band at full density and the periphery compressed: faster, the edges of the picture get less of NR.", nullptr},
    {"SpatialCenterX", kFloat, 1, 1.0f, 99.0f, 80.0f, "Peripheral compression", "Centre width %", "SpatialCenterX. The full-density band's width, percent of the frame.", nullptr},
    {"SpatialCenterY", kFloat, 1, 1.0f, 99.0f, 80.0f, "Peripheral compression", "Centre height %", "SpatialCenterY.", nullptr},
    {"SpatialWorkX", kFloat, 1, 25.0f, 100.0f, 90.0f, "Peripheral compression", "Work width %", "SpatialWorkX. The packed picture's width, percent of the frame; above the centre band.", nullptr},
    {"SpatialWorkY", kFloat, 1, 25.0f, 100.0f, 90.0f, "Peripheral compression", "Work height %", "SpatialWorkY.", nullptr},
    {"SpatialOffsetX", kFloat, 1, -50.0f, 50.0f, 0.0f, "Peripheral compression", "Centre offset X %", "SpatialOffsetX. Moves the centre band.", nullptr},
    {"SpatialOffsetY", kFloat, 1, -50.0f, 50.0f, 0.0f, "Peripheral compression", "Centre offset Y %", "SpatialOffsetY.", nullptr},
    {"SpatialShiftX", kFloat, 1, -50.0f, 50.0f, 0.0f, "Peripheral compression", "Work shift X %", "SpatialShiftX. Moves the room between the sides (clamped to what they have).", nullptr},
    {"SpatialShiftY", kFloat, 1, -50.0f, 50.0f, 0.0f, "Peripheral compression", "Work shift Y %", "SpatialShiftY.", nullptr},
    {"WhitePointSource", kUint, 0, 0.0f, 3.0f, 1.0f, "Exposure", "White point source", "WhitePointSource. HDR frames only.", "Manual\0The game's exposure\0Manual (2)\0Automatic\0"},
    {"WhitePointScale", kFloat, 2, 0.01f, 16.0f, 1.0f, "Exposure", "White point", "WhitePointScale. The manual white point.", nullptr},
    {"WhitePointTrim", kFloat, 2, 0.001f, 16.0f, 1.0f, "Exposure", "Exposure trim", "WhitePointTrim. Scales the game's exposure.", nullptr},
    {"ExposureTrimAnchors", kText, 0, 0.0f, 0.0f, 0.0f, "Exposure", "Exposure trim curve", "ExposureTrimAnchors. point:trim pairs, e.g. 0.5:1.2 2:0.9; empty: none.", nullptr},
    {"AutoExposureTrim", kFloat, 2, 0.001f, 16.0f, 5.0f, "Exposure", "Automatic exposure trim", "AutoExposureTrim. Scales the automatic exposure.", nullptr},
    {"AutoExposureHighlightProtection", kFloat, 0, 0.0f, 100.0f, 0.0f, "Exposure", "Highlight protection", "AutoExposureHighlightProtection. Keeps bright areas from pulling the automatic exposure down.", nullptr},
    {"AutoExposureTrimAnchors", kText, 0, 0.0f, 0.0f, 0.0f, "Exposure", "Automatic exposure trim curve", "AutoExposureTrimAnchors. point:trim pairs; empty: none.", nullptr},
    {"SkinProtection", kBool, 0, 0.0f, 0.0f, 0.0f, "Skin and environment", "Skin protection", "SkinProtection. Softens the edit on skin colours.", nullptr},
    {"SkinDetail", kFloat, 2, 0.0f, 1.0f, 1.0f, "Skin and environment", "Skin detail", "SkinDetail.", nullptr},
    {"SkinColour", kFloat, 2, 0.0f, 1.0f, 1.0f, "Skin and environment", "Skin colour", "SkinColour.", nullptr},
    {"EnvironmentDetail", kFloat, 2, 0.0f, 1.0f, 1.0f, "Skin and environment", "Environment detail", "EnvironmentDetail.", nullptr},
    {"EnvironmentColour", kFloat, 2, 0.0f, 1.0f, 1.0f, "Skin and environment", "Environment colour", "EnvironmentColour.", nullptr},
    // drawn at the top of the layer page (draw_frame_reuse_in), not in its group; appended here: the indices stay
    {"FrameReuse", kBool, 0, 0.0f, 0.0f, 0.0f, "Network", "Frame reuse", "FrameReuse. NR runs on part of the frames; the frames between are rebuilt from NR results and the game's motion vectors (Mode).", nullptr},
    {"FrameReuseMode", kUint, 0, 0.0f, 3.0f, 0.0f, "Network", "Mode", "FrameReuseMode. Bidirectional: each frame between is rebuilt from the NR results before and after it and the game's motion vectors; the picture is shown two frames late. Unidirectional: each frame between is rebuilt from the earlier NR results and the game's motion vectors only; no picture delay is added. It is less accurate than Bidirectional in fast motion, newly revealed areas and translucent HUDs. Split: the network's work is spread over the frames. Unsplit: the network runs whole on one frame, and its result is shown at once. With several passes, Split reuses pass 1 only and runs the passes after it on every frame, with one more network working memory (about 0.2 GB at 1080p, 0.7 GB at 4K). Unsplit reuses the whole stack, as Bidirectional does. Bidirectional, unsplit: as Bidirectional, with the network run whole on one frame; the picture is shown one frame late.", "Bidirectional\0Unidirectional, split\0Unidirectional, unsplit\0Bidirectional, unsplit\0", "0321"},
    {"FrameReuseFrames", kUint, 0, 1.0f, 7.0f, 1.0f, "Network", "Reused frames", "FrameReuseFrames. Unidirectional only. The frames reused after each NR frame; 1 = NR on every other frame. More is faster, with lower picture quality.", nullptr},
    {"FrameReusePacing", kBool, 0, 0.0f, 0.0f, 1.0f, "Network", "Even frame pacing", "FrameReusePacing. Holds the lighter frames so every frame reaches the screen at the same interval (no alternating long and short frames). Best with Anti-Latency on.", nullptr},
};
inline constexpr int kCount = int(sizeof kKeys / sizeof kKeys[0]);
}  // namespace nr::wilsjo2_keys

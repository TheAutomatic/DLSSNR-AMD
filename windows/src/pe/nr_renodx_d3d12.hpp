#pragma once
// The RenoDX stage (windows/src/core/nr_renodx.hpp, the Vulkan one) on the D3D12 passthrough: the same
// host logic and RenoDX's own D3D12 shaders (windows/shaders/renodx *.cs_5_1.hlsl, compiled at runtime with
// d3dcompiler_47 exactly as they are, RENODX_VULKAN not defined - their cbuffer is register(b0), texture binding N
// is tN, image binding N is uN under the codec set's numbering: storage binding 4 -> u0), the network runs between
// encode and resolve through the backend's D3D12 network (D3d12PassthroughNetwork) over linear buffers. The frame is
// taken whole: colour copied in, the result stored into the output; no Vulkan bridge.
//
// SDR (the legacy codec) and HDR (the v6 codec), as the Vulkan stage.
#include "nr_d3d12_passthrough_backend.hpp"
#include "nr_renodx.hpp"

#include <d3d12.h>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>
namespace nr::pe::d3d12_passthrough::renodx12 {
using Settings = nr::renodx::Settings;   // RenoDX's own (nr_renodx.hpp)

// RenoDX's FrameHdrMode on a DXGI format (nr_renodx.cpp's, on Vulkan's): 0 SDR, 1 linear HDR, 2 PQ.
uint8_t frame_hdr_mode(DXGI_FORMAT format, bool hdr_flag);
void prewarm_shaders(const std::wstring& shaders);

// One frame, as evaluate_backend hands it over (nr_renodx.hpp StageFrame on the D3D12 route).
struct Frame {
    ID3D12Resource* colour = nullptr;
    D3D12_RESOURCE_STATES colour_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    ID3D12Resource* output = nullptr;
    D3D12_RESOURCE_STATES output_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    bool reset = false;
    bool after_upscale = true;
    bool fast_motion_available = true;
    // The game's motion vectors: the texture, its state during the call, the subrect and the scale that turns a
    // texel into normalised screen units (D3d12BackendFrame's, already normalized_mv_scale).
    ID3D12Resource* motion = nullptr;
    D3D12_RESOURCE_STATES motion_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    uint32_t motion_x = 0, motion_y = 0, motion_w = 0, motion_h = 0;
    float motion_scale_x = 0.0f, motion_scale_y = 0.0f;
    bool motion_in_uav = false;   // OptiScaler's direct frame: the guide sits in UNORDERED_ACCESS
    ID3D12Resource* depth = nullptr;
    D3D12_RESOURCE_STATES depth_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    uint32_t depth_x = 0, depth_y = 0, depth_w = 0, depth_h = 0;
    bool depth_inverted = false;
    // The game's exposure as DLSS was given it (the OptiScaler route), for the HDR feed.
    ID3D12Resource* exposure = nullptr;
    D3D12_RESOURCE_STATES exposure_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    float pre_exposure = 1.0f, exposure_scale = 1.0f;
    bool auto_exposure = false, create_flags_known = true;
    Preprocess preprocess{};
    // The frame's own model controls (D3d12BackendFrame's), the base the per-pass ones are built on.
    nr::D3d12NetControls base_controls{};
    bool motion_without_depth = true;   // the network's own ([Network] Motion Without Depth)
    // The network's history texel (D3d12PassthroughNetwork::history_texel_bytes: 8 RGBA16F, 16 RGBA32F; 0 none): the
    // layout Passes (fast) Interleaved hands each pass's history in (NetTemporal::history_va)
    uint32_t net_history_bytes = 0;
    bool style_grade = true;   // [Network] Style Grade as the network applies it (Interleaved grades its passes itself)
    bool style_grade_accel = false;   // ... in closed form ([Network] Style Grade Acceleration): Interleaved's il_ga programs
    float present_white_nits = 203.0f;
    // Frame reuse's even frames: after each network call, the list the network went on in (a second list of the
    // caller's once the network was split there) - the stage goes on in it. Unset: one list.
    std::function<ID3D12GraphicsCommandList*()> cmd_now;
    // The network's motion/depth guides resampled by the stage (to_motion / to_depth at the network's extent);
    // `net` runs one pass: the controls the D3D12 network takes, its temporal inputs, and the pass's linear buffers
    // (both UNORDERED_ACCESS, `out` to hold the answer). Returns false when it recorded nothing.
    using Net = std::function<bool(uint32_t pass, uint64_t feature, const nr::D3d12NetControls& controls,
                                   const NetTemporal& nt, ID3D12Resource* in, ID3D12Resource* out)>;
};
class Stage {
public:
    struct Config {
        ID3D12Device* device = nullptr;
        std::wstring shaders;        // the folder holding the RenoDX .cs_5_1.hlsl sources
        uint32_t width = 0, height = 0;
        uint32_t nr_width = 0, nr_height = 0;
        // The most the frame and the network's extent may be (a dynamic resolution's range; 0: width / height ...): the
        // stage's images are made at these, and resize() moves the extents inside them without a new stage
        uint32_t cap_width = 0, cap_height = 0, cap_nr_width = 0, cap_nr_height = 0;
        DXGI_FORMAT frame_format = DXGI_FORMAT_UNKNOWN;   // the colour's view format
        bool hdr_flag = false;
        uint32_t present = 0;         // nr_renodx.hpp StageConfig::present
        Settings settings{};
        uint64_t feature = 0;         // the feature this stage serves (its histories' owner)
        // NRSpatialCompression: the packed grid (nr_width x nr_height its model extent; nr_renodx.hpp spatial_layout);
        // inactive: the ordinary one
        nr::renodx::SpatialLayout spatial{};
    };
    // False: `why` (the programs, the resources). A stage that fails is not used again.
    static std::unique_ptr<Stage> make(const Config& c, std::string* why);
    ~Stage();

    // False: a change between relative and absolute units needs a new stage (the caller retires this one).
    bool set(const Settings& s);   // nr_renodx.cpp Stage::set (the history / recreate setting rules)
    // A dynamic resolution: the frame's and the network's extents for the next frames, inside the capacity the stage was made
    // for (Config::cap_*) - its images and histories stay (the look's history read through the size it was written at).
    // False: outside it, or the packed grid (NRSpatialCompression) - a new stage.
    bool resize(uint32_t width, uint32_t height, uint32_t nr_width, uint32_t nr_height);
    uint8_t hdr_mode() const;

    // The frame through the stack (nr_renodx.cpp Stage::record: the SDR legacy codec and the HDR v6 one). Returns
    // how many passes ran the network (0: NR off - the frame copied to the output as it is).
    uint32_t record(ID3D12GraphicsCommandList* cmd, const Frame& f, const Frame::Net& net);
    // False when the last record() could not make a surface it needed: 0 passes then is not a copy-through.
    bool record_ok() const;
    // True when the last record() wrote barriers, copies, or dispatches into `cmd`.
    bool cmd_touched() const;
    // True when this frame's network call actually ran (the stage copied through otherwise).
    bool net_ran() const;
    // Answers whether the frame with this number has finished on the GPU; a descriptor slot is rewritten only then.
    void set_completed(std::function<bool(uint64_t)> f);
    // The caller's frame number for the next record: what its completed() predicate counts.
    void set_frame(uint64_t f);

    // The last frame's decisions (nr_renodx.hpp Stage::Facts), for the panel's wording.

    struct Facts {
        float fast_passes = 0.f;
        bool motion = false, fast_fallback = false;
        bool interleaved = false;    // Passes (fast) Interleaved ran
        uint8_t il_missing = 0;      // Interleaved chosen and not run: 1 no motion vectors, 3 its programs missing
        // the look's images (Adjust NR's look, Detail stability, the transport below the frame's extent) could not be
        // made: NR did not run on the frame (passed through as it is) - NR Control says so
        bool look_unmade = false;
        uint8_t hdr_mode = 0;
        bool absolute = false;
        bool prep_exposure = false;
        int feed = -1;
        int exposure_texture = -1;
        float divisor = 0.f;
    };
    Facts facts() const;

    // Where a resource this stage drops goes: the caller retires it (its own completion watermark), because a stage
    // may replace a surface while earlier frames that used it are still in flight. Unset: dropped at once.
    void set_retire(std::function<void(IUnknown*)> f);

private:
    Stage() = default;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace nr::pe::d3d12_passthrough::renodx12

#pragma once
#include <atomic>
// One neural-rendering session bound to a game's D3D12 device, running at the
// game's *render* resolution.
//
// Placement, which is the whole point (docs and the neural-upstream reference):
//
//     internal render res -> NR -> the game's DLSS/FSR upscale -> output
//
// rather than the official `internal -> upscale -> NR at output resolution`.
// The network is same-resolution - it enhances, it does not upscale - so running
// it on the smaller image is what makes it affordable, and the upscaler still
// does the job it was going to do.
//
// The network is SPIR-V and the game is D3D12, which on Proton is not a problem:
// vkd3d-proton hands out the command list's VkCommandBuffer and each resource's
// VkImage, so the pass records into the game's own command stream, in order,
// immediately before the upscale it is feeding.
#include "nr_pe_interop.hpp"
#include "nr_runtime.hpp"
#include "nr_renodx.hpp"
#include "nr_wilsjo2.hpp"
#include "nr_ini_network.hpp"
#include "nr_present_pieces.hpp"
#include <cmath>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>

namespace nr::pe {
// The network's [Network] Motion Without Depth as the last RenoDX run's runtime has it (-1 none ran yet): the .asi's
// Present guide sets copy the game's depth only when something reads it.
extern std::atomic<int> g_motion_without_depth_now;

// The .asi's D3D12 passthrough is on for this process (nr_d3d12_passthrough.hpp) on a GPU of `arch` (one NR has a
// network for; any other leaves it off): the network availability no longer depends on the bridge's Vulkan device.
void set_d3d12_native(bool on, nr::arch::GpuArch arch);

class Session {
  public:
    // `root` is the directory holding build/ and artifacts/; empty means "next
    // to this module", the same rule the Vulkan layer uses so that nothing has
    // to be configured through the environment.
    explicit Session(std::string root);
    ~Session();
    // The run's "session: N evaluations ran NR, M passed the frame through" line (once; the destructor
    // writes it otherwise). For a session left undestroyed at process exit.
    void log_totals();

    // The post block's history strength, 0..1; see Config::history. Applies to
    // the running network at once and to any network built later.
    void set_history_strength(float);
    // The .asi's NR chain: the network the next calls want (nr::NetworkChoice; -1: [Network] Model, the default), for a
    // layer with a Network of its own. One this run cannot serve falls back to [Network] Model (logged once).
    void set_call_network(int network);
    // The NR-chain layer this call runs (0 outside a chain): its cost (gpu_ms, network_ms) is averaged apart from other
    // layers'.
    void set_call_layer(int layer);
    // The Present's state for NRFrameReuse's even frames (every frame shown one frame later), set by the host's Present
    // hooks: frame generation with the game now - 0 none, 1 the game's XeSS frame generation with its inputs given one
    // frame later too (nr_asi_hudcap.hpp xefg_delay), 2 another (its inputs would be one frame newer than the frame: no
    // even frames); HUD FIX on (its HUD of the newest frame over a frame one older: no even frames).
    static void note_frame_generation(int kind, const char* reason);
    static void note_hud_fix(bool on);
    // The latest Present's NRFrameReuse ran even (its frame is shown one frame later): frame generation's inputs follow.
    static bool frames_delayed();
    static int frames_delay();   // how many frames late a Present's pictures come (0: not delayed; 1; 2 two-sided)
    // The same for a route of its own (the D3D12 passthrough's frame reuse): whether a Present's frames may be shown
    // later now (frame generation off or followed, HUD FIX off), and that this Present's were (`frames`: how many frames
    // late; 0 not).
    static const char* delay_block();
    // More than one NR layer ran lately (set_call_layer's, within the network's idle time): frame reuse's even frames need
    // one (another layer's network between a frame's two parts could take the memory the second part continues from).
    bool layers_running() const;
    static void note_frames_delayed(int frames, int next=0);
    static void publish_delay(unsigned shown,unsigned next);
    static int next_frames_delay();
    // Frame reuse starts afresh on any change of these settings (the Vulkan session's rule, for the D3D12 route too).
    static bool reuse_settings_equal(const renodx::Settings& a, const renodx::Settings& b);
    // A layer whose processing, placement or network changed (or that was taken out): its cost averages start anew, and
    // a timestamp still in flight from before is not counted (a measurement generation per layer).
    void reset_layer_timing(int layer);
    // RuntimeConfig::motion_point: the game's motion vectors point-sampled as NVIDIA's DLL does. Set before the first
    // frame; the NGX (OptiScaler) route sets it.
    void set_motion_point(bool);
    // The caller's D3D12 command-list state kept across our recording (the .asi route, nr_asi_main.cpp): the
    // network goes in through vkd3d-proton's interop begin/end (begin_interop_recording), after which vkd3d
    // re-emits the list's own bindings, instead of the nulled compute pipeline state and root signature and the
    // invalidating clear the other routes leave behind - those are state the game and OptiScaler's root-signature
    // restore see. Set before the first frame; where vkd3d-proton cannot, the old way (said once in the log).
    void set_keep_caller_state(bool);

    // Run the network on `colour` and return the resource to hand the upscaler
    // in its place. Returns null when the pass could not run, in which case the
    // caller must leave the game's parameters exactly as it found them.
    //
    // `motion` may be null: without it the original does not consume history
    // either, and the pass still runs as a
    // spatial enhancement. `reset` is DLSSNR.Reset for this frame.
    // Everything one call of an upscaler carries that the network can use. A
    // struct rather than a parameter list because the list had reached nine and
    // the next thing to add - depth - would have made it eleven, in an order
    // nobody could keep straight across four call sites.
    // A rectangle of a guide texture that actually holds this frame's data.
    struct Subrect {
        uint32_t x{}, y{}, width{}, height{};
    };

    // A wilsjo2 layer of the ReShade route: the flow the .asi runs (nr_wilsjo2_flow.hpp) around the network, which runs
    // network-only here (as for RenoDX). `hdr`: the frame is linear light (scRGB, a decoded HDR10 frame); the white point
    // is the layer's WhitePointScale (this route has no game exposure). `estimate_motion`: without vectors, the
    // estimator's (the D3D11 Present fallback).
    struct Wilsjo2Frame {
        const nr::wilsjo2::Settings* settings{};
        bool hdr{};
        // (the ReShade route: a member of a Bidirectional group on HDR10) the frame is PQ-coded whatever its format: the run
        // converts it (PQ -> linear -> PQ) around the flow
        bool pq{};
        Preprocess preprocess{};
        bool estimate_motion{};
        // the motion vectors come from a provider that runs (a bound texture whose provider is off is not one)
        bool fast_motion = true;
        // the .asi's layer: frame reuse may run around the flow (Settings::frame_reuse; the ReShade route never), at the
        // .asi placement (frame reuse requires Present); DLSS's
        // pre-exposure as given
        bool asi{};
        // the ReShade route's add-on: frame reuse runs around the flow at its Present too (Settings::frame_reuse)
        bool reuse_host{};
        bool at_present = true, before_upscale = false;
        uint64_t present_id = 0;
        // (the .asi's FrameReuse run) the game's exposure as DLSS got it - WhitePointSource 1 on a linear frame reads it, as
        // the .asi's own flow does: the D3D12 route's resource (run_after makes it exposure_frame), the Vulkan route's image
        ID3D12Resource* exposure = nullptr;
        D3D12_RESOURCE_STATES exposure_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        ColourFrame exposure_frame{};   // (image null: none)
        float pre_exposure = 1.0f;
    };

    struct EngineResources {
        // Which NGX feature this frame belongs to; see create_feature. Zero is
        // "the session's own single temporal state", which is what the game
        // module's one-pass hooks use.
        uint64_t feature{};
        ID3D12Resource* colour{};
        D3D12_RESOURCE_STATES colour_state{D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        ID3D12Resource* motion{};
        D3D12_RESOURCE_STATES motion_state{D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        // Optional. Depth never becomes a feature; it only chooses where the
        // motion vector is sampled, which is what keeps a background vector off
        // a foreground pixel at a silhouette.
        ID3D12Resource* depth{};
        D3D12_RESOURCE_STATES depth_state{D3D12_RESOURCE_STATE_DEPTH_READ};
        bool depth_inverted{true};   // reversed-Z, which is what modern engines use
        // How much of the depth and motion textures the game actually rendered into, and where.
        //
        // Not the same thing as how big they are. A game with dynamic resolution allocates its guides
        // once at the largest size it will ever need and renders into a corner of them; sizing the
        // guide from the resource hands the network the stale margin as well and calls it scene.
        // Zero width or height means "the caller did not say", and the allocation is used.
        //
        // Base and extent are both honoured (apply_guide_subrect in nr_pe_session.cpp).
        Subrect depth_subrect{};
        Subrect motion_subrect{};
        float motion_scale_x{1.0f}, motion_scale_y{1.0f};
        bool reset{};
        // The colour has already been encoded by something upstream, so a float
        // format here is NOT scene-referred linear light and must not be encoded
        // a second time. OptiScaler's DLSS-NR pass tone-maps its proxy before it
        // ever reaches a model, so its path sets this; other callers leave it
        // false and keep judging by format alone.
        bool colour_encoded{};
        // A wilsjo2 layer (run_after on the ReShade route): its flow on the output, in place.
        const Wilsjo2Frame* wilsjo2{};
        // A history the caller made for this run (EngineFrame::history; RGBA16F at the network's size, in
        // UNORDERED_ACCESS): a wilsjo2 layer's Passes (fast) Interleaved pass.
        ID3D12Resource* history{};
        // (the .asi, a dynamic resolution) the colour / output / history are textures of its own made for a range of sizes:
        // the picture's extent in them (from the origin); 0: the textures' own (renodx_route::Frame::picture_*)
        uint32_t picture_width{}, picture_height{};
    };

    ID3D12Resource* run(ID3D12Device* device, ID3D12GraphicsCommandList* list,
                        const EngineResources& resources, const Controls& controls);
    // The next runs' network plain: no Style grade (a wilsjo2 layer's Passes (fast) Interleaved, which composes the
    // grade itself); and whether the network grades now ([Network] Style Grade).
    void set_raw_call(bool raw);
    bool style_grade_active() const;
    // and in closed form ([Network] Style Grade and Style Grade Acceleration both on)
    bool style_grade_accelerated() const;

    // The post-upscale placement: the upscaler has already written its output at
    // display resolution and the network runs over that, in place. This is where
    // the official pipeline puts it, and it is the more expensive of the two -
    // the network's cost tracks the resolution it runs at. Engine motion vectors
    // still come from the same call, at render resolution; the shader samples
    // them by normalized coordinate, so the resolutions need not match.
    // `input` (optional): read the colour from there and write the answer into
    // `output`, which then needs no seed copy of it. Returns false without
    // recording anything when that is not possible (the caller seeds and runs in
    // place instead): different formats or extents, or the model not applied.
    bool run_after(ID3D12Device* device, ID3D12GraphicsCommandList* list,
                   ID3D12Resource* output, D3D12_RESOURCE_STATES output_state,
                   const EngineResources& resources, const Controls& controls,
                   ID3D12Resource* input = nullptr, D3D12_RESOURCE_STATES input_state = D3D12_RESOURCE_STATE_COMMON);

    // The RenoDX-style option on the OptiScaler route ([RenoDX], nr_renodx.hpp): `input` (the frame as
    // OptiScaler hands it over, see nr_pe_optifix.hpp renodx_route) goes through RenoDX's processing around
    // the network into `output`. One stage per feature (each holds RenoDX's per-stream state: the autoscale
    // divisor, the Detail stability history). Returns false without recording anything while the network
    // builds or when the frame cannot be taken (the caller then copies the input over, which OptiScaler
    // outputs as it is).
    struct RenoDXFrame {
        bool fast_motion_available = true;
        bool hdr_flag = false;        // the game's colour is HDR (OptiScaler's own judgement)
        bool after_upscale = true;    // NR runs on the upscaler's output
        renodx::Settings settings{};
        // The game's exposure as DLSS was given it (OptiScaler route only): the exposure texture and its state
        // during the evaluation, DLSS.Pre.Exposure, DLSS.Exposure.Scale, the AutoExposure create flag.
        ID3D12Resource* exposure = nullptr;
        D3D12_RESOURCE_STATES exposure_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        float pre_exposure = 1.0f, exposure_scale = 1.0f;
        bool auto_exposure = false, create_flags_known = true;
        // OptiScaler's Vulkan path: the game's exposure image, in GENERAL (no image: none).
        VkImage vk_exposure = VK_NULL_HANDLE;
        VkFormat vk_exposure_format = VK_FORMAT_UNDEFINED;
        uint32_t vk_exposure_width = 0, vk_exposure_height = 0;
        Preprocess preprocess{};      // [Preprocess] this frame (it runs inside RenoDX's processing, not the network's)
        // The ReShade routes are RenoDX's Present hook point: the encoding (1 SDR, 2 HDR10, 3 scRGB; 0 = the OptiScaler
        // route's DLSS-output rules) and the HDR diffuse white in nits.
        uint32_t present = 0;
        float present_white_nits = 203.0f;
        // OptiScaler's finished picture (its present path; with the option on only for RenoDX's NR screenshot), and
        // whether this frame carries no NR from an inline evaluate - the final picture a screenshot may take.
        bool finished = false;
        bool clean = true;
        // A route with no Present capture of its own (the .asi's Vulkan and D3D11 games): the NR screenshot's final
        // picture is the frame where NR runs, named by this (else null).
        const char* capture_at = nullptr;
    };
    bool run_renodx(ID3D12Device* device, ID3D12GraphicsCommandList* list,
                    ID3D12Resource* output, D3D12_RESOURCE_STATES output_state,
                    const EngineResources& resources, const Controls& controls,
                    ID3D12Resource* input, D3D12_RESOURCE_STATES input_state, const RenoDXFrame& frame);

    // Is this D3D12 device the native runtime (the network then runs on a Vulkan device of its own,
    // nr_pe_bridge.hpp) rather than vkd3d-proton? Decided on the first device seen; NR_BRIDGE=1 takes
    // the bridge under vkd3d-proton too.
    bool bridged(ID3D12Device* device);

    // A D3D12 frame handed over at queue level rather than inside a command list: the ReShade route,
    // whose effect list is ReShade's own immediate list and can be flushed. In place on `target`.
    // Only for a bridged device.
    struct D3D12QueueFrame {
        ID3D12Device* device{};
        ID3D12CommandQueue* queue{};
        // Hands everything recorded so far to `queue` (ReShade: flush_immediate_command_list).
        std::function<void()> flush;
        ID3D12Resource* target{};
        D3D12_RESOURCE_STATES target_state{D3D12_RESOURCE_STATE_RENDER_TARGET};
        ID3D12Resource* motion{};
        D3D12_RESOURCE_STATES motion_state{D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
        ID3D12Resource* depth{};
        D3D12_RESOURCE_STATES depth_state{D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
        bool depth_inverted{true};
        float motion_scale_x{1.0f}, motion_scale_y{1.0f};
        bool reset{};
        bool linear_hdr{};   // as D3D11Frame::linear_hdr
        // [RenoDX] Enabled at start (D3D11Frame::renodx).
        const RenoDXFrame* renodx{};
        const Wilsjo2Frame* wilsjo2{};   // as D3D11Frame::wilsjo2
        uint64_t feature{};              // as D3D11Frame::feature
    };
    bool run_d3d12_queue(const D3D12QueueFrame& frame, const Controls& controls);

    // Raw Vulkan commands of a caller's own (the .asi's wilsjo2 style, nr_asi_wilsjo2.cpp) recorded into the game's
    // command list as the network's are: through the same recording (set_keep_caller_state), between full memory
    // barriers, the list left as the network leaves it. `lookup` gives a D3D12 resource's Vulkan image in a state
    // (`colour`: by colour_handle, the frame formats; else resource_handle, a typeless single-channel or RGBA family
    // read as its float format); an image it cannot give comes back with format VK_FORMAT_UNDEFINED. The recorder's
    // answer is returned; false without recording anything when the game's Vulkan device or command buffer cannot be
    // had. Nothing of the network is touched.
    struct RawImage {
        VkImage image{};
        VkFormat format{VK_FORMAT_UNDEFINED};
        uint32_t width{}, height{};
        VkImageLayout layout{VK_IMAGE_LAYOUT_UNDEFINED};
        VkImageUsageFlags usage{};   // where known (bridge12_twin, bridge11_twin)
    };
    using RawLookup = std::function<RawImage(ID3D12Resource*, D3D12_RESOURCE_STATES, bool colour)>;
    using RawRecorder = std::function<bool(VkCommandBuffer, const HostDevice&, const RawLookup&)>;
    bool record_raw(ID3D12Device* device, ID3D12GraphicsCommandList* list, const RawRecorder& recorder);
    // The same on a Vulkan game's own command buffer (the .asi's wilsjo2 style on Vulkan games): `cmd` is the game's,
    // recording; the caller has its images (no lookup). Between full memory barriers; false without recording anything
    // before the session has the game's device (set_vulkan_queue).
    using RawRecorderVk = std::function<bool(VkCommandBuffer, const HostDevice&)>;
    bool record_raw_vk(VkCommandBuffer cmd, const RawRecorderVk& recorder);
    // The same for a D3D11 / D3D10 game through DXVK (the ReShade route's HUD FIX): a command buffer of a ring of ours,
    // submitted on DXVK's queue after what the game's context has recorded so far (as run_d3d11, without waiting for
    // the last one); `lookup` gives a D3D11 texture's Vulkan image in the layout DXVK keeps it in. False without
    // recording anything before run_d3d11 has the device (or when the ring's slot is still on the GPU after 2 s).
    using RawLookup11 = std::function<RawImage(IUnknown* texture)>;
    using RawRecorder11 = std::function<bool(VkCommandBuffer, const HostDevice&, const RawLookup11&)>;
    bool record_raw_d3d11(IUnknown* device, const RawRecorder11& recorder);
    // The bridge's D3D11 / D3D10 recordings for a caller with Vulkan work of its own on this session's device (the
    // .asi's D3D11 route on the native runtime, whose Vulkan session runs on the bridge's device): bridge11_begin gives
    // the recording's command buffer (null: not now, status() says why), bridge11_image a texture's twin in it (copied
    // in right before the work runs, after everything the immediate context was given until then; copied back after
    // the work when `write`), bridge11_submit runs it (false: it did not run, the textures are as they were; `done`
    // answers once the work has finished or will never run), bridge11_abandon gives it up.
    VkCommandBuffer bridge11_begin(IUnknown* device);
    // A texture's twin as it will be used (made now if needed; its content only in a recording that uses it).
    RawImage bridge11_twin(IUnknown* device, IUnknown* texture);
    RawImage bridge11_image(IUnknown* texture, bool write);
    // (between bridge11_begin and bridge11_submit) a further command buffer of the recording, begun, for an unsplit frame
    // reuse network run's next part (PresentPieces::next_vk): submitted with it, after the one before, alone (null: none)
    VkCommandBuffer bridge11_piece();
    bool bridge11_submit(std::function<bool()>* done);
    void bridge11_abandon();
    // The same on a D3D12 command list (the .asi's wilsjo2 style on the native runtime: its whole flow and its model
    // calls in one recording, as on D3D11, instead of a cut and a copy of every image at each of its steps):
    // bridge12_begin gives the recording's command buffer (null: not now, status() says why), bridge12_twin a
    // resource's twin (copied in now, before the cut; copied back after the work when `state` is a write state),
    // bridge12_end cuts the list there, bridge12_abandon leaves the list as it was. Between them the caller records on
    // the command buffer through record_raw_vk and run_vulkan with vulkan_handles().
    VkCommandBuffer bridge12_begin(ID3D12Device* device, ID3D12GraphicsCommandList* list);
    RawImage bridge12_twin(ID3D12Resource* resource, D3D12_RESOURCE_STATES state, bool colour);
    void bridge12_end();
    void bridge12_abandon();
    DeviceHandles vulkan_handles() const;
    // The NR screenshot (nr_screenshot.hpp) of a run outside the RenoDX stage (the .asi's wilsjo2 layers): capture_begin
    // before the run copies the frame before NR (`image`, in `layout`, w x h) into a readback - only while a capture of
    // the final picture is armed, else nothing; capture_end after it copies the frame after NR and hands the pair on
    // once the GPU ran it (as the RenoDX stage's captures). `hdr_mode` 0 SDR codes, 1 scRGB, 2 PQ; `path` the place.
    bool capture_begin(VkCommandBuffer cmd, VkImage image, VkFormat format, uint32_t w, uint32_t h, VkImageLayout layout,
                       uint8_t hdr_mode, const char* path);
    void capture_abort();
    void capture_end(VkCommandBuffer cmd, VkImage image, VkImageLayout layout);
    // A command buffer this session recorded into was not submitted (its submit failed): the timing rings it wrote
    // (the layers' totals, RenoDX's stage, each network's) are not read until they have gone round again - their
    // queries were never reset on the GPU (a stress test: the validation layer's vkGetQueryPoolResults-None-09401).
    void discard_timing();
    // A run timed around more than the network's own recording (the .asi's wilsjo2 layers): a timestamp pair recorded
    // inside its first and last record_raw, read back a ring of runs later, averaged by the call's layer
    // (set_call_layer); while a layer has one, gpu_ms() is it. The network's own recordings inside it (every pass) are
    // timed in the same ring: network_ms() is their sum for that layer.
    void outer_begin(VkCommandBuffer cmd);
    // The device-local heap NR's device has: this process's use of it, its budget and its size (false: not known).
    bool video_memory(uint64_t* usage, uint64_t* budget, uint64_t* heap) const;
    void outer_end(VkCommandBuffer cmd);
    // The call's layer has an outer run whose network recordings were timed: network_ms() is the whole run's (every
    // pass), not one recording's.
    bool network_ms_whole_run() const;

    // D3D11, through DXVK. There is no command list to record into, so this one
    // owns a command buffer, records into it, and submits it on DXVK's own queue
    // between a flush and the queue lock - the sequence DXVK documents for
    // exactly this.
    //
    // The result goes back into `target` itself rather than into an image of our
    // own. D3D11 offers no way to hand the upscaler a different texture - there
    // is no parameter to rebind and no way to wrap a VkImage as an
    // ID3D11Texture2D - so an out-of-place pass here would run, cost its
    // milliseconds, and be read by nobody. In place is what makes this path real.
    // The game keeps its handle; the pixels behind it change.
    struct D3D11Frame {
        uint64_t feature{};   // as EngineResources::feature (the ReShade route's layers: one each)
        IUnknown* device{};
        IUnknown* target{};   // read and written; the upscaler's input, or its output
        IUnknown* motion{};   // engine motion vectors; null runs the spatial pass
        IUnknown* depth{};    // optional; chooses where the motion vector is read
        bool depth_inverted{true};
        float motion_scale_x{1.0f}, motion_scale_y{1.0f};
        bool reset{};
        // No engine data at all - the Present fallback. Runs the estimator's
        // temporal path instead, and must never be reported as engine data.
        bool estimate_motion{};
        // `target` is an upscaler's input: scene-referred linear light when its
        // format is a float one, and then the runtime encodes it. A finished
        // back buffer - the fallback's, or ReShade's - is never that, whatever
        // its format, so this stays false there.
        bool upscaler_input{};
        // ... unless the swapchain says otherwise. An HDR back buffer IS linear
        // light (scRGB), and the caller is the only one who can know: the format
        // cannot tell an SDR float buffer from an HDR one, and ReShade can
        // (`swapchain::get_color_space`). Set it and the runtime encodes the
        // frame for the model exactly as it does an upscaler's input.
        bool linear_hdr{};
        // The RenoDX-style option: RenoDX's processing around the network instead (needs `motion`).
        const RenoDXFrame* renodx{};
        const Wilsjo2Frame* wilsjo2{};   // a wilsjo2 layer: its flow around the network, on `target` in place
    };
    bool run_d3d11(const D3D11Frame& frame, const Controls& controls);
    // The same for a D3D10 game on the native runtime (`device` an ID3D10Device), through the bridge
    // with keyed mutexes; D3D10 has neither fences nor compute shaders, so depth is not read.
    bool run_d3d10(const D3D11Frame& frame, const Controls& controls);

    // The fallback: no upscaler, so no engine data. The colour is the finished
    // back buffer - already upscaled, already carrying the game's UI - and the
    // motion vectors come from the estimator rather than the engine. Strictly
    // worse than the upscaler hook, and the only thing such a game offers.
    // Returns true when the pass was recorded into the list.
    bool run_present(ID3D12Device* device, ID3D12GraphicsCommandList* list,
                     ID3D12Resource* back_buffer, unsigned width, unsigned height,
                     const Controls& controls);

    // The same pass for a Vulkan game, where the upscaler hands over a
    // VkCommandBuffer and VkImages directly and there is no D3D12 in the way.
    // The device handles come from the upscaler's own context creation.
    struct VulkanFrame {
        uint64_t feature{};   // as EngineResources::feature
        VkImage colour{}; VkImageLayout colour_layout{VK_IMAGE_LAYOUT_UNDEFINED};
        VkFormat colour_format{VK_FORMAT_UNDEFINED};
        uint32_t width{}, height{};
        // (the .asi, a dynamic resolution) the colour's / output's / history's image when larger than the picture (made for a
        // range of sizes); 0: the picture's size
        uint32_t colour_image_width{}, colour_image_height{}, output_image_width{}, output_image_height{};
        uint32_t history_image_width{}, history_image_height{};
        VkImage motion{}; VkImageLayout motion_layout{VK_IMAGE_LAYOUT_UNDEFINED};
        VkFormat motion_format{VK_FORMAT_UNDEFINED};
        uint32_t motion_width{}, motion_height{};
        VkImage depth{}; VkImageLayout depth_layout{VK_IMAGE_LAYOUT_UNDEFINED};
        VkFormat depth_format{VK_FORMAT_UNDEFINED};
        uint32_t depth_width{}, depth_height{};
        // The guides' usage as far as the caller knows it (0: not known). A sampled motion-vector image is
        // read in place by the network, as the DLL reads it; without SAMPLED it is blitted into a field of ours.
        VkImageUsageFlags motion_usage{}, depth_usage{};
        // As EngineResources: the part of each guide the game rendered into. The *_width/_height above
        // stay the allocation, so both numbers are available.
        Subrect depth_subrect{};
        Subrect motion_subrect{};
        bool depth_inverted{true};
        float motion_scale_x{1.0f}, motion_scale_y{1.0f};
        bool reset{};
        // As EngineResources::history (GENERAL)
        VkImage history{}; VkFormat history_format{VK_FORMAT_UNDEFINED}; uint32_t history_width{}, history_height{};
        bool upscaler_input{};   // as D3D11Frame::upscaler_input
        bool linear_hdr{};       // as D3D11Frame::linear_hdr
        // The caller's output (optional): the network reads `colour` in place and writes
        // here, and run_vulkan returns it - no copy into an image of ours and back.
        // `output_usage` / `colour_usage` as far as the caller's descriptors say.
        VkImage output{}; VkImageLayout output_layout{VK_IMAGE_LAYOUT_GENERAL};
        VkImageUsageFlags output_usage{}, colour_usage{};
        // The answer back into `colour` itself (copied out and back by the runtime, so `colour`
        // needs transfer source and destination usage, and is left in colour_layout); run_vulkan
        // then returns `colour`. Otherwise the answer is in an image of ours.
        bool in_place{};
        // The RenoDX-style option (needs `motion`): RenoDX's processing around the network, from `colour` into
        // `output` (or back into `colour` when there is no output or in_place is set).
        const RenoDXFrame* renodx{};
        const Wilsjo2Frame* wilsjo2{};   // a wilsjo2 layer: its flow around the network, on `colour` in place
    };
    // A Vulkan game's own queue. The two D3D runtimes have an interop object to
    // ask for one; a Vulkan game has nothing of the sort, so the queue is learned
    // by watching the game create it. Without this the network cannot upload its
    // weights and the Vulkan path declines with that reason.
    void set_vulkan_queue(VkQueue queue, uint32_t family);
    // The game's Vulkan device, known before the first run_vulkan (record_raw_vk records before it on the .asi route).
    void set_vulkan_handles(const DeviceHandles& handles);
    // ReShade's Vulkan path, before anything of this Present is recorded in ReShade's list: frame reuse's parts waiting from
    // the Present before run now, each in a list of the session's submitted on ReShade's `queue` (of `family`) - ReShade's
    // own list cannot take a secondary list (its vkCmdExecuteCommands hook hands its depth add-on a null command list for
    // it); the stages made from then on run such parts only so. Once a Present (`present` counts them).
    void run_waiting_parts(uint64_t present, VkQueue queue, uint32_t family);
    // The ReShade route (ReShade submits its effect list itself), just before a run entry (run_vulkan, run_renodx, run_after)
    // whose list is ReShade's immediate one: an unsplit frame reuse network run in that run goes in parts - the first in
    // ReShade's list, the others in lists of the session's which it submits right after the run on ReShade's queue (`queue`
    // of `family`, Vulkan; `d3d12_queue`, a DIRECT one), each alone, once `flush` has submitted ReShade's list. For that run
    // only; nothing (one recording, as before) without a flush.
    void pieces_on_queue(VkQueue queue, uint32_t family, ID3D12CommandQueue* d3d12_queue, std::function<void()> flush);
    // The lock around every submit of ours on that queue (the builds' too), in place of the one set_vulkan_queue chose:
    // a D3D11 game's DXVK submission-queue lock (no flush: never the immediate context), as run_d3d11 takes it.
    void set_queue_lock(std::function<void()> lock, std::function<void()> unlock);

    // Returns the image to hand the upscaler in place of the game's colour, or
    // null when the pass could not run. With VulkanFrame::output set it is that
    // image when the answer went straight into it.
    VkImage run_vulkan(const DeviceHandles& handles, VkCommandBuffer cmd,
                       const VulkanFrame& frame, const Controls& controls);
    // The universal fallback: the frame exactly as it is about to be shown, in
    // whatever API the game used - under Proton all of them arrive here as a
    // Vulkan swapchain image. No engine data, so the estimator supplies motion
    // and the result is never reported as the engine's.
    //
    // Ordering is the whole difficulty and it is handled here: the pass waits on
    // the semaphores the game's present was going to wait on, and signals one of
    // ours for the present to wait on instead. `signalled` is that semaphore.
    //
    // `slot` is the swapchain image index and `slots` how many there are, and
    // they are not bookkeeping. A binary semaphore may have exactly one pending
    // signal-wait pair at a time, and the present that waits on ours is still
    // outstanding when the next frame arrives - so one semaphore reused every
    // frame is undefined, and shows up as a black screen and then a crash.
    // Everything per-frame here is per image index instead: semaphore, fence and
    // command buffer.
    bool run_present_vulkan(const DeviceHandles& handles, VkQueue queue, uint32_t family,
                            VkImage image, VkFormat format, uint32_t width, uint32_t height,
                            uint32_t slot, uint32_t slots,
                            const VkSemaphore* wait, uint32_t wait_count,
                            VkSemaphore* signalled, bool temporal, const Controls& controls);

    // The view onto the image run_vulkan returns. NGX takes a resource
    // descriptor, not a bare image, so the caller needs both.
    VkImageView vulkan_output_view() const;

    // ---- features ------------------------------------------------------
    //
    // A feature is what NVIDIA's DLL hands back from CreateFeature: an object
    // with its own temporal state, created and destroyed freely while the
    // network behind it stays put. OptiScaler depends on that - one feature per
    // model pass, two extents alive at once, everything torn down and rebuilt
    // whenever a control moves - so this session gives each one an id and each
    // id its own history inside every runtime it is evaluated against.
    //
    // Creating one costs nothing here: the images are allocated by the runtime
    // the first time the feature is actually evaluated, because until then
    // there may be no runtime and no extent to size them from.
    uint64_t create_feature();
    // Never waits. The runtime retires the feature's images and destroys them a
    // fixed number of later recordings on.
    void release_feature(uint64_t feature);

    // Is the network still being built in the background? A caller must treat
    // this as "pass the frame through", NOT as a failure: it is the normal
    // state for the first second of a session, and reporting it as a failure is
    // what makes a host disable the feature for good.
    bool building() const;
    // Has something gone wrong that will not fix itself? This, and only this, is
    // a failure.
    bool failed() const;

    // Wait for any work this session has in flight. Called before anything it
    // may still be reading is destroyed - a retiring swapchain above all, whose
    // images go away while our last submit can still be referencing them.
    // False when some of it did not finish in time (what it uses must then not be freed).
    bool wait_idle();

    // Why the last run declined, for the log and the overlay. Empty while the
    // pass is running normally.
    const std::string& status() const;

    // What the pass costs on the GPU, in milliseconds - the number OptiScaler's
    // own overlay shows for DLSS-NR, measured the same way: a timestamp pair
    // around the work, not a clock around the call. Smoothed; zero until the
    // first result is back, and zero on a queue with no timestamp support.
    // With the RenoDX-style option: its whole stage a frame (every pass and its own work).
    bool spatial_active() const;
    wilsjo2::SpatialLayout spatial_layout() const;
    float gpu_ms() const;
    // The network's part of gpu_ms (every pass); gpu_ms - network_ms is the route's own work.
    float network_ms() const;
    // The running network's extent (0 x 0 before one is running).
    void network_size(uint32_t* width, uint32_t* height) const;

    // What a host's UI shows: the network running and the one being built.
    struct State {
        bool bda_probe_failed = false;
        bool running = false;           // a network is serving frames
        int running_net = -1;           // the network serving (nr::NetworkChoice), -1 none
        uint32_t model_w = 0, model_h = 0;
        int want_net = -1;              // [Network] Model: what the switch asks for
        std::string unavailable[nr::kNetworkChoices];   // why each network cannot run in this run ("" it can)
        bool building = false;
        int building_net = -1;
        float building_seconds = 0.0f;
        int stage = 0;                  // nr::g_build_stage while building
        uint32_t pipes_done = 0, pipes_total = 0;
        // For the engine-data panel: size changes of a feature (each restarts its history, or carries it over with
        // [Network] Resize History = 1: `carried`), the RenoDX-style option's last frame, [Network] Motion Without Depth.
        uint64_t resizes = 0, carried = 0;
        bool renodx_known = false;
        renodx::Stage::Facts renodx{};
        // frame reuse on the last RenoDX run: 0 off, 1 runs (reuse_share of frames with NR lately, < 0 not yet), 2 cannot
        // run (reuse_note)
        uint32_t reuse = 0;
        float reuse_share = -1.f;
        std::string reuse_note;
        // the last wilsjo2 run of this session (the ReShade route's layers): Passes (fast) and the motion vectors
        float wilsjo2_fast_passes = 0.f;
        bool wilsjo2_fast_fallback = false, wilsjo2_motion = false;
        uint8_t wilsjo2_il_missing = 0;   // Interleaved asked for and not run (nr::wilsjo2::FlowFacts::il_missing)
        bool wilsjo2_spatial_missing = false;   // peripheral compression could not run (FlowFacts::spatial_missing)
        bool wilsjo2_fast_fallback_spatial = false;   // Feedback / Hybrid not run for peripheral compression
        // ... and what its flow did (the .asi's Present layers with FrameReuse run their flow here: their engine-data panel)
        bool wilsjo2_known = false, wilsjo2_hdr = false, wilsjo2_prep_outside = false, wilsjo2_prep_missing = false;
        uint32_t wilsjo2_exposure = 0, wilsjo2_asked = 0, wilsjo2_mode = 0, wilsjo2_passes = 0;
        float wilsjo2_white = 1.f, wilsjo2_history = 1.f;
        bool motion_without_depth = true;
        float prep_ev = NAN;   // the running network's Preprocess auto exposure (smoothed EV), NaN not metered
        // The last evaluation passed its frame through (not building: waiting for video memory, a size that moves...)
        // and why (the session's status)
        bool passed = false;
        std::string status;
        // ACO Mode in this run (nr_pipeline_binary.hpp): 0 not known yet (no device), 1 on, 2 off (no reason given),
        // 3 off: it cannot be used (`aco_why`), 4 off for this device (`aco_why`). `aco_rdna3`: the machine code is
        // RDNA3's.
        int aco = 0;
        std::string aco_why;
        bool aco_rdna3 = false;
        // The device the network runs on: 0 not known yet, 1 the bridge (a Vulkan device of NR's own beside the game's
        // D3D10/11/12, the frame through shared textures and fences), 2 the game's own Vulkan device (a Vulkan game, D3D9
        // through DXVK, D3D through vkd3d-proton / DXVK under Wine), 3 the game's D3D12 device itself (not made yet: kept
        // for a network run in D3D12 pipelines, whatever brings ACO's machine code into them).
        int device_path = 0;
    };
    State state() const;
    // [Network] Model from the host's UI, as the hotkey does (the switch writes Model to the ini).
    void set_network(int n);
    // The network wanted now: steps NetworkSwitch (hotkey, dlssnr-amd.ini).
    int frame_network();
    void set_running_network(int net);
    // [Network] History Precision as dlssnr-amd.ini says it now (true: 16, the default), for a backend of its own.
    bool history_f16() const;
    bool style_grade() const;   // [Network] Style Grade as dlssnr-amd.ini says now
    // Between evaluations, from the host's own clock (with whatever lock its evaluations hold): after a while with no
    // evaluation (NR off), [Network] Residency frees what it would free of an inactive network, the running one included,
    // and networks retired since are freed (their frames are long done).
    void idle();

    // The largest device-local heap as the driver's memory budget sees it, this
    // process's use against its budget, in MB; "" before a device is known. For
    // the periodic log line: the Windows driver refuses allocations at the budget
    // instead of spilling, and the game is the one that crashes when it does.
    std::string vram_line() const;
    struct Impl;   // nr_pe_session.cpp (named here for the file's own helpers; opaque to every caller)

  private:
    std::unique_ptr<Impl> impl_;
};

// How far a build is (0..1) by its stage, and the stage in words into `text` (the menus' progress bar, the OSD).
inline float build_progress(const Session::State& st, char* text, size_t n) {
    float f = 0.02f;
    const char* what = "starting";
    switch (st.stage) {
        case 1: f = 0.05f; what = "planning"; break;
        case 2: f = 0.20f; what = "reading the weights"; break;
        case 3: f = 0.35f; what = "uploading the weights"; break;
        case 4: f = 0.40f + 0.55f * (st.pipes_total ? float(st.pipes_done) / float(st.pipes_total) : 0.0f);
                what = "creating pipelines"; break;
        case 5: f = 0.97f; what = "finishing"; break;
        default: break;
    }
    if (st.stage == 4) std::snprintf(text, n, "%s %u/%u, %.0f s", what, st.pipes_done, st.pipes_total, st.building_seconds);
    else std::snprintf(text, n, "%s, %.0f s", what, st.building_seconds);
    return f;
}

}  // namespace nr::pe

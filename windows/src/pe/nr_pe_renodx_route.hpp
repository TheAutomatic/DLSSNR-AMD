#pragma once
// What the RenoDX-style option's OptiScaler hook (nr_pe_optifix.cpp) learns, for the model (nr_dlssnr_model.cpp).
// Its own unit because the model is linked into DLLs that carry no OptiScaler fixes: there nothing is ever set.
#include <cstdint>
#include <string>

namespace nr::renodx { struct Settings; }
namespace nr::wilsjo2 { struct Settings; }

namespace nr::pe {

// The RenoDX-style option on the OptiScaler route ([RenoDX] Enabled = 1 in dlssnr-amd.ini when this module
// loads; nothing of this is installed otherwise). OptiScaler then hands the frame to the model and takes the
// model's answer back as they are, so the RenoDX processing around the network (nr_renodx.hpp) is all there
// is: DlssNr_Dx12::DispatchPass is hooked and, for its encode and resolve, given Passthrough = 1 (the frame
// copied, the answer output, no white point, no proxy curve) and ReversibleMode = 2 (the answer replaces the
// frame, none of OptiScaler's composition), its resolve also SkinProtection = 0 (that filter works on the
// composed edit, and with Passthrough it would judge a linear frame as a display one); its ClampProxy between
// two model passes becomes the same-size copy of its Downsample, so a linear frame is not cut at 1. Where the frame
// can be read and written in place (set_direct below), the encode and the resolve are skipped altogether (its debug
// views and comparison, which would read their copies, are locked off while the option runs). Found in v0.8.91 by the DispatchCompute
// string, the argument set-up of DispatchPass's call to it and that function's prologue, each exactly once; any other
// build is left alone and the option stays off. D3D12 only (OptiScaler's Vulkan path has its own code).
namespace renodx_route {
// Whether the model runs the RenoDX style for this evaluate: the forked OptiScaler's hook sets it for the whole process
// at load (set_installed); the .asi (nr_asi_main.cpp), whose style is chosen per frame, says it per call on the
// calling thread instead (CallStyle around its evaluate), which then decides for that call.
bool installed();
void set_installed();
struct CallStyle {
    explicit CallStyle(bool renodx);
    ~CallStyle();
    CallStyle(const CallStyle&) = delete;
    CallStyle& operator=(const CallStyle&) = delete;
    int previous;
};
// The .asi's NR chain: a RenoDX layer's own settings for this call on the calling thread (its [LayerN] section),
// taken by the model instead of [RenoDX]. NR on / off and the screenshot keys are the chain's, once a frame
// (nr::dlssnr::frame_keys).
struct CallSettings {
    explicit CallSettings(const renodx::Settings* settings);
    ~CallSettings();
    CallSettings(const CallSettings&) = delete;
    CallSettings& operator=(const CallSettings&) = delete;
    const renodx::Settings* previous;
};
const renodx::Settings* call_settings();
// The .asi's wilsjo2 processing around this call's network, for the engine-data panel: what its encode did.
struct Wilsjo2Facts {
    bool hdr = false;            // HDR (linear light through its curve), else the SDR frame as it is
    int exposure = 0;            // the white point in effect: 0 manual, 1 the game's exposure texture, 3 metered
    uint32_t asked = 0;          // WhitePointSource as set
    float history = 1.0f;        // this layer's post-block previous-frame blend
    bool pre_history = true;          // its PreHistory (Controls::pre_history)
    bool noise_every_frame = true;    // its NoiseEveryFrame (off: Controls::seed_fixed)
    float white = 1.0f;          // WhitePointScale (the manual white point)
    uint32_t mode = 0;           // ReversibleMode
    uint32_t passes = 1;         // model passes this frame
    bool prep_missing = false;   // [Preprocess] wanted but its programs / textures are unavailable: not run at all
    bool prep_outside = false;   // [Preprocess] run by the layer itself from the frame's light (not in the runtime)
    float fast_passes = 0.f;     // Passes (fast) running: its strength (0: legacy passes)
    bool fast_fallback = false;  // Feedback / Hybrid asked for and not run (one network pass)
    bool fast_fallback_spatial = false;   // ... because of peripheral compression
    uint8_t il_missing = 0;      // Interleaved asked for and not run (nr::wilsjo2::FlowFacts::il_missing)
    bool spatial_missing = false;   // peripheral compression could not run: NR on the whole picture (FlowFacts)
    // its FrameReuse in NR Control as Session::State::reuse / reuse_note say a RenoDX layer's (0: off or said elsewhere)
    uint32_t reuse = 0;
    float reuse_share = -1.f;   // frames with NR lately (reuse 1; < 0 not yet)
    const char* reuse_note = "";
};
struct CallWilsjo2 {
    explicit CallWilsjo2(const Wilsjo2Facts* facts);
    ~CallWilsjo2();
    CallWilsjo2(const CallWilsjo2&) = delete;
    CallWilsjo2& operator=(const CallWilsjo2&) = delete;
    const Wilsjo2Facts* previous;
};
const Wilsjo2Facts* call_wilsjo2();
// The .asi's wilsjo2 Present layer with FrameReuse on: this call runs the layer's whole flow inside the session (frame
// reuse around it, nr_pe_session.cpp record_wilsjo2) rather than the .asi running the flow around this call's network.
// `settings`: the layer's (white point already set for HDR); `hdr`: the frame is linear light (scRGB, a decoded HDR10
// frame). Null outside such a call.
struct W2Present {
    const nr::wilsjo2::Settings* settings = nullptr;
    bool hdr = false;
    bool at_present = true, before_upscale = false;   // where the layer runs (else at the upscaler, before it or after)
    float pre_exposure = 1.0f;                         // DLSS's, as given
    // the game's exposure as DLSS got it (WhitePointSource 1 on a linear frame reads it, as the .asi's own flow does):
    // D3D12 (the resource, its D3D12_RESOURCE_STATES) or Vulkan (the image, its VkFormat, extent and VkImageLayout); none: 0
    void* exposure = nullptr;
    uint32_t exposure_state = 0;
    uint64_t vk_exposure = 0;
    uint32_t vk_exposure_format = 0, vk_exposure_width = 0, vk_exposure_height = 0, vk_exposure_layout = 0;
    mutable bool ran = false;   // set by the call: the layer's frame was recorded (NR's or rebuilt)
};
struct CallW2Present {
    explicit CallW2Present(const W2Present* present);
    ~CallW2Present();
    CallW2Present(const CallW2Present&) = delete;
    CallW2Present& operator=(const CallW2Present&) = delete;
    const W2Present* previous;
};
const W2Present* call_w2_present();
// The .asi's wilsjo2 flow on the D3D12 passthrough inside frame reuse's even frames: this network call's dispatches go on
// in `tail` (an ID3D12GraphicsCommandList of the frame reuse stage's second part) after `cut` of them (0 < cut < the
// network's steps), and so does all the call records after the network. Null outside such a call.
struct NetSplit {
    void* tail = nullptr;
    uint32_t cut = 0;
    // further parts after `tail` (unidirectional frame reuse: the network in N parts), each from its cut on
    void* more_tail[7]{};
    uint32_t more_cut[7]{};
    uint32_t more_count = 0;
    // the parts are lists executed one right after another at this Present (an unsplit frame reuse network in parts,
    // nr_frame_reuse_d3d12.hpp Split::now): the call's network timed as one run over them
    bool now = false;
};
struct CallNetSplit {
    explicit CallNetSplit(const NetSplit* split);
    ~CallNetSplit();
    CallNetSplit(const CallNetSplit&) = delete;
    CallNetSplit& operator=(const CallNetSplit&) = delete;
    const NetSplit* previous;
};
const NetSplit* call_net_split();
// ... and the activation arena the call's network runs in (D3d12PassthroughNetwork::arena): 1 for pass 1 of stacked passes
// under unidirectional frame reuse (its run in parts), 0 outside such a call
struct CallArena {
    explicit CallArena(uint32_t arena);
    ~CallArena();
    CallArena(const CallArena&) = delete;
    CallArena& operator=(const CallArena&) = delete;
    uint32_t previous;
};
uint32_t call_arena();
// The .asi's NR chain: the network a layer asked for (its Network key, nr::NetworkChoice) for this call on the calling
// thread; -1 (and outside such a call): [Network] Model. One the run cannot serve falls back to [Network] Model.
struct CallNetwork {
    explicit CallNetwork(int network);
    ~CallNetwork();
    CallNetwork(const CallNetwork&) = delete;
    CallNetwork& operator=(const CallNetwork&) = delete;
    int previous;
};
int call_network();
// A wilsjo2 layer's Passes (fast) Interleaved: the history this call's network reads (the pass's own output of last frame,
// made from the slots' increments; RGBA16F at the network's size) - a D3D12 resource (UNORDERED_ACCESS) or a Vulkan
// image (GENERAL); none outside such a call.
struct HistoryRef {
    void* d3d12 = nullptr; uint64_t vk_image = 0; uint32_t vk_format = 0, width = 0, height = 0;
    bool raw = false;        // the network plain (Intensity 1, no Style grade): the layer composes them
    bool external = false;   // Interleaved owns every frame's history for this feature
};
struct CallHistory {
    explicit CallHistory(const HistoryRef& h);
    ~CallHistory();
    CallHistory(const CallHistory&) = delete;
    CallHistory& operator=(const CallHistory&) = delete;
    HistoryRef previous;
};
const HistoryRef& call_history();
// The .asi's NR chain: the layer this call runs (its number), for NR Control's per-layer status; 0 outside one.
struct CallLayer {
    explicit CallLayer(int number);
    ~CallLayer();
    CallLayer(const CallLayer&) = delete;
    CallLayer& operator=(const CallLayer&) = delete;
    int previous;
};
int call_layer();
// OptiScaler's own judgement at its most recent encode (Passthrough was 0: a linear HDR frame), that encode's
// extent (the frame's) and how many encodes it has made; the model reads it for the frame it is handed right
// after. A model input smaller than the encode means OptiScaler's Model resolution or Peripheral compression made
// it smaller, which this route cannot carry: the answer comes back enlarged as it is.
struct Encode {
    uint64_t count = 0;
    bool hdr = false;
    uint32_t width = 0, height = 0;
};
Encode last_encode();
void note_encode(bool hdr, uint32_t width, uint32_t height);
// What OptiScaler's own encode used for the last frame (its DlssNrConstants, read without changing them, on every
// OptiScaler route): linear HDR or the frame passed through as it is (already tone mapped), and the white point it
// divided the linear frame by. For the menus' engine-data panel.
struct EncodeSeen {
    uint64_t count = 0;
    bool linear = false;
    float white_point = 0.f;
};
EncodeSeen encode_seen();
void note_encode_seen(bool linear, float white_point);
// The frame OptiScaler is running NR on (its DlssNrFrameInfo, read by the hook on DlssNr_Dx12::State::Run while
// that call is on this thread; the model's evaluate happens inside it), with what its MakeDlssNrPass saw of the
// game's DLSS evaluate just before (create flags, DLSS.Exposure.Scale). `known` is false outside such a call.
struct Frame {
    bool known = false;
    bool before_upscale = false;
    bool finished_picture = false;
    // The .asi's Present layers (RenoDX's Present hook point): the back buffer's encoding (1 SDR, 2 HDR10, 3 scRGB; 0 not
    // at Present) and the HDR diffuse white in nits.
    uint32_t present = 0;
    float present_white_nits = 203.0f;
    float pre_exposure = 1.0f;
    void* exposure = nullptr;          // the game's ID3D12Resource, borrowed for this evaluation
    // OptiScaler's Vulkan path: the game's exposure image (VkImage, its VkFormat and extent), in GENERAL.
    uint64_t vk_exposure = 0;
    uint32_t vk_exposure_format = 0, vk_exposure_width = 0, vk_exposure_height = 0;
    uint32_t exposure_state = 0;       // its D3D12_RESOURCE_STATES during the evaluation
    bool flags_known = false;          // MakeDlssNrPass ran for this frame
    uint32_t create_flags = 0;         // the game's NVSDK_NGX_DLSS_Feature_Flags
    float exposure_scale = 1.0f;
    // The game's DLSS evaluate as MakeDlssNrPass saw it: its render extent (DLSS.Render.Subrect.Dimensions, else
    // Width / Height) and the upscaler's output (OutWidth / OutHeight); 0 not given.
    uint32_t render_width = 0, render_height = 0, output_width = 0, output_height = 0;
    // (the .asi, a dynamic resolution) its own texture handed to the model is made for a range of sizes: the picture's extent in
    // it (from the origin); 0: the textures' own
    uint32_t picture_width = 0, picture_height = 0;
};
Frame current_frame();
// The frame OptiScaler's encode would have copied, when the hook skipped that encode (and so its resolve): the model
// then reads and writes this resource itself (in UNORDERED_ACCESS, OptiScaler's state for it between the two), and a
// frame NR does not run on stays as it is. Null outside such a run.
void set_direct(void* frame);
void* direct();
void begin_run(const Frame& f);
void end_run();
void note_pass(uint32_t create_flags, float exposure_scale, uint32_t render_width, uint32_t render_height,
               uint32_t output_width, uint32_t output_height);
}  // namespace renodx_route

}  // namespace nr::pe

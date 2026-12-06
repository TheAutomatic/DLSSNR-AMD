#include "nr_gpu_completion.hpp"
// The wilsjo2 style's per-frame flow on the .asi route: see nr_asi_wilsjo2.hpp. Section numbers are those of
// our specification of the style (not published). Where the forked OptiScaler as the 0.0.7 route ran it differs from the
// specification by one of our OptiScaler fixes (nr_pe_optifix.cpp), the fix is what is followed, and said so below.
#include "nr_asi_wilsjo2.hpp"

#include "nr_frame_pair.hpp"
#include "nr_pe_config.hpp"
#include "nr_pe_log.hpp"
#include "nr_pe_renodx_route.hpp"
#include "nr_pe_session.hpp"
#include "nr_vram_ledger.hpp"
#include "nr_wilsjo2_flow.hpp"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace nr::asi {
namespace {

using nr::pe::log;
namespace w2 = nr::wilsjo2;

// ---- our D3D12 surfaces ----------------------------------------------------------------------------------------
// Retired, not released at once: the GPU may still run a frame that uses them, in a command list the game has not
// even submitted yet. Released once 64 more runs went by AND 2 s passed (a run count alone goes by fast with several
// layers a frame, and a frame's lists are on the GPU within a few frames, far under 2 s).
nr::gpu::Uses gpu_uses;
struct Retired {
    nr::gpu::Uses uses;
    uint64_t at;
    ULONGLONG ms;
    ID3D12Resource* r;
};
std::vector<Retired> g_retired;
uint64_t g_clock = 0;
constexpr uint64_t kRetireRuns = 64;
constexpr ULONGLONG kRetireMs = 2000;

void retire(ID3D12Resource*& r) {
    if (r) g_retired.push_back({gpu_uses, g_clock + kRetireRuns, GetTickCount64() + kRetireMs, r});
    r = nullptr;
}

void tick() {
    gpu_uses.touch();
    ++g_clock;
    if (g_retired.empty()) return;
    const ULONGLONG now = GetTickCount64();
    g_retired.erase(std::remove_if(g_retired.begin(), g_retired.end(),
                                   [now](const Retired& e) {
                                       if (e.at > g_clock || e.ms > now || !e.uses.ready()) return false;
                                       e.r->Release();
                                       return true;
                                   }),
                    g_retired.end());
}

// Spec 4.8 table: default heap, one mip, UAV allowed, in the frame's format; UNORDERED_ACCESS between uses.
ID3D12Resource* make_surface(ID3D12Device* device, DXGI_FORMAT format, uint32_t w, uint32_t h) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w; d.Height = h; d.DepthOrArraySize = 1; d.MipLevels = 1;
    d.Format = format; d.SampleDesc.Count = 1;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ID3D12Resource* r = nullptr;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                               nullptr, IID_PPV_ARGS(&r))))
        return nullptr;
    nr::vram::track_d3d12(device, r, nr::vram::kWilsjo2);
    return r;
}

void transition(ID3D12GraphicsCommandList* cmd, ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    if (!r || from == to) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    cmd->ResourceBarrier(1, &b);
}

constexpr D3D12_RESOURCE_STATES kUav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
constexpr D3D12_RESOURCE_STATES kSrv = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

// The programs, one set for the process (made on the game's device at first use).
std::unique_ptr<w2::Stage> g_stage;
// The Stage could not be made (its programs, memory): tried again 5 s later rather than never (a passing shortage does
// not keep wilsjo2 off for the run); said once, and once when it comes back.
struct StageRetry {
    ULONGLONG failed_ms = 0;
    bool said = false;
    bool blocked() const { return failed_ms && GetTickCount64() - failed_ms < 5000; }
    void fail(const char* what) {
        failed_ms = GetTickCount64();
        if (!said) { said = true; log("[nr] wilsjo2 style unavailable: %s (tried again every 5 s)", what); }
    }
    void made() {
        if (failed_ms) log("[nr] wilsjo2 style available again");
        failed_ms = 0;
    }
};
StageRetry g_stage_retry;
// NR_TEST_STAGE_FAIL=<n> (tests): the first n Stages are not made (a passing failure, retried)
bool stage_fail_test() {
    static int left = [] { const char* e = std::getenv("NR_TEST_STAGE_FAIL"); return e ? std::atoi(e) : 0; }();
    if (left <= 0) return false;
    --left;
    return true;
}

w2::Image image_of(const nr::pe::Session::RawImage& r) {
    w2::Image i;
    i.image = r.image; i.format = r.format; i.width = r.width; i.height = r.height; i.layout = r.layout;
    return i;
}

// `noise`: the layer's NoiseEveryFrame (ours), for frames without motion vectors
nr::dlssnr::Controls6 controls_of(const w2::PassControls& pc, bool noise = false, uint32_t proxy_curve = 0, bool capture = true) {
    nr::dlssnr::Controls6 c;
    c.intensity = pc.intensity;
    c.style = int(pc.style);
    c.local_structure = pc.local_structure;
    c.local_tone = pc.local_tone;
    c.skin_structure = pc.skin_structure;
    c.use_auto_mask = pc.auto_mask ? 1 : 0;
    c.noise_every_frame = noise ? 1 : 0;
    c.proxy_curve = int(proxy_curve);
    c.model_capture_allowed = capture;
    return c;
}


}  // namespace

void wilsjo2_abandon_at_exit() { (void)g_stage.release(); }

// One OptiScaler feature's wilsjo2 state at one placement: the flow's (nr_wilsjo2_flow.hpp) and the passes' models
// (each pass its own feature, so its own history).
struct Wilsjo2Owner {
    bool capture_layer = false;
    bool at_present = false;   // wilsjo2_owner_at_present
    // FrameReuse on an SDR frame: the flow inside the model's session through this feature (run_in_session); else the
    // flow here (own_flow: its state is there to let go of when the other runs)
    nr::dlssnr::Feature* session = nullptr;
    uint32_t session_w = 0, session_h = 0;
    bool own_flow = false, reuse_hdr_said = false;
    w2::FlowState flow;
    std::vector<nr::dlssnr::Feature*> models;      // pass k's at [k]
    std::map<ID3D12Resource*, bool> colour;        // our surfaces: colour-family (else read as a single-channel image)
    // (a dynamic resolution) our surfaces made larger than the picture they hold: its size (FlowIo::resize)
    std::map<ID3D12Resource*, std::pair<uint32_t, uint32_t>> picture;
};

Wilsjo2Owner* wilsjo2_owner() { return new Wilsjo2Owner(); }
void wilsjo2_owner_at_present(Wilsjo2Owner& o) { o.at_present = true; }

namespace {
std::mutex g_spatial_lock;
std::map<int, w2::SpatialLayout> g_spatial_ran, g_spatial_present;   // layer row -> its last run with spatial compression
}  // namespace
void wilsjo2_note_spatial(int row, const w2::SpatialLayout& layout) {
    std::lock_guard<std::mutex> g(g_spatial_lock);
    g_spatial_ran[std::max(row, 1)] = layout;
}
void wilsjo2_present_spatial() {
    std::lock_guard<std::mutex> g(g_spatial_lock);
    g_spatial_present.swap(g_spatial_ran);
    g_spatial_ran.clear();
}
w2::SpatialLayout wilsjo2_spatial_layout(int row) {
    std::lock_guard<std::mutex> g(g_spatial_lock);
    const auto it = g_spatial_present.find(std::max(row, 1));
    return it == g_spatial_present.end() ? w2::SpatialLayout{} : it->second;
}
bool wilsjo2_spatial_running(int row) {
    std::lock_guard<std::mutex> g(g_spatial_lock);
    return g_spatial_present.count(std::max(row, 1)) != 0;
}

void wilsjo2_tick() { tick(); }

namespace {
// The flow's route on D3D12 (nr_wilsjo2_flow.hpp FlowIo): our surfaces are committed resources in UNORDERED_ACCESS
// between uses, read as NON_PIXEL_SHADER_RESOURCE; the game's guides read in NON_PIXEL_SHADER_RESOURCE and given back in
// their states; the stage's dispatches recorded into the game's list through the model's session (record_raw); the
// model through nr::dlssnr::evaluate_d3d12.
DXGI_FORMAT dxgi_of(w2::Fmt f, DXGI_FORMAT frame) {
    switch (f) {
        case w2::Fmt::kFrame: return frame;
        case w2::Fmt::kHalf: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case w2::Fmt::kR32F: return DXGI_FORMAT_R32_FLOAT;
        case w2::Fmt::kRG32F: return DXGI_FORMAT_R32G32_FLOAT;
        case w2::Fmt::kF32: return DXGI_FORMAT_R32G32B32A32_FLOAT;
        case w2::Fmt::kRG16F: return DXGI_FORMAT_R16G16_FLOAT;
        case w2::Fmt::kR16F: return DXGI_FORMAT_R16_FLOAT;
    }
    return frame;
}

class D3d12Io final : public w2::FlowIo {
public:
    D3d12Io(ID3D12GraphicsCommandList* cmd, ID3D12Device* device, Wilsjo2Owner& o, const Wilsjo2Frame* f,
            ID3D12Resource* target, bool before_upscale, uint32_t w, uint32_t h)
        : cmd_(cmd), device_(device), o_(o), f_(f), before_(before_upscale), w_(w), h_(h), target_(target) {
        if (target) { frame_ = target->GetDesc().Format; track(target, kUav, true); }
        if (f) {
            if (f->depth) track(f->depth, f->depth_state, false);
            if (f->motion && f->motion != f->depth) track(f->motion, f->motion_state, false);
            if (f->exposure && !states_.count(f->exposure)) track(f->exposure, f->exposure_state, false);
        }
    }
    w2::Surf make(w2::Fmt format, uint32_t w, uint32_t h, bool colour) override {
        ID3D12Resource* r = make_surface(device_, dxgi_of(format, frame_), w, h);
        if (!r) return {};
        o_.colour[r] = colour;
        return {r};
    }
    void retire(w2::Surf& s) override {
        auto* r = static_cast<ID3D12Resource*>(s.h);
        if (r) { o_.colour.erase(r); o_.picture.erase(r); states_.erase(r); }
        ::nr::asi::retire(r);
        s = {};
    }
    // (a dynamic resolution) our surfaces may be larger than their pictures
    bool sized() const override { return true; }
    void resize(w2::Surf s, uint32_t w, uint32_t h) override {
        auto* r = static_cast<ID3D12Resource*>(s.h);
        if (!r) return;
        const D3D12_RESOURCE_DESC d = r->GetDesc();
        if (uint64_t(w) < d.Width || h < d.Height) o_.picture[r] = {w, h};
        else o_.picture.erase(r);
    }
    void use(w2::Surf s, w2::Access a) override {
        auto* r = static_cast<ID3D12Resource*>(s.h);
        if (!r) return;
        auto& st = state(r);
        const D3D12_RESOURCE_STATES want = a == w2::Access::kRead ? kSrv : kUav;
        transition(cmd_, r, st.now, want);
        st.now = want;
    }
    bool record(const Recorder& fn) override {
        bool ok = false;
        nr::dlssnr::with_d3d12_session([&](nr::pe::Session& session) {
            session_ = &session;
            ok = session.record_raw(device_, cmd_, [&](VkCommandBuffer vk, const HostDevice& host,
                                                       const nr::pe::Session::RawLookup& lookup) {
                if (!g_stage) {   // the programs, on the game's device, at the first frame
                    try {
                        if (stage_fail_test()) throw std::runtime_error("NR_TEST_STAGE_FAIL");
                        g_stage = std::make_unique<w2::Stage>(host, std::string(nr::pe::module_folder()) +
                                                                        "\\dlssnr-amd\\shaders\\wilsjo2");
                        g_stage_retry.made();
                    } catch (const std::exception& x) {
                        g_stage_retry.fail(x.what());
                        return false;
                    }
                }
                const ImageOf image_of = [&](w2::Surf s) {
                    auto* r = static_cast<ID3D12Resource*>(s.h);
                    if (!r) return w2::Image{};
                    const auto& st = state(r);
                    w2::Image i = ::nr::asi::image_of(lookup(r, st.now, st.colour));
                    // (a dynamic resolution) a surface larger than its picture - ours, or the frame in the .asi's copy made
                    // for a range of sizes: the picture's size, the surface's as its extent
                    uint32_t pw = 0, ph = 0;
                    if (const auto p = o_.picture.find(r); p != o_.picture.end()) { pw = p->second.first; ph = p->second.second; }
                    else if (r == target_ && w_ && h_) { pw = w_; ph = h_; }
                    if (pw && ph && (i.width > pw || i.height > ph)) {
                        i.extent_w = i.width; i.extent_h = i.height; i.width = pw; i.height = ph;
                    }
                    return i;
                };
                return fn(vk, *g_stage, image_of);
            });
            if (g_stage) g_stage->end_recording();
            session_ = nullptr;
        });
        return ok;
    }
    bool has(w2::Mode mode) const override { return g_stage && g_stage->has(mode); }
    bool has_fast() const override { return !g_stage || g_stage->has_fast(); }
    bool has_il() const override { return !g_stage || g_stage->has_il(); }
    bool stage_made() const override { return g_stage != nullptr; }
    bool style_graded() const override {
        bool on = false;
        nr::dlssnr::with_d3d12_session([&](nr::pe::Session& s) { on = s.style_grade_active(); });
        return on;
    }
    bool style_grade_accelerated() const override {
        bool on = false;
        nr::dlssnr::with_d3d12_session([&](nr::pe::Session& s) { on = s.style_grade_accelerated(); });
        return on;
    }
    bool stage_failed() const override { return g_stage_retry.blocked(); }
    w2::PassReady pass(uint32_t k, const w2::PassControls& pc, uint32_t mw, uint32_t mh) override {
        if (k < o_.models.size() && o_.models[k]) return w2::PassReady::kReady;
        int rc = 0;
        nr::dlssnr::Feature* m = nr::dlssnr::create_d3d12(device_, cmd_, nullptr, mw, mh, int(pc.preset), 1, controls_of(pc), &rc);
        if (!m) {
            log("[nr] wilsjo2 style: pass %u's feature could not be made (0x%08X): %s", k + 1, unsigned(rc),
                nr::dlssnr::last_error());
            return w2::PassReady::kFailed;
        }
        if (o_.models.size() <= k) o_.models.resize(k + 1, nullptr);
        o_.models[k] = m;
        return w2::PassReady::kMade;
    }
    void release_passes(size_t from) override {
        for (size_t k = from; k < o_.models.size(); ++k)
            if (o_.models[k]) nr::dlssnr::release_d3d12(o_.models[k]);
        o_.models.resize(std::min(from, o_.models.size()));
    }
    int network(const w2::NetCall& c) override {
        namespace route = nr::pe::renodx_route;
        {   // (a dynamic resolution) its input larger than the picture (our surfaces made for a range of sizes): the picture's extent
            route::Frame rf = rf_;
            if (auto* in = static_cast<ID3D12Resource*>(c.input.h)) {
                const D3D12_RESOURCE_DESC d = in->GetDesc();
                if (uint64_t(c.width) < d.Width || c.height < d.Height) { rf.picture_width = c.width; rf.picture_height = c.height; }
            }
            route::begin_run(rf);
        }
        const auto rect = [](const w2::Rect& r) { nr::dlssnr::Rect o; o.x = r.x; o.y = r.y; o.width = r.width; o.height = r.height; return o; };
        route::HistoryRef hist;
        hist.d3d12 = c.history.h;   // (Interleaved: our resource, in UNORDERED_ACCESS)
        hist.raw = c.raw;
        route::CallHistory history(hist);
        const int result = nr::dlssnr::evaluate_d3d12(
            cmd_, o_.models[c.pass], nullptr, static_cast<ID3D12Resource*>(c.input.h), static_cast<ID3D12Resource*>(c.depth.h),
            static_cast<ID3D12Resource*>(c.motion.h), static_cast<ID3D12Resource*>(c.output.h), c.width, c.height,
            rect(c.depth_rect), rect(c.motion_rect), c.depth_inverted ? 1 : 0, c.reset ? 1 : 0,
            controls_of(c.controls, c.noise_every_frame, c.proxy_curve, c.last), c.mv_x, c.mv_y);
        route::end_run();
        return result == int(NVSDK_NGX_Result_Success) ? 0 : 1;
    }
    void passes_begin(const w2::FlowFacts& x) override {
        namespace route = nr::pe::renodx_route;
        style_.emplace(false);
        facts_.hdr = x.hdr; facts_.exposure = int(x.exposure); facts_.asked = x.asked; facts_.white = x.white;
        facts_.history = x.history; facts_.mode = x.mode; facts_.passes = x.passes;
        facts_.pre_history = x.pre_history; facts_.noise_every_frame = x.noise_every_frame;
        facts_.prep_outside = x.prep_outside; facts_.prep_missing = x.prep_missing;
        facts_.fast_passes = x.fast_passes; facts_.fast_fallback = x.fast_fallback; facts_.fast_fallback_spatial = x.fast_fallback_spatial; facts_.il_missing = x.il_missing;
        facts_.spatial_missing = x.spatial_missing;
        told_.emplace(&facts_);
        // the output NR Control shows: before the upscaler the upscaler's (the frame is the render's; "No upscaling" was
        // shown), else the frame
        route::note_pass(f_->flags, 1.0f, f_->depth_rect.width, f_->depth_rect.height, f_->out_w ? f_->out_w : w_,
                         f_->out_h ? f_->out_h : h_);
        rf_.before_upscale = before_;
        rf_.pre_exposure = f_->pre_exposure;
        rf_.exposure = f_->exposure;
        rf_.exposure_state = uint32_t(f_->exposure_state);
    }
    void passes_end() override { told_.reset(); style_.reset(); }
    void run_begin(VkCommandBuffer vk, const w2::Image& frame, bool hdr) override {
        session_->set_call_layer(nr::pe::renodx_route::call_layer());   // the run's whole time, for NR Control
        session_->outer_begin(vk);
        // F5 (nr_screenshot.hpp): the frame before this layer's NR, while a capture is armed
        // (a Present whose screenshot pairs the frame that frame reuse shows with its input takes the pair itself)
        if (!nr::frame_pair::Observation::current)
        o_.capture_layer = session_->capture_begin(vk, frame.image, frame.format, w_, h_, frame.layout, hdr ? 1 : 0,
                               o_.at_present ? "present" : before_ ? "nr-before-upscaler" : "nr-after-upscaler");
    }
    void run_end(VkCommandBuffer vk, const w2::Image& frame) override {
        session_->set_call_layer(nr::pe::renodx_route::call_layer());
        if (o_.capture_layer) { session_->capture_end(vk, frame.image, frame.layout); o_.capture_layer = false; }   // and after it
        session_->outer_end(vk);
    }
    void finish() override {
        for (auto& [r, st] : states_) { transition(cmd_, r, st.now, st.home); st.now = st.home; }
        if (o_.capture_layer) {
            nr::dlssnr::with_d3d12_session([](nr::pe::Session& s) { s.capture_abort(); });
            o_.capture_layer = false;
        }
    }
    void say(const char* text) override { log("[nr] wilsjo2 style: %s", text); }
    void spatial_ran(const w2::SpatialLayout& layout) override { wilsjo2_note_spatial(nr::pe::renodx_route::call_layer(), layout); }
    DXGI_FORMAT frame_format() const { return frame_; }

private:
    struct State { D3D12_RESOURCE_STATES now, home; bool colour; };
    void track(ID3D12Resource* r, D3D12_RESOURCE_STATES s, bool colour) { states_[r] = State{s, s, colour}; }
    State& state(ID3D12Resource* r) {
        auto it = states_.find(r);
        if (it == states_.end()) {   // one of ours: made in UNORDERED_ACCESS, kept there between runs
            const auto c = o_.colour.find(r);
            it = states_.emplace(r, State{kUav, kUav, c == o_.colour.end() || c->second}).first;
        }
        return it->second;
    }
    ID3D12GraphicsCommandList* cmd_;
    ID3D12Device* device_;
    Wilsjo2Owner& o_;
    const Wilsjo2Frame* f_;
    bool before_;
    uint32_t w_, h_;
    ID3D12Resource* target_ = nullptr;   // the frame (its texture may be larger: the .asi's copy made for a range of sizes)
    DXGI_FORMAT frame_ = DXGI_FORMAT_UNKNOWN;
    std::map<ID3D12Resource*, State> states_;
    nr::pe::Session* session_ = nullptr;
    std::optional<nr::pe::renodx_route::CallStyle> style_;
    nr::pe::renodx_route::Wilsjo2Facts facts_;
    std::optional<nr::pe::renodx_route::CallWilsjo2> told_;
    nr::pe::renodx_route::Frame rf_;
public:
};

// FrameReuse on an SDR frame: the layer's flow inside the model's session, frame reuse around it (nr_pe_session.cpp
// record_wilsjo2; the route marker renodx_route::CallW2Present), through the owner's own NR feature at the frame's extent.
// The owner's flow here (its surfaces, its passes' features) goes first: one of the two runs the layer at a time.
bool run_in_session(ID3D12GraphicsCommandList* cmd, ID3D12Device* device, Wilsjo2Owner& o, const Wilsjo2Frame& f,
                    const w2::Settings& s, ID3D12Resource* target, uint32_t w, uint32_t h, bool before_upscale) {
    namespace route = nr::pe::renodx_route;
    if (!target || !f.motion || !device) return false;   // (as the flow here: both guides, or no run)
    if (o.own_flow) {   // (its sizes too: a later run of the flow here allocates afresh)
        D3d12Io io(nullptr, nullptr, o, nullptr, nullptr, false, 0, 0);
        w2::flow_release(io, o.flow);
        o.flow = w2::FlowState{};
        o.own_flow = false;
    }
    // (its NR feature kept across sizes: each evaluate carries its own - a dynamic resolution keeps the layer's state)
    if (o.session) { o.session_w = w; o.session_h = h; }
    if (!o.session) {
        int rc = 0;
        o.session = nr::dlssnr::create_d3d12(device, cmd, nullptr, w, h, 0, 1, nr::dlssnr::Controls6{}, &rc);
        if (!o.session) {
            log("[nr] wilsjo2 style: the frame reuse's NR feature could not be made (0x%08X): %s", unsigned(rc),
                nr::dlssnr::last_error());
            return false;
        }
        o.session_w = w; o.session_h = h;
    }
    route::W2Present wp;
    wp.settings = &s; wp.hdr = f.hdr;
    wp.at_present = o.at_present; wp.before_upscale = before_upscale; wp.pre_exposure = f.pre_exposure;
    wp.exposure = f.exposure; wp.exposure_state = uint32_t(f.exposure_state);   // (as the flow here reads it)
    route::CallW2Present present(&wp);
    route::CallStyle style(false);
    // what the flow here tells the route of its frame (D3d12Io::passes_begin / network)
    route::note_pass(f.flags, 1.0f, f.depth_rect.width, f.depth_rect.height, f.out_w ? f.out_w : w, f.out_h ? f.out_h : h);
    route::Frame rf;
    rf.before_upscale = before_upscale;
    rf.pre_exposure = f.pre_exposure;
    {   // (a dynamic resolution) the .asi's copy made for a range of sizes: the picture's extent in it
        const D3D12_RESOURCE_DESC td = target->GetDesc();
        if (uint64_t(w) < td.Width || h < td.Height) { rf.picture_width = w; rf.picture_height = h; }
    }
    route::begin_run(rf);
    // the guides in the state the model reads them in (as the .asi's RenoDX layers hand them)
    transition(cmd, f.depth, f.depth_state, kSrv);
    if (f.motion != f.depth) transition(cmd, f.motion, f.motion_state, kSrv);
    const auto sane = [](float v) { return std::isfinite(v) && v != 0.0f ? v : 1.0f; };   // (as the flow reads it)
    nr::dlssnr::evaluate_d3d12(cmd, o.session, nullptr, target, f.depth, f.motion, target, w, h, f.depth_rect, f.motion_rect,
                               (f.flags & (1u << 3)) ? 1 : 0, f.reset ? 1 : 0, nr::dlssnr::Controls6{}, sane(f.mv_x),
                               sane(f.mv_y));
    cmd = nr::pe::present_tail(cmd);   // (its network in the Present host's parts: the guides go back in the last one)
    if (f.motion != f.depth) transition(cmd, f.motion, kSrv, f.motion_state);
    transition(cmd, f.depth, kSrv, f.depth_state);
    route::end_run();
    if (wp.ran)   // peripheral compression's outlines in NR Control, as the flow here notes them (spatial_ran)
        nr::dlssnr::with_d3d12_session([&](nr::pe::Session& session) {
            if (session.spatial_active()) wilsjo2_note_spatial(route::call_layer(), session.spatial_layout());
        });
    return wp.ran;
}
// A frame of display codes (frame reuse's rules are in them): the Present's resolved SDR (the caller's `hdr` false), else
// an 8 / 10-bit UNORM frame - a float frame at the upscaler is scene light (as a RenoDX layer's frame_units: mode 1)
bool float_frame(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_TYPELESS: case DXGI_FORMAT_R32G32B32_FLOAT: case DXGI_FORMAT_R32G32B32_TYPELESS:
        case DXGI_FORMAT_R11G11B10_FLOAT:
        case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
            return true;
        default:
            return false;
    }
}
// Tests (gates only): NR_TEST_W2_SESSION=1 runs every SDR frame's flow inside the session, frame reuse on or off - the
// session's flow byte-compared with the flow here
bool test_session() {
    static const bool on = [] { const char* e = std::getenv("NR_TEST_W2_SESSION"); return e && (e[0] == '1' || e[0] == '2'); }();
    return on;
}
bool test_session_any() {   // (NR_TEST_W2_SESSION=2: every frame, float frames too - gates only)
    static const bool on = [] { const char* e = std::getenv("NR_TEST_W2_SESSION"); return e && e[0] == '2'; }();
    return on;
}
}  // namespace

void wilsjo2_release(Wilsjo2Owner* o) {
    if (!o) return;
    D3d12Io io(nullptr, nullptr, *o, nullptr, nullptr, false, 0, 0);
    w2::flow_release(io, o->flow);
    if (o->session) nr::dlssnr::release_d3d12(o->session);
    delete o;
}

w2::Settings wilsjo2_settings(const nr::pe::LayerConfig& layer) {
    w2::Settings s;
    for (const auto& [key, value] : layer.keys) {
        std::string k = key;
        for (char& c : k) c = char(std::tolower(static_cast<unsigned char>(c)));
        if (k == "runbeforesr") continue;   // the layer's Placement says it
        if (!w2::parse_key(s, key, value)) {
            static std::set<std::string> said;
            if (said.insert(key).second)
                log("[nr] wilsjo2 processing: dlssnr-amd.ini [Layer%d] %s = %s not understood", layer.number, key.c_str(),
                    value.c_str());
        }
    }
    s.run_before_sr = layer.placement == nr::pe::Placement::kBefore;
    return s;
}

bool wilsjo2_run(ID3D12GraphicsCommandList* cmd, ID3D12Device* device, Wilsjo2Owner& o, const Wilsjo2Frame& f_in,
                 const w2::Settings& s, ID3D12Resource* target, uint32_t w, uint32_t h, bool before_upscale) {
    // the image processed decides HDR (4.4: IsHDR and its format) - before the upscaler the colour, after it the output
    Wilsjo2Frame processed = f_in;
    processed.hdr = before_upscale ? f_in.hdr_before : f_in.hdr;
    const Wilsjo2Frame& f = processed;
    gpu_uses.touch();
    o.capture_layer = false;
    // (IsHDR on a non-float frame is not HDR: the project's rule, wilsjo2_frame / RenoDX's encode)
    const bool sdr = !f.hdr && target && (o.at_present || !float_frame(target->GetDesc().Format));
    if ((s.frame_reuse || (nr::frame_pair::PresentAge::active && nr::frame_pair::PresentAge::active->gathering()) || (test_session() && (sdr || test_session_any())))) return run_in_session(cmd, device, o, f, s, target, w, h, before_upscale);
    if (o.session) { nr::dlssnr::release_d3d12(o.session); o.session = nullptr; }
    // this Present's frames on time (a frame reuse of this layer's that delayed them is not running now)
    if (o.at_present) nr::pe::Session::note_frames_delayed(0);
    if (!target || !f.depth || !f.motion) return false;
    D3d12Io io(cmd, device, o, &f, target, before_upscale, w, h);
    o.own_flow = true;
    w2::FlowFrame ff;
    ff.target = {target};
    ff.width = w; ff.height = h;
    {   // (a dynamic resolution) the most the frame may be: its texture's allocation (the .asi's copy made for a range of sizes)
        const D3D12_RESOURCE_DESC td = target->GetDesc();
        ff.cap_w = uint32_t(td.Width); ff.cap_h = td.Height;
    }
    const DXGI_FORMAT format = io.frame_format();
    switch (format) {
        case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R16G16B16A16_UNORM:
            ff.unorm = true;
            break;
        default:
            break;
    }
    ff.direct_ok = true;   // D3D12: the frame is a UAV the stage reads and writes at its extent
    ff.depth = {f.depth};
    ff.motion = {f.motion};
    {
        const D3D12_RESOURCE_DESC dd = f.depth->GetDesc(), md = f.motion->GetDesc();
        char g[192];
        std::snprintf(g, sizeof g, "%u:%llux%u:%u:%llux%u:%u,%u,%u,%u:%u,%u,%u,%u", unsigned(dd.Format),
                      (unsigned long long)dd.Width, dd.Height, unsigned(md.Format), (unsigned long long)md.Width, md.Height,
                      f.depth_rect.x, f.depth_rect.y, f.depth_rect.width, f.depth_rect.height, f.motion_rect.x,
                      f.motion_rect.y, f.motion_rect.width, f.motion_rect.height);
        ff.guide_signature = g;
    }
    ff.depth_rect = {f.depth_rect.x, f.depth_rect.y, f.depth_rect.width, f.depth_rect.height};
    ff.motion_rect = {f.motion_rect.x, f.motion_rect.y, f.motion_rect.width, f.motion_rect.height};
    if (f.exposure) {
        ff.exposure = {f.exposure};
        const D3D12_RESOURCE_DESC ed = f.exposure->GetDesc();
        // Any size, as the fork binds it: the programs read its texel (0, 0) only (DL:TB's is 2 x 1, R32_TYPELESS,
        // read as float by the lookup). A 2-D single-sample texture is what a sampler2D can be bound to.
        ff.exposure_valid = ed.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && ed.SampleDesc.Count == 1 &&
                            ed.DepthOrArraySize == 1;
    }
    ff.flags = f.flags;
    ff.hdr = f.hdr;
    ff.reset = f.reset;
    ff.pre_exposure = f.pre_exposure;
    ff.mv_x = f.mv_x; ff.mv_y = f.mv_y;
    ff.preprocess = nr::dlssnr::preprocess_settings();
    ff.before_upscale = before_upscale;
    ff.at_present = o.at_present;
    return w2::flow_run(io, o.flow, ff, s, uint64_t(format));
}

bool wilsjo2_convert(ID3D12GraphicsCommandList* cmd, ID3D12Device* device, ID3D12Resource* source,
                     ID3D12Resource* original, ID3D12Resource* target, uint32_t w, uint32_t h, bool to_linear) {
    if (g_stage_retry.blocked()) return false;
    bool recorded = false;
    nr::dlssnr::with_d3d12_session([&](nr::pe::Session& session) {
        recorded = session.record_raw(device, cmd, [&](VkCommandBuffer vk, const HostDevice& host,
                                                       const nr::pe::Session::RawLookup& lookup) {
            if (!g_stage) {
                try {
                    if (stage_fail_test()) throw std::runtime_error("NR_TEST_STAGE_FAIL");
                    g_stage = std::make_unique<w2::Stage>(host, std::string(nr::pe::module_folder()) +
                                                                    "\\dlssnr-amd\\shaders\\wilsjo2");
                    g_stage_retry.made();
                } catch (const std::exception& x) {
                    g_stage_retry.fail(x.what());
                    return false;
                }
            }
            w2::Dispatch d;
            d.t0 = image_of(lookup(source, kSrv, true));
            if (!to_linear) d.t2 = image_of(lookup(original, kSrv, true));
            d.u0 = image_of(lookup(target, kUav, true));
            if (!d.t0.format || !d.u0.format || (!to_linear && !d.t2.format)) return false;
            d.constants.mode = to_linear ? w2::kFinishedToLinear : w2::kFinishedToPq;
            d.constants.width = w;
            d.constants.height = h;
            if (!g_stage->has(w2::Mode(d.constants.mode))) return false;   // the conversion's program missing
            g_stage->record(vk, d);
            return true;
        });
        if (g_stage) g_stage->end_recording();
    });
    return recorded;
}

bool hudfix_d3d12(ID3D12GraphicsCommandList* cmd, ID3D12Device* device, const HudFixD3D12& r, uint32_t w, uint32_t h,
                  uint32_t source, bool show_mask) {
    if (g_stage_retry.blocked()) return false;
    bool recorded = false;
    nr::dlssnr::with_d3d12_session([&](nr::pe::Session& session) {
        recorded = session.record_raw(device, cmd, [&](VkCommandBuffer vk, const HostDevice& host,
                                                       const nr::pe::Session::RawLookup& lookup) {
            if (!g_stage) {
                try {
                    if (stage_fail_test()) throw std::runtime_error("NR_TEST_STAGE_FAIL");
                    g_stage = std::make_unique<w2::Stage>(host, std::string(nr::pe::module_folder()) +
                                                                    "\\dlssnr-amd\\shaders\\wilsjo2");
                    g_stage_retry.made();
                } catch (const std::exception& x) {
                    g_stage_retry.fail(x.what());
                    return false;
                }
            }
            const w2::Image back = image_of(lookup(r.back, kUav, true)), frame = image_of(lookup(r.frame, kUav, true)),
                            stats = image_of(lookup(r.stats, kUav, true));
            const w2::Image alpha = r.alpha ? image_of(lookup(r.alpha, kUav, true)) : back;
            const w2::Image ref = r.hudless ? image_of(lookup(r.hudless, kUav, true)) : back;
            if (!back.format || !frame.format || !alpha.format || !stats.format || !ref.format) return false;
            const auto run = [&](uint32_t mode, const w2::Image& t0, const w2::Image* t1, const w2::Image* t2,
                                 const w2::Image* t3, const w2::Image& u0, uint32_t width, uint32_t height) {
                w2::Dispatch d;
                d.t0 = t0;
                if (t1) d.t1 = *t1;
                if (t2) d.t2 = *t2;
                if (t3) d.t3 = *t3;
                d.u0 = u0;
                d.u1 = stats;
                d.constants = w2::hudfix_constants(mode, width, height, source, show_mask);
                g_stage->record(vk, d);
            };
            try {
                run(w2::kHudClear, back, nullptr, nullptr, nullptr, frame, 1, 1);
                if (source == 2 || source == 5) run(w2::kHudCount, back, &ref, nullptr, nullptr, frame, w, h);
                run(w2::kHudCompose, back, &ref, &frame, &alpha, frame, w, h);
            } catch (const std::exception& x) {
                log("[nr] HUD FIX: %s", x.what());
                return false;
            }
            return true;
        });
        if (g_stage) g_stage->end_recording();
    });
    return recorded;
}

bool hudfix_select_d3d12(ID3D12GraphicsCommandList* cmd, ID3D12Device* device, ID3D12Resource* frame,
                         ID3D12Resource* hudless, ID3D12Resource* stats, ID3D12Resource* out, uint32_t w, uint32_t h) {
    if (g_stage_retry.blocked()) return false;
    bool recorded = false;
    nr::dlssnr::with_d3d12_session([&](nr::pe::Session& session) {
        recorded = session.record_raw(device, cmd, [&](VkCommandBuffer vk, const HostDevice& host,
                                                       const nr::pe::Session::RawLookup& lookup) {
            if (!g_stage) {
                try {
                    if (stage_fail_test()) throw std::runtime_error("NR_TEST_STAGE_FAIL");
                    g_stage = std::make_unique<w2::Stage>(host, std::string(nr::pe::module_folder()) +
                                                                    "\\dlssnr-amd\\shaders\\wilsjo2");
                    g_stage_retry.made();
                } catch (const std::exception& x) {
                    g_stage_retry.fail(x.what());
                    return false;
                }
            }
            const w2::Image f = image_of(lookup(frame, kUav, true)), hl = image_of(lookup(hudless, kUav, true)),
                            st = image_of(lookup(stats, kUav, true)), o = image_of(lookup(out, kUav, true));
            if (!f.format || !hl.format || !st.format || !o.format) return false;
            const auto run = [&](uint32_t mode, uint32_t source, const w2::Image* t1, const w2::Image& u0, uint32_t width,
                                 uint32_t height) {
                w2::Dispatch d;
                d.t0 = f;
                if (t1) d.t1 = *t1;
                d.u0 = u0;
                d.u1 = st;
                d.constants = w2::hudfix_constants(mode, width, height, source, false);
                g_stage->record(vk, d);
            };
            try {
                run(w2::kHudClear, 2, nullptr, o, 1, 1);
                run(w2::kHudCount, 2, &hl, o, w, h);
                run(w2::kHudCompose, 6, &hl, o, w, h);
            } catch (const std::exception& x) {
                log("[nr] HUD FIX: %s", x.what());
                return false;
            }
            return true;
        });
        if (g_stage) g_stage->end_recording();
    });
    return recorded;
}

bool wilsjo2_fg_delta(ID3D12GraphicsCommandList* cmd, ID3D12Device* device, ID3D12Resource* hudless, ID3D12Resource* before,
                      ID3D12Resource* after, ID3D12Resource* zero, ID3D12Resource* stats, ID3D12Resource* out, uint32_t w,
                      uint32_t h) {
    if (g_stage_retry.blocked()) return false;
    bool recorded = false;
    nr::dlssnr::with_d3d12_session([&](nr::pe::Session& session) {
        recorded = session.record_raw(device, cmd, [&](VkCommandBuffer vk, const HostDevice& host,
                                                       const nr::pe::Session::RawLookup& lookup) {
            if (!g_stage) {
                try {
                    if (stage_fail_test()) throw std::runtime_error("NR_TEST_STAGE_FAIL");
                    g_stage = std::make_unique<w2::Stage>(host, std::string(nr::pe::module_folder()) +
                                                                    "\\dlssnr-amd\\shaders\\wilsjo2");
                    g_stage_retry.made();
                } catch (const std::exception& x) {
                    g_stage_retry.fail(x.what());
                    return false;
                }
            }
            w2::Dispatch d;
            d.t0 = image_of(lookup(hudless, kUav, true));   // Back: the HUD-less frame
            d.t1 = image_of(lookup(before, kUav, true));    // Hudless: the frame before the layers
            d.t2 = image_of(lookup(after, kUav, true));     // Enhanced: the frame after them
            d.t3 = image_of(lookup(zero, kUav, true));      // a = 0
            d.u0 = image_of(lookup(out, kUav, true));
            d.u1 = image_of(lookup(stats, kUav, true));
            if (!d.t0.format || !d.t1.format || !d.t2.format || !d.t3.format || !d.u0.format || !d.u1.format) return false;
            d.constants = w2::hudfix_constants(w2::kHudCompose, w, h, 0u, false);   // HudMode 0: a = t3.r
            try {
                g_stage->record(vk, d);
            } catch (const std::exception& x) {
                log("[nr] frame generation's HUD-less frame: %s", x.what());
                return false;
            }
            return true;
        });
        if (g_stage) g_stage->end_recording();
    });
    return recorded;
}

bool wilsjo2_inspect(ID3D12GraphicsCommandList* cmd, ID3D12Device* device, ID3D12Resource* before, ID3D12Resource* after,
                     ID3D12Resource* target, uint32_t w, uint32_t h, uint32_t compare, float split, float zoom, bool swap,
                     bool apply_model) {
    if (g_stage_retry.blocked()) return false;
    bool recorded = false;
    nr::dlssnr::with_d3d12_session([&](nr::pe::Session& session) {
        recorded = session.record_raw(device, cmd, [&](VkCommandBuffer vk, const HostDevice& host,
                                                       const nr::pe::Session::RawLookup& lookup) {
            if (!g_stage) {
                try {
                    if (stage_fail_test()) throw std::runtime_error("NR_TEST_STAGE_FAIL");
                    g_stage = std::make_unique<w2::Stage>(host, std::string(nr::pe::module_folder()) +
                                                                    "\\dlssnr-amd\\shaders\\wilsjo2");
                    g_stage_retry.made();
                } catch (const std::exception& x) {
                    g_stage_retry.fail(x.what());
                    return false;
                }
            }
            w2::Dispatch d;
            d.t0 = image_of(lookup(before, kSrv, true));
            d.t1 = image_of(lookup(after, kSrv, true));
            d.u0 = image_of(lookup(target, kUav, true));
            if (!d.t0.format || !d.t1.format || !d.u0.format) return false;
            for (w2::Image* i : {&d.t0, &d.t1})   // (a dynamic resolution: the region of a larger copy - Stage::record says so)
                if (i->width > w || i->height > h) { i->extent_w = i->width; i->extent_h = i->height; i->width = w; i->height = h; }
            d.constants.mode = w2::kInspect;
            d.constants.width = w;
            d.constants.height = h;
            d.constants.compare_mode = compare;
            d.constants.compare_split = split;
            d.constants.compare_zoom = zoom;
            d.constants.compare_swap = swap ? 1u : 0u;
            d.constants.apply_model = apply_model ? 1u : 0u;
            try {
                g_stage->record(vk, d);
            } catch (const std::exception& x) {
                log("[nr] NR comparison: %s", x.what());
                return false;
            }
            return true;
        });
        if (g_stage) g_stage->end_recording();
    });
    return recorded;
}

}  // namespace nr::asi

// The fallback as a ReShade add-on, in DLSS5-Feeder's shape.
//
// For a game with no upscaler we can intercept there is no engine data, and the
// Present-time fallback had to estimate motion from the finished frame - which
// flickers wherever the picture is flat. DLSS5-Feeder solved the same problem
// for NVIDIA's runtime by not estimating at all: its companion effect,
// DLSS5_Feed.fx (MIT), reads a community motion-vector shader's output
// (qUINT, VORT, Launchpad, LumeniteFX), validates every vector against the
// previous frame, and hands over DLSS5_MV (pixels, prev = uv + mv),
// DLSS5_Depth (raw hardware depth) and DLSS5_Mask. All of that is ReShade
// effects and years of community tuning; none of it needs to be ours.
//
// So this add-on is Feeder's ReShade half with its NGX half replaced by our
// Session: on `reshade_render_technique` for DLSS5_Feed it takes the back
// buffer, the two guide textures and the depth orientation, and runs the
// network on the game's own device through the same DXVK / vkd3d-proton
// interop the standalone module uses. D3D10, D3D11 and D3D12 here, and Vulkan when
// ReShade is loaded as a Vulkan layer - which under Proton is also how a
// D3D9 game is reached, since its d3d9.dll is DXVK and ReShade then sees
// Vulkan rather than the SM3-only D3D9 backend. ReShade provides the events,
// the textures and the overlay, and it already runs under Proton.
//
// Layout: this file sits next to ReShade's own DLL in the game directory, with
// build/ and artifacts/ beside it, exactly like the standalone module. dlssnr-amd.ini
// is shared with it.
#include "nr_path_win.hpp"
#include "nr_pe_bridge.hpp"
#include "nr_screenshot.hpp"
#include "nr_gpu_completion.hpp"
#include "nr_pe_config.hpp"
#include "nr_wilsjo2.hpp"
#include "nr_control_ui.hpp"
#include "nr_ini_edit.hpp"
#include "nr_reshade_layer_keys.hpp"
#include "nr_pe_interop.hpp"
#ifndef NR_BUILD_STAMP
#define NR_BUILD_STAMP "unknown"
#endif
#include "nr_pe_crash.hpp"
#include "nr_pe_log.hpp"
#include "nr_frame_latency.hpp"
#include "nr_pe_watchdog.hpp"
#include "nr_pe_session.hpp"
#include "nr_hud_capture.hpp"
#include "nr_frame_reuse_policy.hpp"
#include "nr_ffx_pacing.hpp"
#include "nr_frame_pair.hpp"
#include "nr_engine_panel.hpp"
#include "nr_pe_vkdevice.hpp"
#include "nr_vram_ledger.hpp"
#include "nr_pe_events.hpp"

#include <MinHook.h>
#include <d3dcommon.h>
#include <dxgi1_6.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <condition_variable>
#include <deque>
#include <thread>
#include <tlhelp32.h>

// ReShade's overlay draws through its own ImGui function table; the header
// must see imgui.h first, with the texture id type ReShade expects.
#define ImTextureID ImU64
#include <imgui.h>
#include <reshade.hpp>
// NR Control's pages (nr_control_pages.hpp) through ReShade's MSVC-built ImGui table: its ImVec2 returns the MSVC way
#define NR_IMGUI_MSVC_TABLE 1
#include "nr_control_pages.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <map>
#include <set>
#include <memory>
#include <optional>
#include <type_traits>
#include <unordered_map>
#include <mutex>
#include <shared_mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

extern "C" __declspec(dllexport) const char* NAME = "DLSS 5 NR on AMD";
extern "C" __declspec(dllexport) const char* DESCRIPTION =
    "Runs the DLSS 5 neural-rendering network on AMD, on this frame, using the motion vectors "
    "DLSS5_Feed.fx produces from a community motion-vector shader. Enable a provider (VORT, "
    "qUINT, ...) above DLSS5_Feed in the effect list. Settings: dlssnr-amd.ini next to this add-on.";

// The generated thunks' loader (windows/build/build_package.sh): nothing pulls
// Vulkan in until a game has its own graphics stack up.
extern "C" void nr_vk_load(void);
extern "C" const char* nr_vk_source;
extern "C" int nr_vk_missing;
extern "C" const char* nr_vk_first_missing;
extern "C" void nr_vk_use_loader(int);
extern "C" void* nr_vk_p_vkGetDeviceQueue;
extern "C" void* nr_vk_p_vkGetPhysicalDeviceQueueFamilyProperties;
extern "C" void* nr_vk_p_vkCmdClearColorImage;
extern "C" int nr_vk_device_direct(void* device, int on);   // the driver's device functions while a device goes

// Calling a ReShade method that returns a struct, the way MSVC expects it.
//
// ReShade is built with MSVC and this add-on with mingw, and the two disagree
// on exactly one thing that matters here: how a member function returns a
// struct by value. On x86, MSVC always returns it through a hidden pointer
// passed as the first stack argument, with `this` in ECX and the callee
// popping the pointer with the arguments (`ret 0xc` for two arguments) - read
// out of ReShade32.dll 6.8.0 at find_technique, which is where Tomb Raider
// 2013 died. mingw returns an 8-byte struct in EDX:EAX, and for a larger one
// puts the hidden pointer in ECX and `this` on the stack. Neither matches, and
// no compiler flag makes them match (-fpcc-struct-return keeps ECX for the
// pointer). On x64 MSVC returns *every* struct from a member function through
// the hidden pointer, however small (`this` in RCX, pointer in RDX, the same
// as a free function taking (this, pointer, ...)); mingw returns an 8-byte one
// in RAX. An earlier version of this comment said the small case agreed on
// x64: it does not. ReShade64.dll 6.8.0's find_technique ends in
// `mov %rax,(%r15)` with r15 = RDX, and FFXIV (DX11 over DXVK, the first
// 64-bit game on this route) died there writing the handle over
// "DLSS5_Feed.fx" - the Tomb Raider fault again, on the other target.
//
// So the call is made explicitly: the vtable slot comes from the member
// function pointer (Itanium ABI: odd `ptr` = 1 + byte offset into the vtable,
// which is what mingw's g++ uses on every target), and the slot is invoked as
// a plain function `Ret* (this, Ret* out, args...)` in the convention that
// puts `this` first and the hidden pointer second - __thiscall on x86, the
// default on x64. Every struct-returning ReShade call in this file goes
// through here; a pointer-, integer- or void-returning one needs nothing.
namespace rs {
#if defined(__i386__)
#define RS_CALL __thiscall
#else
#define RS_CALL
#endif
template <class PMF> size_t slot(PMF pmf) {
    union { PMF p; struct { uintptr_t ptr; ptrdiff_t adj; } r; } u;
    u.p = pmf;
    if (!(u.r.ptr & 1u) || u.r.adj != 0) {
        nr::pe::log("[nr] FATAL: a ReShade method is not a plain virtual (ptr %p adj %ld)",
                    reinterpret_cast<void*>(u.r.ptr), long(u.r.adj));
        std::abort();
    }
    return (u.r.ptr - 1u) / sizeof(void*);
}
template <class Ret, class C, class... A, class... B>
Ret call(C* self, Ret (C::*pmf)(A...), B&&... b) {
    static_assert(std::is_class_v<Ret>, "only struct returns go through rs::call (an enum comes back in EAX/RAX)");
    using Fn = Ret* (RS_CALL*)(C*, Ret*, A...);
    const auto fn = reinterpret_cast<Fn>((*reinterpret_cast<void* const* const*>(self))[slot(pmf)]);
    Ret out{};
    fn(self, &out, static_cast<A>(b)...);
    return out;
}
template <class Ret, class C, class... A, class... B>
Ret call(const C* self, Ret (C::*pmf)(A...) const, B&&... b) {
    static_assert(std::is_class_v<Ret>, "only struct returns go through rs::call (an enum comes back in EAX/RAX)");
    using Fn = Ret* (RS_CALL*)(const C*, Ret*, A...);
    const auto fn = reinterpret_cast<Fn>((*reinterpret_cast<void* const* const*>(self))[slot(pmf)]);
    Ret out{};
    fn(self, &out, static_cast<A>(b)...);
    return out;
}
}  // namespace rs

namespace {

using namespace reshade::api;
using nr::lang::tr;
using nr::lang::tr_text;

// NR's own resources made through reshade::api (the frame copies: HUD FIX's, the PQ conversion's, the motion copies,
// Inspect's), in NR Control's video memory (nr_vram_ledger.hpp, "Frame copies"): D3D12 by its allocation size, D3D11 /
// D3D10 by their texels, counted out when the API destroys them; on the other APIs by their texels until unmake_resource.
bool make_resource(device* dev, const resource_desc& d, const subresource_data* init, resource_usage state, resource* out) {
    if (!dev->create_resource(d, init, state, out)) return false;
    switch (dev->get_api()) {
        case device_api::d3d12:
            nr::vram::track_d3d12(reinterpret_cast<ID3D12Device*>(dev->get_native()), reinterpret_cast<ID3D12Resource*>(out->handle),
                                  nr::vram::kCopies);
            break;
        case device_api::d3d11: nr::vram::track_d3d11(reinterpret_cast<ID3D11Resource*>(out->handle), nr::vram::kCopies); break;
        case device_api::d3d10: nr::vram::track_d3d10(reinterpret_cast<ID3D10Resource*>(out->handle), nr::vram::kCopies); break;
        default:
            if (d.heap == memory_heap::gpu_only)
                nr::vram::add_external(out->handle, d.type == resource_type::buffer ? d.buffer.size
                                       : uint64_t(format_slice_pitch(d.texture.format, format_row_pitch(d.texture.format, d.texture.width),
                                                                     d.texture.height)) * d.texture.depth_or_layers,
                                       nr::vram::kCopies);
            break;
    }
    return true;
}
void unmake_resource(device* dev, resource r) {
    nr::vram::forget_external(r.handle);
    dev->destroy_resource(r);
}
using nr::pe::log;

constexpr const char* kEffect = "DLSS5_Feed.fx";
constexpr const char* kTechnique = "DLSS5_Feed";

std::mutex lock;
std::unique_ptr<nr::pe::Session> session{};
// The device the session runs on (feed's; null: made by the Vulkan self-test). A game may make and destroy other devices
// meanwhile (Resident Evil Requiem makes a D3D11 one beside its D3D12 one): their destruction is not the session's.
device* session_device{};
nr::pe::Config config{};
std::string config_path;
nr::pe::PreprocessSwitch prep_switch;   // [Preprocess] Enabled and its hotkey
bool vk_loaded = false;
std::string startup_why;

// [RenoDX] Enabled as it was when the add-on loaded: the option is switched by restarting the game (its other
// keys follow the file while the game runs).
bool renodx_on = false;

// The one runtime we feed. A game usually has one; a second one (a proxy
// swapchain, a second window) is ignored until the first goes away.
effect_runtime* bound{};
effect_technique technique{};
effect_texture_variable mv_var{};
effect_texture_variable depth_var{};
// The engine-data panel's facts from the last frame fed (feed), drawn on the add-on page.
nr::pe::panel::Facts panel_facts{};
bool need_reset{true};
bool hold_released{};   // [Inspect] HoldFrame let go this frame: the next frame resets (run_layers)
// The bound effect runtime's presents, and their count when NR last ran a frame: frames between two NR frames
// without NR ([DlssNr] Enabled or RenoDX's NeuralUplift off, the technique off, frames declined) and the next NR
// frame starts its history afresh, as OptiScaler's features do when NR comes back on.
uint64_t presents{};
uint64_t presents_at_run{};
bool have_run{};
// More presents than NR frames by up to this many is frame generation (a generated frame between rendered ones,
// several with multi-frame generation), not NR having been off.
constexpr uint64_t kResumeGap = 8;
bool missing_reported{};
std::string last_status{};
unsigned frames_run{};
unsigned frames_declined{};
bool frame_fed{};
bool effects_seen{};
bool direct_logged{};
struct DirectRtvEntry { device* dev; uint64_t res; resource_view rtv; };
std::vector<DirectRtvEntry> direct_rtvs{};

void clear_direct_rtvs(device* dev) {
    for (size_t i = direct_rtvs.size(); i-- > 0;) {
        if (dev && direct_rtvs[i].dev != dev) continue;
        if (direct_rtvs[i].rtv.handle) direct_rtvs[i].dev->destroy_resource_view(direct_rtvs[i].rtv);
        direct_rtvs.erase(direct_rtvs.begin() + long(i));
    }
}

resource_view direct_rtv_for(device* dev, resource back) {
    if (!dev || !back.handle) return {};
    for (const DirectRtvEntry& e : direct_rtvs)
        if (e.dev == dev && e.res == back.handle) return e.rtv;
    const resource_desc desc = rs::call(dev, &device::get_resource_desc, back);
    if (desc.type != resource_type::texture_2d || desc.texture.samples > 1) return {};
    resource_view rtv{};
    const format typed = format_to_default_typed(desc.texture.format);
    if (!dev->create_resource_view(back, resource_usage::render_target, resource_view_desc(typed), &rtv) &&
        !dev->create_resource_view(back, resource_usage::render_target, resource_view_desc(desc.texture.format), &rtv))
        return {};
    direct_rtvs.push_back({dev, back.handle, rtv});
    return rtv;
}

void on_direct_destroy_swapchain(swapchain* sc, bool) {
    if (!sc) return;
    std::lock_guard<std::mutex> guard(lock);
    clear_direct_rtvs(sc->get_device());
}
// ---- the NR chain: [LayerN] sections in dlssnr-amd.ini (nr_pe_config.hpp read_chain), as on the .asi route ----------
// Each enabled layer is a run of its own on the back buffer, in layer order (on this route every layer runs at Present):
// its processing (RenoDX, or wilsjo2 = this route's own composition under the original's key names, layer_config), its
// network ([Network] Model, or Network = a codename), its own feature (history) and its own settings. Without any
// [LayerN] section the route runs as it always has, from [DlssNr] or [RenoDX].
struct AddonLayer {
    int number = 0;
    bool renodx = true;
    int network = -1;              // nr::NetworkChoice; -1: [Network] Model
    nr::pe::RenoDXConfig rdx;      // a RenoDX layer's keys
    nr::pe::Config cfg;            // a wilsjo2 layer's
    // The session's feature for it (its history, its RenoDX stage): one per number and processing, so a layer switched
    // to the other processing starts afresh and the old one's are released (chain_poll)
    uint64_t feature() const { return uint64_t(number) * 2u + (renodx ? 1u : 0u); }
};
nr::pe::ChainFile chain_file{};
void al_switch(bool on);   // Anti-Latency's switch (below: namespace al)
namespace al { void forget(device* dev, bool destroy); void status(nr::control_ui::LatencyMenu* out); void latency_forget(swapchain* sc); }
void pace_status(nr::control_ui::LatencyMenu* out);   // Even frame pacing's line (below: namespace pace)
namespace pace { void install(); }                       // its hooks, from the game's first device (below)
uint64_t frame_tag_now(); uint64_t frame_tag_shown();     // the stage's tags of the pictures (below, with the rings)
void reuse_rings_forget(device* dev);   // frame reuse's rings of a device being destroyed (below run_layers' helpers)
std::atomic<bool> al_main_presented{false};   // the bound effect runtime's reshade_present ran since the last finish_present
// HUD FIX's capture events registered at the add-on's load (HUD FIX Auto / Captured then); never added later (ReShade's
// event lists are not safe to change while the game records): off at the start, the capture needs a restart.
bool cap_registered = false;
nr::pe::ChainConfig chain{};
std::vector<AddonLayer> layers_now{};   // enabled, by number
bool layered{};                 // the file has [LayerN] sections

void view_layers(const std::vector<int>& numbers);
nr::control::LayerStatus* view_row(int number, bool make);

void pace_switch();   // Even frame pacing's switch from the chain (below: namespace pace)
void chain_poll() {
    if (config_path.empty() || !chain_file.poll(config_path, chain)) return;
    al_switch(chain.anti_latency.enabled);
    struct PaceAfter { ~PaceAfter() { pace_switch(); } } pace_after;   // (the layers read below first)
    const std::vector<AddonLayer> was = std::move(layers_now);
    layers_now.clear();
    if (!layered && chain.layered && session) {
        // The implicit first layer also owns named history. A new explicit chain starts it afresh.
        session->release_feature(2u);
        session->release_feature(3u);
    }
    layered = chain.layered;
    std::string said;
    for (const nr::pe::LayerConfig& l : chain.layers) {
        if (!l.enabled || !layered) continue;
        AddonLayer a;
        a.number = l.number;
        a.renodx = l.processing == nr::pe::Processing::kRenoDX;
        if (!l.network.empty()) {
            a.network = nr::network_choice(l.network);
            if (a.network < 0) log("[nr] dlssnr-amd.ini [Layer%d] Network = %s not known; [Network] Model", l.number, l.network.c_str());
        }
        if (l.placement != nr::pe::Placement::kPresent)
            log("[nr] dlssnr-amd.ini [Layer%d]: this route runs every layer at Present", l.number);
        if (a.renodx) a.rdx = l.renodx;
        else a.cfg = nr::pe::layer_config(l);
        // [Inspect]'s debug views, of the layer it chose (RenoDX layers: the stage's; wilsjo2 layers: the flow's
        // resolve, wilsjo2_resolve.comp)
        if (a.renodx && chain.inspect.layer == l.number) a.rdx.values.debug_view = chain.inspect.debug_view;
        if (!a.renodx && chain.inspect.layer == l.number) {
            a.cfg.controls.debug_view = chain.inspect.debug_view;
            a.cfg.controls.show_skin_mask = chain.inspect.skin_mask;
        }
        char one[96];
        std::snprintf(one, sizeof one, "%s%d %s%s%s", said.empty() ? "" : ", ", l.number, a.renodx ? "RenoDX" : "wilsjo2",
                      a.network >= 0 ? " " : "", a.network >= 0 ? nr::network_codename(a.network) : "");
        said += one;
        layers_now.push_back(std::move(a));
    }
    if (layered) nr::pe::events::note(nr::pe::events::kSettings, "NR: %s", said.empty() ? "no layer enabled" : said.c_str());
    if (layered) {   // the page's rows follow the file at once (a chain with no layer on runs no frame to do it)
        std::vector<int> numbers;
        for (const AddonLayer& l : layers_now) numbers.push_back(l.number);
        view_layers(numbers);
    }
    // A layer that went or runs another processing / network: its feature released, its costs measured anew
    for (const AddonLayer& o : was) {
        const auto n = std::find_if(layers_now.begin(), layers_now.end(), [&](const AddonLayer& l) { return l.number == o.number; });
        const bool same = n != layers_now.end() && n->renodx == o.renodx && n->network == o.network;
        if (same) {
            // Release this layer in every parked runtime too; returning to an earlier encoding must start fresh.
            if (session && !o.renodx && (n->cfg.controls.reversible_mode != o.cfg.controls.reversible_mode ||
                                        n->cfg.white_point != o.cfg.white_point))
                session->release_feature(o.feature());
            continue;
        }
        if (session) {
            if (n == layers_now.end() || n->renodx != o.renodx) session->release_feature(o.feature());
            session->reset_layer_timing(o.number);
        }
        if (nr::control::LayerStatus* r = view_row(o.number, false)) {
            r->net = nr::control::kNoNet;
            r->width = r->height = r->nr_width = r->nr_height = 0;
            r->passes = 0;
            r->gpu_ms = r->network_ms = 0.f;
            r->panel_lines = 0;
            r->updated = 0;
        }
    }
}

// The motion-vector source (VORT or LumeniteFX Kernel), below.
void motion_after_reload();
void motion_choice_changed();

const nr::Controls& settings() {
    chain_poll();
    const int motion_was = config.motion_vectors;
    if (!config_path.empty() && config.reload(config_path)) {
        if (config.motion_vectors != motion_was) {   // MotionVectors edited in the file: apply it at the next present
            motion_choice_changed();
            log("[nr] settings reloaded: MotionVectors %s", config.motion_vectors == 1 ? "lumenite" : "vort");
        }
        if (session) {
        session->set_history_strength(renodx_on ? 1.0f : config.history);
    }
        static const char* const transfers[] = {"matched residual", "edge-aware lighting + colour", "classic", "bilinear",
                                                "lighting + colour"};
        static const char* const scalers[] = {"bilinear", "catmullrom", "lanczos3", "fsr1"};
        log("[nr] settings reloaded: intensity %.2f tone %.2f structure %.2f skin %.2f mask %d history %.2f passes %d model_scale %.2f"
            " enlargement %s%s%s%s",
            config.controls.intensity, config.controls.local_tone, config.controls.local_structure,
            config.controls.skin_structure, int(config.controls.automatic_mask), config.history,
            config.controls.passes, config.model_scale, transfers[std::clamp(config.controls.transfer, 0, 4)],
            config.controls.transfer == nr::kEnlargeClassic ? " " : "",
            config.controls.transfer == nr::kEnlargeClassic ? scalers[std::clamp(config.controls.classic_scaler, 0, 3)] : "",
            config.controls.noise_every_frame ? "; NoiseEveryFrame on" : "");
        if (renodx_on)
            log("[nr] RenoDX-style option: [RenoDX] read (colour %.2f, transfer %.2f, resolution scale %.2f, detail "
                "stability %u)", config.renodx.values.color_strength, config.renodx.values.transfer_strength,
                config.renodx.values.resolution_scale, config.renodx.values.detail_stability);
    }
    config.controls.preprocess = prep_switch.frame(config.preprocess);
    return config.controls;
}

nr::pe::Session& the_session() {
    if (!session) {
        // The network only: every layer's processing (RenoDX's stage, the wilsjo2 flow) composes its answer itself.
        session = std::make_unique<nr::pe::Session>(std::string{});
        session->set_history_strength(renodx_on ? 1.0f : config.history);
    }
    return *session;
}

void report(const std::string& status) {
    // A background build's notice goes once the network it announced is in (the session's status is then empty).
    if (status.empty() && last_status.rfind("building the network", 0) == 0) { last_status.clear(); return; }
    if (status.empty() || status == last_status) return;
    last_status = status;
    log("[nr] %s", status.c_str());
    reshade::log::message(reshade::log::level::info, ("nr: " + status).c_str());
}


void resolve(effect_runtime* rt) {
    motion_after_reload();
    technique = rs::call(rt, &effect_runtime::find_technique, kEffect, kTechnique);
    mv_var = rs::call(rt, &effect_runtime::find_texture_variable, kEffect, "DLSS5_MV");
    depth_var = rs::call(rt, &effect_runtime::find_texture_variable, kEffect, "DLSS5_Depth");
    log("[nr] effect runtime %p: %s %s; DLSS5_MV %s, DLSS5_Depth %s", static_cast<void*>(rt),
        kTechnique, technique.handle ? "found" : "MISSING - install DLSS5_Feed.fx and a motion-vector provider",
        mv_var.handle ? "found" : "missing", depth_var.handle ? "found" : "missing");
    missing_reported = false;
}

// Which module a crash landed in. Written before anything else is tried, so a
// log that ends here says whether the fault was ours.
LPTOP_LEVEL_EXCEPTION_FILTER previous_filter = nullptr;
LONG WINAPI crash_filter(EXCEPTION_POINTERS* e) {
    const auto* rec = e ? e->ExceptionRecord : nullptr;
    void* at = rec ? rec->ExceptionAddress : nullptr;
    char module[MAX_PATH * 4] = "?";
    HMODULE m = nullptr;
    if (at && GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                 GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                 static_cast<LPCSTR>(at), &m) && m)
        nr::u8::module_file(m, module, sizeof module);
    log("[nr] CRASH: exception 0x%08lX at %p in %s (module base %p)",
        rec ? rec->ExceptionCode : 0ul, at, module, static_cast<void*>(m));
    return previous_filter ? previous_filter(e) : EXCEPTION_CONTINUE_SEARCH;
}

void vulkan_selftest(VkDevice device);

// **What domain the back buffer is in, which this route had never asked.**
//
// The header on `D3D11Frame::upscaler_input` says a finished back buffer is
// display-referred "whatever its format", and for an SDR swapchain that is
// right. It is wrong for an HDR one: scRGB is linear light with 1.0 at SDR
// white, HDR10 is PQ over BT.2020. Feeding one of those in raw is the same fault the upscaler path
// once had - and there the picture came out dark with coloured blocks.
//
// ReShade knows: `swapchain::get_color_space()`. The effect runtime is not a
// swapchain, so it is taken from init_swapchain and kept.
color_space back_buffer_space{color_space::unknown};
bool back_buffer_d3d10{};   // the swap chain's device is D3D10's (ReShade reports no colour space there)

// The RenoDX-style option at RenoDX's Present hook point (present_path.hpp), which is where this route runs: the
// back buffer's encoding from the colour space - 1 SDR, 2 HDR10 (PQ over BT.2020), 3 scRGB - with NRPresentEncoding
// able to force one the back buffer can carry; 0 = not served (HLG, unknown).
// A Vulkan swap chain's A2R10G10B10 (ReShade's b10g10r10a2: no DXGI number - it travels here as ReShade's value): read as
// R10G10B10A2 wherever a format decides, A2R10G10B10 where a VkFormat is asked
constexpr DXGI_FORMAT kBgr10 = static_cast<DXGI_FORMAT>(format::b10g10r10a2_unorm);
bool ten_bit(DXGI_FORMAT f) { return f == DXGI_FORMAT_R10G10B10A2_UNORM || f == kBgr10; }
VkFormat vk_colour_of(DXGI_FORMAT f) { return f == kBgr10 ? VK_FORMAT_A2R10G10B10_UNORM_PACK32 : nr::pe::vulkan_colour_format_of(f); }
VkFormat vk_format_of(DXGI_FORMAT f) { return f == kBgr10 ? VK_FORMAT_A2R10G10B10_UNORM_PACK32 : nr::pe::vulkan_format_of(f); }
uint32_t present_encoding(const nr::renodx::Settings& s, DXGI_FORMAT f) {
    const bool float_format = f == DXGI_FORMAT_R16G16B16A16_FLOAT;
    // A D3D10 swap chain (ReShade 6.8 reports no colour space for D3D10) in an 8-bit or 10-bit format is SDR, as the
    // other processing takes it; a floating-point one, and an unknown colour space on any other API, stay not served.
    const bool unknown_sdr = back_buffer_space == color_space::unknown && back_buffer_d3d10 && !float_format &&
                             (f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
                              f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
                              f == DXGI_FORMAT_B8G8R8X8_UNORM || f == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB ||
                              ten_bit(f));
    const uint32_t automatic = back_buffer_space == color_space::srgb_nonlinear || unknown_sdr ? 1u
                               : back_buffer_space == color_space::hdr10_st2084 ? 2u
                               : back_buffer_space == color_space::extended_srgb_linear ? 3u : 0u;
    uint32_t e = s.present_encoding;
    if (e != 0 && automatic != 0 &&
        ((e == 2 && !ten_bit(f) && !float_format) || (e == 3 && !float_format)))
        e = automatic;
    if (e == 0) e = automatic;
    if (e == 2 && !ten_bit(f) && !float_format) return 0;
    if (e == 3 && !float_format) return 0;
    return e;
}

// QueryPresentSdrWhite: the Windows SDR content level of the display the swap chain is on, in nits, only while it
// runs HDR (1000 = 80 nits; 200 reads as 203); 0 when it cannot be read (no DXGI swap chain, Proton without it).
float query_sdr_white(effect_runtime* rt) {
    const device_api api = rt->get_device()->get_api();
    if (api != device_api::d3d10 && api != device_api::d3d11 && api != device_api::d3d12) return 0.f;
    auto* native = reinterpret_cast<IDXGISwapChain*>(rt->get_native());
    IDXGIOutput* output = nullptr;
    if (!native || FAILED(native->GetContainingOutput(&output)) || !output) return 0.f;
    DXGI_OUTPUT_DESC1 desc{};
    IDXGIOutput6* output6 = nullptr;
    const bool described = SUCCEEDED(output->QueryInterface(__uuidof(IDXGIOutput6), reinterpret_cast<void**>(&output6))) &&
                           SUCCEEDED(output6->GetDesc1(&desc));
    if (output6) output6->Release();
    output->Release();
    if (!described || desc.ColorSpace != DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) return 0.f;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    LONG result = ERROR_INSUFFICIENT_BUFFER;
    UINT32 path_count = 0;
    while (result == ERROR_INSUFFICIENT_BUFFER) {
        UINT32 mode_count = 0;
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) != ERROR_SUCCESS) return 0.f;
        paths.resize(path_count);
        modes.resize(mode_count);
        result = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count, modes.data(), nullptr);
    }
    if (result != ERROR_SUCCESS) return 0.f;
    for (UINT32 i = 0; i < path_count; ++i) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
        source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        source.header.size = sizeof(source);
        source.header.adapterId = paths[i].sourceInfo.adapterId;
        source.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS || wcscmp(source.viewGdiDeviceName, desc.DeviceName) != 0)
            continue;
        DISPLAYCONFIG_SDR_WHITE_LEVEL white{};
        white.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
        white.header.size = sizeof(white);
        white.header.adapterId = paths[i].targetInfo.adapterId;
        white.header.id = paths[i].targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&white.header) != ERROR_SUCCESS) return 0.f;
        const float nits = float(white.SDRWhiteLevel) / 1000.f * 80.f;
        return nits == 200.f ? 203.f : nits;
    }
    return 0.f;
}

// A RenoDX add-on (renodx-*.addon*) other than this one in the process: its Game Brightness is the HDR white
// (present_path.hpp present_mod_white).
bool renodx_mod_loaded() {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    MODULEENTRY32W me{};
    me.dwSize = sizeof me;
    bool found = false;
    for (BOOL ok = Module32FirstW(snap, &me); ok && !found; ok = Module32NextW(snap, &me)) {
        std::wstring w = me.szModule;
        for (wchar_t& c : w) c = wchar_t(std::towlower(c));
        found = w.rfind(L"renodx-", 0) == 0 && w.find(L".addon") != std::wstring::npos;
    }
    CloseHandle(snap);
    return found;
}

// The HDR diffuse white, as RenoDX's Present path takes it (polled at most once a second: DisplayConfig can block):
// NRPresentWhiteNits; else a RenoDX mod's ToneMapGameNits ([renodx-preset1] with its tone mapper on, 48..10000,
// NRPresentWhiteSource 0 only); else the Windows SDR content level; else NRDiffuseWhiteNits.
float present_white(effect_runtime* rt, const nr::renodx::Settings& s) {
    static uint64_t polled = 0;
    static float windows = 0.f, mod = 0.f;
    const uint64_t now = GetTickCount64();
    if (polled == 0 || now - polled >= 1000) {
        polled = now;
        windows = query_sdr_white(rt);
        float tone_mapper = 0.f, game_nits = 0.f;
        mod = renodx_mod_loaded() && reshade::get_config_value(nullptr, "renodx-preset1", "ToneMapType", tone_mapper) &&
                      tone_mapper != 0.f &&
                      reshade::get_config_value(nullptr, "renodx-preset1", "ToneMapGameNits", game_nits) &&
                      game_nits >= 48.f && game_nits <= 10000.f
                  ? game_nits : 0.f;
    }
    const float m = s.present_white_source == 0 ? mod : 0.f;
    const float white = s.present_white_nits > 0.f ? s.present_white_nits : m > 0.f ? m : windows > 0.f ? windows
                                                                                                 : s.diffuse_white_nits;
    static float logged = -1.f;
    if (white != logged) {
        logged = white;
        log("[nr] RenoDX-style option: HDR diffuse white %.0f nits from %s", white,
            s.present_white_nits > 0.f ? "NRPresentWhiteNits" : m > 0.f ? "the RenoDX mod's Game Brightness"
            : windows > 0.f ? "the Windows SDR content brightness" : "NRDiffuseWhiteNits");
    }
    return white;
}

const char* space_name(color_space cs) {
    switch (cs) {
        case color_space::srgb_nonlinear: return "sRGB (display referred)";
        case color_space::extended_srgb_linear: return "scRGB (linear light, HDR)";
        case color_space::hdr10_st2084: return "HDR10 PQ";
        case color_space::hdr10_hlg: return "HDR10 HLG";
        default: return "unknown";
    }
}

// Model resolution below 100% reads the back buffer and writes the answer into it in place when the
// back buffer can be sampled and written as storage; otherwise it is copied out and back. Those two
// usages are asked for when the swap chain is created, only where they cannot make the creation fail:
// Vulkan swap chains without other view formats, in an 8-bit UNORM or RGBA16F format (the formats the
// answer is stored in directly). ReShade does not retry a creation that fails with the add-on's
// description, so nothing else is touched.
bool on_create_swapchain(device_api api, swapchain_desc& desc, void*) {
    // On Windows the D3D10/11/12 games run on the system's D3D and the bridge copies the frame, so only
    // the Vulkan layer routes (DX9 through DXVK, Vulkan games) use the back buffer in place.
    if (api != device_api::vulkan) return false;
    const format f = desc.back_buffer.texture.format;
    if (f != format::r8g8b8a8_unorm && f != format::b8g8r8a8_unorm && f != format::r16g16b16a16_float) return false;
    constexpr uint32_t kVkMutableFormat = 0x4;   // VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR
    if (api == device_api::vulkan && (desc.present_flags & kVkMutableFormat)) return false;
    const resource_usage want = resource_usage::shader_resource | resource_usage::unordered_access;
    if ((desc.back_buffer.usage & want) == want) return false;
    desc.back_buffer.usage |= want;
    log("[nr] swap chain: back buffers made sampled and storage (format %u)", unsigned(f));
    return true;
}

void cap_swapchain(swapchain* sc, bool add);   // HUD FIX's capture (below)
void on_init_swapchain(swapchain* sc, bool resize) {
    if (!resize) al::latency_forget(sc);   // (a new swap chain, maybe at an old one's address)
    cap_swapchain(sc, true);   // HUD FIX's capture looks for its back buffers
    // **Called directly, NOT through rs::call.** That shim exists for MSVC's
    // hidden-pointer struct return and takes that path for any return type it
    // is given (now refused at compile time). `get_color_space` returns a plain enum, which
    // MSVC hands back in EAX, so routing it through the shim pushes an argument
    // the callee never pops - and __thiscall makes the callee clean the stack.
    // Half-Life 2 hung on the first swapchain, and the colour space read as
    // 216789112, which is not one of the five values it can be.
    // A swap chain of another device than the one NR's session runs on (a game's helper device, as RE Engine makes a
    // D3D11 one beside its D3D12 one) does not decide the session's colour space.
    if (session_device && sc->get_device() != session_device) return;
    back_buffer_d3d10 = sc->get_device()->get_api() == device_api::d3d10;
    const color_space cs = sc->get_color_space();
    if (cs == back_buffer_space) return;
    // Colour-space changes can return to a parked runtime with the same image format.
    if (session) {
        for (const AddonLayer& l : layers_now) if (!l.renodx) session->release_feature(l.feature());
    }
    back_buffer_space = cs;
    log("[nr] swapchain colour space: %s (%u)", space_name(cs), unsigned(cs));
}

// ---------------------------------------------------------------------------
// NR_DEBUG_DUMP=1: what this route actually showed the model, and what it got
// back.
//
// The OptiScaler route has had this since 2026-09-16 and it is the only reason
// that side could be diagnosed at all - the picture a user describes is not a
// measurement, and a screenshot of the final frame cannot say whether the model
// or the path around it moved it. Written through ReShade's own abstraction, so
// one implementation covers D3D11, D3D12 and Vulkan.
//
// Sampled at evaluates 1, 2, 3 and then every 300th, overwriting: the first
// pairs are usually taken while the network is still building (a passthrough),
// and the file left behind should be from a frame the model really ran.
struct DebugDump {
    resource before{}, after{};
    bool pending = false;
    unsigned w = 0, h = 0;
    format fmt = format::unknown;
    uint64_t seen = 0;
};
DebugDump dump_state{};

bool debug_dump_on() {
    static const int on = [] {
        char v[8] = {};
        const DWORD n = GetEnvironmentVariableA("NR_DEBUG_DUMP", v, sizeof v);
        const int yes = (n > 0 && v[0] == '1') ? 1 : 0;
        if (yes) log("[nr] NR_DEBUG_DUMP=1: the back buffer before and after the pass is written as PPM");
        return yes;
    }();
    return on != 0;
}

// ReShade's format enum takes DXGI's numbering for everything a swapchain uses,
// so this is the same table the model's readback has, minus the ones a back
// buffer cannot be.
unsigned dump_bpp(format f) {
    switch (f) {
        case format::r8g8b8a8_unorm: case format::r8g8b8a8_unorm_srgb: case format::r8g8b8a8_typeless:
        case format::b8g8r8a8_unorm: case format::b8g8r8a8_unorm_srgb: case format::b8g8r8a8_typeless:
        case format::b8g8r8x8_unorm: case format::b8g8r8x8_unorm_srgb: case format::b8g8r8x8_typeless:
        case format::r10g10b10a2_unorm: case format::r10g10b10a2_typeless: case format::r11g11b10_float: return 4;
        case format::b10g10r10a2_unorm: case format::b10g10r10a2_typeless: return 4;
        case format::r16g16b16a16_float: case format::r16g16b16a16_typeless: return 8;
        default: return 0;
    }
}

float dump_half(uint16_t h) {
    const unsigned s = (h >> 15) & 1u, e = (h >> 10) & 0x1Fu, m = h & 0x3FFu;
    float v;
    if (e == 0) v = std::ldexp((float)m, -24);
    else if (e == 31) v = m ? 0.0f : 1e30f;
    else v = std::ldexp((float)(m + 1024u), (int)e - 25);
    return s ? -v : v;
}

void dump_decode(const uint8_t* p, format f, float out[3]) {
    switch (f) {
        // A typeless back buffer (a Vulkan swapchain with mutable format, as DXVK makes them) holds the bits of
        // its UNORM view; a 16-bit one is scRGB, half floats.
        case format::r8g8b8a8_unorm: case format::r8g8b8a8_unorm_srgb: case format::r8g8b8a8_typeless:
            for (int i = 0; i < 3; ++i) out[i] = p[i] / 255.0f; break;
        case format::b8g8r8a8_unorm: case format::b8g8r8a8_unorm_srgb: case format::b8g8r8a8_typeless:
        case format::b8g8r8x8_unorm: case format::b8g8r8x8_unorm_srgb: case format::b8g8r8x8_typeless:
            out[0] = p[2] / 255.0f; out[1] = p[1] / 255.0f; out[2] = p[0] / 255.0f; break;
        case format::r10g10b10a2_unorm: case format::r10g10b10a2_typeless: {
            uint32_t v; std::memcpy(&v, p, 4);
            out[0] = (v & 0x3FFu) / 1023.0f; out[1] = ((v >> 10) & 0x3FFu) / 1023.0f;
            out[2] = ((v >> 20) & 0x3FFu) / 1023.0f; break;
        }
        case format::b10g10r10a2_unorm: case format::b10g10r10a2_typeless: {   // (A2R10G10B10: B in the low bits)
            uint32_t v; std::memcpy(&v, p, 4);
            out[2] = (v & 0x3FFu) / 1023.0f; out[1] = ((v >> 10) & 0x3FFu) / 1023.0f;
            out[0] = ((v >> 20) & 0x3FFu) / 1023.0f; break;
        }
        case format::r11g11b10_float: {
            uint32_t v; std::memcpy(&v, p, 4);
            // 11/11/10 unsigned floats, 5-bit exponents, no sign.
            const unsigned r = v & 0x7FFu, g = (v >> 11) & 0x7FFu, b = (v >> 22) & 0x3FFu;
            auto f11 = [](unsigned x) { return x ? std::ldexp((float)((x & 0x3Fu) + 64u), (int)((x >> 6) & 0x1Fu) - 21) : 0.0f; };
            auto f10 = [](unsigned x) { return x ? std::ldexp((float)((x & 0x1Fu) + 32u), (int)((x >> 5) & 0x1Fu) - 20) : 0.0f; };
            out[0] = f11(r); out[1] = f11(g); out[2] = f10(b); break;
        }
        case format::r16g16b16a16_float: case format::r16g16b16a16_typeless: {
            uint16_t h[3]; std::memcpy(h, p, 6);
            for (int i = 0; i < 3; ++i) out[i] = dump_half(h[i]);
            break;
        }
        default: out[0] = out[1] = out[2] = 0.0f; break;
    }
}

void dump_write(device* dev, resource staging, const char* which) {
    subresource_data map{};
    if (!dev->map_texture_region(staging, 0, nullptr, map_access::read_only, &map)) {
        log("[nr] dump: %s could not be mapped", which);
        return;
    }
    const unsigned bpp = dump_bpp(dump_state.fmt);
    std::string path = nr::pe::log_path() ? nr::pe::log_path() : "";
    const size_t cut = path.find_last_of("\\/");
    path = (cut == std::string::npos) ? std::string() : path.substr(0, cut + 1);
    char name[64];
    std::snprintf(name, sizeof name, "nr-reshade-e%u-%s.ppm", (unsigned)dump_state.seen, which);
    path += name;
    FILE* fp = nr::u8::fopen(path.c_str(), "wb");
    double sum[3] = {0, 0, 0};
    if (fp) std::fprintf(fp, "P6\n%u %u\n255\n", dump_state.w, dump_state.h);
    std::vector<uint8_t> row((size_t)dump_state.w * 3);
    for (unsigned y = 0; y < dump_state.h; ++y) {
        const uint8_t* line = (const uint8_t*)map.data + (size_t)y * map.row_pitch;
        for (unsigned x = 0; x < dump_state.w; ++x) {
            float c[3];
            dump_decode(line + (size_t)x * bpp, dump_state.fmt, c);
            for (int i = 0; i < 3; ++i) {
                sum[i] += c[i];
                const float v = c[i] > 1.0f ? 1.0f : (c[i] > 0.0f ? c[i] : 0.0f);
                row[(size_t)x * 3 + i] = (uint8_t)(v * 255.0f + 0.5f);
            }
        }
        if (fp) std::fwrite(row.data(), 1, row.size(), fp);
    }
    if (fp) std::fclose(fp);
    dev->unmap_texture_region(staging, 0);
    const double n = double(dump_state.w) * dump_state.h;
    log("[nr] dump %s: mean RGB %.5f %.5f %.5f -> %s", which, sum[0] / n, sum[1] / n, sum[2] / n,
        fp ? path.c_str() : "(no file)");
}

// Both halves of the previous sampled pair, read one frame later so the copies
// have retired. Same rule as the model's readback, and for the same reason.
void dump_drain(device* dev) {
    if (!dump_state.pending) return;
    dump_state.pending = false;
    dump_write(dev, dump_state.before, "in");
    dump_write(dev, dump_state.after, "out");
}

bool dump_ensure(device* dev, unsigned w, unsigned h, format f) {
    if (dump_state.before.handle && dump_state.w == w && dump_state.h == h && dump_state.fmt == f)
        return true;
    if (dump_state.before.handle) unmake_resource(dev, dump_state.before);
    if (dump_state.after.handle) unmake_resource(dev, dump_state.after);
    dump_state.before = dump_state.after = resource{};
    if (!dump_bpp(f)) {
        log("[nr] dump: format %u is not one this decoder knows", unsigned(f));
        return false;
    }
    resource_desc d(w, h, 1, 1, f, 1, memory_heap::gpu_to_cpu, resource_usage::copy_dest);
    if (!make_resource(dev, d, nullptr, resource_usage::copy_dest, &dump_state.before) ||
        !make_resource(dev, d, nullptr, resource_usage::copy_dest, &dump_state.after)) {
        log("[nr] dump: the staging pair could not be created");
        return false;
    }
    dump_state.w = w; dump_state.h = h; dump_state.fmt = f;
    return true;
}

// The effect normally records on ReShade's immediate list, which is submitted once. Flush before signalling:
// signalling first would only cover the application's earlier work, not these still-recorded commands.
struct EffectFence {
    device* dev{}; fence handle{}; uint64_t value{};
};
std::unordered_map<command_queue*, std::shared_ptr<EffectFence>> effect_fences;
nr::gpu::Uses effect_uses;
struct DeferredEffect {
    device* dev; nr::gpu::Uses uses; std::function<void()> destroy;
};
std::vector<DeferredEffect> effect_retired;
void reap_effect_resources(device* ending = nullptr) {
    for (auto i = effect_retired.begin(); i != effect_retired.end();) {
        if (i->dev == ending || i->uses.ready()) { i->destroy(); i = effect_retired.erase(i); }
        else ++i;
    }
}
void retire_effect_resource(device* dev, resource r) {
    if (r.handle) effect_retired.push_back({dev, effect_uses, [dev, r] { unmake_resource(dev, r); }});
}
void retire_effect_view(device* dev, resource_view v) {
    if (v.handle) effect_retired.push_back({dev, effect_uses, [dev, v] { dev->destroy_resource_view(v); }});
}
struct EffectRecording {
    command_queue* queue; command_list* list; bool immediate;
    nr::gpu::Ticket ticket;
    nr::gpu::Scope scope;
    EffectRecording(effect_runtime* rt, command_list* cl) : queue(rt->get_command_queue()), list(cl),
        immediate(queue->get_immediate_command_list() == cl),
        ticket(immediate ? std::make_shared<nr::gpu::Recording>() : nr::gpu::recording(cl)), scope(ticket) {
        effect_uses.touch(); reap_effect_resources();
    }
    ~EffectRecording() {
        if (!immediate) {   // No after-submit callback for application-owned lists.
            ticket->submitted({});
            { static std::atomic<bool> said{false}; if (!said.exchange(true)) log("[nr] ReShade route: NR recorded into a command list the game submits itself: its recordings there are taken as finished by the time rule (64 later submissions and 2 s; no completion proof)"); }
            return;
        }
        queue->flush_immediate_command_list();
        auto& f = effect_fences[queue];
        if (!f) {
            f = std::make_shared<EffectFence>(); f->dev = queue->get_device();
            f->dev->create_fence(0, fence_flags::none, &f->handle);
        }
        const uint64_t value = ++f->value;
        if (f->handle.handle && queue->signal(f->handle, value)) {
            const auto kept = f;
            ticket->submitted([kept, value] {
                return !kept->dev || kept->dev->get_completed_fence_value(kept->handle) >= value;
            });
        } else {
            // D3D9/10 backends without fence support still provide a real completion point.
            queue->wait_idle();
        }
        ticket->seal();
    }
};

// ---- [Inspect] on the ReShade route --------------------------------------------------------------------------------
// The comparison by copies of the back buffer alone, the same on D3D10, D3D11, D3D12 and Vulkan: ReShade copies regions
// of one size on every API (no scaling on D3D12, d3d12_impl_command_list.cpp copy_texture_region). So: ApplyModel off,
// wipe, swap and the divider (a two-pixel white column: a texture of its own cleared whole - ReShade clears no rects on
// D3D11 - and copied in) as on the .asi route (wilsjo2_inspect.comp); side by side
// with each half at 1:1, the frame's middle half in each (the .asi's Zoom 2: the half filled, its sides cropped).
struct InspectCopies {
    device* dev = nullptr;
    resource off{}, on{};   // copy_dest between uses
    resource white{};       // the divider: 2 x h, cleared white once (copy_source after)
    resource_view white_rtv{};
    bool white_ready = false;
    unsigned w = 0, h = 0;
    format fmt{};
};
InspectCopies inspect_copies{};

// Hold owns its input independently of comparison images and effect reloads.
struct InspectHold {
    device* dev = nullptr;
    resource colour{}, depth{}, motion{};
    resource_desc desc{};
    bool held = false, inverted = false, metadata = false, linear = false;
    int encoding = 0; float white = 80.f;
    int layer = 0;
    float sx = 1.f, sy = 1.f;
};
InspectHold inspect_input{};
void inspect_hold_release() {
    auto& h = inspect_input;
    if (h.dev) for (resource r : {h.colour, h.depth, h.motion})
        if (r.handle) retire_effect_resource(h.dev, r);
    h = InspectHold{};
}

void inspect_release() {
    if (inspect_copies.dev) {
        if (inspect_copies.white_rtv.handle) retire_effect_view(inspect_copies.dev, inspect_copies.white_rtv);
        for (resource* r : {&inspect_copies.off, &inspect_copies.on, &inspect_copies.white})
            if (r->handle) retire_effect_resource(inspect_copies.dev, *r);
    }
    inspect_copies = InspectCopies{};
}

bool inspect_ensure(device* dev, unsigned w, unsigned h, format f) {
    InspectCopies& c = inspect_copies;
    if (c.dev == dev && c.off.handle && c.w == w && c.h == h && c.fmt == f) return true;
    inspect_release();
    resource_desc d(w, h, 1, 1, f, 1, memory_heap::gpu_only, resource_usage::copy_source | resource_usage::copy_dest);
    if (!make_resource(dev, d, nullptr, resource_usage::copy_dest, &c.off) ||
        !make_resource(dev, d, nullptr, resource_usage::copy_dest, &c.on) ||
        !make_resource(dev, resource_desc(2, h, 1, 1, f, 1, memory_heap::gpu_only,
                                            resource_usage::render_target | resource_usage::copy_source),
                              nullptr, resource_usage::render_target, &c.white) ||
        !dev->create_resource_view(c.white, resource_usage::render_target,
                                   resource_view_desc(format_to_default_typed(f)), &c.white_rtv)) {
        static bool said = false;
        if (!said) { said = true; log("[nr] NR comparison: the copies of the back buffer (format %u) could not be made", unsigned(f)); }
        if (c.white_rtv.handle) retire_effect_view(dev, c.white_rtv);
        for (resource* r : {&c.off, &c.on, &c.white})
            if (r->handle) retire_effect_resource(dev, *r);
        c = InspectCopies{};
        return false;
    }
    c.dev = dev; c.w = w; c.h = h; c.fmt = f;
    return true;
}

// The back buffer (render_target) into `to` (copy_dest before and after).
void inspect_take(command_list* cl, resource colour, resource to) {
    const resource_usage rt = resource_usage::render_target, cs = resource_usage::copy_source;
    cl->barrier(1, &colour, &rt, &cs);
    cl->copy_texture_region(colour, 0, nullptr, to, 0, nullptr);
    cl->barrier(1, &colour, &cs, &rt);
}

// Freeze the layer's source images; history, noise and the meter continue to run.
bool inspect_hold(command_list* cl, resource colour, resource& depth, resource& motion_image,
                  bool& inverted, float& sx, float& sy) {
    auto& h = inspect_input;
    device* dev = cl->get_device();
    const auto desc = rs::call(dev, &device::get_resource_desc, colour);
    if (h.dev != dev || h.desc.texture.width != desc.texture.width ||
        h.desc.texture.height != desc.texture.height || h.desc.texture.format != desc.texture.format) {
        const int layer = h.layer;
        inspect_hold_release();
        h.dev = dev; h.desc = desc; h.layer = layer;
    }
    if (!h.held) {
        h.metadata = false;
        resource next[3]{};
        const resource sources[3] = {colour, depth, motion_image};
        bool made = true;
        for (int i = 0; i < 3; ++i) if (sources[i].handle) {
            auto d = rs::call(dev, &device::get_resource_desc, sources[i]);
            d.heap = memory_heap::gpu_only;
            d.usage = resource_usage::copy_source | resource_usage::copy_dest | resource_usage::shader_resource;
            d.flags = resource_flags::none;
            if (!make_resource(dev, d, nullptr, resource_usage::copy_dest, &next[i])) { made = false; break; }
        }
        if (!made) {
            for (resource r : next) if (r.handle) unmake_resource(dev, r);
            log("[nr] Hold: an input copy could not be made; the layer stays live");
            return false;
        }
        for (resource r : {h.colour, h.depth, h.motion}) retire_effect_resource(dev, r);
        h.colour = next[0]; h.depth = next[1]; h.motion = next[2];
        for (int i = 0; i < 3; ++i) if (sources[i].handle) {
            const resource_usage state = i ? resource_usage::shader_resource : resource_usage::render_target;
            const resource_usage kept = i ? resource_usage::shader_resource : resource_usage::copy_source;
            const auto cs = resource_usage::copy_source, cd = resource_usage::copy_dest;
            cl->barrier(1, &sources[i], &state, &cs);
            cl->copy_texture_region(sources[i], 0, nullptr, next[i], 0, nullptr);
            cl->barrier(1, &sources[i], &cs, &state);
            cl->barrier(1, &next[i], &cd, &kept);
        }
        h.inverted = inverted; h.sx = sx; h.sy = sy;
        h.held = true;
    } else {
        const auto rt = resource_usage::render_target, cd = resource_usage::copy_dest;
        cl->barrier(1, &colour, &rt, &cd);
        cl->copy_texture_region(h.colour, 0, nullptr, colour, 0, nullptr);
        cl->barrier(1, &colour, &cd, &rt);
    }
    depth = h.depth; motion_image = h.motion; inverted = h.inverted; sx = h.sx; sy = h.sy;
    return true;
}

bool inspect_fit_show(device* dev, command_list* cl, resource colour, resource off, const nr::pe::InspectConfig& ic,
                      unsigned w, unsigned h, format f);   // below, after HUD FIX
void inspect_fit_release(bool keep_stage);

// After the compared layers: the back buffer (render_target, `rtv` its view) shown as [Inspect] asks, from the copy
// taken before them (inspect_copies.off).
void inspect_show(command_list* cl, resource colour, resource_view rtv, const nr::pe::InspectConfig& ic, unsigned w,
                  unsigned h) {
    InspectCopies& c = inspect_copies;
    if (!c.off.handle || c.w != w || c.h != h) return;
    const resource_usage rt = resource_usage::render_target, cd = resource_usage::copy_dest, cs = resource_usage::copy_source;
    // regions of `from` (copy_dest) into the back buffer at `to_x`
    struct Part { resource from; unsigned x, to_x, width; };
    const auto put = [&](std::initializer_list<Part> parts) {
        cl->barrier(1, &colour, &rt, &cd);
        for (const Part& p : parts) {
            if (!p.width) continue;
            cl->barrier(1, &p.from, &cd, &cs);
            const subresource_box src{int32_t(p.x), 0, 0, int32_t(p.x + p.width), int32_t(h), 1};
            const subresource_box dst{int32_t(p.to_x), 0, 0, int32_t(p.to_x + p.width), int32_t(h), 1};
            cl->copy_texture_region(p.from, 0, &src, colour, 0, &dst, filter_mode::min_mag_mip_point);
            cl->barrier(1, &p.from, &cs, &cd);
        }
        cl->barrier(1, &colour, &cd, &rt);
    };
    const auto divider = [&](unsigned x) {   // the shader's: |uv.x - cut| < 1 / width, two columns at a whole cut
        if (x == 0 || x >= w) return;
        if (!c.white_ready) {
            const float white[4] = {1.f, 1.f, 1.f, 1.f};
            cl->clear_render_target_view(c.white_rtv, white);
            const resource_usage rt_ = resource_usage::render_target, cs_ = resource_usage::copy_source;
            cl->barrier(1, &c.white, &rt_, &cs_);
            c.white_ready = true;
        }
        const unsigned width = std::min(x + 1, w) - (x - 1);
        const subresource_box src{0, 0, 0, int32_t(width), int32_t(h), 1};
        const subresource_box dst{int32_t(x) - 1, 0, 0, int32_t(x - 1 + width), int32_t(h), 1};
        cl->barrier(1, &colour, &rt, &cd);
        cl->copy_texture_region(c.white, 0, &src, colour, 0, &dst, filter_mode::min_mag_mip_point);
        cl->barrier(1, &colour, &cd, &rt);
    };
    if (!ic.apply_model) {
        put({{c.off, 0, 0, w}});
        return;
    }
    if (ic.compare == 2) {
        const unsigned cut = unsigned(std::lround(std::clamp(ic.split, 0.f, 1.f) * float(w)));
        if (!ic.swap) put({{c.off, 0, 0, cut}});
        else put({{c.off, cut, cut, w - cut}});
        divider(cut);
    } else if (ic.compare == 1) {
        // Zoom below 2: the whole frame fitted in each half, a pass of its own (inspect_fit_show); else, or when that
        // cannot run, each half the frame's middle at 1:1 by copies
        if (ic.zoom < 1.999f && inspect_fit_show(cl->get_device(), cl, colour, c.off, ic, w, h, c.fmt)) return;
        inspect_take(cl, colour, c.on);
        const unsigned half = w / 2, q = w / 4;
        const resource left = ic.swap ? c.on : c.off, right = ic.swap ? c.off : c.on;
        put({{left, q, 0, half}, {right, half - q, half, w - half}});
        divider(half);
    }
}

// ---- HUD FIX ([HudFix], nr_pe_config.hpp): the game's HUD left as it drew it --------------------------------------
// Every layer of this route runs on the finished back buffer, HUD included. HUD FIX keeps the frame as it came before
// the layers and composes the layers' answer over it as NVIDIA's UICorrection does (Final = Back + (1 - a)(NR -
// Hudless)), as the .asi's Present layers do: Captured (D3D10/11/12, Vulkan) - the frame copied where the game starts
// drawing its HUD (the capture below); the layers run on that copy, the HUD is where the frame and the copy differ
// (hudfix.comp HudMode 2). Auto: Captured on the frames the capture holds, else nothing. The images are made through
// ReShade (one description for every API, its barriers keep its
// tracking right); the dispatches are raw Vulkan on the session's device (record_raw on D3D12, record_raw_d3d11 on
// D3D10/11, record_raw_vk on Vulkan). Default off.
struct HudFixState {
    device* dev = nullptr;
    resource back{};      // this frame before the layers
    resource out{}, stats{};
    resource hudless{};   // the capture's copy
    unsigned w = 0, h = 0;
    format fmt{};
    bool failed = false;
    std::unique_ptr<nr::wilsjo2::Stage> stage;
    bool stage_failed = false;
    std::string said;     // the last reason it did not run, logged once each
    std::mutex now_m;
    std::string now;      // what it did the last frame (the page's line)
    // Captured greyed on the page (why_captured, under now_m) as on the .asi: the API cannot be followed, or armed
    // (Auto, Captured) for 2 s with nothing captured - until a capture succeeds
    std::string why_captured;
    ULONGLONG cap_watched = 0, cap_seen = 0;
    std::string cap_why;
    // frame reuse showing frames late (a Bidirectional layer: the answer of the frame one or two Presents back): the last three
    // Presents' frame as drawn and HUD-less copy, the composition takes the shown frame's (made while such a layer runs)
    resource ring_back[4]{}, ring_hudless[4]{};   // (four: a stage that missed a record shows a picture three tags back)
    uint64_t ring_frame[4] = {}, frame = 0;
    bool ring_captured[4] = {};
    device* ring_dev = nullptr;
};
HudFixState hudfix{};
void hudfix_ring_release() {
    HudFixState& H = hudfix;
    for (int i = 0; i < 4; ++i) {
        for (resource* r : {&H.ring_back[i], &H.ring_hudless[i]})
            if (r->handle && H.ring_dev) retire_effect_resource(H.ring_dev, *r);
        H.ring_back[i] = H.ring_hudless[i] = {};
        H.ring_frame[i] = 0; H.ring_captured[i] = false;
    }
    H.ring_dev = nullptr;
}

// What HUD FIX does this frame.
struct HudPlan {
    bool run = false;        // compose over the layers' answer
    bool captured = false;   // from the capture
};

void hudfix_say(const std::string& why) {
    if (why == hudfix.said) return;
    hudfix.said = why;
    log("[nr] HUD FIX: %s", why.c_str());
}
void hudfix_now(const std::string& what) {
    std::lock_guard<std::mutex> g(hudfix.now_m);
    if (what == hudfix.now) return;
    static int said = 0;   // the log: its changes, the first 40
    if (said < 40) {
        ++said;
        log("[nr] HUD FIX now: %s%s", what.c_str(), said == 40 ? " (further changes not logged)" : "");
    }
    hudfix.now = what;
}

// the counts (hudfix.comp u1: four counters in one row)
constexpr unsigned kHudfixStatsW = 4, kHudfixStatsH = 1;

// One texture copy between `from` and `to` in the states they are kept in (ReShade's barriers around it).
void hudfix_copy(command_list* cl, resource from, resource_usage from_state, resource to, resource_usage to_state) {
    const resource_usage cs = resource_usage::copy_source, cd = resource_usage::copy_dest;
    cl->barrier(1, &from, &from_state, &cs);
    cl->barrier(1, &to, &to_state, &cd);
    cl->copy_texture_region(from, 0, nullptr, to, 0, nullptr);
    cl->barrier(1, &to, &cd, &to_state);
    cl->barrier(1, &from, &cs, &from_state);
}

// ---- HUD FIX's capture: where the game starts drawing its HUD over the finished scene ----------------------------
// The rules: nr_hud_capture.hpp (the .asi follows the same). Here the game's writes come from ReShade's events, a D3D12
// list's read when it is executed, D3D10/11's immediate context in its own order. D3D10/11 copy at the last scene ->
// overlay place of the last frame only (one copy a frame; the count of places is kept a frame). D3D12 lists are recorded
// on many threads, not in the GPU's order, so they copy at every place (kMaxCopies a frame at most). Not followed: a
// D3D11 deferred context's draws on the back buffer (the frame is not captured) and secondary lists. Vulkan snapshots
// before LOAD passes after an observed outside-pass command or reset. ReShade's begin event also represents next
// subpasses, so an end followed directly by another begin does not authorize a copy without that evidence.
using nr::hudcap::kLost;
using nr::hudcap::kScene;
using nr::hudcap::kOverlay;
using nr::hudcap::kCopy;
using CapRec = nr::hudcap::Rec;
struct CapList {
    uint64_t back = 0;                          // the back buffer bound here as a render target (else 0)
    bool dsv = false;                           // a depth-stencil view bound beside it
    uint64_t depth = 0, blend = 0, raster = 0;  // the pipelines bound for those stages (D3D12: its one; D3D10/11: states)
    viewport vp{};
    rect scissor{};
    bool in_pass = false;                       // no copy inside a render pass
    int8_t dynamic_depth = -2, dynamic_blend = -2;
    bool outside_pass = true;
    uint8_t last = 0;                           // its last write on a back buffer
    std::mutex m;                               // guards recs (lock order: cap.m -> CapList::m)
    std::vector<CapRec> recs;                   // its writes on back buffers, in order
    void reset_bindings() {
        back = 0; dsv = false; depth = blend = raster = 0; vp = {}; scissor = {}; in_pass = false; dynamic_depth = dynamic_blend = -2; outside_pass = true;
    }
    void reset() {
        reset_bindings();
        last = 0;
        std::lock_guard<std::mutex> g(m);
        recs.clear();
    }
};
struct PipeFacts {
    bool depth_dynamic = false, blend_dynamic = false;
    int8_t depth = -1, blend = -1, scissor = -1;   // -1: not set by this pipeline (its default)
};
struct HudCapture {
    std::atomic<bool> armed{false};
    std::atomic<device*> dev{nullptr};             // the session's device: only its lists are followed
    std::atomic<int> api{0};                       // its device_api
    std::atomic<command_list*> immediate{nullptr}; // D3D10/11: the immediate context (feed's list)
    std::atomic<uint64_t> backs[8];                // its swap chains' back buffers
    std::atomic<uint32_t> back_w{0}, back_h{0};
    std::atomic<uint64_t> hudless{0};              // the copy's image (HudFixState::hudless), 0: none yet
    std::atomic<uint32_t> transitions{0}, copies{0};
    std::atomic<uint32_t> last_transition{0};      // D3D10/11: the last frame's last scene -> overlay place
    std::atomic<bool> inpass_overlay{false};
    std::atomic<bool> foreign{false};              // a back-buffer write from a list not followed in order
    std::string earlier_effect;                    // an effect ReShade ran on the frame before DLSS5_Feed this frame
    uint64_t fed_at = ~0ull;                       // the present DLSS5_Feed last ran at (the effects after it: not earlier)
    std::shared_mutex pipes_m;
    std::unordered_map<uint64_t, PipeFacts> pipes; // by pipeline (D3D10/11: a state object)
    std::mutex m;                                  // lists' map, frame, retired
    std::unordered_map<command_list*, CapList> lists;   // never erased (threads keep pointers to the entries)
    std::vector<CapRec> frame;                     // D3D12: the executed lists' writes, in the GPU's order
    std::vector<resource> retired;                 // D3D12 copies' earlier images (a recorded list may still copy into
                                                   // one): freed with the device
} cap;

bool cap_is_back(uint64_t h) {
    if (!h) return false;
    for (const auto& b : cap.backs)
        if (b.load(std::memory_order_relaxed) == h) return true;
    return false;
}
bool cap_vulkan() { return cap.api.load(std::memory_order_relaxed) == int(device_api::vulkan); }
bool cap_explicit() {
    const int a = cap.api.load(std::memory_order_relaxed);
    return a == int(device_api::d3d12) || a == int(device_api::vulkan);
}
// The session's device is D3D10, D3D11 or D3D12 (known from its first feed): the events are followed.
bool cap_followed() {
    const int a = cap.api.load(std::memory_order_relaxed);
    return a == int(device_api::d3d10) || a == int(device_api::d3d11) || a == int(device_api::d3d12) || a == int(device_api::vulkan);
}

// The list's state (a thread's last list is kept at hand: the events of one list come from one thread at a time).
CapList* cap_list(command_list* cl) {
    thread_local command_list* last_cl = nullptr;
    thread_local CapList* last_state = nullptr;
    if (cl == last_cl) return last_state;
    std::lock_guard<std::mutex> g(cap.m);
    CapList* s = &cap.lists[cl];
    last_cl = cl;
    last_state = s;
    return s;
}

PipeFacts cap_facts(uint64_t p) {
    std::shared_lock<std::shared_mutex> g(cap.pipes_m);
    const auto it = cap.pipes.find(p);
    if (it != cap.pipes.end()) return it->second;
    PipeFacts unknown;
    if (cap_vulkan()) unknown.depth=unknown.blend=-2;
    return unknown;
}

// A draw on the bound back buffer: a scene write or an overlay.
uint8_t cap_draw_kind(const CapList& s, uint32_t vertices, uint32_t instances, bool indirect) {
    nr::hudcap::Draw d;
    d.dsv = s.dsv;
    const PipeFacts depth = cap_facts(s.depth);
    d.depth = depth.depth_dynamic ? s.dynamic_depth : depth.depth;
    const PipeFacts blend = cap_facts(s.blend);
    d.blend = blend.blend_dynamic ? s.dynamic_blend : blend.blend;
    d.scissor_on = cap_explicit() || cap_facts(s.raster).scissor == 1;   // D3D12 always cuts by its scissor
    d.vp[0] = s.vp.x; d.vp[1] = s.vp.y; d.vp[2] = s.vp.width; d.vp[3] = s.vp.height;
    d.sc[0] = s.scissor.left; d.sc[1] = s.scissor.top; d.sc[2] = s.scissor.right; d.sc[3] = s.scissor.bottom;
    d.vertices = vertices; d.instances = instances; d.indirect = indirect;
    return nr::hudcap::draw_kind(d, cap.back_w.load(std::memory_order_relaxed), cap.back_h.load(std::memory_order_relaxed));
}

// A write of `kind` on back buffer `b` in `cl` (`state`: what D3D12 has it in for that write): first the copy, where
// an overlay follows a scene write (D3D12: also a list's first write, which may follow an earlier list's).
void cap_write(command_list* cl, CapList& s, uint64_t b, uint8_t kind, resource_usage state) {
    const bool explicit_api = cap_explicit();
    if (!explicit_api && cl != cap.immediate.load(std::memory_order_relaxed)) {
        cap.foreign.store(true, std::memory_order_relaxed);   // a deferred context: not in the immediate one's order
        return;
    }
    if (kind == kOverlay && s.last != kOverlay && (s.last == kScene || explicit_api)) {
        const uint32_t place = cap.transitions.fetch_add(1, std::memory_order_relaxed);
        const bool here = explicit_api || place >= cap.last_transition.load(std::memory_order_relaxed);
        const uint64_t h = cap.hudless.load(std::memory_order_acquire);
        if (here && h && !s.in_pass && cap.copies.fetch_add(1, std::memory_order_relaxed) < nr::hudcap::kMaxCopies) {
            hudfix_copy(cl, resource{b}, state, resource{h}, resource_usage::unordered_access);
            std::lock_guard<std::mutex> g(s.m);
            s.recs.push_back({kCopy, b, h});
        }
    }
    if (cap_vulkan() && s.in_pass && kind == kOverlay && s.last == kScene)
        cap.inpass_overlay.store(true, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> g(s.m);
        if (s.recs.size() >= nr::hudcap::kMaxRecs) {   // never read (no feed): kept short, the frame not trusted
            s.recs.clear();
            s.recs.push_back({kLost, b});
        }
        s.recs.push_back({kind, b});
    }
    s.last = kind;
}

bool cap_full_box(const subresource_box* box) {
    return !box || (box->left == 0 && box->top == 0 && box->right >= cap.back_w.load(std::memory_order_relaxed) &&
                    box->bottom >= cap.back_h.load(std::memory_order_relaxed));
}

void on_cap_bind_targets(command_list* cl, uint32_t count, const resource_view* rtvs, resource_view dsv) {
    if (!cl) return;
    if (!cap_followed()) return;
    CapList* s = cap_list(cl);
    s->back = 0;
    s->dsv = dsv.handle != 0;
    device* d = cap.dev.load(std::memory_order_relaxed);
    if (!cap.armed.load(std::memory_order_relaxed) || !d || cl->get_device() != d) return;
    for (uint32_t i = 0; i < count; ++i) {
        if (!rtvs[i].handle) continue;
        const resource r = rs::call(d, &device::get_resource_from_view, rtvs[i]);
        if (cap_is_back(r.handle)) { s->back = r.handle; break; }
    }
}
bool on_cap_begin_pass(command_list* cl, uint32_t count, const render_pass_render_target_desc* rts,
                       const render_pass_depth_stencil_desc* ds, render_pass_flags flags) {
    if (!cl) return false;
    if (!cap_followed()) return false;
    CapList* s = cap_list(cl);
    s->back = 0;
    s->dsv = ds && ds->view.handle;
    const bool can_copy = s->outside_pass && flags == render_pass_flags::none;
    s->outside_pass = false;
    s->in_pass = true;
    device* d = cap.dev.load(std::memory_order_relaxed);
    if (!cap.armed.load(std::memory_order_relaxed) || !d || cl->get_device() != d) return false;
    for (uint32_t i = 0; i < count; ++i) {
        if (!rts[i].view.handle) continue;
        const resource r = rs::call(d, &device::get_resource_from_view, rts[i].view);
        if (!cap_is_back(r.handle)) continue;
        s->back = r.handle;
        if (cap_vulkan() && can_copy && rts[i].load_op == render_pass_load_op::load) {
            const uint64_t h=cap.hudless.load(std::memory_order_acquire);
            const auto desc=rs::call(d,&device::get_resource_desc,r);
            if (h && (desc.usage & resource_usage::copy_source)!=resource_usage::undefined &&
                cap.copies.fetch_add(1,std::memory_order_relaxed)<nr::hudcap::kMaxCopies) {
                hudfix_copy(cl,r,resource_usage::render_target,resource{h},resource_usage::unordered_access);
                std::lock_guard<std::mutex> g(s->m);
                s->recs.push_back({kCopy,r.handle,h});
            }
        }
        if (cap_vulkan() && flags != render_pass_flags::none) {
            std::lock_guard<std::mutex> g(s->m);
            s->recs.push_back({nr::hudcap::kUnknown,r.handle});
        }
        if (rts[i].load_op == render_pass_load_op::clear || (cap_vulkan() && rts[i].load_op == render_pass_load_op::discard)) cap_write(cl, *s, r.handle, kScene, resource_usage::render_target);
        break;
    }
    return false;
}
bool on_cap_end_pass(command_list* cl) {
    if (!cl) return false;
    if (!cap_followed()) return false;
    CapList* s = cap_list(cl);
    s->in_pass = false;
    s->outside_pass = false;   // this event may precede NextSubpass, not EndRenderPass
    s->back = 0;
    return false;
}
void on_cap_bind_pipeline(command_list* cl, pipeline_stage stages, pipeline p) {
    if (!cl) return;
    const uint32_t st = uint32_t(stages);
    constexpr uint32_t want = uint32_t(pipeline_stage::depth_stencil) | uint32_t(pipeline_stage::output_merger) |
                              uint32_t(pipeline_stage::rasterizer);
    if (!(st & want) || !cap_followed()) return;
    CapList* s = cap_list(cl);
    if (st & uint32_t(pipeline_stage::depth_stencil)) s->depth = p.handle;
    if (st & uint32_t(pipeline_stage::output_merger)) s->blend = p.handle;
    if (st & uint32_t(pipeline_stage::rasterizer)) s->raster = p.handle;
}
void on_cap_states(command_list* cl, uint32_t count, const dynamic_state* states, const uint32_t* values) {
    if (!cl) return;
    if (!cap_vulkan()) return;
    CapList* s = cap_list(cl);
    for (uint32_t i=0;i<count;++i)
        if (states[i] == dynamic_state::depth_enable) s->dynamic_depth = values[i] ? 1 : 0;
        else if (states[i] == dynamic_state::blend_enable) s->dynamic_blend = values[i] ? 1 : 0;
}
void on_cap_barrier(command_list* cl, uint32_t count, const resource* resources,
                    const resource_usage* before, const resource_usage* after) {
    if (!cl) return;
    if (!cl || !cap_vulkan() || !cap.armed.load(std::memory_order_relaxed) || cl->get_device()!=cap.dev.load()) return;
    CapList* s=cap_list(cl);
    if (s->in_pass) return;
    for(uint32_t i=0;i<count;++i)
        if(before[i]!=after[i]) s->outside_pass=true;   // a layout change cannot occur inside a render pass

}
void on_cap_viewports(command_list* cl, uint32_t first, uint32_t count, const viewport* v) {
    if (!cl) return;
    if (first == 0 && count && cap_followed()) cap_list(cl)->vp = v[0];
}
void on_cap_scissors(command_list* cl, uint32_t first, uint32_t count, const rect* r) {
    if (!cl) return;
    if (first == 0 && count && cap_followed()) cap_list(cl)->scissor = r[0];
}
bool on_cap_draw(command_list* cl, uint32_t vertices, uint32_t instances, uint32_t, uint32_t) {
    if (!cl) return false;
    if (!cap.armed.load(std::memory_order_relaxed)) return false;
    CapList* s = cap_list(cl);
    if (s->back) cap_write(cl, *s, s->back, cap_draw_kind(*s, vertices, instances, false), resource_usage::render_target);
    return false;
}
bool on_cap_draw_indexed(command_list* cl, uint32_t indices, uint32_t instances, uint32_t, int32_t, uint32_t) {
    if (!cl) return false;
    return on_cap_draw(cl, indices, instances, 0, 0);
}
bool on_cap_indirect(command_list* cl, indirect_command type, resource, uint64_t, uint32_t, uint32_t) {
    if (!cl) return false;
    if (!cap.armed.load(std::memory_order_relaxed) || (type != indirect_command::draw && type != indirect_command::draw_indexed))
        return false;
    CapList* s = cap_list(cl);
    if (s->back) cap_write(cl, *s, s->back, cap_draw_kind(*s, 0, 0, true), resource_usage::render_target);
    return false;
}
bool on_cap_clear(command_list* cl, resource_view rtv, const float*, uint32_t rects, const rect*) {
    if (!cl) return false;
    device* d = cap.dev.load(std::memory_order_relaxed);
    if (!cap.armed.load(std::memory_order_relaxed) || !d || cl->get_device() != d) return false;
    const resource r = rs::call(d, &device::get_resource_from_view, rtv);
    if (cap_is_back(r.handle))
        cap_write(cl, *cap_list(cl), r.handle, rects ? kOverlay : kScene, resource_usage::render_target);
    return false;
}
void cap_copy_into(command_list* cl, resource dest, bool whole, resource_usage state = resource_usage::copy_dest) {
    if (!cl) return;
    if (!cap.armed.load(std::memory_order_relaxed)) return;
    if (cap_vulkan()) cap_list(cl)->outside_pass=true;   // Vulkan copy/resolve commands are outside render passes
    if (!cap_is_back(dest.handle)) return;
    cap_write(cl, *cap_list(cl), dest.handle, whole ? kScene : kOverlay, state);
}
bool on_cap_copy_resource(command_list* cl, resource, resource dest) {
    if (!cl) return false; cap_copy_into(cl, dest, true); return false; }
bool on_cap_copy_texture(command_list* cl, resource, uint32_t, const subresource_box*, resource dest, uint32_t,
                         const subresource_box* dest_box, filter_mode) {
    if (!cl) return false;
    cap_copy_into(cl, dest, cap_full_box(dest_box));
    return false;
}
bool on_cap_copy_buffer(command_list* cl, resource, uint64_t, uint32_t, uint32_t, resource dest, uint32_t,
                        const subresource_box* dest_box) {
    if (!cl) return false;
    cap_copy_into(cl, dest, cap_full_box(dest_box));
    return false;
}
bool on_cap_resolve(command_list* cl, resource, uint32_t, const subresource_box* src_box, resource dest, uint32_t,
                    uint32_t x, uint32_t y, uint32_t, format) {
    if (!cl) return false;
    cap_copy_into(cl, dest, x == 0 && y == 0 && cap_full_box(src_box), resource_usage::resolve_dest);
    return false;
}
// D3D10/11's UpdateSubresource (a device's event): on the immediate context.
bool on_cap_update(device* d, const subresource_data&, resource dest, uint32_t, const subresource_box* box) {
    command_list* imm = cap.immediate.load(std::memory_order_relaxed);
    if (!imm || d != cap.dev.load(std::memory_order_relaxed) || cap_explicit()) return false;
    cap_copy_into(imm, dest, cap_full_box(box));
    return false;
}
void on_cap_execute(command_queue*, command_list* cl) {
    if (!cl) return;
    if (!cap.armed.load(std::memory_order_relaxed)) return;
    if (!cap_explicit()) return;
    CapList* s = cap_list(cl);
    std::lock_guard<std::mutex> g(cap.m);
    // its records stay until the list is reset: executed again, its copies run again
    std::lock_guard<std::mutex> sg(s->m);
    if (cap.frame.size() < 16384) cap.frame.insert(cap.frame.end(), s->recs.begin(), s->recs.end());
}
void on_cap_execute_secondary(command_list*, command_list* secondary) {
    if (!secondary) return;
    if (!cap.armed.load(std::memory_order_relaxed)) return;
    // a bundle's (D3D12) or deferred context's (D3D10/11) writes are not followed: they make the frame not trusted
    CapList* s = cap_list(secondary);
    std::lock_guard<std::mutex> sg(s->m);
    if (!s->recs.empty()) cap.foreign.store(true, std::memory_order_relaxed);
}
// D3D12's Reset: the list starts again. D3D10/11 (ClearState): its bindings only, the frame's writes stay.
void on_cap_reset_list(command_list* cl) {
    if (!cl) return;
    if (!cap_followed()) return;
    if (cap_explicit()) cap_list(cl)->reset();
    else cap_list(cl)->reset_bindings();
}
void on_cap_destroy_list(command_list* cl) {
    if (!cl) return;
    nr::gpu::reset(cl);
    std::lock_guard<std::mutex> g(cap.m);
    const auto it = cap.lists.find(cl);
    if (it != cap.lists.end()) it->second.reset();
}
void on_cap_init_pipeline(device* dev, pipeline_layout, uint32_t count, const pipeline_subobject* so, pipeline p) {
    PipeFacts f;
    if (dev->get_api()==device_api::vulkan) f.depth=f.blend=-2;
    bool any = false;
    for (uint32_t i = 0; i < count; ++i) {
        if (!so[i].data) continue;
        switch (so[i].type) {
        case pipeline_subobject_type::blend_state:
            f.blend = static_cast<const blend_desc*>(so[i].data)->blend_enable[0] ? 1 : 0; any = true; break;
        case pipeline_subobject_type::rasterizer_state:
            f.scissor = static_cast<const rasterizer_desc*>(so[i].data)->scissor_enable ? 1 : 0; any = true; break;
        case pipeline_subobject_type::depth_stencil_state:
            f.depth = static_cast<const depth_stencil_desc*>(so[i].data)->depth_enable ? 1 : 0; any = true; break;
        default: break;
        }
    }
    for (uint32_t i=0;i<count;++i) if (so[i].type==pipeline_subobject_type::dynamic_pipeline_states && so[i].data) {
        const auto* states=static_cast<const dynamic_state*>(so[i].data);
        for(uint32_t j=0;j<so[i].count;++j) {
            f.depth_dynamic |= states[j]==dynamic_state::depth_enable;
            f.blend_dynamic |= states[j]==dynamic_state::blend_enable;
        }
    }
    if (!any) return;
    std::unique_lock<std::shared_mutex> g(cap.pipes_m);
    cap.pipes[p.handle] = f;
}
void on_cap_destroy_pipeline(device*, pipeline p) {
    std::unique_lock<std::shared_mutex> g(cap.pipes_m);
    cap.pipes.erase(p.handle);
}
// The back buffers HUD FIX's capture looks for (every swap chain's: the session's device is known at its first feed).
void cap_swapchain(swapchain* sc, bool add) {
    device* d = sc->get_device();
    const uint32_t n = sc->get_back_buffer_count();
    for (uint32_t i = 0; i < n; ++i) {
        const resource r = rs::call(sc, &swapchain::get_back_buffer, i);
        if (!r.handle) continue;
        if (add && i == 0) {
            const resource_desc desc = rs::call(d, &device::get_resource_desc, r);
            cap.back_w.store(desc.texture.width);
            cap.back_h.store(desc.texture.height);
        }
        for (auto& b : cap.backs) {
            uint64_t want = add ? 0 : r.handle;
            if (add && b.load() == r.handle) break;
            if (b.compare_exchange_strong(want, add ? r.handle : 0)) break;
        }
    }
}
void on_cap_destroy_swapchain(swapchain* sc, bool) { cap_swapchain(sc, false); }

// The frame's verdict at its feed (`colour` the back buffer fed, nr_hud_capture.hpp verdict); its writes are taken (the
// next frame starts empty).
using CapVerdict = nr::hudcap::Verdict;
CapVerdict cap_verdict(uint64_t colour, std::string& why) {
    std::vector<CapRec> recs;
    {
        std::lock_guard<std::mutex> g(cap.m);
        if (cap_explicit()) recs.swap(cap.frame);
        else if (command_list* imm = cap.immediate.load()) {
            CapList& s = cap.lists[imm];
            std::lock_guard<std::mutex> sg(s.m);
            recs.swap(s.recs);
            s.last = 0;
        }
    }
    const uint32_t places = cap.transitions.exchange(0);
    cap.last_transition.store(places ? places - 1 : 0);
    cap.copies.store(0);
    const std::string earlier = cap.earlier_effect;
    cap.earlier_effect.clear();
    cap.fed_at = presents;
    const CapVerdict v = nr::hudcap::verdict(recs, colour, cap.foreign.exchange(false), cap.hudless.load(), why);
    const bool inpass=cap.inpass_overlay.exchange(false);
    if (v==CapVerdict::kMissed && cap_vulkan() && inpass)
        why="the HUD followed scene draws without a capturable render-pass boundary";
    if (v == CapVerdict::kCaptured && !earlier.empty()) {
        why = earlier + " runs before DLSS5_Feed (it changes the frame after the copy): move DLSS5_Feed above it";
        return CapVerdict::kMissed;
    }
    return v;
}

// The images and the stage go (the device going, a new size or format): after the GPU is done with them. D3D12's
// capture image is kept until the device goes (`final`): a list the game recorded may still copy into it.
void hudfix_release(bool keep_stage, bool final = false) {
    HudFixState& H = hudfix;
    hudfix_ring_release();
    const bool any = H.back.handle || H.out.handle || H.stats.handle ||
                     H.hudless.handle || (!keep_stage && H.stage);
    if (any && session && !session->wait_idle()) {
        // NR's GPU work did not finish in time: nothing it may still use is freed (kept for the run; said once)
        static bool said = false;
        if (!said) { said = true; log("[nr] HUD FIX: NR's GPU work did not finish in time; its images are kept, not freed"); }
        cap.hudless.store(0);
        for (resource* r : {&H.back, &H.out, &H.stats, &H.hudless}) *r = {};
        if (!keep_stage) (void)H.stage.release();
        H.dev = nullptr;
        H.w = H.h = 0;
        return;
    }
    cap.hudless.store(0);
    if (H.dev && H.hudless.handle && !final && (H.dev->get_api() == device_api::d3d12 || H.dev->get_api() == device_api::vulkan)) {
        std::lock_guard<std::mutex> g(cap.m);
        cap.retired.push_back(H.hudless);
        H.hudless = {};
    }
    if (H.dev)
        for (resource* r : {&H.back, &H.out, &H.stats, &H.hudless})
            if (r->handle) retire_effect_resource(H.dev, *r);
    if (H.dev && final) {
        std::lock_guard<std::mutex> g(cap.m);
        for (const resource& r : cap.retired) retire_effect_resource(H.dev, r);
        cap.retired.clear();
    }
    for (resource* r : {&H.back, &H.out, &H.stats, &H.hudless}) *r = {};
    if (!keep_stage) { H.stage.reset(); H.stage_failed = false; }
    H.dev = nullptr;
    H.w = H.h = 0;
}

// The images for a w x h back buffer of format `f`, every one storage + sampled + copied, kept unordered_access.
bool hudfix_ensure(device* dev, unsigned w, unsigned h, format f) {
    HudFixState& H = hudfix;
    const format typed = format_to_default_typed(f, 0);   // a storage view: never sRGB (the copies move the bits)
    if (H.dev == dev && H.back.handle && H.w == w && H.h == h && H.fmt == typed) return true;
    if (H.failed && H.dev == nullptr && H.w == w && H.h == h && H.fmt == typed) return false;
    hudfix_release(H.stage && H.dev == dev);
    const resource_usage all = resource_usage::shader_resource | resource_usage::unordered_access |
                               resource_usage::copy_source | resource_usage::copy_dest;
    const auto make = [&](unsigned width, unsigned height, format fm, resource* r) {
        return make_resource(dev, resource_desc(width, height, 1, 1, fm, 1, memory_heap::gpu_only, all), nullptr,
                                    resource_usage::unordered_access, r);
    };
    if (!make(w, h, typed, &H.back) || !make(w, h, typed, &H.out) || !make(w, h, typed, &H.hudless) ||
        !make(kHudfixStatsW, kHudfixStatsH, format::r32_uint, &H.stats)) {
        for (resource* r : {&H.back, &H.out, &H.stats, &H.hudless})
            if (r->handle) retire_effect_resource(dev, *r);
        for (resource* r : {&H.back, &H.out, &H.stats, &H.hudless}) *r = {};
        H.failed = true;
        H.w = w; H.h = h; H.fmt = typed;
        hudfix_say("its images (format " + std::to_string(unsigned(typed)) + ", storage) could not be made; it does not run");
        return false;
    }
    H.dev = dev; H.w = w; H.h = h; H.fmt = typed;
    H.failed = false;
    cap.hudless.store(H.hudless.handle, std::memory_order_release);
    return true;
}

// A layer that shows its frames late: frame reuse, Bidirectional (either kind)
bool layers_reuse_late() {
    const auto late = [](bool on, uint32_t mode) { return on && !nr::frame_reuse::mode_uni(mode); };
    if (!layered) return renodx_on ? late(config.renodx.values.frame_reuse, config.renodx.values.frame_reuse_mode)
                                   : late(config.frame_reuse, config.frame_reuse_mode);
    return std::any_of(layers_now.begin(), layers_now.end(), [&](const AddonLayer& l) {
        return l.renodx ? late(l.rdx.values.frame_reuse, l.rdx.values.frame_reuse_mode) : late(l.cfg.frame_reuse, l.cfg.frame_reuse_mode);
    });
}

// This frame's plan from [HudFix] Mode and the capture (`api` the device's; the capture is armed for the next frame).
HudPlan hudfix_plan(device* dev, command_list* cl, uint64_t colour) {
    const uint32_t mode = chain.hud.mode;
    const device_api api = dev->get_api();
    const bool can_capture = api == device_api::d3d10 || api == device_api::d3d11 || api == device_api::d3d12 || api == device_api::vulkan;
    const bool armed_before = cap.armed.load();
    cap.dev.store(dev);
    cap.api.store(int(api));
    if (api == device_api::d3d10 || api == device_api::d3d11) cap.immediate.store(cl);
    cap.armed.store(can_capture && cap_registered && (mode == 1 || mode == 3));
    HudPlan p;
    std::string why;
    CapVerdict v = CapVerdict::kMissed;
    const char* const restart = NR_N("on the ReShade route the capture is set up as the game starts: start it with HUD FIX on");
    if (armed_before && cap.armed.load()) v = cap_verdict(colour, why);
    else if (can_capture && !cap_registered) why = restart;
    else {
        why = NR_N("it starts with the next frame");
        if (armed_before) (void)cap_verdict(colour, why);   // switched off: its writes go
    }
    {   // Captured greyed or not (the page)
        const ULONGLONG now_ms = GetTickCount64();
        std::string grey;
        if (!can_capture) grey = NR_N("the capture before the HUD does not follow this game's API");
        else if (!cap_registered) grey = restart;
        else if (!cap.armed.load()) hudfix.cap_watched = 0;
        else {
            if (!hudfix.cap_watched) hudfix.cap_watched = now_ms;
            if (v == CapVerdict::kCaptured) { hudfix.cap_seen = now_ms; hudfix.cap_why.clear(); }
            else if (now_ms - hudfix.cap_watched > 2000 && (!hudfix.cap_seen || now_ms - hudfix.cap_seen > 2000))
                hudfix.cap_why = why.empty() ? std::string(NR_N("no frame before the HUD was found in this game")) : why;
        }
        if (grey.empty()) grey = hudfix.cap_why;
        std::lock_guard<std::mutex> g(hudfix.now_m);
        hudfix.why_captured = grey;
    }
    switch (mode) {
    case 1:   // Auto
        p.run = p.captured = v == CapVerdict::kCaptured;
        hudfix_now(p.captured ? "captured before the HUD"
                   : can_capture ? "nothing this frame: " + why
                                 : "nothing: Captured does not run on this graphics API");
        break;
    case 3:   // Captured
        p.run = p.captured = v == CapVerdict::kCaptured;
        hudfix_now(!can_capture ? "nothing: Captured does not run on this graphics API"
                   : p.captured ? "captured before the HUD" : "nothing this frame: " + why);
        break;
    case 2:
        hudfix_now("nothing: this route has no frame generation's frames");
        break;
    default:
        hudfix_now(chain.hud.estimated_asked ? "off: Estimated is switched off in this version" : "off");
        break;
    }
    return p;
}

// Before the layers: the frame kept (the back buffer, render_target); for the capture, the copy put in its place.
bool hudfix_begin(device* dev, command_list* cl, resource colour, unsigned w, unsigned h, format f, const HudPlan& p) {
    const uint32_t mode = chain.hud.mode;
    if (mode != 1 && mode != 3) {
        if (hudfix.back.handle) hudfix_release(true);   // switched off: the images go, the stage stays
        return false;
    }
    if (!hudfix_ensure(dev, w, h, f)) return false;
    HudFixState& H = hudfix;
    const resource_usage rt = resource_usage::render_target, ua = resource_usage::unordered_access;
    // (frame reuse shows frames late: every Present's frame as drawn and HUD-less copy kept for the Presents that show it, by
    // the Present - one without a capture marked so: its picture keeps the HUD it was drawn with)
    const bool ring = layers_reuse_late();
    if (ring && (!H.ring_dev || H.ring_dev != dev)) {
        hudfix_ring_release();
        const resource_desc bd = rs::call(dev, &device::get_resource_desc, H.back);
        bool made = true;
        for (int i = 0; i < 4 && made; ++i)
            for (resource* r : {&H.ring_back[i], &H.ring_hudless[i]})
                made = made && make_resource(dev, bd, nullptr, resource_usage::unordered_access, r);
        if (made) H.ring_dev = dev;
        else { H.ring_dev = dev; hudfix_ring_release(); hudfix_say("the copies of the frames frame reuse shows late could not be made"); }
    } else if (!ring && H.ring_dev) hudfix_ring_release();
    const uint64_t tag = frame_tag_now();   // (this Present's picture: the stage's tag; 0 none)
    const uint32_t sl = uint32_t(tag % 4);
    if (ring && H.ring_dev && tag) { H.ring_frame[sl] = tag; H.ring_captured[sl] = false; }
    if (!p.run) return false;
    if (ring && !H.ring_dev) {   // (no ring: a late picture could not be composed with its own frame - the HUD stays drawn in)
        hudfix_now("nothing this frame: the copies of the frames frame reuse shows late could not be made");
        return false;
    }
    hudfix_copy(cl, colour, rt, H.back, ua);
    if (ring && H.ring_dev && tag) {
        hudfix_copy(cl, H.back, ua, H.ring_back[sl], ua);
        if (p.captured) hudfix_copy(cl, H.hudless, ua, H.ring_hudless[sl], ua);
        H.ring_captured[sl] = p.captured;
    }
    if (p.captured) hudfix_copy(cl, H.hudless, ua, colour, rt);
    return true;
}

// The dispatches, the images as `image` gives them.
template <class ImageOf>
bool hudfix_record(VkCommandBuffer vk, const nr::HostDevice& host, const ImageOf& image, const HudPlan& p) {
    HudFixState& H = hudfix;
    namespace w2 = nr::wilsjo2;
    if (!H.stage) {
        if (H.stage_failed) return false;
        try {
            H.stage = std::make_unique<w2::Stage>(host, std::string(nr::pe::module_folder()) + "\\dlssnr-amd\\shaders\\wilsjo2");
        } catch (const std::exception& x) {
            H.stage_failed = true;
            hudfix_say(std::string("its programs could not be made: ") + x.what());
            return false;
        }
    }
    const w2::Image back = image(H.back), out = image(H.out), stats = image(H.stats), hudless = image(H.hudless);
    for (const w2::Image* i : {&back, &out, &stats, &hudless})
        if (!i->image || !i->format) { hudfix_say("an image of its could not be seen in Vulkan; it does not run"); return false; }
    for (const w2::Image* i : {&out, &stats}) {
        if (i->layout != VK_IMAGE_LAYOUT_GENERAL) {
            hudfix_say("an image of its is not in a storage layout (" + std::to_string(unsigned(i->layout)) + "); it does not run");
            return false;
        }
        if (i->usage && !(i->usage & VK_IMAGE_USAGE_STORAGE_BIT)) {
            hudfix_say("an image of its has no storage use; it does not run");
            return false;
        }
    }
    const auto run = [&](uint32_t mode, uint32_t source, const w2::Image& t0, const w2::Image* t1, const w2::Image* t2,
                         const w2::Image* t3, const w2::Image& u0, uint32_t width, uint32_t height) {
        w2::Dispatch d;
        d.t0 = t0;
        if (t1) d.t1 = *t1;
        if (t2) d.t2 = *t2;
        if (t3) d.t3 = *t3;
        d.u0 = u0;
        d.u1 = stats;
        d.constants = w2::hudfix_constants(mode, width, height, source, chain.hud.show_mask);
        H.stage->record(vk, d);
    };
    try {
        run(w2::kHudClear, 2, back, nullptr, nullptr, nullptr, out, 1, 1);
        if (p.captured) {   // the frame against its copy before the HUD
            run(w2::kHudCount, 2, back, &hudless, nullptr, nullptr, out, H.w, H.h);
            run(w2::kHudCompose, 2, back, &hudless, &out, &back, out, H.w, H.h);   // (t3: no UI alpha is read)
        } else {
            return false;   // no captured frame: HUD FIX does not run
        }
    } catch (const std::exception& x) {
        hudfix_say(std::string("recording failed: ") + x.what());
        return false;
    }
    return true;
}

// The game's queue for the session's own submits (the builds' weight uploads too, on their thread). They go through ReShade's
// Vulkan layer, whose queue calls hold ReShade's queue lock while they call down; with Even frame pacing on, the call down
// takes ours (pace::hk_submit). Ours taken around them first (set_vulkan_queue does once the queue locks are on, as the .asi
// route needs) takes the two the other way round from the game's submits: a build and the game's submit then wait for each
// other for ever. So none of ours around them: ReShade's lock serialises them, ours is taken below it.
void vk_session_queue(nr::pe::Session& s, VkQueue queue, uint32_t family) {
    s.set_vulkan_queue(queue, family);
    s.set_queue_lock(nullptr, nullptr);
}

// The session's word on the game's Vulkan device before a raw recording of ours (HUD FIX's, the HDR10 conversion's, the
// comparison's): a run tells it too (run_one), but such a recording can come first - a wilsjo2 layer on an HDR10 swap chain
// converts its frame before its first run. False: the game's device or a queue of it was not seen.
bool vk_session_device(device* dev) {
    auto h = nr::pe::vkdevice::handles();
    h.device = reinterpret_cast<VkDevice>(static_cast<uintptr_t>(dev->get_native()));
    VkQueue queue{}; uint32_t family{};
    if (!session || !h.valid() || !nr::pe::vkdevice::queue_for(h.device, &queue, &family)) return false;
    vk_session_queue(*session, queue, family);
    session->set_vulkan_handles(h);
    return true;
}

// After the layers: their answer (the back buffer) composed over the kept frame and put back.
bool hudfix_end(device* dev, command_list* cl, resource colour, const HudPlan& p_now) {
    HudFixState& H = hudfix;
    if (!H.back.handle || !session) return false;
    // frame reuse showed the frame `lag` Presents back: composed with that frame's pair (its own HUD, its own HUD-less copy)
    HudPlan p = p_now;
    struct RingSwap {
        HudFixState& H; int slot = -1;
        ~RingSwap() { if (slot >= 0) { std::swap(H.back, H.ring_back[slot]); std::swap(H.hudless, H.ring_hudless[slot]); } }
    } swap{H};
    if (const uint64_t shown = H.ring_dev ? frame_tag_shown() : 0; shown && shown != frame_tag_now()) {   // (a late picture: its tag)
        const uint32_t sl = uint32_t(shown % 4);
        if (H.ring_frame[sl] != shown || !H.ring_back[sl].handle) {
            hudfix_now("nothing this frame: the frame frame reuse shows was not kept");
            return false;
        }
        if (!H.ring_captured[sl]) return false;   // (that frame ran with the HUD it was drawn with: its picture has it)
        std::swap(H.back, H.ring_back[sl]); std::swap(H.hudless, H.ring_hudless[sl]); swap.slot = int(sl);
        p.captured = true;
    } else if (!p_now.run) return false;   // (a picture on time: nothing of this Present's to compose)
    const resource_usage rt = resource_usage::render_target, ua = resource_usage::unordered_access;
    hudfix_copy(cl, colour, rt, H.out, ua);
    bool recorded = false;
    switch (dev->get_api()) {
    case device_api::d3d10:
    case device_api::d3d11:
        recorded = session->record_raw_d3d11(reinterpret_cast<IUnknown*>(dev->get_native()),
            [&](VkCommandBuffer vk, const nr::HostDevice& host, const nr::pe::Session::RawLookup11& lookup) {
                const auto image = [&](resource r) {
                    const auto i = lookup(reinterpret_cast<IUnknown*>(r.handle));
                    nr::wilsjo2::Image o;
                    o.image = i.image; o.format = i.format; o.width = i.width; o.height = i.height; o.layout = i.layout;
                    o.usage = i.usage;
                    return o;
                };
                return hudfix_record(vk, host, image, p);
            });
        break;
    case device_api::d3d12:
        recorded = session->record_raw(reinterpret_cast<ID3D12Device*>(dev->get_native()),
            reinterpret_cast<ID3D12GraphicsCommandList*>(cl->get_native()),
            [&](VkCommandBuffer vk, const nr::HostDevice& host, const nr::pe::Session::RawLookup& lookup) {
                return hudfix_record(vk, host, [&](resource r) {
                    const auto i = lookup(reinterpret_cast<ID3D12Resource*>(r.handle), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true);
                    nr::wilsjo2::Image o;
                    o.image = i.image; o.format = i.format; o.width = i.width; o.height = i.height; o.layout = i.layout;
                    o.usage = i.usage;
                    return o;
                }, p);
            });
        break;
    case device_api::vulkan:
        recorded = vk_session_device(dev) && session->record_raw_vk(reinterpret_cast<VkCommandBuffer>(static_cast<uintptr_t>(cl->get_native())),
            [&](VkCommandBuffer vk, const nr::HostDevice& host) {
                return hudfix_record(vk, host, [&](resource r) {
                    const resource_desc d = rs::call(dev, &device::get_resource_desc, r);
                    nr::wilsjo2::Image o;
                    o.image = (VkImage)r.handle;
                    o.format = vk_format_of(static_cast<DXGI_FORMAT>(d.texture.format));
                    o.width = d.texture.width; o.height = d.texture.height;
                    o.layout = VK_IMAGE_LAYOUT_GENERAL;   // unordered_access, as ReShade's barriers leave it
                    return o;
                }, p);
            });
        break;
    default:
        break;
    }
    if (H.stage) H.stage->end_recording();
    if (!recorded) {
        // the layers' answer stays as it is - unless it was made on the copy without the HUD: then the frame as the
        // game drew it goes back (its HUD with it), without NR this frame
        if (p.captured) hudfix_copy(cl, H.back, ua, colour, rt);
        hudfix_now(std::string("nothing this frame: its composition could not be recorded") + (H.said.empty() ? "" : " (" + H.said + ")"));
        return true;
    }
    hudfix_copy(cl, H.out, ua, colour, rt);
    H.said.clear();
    return true;
}

// One recording of our own passes as raw Vulkan through the session, on images made through ReShade (kept
// unordered_access): `rec(vk, host, image_of)` with image_of(resource) -> nr::wilsjo2::Image (D3D12 resources looked up
// in UNORDERED_ACCESS). As HUD FIX's recording (hudfix_end); for the comparison's fitted view and the HDR10 conversion.
template <class Rec>
bool raw_pass(device* dev, command_list* cl, Rec&& rec) {
    namespace w2 = nr::wilsjo2;
    switch (dev->get_api()) {
    case device_api::d3d10:
    case device_api::d3d11:
        return session->record_raw_d3d11(reinterpret_cast<IUnknown*>(dev->get_native()),
            [&](VkCommandBuffer vk, const nr::HostDevice& host, const nr::pe::Session::RawLookup11& lookup) {
                return rec(vk, host, [&](resource r) {
                    const auto i = lookup(reinterpret_cast<IUnknown*>(r.handle));
                    w2::Image o;
                    o.image = i.image; o.format = i.format; o.width = i.width; o.height = i.height; o.layout = i.layout;
                    o.usage = i.usage;
                    return o;
                });
            });
    case device_api::d3d12:
        return session->record_raw(reinterpret_cast<ID3D12Device*>(dev->get_native()),
            reinterpret_cast<ID3D12GraphicsCommandList*>(cl->get_native()),
            [&](VkCommandBuffer vk, const nr::HostDevice& host, const nr::pe::Session::RawLookup& lookup) {
                return rec(vk, host, [&](resource r) {
                    const auto i = lookup(reinterpret_cast<ID3D12Resource*>(r.handle), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true);
                    w2::Image o;
                    o.image = i.image; o.format = i.format; o.width = i.width; o.height = i.height; o.layout = i.layout;
                    o.usage = i.usage;
                    return o;
                });
            });
    case device_api::vulkan:
        return vk_session_device(dev) && session->record_raw_vk(reinterpret_cast<VkCommandBuffer>(static_cast<uintptr_t>(cl->get_native())),
            [&](VkCommandBuffer vk, const nr::HostDevice& host) {
                return rec(vk, host, [&](resource r) {
                    const resource_desc d = rs::call(dev, &device::get_resource_desc, r);
                    w2::Image o;
                    o.image = (VkImage)r.handle;
                    o.format = vk_format_of(static_cast<DXGI_FORMAT>(d.texture.format));
                    o.width = d.texture.width; o.height = d.texture.height;
                    o.layout = VK_IMAGE_LAYOUT_GENERAL;   // unordered_access, as ReShade's barriers leave it
                    return o;
                });
            });
    default:
        return false;
    }
}

// ---- [Inspect] side by side, the whole frame in each half (Zoom below 2) ------------------------------------------
// Copies cannot scale (ReShade copies regions of one size on every API), so this one view is a pass of its own:
// wilsjo2_inspect.comp (as the .asi's comparison) recorded as raw Vulkan through the session, as HUD FIX's passes are,
// on images made through ReShade (storage + sampled + copied, kept unordered_access). Zoom 2 stays the copies'
// (inspect_show: the frame's middle half at 1:1, which is what the pass gives at 2 too).
struct InspectFit {
    device* dev = nullptr;
    resource off{}, on{}, out{};
    unsigned w = 0, h = 0;
    format fmt{};
    bool failed = false;
    std::unique_ptr<nr::wilsjo2::Stage> stage;
    bool stage_failed = false;
    std::string said;
};
InspectFit inspect_fit{};

void inspect_fit_say(const std::string& why) {
    if (why == inspect_fit.said) return;
    inspect_fit.said = why;
    log("[nr] NR comparison (side by side, fitted): %s", why.c_str());
}

void inspect_fit_release(bool keep_stage) {
    InspectFit& F = inspect_fit;
    const bool any = F.off.handle || F.on.handle || F.out.handle || (!keep_stage && F.stage);
    if (any && session && !session->wait_idle()) {   // NR's GPU work did not finish in time: nothing it may use is freed
        for (resource* r : {&F.off, &F.on, &F.out}) *r = {};
        if (!keep_stage) (void)F.stage.release();
        F.dev = nullptr;
        F.w = F.h = 0;
        return;
    }
    if (F.dev)
        for (resource* r : {&F.off, &F.on, &F.out})
            if (r->handle) retire_effect_resource(F.dev, *r);
    for (resource* r : {&F.off, &F.on, &F.out}) *r = {};
    if (!keep_stage) { F.stage.reset(); F.stage_failed = false; }
    F.dev = nullptr;
    F.w = F.h = 0;
}

bool inspect_fit_ensure(device* dev, unsigned w, unsigned h, format f) {
    InspectFit& F = inspect_fit;
    const format typed = format_to_default_typed(f, 0);   // a storage view: never sRGB (the copies move the bits)
    if (F.dev == dev && F.off.handle && F.w == w && F.h == h && F.fmt == typed) return true;
    if (F.failed && F.dev == nullptr && F.w == w && F.h == h && F.fmt == typed) return false;
    inspect_fit_release(F.stage && F.dev == dev);
    const resource_usage all = resource_usage::shader_resource | resource_usage::unordered_access |
                               resource_usage::copy_source | resource_usage::copy_dest;
    const auto make = [&](resource* r) {
        return make_resource(dev, resource_desc(w, h, 1, 1, typed, 1, memory_heap::gpu_only, all), nullptr,
                                    resource_usage::unordered_access, r);
    };
    if (!make(&F.off) || !make(&F.on) || !make(&F.out)) {
        for (resource* r : {&F.off, &F.on, &F.out}) { if (r->handle) retire_effect_resource(dev, *r); *r = {}; }
        F.failed = true;
        F.w = w; F.h = h; F.fmt = typed;
        inspect_fit_say("its images (format " + std::to_string(unsigned(typed)) + ", storage) could not be made");
        return false;
    }
    F.dev = dev; F.w = w; F.h = h; F.fmt = typed;
    F.failed = false;
    return true;
}

// The back buffer (render_target) shown side by side from `off` (inspect_copies.off, copy_dest) and itself, the whole
// frame in each half at Zoom `zoom`. False when the pass could not run (the caller shows the copies' view instead).
bool inspect_fit_show(device* dev, command_list* cl, resource colour, resource off, const nr::pe::InspectConfig& ic,
                      unsigned w, unsigned h, format f) {
    InspectFit& F = inspect_fit;
    if (!session || !inspect_fit_ensure(dev, w, h, f)) return false;
    const resource_usage rt = resource_usage::render_target, ua = resource_usage::unordered_access,
                         cd = resource_usage::copy_dest;
    hudfix_copy(cl, off, cd, F.off, ua);
    hudfix_copy(cl, colour, rt, F.on, ua);
    namespace w2 = nr::wilsjo2;
    const auto record = [&](VkCommandBuffer vk, const nr::HostDevice& host, const auto& image) {
        if (!F.stage) {
            if (F.stage_failed) return false;
            try {
                F.stage = std::make_unique<w2::Stage>(host, std::string(nr::pe::module_folder()) + "\\dlssnr-amd\\shaders\\wilsjo2");
            } catch (const std::exception& x) {
                F.stage_failed = true;
                inspect_fit_say(std::string("its program could not be made: ") + x.what());
                return false;
            }
        }
        w2::Dispatch d;
        d.t0 = image(F.off);
        d.t1 = image(F.on);
        d.u0 = image(F.out);
        for (const w2::Image* i : {&d.t0, &d.t1, &d.u0})
            if (!i->image || !i->format) { inspect_fit_say("an image of its could not be seen in Vulkan"); return false; }
        if (d.u0.layout != VK_IMAGE_LAYOUT_GENERAL) { inspect_fit_say("its output is not in a storage layout"); return false; }
        if (d.u0.usage && !(d.u0.usage & VK_IMAGE_USAGE_STORAGE_BIT)) { inspect_fit_say("its output has no storage use"); return false; }
        d.constants.mode = w2::kInspect;
        d.constants.width = w;
        d.constants.height = h;
        d.constants.compare_mode = 1u;
        d.constants.compare_zoom = std::clamp(ic.zoom, 1.0f, 2.0f);
        d.constants.compare_swap = ic.swap ? 1u : 0u;
        d.constants.apply_model = 1u;
        try {
            F.stage->record(vk, d);
        } catch (const std::exception& x) {
            inspect_fit_say(std::string("recording failed: ") + x.what());
            return false;
        }
        return true;
    };
    const bool recorded = raw_pass(dev, cl, record);
    if (F.stage) F.stage->end_recording();
    if (!recorded) return false;
    hudfix_copy(cl, F.out, ua, colour, rt);
    F.said.clear();
    return true;
}

// ---- HDR10 (PQ, BT.2020) swap chains for wilsjo2 layers --------------------------------------------------------------
// The wilsjo2 processing has no PQ decode, so as the .asi does at Present (wilsjo2_convert): the back buffer decoded into
// linear BT.709 in scRGB units (wilsjo2_finished.comp mode 20) on an RGBA16F image of ours, the layer run on that image
// as on an scRGB frame (its linear path), and the answer encoded back into PQ (mode 21; a non-finite pixel keeps the
// original) and copied into the back buffer. `lin` is kept render_target, as the back buffer the layer's run expects;
// `src` (the back buffer's copy) and `out` unordered_access.
struct PqState {
    device* dev = nullptr;
    resource src{}, lin{}, out{};
    resource_desc lin_desc{};
    unsigned w = 0, h = 0;
    format fmt{};
    bool failed = false;
    std::unique_ptr<nr::wilsjo2::Stage> stage;
    bool stage_failed = false;
    std::string said;
};
PqState pq{};

void pq_say(const std::string& why) {
    if (why == pq.said) return;
    pq.said = why;
    log("[nr] wilsjo2 on an HDR10 swap chain: %s", why.c_str());
}

void pq_release(bool keep_stage) {
    PqState& Q = pq;
    const bool any = Q.src.handle || Q.lin.handle || Q.out.handle || (!keep_stage && Q.stage);
    if (any && session && !session->wait_idle()) {   // NR's GPU work did not finish in time: nothing it may use is freed
        for (resource* r : {&Q.src, &Q.lin, &Q.out}) *r = {};
        if (!keep_stage) (void)Q.stage.release();
        Q.dev = nullptr;
        Q.w = Q.h = 0;
        return;
    }
    if (Q.dev)
        for (resource* r : {&Q.src, &Q.lin, &Q.out})
            if (r->handle) retire_effect_resource(Q.dev, *r);
    for (resource* r : {&Q.src, &Q.lin, &Q.out}) *r = {};
    if (!keep_stage) { Q.stage.reset(); Q.stage_failed = false; }
    Q.dev = nullptr;
    Q.w = Q.h = 0;
}

bool pq_ensure(device* dev, unsigned w, unsigned h, format f) {
    PqState& Q = pq;
    const format typed = format_to_default_typed(f, 0);
    if (Q.dev == dev && Q.src.handle && Q.w == w && Q.h == h && Q.fmt == typed) return true;
    if (Q.failed && Q.dev == nullptr && Q.w == w && Q.h == h && Q.fmt == typed) return false;
    pq_release(Q.stage && Q.dev == dev);
    const resource_usage all = resource_usage::shader_resource | resource_usage::unordered_access |
                               resource_usage::copy_source | resource_usage::copy_dest;
    const resource_desc lin(w, h, 1, 1, format::r16g16b16a16_float, 1, memory_heap::gpu_only,
                            all | resource_usage::render_target);
    const auto make = [&](const resource_desc& d, resource_usage state, resource* r) {
        return make_resource(dev, d, nullptr, state, r);
    };
    const resource_desc same(w, h, 1, 1, typed, 1, memory_heap::gpu_only, all);
    if (!make(same, resource_usage::unordered_access, &Q.src) || !make(lin, resource_usage::render_target, &Q.lin) ||
        !make(same, resource_usage::unordered_access, &Q.out)) {
        for (resource* r : {&Q.src, &Q.lin, &Q.out}) { if (r->handle) retire_effect_resource(dev, *r); *r = {}; }
        Q.failed = true;
        Q.w = w; Q.h = h; Q.fmt = typed;
        pq_say("its images (format " + std::to_string(unsigned(typed)) + " and RGBA16F) could not be made");
        return false;
    }
    Q.dev = dev; Q.w = w; Q.h = h; Q.fmt = typed; Q.lin_desc = lin;
    Q.failed = false;
    return true;
}

// One conversion pass (mode 20: src -> lin; 21: lin + src -> out), `lin` moved to unordered_access around it.
bool pq_pass(device* dev, command_list* cl, uint32_t mode) {
    PqState& Q = pq;
    namespace w2 = nr::wilsjo2;
    const resource_usage rt = resource_usage::render_target, ua = resource_usage::unordered_access;
    cl->barrier(1, &Q.lin, &rt, &ua);
    const bool recorded = raw_pass(dev, cl, [&](VkCommandBuffer vk, const nr::HostDevice& host, const auto& image) {
        if (!Q.stage) {
            if (Q.stage_failed) return false;
            try {
                Q.stage = std::make_unique<w2::Stage>(host, std::string(nr::pe::module_folder()) + "\\dlssnr-amd\\shaders\\wilsjo2");
            } catch (const std::exception& x) {
                Q.stage_failed = true;
                pq_say(std::string("its program could not be made: ") + x.what());
                return false;
            }
        }
        w2::Dispatch d;
        d.t0 = image(mode == w2::kFinishedToLinear ? Q.src : Q.lin);
        if (mode == w2::kFinishedToPq) d.t2 = image(Q.src);
        d.u0 = image(mode == w2::kFinishedToLinear ? Q.lin : Q.out);
        if (!d.t0.image || !d.t0.format || !d.u0.image || !d.u0.format || (mode == w2::kFinishedToPq && !d.t2.format)) {
            pq_say("an image of its could not be seen in Vulkan");
            return false;
        }
        if (d.u0.usage && !(d.u0.usage & VK_IMAGE_USAGE_STORAGE_BIT)) {
            pq_say("its output has no storage use");
            return false;
        }
        d.constants.mode = mode;
        d.constants.width = Q.w;
        d.constants.height = Q.h;
        try {
            Q.stage->record(vk, d);
        } catch (const std::exception& x) {
            pq_say(std::string("recording failed: ") + x.what());
            return false;
        }
        return true;
    });
    if (Q.stage) Q.stage->end_recording();
    cl->barrier(1, &Q.lin, &ua, &rt);
    return recorded;
}

// Before the layer: the back buffer (render_target) decoded into `lin`. False: the layer cannot run on this frame.
bool pq_begin(device* dev, command_list* cl, resource colour, unsigned w, unsigned h, format f) {
    if (!session || !pq_ensure(dev, w, h, f)) return false;
    hudfix_copy(cl, colour, resource_usage::render_target, pq.src, resource_usage::unordered_access);
    return pq_pass(dev, cl, nr::wilsjo2::kFinishedToLinear);
}
// After it ran: `lin` encoded back and put into the back buffer. False: the back buffer is left as it was.
bool pq_end(device* dev, command_list* cl, resource colour) {
    if (!pq_pass(dev, cl, nr::wilsjo2::kFinishedToPq)) return false;
    hudfix_copy(cl, pq.out, resource_usage::unordered_access, colour, resource_usage::render_target);
    pq.said.clear();
    return true;
}

// ---- Wine's d3dcompiler_47 and `[fastopt]` ------------------------------------
//
// ReShade turns an effect's `[loop]` into `[fastopt]` in the HLSL it generates for shader model 4 and up
// (effect_codegen_hlsl.cpp), and Wine's d3dcompiler_47 (vkd3d-shader) rejects that attribute ("E5017 ...
// Unhandled attribute 'fastopt'") while it ignores `[loop]` itself. The effects in the package have their
// `[loop]` removed for it in the Linux package (the Windows package's are as published, for the system's
// compiler); LumeniteFX is installed from its author's GitHub and is not changed. So when ReShade's own call to D3DCompile fails on `[fastopt]`, it is called again
// with the attribute taken out of the generated HLSL - the same HLSL the effect without `[loop]` gives. Only
// ReShade's calls, only after such a failure; the game's own compiles and every compile that succeeds are untouched.
// MinHook is ours (linked into this module): the device watch (Vulkan) and the D3DCompile retry below use it.
bool minhook_initialized = false;
bool vk_watch = false;
bool minhook_start() {
    if (!minhook_initialized) {
        const MH_STATUS mh = MH_Initialize();
        minhook_initialized = mh == MH_OK || mh == MH_ERROR_ALREADY_INITIALIZED;
    }
    return minhook_initialized;
}

using D3DCompileFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const void*, void*, LPCSTR, LPCSTR, UINT, UINT,
                                      ID3DBlob**, ID3DBlob**);
D3DCompileFn real_d3dcompile = nullptr;
void* d3dcompile_target = nullptr;
HMODULE reshade_module = nullptr;
std::atomic<unsigned> fastopt_retries{0};

HRESULT WINAPI d3dcompile_hook(LPCVOID src, SIZE_T size, LPCSTR name, const void* defines, void* include,
                               LPCSTR entry, LPCSTR target, UINT flags1, UINT flags2, ID3DBlob** code,
                               ID3DBlob** errors) {
    void* const caller = __builtin_return_address(0);
    const HRESULT hr = real_d3dcompile(src, size, name, defines, include, entry, target, flags1, flags2, code, errors);
    if (SUCCEEDED(hr) || !src || !size || !errors || !*errors) return hr;
    HMODULE from = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            static_cast<LPCWSTR>(caller), &from) || from != reshade_module)
        return hr;
    const std::string message(static_cast<const char*>((*errors)->GetBufferPointer()), (*errors)->GetBufferSize());
    if (message.find("fastopt") == std::string::npos) return hr;
    static const std::string attribute = "[fastopt] ";   // as ReShade writes it
    const std::string_view text(static_cast<const char*>(src), size);
    std::string hlsl;
    hlsl.reserve(text.size());
    size_t removed = 0;
    for (size_t at = 0;;) {
        const size_t next = text.find(attribute, at);
        if (next == std::string_view::npos) { hlsl.append(text.substr(at)); break; }
        hlsl.append(text.substr(at, next - at));
        at = next + attribute.size();
        ++removed;
    }
    if (!removed) return hr;
    (*errors)->Release(); *errors = nullptr;
    if (code && *code) { (*code)->Release(); *code = nullptr; }
    const HRESULT again = real_d3dcompile(hlsl.data(), hlsl.size(), name, defines, include, entry, target, flags1,
                                          flags2, code, errors);
    const unsigned n = ++fastopt_retries;
    if (n == 1 || FAILED(again))
        log("[nr] d3dcompiler_47 rejected `[fastopt]` in ReShade's HLSL for %s; compiled again without it (%zu "
            "removed): %s", entry ? entry : "?", removed, SUCCEEDED(again) ? "ok" : "FAILED");
    return again;
}

// Before ReShade compiles its effects (it does so once its effect runtime is up, after the device): ReShade loads
// D3DCompiler_47.dll by name under Wine (dll_main.cpp DliNotifyHook2), so this is the module it gets.
void hook_d3dcompile() {
    if (d3dcompile_target || !GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version")) return;
    reshade_module = reshade::internal::get_reshade_module_handle();
    const HMODULE compiler = LoadLibraryW(L"D3DCompiler_47.dll");
    void* const fn = compiler ? reinterpret_cast<void*>(GetProcAddress(compiler, "D3DCompile")) : nullptr;
    if (!fn || !reshade_module) { log("[nr] d3dcompiler_47: not found; no `[fastopt]` retry"); return; }
    if (!minhook_start() || MH_CreateHook(fn, reinterpret_cast<void*>(&d3dcompile_hook),
                                          reinterpret_cast<void**>(&real_d3dcompile)) != MH_OK ||
        MH_EnableHook(fn) != MH_OK) {
        log("[nr] d3dcompiler_47: the `[fastopt]` retry could not be installed");
        return;
    }
    d3dcompile_target = fn;
}

void unhook_d3dcompile() {
    if (!d3dcompile_target) return;
    MH_DisableHook(d3dcompile_target);
    MH_RemoveHook(d3dcompile_target);
    d3dcompile_target = nullptr;
}

// ---- the motion-vector source: VORT (shipped) or LumeniteFX Kernel ---------------------------------------------
//
// dlssnr-amd.ini MotionVectors chooses; this applies it to ReShade - DLSS5_Feed.fx's DLSS5_MV_PROVIDER (2 VORT, 3
// LumeniteFX Kernel) and which provider technique is on - and checks every launch that LumeniteFX still offers what
// DLSS5_Feed reads: its effect compiled, its technique on and before DLSS5_Feed, its flow texture Kernel::tFlow the one
// DLSS5_Feed samples, and vectors that are not all zero while the picture moves (nor NaN, nor beyond the screen).
// LumeniteFX is installed from its author's GitHub and may be a newer version than the one tested; whenever a check
// fails this session goes back to VORT and the add-on page and dlssnr-amd.log say why. The file keeps the choice, so
// the next launch tries again. With VORT chosen nothing here touches ReShade unless it is switching away from
// LumeniteFX.
constexpr const char* kVortEffect = "vort_Motion.fx";
constexpr const char* kVortTechnique = "vort_MotionEffects";
constexpr const char* kLumeniteEffect = "lumenite_Kernel.fx";
constexpr const char* kLumeniteTechnique = "Lumenite_Kernel";
constexpr const char* kLumeniteFlow = "V__Kernel__tFlow";   // Kernel::tFlow under ReShade's unique name ('V' + "::Kernel::" + name, ':' -> '_')

struct MotionSource {
    bool sync_due = true;      // apply the file's choice at the next present
    bool checks_due = false;   // the effects were reloaded: check LumeniteFX
    bool reloading = false;    // a definition changed: the checks wait for ReShade's reload (the effects are the old ones)
    bool lumenite_active = false;   // ReShade is set to LumeniteFX (by us)
    bool fell_back = false;    // a check failed this session
    std::string reason;
    // The data check: every 60th DLSS5_Feed frame (every 600th once the vectors were seen moving) the flow texture
    // and four 32x32 patches of the frame are copied out, and read at the next sample.
    resource flow_copy{}, patch_copy{};
    device* copies_device = nullptr;   // the device the copies were made on (destroyed only through it)
    resource_desc flow_desc{};
    format patch_format = format::unknown;
    bool pending = false;
    uint64_t frames = 0;
    std::vector<uint8_t> last_patches;
    unsigned moving = 0, zero_moving = 0, bad_in_row = 0, samples = 0;
    bool verified = false;     // vectors seen moving with the picture
    std::string probe_failure; // from the data check, applied at the next present
    // Since when DLSS5_Feed has been missing with LumeniteFX set (ReShade compiles every effect again after a switch).
    std::chrono::steady_clock::time_point missing_since{};
};
MotionSource motion{};

bool lumenite_on_disk() {
    const std::string folder = nr::pe::module_folder();
    if (folder.empty()) return false;
    const DWORD a = nr::u8::attributes((folder + "\\reshade-shaders\\Shaders\\lumenite_Kernel.fx").c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

int feed_provider(effect_runtime* rt) {
    char value[16] = {};
    if (rt->get_preprocessor_definition_for_effect(kEffect, "DLSS5_MV_PROVIDER", value) ||
        rt->get_preprocessor_definition("DLSS5_MV_PROVIDER", value))
        return std::atoi(value);
    return 0;
}

// Forget the samples in flight (the copies themselves retire with their frame).
void motion_forget() {
    motion.pending = false;
    motion.last_patches.clear();
}

// The staging pair, with the device idle or going away.
void motion_release(device* dev) {
    if (dev != motion.copies_device) return;   // another device's: the copies are not its to destroy
    if (dev && motion.flow_copy.handle) retire_effect_resource(dev, motion.flow_copy);
    if (dev && motion.patch_copy.handle) retire_effect_resource(dev, motion.patch_copy);
    motion.flow_copy = motion.patch_copy = resource{};
    motion.copies_device = nullptr;
    motion.pending = false;
    motion.last_patches.clear();
}

// Set ReShade to `lumenite` or VORT: the provider definition (DLSS5_Feed.fx rebuilds) and the provider techniques.
void motion_apply(effect_runtime* rt, bool lumenite) {
    const effect_technique lum = rs::call(rt, &effect_runtime::find_technique, kLumeniteEffect, kLumeniteTechnique);
    const effect_technique vort = rs::call(rt, &effect_runtime::find_technique, kVortEffect, kVortTechnique);
    const int want = lumenite ? 3 : 2;
    // Coming from LumeniteFX: ours, or the preset's (install.bat (LumeniteFX: y) turns VORT off there).
    const bool from_lumenite = motion.lumenite_active || feed_provider(rt) == 3;
    if (feed_provider(rt) != want) {
        rt->set_preprocessor_definition("DLSS5_MV_PROVIDER", lumenite ? "3" : "2");
        rt->reload_effect_next_frame(kEffect);
        motion.reloading = true;
        // A preset definition: ReShade compiles every effect again (runtime_api.cpp set_preprocessor_definition_for_effect).
        log("[nr] motion vectors: DLSS5_MV_PROVIDER=%d (%s); ReShade compiles its effects again", want,
            lumenite ? "LumeniteFX Kernel" : "VORT");
    }
    if (lum.handle && rt->get_technique_state(lum) != lumenite) rt->set_technique_state(lum, lumenite);
    // VORT is switched on only when coming from LumeniteFX; with VORT chosen it is left as the preset has it.
    if (vort.handle && (lumenite || from_lumenite) && rt->get_technique_state(vort) == lumenite)
        rt->set_technique_state(vort, !lumenite);
    if (motion.lumenite_active != lumenite) {
        motion.lumenite_active = lumenite;
        motion_forget();
        motion.moving = motion.zero_moving = motion.bad_in_row = motion.samples = 0;
        motion.verified = false;
        motion.frames = 0;
        need_reset = true;
    }
    motion.checks_due = lumenite;
}

void motion_fall_back(effect_runtime* rt, const std::string& why) {
    motion.fell_back = true;
    motion.reason = why;
    log("[nr] motion vectors: LumeniteFX is not used this session - %s; VORT instead", why.c_str());
    reshade::log::message(reshade::log::level::warning, ("nr: LumeniteFX not used - " + why).c_str());
    motion_apply(rt, false);
}

// At a present, outside effect rendering: the file's choice, then the checks after a reload.
void motion_sync(effect_runtime* rt) {
    if (!rt) return;
    if (!technique.handle) {   // still compiling, or DLSS5_Feed.fx failed to
        const auto now = std::chrono::steady_clock::now();
        if (motion.missing_since == std::chrono::steady_clock::time_point{}) motion.missing_since = now;
        if (motion.lumenite_active && !motion.fell_back && now - motion.missing_since > std::chrono::seconds(180))
            motion_fall_back(rt, "DLSS5_Feed.fx did not come up with LumeniteFX as its provider in 3 minutes (ReShade.log)");
        return;
    }
    motion.missing_since = {};
    if (!motion.probe_failure.empty()) {
        const std::string why = std::move(motion.probe_failure);
        motion.probe_failure.clear();
        motion_fall_back(rt, why);
        return;
    }
    const bool want = config.motion_vectors == 1 && !motion.fell_back;
    if (motion.sync_due) {
        motion.sync_due = false;
        if (want && !lumenite_on_disk() &&
            !rs::call(rt, &effect_runtime::find_technique, kLumeniteEffect, kLumeniteTechnique).handle) {
            motion_fall_back(rt, "LumeniteFX is not installed (install.bat (LumeniteFX: y) installs it)");
            return;
        }
        const bool set = feed_provider(rt) == 3;   // ReShade is on LumeniteFX (ours or the preset's)
        if (want != motion.lumenite_active || want != set) motion_apply(rt, want);
        else if (want) motion.checks_due = true;
    }
    if (!motion.checks_due || !motion.lumenite_active || motion.reloading) return;
    if (feed_provider(rt) != 3) return;
    motion.checks_due = false;
    const effect_technique lum = rs::call(rt, &effect_runtime::find_technique, kLumeniteEffect, kLumeniteTechnique);
    if (!lum.handle) {
        unsigned others = 0;   // a compiled lumenite_Kernel.fx without the technique of that name
        rt->enumerate_techniques(kLumeniteEffect, [](effect_runtime*, effect_technique, void* user) {
            ++*static_cast<unsigned*>(user);
        }, &others);
        motion_fall_back(rt, others ? "lumenite_Kernel.fx has no technique Lumenite_Kernel (a LumeniteFX version this "
                                      "package does not know?)"
                             : lumenite_on_disk() ? "lumenite_Kernel.fx did not compile (ReShade.log has the error)"
                                                  : "lumenite_Kernel.fx was not found");
        return;
    }
    if (!rt->get_technique_state(lum)) rt->set_technique_state(lum, true);
    if (!rt->get_technique_state(lum)) { motion_fall_back(rt, "the Lumenite_Kernel technique cannot be turned on"); return; }
    // Before DLSS5_Feed in the effect order, or DLSS5_Feed reads the previous frame's flow.
    std::vector<effect_technique> order;
    rt->enumerate_techniques(nullptr, [](effect_runtime*, effect_technique t, void* user) {
        static_cast<std::vector<effect_technique>*>(user)->push_back(t);
    }, &order);
    const auto at = [&](effect_technique t) {
        return std::find_if(order.begin(), order.end(), [&](effect_technique o) { return o.handle == t.handle; });
    };
    if (at(lum) != order.end() && at(technique) != order.end() && at(lum) > at(technique)) {
        order.erase(at(lum));
        order.insert(at(technique), lum);
        rt->reorder_techniques(order.size(), order.data());
        log("[nr] motion vectors: Lumenite_Kernel moved before DLSS5_Feed in the effect order");
    }
    const effect_texture_variable mine = rs::call(rt, &effect_runtime::find_texture_variable, kLumeniteEffect, kLumeniteFlow);
    const effect_texture_variable feeds = rs::call(rt, &effect_runtime::find_texture_variable, kEffect, kLumeniteFlow);
    if (!mine.handle || !feeds.handle || mine.handle != feeds.handle) {
        motion_fall_back(rt, std::string("LumeniteFX's flow texture Kernel::tFlow is ") +
                                 (!mine.handle ? "not in lumenite_Kernel.fx" : "not the one DLSS5_Feed.fx reads") +
                                 " (a LumeniteFX version this package does not know?)");
        return;
    }
    log("[nr] motion vectors: LumeniteFX Kernel - compiled, on, before DLSS5_Feed, Kernel::tFlow shared");
}

void motion_choice_changed() {
    motion.sync_due = true;
    motion.fell_back = false;
    motion.reason.clear();
    motion.probe_failure.clear();
}

void motion_after_reload() {
    motion_forget();
    motion.reloading = false;
    motion.checks_due = motion.lumenite_active;
}

// One flow sample: false while undecided, and a reason when LumeniteFX's vectors fail.
std::string motion_read(device* dev) {
    motion.pending = false;
    std::vector<uint8_t> patches;
    {
        subresource_data m{};
        if (!dev->map_texture_region(motion.patch_copy, 0, nullptr, map_access::read_only, &m)) {
            log("[nr] motion vectors: the data check's copy could not be read; no data check");
            motion.verified = true;
            return {};
        }
        const unsigned bpp = dump_bpp(motion.patch_format);
        patches.resize(size_t(4 * 32) * 32 * bpp);
        for (unsigned y = 0; y < 32; ++y)
            std::memcpy(patches.data() + size_t(y) * 4 * 32 * bpp, static_cast<const uint8_t*>(m.data) + size_t(y) * m.row_pitch,
                        size_t(4 * 32) * bpp);
        dev->unmap_texture_region(motion.patch_copy, 0);
    }
    const bool first = motion.last_patches.empty();
    const bool moving = !first && patches != motion.last_patches;
    motion.last_patches.swap(patches);
    subresource_data m{};
    if (!dev->map_texture_region(motion.flow_copy, 0, nullptr, map_access::read_only, &m)) {
        log("[nr] motion vectors: the data check's copy could not be read; no data check");
        motion.verified = true;
        return {};
    }
    const unsigned w = motion.flow_desc.texture.width, h = motion.flow_desc.texture.height;
    uint64_t nonzero = 0, bad = 0;
    for (unsigned y = 0; y < h; ++y) {
        const uint8_t* line = static_cast<const uint8_t*>(m.data) + size_t(y) * m.row_pitch;
        for (unsigned x = 0; x < w; ++x) {
            uint16_t v[2]; std::memcpy(v, line + size_t(x) * 4, 4);
            if ((v[0] & 0x7FFFu) || (v[1] & 0x7FFFu)) ++nonzero;
            const float a = dump_half(v[0]), b = dump_half(v[1]);
            // Delta UV (DLSS5_Feed.fx ProviderMV): beyond 1.5 screens, or NaN/Inf, is no vector.
            if (((v[0] >> 10) & 0x1Fu) == 31 || ((v[1] >> 10) & 0x1Fu) == 31 || std::fabs(a) > 1.5f || std::fabs(b) > 1.5f) ++bad;
        }
    }
    dev->unmap_texture_region(motion.flow_copy, 0);
    const uint64_t texels = uint64_t(w) * h;
    if (++motion.samples <= 3)
        log("[nr] motion vectors: data check sample %u: %llu of %llu vectors non-zero, %llu unusable, picture %s",
            motion.samples, (unsigned long long)nonzero, (unsigned long long)texels, (unsigned long long)bad,
            first ? "not compared yet" : moving ? "moving" : "still");
    if (texels && bad * 100 > texels) {
        if (++motion.bad_in_row >= 3)
            return "LumeniteFX's flow is NaN or beyond the screen on more than 1% of the frame (three samples running)";
    } else {
        motion.bad_in_row = 0;
    }
    if (moving && !motion.verified) {
        ++motion.moving;
        if (nonzero) {
            motion.verified = true;
            log("[nr] motion vectors: LumeniteFX's flow moves with the picture (%llu of %llu vectors non-zero)",
                (unsigned long long)nonzero, (unsigned long long)texels);
        } else if (++motion.zero_moving >= 10) {
            return "LumeniteFX's flow stayed all zero on 10 sampled frames while the picture moved";
        }
    }
    return {};
}

// Why a data check was skipped, once per cause.
void motion_skip(const char* why) {
    static std::string last;
    if (last != why) { last = why; log("[nr] motion vectors: data check skipped - %s", why); }
}

// In DLSS5_Feed's technique, before the pass reads the vectors: queue the copies, read the previous ones.
void motion_probe(effect_runtime* rt, command_list* cl, resource_view rtv) {
    if (!motion.lumenite_active || motion.checks_due || motion.fell_back) return;
    // NR_DEBUG_MOTION_EVERY=<n> (a test aid): sample every n-th frame until the vectors are verified, not every 60th.
    static const uint64_t first_every = [] {
        char v[16] = {};
        const uint64_t n = GetEnvironmentVariableA("NR_DEBUG_MOTION_EVERY", v, sizeof v) > 0 ? std::strtoull(v, nullptr, 10) : 0;
        return n >= 2 ? n : uint64_t(60);
    }();
    const uint64_t every = motion.verified ? 600 : first_every;
    if (++motion.frames % every != 0) return;
    device* dev = rt->get_device();
    if (motion.pending) {
        const std::string why = motion_read(dev);
        if (!why.empty()) { motion.probe_failure = why; motion.fell_back = true; return; }
    }
    const effect_texture_variable var = rs::call(rt, &effect_runtime::find_texture_variable, kEffect, kLumeniteFlow);
    resource_view srv{}, srgb{};
    if (var.handle) rt->get_texture_binding(var, &srv, &srgb);
    const resource flow = srv.handle ? rs::call(dev, &device::get_resource_from_view, srv) : resource{};
    const resource colour = rs::call(dev, &device::get_resource_from_view, rtv);
    if (!flow.handle || !colour.handle) { motion_skip(!flow.handle ? "Kernel::tFlow has no resource" : "no back buffer"); return; }
    const resource_desc fd = rs::call(dev, &device::get_resource_desc, flow);
    const resource_desc cd = rs::call(dev, &device::get_resource_desc, colour);
    if (fd.texture.format != format::r16g16_float) {   // what DLSS5_Feed.fx declares Kernel::tFlow as
        log("[nr] motion vectors: Kernel::tFlow is format %u, not RG16F; no data check", unsigned(fd.texture.format));
        motion.verified = true;
        motion.frames = 0;
        return;
    }
    if (!dump_bpp(cd.texture.format) || cd.texture.width < 64 || cd.texture.height < 64 || cd.texture.samples > 1) {
        char why[96];
        std::snprintf(why, sizeof why, "back buffer format %u, %ux%u, %u samples", unsigned(cd.texture.format),
                      cd.texture.width, cd.texture.height, unsigned(cd.texture.samples));
        motion_skip(why);
        return;
    }
    if (!motion.flow_copy.handle || motion.flow_desc.texture.width != fd.texture.width ||
        motion.flow_desc.texture.height != fd.texture.height || motion.flow_desc.texture.format != fd.texture.format ||
        motion.patch_format != cd.texture.format) {
        if (motion.flow_copy.handle) rt->get_command_queue()->wait_idle();
        motion_release(dev);
        const resource_desc fs(fd.texture.width, fd.texture.height, 1, 1, fd.texture.format, 1, memory_heap::gpu_to_cpu,
                               resource_usage::copy_dest);
        const resource_desc ps(4 * 32, 32, 1, 1, cd.texture.format, 1, memory_heap::gpu_to_cpu, resource_usage::copy_dest);
        if (!make_resource(dev, fs, nullptr, resource_usage::copy_dest, &motion.flow_copy) ||
            !make_resource(dev, ps, nullptr, resource_usage::copy_dest, &motion.patch_copy)) {
            log("[nr] motion vectors: the check's staging textures could not be created; no data check");
            motion.copies_device = dev;
            motion_release(dev);
            motion.verified = true;   // do not try every frame
            return;
        }
        motion.copies_device = dev;
        motion.flow_desc = fd;
        motion.patch_format = cd.texture.format;
    }
    const resource_usage sr = resource_usage::shader_resource, rtu = resource_usage::render_target,
                         cs = resource_usage::copy_source;
    cl->barrier(1, &flow, &sr, &cs);
    cl->copy_texture_region(flow, 0, nullptr, motion.flow_copy, 0, nullptr);
    cl->barrier(1, &flow, &cs, &sr);
    cl->barrier(1, &colour, &rtu, &cs);
    const unsigned w = cd.texture.width, h = cd.texture.height;
    const unsigned px[4] = {w / 4, 3 * w / 4, w / 4, 3 * w / 4}, py[4] = {h / 4, h / 4, 3 * h / 4, 3 * h / 4};
    for (unsigned i = 0; i < 4; ++i) {
        const subresource_box src{px[i] - 16, py[i] - 16, 0, px[i] + 16, py[i] + 16, 1};
        const subresource_box dst{i * 32, 0, 0, i * 32 + 32, 32, 1};
        cl->copy_texture_region(colour, 0, &src, motion.patch_copy, 0, &dst);
    }
    cl->barrier(1, &colour, &cs, &rtu);
    motion.pending = true;
}

void on_init_effect_runtime(effect_runtime* rt) {
    // Before any call into ReShade: if the log ends on this line, the fault is
    // in the first virtual call below, not in anything of ours.
    log("[nr] effect runtime %p initialising", static_cast<void*>(rt));
    std::lock_guard<std::mutex> guard(lock);

    if (bound && rt != bound) {
        log("[nr] a second effect runtime %p appeared; %p stays bound", static_cast<void*>(rt),
            static_cast<void*>(bound));
        return;
    }
    bound = rt;
    resolve(rt);
    need_reset = true;
}

void on_reloaded_effects(effect_runtime* rt) {
    std::lock_guard<std::mutex> guard(lock);
    if (bound && rt != bound) return;
    bound = rt;
    resolve(rt);
    frame_fed = false;
    effects_seen = false;
    pace_switch();
    // A reload recompiles the provider, which writes zero vectors until its
    // own history refills; do not smear history built on those forward.
    need_reset = true;
}

void on_destroy_effect_runtime(effect_runtime* rt) {
    std::lock_guard<std::mutex> guard(lock);
    if (rt != bound) return;
    bound = nullptr;
    technique = {}; mv_var = {}; depth_var = {};
    frame_fed = false;
    effects_seen = false;
}

bool load_vulkan(device_api api, ID3D12Device* d12 = nullptr) {
    static bool attempted = false;
    if (attempted) return vk_loaded;
    attempted = true;
#if defined(__i386__)
    if (api == device_api::d3d12 && !nr::pe::device_handles(d12).valid()) {
        startup_why = NR_N("Native D3D12 is not supported by the 32-bit add-on");
        log("[nr] %s", startup_why.c_str());
        return false;
    }
#endif
    nr_vk_use_loader(api == device_api::vulkan);
    nr_vk_load();
    if (std::strcmp(nr_vk_source, "none") == 0)
        startup_why = NR_N("The Vulkan loader is unavailable");
    if (!startup_why.empty()) {
        log("[nr] %s", startup_why.c_str());
        return false;
    }
    if (nr_vk_missing)
        log("[nr] Vulkan entry points from %s: %d not exported (%s, ...)", nr_vk_source, nr_vk_missing,
            nr_vk_first_missing);
    nr::vram::install_vulkan();
    vk_loaded = true;
    log("[nr] feed: Vulkan entry points resolved");
    return true;
}

// The Vulkan self-test: with no display to present on (a headless box), the
// effect runtime never renders a technique, so NR_RESHADE_SELFTEST=1 runs the
// whole Vulkan path once on a scratch image at device creation and logs the
// result. The command buffer and submit are ours; the submit goes through
// vulkan-1.dll's export, i.e. through ReShade's vkQueueSubmit hook and its
// queue lock.
void vulkan_selftest(VkDevice rs_device) {
    char flag[8] = {};
    if (!GetEnvironmentVariableA("NR_RESHADE_SELFTEST", flag, sizeof flag) || flag[0] != '1') return;
    std::lock_guard<std::mutex> guard(lock);
    log("[nr] selftest: begin");
    if (!vk_loaded && !load_vulkan(device_api::vulkan)) return;
    auto h = nr::pe::vkdevice::handles();
    h.device = rs_device;
    log("[nr] selftest: handles instance %p physical %p device %p", static_cast<void*>(h.instance),
        static_cast<void*>(h.physical), static_cast<void*>(h.device));
    {
        log("[nr] selftest: thunks vkGetDeviceQueue %p vkGetPhysicalDeviceQueueFamilyProperties %p vkCmdClearColorImage %p",
            nr_vk_p_vkGetDeviceQueue, nr_vk_p_vkGetPhysicalDeviceQueueFamilyProperties, nr_vk_p_vkCmdClearColorImage);
    }
    VkQueue queue{}; uint32_t family{};
    if (!h.valid() || !nr::pe::vkdevice::queue_for(rs_device, &queue, &family)) {
        log("[nr] selftest: FAILED - handles or queue missing");
        return;
    }
    log("[nr] selftest: queue %p family %u", static_cast<void*>(queue), family);
    auto& s = the_session();
    vk_session_queue(s, queue, family);
    const uint32_t w = 640, hh = 480;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D; ci.format = VK_FORMAT_B8G8R8A8_UNORM; ci.extent = {w, hh, 1};
    ci.mipLevels = ci.arrayLayers = 1; ci.samples = VK_SAMPLE_COUNT_1_BIT; ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    VkImage image{}; VkDeviceMemory memory{};
    if (vkCreateImage(h.device, &ci, nullptr, &image) != VK_SUCCESS) { log("[nr] selftest: FAILED - image"); return; }
    VkMemoryRequirements req{}; vkGetImageMemoryRequirements(h.device, image, &req);
    VkPhysicalDeviceMemoryProperties mem{}; vkGetPhysicalDeviceMemoryProperties(h.physical, &mem);
    uint32_t type = mem.memoryTypeCount;
    for (uint32_t i = 0; i < mem.memoryTypeCount; ++i)
        if ((req.memoryTypeBits & (1u << i)) && (mem.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) { type = i; break; }
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; ai.allocationSize = req.size; ai.memoryTypeIndex = type;
    if (type == mem.memoryTypeCount || vkAllocateMemory(h.device, &ai, nullptr, &memory) != VK_SUCCESS ||
        vkBindImageMemory(h.device, image, memory, 0) != VK_SUCCESS) {
        if (memory) vkFreeMemory(h.device, memory, nullptr);
        vkDestroyImage(h.device, image, nullptr);
        log("[nr] selftest: FAILED - memory");
        return;
    }
    VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO}; pi.queueFamilyIndex = family;
    pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    VkCommandPool pool{};
    if (vkCreateCommandPool(h.device, &pi, nullptr, &pool) != VK_SUCCESS) {
        vkDestroyImage(h.device, image, nullptr); vkFreeMemory(h.device, memory, nullptr);
        log("[nr] selftest: FAILED - command pool");
        return;
    }
    VkCommandBufferAllocateInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO}; bi.commandPool = pool;
    bi.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; bi.commandBufferCount = 1;
    VkCommandBuffer cmd{};
    if (vkAllocateCommandBuffers(h.device, &bi, &cmd) != VK_SUCCESS) {
        vkDestroyCommandPool(h.device, pool, nullptr);
        vkDestroyImage(h.device, image, nullptr); vkFreeMemory(h.device, memory, nullptr);
        log("[nr] selftest: FAILED - command buffer");
        return;
    }
    VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}; VkFence fence{};
    if (vkCreateFence(h.device, &fi, nullptr, &fence) != VK_SUCCESS) {
        vkDestroyCommandPool(h.device, pool, nullptr);
        vkDestroyImage(h.device, image, nullptr); vkFreeMemory(h.device, memory, nullptr);
        log("[nr] selftest: FAILED - fence");
        return;
    }
    nr::Controls controls = config.controls; controls.enabled = true;
    // Frame 1 starts the background build; keep submitting until it is ready.
    VkImage out = VK_NULL_HANDLE;
    for (int attempt = 0; attempt < 600 && !out; ++attempt) {
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        vkResetCommandBuffer(cmd, 0); vkBeginCommandBuffer(cmd, &begin);
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.oldLayout = attempt ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; b.image = image;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        b.srcAccessMask = 0; b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        VkClearColorValue clear{}; clear.float32[0] = 0.5f; clear.float32[1] = 0.4f; clear.float32[2] = 0.3f; clear.float32[3] = 1.0f;
        vkCmdClearColorImage(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1, &b.subresourceRange);
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        nr::pe::Session::VulkanFrame f{};
        f.colour = image; f.colour_format = VK_FORMAT_B8G8R8A8_UNORM; f.width = w; f.height = hh;
        f.colour_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        out = s.run_vulkan(h, cmd, f, controls);
        vkEndCommandBuffer(cmd);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO}; si.commandBufferCount = 1; si.pCommandBuffers = &cmd;
        vkResetFences(h.device, 1, &fence);
        const VkResult r = vkQueueSubmit(queue, 1, &si, fence);
        vkWaitForFences(h.device, 1, &fence, VK_TRUE, ~0ull);
        if (r != VK_SUCCESS) { log("[nr] selftest: FAILED - submit %d", int(r)); break; }
        if (!out) { if (attempt % 50 == 0) log("[nr] selftest: waiting (%s)", s.status().c_str()); Sleep(100); }
    }
    log("[nr] selftest: %s (%s)", out ? "OK - the network ran on the game's Vulkan device" : "FAILED", s.status().c_str());
    s.wait_idle();
    vkDestroyFence(h.device, fence, nullptr); vkDestroyCommandPool(h.device, pool, nullptr);
    vkDestroyImage(h.device, image, nullptr); vkFreeMemory(h.device, memory, nullptr);
}

// The bridge's own Vulkan device (nr_pe_bridge.hpp) passes through ReShade too when ReShade is injected
// as dxgi.dll: it is not a game's device and none of these events are about the game.
bool own_device(device* dev) {
    if (dev->get_api() != device_api::vulkan) return false;
    if (nr::pe::bridge::creating_device()) return true;
    return nr::pe::bridge::is_own_device(reinterpret_cast<VkDevice>(static_cast<uintptr_t>(dev->get_native())));
}

void on_init_device(device* dev) {
    pace::install();   // (Even frame pacing: winevulkan.dll's presents, once - inert while it is off)
    if (own_device(dev)) return;
    // On Vulkan this fires from inside the game's vkCreateDevice, after
    // ReShade has wrapped the device's queues (its vkQueueSubmit hook needs
    // that) and before the game has asked for any: the self-test asks itself.
    log("[nr] device %p initialised, api 0x%x", static_cast<void*>(dev), unsigned(dev->get_api()));
    const device_api api = dev->get_api();
    if (api == device_api::d3d10 || api == device_api::d3d11 || api == device_api::d3d12) hook_d3dcompile();
}

// After the game's vkCreateDevice has returned: the loader has set its
// dispatch on the handle, so device-level entry points work on it. Inside
// the call (where ReShade's init_device fires) they do not - the first word
// of the handle is still the ICD's marker, and vkGetDeviceQueue jumps into it.
void on_vulkan_device_created(VkDevice device) {
    if (nr::pe::bridge::creating_device() || nr::pe::bridge::is_own_device(device)) return;
    vulkan_selftest(device);
}

void on_destroy_device(device* dev) {
    if (own_device(dev)) return;
    nr::pe::watchdog::Phase phase("a device is destroyed");
    al::forget(dev, false);   // (Anti-Latency's fences: let go of; a Vulkan device's freed below through the driver's own functions)
    // Everything the session made lives on this device's VkDevice.
    std::lock_guard<std::mutex> guard(lock);
    const bool sessions_device = !session_device || dev == session_device;
    // ReShade's Vulkan layer no longer knows the device here (its vkDestroyDevice drops it before this event): what NR
    // frees of it with Vulkan's own functions goes through the driver's, not through the loader into ReShade's hooks
    // (which crash on a device they no longer know). Where those cannot be found, nothing is freed that way.
    // (only for the session's device: the entry points are every thread's, and another device's live session keeps
    // going through ReShade)
    const int direct = dev->get_api() == device_api::vulkan && sessions_device
                           ? nr_vk_device_direct(reinterpret_cast<void*>(uintptr_t(dev->get_native())), 1) : 0;
    if (direct > 0) log("[nr] NR's Vulkan objects of the device being destroyed freed through the driver's own functions");
    if (direct > 0) al::forget(dev, true);
    if (direct < 0)
        log("[nr] the Vulkan driver's own functions were not found: NR's objects of the device being destroyed are left "
            "to it, not freed");
    clear_direct_rtvs(dev);
    motion_release(dev);
    reuse_rings_forget(dev);   // (frame reuse's kept guides / F5 and Compare inputs of this device)
    if (inspect_copies.dev == dev) inspect_release();
    if (inspect_input.dev == dev) inspect_hold_release();
    // the fitted comparison's and the HDR10 conversion's images are this device's, their programs the session's
    // device's (as HUD FIX's)
    if (sessions_device || inspect_fit.dev == dev) {
        if (direct < 0 && sessions_device) (void)inspect_fit.stage.release();
        inspect_fit_release(!sessions_device);
    }
    if (sessions_device || pq.dev == dev) {
        if (direct < 0 && sessions_device) (void)pq.stage.release();
        pq_release(!sessions_device);
    }
    // HUD FIX's images are this device's, its programs the session's device's
    if (sessions_device || hudfix.dev == dev) {
        if (direct < 0 && sessions_device) (void)hudfix.stage.release();   // Vulkan's own objects (the images are ReShade's)
        if (sessions_device) hudfix_release(false, true); else hudfix_release(true);
    }
    if (sessions_device) {
        cap.armed.store(false);
        cap.dev.store(nullptr);
        cap.immediate.store(nullptr);
        cap.api.store(0);
    }
    if (session && session_device && dev != session_device) {
        log("[nr] device %p (api 0x%x) is being destroyed; NR's session is on device %p and goes on",
            static_cast<void*>(dev), unsigned(dev->get_api()), static_cast<void*>(session_device));
        if (direct > 0) nr_vk_device_direct(nullptr, 0);
        return;
    }
    if (session) {
        log("[nr] the game's device is being destroyed; closing the session");
        if (direct < 0 || !session->wait_idle()) {
            // freeing would go into ReShade's hooks, or NR's GPU work did not finish: left to the device's end
            if (direct >= 0) log("[nr] NR's GPU work did not finish in time; its objects are left to the device's end");
            (void)session.release();
        } else {
            session.reset();
        }
    }
    if (direct > 0) nr_vk_device_direct(nullptr, 0);
    // what was freed through the driver's own functions (or left to the device's end) passed the VRAM ledger's wrap
    if (direct != 0) nr::vram::forget_device(uint64_t(dev->get_native()));
    session_device = nullptr;
    reap_effect_resources(dev);
    for (auto i = effect_fences.begin(); i != effect_fences.end();) {
        if (i->second->dev != dev) { ++i; continue; }
        if (i->second->handle.handle) dev->destroy_fence(i->second->handle);
        i->second->dev = nullptr; i = effect_fences.erase(i);
    }

}

bool depth_is_reversed(effect_runtime* rt) {
    // ReShade's own convention for the depth buffer it detected, as the effect
    // sees it. Modern engines are reversed-Z; ReShade's default definition is 1.
    char value[16] = {};
    if (rt->get_preprocessor_definition_for_effect(kEffect, "RESHADE_DEPTH_INPUT_IS_REVERSED", value) ||
        rt->get_preprocessor_definition("RESHADE_DEPTH_INPUT_IS_REVERSED", value))
        return std::atoi(value) != 0;
    return true;
}

// ---- what the add-on's page shows (NR Control's shape, nr_control_shared.hpp; the add-on's own page, nothing shared
// with another process): the layers as they last ran, filled by the frames; the rest at each draw ----------------------
nr::control::Shared view{};

nr::control::LayerStatus* view_row(int number, bool make) {
    for (auto& r : view.layers)
        if (r.number == uint32_t(number)) return &r;
    if (!make) return nullptr;
    for (auto& r : view.layers)
        if (!r.number) { r = nr::control::LayerStatus{}; r.number = uint32_t(number); return &r; }
    return nullptr;   // more layers than rows: the page shows the first eight
}
// The layers this frame runs (by number; 1 for the route without [LayerN]): rows of others go.
void view_layers(const std::vector<int>& numbers) {
    for (auto& r : view.layers)
        if (r.number && std::find(numbers.begin(), numbers.end(), int(r.number)) == numbers.end()) r = nr::control::LayerStatus{};
}
// The engine-data lines of a layer's run (what feed found, the session's word on the run just made).
std::vector<std::string> panel_lines_for(bool renodx_layer, float white_point) {
    nr::pe::panel::Facts pf = panel_facts;
    pf.renodx = renodx_layer;
    pf.white_point = renodx_layer ? 0.f : white_point;
    pf.motion_source = motion.lumenite_active ? "LumeniteFX Kernel" : "VORT";
    if (session) {
        const nr::pe::Session::State st = session->state();
        pf.resizes = st.resizes; pf.carried = st.carried;
        pf.motion_without_depth = st.motion_without_depth;
        pf.renodx_known = renodx_layer && st.renodx_known;
        pf.renodx_hdr = st.renodx.hdr_mode; pf.renodx_absolute = st.renodx.absolute;
        pf.renodx_feed = st.renodx.feed; pf.renodx_divisor = st.renodx.divisor;
        pf.preprocess_ev = st.prep_ev;
    }
    return nr::pe::panel::lines(pf);
}
// What a run's result (run_one: 1 ran, 0 not this frame, -1 cannot be served) says of the layer: 1 ran, 2 its network is
// being built, 3 not running.
uint32_t run_state(int one) {
    if (one > 0) return 1u;
    return one == 0 && session && session->state().building ? 2u : 3u;
}
std::string run_note_text{};
const char* run_note(int one) {
    if (one > 0 || run_state(one) == 2u) return nullptr;
    if (one != 0) return last_status.c_str();
    // passed through: why, when the session says (waiting for video memory for this layer's network, ...)
    const nr::pe::Session::State st = session ? session->state() : nr::pe::Session::State{};
    run_note_text = st.passed && !st.status.empty() ? st.status : NR_N("not run this frame");
    return run_note_text.c_str();
}
// A layer's row after its run on this frame, or after it was left out (state 3, `note` why), as the .asi's layers
// report theirs (nr_pe_control.cpp report): the session's figures are the call's layer's (Session::set_call_layer).
struct SpatialRun { uint64_t frame; nr::wilsjo2::SpatialLayout layout; };
std::unordered_map<int, SpatialRun> spatial_at{};
std::unordered_map<int, uint64_t> layer_at{};
void note_layer(int number, bool wilsjo2, uint32_t state, const char* note, unsigned w, unsigned h, uint32_t passes,
                float white_point, bool after_run = false) {
    layer_at[number] = presents;
    if (wilsjo2 && state == 1 && session && session->spatial_active()) spatial_at[number] = {presents, session->spatial_layout()};
    else spatial_at.erase(number);
    nr::control::LayerStatus* r = view_row(number, true);
    if (!r) return;
    const uint64_t now = GetTickCount64();
    r->processing = wilsjo2 ? 1u : 0u;
    r->placement = 2u;   // every layer of this route runs at Present
    r->width = w; r->height = h;
    r->passes = passes;
    r->fast_passes = 0.f; r->motion = 0;
    std::snprintf(r->note, sizeof r->note, "%s", note ? note : "");
    if (session && state == 1) {
        const nr::pe::Session::State st = session->state();
        r->gpu_ms = session->gpu_ms(); r->network_ms = session->network_ms();
        if (!wilsjo2 && st.renodx_known) {
            r->fast_passes = st.renodx.fast_passes; r->motion = st.renodx.motion;
            if (st.renodx.il_missing) std::snprintf(r->note, sizeof r->note, "%s", nr::control::il_missing_note(st.renodx.il_missing));
            else if (st.renodx.fast_fallback) std::snprintf(r->note, sizeof r->note, "%s", nr::control::fast_fallback_note(false));
        } else if (wilsjo2) {
            r->fast_passes = st.wilsjo2_fast_passes; r->motion = st.wilsjo2_motion ? 1u : 0u;
            if (st.wilsjo2_spatial_missing) std::snprintf(r->note, sizeof r->note, "%s", nr::control::kSpatialMissingNote);
            else if (st.wilsjo2_il_missing) std::snprintf(r->note, sizeof r->note, "%s", nr::control::il_missing_note(st.wilsjo2_il_missing));
            else if (st.wilsjo2_fast_fallback)
                std::snprintf(r->note, sizeof r->note, "%s", nr::control::fast_fallback_note(st.wilsjo2_fast_fallback_spatial));
        }
        r->state = state;
        r->net = st.running_net < 0 ? nr::control::kNoNet : uint32_t(st.running_net);
        session->network_size(&r->nr_width, &r->nr_height);
    } else {
        r->state = state;
        r->gpu_ms = r->network_ms = 0.f;
    }
    // frame reuse (every mode, as the .asi's rows - nr_pe_control.cpp): its share of frames with NR, or why it cannot run
    // (the layer's frame then passes through: not running, the reason its note)
    r->reuse = 0u; r->reuse_share = -1.f; r->reuse_note[0] = 0;
    if (after_run && session) {
        const nr::pe::Session::State rs = session->state();
        r->reuse = rs.reuse; r->reuse_share = rs.reuse_share;
        std::snprintf(r->reuse_note, sizeof r->reuse_note, "%s", rs.reuse_note.c_str());
        if (rs.reuse == 2u) {
            r->state = 3u; r->passes = 0; r->network_ms = 0.f;
            std::snprintf(r->note, sizeof r->note, "%s", rs.reuse_note.c_str());
        }
    }
    r->updated = uint32_t(now);
    nr::pe::events::layer_state(number, r->state, r->note);
    if (uint32_t(now) - r->panel_at >= 250u) {   // its engine data, four times a second
        r->panel_at = uint32_t(now);
        const std::vector<std::string> lines = panel_lines_for(!wilsjo2, white_point);
        const size_t n = std::min<size_t>(lines.size(), nr::control::kPanelLines);
        for (size_t i = 0; i < n; ++i) std::snprintf(r->panel[i], sizeof r->panel[i], "%s", lines[i].c_str());
        r->panel_lines = uint32_t(n);
    }
}

// The NR chain's layers on this frame, in order (feed's run_one runs one of them). NRToggleKey / NeuralUplift switches
// all of them; [Preprocess] applies to each. The session runs each with its own network, feature and settings.
// `around(number, after)`: called before and after each layer's run ([Inspect] of one layer).
// `run_pq(controls, feature)`: a wilsjo2 layer's run on an HDR10 swap chain (-2: it cannot run there).
// A wilsjo2 layer's settings for the shared flow (nr_wilsjo2_flow.hpp, the one the .asi runs) from this route's own
// reading of the same keys (layer_config / [DlssNr]): `c` the layer's controls, `cfg` the rest. The white point is the
// layer's manual one (this route has no game exposure).
nr::wilsjo2::Settings w2_settings(const nr::Controls& c, const nr::pe::Config& cfg) {
    nr::wilsjo2::Settings s;
    s.passes = uint32_t(std::max(c.passes, 1));
    s.unlock_passes = cfg.unlock_passes;
    s.colour_limit = cfg.colour_limit;
    for (int n = 2; n <= nr::pe::kMaxPasses && n - 1 < int(nr::wilsjo2::kMaxPasses); ++n) {
        const nr::pe::PassOverride& o = cfg.pass[size_t(n) - 2];
        nr::wilsjo2::PassOverride& d = s.pass[size_t(n) - 1];
        if (o.style) { d.has_style = true; d.style = uint32_t(std::clamp(*o.style, 0, 2)); }
        if (o.intensity) { d.has_intensity = true; d.intensity = *o.intensity; }
        if (o.local_structure) { d.has_local_structure = true; d.local_structure = *o.local_structure; }
        if (o.local_tone) { d.has_local_tone = true; d.local_tone = *o.local_tone; }
        if (o.skin_structure) { d.has_skin_structure = true; d.skin_structure = *o.skin_structure; }
        if (o.automatic_mask) { d.has_auto_mask = true; d.auto_mask = *o.automatic_mask; }
    }
    s.style = uint32_t(std::clamp(c.style, 0, 2));
    s.intensity = c.intensity;
    s.local_structure = c.local_structure;
    s.local_tone = c.local_tone;
    s.skin_structure = c.skin_structure;
    s.auto_mask = c.automatic_mask;
    s.history_strength = cfg.history;
    s.noise_every_frame = c.noise_every_frame;
    s.pre_history = c.pre_history;
    s.debug_view = c.debug_view;
    s.show_skin_mask = c.show_skin_mask;
    s.transfer_strength = c.detail_strength;
    s.colour_strength = c.colour_strength;
    s.max_ratio = c.max_ratio;
    s.reversible_mode = uint32_t(std::clamp(c.reversible_mode, 0, 4));
    s.replace_detail_strength = c.replace_detail;
    s.transfer = uint32_t(nr::kEnlargeToIni[std::clamp(c.transfer, 0, 4)]);
    s.classic_scaler = uint32_t(std::clamp(c.classic_scaler, 0, 3));
    s.working_scale = cfg.model_scale;
    s.downscale = cfg.downscale;
    s.passes_mode = cfg.passes_mode;
    s.fast_method = std::min(cfg.fast_method, 4u);   // (both RenoDX's numbering: 0 Interleaved .. 4 Edit strength)
    s.fast_interleaved_passes = std::clamp(cfg.fast_interleaved_passes, 2u, 8u);
    s.fast_interleaved_preset = cfg.fast_interleaved_preset == 1u ? 1u : cfg.fast_interleaved_preset == 2u ? 2u : nr::fast::kDefaultInterleavedPreset;
    s.fast_interleaved_depth_disocclusion = cfg.fast_interleaved_depth_disocclusion;
    for (int m = 0; m < 3; ++m) {   // each method's own
        s.fast_passes[m] = cfg.fast_passes[m]; s.fast_halo_limit[m] = cfg.fast_halo_limit[m]; s.fast_fine[m] = cfg.fast_fine[m];
    }
    s.fast_edit_strength = cfg.fast_edit_strength;
    // Frame reuse: at the Present, every mode, as the .asi's Present layers (its flow wrapped by the session's frame reuse)
    s.frame_reuse = cfg.frame_reuse;
    s.frame_reuse_mode = std::min(cfg.frame_reuse_mode, 3u);
    s.frame_reuse_frames = std::clamp(cfg.frame_reuse_frames, 1u, 7u);
    s.scaling_downscaler = uint32_t(std::clamp(c.scaling_downscaler, 0, 7));
    s.spatial = cfg.spatial.on;
    for (int i = 0; i < 2; ++i) {
        s.spatial_centre[i] = cfg.spatial.centre[i]; s.spatial_work[i] = cfg.spatial.work[i];
        s.spatial_offset[i] = cfg.spatial.offset[i]; s.spatial_shift[i] = cfg.spatial.shift[i];
    }
    s.white_point_scale = cfg.white_point;
    s.white_point_source = 0;
    s.skin_protection = c.skin_protection;
    s.skin_detail = c.skin_detail; s.skin_colour = c.skin_colour;
    s.environment_detail = c.environment_detail; s.environment_colour = c.environment_colour;
    return s;
}

// ---- Frame reuse with several layers (as the .asi's Present chains, nr_asi_main.cpp) --------------------------------
// A layer that shows its frames late (frame reuse, Bidirectional: either kind) and one with Interleaved fast passes
bool addon_delayed(const AddonLayer& l) {
    return l.renodx ? l.rdx.values.frame_reuse && !nr::frame_reuse::mode_uni(l.rdx.values.frame_reuse_mode)
                    : l.cfg.frame_reuse && !nr::frame_reuse::mode_uni(l.cfg.frame_reuse_mode);
}
bool addon_interleaved(const AddonLayer& l) {
    return l.renodx ? l.rdx.values.passes_mode == 1 && l.rdx.values.fast_method == 0
                    : l.cfg.passes_mode == 1 && l.cfg.fast_method == 0;
}
// A layer after a delayed one works on the picture of the frame one or two Presents back: it reads that frame's
// DLSS5_Feed vectors and depth (the .asi's shown_guides) - the last three Presents' kept here while a delayed layer has a
// layer after it; each layer's picture age at its last run (a change: its history afresh, the .asi's age_changed)
struct GuideRing {
    resource motion[4]{}, depth[4]{};   // (four slots, as HUD FIX's ring)
    uint64_t at[4] = {};
    resource_desc md{}, dd{};
    device* dev = nullptr;
    bool failed = false;
};
GuideRing guide_ring;
std::map<uint64_t, uint8_t> input_age;   // by the layer's feature
// the tag of the picture a layer or HUD FIX works on (nr::frame_pair::Observation: this Present's input, or the input
// of the frame a stage shows late) - 0 without an observation
uint64_t frame_tag_now() { const auto* o = nr::frame_pair::Observation::current; return o ? o->input : 0; }
uint64_t frame_tag_shown() { const auto* o = nr::frame_pair::Observation::current; return o ? o->output : 0; }
void guide_ring_release() {
    GuideRing& g = guide_ring;
    for (int i = 0; i < 4; ++i) {
        for (resource* r : {&g.motion[i], &g.depth[i]})
            if (r->handle && g.dev) retire_effect_resource(g.dev, *r);
        g.motion[i] = g.depth[i] = {};
        g.at[i] = 0;
    }
    g.dev = nullptr;
}
bool guides_wanted() {   // a delayed layer with a layer after it
    if (!layered || layers_now.size() < 2) return false;
    for (size_t i = 0; i + 1 < layers_now.size(); ++i) if (addon_delayed(layers_now[i])) return true;
    return false;
}
// this Present's guides into the ring (their states: as the layers - and the hold - read them, shader_resource)
void guide_ring_keep(device* dev, command_list* cl, resource motion, resource depth) {
    GuideRing& g = guide_ring;
    if (!guides_wanted()) { if (g.dev) guide_ring_release(); g.failed = false; return; }
    const resource_desc md = motion.handle ? rs::call(dev, &device::get_resource_desc, motion) : resource_desc{};
    const resource_desc dd = depth.handle ? rs::call(dev, &device::get_resource_desc, depth) : resource_desc{};
    const auto same = [](const resource_desc& a, const resource_desc& b) {
        return a.texture.width == b.texture.width && a.texture.height == b.texture.height && a.texture.format == b.texture.format &&
               a.usage == b.usage;
    };
    if (g.dev && (g.dev != dev || !same(g.md, md) || !same(g.dd, dd))) { guide_ring_release(); g.failed = false; }
    if (!g.dev) {
        if (g.failed) return;
        const resource_usage sr = resource_usage::shader_resource;
        resource_desc mc = md, dc = dd;   // (copies of them: the same images, copied into)
        mc.usage = mc.usage | resource_usage::copy_dest | resource_usage::copy_source;
        dc.usage = dc.usage | resource_usage::copy_dest | resource_usage::copy_source;
        bool made = true;
        for (int i = 0; i < 4 && made; ++i) {
            if (motion.handle) made = make_resource(dev, mc, nullptr, sr, &g.motion[i]);
            if (made && depth.handle) made = make_resource(dev, dc, nullptr, sr, &g.depth[i]);
        }
        g.dev = dev; g.md = md; g.dd = dd;
        if (!made) {
            guide_ring_release(); g.failed = true;
            report("frame reuse: the copies of the vectors and depth a layer after a late picture reads could not be made; "
                   "that layer runs without them (its history afresh)");
            return;
        }
    }
    const uint64_t tag = frame_tag_now();   // (this Present's picture: the stage's tag)
    if (!tag) return;
    const uint32_t sl = uint32_t(tag % 4);
    const resource_usage sr = resource_usage::shader_resource;
    // (an image that cannot be copied from - a Vulkan game's own depth without TRANSFER_SRC: not kept, read as none)
    const auto copyable = [](const resource_desc& d) { return (d.usage & resource_usage::copy_source) == resource_usage::copy_source; };
    bool copied = false;
    if (motion.handle && copyable(md)) { hudfix_copy(cl, motion, sr, g.motion[sl], sr); copied = true; }
    if (depth.handle && copyable(dd)) { hudfix_copy(cl, depth, sr, g.depth[sl], sr); copied = true; }
    g.at[sl] = copied ? tag : 0;   // (nothing copied: not kept - the layer after reads none)
}
// the guides kept for the picture tagged `tag`, or false
bool guide_ring_of(uint64_t tag, resource* motion, resource* depth) {
    const GuideRing& g = guide_ring;
    if (!g.dev || !tag) return false;
    const uint32_t sl = uint32_t(tag % 4);
    if (g.at[sl] != tag) return false;
    *motion = (g.md.usage & resource_usage::copy_source) == resource_usage::copy_source ? g.motion[sl] : resource{};
    *depth = (g.dd.usage & resource_usage::copy_source) == resource_usage::copy_source ? g.depth[sl] : resource{};
    return true;
}

// F5 / Compare with a layer that shows its frames late (the .asi's pair_tools): what the NR picture is set against is the
// input of the frame it shows - the inputs kept by tag (frame_pair::Observation: the stage names the shown frame's input;
// frame_pair::History: the slots - a screenshot's one waiting for its picture, a comparison's rolling three). F5's ring has
// a scratch image too (the shot's first half taken from the back buffer: the picture moved aside meanwhile).
struct ToolRing {
    device* dev = nullptr;
    resource img[3]{}, scratch{};   // copy_dest between uses
    unsigned w = 0, h = 0;
    format fmt{};
    nr::frame_pair::History history;
};
ToolRing tool_shot{}, tool_compare{};
void tool_ring_release(ToolRing& t) {
    if (t.dev) for (resource* r : {&t.img[0], &t.img[1], &t.img[2], &t.scratch}) if (r->handle) retire_effect_resource(t.dev, *r);
    t = ToolRing{};
}
bool tool_ring_ensure(ToolRing& t, device* dev, unsigned w, unsigned h, format f, bool shot) {
    if (t.dev == dev && t.img[0].handle && t.w == w && t.h == h && t.fmt == f) return true;
    tool_ring_release(t);
    const resource_desc d(w, h, 1, 1, f, 1, memory_heap::gpu_only, resource_usage::copy_source | resource_usage::copy_dest);
    bool made = true;
    for (resource* r : {&t.img[0], &t.img[1], &t.img[2], &t.scratch})
        if (made && (!shot || r == &t.img[0] || r == &t.scratch))
            made = make_resource(dev, d, nullptr, resource_usage::copy_dest, r);
    if (!made) {
        static bool said = false;
        if (!said) { said = true; log("[nr] F5 / comparison with frame reuse: the copies of the frames shown late could not be made (format %u)", unsigned(f)); }
        t.dev = dev; tool_ring_release(t);
        return false;
    }
    t.dev = dev; t.w = w; t.h = h; t.fmt = f;
    return true;
}
// the back buffer (render_target) kept as the input named `tag`
void tool_take(ToolRing& t, device* dev, command_list* cl, resource colour, unsigned w, unsigned h, format f, bool shot, uint64_t tag) {
    if (!tool_ring_ensure(t, dev, w, h, f, shot)) return;
    const int slot = t.history.begin(w, h, uint32_t(f), !shot);
    if (slot < 0) return;   // (a screenshot's input waits for its picture)
    inspect_take(cl, colour, t.img[slot]);
    t.history.tags[slot] = tag;
}
// the kept input of the picture shown now (its tag), or none
resource tool_input(const ToolRing& t, uint64_t tag) {
    const int slot = t.history.find(tag);
    return slot >= 0 ? t.img[slot] : resource{};
}
// `from` (copy_dest) into `to` (copy_dest) / into the back buffer (render_target)
void tool_copy(command_list* cl, resource from, resource to, bool to_back_buffer) {
    const resource_usage cs = resource_usage::copy_source, cd = resource_usage::copy_dest, rt = resource_usage::render_target;
    cl->barrier(1, &from, &cd, &cs);
    if (to_back_buffer) cl->barrier(1, &to, &rt, &cd);
    cl->copy_texture_region(from, 0, nullptr, to, 0, nullptr);
    if (to_back_buffer) cl->barrier(1, &to, &cd, &rt);
    cl->barrier(1, &from, &cs, &cd);
}

void reuse_rings_forget(device* dev) {
    if (guide_ring.dev == dev) guide_ring_release();
    if (tool_shot.dev == dev) tool_ring_release(tool_shot);
    if (tool_compare.dev == dev) tool_ring_release(tool_compare);
}

template <class RunOne, class Around, class RunPq>
bool run_layers(effect_runtime* rt, nr::pe::Session& s, const nr::pe::Session::RenoDXFrame& base, const nr::Controls& controls,
                bool have_motion, DXGI_FORMAT format, unsigned w, unsigned h, RunOne&& run_one, Around&& around,
                RunPq&& run_pq) {
    bool ran = false;
    std::vector<int> numbers;
    for (const AddonLayer& l : layers_now) numbers.push_back(l.number);
    view_layers(numbers);
    if (!base.settings.nr_enabled) {
        for (const AddonLayer& l : layers_now)
            note_layer(l.number, !l.renodx, 3, "NR is off (toggle key)", w, h, 0, l.cfg.white_point);
        return false;
    }
    const bool hdr10 = back_buffer_space == color_space::hdr10_st2084 || back_buffer_space == color_space::hdr10_hlg;
    // [Inspect]'s debug view (or skin mask) of a layer shows that layer's own picture: the layers after it are left out
    // meanwhile (they would work on the debug picture), as on the .asi route
    const int shown = chain.inspect.layer > 0 && (chain.inspect.debug_view || chain.inspect.skin_mask) &&
                              std::any_of(layers_now.begin(), layers_now.end(),
                                          [](const AddonLayer& a) { return a.number == chain.inspect.layer; })
                          ? chain.inspect.layer : 0;
    // One PresentAge for this Present's layers (as the .asi's Present chains, nr_asi_main.cpp: terminal_chain, group_reuse):
    // the layers that run now (those this swap chain or the debug view leaves out do not), several delayed layers in a row
    // one group (their anchors shared; an ordinary layer between them paired), a delayed layer last runs its rest at the
    // next Present, one among others isolated
    std::vector<const AddonLayer*> runs;
    for (const AddonLayer& l : layers_now) {
        if (shown && l.number > shown) continue;
        if (l.renodx) {
            nr::renodx::Settings st = l.rdx.values;
            st.nr_enabled = true;
            if (!present_encoding(st, format) || (!have_motion && st.present_guides == 1u)) continue;
        } else if (back_buffer_space == color_space::hdr10_hlg) continue;
        runs.push_back(&l);
    }
    nr::frame_pair::PresentAge age; age.publish = &nr::pe::Session::publish_delay;
    age.multiple = layers_now.size() > 1;
    age.interleaved_conflict = std::any_of(layers_now.begin(), layers_now.end(), addon_interleaved);
    age.terminal_chain = runs.size() > 1 && addon_delayed(*runs.back()) &&
                         std::none_of(runs.begin(), runs.end() - 1, [](const AddonLayer* l) { return addon_delayed(*l); });
    const unsigned delayed_runs = age.interleaved_conflict ? 0u : unsigned(std::count_if(layers_now.begin(), layers_now.end(), addon_delayed));
    age.isolate_chain = age.multiple && !age.terminal_chain && delayed_runs == 1;
    if (!age.interleaved_conflict) {
        unsigned first = unsigned(runs.size()), last = 0, count = 0;
        for (unsigned i = 0; i < runs.size(); ++i) if (addon_delayed(*runs[i])) { first = std::min(first, i); last = i; ++count; }
        if (count >= 2) {
            age.group_first = first; age.group_size = last - first + 1; age.paired = count != age.group_size;
            const AddonLayer& tail = *runs[last];   // (the group's kind: the last delayed layer's - its scheduler's)
            age.group_whole = (tail.renodx ? tail.rdx.values.frame_reuse_mode : tail.cfg.frame_reuse_mode) == 3u;
            age.group_followed = last + 1 < runs.size();
            age.isolate_chain = true;
        }
    }
    for (const AddonLayer& l : layers_now) {
        const auto at = std::find(runs.begin(), runs.end(), &l);
        if (at != runs.end()) {
            const unsigned k = unsigned(at - runs.begin());
            age.in_group = k >= age.group_first && k < age.group_first + age.group_size;
            age.group_index = age.in_group ? k - age.group_first : 0u;
            age.before_terminal = k + 1 < runs.size();
            age.isolated_layer = age.isolate_chain && (age.in_group || addon_delayed(l));
        } else { age.in_group = false; age.group_index = 0; age.isolated_layer = false; }
        if (shown && l.number > shown) {
            note_layer(l.number, !l.renodx, 3, ("not run while Layer " + std::to_string(shown) + "'s debug view is shown").c_str(),
                       w, h, 0, l.renodx ? 1.f : l.cfg.white_point);
            continue;
        }
        s.set_call_layer(l.number);
        s.set_call_network(l.network);
        int one = 0;
        if (l.renodx) {
            nr::pe::Session::RenoDXFrame f = base;
            f.settings = l.rdx.values;
            f.settings.nr_enabled = true;
            f.present = present_encoding(f.settings, format);
            if (!f.present) {
                report("Layer " + std::to_string(l.number) + ": the RenoDX processing cannot serve this swap chain "
                       "(colour space " + std::string(space_name(back_buffer_space)) + ", format " +
                       std::to_string(unsigned(format)) + "); it is left out");
                note_layer(l.number, false, 3, "RenoDX cannot serve this swap chain", w, h, 0, 1.f);
                continue;
            }
            if (f.present != 1) f.present_white_nits = present_white(rt, f.settings);
            if (!have_motion && f.settings.present_guides == 1u) {   // NRPresentGuides = 1: needs DLSS5_Feed's vectors
                note_layer(l.number, false, 3, "NRPresentGuides = 1 needs DLSS5_Feed's motion vectors", w, h, 0, 1.f);
                continue;
            }
            s.set_history_strength(1.0f);
            around(l.number, false);
            one = run_one(controls, &f, l.feature());
            around(l.number, true);
            note_layer(l.number, false, run_state(one), run_note(one), w, h, nr::renodx::stack_passes(f.settings), 1.f, true);
        } else {
            if (back_buffer_space == color_space::hdr10_hlg) {
                report("Layer " + std::to_string(l.number) + ": the swapchain is HLG, which the wilsjo2 "
                       "processing has no decode for; it is left out");
                note_layer(l.number, true, 3, "HLG swap chain: wilsjo2 has no decode for it", w, h, 0, l.cfg.white_point);
                continue;
            }
            nr::Controls c = l.cfg.controls;
            c.preprocess = controls.preprocess;
            // the wilsjo2 processing (nr_wilsjo2_flow.hpp) around a network-only run, as RenoDX's
            const nr::wilsjo2::Settings ws = w2_settings(c, l.cfg);
            nr::pe::Session::Wilsjo2Frame wf;
            wf.settings = &ws;
            wf.preprocess = controls.preprocess;
            s.set_history_strength(l.cfg.history);
            around(l.number, false);
            // (a member of a Bidirectional group on HDR10: the PQ frame itself, wf.hdr - its anchor converts it inside the
            // group's run (Session record_wilsjo2_flow, as the .asi's): one format for every member, RenoDX's too)
            const bool group_pq = hdr10 && age.gathering();
            wf.hdr = group_pq; wf.pq = group_pq;
            one = hdr10 && !group_pq ? run_pq(c, l.feature(), &wf) : run_one(c, nullptr, l.feature(), &wf);
            around(l.number, true);
            if (one == -2) {   // HDR10, its conversion could not run (said by pq_say): left out, the chain goes on
                note_layer(l.number, true, 3, "HDR10 swap chain: its PQ conversion could not run", w, h, 0, l.cfg.white_point);
                continue;
            }
            note_layer(l.number, true, run_state(one), run_note(one), w, h, uint32_t(c.passes), l.cfg.white_point, true);
        }
        // a group's state on each delayed member's row, after its last member (the .asi's layer_reuse_group)
        if (age.gathering() && age.group_index + 1 == age.group_size)
            for (unsigned i = 0; i < age.group_size; ++i) {
                const AddonLayer& m = *runs[age.group_first + i];
                // (a member of the other Bidirectional kind keeps its own reason: it was refused inside the group)
                const bool kind = ((m.renodx ? m.rdx.values.frame_reuse_mode : m.cfg.frame_reuse_mode) == 3u) == age.group_whole;
                nr::control::LayerStatus* r = addon_delayed(m) && kind ? view_row(m.number, false) : nullptr;
                if (!r) continue;
                const bool ready = age.group_written;
                if (!ready && age.group_reason.empty() && r->reuse == 2u && r->reuse_note[0]) continue;
                r->state = ready ? 1u : 3u; r->reuse = ready ? 1u : 2u; r->reuse_share = ready ? age.group_share : -1.f;
                std::snprintf(r->reuse_note, sizeof r->reuse_note, "%s", ready ? "" : !age.group_reason.empty() ? age.group_reason.c_str()
                              : NR_N("Waiting for the other frame reuse layers"));
                std::snprintf(r->note, sizeof r->note, "%s", r->reuse_note);
            }
        if (one < 0) break;
        ran |= one > 0;
    }
    s.set_call_layer(0);
    s.set_call_network(-1);
    return ran;
}

void feed(effect_runtime* rt, command_list* cl, resource_view rtv) {
    device* dev = rt->get_device();
    if (!vk_loaded && !load_vulkan(dev->get_api(), dev->get_api() == device_api::d3d12
                                 ? reinterpret_cast<ID3D12Device*>(dev->get_native()) : nullptr)) return;
    resource_view mv_srv{}, mv_srgb{}, d_srv{}, d_srgb{};
    if (mv_var.handle) rt->get_texture_binding(mv_var, &mv_srv, &mv_srgb);
    if (depth_var.handle) rt->get_texture_binding(depth_var, &d_srv, &d_srgb);
    const resource colour = rs::call(dev, &device::get_resource_from_view, rtv);
    resource motion_image = mv_srv.handle ? rs::call(dev, &device::get_resource_from_view, mv_srv) : resource{};
    resource depth = d_srv.handle ? rs::call(dev, &device::get_resource_from_view, d_srv) : resource{};
    if (!colour.handle) return;
    EffectRecording recording(rt, cl);
    if (!motion_image.handle && !missing_reported) {
        missing_reported = true;
        report("DLSS5_Feed.fx rendered but its DLSS5_MV texture is not bound; the pass runs "
               "without motion (no history) until it is");
    }
    static bool traced = false;
    if (!traced) log("[nr] feed: colour %llx motion %llx depth %llx", (unsigned long long)colour.handle,
                     (unsigned long long)motion_image.handle, (unsigned long long)depth.handle);
    const resource_desc cd = rs::call(dev, &device::get_resource_desc, colour);
    const unsigned w = cd.texture.width, h_ = cd.texture.height;
    if (!traced) { traced = true; log("[nr] feed: back buffer %ux%u format %u, api %x", w, h_, unsigned(cd.texture.format), unsigned(dev->get_api())); }
    if (motion_image.handle) {
        const resource_desc md = rs::call(dev, &device::get_resource_desc, motion_image);
        if (md.texture.width != w || md.texture.height != h_) {
            report("DLSS5_MV is not the back buffer's size; its vectors are read across the whole texture, "
                   "in back-buffer pixels");
        }
    }
    // DLSS5_MV is in pixels at back-buffer size, prev = uv + mv: the consumer's
    // normalized units are one over the extent, and the sign is already ours.
    float sx = w ? 1.0f / float(w) : 1.0f, sy = h_ ? 1.0f / float(h_) : 1.0f;
    bool inverted = depth_is_reversed(rt);
    // A gap: the next frame NR runs starts its history afresh (said when it runs). The reset stays asked for until a
    // frame runs: frames passed through (a network building) do not consume it.
    const bool gap = have_run && presents > presents_at_run + kResumeGap;
    if (gap) need_reset = true;
    if (hold_released) { need_reset = true; hold_released = false; }
    bool reset = need_reset;   // also a hold let go below (this frame's runs read it)
    view.width = w; view.height = h_;
    {   // the engine-data panel
        auto& pf = panel_facts;
        pf.reshade = true;
        pf.renodx = renodx_on;
        pf.format = nr::pe::panel::dxgi_format_name(uint32_t(cd.texture.format));
        pf.hdr = back_buffer_space == color_space::srgb_nonlinear ? 0
                 : back_buffer_space == color_space::extended_srgb_linear ? 3
                 : back_buffer_space == color_space::hdr10_st2084 ? 2 : -1;
        pf.hdr_why = "the swap chain's colour space";
        if (renodx_on && config.renodx.values.present_encoding != 0) pf.hdr_why = "NRPresentEncoding";
        pf.motion = motion_image.handle ? 1 : 0;
        pf.depth = depth.handle ? 1 : 0;
        pf.preprocess_exposure = config.controls.preprocess.active() ? config.controls.preprocess.exposure : 0;
        pf.white_point = renodx_on ? 0.f : config.white_point;
    }
    // An HDR10 back buffer is PQ (or HLG) over BT.2020, and nothing in this
    // pass decodes either. Running on it anyway would hand the model a picture
    // in a transfer function it has never seen and hand back a worse one, which
    // is a failure worth naming rather than a picture worth shipping.
    if (!layered) view_layers({1});   // the route without [LayerN]: its one layer
    static nr::pe::NrToggle toggle;
    const bool nr_on = toggle.frame(config.renodx);
    nr::pe::layer_keys_frame();
    view.nr_on = nr_on ? 1u : 0u;
    // Refuse the layer before HDR conversion, HUD composition, Inspect, or any network work.
    // A mixed chain handles each blocked layer in run_layers and runs the others normally.
    // HDR10 (PQ) is decoded for the wilsjo2 processing around its run (run_pq); HLG is not.
    if (!layered && !renodx_on && back_buffer_space == color_space::hdr10_hlg) {
        report("the swapchain is HLG; this pass has no decode for it, so the frame is left alone - switch the game to "
               "SDR, scRGB or HDR10 (PQ)");
        note_layer(1, true, 3, "HLG swap chain: wilsjo2 has no decode for it", w, h_, 0, config.white_point);
        return;
    }
    const bool pq_frame = !renodx_on && back_buffer_space == color_space::hdr10_st2084;
    // scRGB: the back buffer is linear light with 1.0 at SDR white, so the
    // runtime has to encode it for the model exactly as it does an upscaler's
    // input. Without this the model is shown linear values as if they were
    // display-referred, which is what once made the upscaler path dark and
    // blocky - and on this route nothing downstream would bound it.
    const bool linear_hdr = back_buffer_space == color_space::extended_srgb_linear;
    const nr::Controls& controls = config.controls;
    bool ran = false;
    if (!session) session_device = dev;
    auto& s = the_session();
    s.set_call_layer(layered ? 0 : 1);
    // [RenoDX] Enabled at start: RenoDX's processing around the network (nr_renodx.hpp), its other keys as the file has
    // them now.
    nr::pe::Session::RenoDXFrame renodx_frame;
    renodx_frame.hdr_flag = linear_hdr;
    // DLSS5_MV can remain bound while its provider is disabled. Keep legacy's handling of that texture,
    // but do not offer temporal fast passes without the selected provider actually enabled.
    const int provider = feed_provider(rt);
    const effect_technique provider_technique = provider == 2
        ? rs::call(rt, &effect_runtime::find_technique, kVortEffect, kVortTechnique)
        : provider == 3 ? rs::call(rt, &effect_runtime::find_technique, kLumeniteEffect, kLumeniteTechnique)
                        : effect_technique{};
    renodx_frame.fast_motion_available = motion_image.handle && (provider == 2 || provider == 3
        ? provider_technique.handle && rt->get_technique_state(provider_technique) : provider != 0);
    renodx_frame.after_upscale = true;
    renodx_frame.settings = config.renodx.values;
    if (!layered && chain.inspect.layer == 1) renodx_frame.settings.debug_view = chain.inspect.debug_view;
    renodx_frame.settings.nr_enabled = nr_on;
    {   // RenoDX's NR screenshot (nr_screenshot.hpp), taken by a RenoDX layer: this route's final picture is the presented frame
        static nr::pe::KeyPress screenshot_key;
        const auto& r = config.renodx;
        nr::pe::screenshot::configure({r.screenshot_source, r.screenshot_format, r.screenshot_layout,
                                       r.screenshot_jpeg_quality, r.screenshot_max_mb});
        if (screenshot_key.frame(r.screenshot_key)) nr::pe::screenshot::request();
        nr::pe::screenshot::tick();
    }
    renodx_frame.preprocess = controls.preprocess;
    const nr::pe::Session::RenoDXFrame* renodx = renodx_on ? &renodx_frame : nullptr;
    if (renodx && !layered) {
        renodx_frame.present = present_encoding(renodx_frame.settings, static_cast<DXGI_FORMAT>(cd.texture.format));
        if (!renodx_frame.present) {
            report("the RenoDX-style option cannot serve this swap chain (colour space " +
                   std::string(space_name(back_buffer_space)) + ", format " + std::to_string(unsigned(cd.texture.format)) +
                   "); the frame is left alone");
            note_layer(1, false, 3, "RenoDX cannot serve this swap chain", w, h_, 0, 1.f);
            return;
        }
        if (renodx_frame.present != 1) renodx_frame.present_white_nits = present_white(rt, renodx_frame.settings);
    }
    // NRPresentGuides: Required needs DLSS5_Feed's motion vectors; Optional runs on neutral ones without them, Never
    // always (Session::Impl::neutral_motion).
    if (renodx && !layered && !motion_image.handle && renodx_frame.settings.present_guides == 1u) {
        report("the RenoDX-style option needs DLSS5_Feed's motion vectors (NRPresentGuides = 1); the frame is left alone "
               "until they are bound");
        note_layer(1, false, 3, "NRPresentGuides = 1 needs DLSS5_Feed's motion vectors", w, h_, 0, 1.f);
        return;
    }
    // NR on / off (NeuralUplift as NRToggleKey left it) is every layer's, this route's one without [LayerN] too
    if (!layered && !renodx && !renodx_frame.settings.nr_enabled) {
        note_layer(1, true, 3, "NR is off (toggle key)", w, h_, 0, config.white_point);
        return;
    }

    // The sampled pair: evaluates 1, 2, 3 and then every 300th, as the model's
    // readback does. Drain first, because the staging pair is reused and the
    // copy below would overwrite what is about to be read.
    // NR_DEBUG_DUMP_RUN=<n> (a measurement aid): also every 4th evaluation of the 32 from the n-th, for how steady a
    // still picture stays; NR_DEBUG_DUMP_COUNT / NR_DEBUG_DUMP_STEP change the 32 and the 4 (a run of final pictures
    // for a test that cannot read them itself: the Vulkan route's presented image).
    const auto env_number = [](const char* name, uint64_t fallback) {
        char v[16] = {};
        return GetEnvironmentVariableA(name, v, sizeof v) > 0 ? std::strtoull(v, nullptr, 10) : fallback;
    };
    static const uint64_t run_from = env_number("NR_DEBUG_DUMP_RUN", 0),
                          run_count = env_number("NR_DEBUG_DUMP_COUNT", 32),
                          run_step = std::max<uint64_t>(1, env_number("NR_DEBUG_DUMP_STEP", 4));
    const bool sample = debug_dump_on() &&
                        (++dump_state.seen <= 3 || dump_state.seen % 300 == 0 ||
                         (run_from && dump_state.seen >= run_from && dump_state.seen < run_from + run_count &&
                          (dump_state.seen - run_from) % run_step == 0));
    bool sampling = false;
    if (debug_dump_on()) {
        // the last pair's copies done before it is read: D3D12 keeps more than one frame in flight (a dump every
        // frame read its staging pair before the copy into it had run)
        if (dump_state.pending) rt->get_command_queue()->wait_idle();
        dump_drain(dev);
        if (sample && dump_ensure(dev, w, h_, cd.texture.format)) {
            const resource_usage rt_usage = resource_usage::render_target, cs = resource_usage::copy_source;
            cl->barrier(1, &colour, &rt_usage, &cs);
            cl->copy_texture_region(colour, 0, nullptr, dump_state.before, 0, nullptr);
            cl->barrier(1, &colour, &cs, &rt_usage);
            sampling = true;
        }
    }
    // One run of NR on the back buffer, in place: the route's one layer, or one layer of the NR chain ([LayerN], each its
    // own feature, so its own history). -1: the frame cannot be served at all (said by report()), else whether it ran.
    // What a run works on: the back buffer, or (a wilsjo2 layer on an HDR10 swap chain) pq.lin, linear light
    struct RunTarget { resource colour; resource_desc cd; bool linear; };
    RunTarget tgt{colour, cd, linear_hdr};
    bool hold_running = false;
    auto run_one = [&](const nr::Controls& controls, const nr::pe::Session::RenoDXFrame* renodx, uint64_t feature,
                       const nr::pe::Session::Wilsjo2Frame* w2f = nullptr) -> int {
        // A layer after one that shows its frames late (run_layers' PresentAge): its picture is the frame `frames` Presents
        // back - that frame's vectors and depth (guide_ring; not kept: none, its history afresh), and its history afresh
        // when that age changes (as the .asi's shown_guides / age_changed). Put back after this run.
        struct LateGuides {
            resource& m; resource& d; bool& r;
            const resource sm, sd; const bool sr;
            bool on;
            ~LateGuides() { if (on) { m = sm; d = sd; r = sr; } }
        } late{motion_image, depth, reset, motion_image, depth, reset, false};
        if (const nr::frame_pair::PresentAge* age = nr::frame_pair::PresentAge::active; age && !hold_running) {   // (a hold: its own inputs)
            uint8_t& seen = input_age[feature];
            const bool changed = seen != uint8_t(age->frames);
            seen = uint8_t(age->frames);
            if (age->frames || changed) {
                late.on = true;
                const bool kept = !age->frames || guide_ring_of(frame_tag_shown(), &motion_image, &depth);   // (the stage's tag)
                if (!kept) {
                    motion_image = depth = resource{};
                    reset = true;
                }
                if (changed) reset = true;
                static std::map<uint64_t, int> said;
                if (changed) said[feature] = 0;
                if (said[feature]++ < 4)
                    log("[nr] layer feature #%llu: its picture %u frame(s) late (tag %llu): that frame's guides %s%s",
                        (unsigned long long)feature, unsigned(age->frames), (unsigned long long)frame_tag_shown(),
                        !age->frames ? "not needed" : kept ? "kept" : "not kept (none read, its history afresh)",
                        changed ? " - the age changed: its history afresh" : "");
            }
        }
        auto& held_input = inspect_input;
        nr::pe::Session::RenoDXFrame held_frame;
        const bool use_hold = hold_running && held_input.held;
        const bool live_linear = tgt.linear;
        struct RestoreLinear { bool& value; bool saved; ~RestoreLinear() { value = saved; } } restore_linear{tgt.linear, live_linear};
        if (use_hold) {
            if (!held_input.metadata) {
                held_input.linear = tgt.linear;
                if (renodx) { held_input.encoding = renodx->present; held_input.white = renodx->present_white_nits; }
                held_input.metadata = true;
            }
            tgt.linear = held_input.linear;
            if (renodx) {
                held_frame = *renodx; held_frame.hdr_flag = held_input.linear;
                held_frame.present = held_input.encoding; held_frame.present_white_nits = held_input.white;
                renodx = &held_frame;
            }
        }
        // a wilsjo2 layer: its flow, on linear light when the target is (scRGB, a decoded HDR10 frame)
        nr::pe::Session::Wilsjo2Frame w2frame;
        if (w2f) { w2frame = *w2f; w2frame.present_id = presents; w2frame.hdr = tgt.linear || w2f->hdr; w2frame.fast_motion = renodx_frame.fast_motion_available;
                   w2frame.reuse_host = true; }   // (its FrameReuse: around the flow, as the .asi's Present layers)
        const nr::pe::Session::Wilsjo2Frame* const w2run = w2f ? &w2frame : nullptr;
        bool ran = false;
        // DXVK builds D3D10 on its D3D11: an ID3D10Device or ID3D10Texture2D answers QueryInterface with the
        // D3D11 object underneath (src/d3d10/d3d10_device.cpp, d3d10_texture.cpp), and the D3D11 path asks for
        // every interface it uses that way. So a D3D10 game on DXVK takes the D3D11 path with ReShade's D3D10
        // natives; the native D3D10 runtime (whose device has no D3D11 underneath) takes the bridge below.
        device_api api = dev->get_api();
        if (api == device_api::d3d10) {
            IUnknown* d11 = nullptr;
            if (SUCCEEDED(reinterpret_cast<IUnknown*>(dev->get_native())->QueryInterface(__uuidof(ID3D11Device),
                                                                                          reinterpret_cast<void**>(&d11))) &&
                d11) {
                d11->Release();
                api = device_api::d3d11;
            }
        }
        switch (api) {
        case device_api::d3d10:
        case device_api::d3d11: {
            nr::pe::Session::D3D11Frame f{};
            f.device = reinterpret_cast<IUnknown*>(dev->get_native());
            f.target = reinterpret_cast<IUnknown*>(tgt.colour.handle);
            f.motion = reinterpret_cast<IUnknown*>(motion_image.handle);
            f.depth = reinterpret_cast<IUnknown*>(depth.handle);
            f.depth_inverted = inverted;
            f.motion_scale_x = sx; f.motion_scale_y = sy;
            f.reset = reset;
            f.linear_hdr = tgt.linear;
            f.renodx = renodx;
            f.wilsjo2 = w2run;
            f.feature = feature;
            // The native D3D10 runtime (ReShade as dxgi.dll): the bridge with keyed mutexes.
            ran = api == device_api::d3d10 ? s.run_d3d10(f, controls) : s.run_d3d11(f, controls);
            break;
        }
        case device_api::d3d12: {
            auto* device = reinterpret_cast<ID3D12Device*>(dev->get_native());
            if (s.bridged(device)) {
                // The native runtime: ReShade's effect list is its own immediate list, so the frame is
                // handed over at queue level - flush it, copy in, our queue, copy out - and nothing is
                // recorded into a list ReShade keeps state for.
                command_queue* queue = rt->get_command_queue();
                nr::pe::Session::D3D12QueueFrame f{};
                f.device = device;
                f.queue = reinterpret_cast<ID3D12CommandQueue*>(queue->get_native());
                f.flush = [queue] { queue->flush_immediate_command_list(); };
                f.target = reinterpret_cast<ID3D12Resource*>(tgt.colour.handle);
                f.target_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
                // ReShade's shader_resource usage is both shader-resource states.
                f.motion = reinterpret_cast<ID3D12Resource*>(motion_image.handle);
                f.motion_state = D3D12_RESOURCE_STATES(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                f.depth = reinterpret_cast<ID3D12Resource*>(depth.handle);
                f.depth_state = D3D12_RESOURCE_STATES(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                f.depth_inverted = inverted;
                f.motion_scale_x = sx; f.motion_scale_y = sy;
                f.reset = reset;
                f.linear_hdr = tgt.linear;
                f.renodx = renodx;
                f.wilsjo2 = w2run;
                f.feature = feature;
                ran = s.run_d3d12_queue(f, controls);
                break;
            }
            auto* list = reinterpret_cast<ID3D12GraphicsCommandList*>(cl->get_native());
            // ReShade renders its techniques with the back buffer as a render
            // target (DLSS5-Feeder moves it from exactly that state). Move it to
            // UAV through ReShade's own barrier so its tracking agrees with what
            // the pass does, and put it back after.
            const resource_usage from = resource_usage::render_target, to = resource_usage::unordered_access;
            cl->barrier(1, &tgt.colour, &from, &to);
            nr::pe::Session::EngineResources r{};
            r.motion = reinterpret_cast<ID3D12Resource*>(motion_image.handle);
            r.motion_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            r.depth = reinterpret_cast<ID3D12Resource*>(depth.handle);
            r.depth_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            r.depth_inverted = inverted;
            r.motion_scale_x = sx; r.motion_scale_y = sy;
            r.reset = reset;
            r.feature = feature;
            // The D3D12 path asks the question the other way round, and its default
            // said "not encoded" - so a float SDR back buffer used to be tone mapped
            // for no reason while D3D11 and Vulkan left an HDR one raw. One answer
            // for all three now.
            r.colour_encoded = !tgt.linear;
            r.wilsjo2 = w2run;
            // an unsplit frame reuse network run in parts: the first in ReShade's list, the others in the session's,
            // each alone on ReShade's queue right after the run (ReShade's list flushed first) - its own list only
            if (recording.immediate)
                s.pieces_on_queue(VK_NULL_HANDLE, 0, reinterpret_cast<ID3D12CommandQueue*>(rt->get_command_queue()->get_native()),
                                  [q = rt->get_command_queue()] { q->flush_immediate_command_list(); });
            ran = renodx ? s.run_renodx(device, list, reinterpret_cast<ID3D12Resource*>(tgt.colour.handle),
                                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, r, controls,
                                        reinterpret_cast<ID3D12Resource*>(tgt.colour.handle),
                                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, *renodx)
                         : s.run_after(device, list, reinterpret_cast<ID3D12Resource*>(tgt.colour.handle),
                                       D3D12_RESOURCE_STATE_UNORDERED_ACCESS, r, controls);
            cl->barrier(1, &tgt.colour, &to, &from);
            break;
        }
        case device_api::vulkan: {
            // ReShade as a Vulkan layer: its natives are the raw Vulkan handles.
            // The device/instance/queue come from watching vulkan-1.dll (the
            // add-on loads inside ReShade's vkCreateInstance, before the game's
            // vkCreateDevice), and the command list is the one ReShade records
            // its techniques into, so the pass lands in order with them.
            auto h = nr::pe::vkdevice::handles();
            const auto rs_device = reinterpret_cast<VkDevice>(static_cast<uintptr_t>(dev->get_native()));
            h.device = rs_device;   // ReShade's word on the device; the watcher supplies the rest
            if (!h.valid()) {
                report("the game's Vulkan instance/physical device were not seen (the add-on has to be loaded by "
                       "ReShade's Vulkan layer before the game creates its device)");
                return -1;
            }
            VkQueue queue{}; uint32_t family{};
            if (!nr::pe::vkdevice::queue_for(rs_device, &queue, &family)) {
                report("no graphics+compute queue of the game's was seen; nothing to upload the weights on");
                return -1;
            }
            vk_session_queue(s, queue, family);
            // frame reuse's parts waiting from the Present before run first, each in a list of the session's on ReShade's
            // queue: ReShade's own list cannot take a secondary list (its vkCmdExecuteCommands hook hands its depth add-on a
            // null command list for it - a crash). Before `cmd` is read: the submit may flush ReShade's list.
            command_queue* const rs_queue = rt->get_command_queue();
            const VkQueue rq = reinterpret_cast<VkQueue>(static_cast<uintptr_t>(rs_queue->get_native()));
            uint32_t rf = UINT32_MAX;
            if (rq == queue) rf = family; else (void)nr::pe::vkdevice::family_of(rq, &rf);
            s.run_waiting_parts(presents, rq, rf);
            auto cmd = reinterpret_cast<VkCommandBuffer>(static_cast<uintptr_t>(cl->get_native()));
            nr::pe::Session::VulkanFrame f{};
            // VkImage is a 64-bit non-dispatchable handle on both bitnesses; the
            // C-style cast is the one spelling valid for a pointer (x64) and an
            // integer (x86) alike.
            f.colour = (VkImage)tgt.colour.handle;
            f.colour_format = vk_colour_of(static_cast<DXGI_FORMAT>(tgt.cd.texture.format));
            f.width = w; f.height = h_;
            // ReShade's word on the image's usage, in Vulkan's terms (the runtime reads and writes a
            // sampled + storage back buffer in place).
            const auto vk_usage = [](resource_usage u) {
                VkImageUsageFlags v = 0;
                if ((u & resource_usage::shader_resource) != 0) v |= VK_IMAGE_USAGE_SAMPLED_BIT;
                if ((u & resource_usage::unordered_access) != 0) v |= VK_IMAGE_USAGE_STORAGE_BIT;
                if ((u & resource_usage::copy_source) != 0) v |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
                if ((u & resource_usage::copy_dest) != 0) v |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
                return v;
            };
            f.colour_usage = vk_usage(tgt.cd.usage);
            if (motion_image.handle) {
                const resource_desc md = rs::call(dev, &device::get_resource_desc, motion_image);
                f.motion = (VkImage)motion_image.handle;
                f.motion_format = nr::pe::vulkan_format_of(static_cast<DXGI_FORMAT>(md.texture.format));
                f.motion_width = md.texture.width; f.motion_height = md.texture.height;
                f.motion_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                f.motion_usage = vk_usage(md.usage);
            }
            if (depth.handle) {
                const resource_desc dd = rs::call(dev, &device::get_resource_desc, depth);
                f.depth = (VkImage)depth.handle;
                f.depth_format = nr::pe::vulkan_format_of(static_cast<DXGI_FORMAT>(dd.texture.format));
                f.depth_width = dd.texture.width; f.depth_height = dd.texture.height;
                f.depth_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                f.depth_usage = vk_usage(dd.usage);
            }
            f.depth_inverted = inverted;
            f.motion_scale_x = sx; f.motion_scale_y = sy;
            f.reset = reset;
            f.linear_hdr = tgt.linear;
            if (f.colour_format == VK_FORMAT_UNDEFINED) {
                report("the back buffer's format is not one this pass accepts");
                return -1;
            }
            // ReShade renders techniques with the back buffer as a render target;
            // move it through ReShade's own barriers so its layout tracking and
            // ours agree: copy source for the pass's read, render target again
            // after. The runtime copies the frame out and the answer back itself
            // and leaves the image as it found it (VulkanFrame::in_place).
            const resource_usage rt = resource_usage::render_target, src = resource_usage::copy_source,
                                 dst = resource_usage::copy_dest;
            cl->barrier(1, &tgt.colour, &rt, &src);
            f.colour_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            f.in_place = true;
            f.renodx = renodx;
            f.wilsjo2 = w2run;
            f.feature = feature;
            // an unsplit frame reuse network run in parts: the first in ReShade's list, the others in the session's,
            // each alone on ReShade's queue right after the run (ReShade's list flushed first) - its own list only
            if (recording.immediate && rf != UINT32_MAX)
                s.pieces_on_queue(rq, rf, nullptr, [rs_queue] { rs_queue->flush_immediate_command_list(); });
            const VkImage out = s.run_vulkan(h, cmd, f, controls);
            cmd = reinterpret_cast<VkCommandBuffer>(static_cast<uintptr_t>(cl->get_native()));   // (a flush begins another)
            if (out == f.colour) {
                cl->barrier(1, &tgt.colour, &src, &rt);
                ran = true;
            } else if (out) {
                cl->barrier(1, &tgt.colour, &src, &dst);
                VkImageCopy region{};
                region.srcSubresource = region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                region.extent = {w, h_, 1};
                vkCmdCopyImage(cmd, out, VK_IMAGE_LAYOUT_GENERAL, f.colour, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
                cl->barrier(1, &tgt.colour, &dst, &rt);
                ran = true;
            } else {
                cl->barrier(1, &tgt.colour, &src, &rt);
            }
            break;
        }
        default:
            report("this graphics API is not handled by the ReShade add-on (D3D10, D3D11, D3D12 and Vulkan are)");
            return -1;
        }
        return ran ? 1 : 0;
    };
    // A wilsjo2 layer on an HDR10 swap chain: run on pq.lin (decoded before, encoded back after). -2: cannot run here.
    const auto run_pq = [&](const nr::Controls& c, uint64_t feature, const nr::pe::Session::Wilsjo2Frame* w2f) -> int {
        if (!pq_begin(dev, cl, colour, w, h_, cd.texture.format)) return -2;
        tgt = RunTarget{pq.lin, pq.lin_desc, true};
        const int one = run_one(c, nullptr, feature, w2f);
        tgt = RunTarget{colour, cd, linear_hdr};
        if (one > 0 && !pq_end(dev, cl, colour)) return -2;
        return one;
    };
    // [Inspect]: Layer 0 (the final picture: every layer runs at Present here) around all of them, Layer N around its
    // own run (the layer page's number; the route without [LayerN] is layer 1)
    const nr::pe::InspectConfig& ic = chain.inspect;
    const bool hold = ic.hold && ic.layer > 0;
    const bool ensured = (ic.compare || !ic.apply_model || hold) && inspect_ensure(dev, w, h_, cd.texture.format);
    // the fitted side by side's images go when it is not shown (its program stays)
    if (inspect_fit.off.handle && !(ic.compare == 1 && ic.apply_model && ic.zoom < 1.999f)) inspect_fit_release(true);
    // let go: the layers start their history again next frame (the fork returns to the live frame with a reset; this
    // route resets the whole frame's layers together)
    // a hold let go (also by a change of layer): this frame's run starts its history again - the first live frame
    if (inspect_input.held && (!ensured || !hold || inspect_input.layer != ic.layer)) reset = true;
    if (!ensured || !hold || inspect_input.layer != ic.layer) inspect_input.held = false;
    inspect_input.layer = ic.layer;
    const bool inspecting = ensured && (ic.compare || !ic.apply_model);
    const bool whole = inspecting && ic.layer == 0;
    // F5 / Compare with a layer that shows its frames late: set against the input of the frame shown (ToolRing)
    const bool reuse_late = layers_reuse_late();
    const bool want_shot = nr::pe::screenshot::wants_final();
    const bool late_shot = reuse_late && want_shot, late_compare = reuse_late && inspecting;
    if (!late_shot && tool_shot.dev) tool_ring_release(tool_shot);
    if (!late_compare && tool_compare.dev) tool_ring_release(tool_compare);
    nr::frame_pair::Observation pair(reuse_late);   // (the frame's tag: the rings, HUD FIX, the pair tools)
    if (late_shot) tool_take(tool_shot, dev, cl, colour, w, h_, cd.texture.format, true, pair.output);
    if (whole && late_compare) tool_take(tool_compare, dev, cl, colour, w, h_, cd.texture.format, false, pair.output);
    else if (whole) inspect_take(cl, colour, inspect_copies.off);
    bool shot_chain = false;
    const auto shot_frame = [&](bool after) {
        const resource_usage rt_state = resource_usage::render_target, ua = resource_usage::unordered_access;
        cl->barrier(1, &colour, &rt_state, &ua);
        raw_pass(dev, cl, [&](VkCommandBuffer cmd, const nr::HostDevice&, const auto& image) {
            const auto im = image(colour);
            if (after) s.capture_end(cmd, im.image, im.layout);
            else shot_chain = s.capture_begin(cmd, im.image, im.format, w, h_, im.layout,
                back_buffer_space == color_space::hdr10_st2084 ? 2 : back_buffer_space == color_space::extended_srgb_linear ? 1 : 0,
                "present");
            return true;
        });
        cl->barrier(1, &colour, &ua, &rt_state);
    };
    if (want_shot && !late_shot) shot_frame(false);
    struct ShotGuard { nr::pe::Session& s; bool& active; ~ShotGuard() { if (active) s.capture_abort(); } } shot_guard{s, shot_chain};
    // HUD FIX around every layer (composed before a final-picture comparison shows it)
    const HudPlan hud_plan = hudfix_plan(dev, cl, colour.handle);
    const bool hud_on = hudfix_begin(dev, cl, colour, w, h_, cd.texture.format, hud_plan);
    // An early return after the captured image was installed must restore the game's frame, including its HUD.
    struct HudRestore {
        command_list* cl;
        resource colour, back;
        bool active;
        ~HudRestore() {
            if (active && back.handle) hudfix_copy(cl, back, resource_usage::unordered_access, colour, resource_usage::render_target);
        }
    } hud_restore{cl, colour, hudfix.back, hud_on && hud_plan.captured};
    const resource live_depth = depth, live_motion = motion_image;
    const bool live_inverted = inverted;
    const float live_sx = sx, live_sy = sy;
    const bool live_reset = reset;
    const auto around = [&](int number, bool after) {
        if (!ensured || ic.layer != number) return;
        if (!after && hold) {
            const bool was_held = inspect_input.held;
            hold_running = inspect_hold(cl, colour, depth, motion_image, inverted, sx, sy);
            if (hold_running && was_held) reset = false;
        }
        if (after) {
            hold_running = false;
            depth = live_depth; motion_image = live_motion; inverted = live_inverted;
            sx = live_sx; sy = live_sy; reset = live_reset;
        }
        if (!inspecting) return;
        // (a frame reuse group's member: its work runs inside the group's run, at the last member's - no before / after of its
        // own to set against each other (the last member's "before" is the group's input); the whole picture's Compare is)
        if (const auto* ga = nr::frame_pair::PresentAge::active; ga && ga->gathering()) return;
        if (!after) {
            if (late_compare) tool_take(tool_compare, dev, cl, colour, w, h_, cd.texture.format, false, pair.output);
            else inspect_take(cl, colour, inspect_copies.off);
            return;
        }
        if (late_compare) {   // (the layer's input of the picture shown; none kept: not drawn this frame)
            const resource before = tool_input(tool_compare, pair.output);
            if (!before.handle) return;
            tool_copy(cl, before, inspect_copies.off, false);
        }
        inspect_show(cl, colour, rtv, ic, w, h_);
    };
    if (!layered) {
        around(1, false);
        nr::Controls one_layer = controls;   // the route without [LayerN]: [Inspect]'s debug views of its one layer
        if (!renodx && chain.inspect.layer == 1) {
            one_layer.debug_view = chain.inspect.debug_view;
            one_layer.show_skin_mask = chain.inspect.skin_mask;
        }
        // Same identity as explicit Layer1; feature 0 must never share this runtime with named layers.
        const uint64_t feature = renodx ? 3u : 2u;
        // wilsjo2 from [DlssNr]: the shared flow around a network-only run (as a [LayerN] wilsjo2 layer)
        const nr::wilsjo2::Settings ws = w2_settings(one_layer, config);
        nr::pe::Session::Wilsjo2Frame wf;
        wf.settings = &ws;
        wf.preprocess = controls.preprocess;
        const int one = pq_frame ? run_pq(one_layer, feature, renodx ? nullptr : &wf)
                                 : run_one(one_layer, renodx, feature, renodx ? nullptr : &wf);
        around(1, true);
        if (one == -2) {   // HDR10, its conversion could not run (said by pq_say): the frame is left alone
            note_layer(1, true, 3, "HDR10 swap chain: its PQ conversion could not run", w, h_, 0, config.white_point);
            return;
        }
        if (renodx && !renodx_frame.settings.nr_enabled)   // RenoDX's stage passes the frame through
            note_layer(1, false, 3, "NR is off (toggle key)", w, h_, 0, 1.f);
        else
            note_layer(1, !renodx, run_state(one), run_note(one), w, h_,
                       renodx ? nr::renodx::stack_passes(renodx_frame.settings) : uint32_t(controls.passes), config.white_point, true);
        if (one < 0) return;
        ran = one > 0;
    } else {
        guide_ring_keep(dev, cl, motion_image, depth);   // (a delayed layer with a layer after it: this frame's guides kept)
        ran = run_layers(rt, s, renodx_frame, controls, motion_image.handle != 0, static_cast<DXGI_FORMAT>(cd.texture.format), w, h_,
                         run_one, around, run_pq);
    }
    // (a late picture: composed with its own frame's pair, whether this Present captured or not)
    if (hud_on || (hudfix.ring_dev && frame_tag_shown() != frame_tag_now())) {
        if (hudfix_end(dev, cl, colour, hud_plan)) hud_restore.active = false;
    }
    if (late_shot && ran && !shot_chain) {   // the input of the picture shown (none kept: the request waits for a frame that has it)
        const resource before = tool_input(tool_shot, pair.output);
        if (before.handle && tool_shot.scratch.handle) {
            const resource_usage rt_state = resource_usage::render_target, cs = resource_usage::copy_source,
                                 cdst = resource_usage::copy_dest;
            cl->barrier(1, &colour, &rt_state, &cs);   // the picture aside, that input into the back buffer for the shot's first half
            cl->copy_texture_region(colour, 0, nullptr, tool_shot.scratch, 0, nullptr);
            cl->barrier(1, &colour, &cs, &rt_state);
            tool_copy(cl, before, colour, true);
            shot_frame(false);
            tool_copy(cl, tool_shot.scratch, colour, true);
            (void)cdst;
        }
    }
    if (shot_chain && ran) { shot_frame(true); shot_chain = false; }
    if (whole && late_compare) {   // (the input of the picture shown; none kept: not drawn this frame)
        const resource before = tool_input(tool_compare, pair.output);
        if (before.handle) { tool_copy(cl, before, inspect_copies.off, false); inspect_show(cl, colour, rtv, ic, w, h_); }
    } else if (whole) inspect_show(cl, colour, rtv, ic, w, h_);
    if (sampling) {
        const resource_usage rt_usage = resource_usage::render_target, cs = resource_usage::copy_source;
        cl->barrier(1, &colour, &rt_usage, &cs);
        cl->copy_texture_region(colour, 0, nullptr, dump_state.after, 0, nullptr);
        cl->barrier(1, &colour, &cs, &rt_usage);
        dump_state.pending = true;
    }
    report(s.status());
    if (ran && gap)
        log("[nr] NR runs again after %llu frame(s) without it: history restarts",
            (unsigned long long)(presents - presents_at_run - 1));
    if (ran) { have_run = true; presents_at_run = presents; need_reset = false; }
    if (ran) ++frames_run; else ++frames_declined;
    if ((frames_run + frames_declined) % 240 == 0)
        log("[nr] frames: %u enhanced, %u declined; %.2f ms on the GPU (network %.2f, route %.2f); %s", frames_run,
            frames_declined, s.gpu_ms(), s.network_ms(), std::max(s.gpu_ms() - s.network_ms(), 0.0f),
            s.vram_line().c_str());
}

// ---- the add-on's page, in ReShade's overlay (its Add-ons tab, under this add-on's name) ------------------------------
// NR Control's layout and parts (nr_control_pages.hpp, as the .asi route draws them): what runs and what it costs, the NR
// chain and the selected layer's page, then the keys for every layer. Every change is written into dlssnr-amd.ini in
// place (nr_ini_edit.hpp: comments and the other sections stay) and the frames take it from the file (settings(), the
// session's network switch), as on the .asi route.
const char* network_name(int n) { return n >= 0 ? nr::control_ui::net_name(n) : "?"; }

// The build's progress as a fraction and a phrase (nr::g_build_stage).
float build_fraction(const nr::pe::Session::State& st, char* text, size_t n) { return nr::pe::build_progress(st, text, n); }

// The route without [LayerN] running [DlssNr], as a wilsjo2 layer's keys ([LayerN] Processing = wilsjo2, read by
// layer_config: the original's names and numbers), from the file as the frames read it (config).
void dlssnr_as_layer(nr::ini_edit::Ini& ini, const std::string& sec) {
    const nr::Controls& c = config.controls;
    char v[64];
    const auto num = [&](const char* key, float x) { std::snprintf(v, sizeof v, "%g", double(x)); ini.set(sec, key, v); };
    const auto flag = [&](const char* key, bool b) { ini.set(sec, key, b ? "true" : "false"); };
    num("Style", float(c.style)); num("Intensity", c.intensity); num("LocalStructure", c.local_structure);
    num("LocalTone", c.local_tone); num("SkinStructure", c.skin_structure); flag("AutoMask", c.automatic_mask);
    num("TransferStrength", c.detail_strength); num("ColourStrength", c.colour_strength); num("MaxRatio", c.max_ratio);
    num("ReversibleMode", float(c.reversible_mode)); num("ReplaceDetailStrength", c.replace_detail);
    num("WorkingScale", config.model_scale); num("Downscale", float(config.downscale)); num("Transfer", float(nr::kEnlargeToIni[std::clamp(c.transfer, 0, 4)]));
    num("ClassicScaler", float(c.classic_scaler)); num("ScalingDownscaler", float(c.scaling_downscaler));
    flag("SpatialCompression", config.spatial.on);
    num("SpatialCenterX", config.spatial.centre[0]); num("SpatialCenterY", config.spatial.centre[1]);
    num("SpatialWorkX", config.spatial.work[0]); num("SpatialWorkY", config.spatial.work[1]);
    num("SpatialOffsetX", config.spatial.offset[0]); num("SpatialOffsetY", config.spatial.offset[1]);
    num("SpatialShiftX", config.spatial.shift[0]); num("SpatialShiftY", config.spatial.shift[1]);
    num("WhitePointScale", config.white_point);
    flag("SkinProtection", c.skin_protection); num("SkinDetail", c.skin_detail); num("SkinColour", c.skin_colour);
    num("EnvironmentDetail", c.environment_detail); num("EnvironmentColour", c.environment_colour);
    num("PostHistory", config.history); flag("NoiseEveryFrame", c.noise_every_frame); flag("ApplyModel", c.apply_model);
    flag("PreHistory", c.pre_history);
    num("Passes", float(c.passes)); flag("UnlockPasses", config.unlock_passes); flag("ColourLimit", config.colour_limit);
    ini.set(sec, "PassesMode", config.passes_mode == 1 ? "fast" : "legacy");
    num("FastMethod", float(config.fast_method));
    num("FastInterleavedPasses", float(config.fast_interleaved_passes));
    num("FastInterleavedPreset", float(config.fast_interleaved_preset));
    flag("FastInterleavedDepthDisocclusion", config.fast_interleaved_depth_disocclusion);
    for (int m = 0; m < 3; ++m) {   // each method's own (Fast<Method>Passes / HaloLimit / Fine)
        static const char* const names[] = {"FastExtrapolation", "FastFeedback", "FastHybrid"};
        const std::string n = names[m];
        num((n + "Passes").c_str(), config.fast_passes[m]); flag((n + "HaloLimit").c_str(), config.fast_halo_limit[m]);
        num((n + "Fine").c_str(), config.fast_fine[m]);
    }
    num("FastEditStrength", config.fast_edit_strength);
    for (int n = 2; n <= nr::pe::kMaxPasses; ++n) {
        const nr::pe::PassOverride& o = config.pass[size_t(n) - 2];
        const std::string pre = "Pass" + std::to_string(n);
        if (o.style) num((pre + "Style").c_str(), float(*o.style));
        if (o.intensity) num((pre + "Intensity").c_str(), *o.intensity);
        if (o.local_structure) num((pre + "LocalStructure").c_str(), *o.local_structure);
        if (o.local_tone) num((pre + "LocalTone").c_str(), *o.local_tone);
        if (o.skin_structure) num((pre + "SkinStructure").c_str(), *o.skin_structure);
        if (o.automatic_mask) flag((pre + "AutoMask").c_str(), *o.automatic_mask);
    }
}

// The NR chain on this route (nr_control_pages.hpp ChainEditor): every layer runs at Present, on the frame ReShade hands
// over. A file without [LayerN] is the route as it runs: RenoDX ([RenoDX] Enabled = 1 when the game started), else
// wilsjo2 from [DlssNr]; its first change writes it as [Layer1].
nr::ini_edit::Ini legacy_page{std::filesystem::path{}};   // [DlssNr] as [Layer1] for the page; never saved
bool legacy_enabled(const nr::ini_edit::Ini& ini) {
    if (renodx_on) return true;
    std::string v = ini.get("DlssNr", "Enabled", "true");
    for (char& ch : v) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    return !(v == "0" || v == "false" || v == "off" || v == "no");
}
const nr::control_ui::ChainRoute kReShadeChain = [] {
    nr::control_ui::ChainRoute r;
    r.present_only = true;
    r.placement_default = "present";
    r.added_processing = "RenoDX";
    r.added_placement = "present";
    r.chain_help = NR_N("Each layer is an NR run of its own on the frame, in layer order: its processing (RenoDX, or wilsjo2 - "
                   "this route's own composition under OptiScaler DLSS-NR's settings), its network ([Network] Model, or one "
                   "of its own) and its own settings below. On this route every layer runs at Present, on the picture "
                   "ReShade hands over. Each layer costs a network run, and a layer with another network or size its own "
                   "memory. Removing every layer goes back to [DlssNr] / [RenoDX].");
    r.wilsjo2_about = NR_N("This route's own composition around the network, under OptiScaler DLSS-NR's settings and names.");
    r.wilsjo2_table = nr::reshade_layer_keys::kKeys;
    r.wilsjo2_count = nr::reshade_layer_keys::kCount;
    r.mask_label = NR_N("Auto skin mask");
    r.passes_help = NR_N("Passes. Model passes a frame, 1-3 (up to 30 with Unlock passes); each costs one more network run.");
    r.pass_same_help = NR_N("On: pass 1's settings, with the local tone at 0. Off: this pass's own settings below.");
    r.legacy_row = [](const nr::ini_edit::Ini& ini) {
        nr::control_ui::ChainRow row;
        row.number = 1;
        row.enabled = legacy_enabled(ini);
        row.processing = renodx_on ? "RenoDX" : "wilsjo2";
        row.placement = "present";
        return row;
    };
    r.legacy_source = [](const nr::ini_edit::Ini& ini, const nr::control_ui::ChainRow& row) {
        if (row.processing == "RenoDX") return std::make_pair(&ini, std::string("RenoDX"));
        legacy_page = nr::ini_edit::Ini{std::filesystem::path{}};
        dlssnr_as_layer(legacy_page, "Layer1");
        return std::make_pair(static_cast<const nr::ini_edit::Ini*>(&legacy_page), std::string("Layer1"));
    };
    r.materialize = [](nr::ini_edit::Ini& ini) {
        const std::string sec = "Layer1";
        ini.set(sec, "Enabled", legacy_enabled(ini) ? "1" : "0");
        ini.set(sec, "Processing", renodx_on ? "RenoDX" : "wilsjo2");
        ini.set(sec, "Placement", "present");
        if (renodx_on) {
            for (const auto& [k, v] : ini.keys("RenoDX"))
                if (!nr::ini_edit::chain_global(k)) ini.set(sec, k, v);
        } else {
            dlssnr_as_layer(ini, sec);
        }
        log("[nr] add-on page: the route's one layer (%s) written as [Layer1]", renodx_on ? "[RenoDX]" : "[DlssNr]");
    };
    r.renodx_route = [](const std::string&) { return nr::control_ui::Route::kReShade; };
    return r;
}();

std::unique_ptr<nr::ini_edit::Ini> page_ini{};
std::unique_ptr<nr::control_ui::ChainEditor> chain_editor{};
nr::ini_edit::KeyValues page_renodx{};   // [RenoDX]: NR on / off and the screenshot keys (all layers)
int64_t page_loaded{-1};
std::string report_said{};

// The page's facts besides the layers' rows (those come with the frames): the network, a build, the video memory.
void fill_view() {
    view.route = 1;
    if (session) {
        const nr::pe::Session::State st = session->state();
        view.net_running = st.running ? uint32_t(st.running_net) : nr::control::kNoNet;
        // [Network] Model as the file has it (the session's want_net is the last call's: a layer's own network)
        view.net_want = uint32_t(std::clamp(config.network.model, 0, nr::kNetworkChoices - 1));
        view.net_known = 1;
        for (int n = 0; n < nr::kNetworkChoices; ++n)
            std::snprintf(view.net_why[n], sizeof view.net_why[n], "%s", st.unavailable[n].c_str());
        view.aco_state = uint32_t(st.aco); view.aco_rdna3 = st.aco_rdna3 ? 1u : 0u;
        std::snprintf(view.aco_why, sizeof view.aco_why, "%s", st.aco_why.c_str());
        view.device_path = uint32_t(st.device_path);
        view.building = st.building ? 1u : 0u;
        view.building_net = st.building_net >= 0 ? uint32_t(st.building_net) : nr::control::kNoNet;
        char phase[128];
        view.build_progress = st.building ? build_fraction(st, phase, sizeof phase) : 0.f;
        std::snprintf(view.build_phase, sizeof view.build_phase, "%s", st.building ? phase : "");
        view.gpu_ms = session->gpu_ms();
        view.network_ms = session->network_ms();
    }
    if (layered && layers_now.empty()) {   // no layer on: nothing of the last run's on the page
        view.gpu_ms = view.network_ms = 0.f;
        view.net_running = nr::control::kNoNet;
    }
    std::snprintf(view.state, sizeof view.state, "%s", last_status.c_str());
    std::snprintf(view.screenshot, sizeof view.screenshot, "%s", nr::pe::screenshot::status());
    static uint64_t vram_at = 0;   // four times a second (a driver query)
    if (const uint64_t now = GetTickCount64(); now - vram_at >= 250) {
        vram_at = now;
        uint64_t by[nr::vram::kOwners][nr::vram::kKinds];
        nr::vram::totals(by);
        for (int o = 0; o < nr::vram::kOwners; ++o)
            for (int k = 0; k < nr::vram::kKinds; ++k) view.vram_kib[o][k] = uint32_t(by[o][k] >> 10);
        uint64_t usage = 0, budget = 0, heap = 0;
        if (session && session->video_memory(&usage, &budget, &heap)) {
            view.vram_process_kib = uint32_t(usage >> 10);
            view.vram_budget_kib = uint32_t(budget >> 10);
            view.vram_heap_kib = uint32_t(heap >> 10);
        }
        view.vram_known = 1;
    }
}

// The page's parts, in a sidebar as NR Control's (nr_pe_menu.cpp). NR_ADDON_PAGE=<name> (tests) opens one;
// NR_ADDON_PAGES=<name,name,...> with NR_ADDON_PAGE_SHOTS: shot i shows the i-th.
enum AddonPage { kPgChain, kPgLayer, kPgNetwork, kPgPreprocess, kPgHudFix, kPgAntiLatency, kPgMotion, kPgHotkeys, kPgScreenshot, kPgCompare,
                 kPgDiagnostics, kPgLanguage, kPgStatus, kAddonPages };
int addon_page_named(const char* name) {
    static const char* const names[] = {"chain", "layer", "network", "preprocess", "hudfix", "antilatency", "motion", "hotkeys",
                                        "screenshot", "compare", "diagnostics", "language", "status"};
    for (int i = 0; name && i < kAddonPages; ++i) if (!std::strcmp(name, names[i])) return i;
    return -1;
}
// The menus' language files (nr_lang.hpp) and [NRControl] Language - from the page's copy of the file, else read from
// the file once a second (the OSD before the page was opened)
std::string lang_folder() { return std::string(nr::pe::module_folder()) + "\\dlssnr-amd\\lang"; }
std::string addon_language() {
    if (page_ini) return page_ini->get("NRControl", "Language", "");
    static std::string v;
    static uint64_t at = 0;
    if (const uint64_t now = GetTickCount64(); !at || now - at >= 1000) {
        at = now;
        char b[128] = {};
        if (!config_path.empty()) nr::u8::profile("NRControl", "Language", "", b, sizeof b, config_path.c_str());
        v = b;
    }
    return v;
}
int addon_page = [] {
    char v[32] = {};
    const int n = GetEnvironmentVariableA("NR_ADDON_PAGE", v, sizeof v) ? addon_page_named(v) : -1;
    return n >= 0 ? n : int(kPgChain);
}();
void draw_page();
void draw_overlay(effect_runtime*) {
    nr::pe::watchdog::Phase phase("the add-on's page (ReShade overlay)");
    std::lock_guard<std::mutex> guard(lock);
    draw_page();
}
// NR_ADDON_PAGE_TRACE=1 (tests): the page's first three draws say each step in the log
void page_trace(const char* step) {
    static const bool on = [] { char v[4] = {}; return GetEnvironmentVariableA("NR_ADDON_PAGE_TRACE", v, 4) && v[0] == '1'; }();
    static int draws = 0;
    if (!on) return;
    if (std::strcmp(step, "begin") == 0) ++draws;
    if (draws <= 3) log("[nr] page trace %d: %s", draws, step);
}
// The page itself (the lock held)
void draw_page() {
    page_trace("begin");
    if (config_path.empty()) {
        ImGui::TextDisabled(tr("dlssnr-amd.ini was not found next to the add-on."));
        return;
    }
    if (!page_ini) {
        page_ini = std::make_unique<nr::ini_edit::Ini>(nr::u8::path(config_path));
        chain_editor = std::make_unique<nr::control_ui::ChainEditor>(*page_ini, kReShadeChain);
    }
    if (page_ini->refresh() || page_loaded < 0) { page_renodx.load(*page_ini); page_loaded = page_loaded < 0 ? 1 : page_loaded + 1; }
    fill_view();
    nr::lang::sync(lang_folder(), addon_language());
    // [NRControl] TextScale: this page's text alone (ReShade's own menu keeps its size); popped at the page's end
    float text_scale = nr::parse_float(page_ini->get("NRControl", "TextScale", "1"), 1.0f);
    if (!(text_scale >= 0.75f && text_scale <= 2.f)) text_scale = 1.f;
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * text_scale);
    nr::control_ui::check_letters();   // a language whose letters ReShade's font lacks: English
    page_trace("view");

    // The layout of the OptiScaler route's NR Control (nr_pe_menu.cpp): a bar of facts, the NR switch, the pages in a
    // sidebar and the chosen one beside it, NR's cost below. Inside ReShade's Add-ons tab, so no window, style or size
    // of its own.
    {
        std::string api;
        if (bound) switch (bound->get_device()->get_api()) {
            case device_api::d3d9: api = "D3D9"; break;
            case device_api::d3d10: api = "D3D10"; break;
            case device_api::d3d11: api = "D3D11"; break;
            case device_api::d3d12: api = "D3D12"; break;
            case device_api::vulkan: api = "Vulkan"; break;
            case device_api::opengl: api = "OpenGL"; break;
        }
        nr::control_ui::info_bar(nr::control_ui::info_line(api, nr::pe::vkdevice::gpu_name(), nr::pe::vkdevice::driver_name()));
    }
    {   // NR on / off for this run: the same as NRToggleKey ([RenoDX] NeuralUplift: on or off at the start)
        bool on = view.nr_on != 0;
        if (ImGui::Checkbox(tr("Neural Rendering"), &on))
            nr::pe::request_nr_toggle(!(ImGui::IsItemHovered() && ImGui::IsMouseReleased(ImGuiMouseButton_Left)));
        ImGui::SameLine();
        const std::string key = page_ini->get("RenoDX", "NRToggleKey", "F6");
        ImGui::TextDisabled(tr("on / off for this run%s%s%s"), key.empty() ? "" : " (", key.c_str(), key.empty() ? "" : ")");
        nr::control_ui::help("Every layer off or on again, for this run only (never written to the file). Its key is on "
                             "the Hotkeys page; whether NR is on when the game starts: the Screenshot page's "
                             "\"Neural Rendering\" ([RenoDX] NeuralUplift).");
        nr::control_ui::draw_save_error(page_ini->save_error());
    }
    page_trace("lines");
    const float u = ImGui::GetFontSize() / 17.f;
    const float foot = ImGui::GetFrameHeightWithSpacing() + ImGui::GetStyle().ItemSpacing.y;
    // the Add-ons tab scrolls: the pages get at least a menu's height (room(): ReShade's table returns an ImVec2 the
    // MSVC way)
    const float body = std::max(nr::control_ui::room().y - foot, 520 * u);
    {   // the sidebar
        ImGui::BeginChild("##nav", ImVec2(176 * u, body), ImGuiChildFlags_Borders);
        // every layer of the chain by its number and processing, each opening its own page
        const std::vector<nr::control_ui::ChainRow> layer_rows = chain_editor->legacy() ? std::vector<nr::control_ui::ChainRow>{chain_editor->legacy_row()}
                                                                                        : chain_editor->layers();
        const char* const labels[kAddonPages] = {NR_N("NR chain"), NR_N("Layer settings"), NR_N("Network"), NR_N("Preprocess"),
                                                 NR_N("HUD FIX"), NR_N("Anti-Latency"), NR_N("Motion vectors"), NR_N("Hotkeys"),
                                                 NR_N("Screenshot"), NR_N("Compare"), NR_N("Diagnostics"), NR_N("Language"),
                                                 NR_N("Status")};
        // [NRControl] Layers off: no NR chain page; the one layer's page is "NR settings" (its choices and settings)
        const bool many = chain_editor->many();
        if (addon_page == kPgChain && !many) addon_page = kPgLayer;
        for (int i = 0; i < kAddonPages; ++i) {
            if (i == kPgChain && !many) continue;
            if (i == kPgNetwork || i == kPgHotkeys || i == kPgStatus) ImGui::Separator();
            if (i == kPgLayer && !layer_rows.empty()) {
                for (size_t k = 0; k < layer_rows.size(); ++k) {
                    const auto& r = layer_rows[k];
                    const bool chosen = addon_page == kPgLayer && (r.number == chain_editor->layer || (chain_editor->layer <= 0 && k == 0));
                    char label[112];
                    if (many) std::snprintf(label, sizeof label, tr("Layer %d (%s)"), r.number, r.processing.c_str());
                    else std::snprintf(label, sizeof label, "%s", tr("NR settings"));
                    ImGui::PushID(int(k));
                    if (ImGui::Selectable(label, chosen)) { chain_editor->layer = r.number; addon_page = kPgLayer; }
                    ImGui::PopID();
                }
                continue;
            }
            if (ImGui::Selectable(tr(labels[i]), addon_page == i)) addon_page = i;
        }
        // what runs, at the sidebar's foot: NR's layers, ACO Mode, the network's device (Path), the motion vectors' effect, the networks
        std::vector<nr::control_ui::FootRow> rows;
        int layers_on = 0;
        for (const auto& l : view.layers) if (l.number && l.state && l.state != 3) ++layers_on;
        char t[32];
        std::snprintf(t, sizeof t, tr(layers_on == 1 ? "%d layer" : "%d layers"), layers_on);
        rows.push_back({NR_N("NR"), view.nr_on ? t : tr("Off"), view.nr_on != 0});
        rows.push_back(nr::control_ui::aco_row(&view));
        rows.push_back(nr::control_ui::path_row(&view));
        rows.push_back({NR_N("MV"), motion.lumenite_active ? "LumeniteFX" : mv_var.handle ? "VORT" : tr("missing"), false});
        nr::control_ui::nav_foot(rows, nr::control_ui::ran_networks(&view, view.net_running));
        ImGui::EndChild();
    }
    ImGui::SameLine();
    ImGui::BeginChild("##page", ImVec2(0, body), ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar);
    nr::control_ui::paged() = true;
    static const int skip = [] { char v[8] = {}; return GetEnvironmentVariableA("NR_ADDON_PAGE_SKIP", v, 8) ? std::atoi(v) : 0; }();
    switch (addon_page) {
        case kPgStatus:   // what runs: the frame, the layers as they last ran and what they cost, a build, the video memory
            if (!startup_why.empty()) nr::control_ui::text_dim_wrapped("%s", tr_text(startup_why.c_str()));
            if (view.width)
                ImGui::Text(tr("Frame: %ux%u, %s, %s"), view.width, view.height, panel_facts.format.c_str(), space_name(back_buffer_space));
            if (!(skip & 1)) {
                nr::control_ui::draw_layer_status(&view);
                nr::control_ui::draw_flapping();
                nr::control_ui::draw_missing_data(view.layers, nr::control::kMaxLayers, page_ini.get());
            }
            page_trace("layer status");
            if (session) {
                const nr::pe::Session::State st = session->state();
                if (st.bda_probe_failed)
                    nr::control_ui::text_dim_wrapped("Storage-buffer shaders: the Vulkan device NR is using has no vkGetBufferDeviceAddress");
                if (st.building) {
                    char phase[128];
                    const float f = build_fraction(st, phase, sizeof phase);
                    ImGui::Text(tr("Building %s"), st.building_net >= 0 ? network_name(st.building_net) : tr("the network"));
                    ImGui::ProgressBar(f, ImVec2(-1.0f, 0.0f), phase);
                }
            }
            if (!last_status.empty()) ImGui::TextWrapped("%s", tr_text(last_status.c_str()));
            nr::control_ui::text_dim_wrapped("DLSS5_Feed: %s%s; motion %s, depth %s. Frames: %u with NR, %u without",
                                             technique.handle ? "found" : "MISSING",
                                             !technique.handle && config.direct_present != 0 ? " (direct Present mode)"
                                             : config.direct_present == 2                    ? " (DirectPresent=always)"
                                                                                             : "",
                                             mv_var.handle ? "found" : "missing",
                                             depth_var.handle ? "found" : "missing", frames_run, frames_declined);
            page_trace("feed line");
            if (!(skip & 2)) {
                nr::control_ui::draw_vram(&view);
                nr::control_ui::draw_residency();
            }
            page_trace("vram");
            break;
        case kPgChain:
            chain_editor->nr_on = view.nr_on != 0;
            chain_editor->flipped = [](int n) { return nr::pe::layer_flipped(n); };
            if (!(skip & 4)) chain_editor->draw_chain();
            if (chain_editor->picked) { chain_editor->picked = false; addon_page = kPgLayer; }   // a layer's name: its page
            page_trace("chain");
            break;
        case kPgLayer:
            chain_editor->nr_on = view.nr_on != 0;
            chain_editor->draw_layer_page(&view, page_loaded, ImGui::GetStyleColorVec4(ImGuiCol_CheckMark));
            page_trace("layer page");
            break;
        case kPgPreprocess:
            nr::control_ui::draw_preprocess(*page_ini);
            page_trace("Preprocess");
            break;
        case kPgHudFix: {   // this route has no frame generation's frames; Captured follows D3D10/11/12's draws
            nr::control_ui::HudFixMenu hm;
            hm.default_mode = 0;
            hm.why[2] = tr("this route sees the game's frames only, not frame generation's");
            {
                std::lock_guard<std::mutex> g(hudfix.now_m);
                hm.now = hudfix.now;
                hm.why[3] = hudfix.why_captured;   // (translated where it is shown: tr_text)
            }
            nr::control_ui::draw_hudfix(*page_ini, hm);
            page_trace("HUD FIX");
            break;
        }
        case kPgNetwork: {
            nr::control_ui::NetworkOptions net;
            net.resize_help = NR_N("[Network] Resize History. When the size of NR's frame changes (on this route: the game's resolution):\n"
                              "Off (default): NR's previous result is dropped and NR starts again at the new size, as NVIDIA's DLL does.\n"
                              "On: the previous result is scaled to the new size and kept.\n"
                              "It matters for dynamic resolution with NR before the upscaler (OptiScaler route); here sizes change rarely.");
            nr::control_ui::draw_network_options(*page_ini, &view, net);
            ImGui::Separator();
            nr::control_ui::draw_layers_switch(*page_ini);   // the page's foot
            page_trace("network");
            break;
        }
        case kPgAntiLatency: {   // ([AntiLatency]: the limiter at the game's present - nr_reshade_addon.cpp namespace al)
            nr::control_ui::LatencyMenu& lm = nr::control_ui::latency_now();
            al::status(&lm);
            nr::control_ui::draw_anti_latency(*page_ini, lm);
            page_trace("Anti-Latency");
            break;
        }
        case kPgMotion:   // the ReShade effect that makes the motion vectors ([DlssNr] MotionVectors), applied at the next present
            if (nr::control_ui::section("Motion vectors")) {
                static const char* const sources[] = {"VORT", "LumeniteFX Kernel"};
                static const char* const words[] = {"vort", "lumenite"};
                const bool installed = lumenite_on_disk();
                int chosen = -1;
                if (ImGui::BeginCombo(tr("Source##motion"), sources[std::clamp(config.motion_vectors, 0, 1)])) {
                    if (ImGui::Selectable(sources[0], config.motion_vectors == 0)) chosen = 0;
                    ImGui::BeginDisabled(!installed);
                    if (ImGui::Selectable(sources[1], config.motion_vectors == 1)) chosen = 1;
                    ImGui::EndDisabled();
                    if (!installed && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                        nr::control_ui::tooltip("LumeniteFX is not installed. install.bat (LumeniteFX: y) installs it from its author's GitHub.");
                    ImGui::EndCombo();
                }
                nr::control_ui::help("[DlssNr] MotionVectors. The ReShade effect that estimates the motion NR's history follows. "
                                     "VORT comes with this package. LumeniteFX Kernel (by Afzaal) is installed separately, "
                                     "with install.bat (LumeniteFX: y), from its author's GitHub. Switching makes ReShade compile "
                                     "its effects again (NR pauses until they are ready) and restarts NR's history.");
                if (!installed)
                    nr::control_ui::text_dim_wrapped("LumeniteFX is not installed (install.bat, LumeniteFX: y).");
                if (chosen >= 0) {   // choosing LumeniteFX again after it was not used retries it
                    page_ini->set("DlssNr", "MotionVectors", words[chosen]);
                    page_ini->save();
                    config.motion_vectors = chosen;
                    motion_choice_changed();
                    log("[nr] motion vectors: %s chosen in the add-on page", sources[chosen]);
                }
                if (config.motion_vectors == 1 && motion.fell_back)
                    ImGui::TextWrapped(tr("LumeniteFX is not used this session: %s. VORT runs instead; choose LumeniteFX "
                                       "again to retry."), motion.reason.c_str());
                else if (motion.lumenite_active)
                    ImGui::TextDisabled(tr("LumeniteFX Kernel%s"), motion.verified ? tr(": its vectors follow the picture") : "");
            }
            if (nr::control_ui::section("Direct Present (without DLSS5_Feed.fx)")) {
                static const char* const modes[] = {"Off", "Auto (when DLSS5_Feed is absent)", "Always (fallback at Present)"};
                static const char* const mode_words[] = {"off", "auto", "always"};
                const int cur = std::clamp(config.direct_present, 0, 2);
                int pick = -1;
                if (ImGui::BeginCombo(tr("Mode##directpresent"), tr(modes[cur]))) {
                    for (int i = 0; i < 3; ++i)
                        if (ImGui::Selectable(tr(modes[i]), cur == i)) pick = i;
                    ImGui::EndCombo();
                }
                nr::control_ui::help("[DlssNr] DirectPresent. Runs NR (guide-less RenoDX) directly without DLSS5_Feed.fx or "
                                     "motion-vector shaders. Auto (default) activates only when DLSS5_Feed.fx is not loaded; "
                                     "Always runs as a Present fallback if DLSS5_Feed did not run this frame.");
                if (pick >= 0 && pick != cur) {
                    page_ini->set("DlssNr", "DirectPresent", mode_words[pick]);
                    page_ini->save();
                    config.direct_present = pick;
                    direct_logged = false;
                    pace_switch();
                    log("[nr] direct Present mode set to %s on the add-on page", mode_words[pick]);
                }
            }
            page_trace("motion");
            break;
        case kPgLanguage:
            if (nr::control_ui::section("Language")) {
                nr::control_ui::draw_language(*page_ini, lang_folder(), true);
                nr::control_ui::draw_text_size(*page_ini);
            }
            break;
        case kPgScreenshot:
            nr::control_ui::draw_nr_switch(*page_ini, page_renodx, [] { nr::pe::screenshot::request(); }, nr::pe::screenshot::status());
            page_trace("screenshot");
            break;
        case kPgHotkeys:
            nr::control_ui::draw_hotkeys(*page_ini, page_renodx,
                                         nr::control_ui::HotkeysMenu{false, {{"Home", tr("ReShade's overlay (its default key)")}}});
            page_trace("hotkeys");
            break;
        case kPgCompare:
            nr::control_ui::draw_inspect(*page_ini, NR_N("What is compared. The final picture: every layer (all run at Present on "
                                                    "this route), all off against all on. A layer: its own input and output."));
            page_trace("Compare");
            break;
        case kPgDiagnostics:
            if (nr::control_ui::section("Diagnostics")) {
                nr::control_ui::draw_events();
                if (ImGui::Button(tr("Copy a report"))) {
                    const std::string folder = nr::pe::module_folder();
                    report_said = nr::control_ui::copy_report(
                        nr::control_ui::report_text(&view, "dlssnr_amd.addon", config_path, nr::pe::log_path()),
                        nr::u8::writable_data(folder) + "\\nr-report.txt");
                }
                nr::control_ui::help("For a bug report: the layers as they run, their engine data, the video memory and its "
                                     "residency, the events above, dlssnr-amd.ini and the last lines of dlssnr-amd.log, as text. "
                                     "Copied to the clipboard and saved as dlssnr-amd\\nr-report.txt next to the game (in NR's "
                                     "folder in Documents when the game's folder cannot be written). Nothing is sent anywhere.");
                if (!report_said.empty()) { ImGui::SameLine(); ImGui::TextDisabled("%s", tr(report_said.c_str())); }
                nr::control_ui::draw_files_place(nr::pe::module_folder());
                nr::control_ui::draw_diag_package([&] {
                    nr::pe::diag::Request r;
                    r.game = nr::u8::path(nr::pe::module_folder());
                    r.log = nr::u8::path(nr::pe::log_path());
                    r.report = nr::control_ui::report_text(&view, "dlssnr_amd.addon", config_path, nr::pe::log_path());
                    r.gpu = nr::pe::vkdevice::gpu_name();
                    r.driver = nr::pe::vkdevice::driver_name();
                    r.request_shot = [] { nr::pe::screenshot::request(); };
                    return r;
                });
                ImGui::Separator();
                nr::control_ui::draw_session_stats();
            }
            nr::control_ui::draw_log(*page_ini);
            page_trace("Diagnostics");
            break;
        default: break;
    }
    nr::control_ui::paged() = false;
    ImGui::EndChild();
    if (nr::control_ui::capturing_key()) nr::pe::pause_hotkeys();   // the key being set acts as nothing else
    // the footer: NR's GPU time a frame in its parts, and the frame NR works on
    char frame[64] = "";
    if (view.width) std::snprintf(frame, sizeof frame, tr("    Frame %ux%u"), view.width, view.height);
    ImGui::TextDisabled("%s%s", nr::control_ui::cost_text(&view).c_str(), frame);
    ImGui::PopFont();
    page_ini->save();
    page_trace("end");
}

// ---- tests: the page drawn, changed and photographed without a keyboard (NR_ADDON_PAGE_AT=<present>) ----------------
// At that present of the bound runtime, counted from NR's first frame (1: when the add-on loads): NR_ADDON_PAGE_SET
// ("Section.Key=Value,...") is written through the page's file and NR_ADDON_PAGE_MATERIALIZE=1 writes the route's one
// layer as [Layer1], as the page's first change does; with
// NR_ADDON_PAGE_SHOTS=<n>, ReShade's overlay opens with the page in a window of its own (the left 60 % of the screen) and
// n screenshots are taken (ReShade's own, with the overlay: [SCREENSHOT] SaveOverlayShot = 1) of the page drawn in a
// window of its own over the left 60 % of the screen, scrolled down by most of a window each time.
struct PageTest {
    uint64_t at = 0;
    int shots = 0, scroll = 0;
    bool open = false;
    std::string set;
    bool materialize = false;
};
PageTest page_test = [] {
    PageTest p;
    char v[512] = {};
    if (GetEnvironmentVariableA("NR_ADDON_PAGE_AT", v, sizeof v)) p.at = std::strtoull(v, nullptr, 10);
    if (GetEnvironmentVariableA("NR_ADDON_PAGE_SHOTS", v, sizeof v)) p.shots = std::atoi(v);
    if (GetEnvironmentVariableA("NR_ADDON_PAGE_SET", v, sizeof v)) p.set = v;
    if (GetEnvironmentVariableA("NR_ADDON_PAGE_MATERIALIZE", v, sizeof v)) p.materialize = v[0] == '1';
    return p;
}();
// From the overlay event (the lock held), while the shots are being taken
void page_window() {
    if (page_test.shots <= 0 || !page_test.open) return;
    const ImVec2 d = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(d.x * 0.6f, d.y), ImGuiCond_Always);
    ImGui::SetNextWindowFocus();
    page_trace("window");
    if (ImGui::Begin("DLSSNR-AMD page (test)", nullptr,
                     ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoCollapse)) {
        // the pages named in NR_ADDON_PAGES, one a shot; without it the page scrolled down by most of a window a shot
        static const std::vector<int> pages = [] {
            std::vector<int> v;
            char list[256] = {};
            if (GetEnvironmentVariableA("NR_ADDON_PAGES", list, sizeof list)) {
                std::stringstream ss(list);
                std::string item;
                while (std::getline(ss, item, ',')) if (addon_page_named(item.c_str()) >= 0) v.push_back(addon_page_named(item.c_str()));
            }
            return v;
        }();
        if (!pages.empty()) addon_page = pages[std::min(size_t(page_test.scroll), pages.size() - 1)];
        else ImGui::SetScrollY(float(page_test.scroll) * d.y * 0.85f);
        draw_page();
    }
    ImGui::End();
}
void page_test_writes() {
    if (!page_ini && !config_path.empty()) {
        page_ini = std::make_unique<nr::ini_edit::Ini>(nr::u8::path(config_path));
        chain_editor = std::make_unique<nr::control_ui::ChainEditor>(*page_ini, kReShadeChain);
    }
    if (page_ini) {
        page_ini->refresh();
        std::string item;
        std::stringstream ss(page_test.set);
        while (std::getline(ss, item, ',')) {
            const auto dot = item.find('.'), eq = item.find('=');
            if (dot != std::string::npos && eq != std::string::npos && dot < eq)
                page_ini->set(item.substr(0, dot), item.substr(dot + 1, eq - dot - 1), item.substr(eq + 1));
        }
        if (page_test.materialize) chain_editor->materialize();
        page_ini->save();
        log("[nr] add-on page test: NR_ADDON_PAGE_SET %s%s written at present %llu", page_test.set.c_str(),
            page_test.materialize ? " and the one layer materialized" : "", (unsigned long long)presents);
    }
}
// At each present of the bound runtime (the lock held)
void page_test_present(effect_runtime* rt) {
    // counted from NR's first frame (the effects are compiled and the page has something to show)
    static uint64_t first = 0;
    if (!page_test.at || !have_run) return;
    if (!first) first = presents;
    if (presents - first < page_test.at) return;
    const uint64_t since = presents - first - page_test.at;
    if (since == 0) {
        if (page_test.at > 1) page_test_writes();
        if (page_test.shots > 0) {
            page_test.open = true;
            rt->open_overlay(true, input_source::keyboard);
        }
        return;
    }
    // shot i: scrolled at 30 + 20 i, taken 10 presents later
    for (int i = 0; i < page_test.shots; ++i) {
        if (since == uint64_t(30 + 20 * i)) page_test.scroll = i;
        if (since == uint64_t(40 + 20 * i)) {
            char postfix[16];
            std::snprintf(postfix, sizeof postfix, "page%d", i);
            rt->save_screenshot(postfix);
            log("[nr] add-on page test: screenshot %s at present %llu", postfix, (unsigned long long)presents);
        }
    }
}

// Two seconds of "Preprocess: ON/OFF" in the corner after it switches, menu open or not. Drawn by
// ReShade on the finished picture, so nothing processes it.
// ---- Anti-Latency ([AntiLatency] Enabled) on this route --------------------------------------------------------------
// The .asi's limiter (nr_asi_main.cpp namespace pace, the same rule) at ReShade's finish_present: the game's next frame starts
// no sooner than T after this one's start, T = the GPU's time a game frame x 1.015 + 0.03 ms - the GPU just short of
// saturation, so no finished frame waits in a queue. The GPU's time: a fence after each present on the game's present queue
// (D3D12 its command queue; D3D11 / D3D10 on D3D11 a D3D11.4 fence on the immediate context; Vulkan an empty submit with a
// fence), its completions seen by a thread of ours. Without one (D3D9 / D3D10 natively, OpenGL) it does not run (said).
// a thread of this module's code: the module pinned before the thread exists, let go by FreeLibraryAndExitThread as it ends
// (the watchdog's rule): an add-on unloaded while one still runs keeps the module loaded instead of running unloaded code
struct ModThread { void (*fn)(); HMODULE self; };
DWORD WINAPI mod_thread_main(void* p) {
    const ModThread t = *static_cast<ModThread*>(p);
    delete static_cast<ModThread*>(p);
    t.fn();
    if (t.self) FreeLibraryAndExitThread(t.self, 0);
    return 0;
}
HANDLE start_mod_thread(void (*fn)()) {
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&mod_thread_main), &self) || !self)
        return nullptr;   // (no pin: the module could go under the thread - not started)
    auto* t = new ModThread{fn, self};
    const HANDLE h = CreateThread(nullptr, 0, &mod_thread_main, t, 0, nullptr);
    if (!h) { delete t; if (self) FreeLibrary(self); }
    return h;
}
namespace al {
std::atomic<bool> enabled{false};
std::atomic<double> late_al{0.0}, late_pace{0.0};   // the longest start -> done of the recent frames: this thread / the pacer (ms)
std::atomic<int> t_calm{0};   // the limiter's period settled: updates in a row with its target within 3 %
nr::pe::frame_latency::State lat_state;            // the game's frame latency object (nr_frame_latency.hpp)
std::mutex m;
std::condition_variable cv;
double T = 0.0, s_cur = 0.0, lim_ms = 0.0, lat_sum = 0.0, said_at = 0.0;   // (under m)
// a queue standing on the GPU: each of the last 16 frames' first GPU work waited behind the frame before (the least wait over
// 1 ms) - the next frame starts later by an eighth of the least wait until it is gone (the period alone drains it by its 1.5 %
// margin a frame: seconds after a switch that raised the cost). q_drain_at: when it was measured (older than 0.5 s: none)
double q_drain = 0.0, q_drain_at = 0.0;   // (under m)
uint64_t lim_n = 0, lat_n = 0;                                                // (under m)
std::atomic<int> timing{0};   // 0 not known yet, 1 timed, 2 this game's API gives no timing here
std::atomic<bool> stop{false};   // the add-on is unloaded (AddonUninit): the thread ends
HANDLE th = nullptr;             // its thread (under m)
double now_ms() {
    static const double inv = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return 1000.0 / double(f.QuadPart); }();
    LARGE_INTEGER c; QueryPerformanceCounter(&c); return double(c.QuadPart) * inv;
}
void sleep_until(double t) {
    for (;;) {
        const double left = t - now_ms();
        if (left <= 0.0) return;
        if (left > 2.0) Sleep(DWORD(left - 1.5)); else if (left > 0.15) Sleep(0); else YieldProcessor();
    }
}
struct Wait { ID3D12Fence* f12 = nullptr; ID3D11Fence* f11 = nullptr; VkDevice vd = VK_NULL_HANDLE; VkFence vf = VK_NULL_HANDLE; uint64_t v = 0; double s = 0.0; double p = 0.0; };   // (p: the game's present returned)
std::deque<Wait> waits;                                    // (under m)
std::vector<std::pair<VkDevice, VkFence>> vk_free;         // ours, unsignalled again (under m)
VkDevice vk_busy = VK_NULL_HANDLE, vk_drop = VK_NULL_HANDLE;   // the device the thread waits on now / one going away (under m)
std::vector<std::pair<VkDevice, VkFence>> vk_dropped;      // a going device's fences the thread let go of (under m)
// the frames' fences (each holds its device: its address is not reused while we keep it)
struct F12 { ID3D12CommandQueue* q{}; ID3D12Fence* f{}; uint64_t v = 0; } f12;   // (under m)
struct F11 { ID3D11Device* d{}; ID3D11Fence* f{}; uint64_t v = 0; } f11;          // (under m)
void thread_main() {
    std::deque<double> h, hq; nr::pe::frame_latency::Lateness hl; double prev = 0.0;
    const HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    for (;;) {
        Wait w;
        {
            std::unique_lock<std::mutex> g(m);
            cv.wait(g, [] { return stop.load() || !waits.empty(); });
            if (stop.load()) break;
            w = waits.front(); waits.pop_front();
            if (w.vf) vk_busy = w.vd;
        }
        bool reached = false;
        if (w.f12 || w.f11) {
            const auto done = [&] { return w.f12 ? w.f12->GetCompletedValue() : w.f11->GetCompletedValue(); };
            if (ev && done() < w.v && SUCCEEDED(w.f12 ? w.f12->SetEventOnCompletion(w.v, ev) : w.f11->SetEventOnCompletion(w.v, ev)))
                WaitForSingleObject(ev, 2000);
            reached = done() >= w.v;
            if (w.f12) w.f12->Release(); else w.f11->Release();
        } else if (w.vf) {
            // (in 50 ms steps: a device going away takes its fences back between them)
            bool dropped = false;
            for (int i = 0; i < 40 && !reached; ++i) {
                { std::lock_guard<std::mutex> g(m); if (vk_drop == w.vd) { dropped = true; break; } }
                reached = vkWaitForFences(w.vd, 1, &w.vf, VK_TRUE, 50000000ull) == VK_SUCCESS;
            }
            std::lock_guard<std::mutex> g(m);
            vk_busy = VK_NULL_HANDLE;
            if (dropped || vk_drop == w.vd) vk_dropped.push_back({w.vd, w.vf});
            else if (reached && vkResetFences(w.vd, 1, &w.vf) == VK_SUCCESS) vk_free.push_back({w.vd, w.vf});
            // (not reached in 2 s, or not reset: left alone - never reused, freed with its device)
            else vk_dropped.push_back({w.vd, w.vf});
            cv.notify_all();
        }
        if (!reached) continue;
        const double c = now_ms();
        const double b = c - std::max(prev, w.s);
        // (its wait behind the frame before, from its present returned - after its first GPU work: never read over)
        hq.push_back(prev > 0.0 && w.p > 0.0 ? prev - w.p : -1.0); while (hq.size() > 16) hq.pop_front();
        prev = c;
        // a stall (> 100 ms and > 4 x the window's median: a hitch, a network build) is not the GPU's cost of a frame
        double med = 0.0;
        if (h.size() >= 8) { std::vector<double> x(h.begin(), h.end()); std::nth_element(x.begin(), x.begin() + long(x.size() / 2), x.end()); med = x[x.size() / 2]; }
        if (b > 0.0 && !(b > 100.0 && (med <= 0.0 || b > 4.0 * med))) {
            h.push_back(b); while (h.size() > 16) h.pop_front();
            late_al = hl.add(c - w.s);
        }
        std::lock_guard<std::mutex> g(m);
        lat_sum += c - w.s; ++lat_n;
        if (h.size() >= 16) {
            double A = 0.0; for (double v : h) A += v; A /= double(h.size());
            const double Tt = A * 1.015 + 0.03;
            T = T <= 0.0 || Tt > T ? Tt : T + std::max(-0.01 * T, Tt - T);   // (a rise at once: the frames never start faster than the GPU ends them)
            t_calm = std::abs(Tt - T) <= 0.03 * T ? std::min(t_calm.load() + 1, 1 << 20) : 0;
            double wmin = 1e300; for (double v : hq) wmin = std::min(wmin, v);
            q_drain = hq.size() >= 16 && wmin > 1.0 ? wmin / 8.0 : 0.0; q_drain_at = now_ms();
        }
    }
    if (ev) CloseHandle(ev);
}
// after the game's present: this frame's fence on its queue (s: the frame's start), then the next frame no sooner than s + T
void after_present(command_queue* queue) {
    static std::once_flag once;
    std::call_once(once, [] { std::lock_guard<std::mutex> g(m); if (!stop.load()) th = start_mod_thread(thread_main); });
    if (stop.load()) return;
    device* dev = queue->get_device();
    const device_api api = dev->get_api();
    std::unique_lock<std::mutex> g(m);
    if (stop.load()) return;   // (AddonUninit came between: nothing more queued)
    const double p = now_ms();   // (finish_present: the game's present returned)
    const double s = s_cur > 0.0 ? s_cur : p;
    bool timed = false;
    if (api == device_api::d3d12) {
        auto* q = reinterpret_cast<ID3D12CommandQueue*>(queue->get_native());
        if (q && q != f12.q) {   // (a new queue: a fence of its device; waits still out hold their own reference)
            if (f12.f) f12.f->Release();
            f12 = F12{};
            ID3D12Device* d = nullptr;
            ID3D12Fence* f = nullptr;
            if (SUCCEEDED(q->GetDevice(IID_PPV_ARGS(&d))) && SUCCEEDED(d->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f)))) { f12.q = q; f12.f = f; }
            if (d) d->Release();
        }
        if (q && f12.f && SUCCEEDED(q->Signal(f12.f, ++f12.v))) {
            f12.f->AddRef(); Wait w; w.f12 = f12.f; w.v = f12.v; w.s = s; w.p = p; waits.push_back(w); timed = true;
        }
    } else if (api == device_api::d3d11 || api == device_api::d3d10) {
        ID3D11Device* d = nullptr;
        if (auto* u = reinterpret_cast<IUnknown*>(dev->get_native())) u->QueryInterface(IID_PPV_ARGS(&d));
        if (d && d != f11.d) {
            if (f11.f) f11.f->Release();
            f11 = F11{};
            ID3D11Device5* d5 = nullptr;
            ID3D11Fence* f = nullptr;
            if (SUCCEEDED(d->QueryInterface(IID_PPV_ARGS(&d5))) && SUCCEEDED(d5->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&f)))) { f11.d = d; f11.f = f; }
            if (d5) d5->Release();
        }
        if (d && f11.f) {
            ID3D11DeviceContext* ctx = nullptr; d->GetImmediateContext(&ctx);
            ID3D11DeviceContext4* c4 = nullptr; if (ctx) ctx->QueryInterface(IID_PPV_ARGS(&c4));
            if (c4 && SUCCEEDED(c4->Signal(f11.f, ++f11.v))) { f11.f->AddRef(); Wait w; w.f11 = f11.f; w.v = f11.v; w.s = s; w.p = p; waits.push_back(w); timed = true; }
            if (c4) c4->Release();
            if (ctx) ctx->Release();
        }
        if (d) d->Release();
    } else if (api == device_api::vulkan && vk_loaded) {
        const auto vd = reinterpret_cast<VkDevice>(static_cast<uintptr_t>(dev->get_native()));
        const auto vq = reinterpret_cast<VkQueue>(static_cast<uintptr_t>(queue->get_native()));
        VkFence fence = VK_NULL_HANDLE;
        for (size_t i = 0; i < vk_free.size(); ++i)
            if (vk_free[i].first == vd) { fence = vk_free[i].second; vk_free.erase(vk_free.begin() + long(i)); break; }
        if (!fence) { VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}; if (vkCreateFence(vd, &fi, nullptr, &fence) != VK_SUCCESS) fence = VK_NULL_HANDLE; }
        // (inside the game's present call, on its thread: the queue is the caller's - an empty submit signals it after the frame)
        if (fence && vkQueueSubmit(vq, 0, nullptr, fence) == VK_SUCCESS) { Wait w; w.vd = vd; w.vf = fence; w.s = s; w.p = p; waits.push_back(w); timed = true; }
        else if (fence) vk_free.push_back({vd, fence});
    }
    if (timed && !th) {   // (its thread could not be made: nothing waits on the fence - not timed)
        const Wait w = waits.back();
        waits.pop_back();
        if (w.f12) w.f12->Release(); else if (w.f11) w.f11->Release(); else if (w.vf) vk_dropped.push_back({w.vd, w.vf});
        timed = false;
    }
    if (timed) { timing = 1; cv.notify_all(); } else if (timing.load() != 1) timing = 2;
    double target = T > 0.0 && s_cur > 0.0 ? s_cur + T : 0.0;
    const double step = target > 0.0 ? q_drain : 0.0, at = q_drain_at;
    g.unlock();
    const double t0 = now_ms();
    if (step > 0.0 && t0 - at < 500.0) target = std::max(target, t0) + step;   // (the queue drain, after the period)
    if (target > t0) sleep_until(target);
    const double t1 = now_ms();
    g.lock();
    lim_ms += t1 - t0; ++lim_n;
    s_cur = t1;
}
// the add-on is unloaded (AddonUninit, outside the loader lock): the thread ends (bounded: one still in a fence wait keeps the
// module), the fences still waited for let go of (a Vulkan device's: freed with it, al::forget)
void shutdown() {
    HANDLE t = nullptr;
    { std::lock_guard<std::mutex> g(m); stop = true; t = th; th = nullptr; }
    cv.notify_all();
    if (t) { WaitForSingleObject(t, 3000); CloseHandle(t); }
    std::lock_guard<std::mutex> g(m);
    for (const Wait& w : waits) { if (w.f12) w.f12->Release(); else if (w.f11) w.f11->Release(); else if (w.vf) vk_dropped.push_back({w.vd, w.vf}); }
    waits.clear();
}
// switched off: the next frames run as they come (the period is learnt again when it is on again)
void off() {
    std::lock_guard<std::mutex> g(m);
    s_cur = 0.0; T = 0.0; lim_ms = 0.0; lim_n = 0; lat_sum = 0.0; lat_n = 0; q_drain = 0.0;
}
// NR Control's page: what it does now (twice a second)
void status(nr::control_ui::LatencyMenu* out) {
    std::lock_guard<std::mutex> g(m);
    const double now = now_ms();
    out->fresh = enabled.load() && now - said_at < 1500.0;
    if (now - said_at < 500.0) return;
    said_at = now;
    out->fresh = enabled.load();
    const bool binds = lim_n && lim_ms / double(lim_n) > 0.05;
    out->al_state = !enabled.load() ? 0u : timing.load() == 2 ? 3u : binds ? 1u : 2u;
    out->period_ms = float(T);
    out->latency_ms = lat_n ? float(lat_sum / double(lat_n)) : 0.f;
    out->pace_state = 0u;
    lim_ms = 0.0; lim_n = 0; lat_sum = 0.0; lat_n = 0;
    pace_status(out);
}
// a device going away: its fences are let go of (the thread steps out of a wait on it first), freed with `destroy`
void forget(device* dev, bool destroy) {
    std::unique_lock<std::mutex> g(m);
    if (dev->get_api() == device_api::d3d12 && f12.f) {
        ID3D12Device* d = nullptr;
        if (SUCCEEDED(f12.f->GetDevice(IID_PPV_ARGS(&d))) && reinterpret_cast<void*>(d) == reinterpret_cast<void*>(dev->get_native())) { f12.f->Release(); f12 = F12{}; }
        if (d) d->Release();
    }
    if ((dev->get_api() == device_api::d3d11 || dev->get_api() == device_api::d3d10) && f11.f) {
        ID3D11Device* d = nullptr;
        if (auto* u = reinterpret_cast<IUnknown*>(dev->get_native())) u->QueryInterface(IID_PPV_ARGS(&d));
        if (d == f11.d) { f11.f->Release(); f11 = F11{}; }
        if (d) d->Release();
    }
    if (dev->get_api() != device_api::vulkan) return;
    const auto vd = reinterpret_cast<VkDevice>(static_cast<uintptr_t>(dev->get_native()));
    vk_drop = vd;
    for (auto it = waits.begin(); it != waits.end();)
        if (it->vf && it->vd == vd) { vk_dropped.push_back({it->vd, it->vf}); it = waits.erase(it); } else ++it;
    cv.wait_for(g, std::chrono::seconds(3), [&] { return vk_busy != vd; });
    for (auto it = vk_free.begin(); it != vk_free.end();)
        if (it->first == vd) { vk_dropped.push_back(*it); it = vk_free.erase(it); } else ++it;
    for (auto it = vk_dropped.begin(); it != vk_dropped.end();)
        if (it->first == vd && destroy) { vkDestroyFence(it->first, it->second, nullptr); it = vk_dropped.erase(it); } else ++it;
    vk_drop = VK_NULL_HANDLE;
}
// the game's frame latency object (nr_frame_latency.hpp) at the main swap chain's finish_present: DXGI swap chains
bool dxgi(swapchain* sc) {
    const device_api api = sc->get_device()->get_api();
    return api == device_api::d3d10 || api == device_api::d3d11 || api == device_api::d3d12;
}
void latency(swapchain* sc, bool hold) {
    if (!dxgi(sc)) return;
    double Tv; { std::lock_guard<std::mutex> g(m); Tv = T; }
    nr::pe::frame_latency::at_present(lat_state, reinterpret_cast<IDXGISwapChain*>(static_cast<uintptr_t>(sc->get_native())),
                                      enabled.load(std::memory_order_relaxed), hold,
                                      t_calm.load() >= 16 ? std::max(late_al.load(), late_pace.load()) : 0.0, Tv);
}
void latency_forget(swapchain* sc) {
    if (dxgi(sc)) nr::pe::frame_latency::forget(lat_state, reinterpret_cast<const void*>(static_cast<uintptr_t>(sc->get_native())));
}
}  // namespace al

// ---- Even frame pacing on the ReShade route (the .asi's hold, nr_asi_main.cpp pace::take / worker / watcher) ----------
// Under Wine every game's presents reach winevulkan.dll below ReShade (Direct3D games: DXVK / vkd3d-proton present there from
// their own threads; Vulkan games: below ReShade's layer - its effects and NR's layers are done by then). A present of the
// game's newest swap chain is taken there: its frame's completion seen by the fence of an empty submit that waits the
// present's semaphores, then presented from a thread of ours at an even interval - the game frames' period / the presents
// of a game frame (frame generation's), never before its frame is done (Anti-Latency on: the starts are even, start + D -
// every frame as late as the NR frame; off: an even grid, held one game frame at most). Every queue call of that device takes the queue's lock from then on (vkdevice's, which NR's
// own submits take too). On while a layer with unsplit frame reuse has Even frame pacing on. Without winevulkan.dll (native
// Windows): not available, said on NR Control.
namespace pace {
using al::now_ms;
using al::sleep_until;
// winevulkan.dll as the ICD. Under the Vulkan route's own loader (linux/vulkan-loader) the game folder holds a winevulkan.dll
// that forwards to vulkan-1.dll and comes first by that name; the ICD is the module of that name whose vkQueuePresentKHR is
// its own code. Null: none (native Windows).
HMODULE icd_winevulkan() {
    static HMODULE found = nullptr;
    if (found) return found;
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, 0);
    if (snap == INVALID_HANDLE_VALUE) return nullptr;
    MODULEENTRY32W me{}; me.dwSize = sizeof me;
    HMODULE m = nullptr;
    for (BOOL more = Module32FirstW(snap, &me); more && !m; more = Module32NextW(snap, &me)) {
        if (_wcsicmp(me.szModule, L"winevulkan.dll") != 0) continue;
        const auto at = reinterpret_cast<const BYTE*>(reinterpret_cast<void*>(GetProcAddress(me.hModule, "vkQueuePresentKHR")));
        if (at && at >= me.modBaseAddr && at < me.modBaseAddr + me.modBaseSize) m = me.hModule;
    }
    CloseHandle(snap);
    return found = m;
}
std::atomic<bool> want{false};    // the chain asks for it (configure)
std::atomic<bool> stop{false};    // the add-on is unloaded: nothing taken, the threads end
HANDLE worker_h = nullptr, watcher_h = nullptr;   // (under m)
std::atomic<int> avail{0};        // 0 not tried yet, 1 its calls hooked, 2 not available here (no winevulkan.dll), 3 a hook failed
std::mutex m;
std::condition_variable cv, hold_cv;   // hold_cv: the staged submission's gate (a present made / its target set)
std::deque<double> starts;        // the game frames' starts whose present has not been taken yet (under m)
std::deque<double> taken;    // the starts taken lately, newest last (under m): put back when k was counted wrong
double s_mark = 0.0;              // a frame's start with Anti-Latency off: when the game's present before it returned (under m)
std::atomic<uint64_t> frames_total{0}, switch_epoch{0};
std::atomic<double> hold_ms{0.0}, hold_frames{0.0}, seen_at{0.0};   // NR Control: the last half second's longest hold
std::atomic<uint32_t> group_k{1};
// Even frame pacing holding the game's presents now - its switch on and a present taken by the hold (take) in the last second:
// FidelityFX frame generation's own pacing is set aside only then (nr_ffx_pacing.hpp; without the hold nothing evens its presents)
std::atomic<double> held_at{0.0};
// the game's queue calls with the queue's lock our presents take too: [0] winevulkan's export, [1] the address the
// device's vkGetDeviceProcAddr gives when it is another one
PFN_vkQueueSubmit real_submit[2] = {};
PFN_vkQueueSubmit2 real_submit2[2] = {}, real_submit2_khr[2] = {};
PFN_vkQueueWaitIdle real_wait_idle[2] = {};
PFN_vkQueuePresentKHR real_present[2] = {};
PFN_vkQueueBindSparse real_bind_sparse[2] = {};
PFN_vkDeviceWaitIdle real_device_wait_idle[2] = {};
PFN_vkCreateSwapchainKHR real_create_sc = nullptr;
PFN_vkDestroySwapchainKHR real_destroy_sc = nullptr;
PFN_vkDestroyDevice real_destroy_device = nullptr;
struct QueueHold {
    VkQueue q; bool held;
    explicit QueueHold(VkQueue x) : q(x), held(nr::pe::vkdevice::lock_queue_held(x)) {}
    ~QueueHold() { nr::pe::vkdevice::unlock_queue_held(q, held); }
};
std::mutex sc_m;
std::unordered_map<VkSwapchainKHR, VkDevice> swaps;   // (sc_m)
VkSwapchainKHR sc_latest = VK_NULL_HANDLE;              // (sc_m)
std::atomic<VkQueue> paced_q{VK_NULL_HANDLE};
std::mutex sub_m;
std::deque<double> sub_times;   // the paced queue's submits (Vulkan / D3D11 games: a frame's first GPU work)
void submitted(VkQueue q) {
    if (!q || q != paced_q.load(std::memory_order_relaxed)) return;
    const double t = now_ms();
    std::lock_guard<std::mutex> g(sub_m);
    sub_times.push_back(t);
    while (sub_times.size() > 1024) sub_times.pop_front();
}
bool on() { return want.load(std::memory_order_relaxed) && avail.load(std::memory_order_relaxed) == 1 && !stop.load(std::memory_order_relaxed); }
bool holding() {
    const double at = held_at.load(std::memory_order_relaxed);
    return on() && at > 0.0 && now_ms() - at < 1000.0;
}
// the game's frame ends (ReShade's present of the bound runtime): its start goes to the queue the present takes it from
void frame_end() {
    ++frames_total;
    if (!on()) return;
    double al_start = 0.0;   // (Anti-Latency's start under its own lock, before ours: never both held)
    if (al::enabled.load(std::memory_order_relaxed)) { std::lock_guard<std::mutex> ga(al::m); al_start = al::s_cur; }
    std::lock_guard<std::mutex> g(m);
    const double t = now_ms();
    double s = al::enabled.load(std::memory_order_relaxed) ? al_start : s_mark;
    if (s <= 0.0 || t - s > 1000.0) s = t;
    starts.push_back(s);
    while (starts.size() > 8) starts.pop_front();
}
// after the game's present returned (finish_present): the next frame's start with Anti-Latency off
void after_present() { std::lock_guard<std::mutex> g(m); s_mark = now_ms(); }
double take_start() {   // (under m)
    if (starts.empty()) return now_ms();
    const double v = starts.front(); starts.pop_front();
    taken.push_back(v);
    while (taken.size() > 8) taken.pop_front();
    return v;
}
struct Job {
    VkQueue q{}; PFN_vkQueuePresentKHR real{}; VkDevice device{}; VkSwapchainKHR sc{}; uint32_t index{}; VkSemaphore wait{};
    VkFence fence{}; double s{}, c{};
    bool lost = false;
    double a{};
    uint32_t gj = 0, gk = 1;
    bool has_id{}; uint64_t id{}; bool has_id2{}; uint64_t id2{}; bool has_fi{}; VkFence fi{}; bool has_mode{}; VkPresentModeKHR mode{};
};
std::deque<std::shared_ptr<Job>> jobs, watch;   // to present / to see completed, in order (under m)
int working = 0;
VkSwapchainKHR working_sc = VK_NULL_HANDLE;
uint64_t pres_seq = 0;      // presents the worker made (under m)
double pres_at = 0.0;       // when the last one returned (under m)
double cur_target = 0.0;    // the present the worker waits to make: its time (0: none) (under m)
double cur_period = 0.0;    // its period (under m)
// The staged submission's gate on the worker (the .asi's, nr_asi_main.cpp namespace pace; nr::pe::PartsGate): open while a
// present the worker holds is due; seq0 = presents made when the run began, deadline = when its parts must be in at the
// latest (Anti-Latency on: the frame's start + its period + 1.5 ms; off: now + the period + 1, 4..30 ms)
struct PieceGate { bool active = false; uint64_t seq0 = 0; double deadline = 0.0; };
PieceGate piece_gate_begin() {
    PieceGate pg;
    if (!holding()) return pg;
    const bool lim = al::enabled.load(std::memory_order_relaxed);
    double lT = 0.0, ls = 0.0;
    if (lim) { std::lock_guard<std::mutex> ga(al::m); lT = al::T; ls = al::s_cur; }   // (al::m before ours, never both)
    std::lock_guard<std::mutex> g(m);
    if (!working && jobs.empty()) return pg;
    const double now = now_ms();
    const double per = (lim && lT > 0.0) ? lT : cur_period;
    if (per <= 4.0) return pg;
    const double dl = (lim && lT > 0.0 && ls > 0.0)
        ? (ls + lT + 1.5)
        : (now + std::clamp(per + 1.0, 4.0, 30.0));
    if (dl <= now + 1.0) return pg;
    pg.active = true;
    pg.seq0 = pres_seq;
    pg.deadline = dl;
    return pg;
}
// 0: go on (imminent: the held present due, or made less than grace ago; wait_cap_ms: how long to wait at most),
// 1: the rest at once (the present made + grace past, or nothing held), 2: the rest at once (the deadline)
int piece_gate_check(const PieceGate& pg, double grace_ms, double horizon_ms, bool& imminent, bool& presented, double& wait_cap_ms) {
    std::lock_guard<std::mutex> g(m);
    const double now = now_ms();
    if (now >= pg.deadline) { imminent = false; presented = false; wait_cap_ms = 0.0; return 2; }
    if (pres_seq != pg.seq0) {
        presented = true;
        const double left = (pres_at + grace_ms) - now;
        if (left <= 0.0) { imminent = false; wait_cap_ms = 0.0; return 1; }
        imminent = true;
        wait_cap_ms = std::min(left, pg.deadline - now);
        return 0;
    }
    presented = false;
    if (!working && jobs.empty()) { imminent = false; wait_cap_ms = 0.0; return 1; }
    const double rem_dl = pg.deadline - now;
    if (cur_target > 0.0 && cur_target - now <= horizon_ms) {
        imminent = true;
        wait_cap_ms = std::min(std::max(0.2, (cur_target + grace_ms) - now), rem_dl);
        return 0;
    }
    imminent = false;
    wait_cap_ms = rem_dl;
    return 0;
}
void piece_gate_wait(const PieceGate& pg, double max_ms) {
    if (max_ms <= 0.05) return;
    std::unique_lock<std::mutex> g(m);
    if (pres_seq != pg.seq0 || (!working && jobs.empty()) || now_ms() >= pg.deadline) return;
    hold_cv.wait_for(g, std::chrono::microseconds(long(max_ms * 1000.0)), [&] {
        return pres_seq != pg.seq0 || (!working && jobs.empty()) || now_ms() >= pg.deadline;
    });
}
// (nr::pe::staged_host_gate: the session's parts hosts on this route; `now` set even when the gate is not open)
// Whether a run asks for parts (nr::pe::PresentPieces::staged): a present held, unless the staged submission is sure not to
// put it between them - the frame's deadline (Anti-Latency's s_cur + T + 1.5, fixed) within 1 ms already, or the held
// present due only at or after it (it would go after all the parts: "past the frame's time"). Then the run stays whole.
bool parts_possible() {
    if (!holding()) return false;
    const bool lim = al::enabled.load(std::memory_order_relaxed);
    double lT = 0.0, ls = 0.0;
    if (lim) { std::lock_guard<std::mutex> ga(al::m); lT = al::T; ls = al::s_cur; }   // (al::m before ours, never both)
    if (!(lim && lT > 0.0 && ls > 0.0)) return true;
    const double dl = ls + lT + 1.5;
    if (dl <= now_ms() + 1.0) return false;
    std::lock_guard<std::mutex> g(m);
    return !(cur_target > 0.0 && (working || !jobs.empty()) && cur_target >= dl);
}
nr::pe::PartsGate parts_gate() {
    nr::pe::PartsGate gate;
    gate.now = [] { return now_ms(); };
    const PieceGate pg = piece_gate_begin();
    if (!pg.active) return gate;
    gate.active = true;
    gate.check = [pg](double grace, double horizon, bool& imminent, bool& presented, double& cap) {
        return piece_gate_check(pg, grace, horizon, imminent, presented, cap);
    };
    gate.wait = [pg](double max_ms) { piece_gate_wait(pg, max_ms); };
    gate.sleep_until = [](double t) { sleep_until(t); };
    return gate;
}
std::atomic<bool> any{false};
std::unordered_map<VkSwapchainKHR, VkResult> results;
std::map<std::pair<VkSwapchainKHR, uint32_t>, VkSemaphore> sems;
std::vector<std::pair<VkDevice, VkFence>> fences;
std::vector<std::pair<VkDevice, VkFence>> lost_fences;
std::map<VkDevice, int> covered;
struct Retired { VkDevice device; VkSemaphore sem; double at; };
std::vector<Retired> retired;   // semaphores of a destroyed swap chain: destroyed 2 s later (under m)
std::map<std::string, uint64_t> unpaced;
void note(const char* why) {
    static std::set<std::string> said;
    if (said.insert(why).second) log("[nr] Even frame pacing (ReShade route): a present not taken: %s", why);
    ++unpaced[why];
}
void drain(VkSwapchainKHR sc, std::unique_lock<std::mutex>& g) {
    cv.wait_for(g, std::chrono::seconds(3), [&] {
        if (working) return false;
        for (const auto& j : jobs) if (!sc || j->sc == sc) return false;
        return true;
    });
}
template <int I> VKAPI_ATTR VkResult VKAPI_CALL hk_submit(VkQueue q, uint32_t n, const VkSubmitInfo* s, VkFence f) {
    submitted(q); QueueHold h(q); return real_submit[I](q, n, s, f);
}
template <int I> VKAPI_ATTR VkResult VKAPI_CALL hk_submit2(VkQueue q, uint32_t n, const VkSubmitInfo2* s, VkFence f) {
    submitted(q); QueueHold h(q); return real_submit2[I](q, n, s, f);
}
template <int I> VKAPI_ATTR VkResult VKAPI_CALL hk_submit2_khr(VkQueue q, uint32_t n, const VkSubmitInfo2* s, VkFence f) {
    submitted(q); QueueHold h(q); return real_submit2_khr[I](q, n, s, f);
}
// the game's idle waits: the presents held go first (half a second at most: a caller inside the queue's lock, which the pacer
// presents under, gets its idle without them)
void drain_held() {
    if (!any.load()) return;
    std::unique_lock<std::mutex> g(m);
    cv.wait_for(g, std::chrono::milliseconds(500), [] { return !working && jobs.empty(); });
}
template <int I> VKAPI_ATTR VkResult VKAPI_CALL hk_wait_idle(VkQueue q) { drain_held(); QueueHold h(q); return real_wait_idle[I](q); }
template <int I> VKAPI_ATTR VkResult VKAPI_CALL hk_bind_sparse(VkQueue q, uint32_t n, const VkBindSparseInfo* b, VkFence f) {
    QueueHold h(q); return real_bind_sparse[I](q, n, b, f);
}
template <int I> VKAPI_ATTR VkResult VKAPI_CALL hk_device_wait_idle(VkDevice d) {
    drain_held();
    QueueHold h(paced_q.load());   // (the queue presents are made on: every queue of the device is idle after it)
    return real_device_wait_idle[I](d);
}
bool take(VkQueue q, const VkPresentInfoKHR* p, PFN_vkQueuePresentKHR real, VkResult* out);
template <int I> VKAPI_ATTR VkResult VKAPI_CALL hk_present(VkQueue q, const VkPresentInfoKHR* p) {
    VkResult r = VK_SUCCESS;
    // (not under the queue's lock: take() may wait for the presents it holds, which the pacer presents under that lock)
    if (!take(q, p, real_present[I], &r)) { QueueHold h(q); r = real_present[I](q, p); }
    return r;
}
std::vector<VkSemaphore> forget(VkSwapchainKHR sc);
void forget_device(VkDevice device);
VKAPI_ATTR VkResult VKAPI_CALL hk_create_sc(VkDevice device, const VkSwapchainCreateInfoKHR* ci, const VkAllocationCallbacks* a,
                                            VkSwapchainKHR* out) {
    VkSwapchainCreateInfoKHR c = *ci;
    // a held present keeps its image up to a frame: two more (pacing asked for when the chain is made), within the surface's
    const auto h = nr::pe::vkdevice::handles();
    // (the surface's limit asked of winevulkan with the device watch's physical device - only where that is winevulkan's own
    // handle: under the Vulkan route's own loader the watch sees the loader's, so there the two come without the limit's
    // clamp; a chain refused is made again as the game asked, below)
    static const auto surface_caps = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR>(reinterpret_cast<void*>(
        GetProcAddress(icd_winevulkan(), "vkGetPhysicalDeviceSurfaceCapabilitiesKHR")));
    static const bool watch_is_icd = [] {
        HMODULE v = GetModuleHandleW(L"vulkan-1.dll"), owner = nullptr;
        const FARPROC f = v ? GetProcAddress(v, "vkEnumeratePhysicalDevices") : nullptr;
        return f && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                       reinterpret_cast<LPCWSTR>(reinterpret_cast<void*>(f)), &owner) && owner == icd_winevulkan();
    }();
    VkSurfaceCapabilitiesKHR caps{};
    if (want.load() && h.device == device && h.physical) {
        if (!watch_is_icd) c.minImageCount += 2;
        else if (surface_caps && surface_caps(h.physical, ci->surface, &caps) == VK_SUCCESS) {
            c.minImageCount += 2;
            if (caps.maxImageCount && c.minImageCount > caps.maxImageCount) c.minImageCount = caps.maxImageCount;
        }
    }
    VkResult r = real_create_sc(device, &c, a, out);
    if (r != VK_SUCCESS && c.minImageCount != ci->minImageCount) {   // as the game asked, rather than none
        c = *ci;
        c.oldSwapchain = VK_NULL_HANDLE;   // (the failed call retired it)
        r = real_create_sc(device, &c, a, out);
    }
    if (r == VK_SUCCESS && out && *out) { std::lock_guard<std::mutex> g(sc_m); swaps[*out] = device; sc_latest = *out; }
    return r;
}
VKAPI_ATTR void VKAPI_CALL hk_destroy_sc(VkDevice device, VkSwapchainKHR sc, const VkAllocationCallbacks* a) {
    const std::vector<VkSemaphore> paced = forget(sc);   // (its held presents first)
    { std::lock_guard<std::mutex> g(sc_m); swaps.erase(sc); if (sc_latest == sc) sc_latest = VK_NULL_HANDLE; }
    real_destroy_sc(device, sc, a);
    std::lock_guard<std::mutex> g(m);   // (after the swap chain: its last presents' waits are over 2 s later)
    for (VkSemaphore s : paced) retired.push_back({device, s, now_ms()});
}
VKAPI_ATTR void VKAPI_CALL hk_destroy_device(VkDevice device, const VkAllocationCallbacks* a) {
    forget_device(device);
    real_destroy_device(device, a);
}
// winevulkan.dll's present / swap-chain / device-destroy calls, once (the add-on's first device: it is loaded by then)
void install() {
    if (avail.load() != 0) return;
    nr::pe::staged_host_possible = &parts_possible;   // (the session's parts hosts on this route: their staged submission)
    nr::pe::staged_host_gate = &parts_gate;
    HMODULE m = icd_winevulkan();
    if (!m || !minhook_start()) {
        avail = m ? 3 : 2;
        log("[nr] Even frame pacing (ReShade route): %s", m ? "MinHook could not start: it does not run" : "not available here (no winevulkan.dll: native Windows)");
        return;
    }
    struct E { const char* name; void* detour; void** real; } e[] = {
        {"vkQueuePresentKHR", reinterpret_cast<void*>(&hk_present<0>), reinterpret_cast<void**>(&real_present[0])},
        {"vkCreateSwapchainKHR", reinterpret_cast<void*>(&hk_create_sc), reinterpret_cast<void**>(&real_create_sc)},
        {"vkDestroySwapchainKHR", reinterpret_cast<void*>(&hk_destroy_sc), reinterpret_cast<void**>(&real_destroy_sc)},
        {"vkDestroyDevice", reinterpret_cast<void*>(&hk_destroy_device), reinterpret_cast<void**>(&real_destroy_device)}};
    bool ok = true;
    for (const E& x : e) {
        void* fn = reinterpret_cast<void*>(GetProcAddress(m, x.name));
        const MH_STATUS c = fn ? MH_CreateHook(fn, x.detour, x.real) : MH_ERROR_FUNCTION_NOT_FOUND;
        const MH_STATUS en = c == MH_OK || c == MH_ERROR_ALREADY_CREATED ? MH_EnableHook(fn) : c;
        if (en != MH_OK) { ok = false; log("[nr] Even frame pacing (ReShade route): %s could not be hooked (%s)", x.name, MH_StatusToString(en)); }
    }
    avail = ok ? 1 : 3;
    if (ok) log("[nr] Even frame pacing (ReShade route): winevulkan.dll's presents followed");
}
// `device`'s queue calls with the queue's lock (once a device): 2 every submit / present call it can reach, 1 not all
int hook_queue_calls(VkDevice device) {
    HMODULE m = icd_winevulkan();
    if (!m) return 1;
    const auto gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(reinterpret_cast<void*>(GetProcAddress(m, "vkGetDeviceProcAddr")));
    struct Entry { const char* name; void* detour[2]; void** real[2]; bool needed; };
#define NR_PACE_ENTRY(name, hk, real, needed) \
    Entry{name, {reinterpret_cast<void*>(&hk<0>), reinterpret_cast<void*>(&hk<1>)}, {reinterpret_cast<void**>(&real[0]), reinterpret_cast<void**>(&real[1])}, needed}
    const Entry entries[] = {NR_PACE_ENTRY("vkQueueSubmit", hk_submit, real_submit, true),
                             NR_PACE_ENTRY("vkQueueSubmit2", hk_submit2, real_submit2, true),
                             NR_PACE_ENTRY("vkQueueSubmit2KHR", hk_submit2_khr, real_submit2_khr, false),
                             NR_PACE_ENTRY("vkQueueWaitIdle", hk_wait_idle, real_wait_idle, false),
                             NR_PACE_ENTRY("vkQueuePresentKHR", hk_present, real_present, true),
                             NR_PACE_ENTRY("vkQueueBindSparse", hk_bind_sparse, real_bind_sparse, false),
                             NR_PACE_ENTRY("vkDeviceWaitIdle", hk_device_wait_idle, real_device_wait_idle, false)};
#undef NR_PACE_ENTRY
    bool covered_all = true;
    for (const Entry& en : entries) {
        void* exported = reinterpret_cast<void*>(GetProcAddress(m, en.name));
        void* asked = gdpa && device ? reinterpret_cast<void*>(gdpa(device, en.name)) : nullptr;
        void* targets[2] = {exported, asked && asked != exported ? asked : nullptr};
        bool any_hooked = false, missed = false;
        for (int i = 0; i < 2; ++i) {
            if (!targets[i]) continue;
            const MH_STATUS c = MH_CreateHook(targets[i], en.detour[i], en.real[i]);
            const MH_STATUS on_ = c == MH_OK || c == MH_ERROR_ALREADY_CREATED ? MH_EnableHook(targets[i]) : c;
            if (on_ == MH_OK || on_ == MH_ERROR_ENABLED) any_hooked = true;
            else { missed = true; log("[nr] Even frame pacing (ReShade route): %s (%p) could not be hooked (%s)", en.name, targets[i], MH_StatusToString(on_)); }
        }
        if (missed || (en.needed && !any_hooked)) covered_all = false;
    }
    return covered_all ? 2 : 1;
}
void worker();
void watcher();
bool take(VkQueue q, const VkPresentInfoKHR* p, PFN_vkQueuePresentKHR real, VkResult* out) {
    if (!p) return false;
    if (!on() && !any.load()) return false;
    static std::once_flag once;
    std::call_once(once, [] {   // (started and registered in one step: AddonUninit's shutdown sees them, or stopped them first)
        std::lock_guard<std::mutex> g(m);
        if (stop.load()) return;
        worker_h = start_mod_thread(worker);
        watcher_h = worker_h ? start_mod_thread(watcher) : nullptr;
        if (worker_h && !watcher_h) { stop = true; cv.notify_all(); }   // (the worker alone: it ends - nothing is taken)
    });
    std::unique_lock<std::mutex> g(m);
    if (stop.load() || !worker_h || !watcher_h) { if (!stop.load()) note("its threads could not be made"); return false; }
    const VkSwapchainKHR sc = (p->swapchainCount == 1 && p->pSwapchains) ? p->pSwapchains[0] : VK_NULL_HANDLE;
    const auto named = [&](VkSwapchainKHR x) {
        if (p->pSwapchains) for (uint32_t i = 0; i < p->swapchainCount; ++i) if (p->pSwapchains[i] == x) return true;
        return false;
    };
    bool held = working && named(working_sc);
    for (const auto& x : jobs) if (!held && named(x->sc)) held = true;
    if (!on() && !held) return false;
    VkDevice device = VK_NULL_HANDLE;
    bool newest = false;
    {
        std::lock_guard<std::mutex> sg(sc_m);
        newest = sc && sc == sc_latest;
        if (sc && (newest || held)) { const auto it = swaps.find(sc); if (it != swaps.end()) device = it->second; }
    }
    const auto straight = [&](const char* why) { note(why); if (held) drain(sc, g); return false; };
    if (!device) return straight(!sc ? "several swap chains at once" : newest || held ? "a swap chain not seen made" : "not the game's newest swap chain");
    {
        auto it = covered.find(device);
        if (it == covered.end()) {
            nr::pe::vkdevice::enable_queue_locks();
            const int c = hook_queue_calls(device);
            it = covered.emplace(device, c).first;
            log("[nr] Even frame pacing (ReShade route): the swap chain's device %p: %s", static_cast<void*>(device),
                c == 2 ? "its queue calls take the lock" : "not every queue call takes the lock: presents not taken");
        }
        if (it->second != 2) return straight("not every queue call of the device takes the lock");
    }
    if (!p->pImageIndices) return straight("no image index");
    Job j;
    j.q = q; j.real = real; j.device = device; j.sc = sc; j.index = p->pImageIndices[0];
    for (auto* b = static_cast<const VkBaseInStructure*>(p->pNext); b; b = b->pNext) {
        if (b->sType == VK_STRUCTURE_TYPE_PRESENT_ID_KHR) {
            const auto* x = reinterpret_cast<const VkPresentIdKHR*>(b);
            if (x->swapchainCount == 1 && x->pPresentIds) { j.has_id = true; j.id = x->pPresentIds[0]; }
        } else if (b->sType == VK_STRUCTURE_TYPE_PRESENT_ID_2_KHR) {
            const auto* x = reinterpret_cast<const VkPresentId2KHR*>(b);
            if (x->swapchainCount == 1 && x->pPresentIds) { j.has_id2 = true; j.id2 = x->pPresentIds[0]; }
        } else if (b->sType == VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_EXT) {
            const auto* x = reinterpret_cast<const VkSwapchainPresentFenceInfoEXT*>(b);
            if (x->swapchainCount == 1 && x->pFences) { j.has_fi = true; j.fi = x->pFences[0]; }
        } else if (b->sType == VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODE_INFO_EXT) {
            const auto* x = reinterpret_cast<const VkSwapchainPresentModeInfoEXT*>(b);
            if (x->swapchainCount == 1 && x->pPresentModes) { j.has_mode = true; j.mode = x->pPresentModes[0]; }
        } else {
            static std::set<int> said;
            if (said.insert(int(b->sType)).second) log("[nr] Even frame pacing (ReShade route): a present names structure %d: not taken", int(b->sType));
            return straight("a present structure not known");
        }
    }
    VkSemaphore& sem = sems[{sc, j.index}];
    if (!sem) {
        VkSemaphoreCreateInfo ci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        if (vkCreateSemaphore(device, &ci, nullptr, &sem) != VK_SUCCESS) { sem = VK_NULL_HANDLE; return straight("no semaphore"); }
    }
    j.wait = sem;
    for (size_t i = 0; i < fences.size(); ++i)
        if (fences[i].first == device) { j.fence = fences[i].second; fences.erase(fences.begin() + long(i)); break; }
    if (!j.fence) {
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (vkCreateFence(device, &fi, nullptr, &j.fence) != VK_SUCCESS) return straight("no fence");
    } else if (vkResetFences(device, 1, &j.fence) != VK_SUCCESS) { fences.push_back({device, j.fence}); return straight("a fence could not be reset"); }
    VkPipelineStageFlags stack_stages[8];
    std::vector<VkPipelineStageFlags> heap_stages;
    VkPipelineStageFlags* stages = stack_stages;
    if (p->waitSemaphoreCount > 8) {
        heap_stages.assign(p->waitSemaphoreCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        stages = heap_stages.data();
    } else {
        for (uint32_t i = 0; i < p->waitSemaphoreCount; ++i)
            stack_stages[i] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    }
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.waitSemaphoreCount = p->waitSemaphoreCount; si.pWaitSemaphores = p->pWaitSemaphores; si.pWaitDstStageMask = stages;
    si.signalSemaphoreCount = 1; si.pSignalSemaphores = &j.wait;
    VkResult sr;
    { QueueHold hq(q); sr = (real_submit[0] ? real_submit[0] : vkQueueSubmit)(q, 1, &si, j.fence); }
    if (sr != VK_SUCCESS) { fences.push_back({device, j.fence}); return straight("the submit failed"); }
    {   // frame generation: k presents a game frame (the generated ones, then the real one) share its start
        static uint64_t takes_total = 0, k_frames0 = 0, k_takes0 = 0, base = 0;
        static uint32_t k = 1;
        static uint64_t k_epoch = 0;
        // the frames ended at each present since the window before began (its presents 1..60, this window's 61..120; none
        // before - a fresh start, a switch, k just changed: this window's 1..60) and the starts waiting when each began;
        // k_sure: k was measured by a window (not the start's 1, not from before a switch reset the window)
        static uint32_t k_f[121] = {}, k_n0 = 0;
        static size_t k_q0 = 0, k_q1 = 0;
        static bool k_sure = false;
        if (const uint64_t e = switch_epoch.load(); e != k_epoch) {
            k_epoch = e; k_frames0 = frames_total.load(); k_takes0 = takes_total; k_q0 = k_q1 = starts.size(); k_n0 = 0;
            k_sure = false;
        }
        static double grp_s = 0.0, grp_a = 0.0;
        ++takes_total;
        if (const uint64_t i = takes_total - k_takes0; i <= 60)
            k_f[k_n0 + i] = (k_n0 ? k_f[k_n0] : 0u) + uint32_t(frames_total.load() - k_frames0);
        if (takes_total - k_takes0 >= 60) {
            const uint64_t ft = frames_total.load(), df = ft - k_frames0, dt = takes_total - k_takes0;
            const uint32_t nk = df ? uint32_t(std::clamp<long>(std::lround(double(dt) / double(df)), 1, 4)) : k;
            if (nk != k) {
                // which presents began groups as k and which as nk: k measured - where k changed, in this window or the one
                // before (a change late in a window leaves its rate at k): the frames ended at each present against k
                // before that point and nk after it, the closest fit; k not measured - every present as nk (the frames
                // ended while the game's queue fills are not a k)
                const uint32_t n = k_n0 + 60;
                uint32_t at = 0;
                double best = 1e300;
                for (uint32_t t = 0; k_sure && t <= n; ++t) {
                    double err = 0.0;
                    for (uint32_t i = 1; i <= n; ++i) {
                        const double d = double(k_f[i]) - (double(std::min(i, t)) / k + double(i > t ? i - t : 0u) / nk);
                        err += d < 0.0 ? -d : d;
                    }
                    if (err < best) { best = err; at = t; }
                }
                // the starts still waiting are set to what those groups leave (waiting when the first window began + the
                // frames ended since - the groups) - the ones taken too early put back, the ones left over dropped; else
                // the pairing stays off by them
                const long groups = std::lround(double(at) / k + double(n - at) / nk);
                const long want = std::clamp<long>(long(k_q0) + long((k_n0 ? k_f[k_n0] : 0u) + df) - groups, 0, 8);
                const size_t had = starts.size();
                while (long(starts.size()) > want) starts.pop_front();
                while (long(starts.size()) < want && !taken.empty()) { starts.push_front(taken.back()); taken.pop_back(); }
                log("[nr] even frame pacing: %u presents a game frame (was %u, from present %u of %u); game frames waiting for "
                    "their present %u -> %u", nk, k, unsigned(at), unsigned(n), unsigned(had), unsigned(starts.size()));
                k = nk; base = takes_total - 1;
                k_n0 = 0; k_q0 = starts.size();
            } else {   // this window is the window before for the next
                if (k_n0) { for (uint32_t i = 1; i <= 60; ++i) k_f[i] = k_f[60 + i] - k_f[60]; k_q0 = k_q1; }
                k_n0 = 60;
            }
            k_sure = true;
            k_q1 = starts.size();
            k_frames0 = ft; k_takes0 = takes_total;
        }
        const uint32_t jj = uint32_t((takes_total - 1 - base) % k);
        if (jj == 0) {
            grp_s = take_start();
            grp_a = grp_s;
            std::lock_guard<std::mutex> sg(sub_m);
            const auto it = std::lower_bound(sub_times.begin(), sub_times.end(), grp_s);
            if (paced_q.load() == q && it != sub_times.end()) grp_a = *it;
            if (paced_q.load() != q) { sub_times.clear(); paced_q = q; }
        }
        j.s = grp_s; j.a = grp_a; j.gj = jj; j.gk = k;
        group_k = k;
    }
    { auto jp = std::make_shared<Job>(j); jobs.push_back(jp); watch.push_back(jp); any = true; }
    if (on()) held_at = now_ms();
    VkResult r = VK_SUCCESS;
    if (const auto it = results.find(sc); it != results.end()) { r = it->second; results.erase(it); }
    *out = r;
    if (p->pResults) p->pResults[0] = r;
    cv.notify_all();
    return true;
}
std::vector<VkSemaphore> forget(VkSwapchainKHR sc) {
    std::vector<VkSemaphore> out;
    std::unique_lock<std::mutex> g(m);
    drain(sc, g);
    for (auto it = sems.begin(); it != sems.end();)
        if (it->first.first == sc) { out.push_back(it->second); it = sems.erase(it); }
        else ++it;
    results.erase(sc);
    return out;
}
void forget_device(VkDevice device) {
    std::unique_lock<std::mutex> g(m);
    drain(VK_NULL_HANDLE, g);
    cv.wait_for(g, std::chrono::seconds(6), [&] { for (const auto& w : watch) if (w->device == device) return false; return true; });
    for (auto it = fences.begin(); it != fences.end();)
        if (it->first == device) { vkDestroyFence(device, it->second, nullptr); it = fences.erase(it); } else ++it;
    for (auto it = lost_fences.begin(); it != lost_fences.end();)
        if (it->first == device) { vkDestroyFence(device, it->second, nullptr); it = lost_fences.erase(it); } else ++it;
    for (auto it = retired.begin(); it != retired.end();)
        if (it->device == device) { vkDestroySemaphore(device, it->sem, nullptr); it = retired.erase(it); } else ++it;
    covered.erase(device);
    // (a swap chain of it its application did not destroy first: its entries forgotten - its semaphores go with the device)
    std::set<VkSwapchainKHR> gone;
    {
        std::lock_guard<std::mutex> sg(sc_m);
        for (auto it = swaps.begin(); it != swaps.end();)
            if (it->second == device) { gone.insert(it->first); if (sc_latest == it->first) sc_latest = VK_NULL_HANDLE; it = swaps.erase(it); }
            else ++it;
    }
    for (auto it = sems.begin(); it != sems.end();) if (gone.count(it->first.first)) it = sems.erase(it); else ++it;
    for (VkSwapchainKHR sc : gone) results.erase(sc);
}
void watcher() {
    for (;;) {
        std::shared_ptr<Job> jp;
        {
            std::unique_lock<std::mutex> g(m);
            cv.wait(g, [] { return stop.load() || !watch.empty(); });
            if (watch.empty()) return;   // (stopped, nothing left to see)
            jp = watch.front();
        }
        const double from = now_ms();
        VkResult w;
        do w = vkWaitForFences(jp->device, 1, &jp->fence, VK_TRUE, 1000000000ull); while (w == VK_TIMEOUT && now_ms() - from < 5000.0);
        const double c = now_ms();
        {
            std::lock_guard<std::mutex> g(m);
            jp->c = c; jp->lost = w != VK_SUCCESS;
            watch.pop_front();
            for (auto it = retired.begin(); it != retired.end();)   // (a destroyed swap chain's semaphores, 2 s on)
                if (c - it->at > 2000.0) { vkDestroySemaphore(it->device, it->sem, nullptr); it = retired.erase(it); } else ++it;
        }
        cv.notify_all();
    }
}
void worker() {
    const size_t W = 16;
    double D = 0.0, c_prev = 0.0, shown_prev = 0.0, window_from = now_ms(), status_from = now_ms(), s_prev = 0.0, s_per = 0.0;
    uint64_t stalls = 0, capped = 0; size_t stall_run = 0;
    std::deque<double> h_busy, h_lat, h_slack, h_per;
    std::deque<bool> h_end;   // (h_lat's presents: a game frame's last - its entry in h_busy)
    double grid_prev = 0.0, T = 0.0;
    std::vector<double> iv, held, lat;
    nr::pe::frame_latency::Lateness hlp;   // the presents' start -> done for the game's frame latency object
    double st_hold = 0.0, st_holdx = 0.0;
    for (;;) {
        Job j;
        {
            std::unique_lock<std::mutex> g(m);
            cv.wait(g, [] { return stop.load() || !jobs.empty(); });
            if (jobs.empty()) return;   // (stopped, nothing left to present)
            std::shared_ptr<Job> jp = jobs.front(); jobs.pop_front(); working = 1; working_sc = jp->sc;
            cv.wait(g, [&] { return jp->c > 0.0; });
            j = *jp;
        }
        const double c = j.c;
        const bool pacing = want.load();
        if (j.gj == 0) {
            if (s_prev > 0.0 && j.s > s_prev) {
                h_per.push_back(j.s - s_prev); while (h_per.size() > 16) h_per.pop_front();
                std::vector<double> x(h_per.begin(), h_per.end());
                std::nth_element(x.begin(), x.begin() + long(x.size() / 2), x.end());
                const double med = x[x.size() / 2];
                double sum = 0.0; int n = 0;
                for (double v : h_per) if (!(v > 100.0 && v > 4.0 * med)) { sum += v; ++n; }
                s_per = n ? sum / double(n) : med;   // (the mean: a cycle of heavy and light frames - its median is one of them)
            }
            s_prev = j.s;
        }
        double Tcur = T;
        if (al::enabled.load(std::memory_order_relaxed)) { std::lock_guard<std::mutex> g(al::m); if (al::T > 0.0) Tcur = al::T; }
        const double Teff = s_per > 0.0 ? s_per : Tcur;
        const double off = j.gk > 1 ? (double(j.gj) - double(j.gk - 1)) * Teff / double(j.gk) : 0.0;
        const bool group_end = j.gj + 1 == j.gk;
        const double L = c - (j.s + off), b = c - std::max(c_prev, j.a);
        al::late_pace = hlp.add(L);
        if (group_end) c_prev = c;
        double med = 0.0;
        if (!h_lat.empty()) { std::vector<double> x(h_lat.begin(), h_lat.end()); std::nth_element(x.begin(), x.begin() + long(x.size() / 2), x.end()); med = x[x.size() / 2]; }
        const bool stall = h_lat.size() >= W / 2 && L > 2.0 * med + 5.0;
        if (stall) { ++stalls; grid_prev = 0.0; if (++stall_run > W / 2) { h_lat.clear(); h_end.clear(); h_busy.clear(); stall_run = 0; } }
        else {
            stall_run = 0;
            if (group_end) { h_busy.push_back(b); while (h_busy.size() > W) h_busy.pop_front(); }
            h_lat.push_back(L); h_end.push_back(group_end); while (h_lat.size() > W * j.gk) { h_lat.pop_front(); h_end.pop_front(); }
            if (h_lat.size() == W / 2) {
                // (the presents that came while the window filled - a fresh start, after a run of stalls - judged by the stall
                // rule now that it can: the first NR frames (its network built, its pipelines made) left in would set D, every
                // present after them held as long, and their busy the period)
                std::vector<double> x(h_lat.begin(), h_lat.end());
                std::nth_element(x.begin(), x.begin() + long(x.size() / 2), x.end());
                const double lim = 2.0 * x[x.size() / 2] + 5.0;
                size_t ib = 0;   // (h_busy's entry of the next game frame's last present)
                for (size_t i = 0; i < h_lat.size();) {
                    const bool e = h_end[i];
                    if (h_lat[i] > lim) {
                        ++stalls;
                        if (e && ib < h_busy.size()) { h_busy.erase(h_busy.begin() + long(ib)); }
                        h_lat.erase(h_lat.begin() + long(i)); h_end.erase(h_end.begin() + long(i));
                    } else { if (e) ++ib; ++i; }
                }
            }
        }
        const bool ready = h_busy.size() >= W && !stall;
        if (ready) {
            double A = 0.0, Lx = 0.0;
            for (double v : h_busy) A += v;
            A /= double(h_busy.size());
            for (double v : h_lat) Lx = std::max(Lx, v);
            const double Dt = Lx + 0.3;
            D = Dt > D ? Dt : std::max(Dt, D - 0.25 * (D - Dt));
            const double Tt = A * 1.015 + 0.03;   // (the presents' own busy: Anti-Latency's fence period wins while it is on)
            T = T <= 0.0 ? Tt : T + std::max(-0.01 * T, std::min(0.01 * T, Tt - T));
        }
        double target = c;
        if (ready && pacing && al::enabled.load(std::memory_order_relaxed)) {   // Anti-Latency on: the starts are even - start + D
            target = j.s + off + D;
            if (target > c + D) target = c + D;   // (every frame as late as the NR frame: more than one game frame at times)
            if (Teff > 0.0 && target > c + Teff) ++capped;
        } else if (ready && pacing && Teff > 0.0) {   // off: an even grid of the presents themselves (the .asi's rule)
            const double per = Teff / double(j.gk);
            double t = grid_prev > 0.0 ? grid_prev + per : c;
            if (t < c) t = c;
            h_slack.push_back(t - c); while (h_slack.size() > W * j.gk) h_slack.pop_front();
            if (h_slack.size() >= W) {
                double mn = h_slack.front(); for (double v : h_slack) mn = std::min(mn, v);
                if (mn > 0.5) t = std::max(c, t - std::min(0.1 * per, mn - 0.3));
            }
            if (t > c + Teff) { t = c + Teff; ++capped; }
            target = t;
        }
        grid_prev = target;
        {
            std::lock_guard<std::mutex> g(m);
            cur_target = target;
            cur_period = Teff;
        }
        hold_cv.notify_all();
        if (target > now_ms()) sleep_until(target);
        VkPresentInfoKHR info{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        VkPresentIdKHR pid{VK_STRUCTURE_TYPE_PRESENT_ID_KHR};
        VkSwapchainPresentFenceInfoEXT pfi{VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_EXT};
        VkSwapchainPresentModeInfoEXT pmi{VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODE_INFO_EXT};
        VkPresentId2KHR pid2{VK_STRUCTURE_TYPE_PRESENT_ID_2_KHR};
        const void* chain_next = nullptr;
        if (j.has_id) { pid.pNext = chain_next; pid.swapchainCount = 1; pid.pPresentIds = &j.id; chain_next = &pid; }
        if (j.has_fi) { pfi.pNext = chain_next; pfi.swapchainCount = 1; pfi.pFences = &j.fi; chain_next = &pfi; }
        if (j.has_mode) { pmi.pNext = chain_next; pmi.swapchainCount = 1; pmi.pPresentModes = &j.mode; chain_next = &pmi; }
        if (j.has_id2) { pid2.pNext = chain_next; pid2.swapchainCount = 1; pid2.pPresentIds = &j.id2; chain_next = &pid2; }
        info.pNext = chain_next;
        info.waitSemaphoreCount = 1; info.pWaitSemaphores = &j.wait;
        info.swapchainCount = 1; info.pSwapchains = &j.sc; info.pImageIndices = &j.index;
        VkResult r;
        const double call_from = now_ms();
        { QueueHold hq(j.q); r = j.real(j.q, &info); }
        const double shown = now_ms();
        {
            std::lock_guard<std::mutex> g(m);
            ++pres_seq;
            pres_at = shown;
            cur_target = 0.0;
        }
        hold_cv.notify_all();
        if (shown_prev > 0.0 && call_from - shown_prev < 1000.0) iv.push_back(call_from - shown_prev);
        shown_prev = call_from;
        held.push_back(call_from - c); lat.push_back(call_from - j.s);
        st_hold = std::max(st_hold, call_from - c); st_holdx = std::max(st_holdx, Teff > 0.0 ? (call_from - c) / Teff : 0.0);
        std::map<std::string, uint64_t> un;
        {
            std::lock_guard<std::mutex> g(m);
            if (r != VK_SUCCESS) results[j.sc] = r;
            if (!j.lost) fences.push_back({j.device, j.fence});
            else if (j.fence) lost_fences.push_back({j.device, j.fence});
            working = 0;
            any = !jobs.empty();
            if (shown - window_from >= 10000.0) un.swap(unpaced);
        }
        cv.notify_all();
        if (shown - status_from >= 500.0) {   // NR Control (al::status): the half second's longest hold
            hold_ms = pacing ? st_hold : 0.0; hold_frames = pacing ? st_holdx : 0.0; seen_at = shown;
            st_hold = st_holdx = 0.0; status_from = shown;
        }
        if (shown - window_from >= 10000.0 && !iv.empty()) {
            std::vector<double> a = iv;
            std::sort(a.begin(), a.end());
            const auto pct = [&](double qn) { return a[std::min(a.size() - 1, size_t(qn * double(a.size())))]; };
            double mi = 0.0; for (double v : a) mi += v; mi /= double(a.size());
            double hm = 0.0, hx = 0.0, lm = 0.0, lx = 0.0;
            for (double v : held) { hm += v; hx = std::max(hx, v); }
            for (double v : lat) { lm += v; lx = std::max(lx, v); }
            hm /= double(held.size()); lm /= double(lat.size());
            std::string u;
            for (const auto& [k, v] : un) { char one[120]; std::snprintf(one, sizeof one, "%s%s %llu", u.empty() ? "" : ", ", k.c_str(), (unsigned long long)v); u += one; }
            log("[nr] Anti-Latency %s, even frame pacing %s (ReShade route, 10 s): %zu presents, %.1f /s, %u a game frame; apart p1 "
                "%.2f / p50 %.2f / p99 %.2f / max %.2f ms; held after the GPU mean %.2f / max %.2f ms; start -> screen mean %.2f / max "
                "%.2f ms; period %.2f ms; stalls %llu, held over one frame %llu%s%s", al::enabled.load() ? "on" : "off",
                pacing ? "on" : "off", held.size(), 1000.0 / mi, j.gk, a.front(), pct(0.5), pct(0.99), a.back(), hm, hx, lm, lx,
                Teff, (unsigned long long)stalls, (unsigned long long)capped, u.empty() ? "" : "; not taken: ", u.c_str());
            stalls = capped = 0;
            iv.clear(); held.clear(); lat.clear();
            window_from = shown;
        }
    }
}
// the add-on is unloaded (AddonUninit, outside the loader lock; the hooks go at DLL_PROCESS_DETACH after it): nothing more is
// taken, what is held is presented, the threads end (bounded, as the watchdog: one that does not keeps the module loaded)
void shutdown() {
    want = false;
    HANDLE a = nullptr, b = nullptr;
    {
        std::unique_lock<std::mutex> g(m);
        stop = true;
        if (worker_h) cv.wait_for(g, std::chrono::seconds(3), [] { return !working && jobs.empty(); });
        a = worker_h; b = watcher_h; worker_h = watcher_h = nullptr;
    }
    cv.notify_all();
    bool ended = true;
    for (HANDLE h : {a, b}) if (h) { ended = WaitForSingleObject(h, 6000) == WAIT_OBJECT_0 && ended; CloseHandle(h); }
    if (!ended) return;   // (a thread still in a wait on them: left alone, as the module is)
    // its own objects on the devices still here (alive: one destroyed earlier went through hk_destroy_device while the hooks
    // were in): the idle fences (signalled, reset) and the present semaphores whose presents are 2 s gone (the watcher's
    // rule); a present may still wait on the others - they go with their device
    std::lock_guard<std::mutex> g(m);
    for (const auto& [d, f] : fences) vkDestroyFence(d, f, nullptr);
    fences.clear();
    for (const auto& [d, f] : lost_fences) vkDestroyFence(d, f, nullptr);
    lost_fences.clear();
    const double now = now_ms();
    for (auto it = retired.begin(); it != retired.end();)
        if (now - it->at > 2000.0) { vkDestroySemaphore(it->device, it->sem, nullptr); it = retired.erase(it); } else ++it;
}
// the chain's switch (chain_poll): a layer with unsplit frame reuse and Even frame pacing on
void configure(bool on_) {
    const bool was = want.exchange(on_);
    if (was != on_) {
        { std::lock_guard<std::mutex> g(m); starts.clear(); taken.clear(); }
        ++switch_epoch;
        log("[nr] even frame pacing %s (the ReShade route%s)", on_ ? "on" : "off",
            avail.load() == 2 ? ": not available here" : avail.load() == 3 ? ": its hooks could not be made" : avail.load() == 0 ? ": from the game's first device" : "");
    }
}
}  // namespace pace
void pace_status(nr::control_ui::LatencyMenu* out) {
    if (!pace::want.load()) return;
    if (pace::avail.load() >= 2) { out->pace_state = pace::avail.load() == 2 ? 4u : 5u; out->fresh = true; return; }   // (not here / its hooks failed)
    if (al::now_ms() - pace::seen_at.load() > 1500.0) return;
    out->pace_state = 1u; out->fresh = true;
    out->hold_ms = float(pace::hold_ms.load()); out->hold_frames = float(pace::hold_frames.load());
    out->presents = pace::group_k.load();
}
void al_switch(bool on) {
    const bool was = al::enabled.exchange(on);
    if (was != on) { if (!on) al::off(); log("[nr] Anti-Latency %s (the ReShade route: the limiter at the game's present)", on ? "on" : "off"); }
}
// Even frame pacing's switch: a layer (the route without [LayerN]: its one) with unsplit frame reuse and its pacing on
void pace_switch() {
    if (!technique.handle && config.direct_present != 0) { pace::configure(false); return; }
    const auto asks = [](bool reuse, uint32_t mode, bool pacing) { return reuse && nr::frame_reuse::mode_whole(mode) && pacing; };
    bool on = false;
    if (!layered) on = renodx_on ? asks(config.renodx.values.frame_reuse, config.renodx.values.frame_reuse_mode, config.renodx.values.frame_reuse_pacing)
                                 : asks(config.frame_reuse, config.frame_reuse_mode, config.frame_reuse_pacing);
    else for (const AddonLayer& l : layers_now)
        on |= l.renodx ? asks(l.rdx.values.frame_reuse, l.rdx.values.frame_reuse_mode, l.rdx.values.frame_reuse_pacing)
                       : asks(l.cfg.frame_reuse, l.cfg.frame_reuse_mode, l.cfg.frame_reuse_pacing);
    pace::configure(on);
}
// ReShade's finish_present: the game's present done - Anti-Latency's fence and wait (the bound effect runtime's swap chain only)
void on_finish_present(command_queue* queue, swapchain* sc) {
    if (!queue || !sc) return;
    const bool pacing = pace::on(), al_on = al::enabled.load(std::memory_order_relaxed);
    // (with both off: still the game's frame latency object while ours is taken back - al::latency)
    if (!al_on && !pacing && !al::lat_state.any.load(std::memory_order_relaxed)) return;
    if (!al_main_presented.exchange(false)) return;   // (another swap chain's present: not the game's main one)
    if (pacing) pace::after_present();   // (the next frame's start with Anti-Latency off)
    if (al_on) al::after_present(queue);
    al::latency(sc, pacing);
}

bool direct_wanted_now() {
    return config.direct_present == 2 || (config.direct_present == 1 && !technique.handle);
}

void feed_direct(effect_runtime* rt, command_list* cl, resource_view rtv) {
    const nr::Controls& controls = settings();
    if (!controls.enabled && !renodx_on && !layered) {
        view.nr_on = 0;
        view_layers({1});
        note_layer(1, true, 3, "[DlssNr] Enabled is off", 0, 0, 0, config.white_point);
        return;
    }
    if (!direct_logged) {
        direct_logged = true;
        log("[nr] ReShade direct Present mode active (guide-less %s)",
            renodx_on ? "RenoDX" : layered ? "NR chain" : "wilsjo2");
    }
    // DirectPresent runs guide-less (no DLSS5_Feed motion vectors): disable frame reuse (all 4 modes)
    // and override NRPresentGuides = 2 (Never / neutral guides) on the local pass config so
    // NRPresentGuides = 1 (Required) does not silently refuse DirectPresent, matching standalone behavior.
    struct GuardVars {
        effect_texture_variable mv, depth;
        bool missing;
        bool cfg_reuse, rdx_reuse;
        uint32_t rdx_guides;
        struct LayerSaved { bool cfg_reuse, rdx_reuse; uint32_t rdx_guides; };
        std::vector<LayerSaved> layers;
        ~GuardVars() {
            mv_var = mv;
            depth_var = depth;
            missing_reported = missing;
            config.frame_reuse = cfg_reuse;
            config.renodx.values.frame_reuse = rdx_reuse;
            config.renodx.values.present_guides = rdx_guides;
            for (size_t i = 0; i < layers.size() && i < layers_now.size(); ++i) {
                layers_now[i].cfg.frame_reuse = layers[i].cfg_reuse;
                layers_now[i].rdx.values.frame_reuse = layers[i].rdx_reuse;
                layers_now[i].rdx.values.present_guides = layers[i].rdx_guides;
            }
        }
    } restore_vars{mv_var, depth_var, missing_reported,
                   config.frame_reuse, config.renodx.values.frame_reuse, config.renodx.values.present_guides, {}};
    restore_vars.layers.reserve(layers_now.size());
    for (AddonLayer& l : layers_now) {
        restore_vars.layers.push_back({l.cfg.frame_reuse, l.rdx.values.frame_reuse, l.rdx.values.present_guides});
        l.cfg.frame_reuse = false;
        l.rdx.values.frame_reuse = false;
        l.rdx.values.present_guides = 2u;
    }
    mv_var = {};
    depth_var = {};
    missing_reported = true;
    config.frame_reuse = false;
    config.renodx.values.frame_reuse = false;
    config.renodx.values.present_guides = 2u;
    feed(rt, cl, rtv);
    frame_fed = true;
}

void on_finish_effects(effect_runtime* rt, command_list* cl, resource_view rtv, resource_view /*rtv_srgb*/) {
    nr::pe::watchdog::Phase phase("ReShade finish effects (direct NR)");
    std::lock_guard<std::mutex> guard(lock);
    if (!bound) { bound = rt; resolve(rt); }
    if (rt != bound) return;
    if (cl && rtv.handle) {
        effects_seen = true;
        if (!frame_fed && direct_wanted_now()) feed_direct(rt, cl, rtv);
    }
}

void on_reshade_present(effect_runtime* rt) {
    nr::pe::watchdog::beat();   // before the lock: a frame that cannot take it is a stall too
    nr::pe::watchdog::Phase phase("ReShade present");
    std::lock_guard<std::mutex> guard(lock);
    if (!bound) { bound = rt; resolve(rt); }
    if (rt != bound) return;
    const bool fed_already = std::exchange(frame_fed, false);
    const bool effects_ran = std::exchange(effects_seen, false);
    if (!fed_already && !effects_ran && direct_wanted_now()) {
        if (command_queue* q = rt->get_command_queue()) {
            if (command_list* cl = q->get_immediate_command_list()) {
                const uint32_t back_index = rt->get_current_back_buffer_index();
                const resource back = rs::call(rt, &effect_runtime::get_back_buffer, back_index);
                if (back.handle) {
                    if (const resource_view rtv = direct_rtv_for(rt->get_device(), back); rtv.handle) {
                        const resource_usage pr = resource_usage::present, rtu = resource_usage::render_target;
                        resource buf = back;
                        cl->barrier(1, &buf, &pr, &rtu);
                        feed_direct(rt, cl, rtv);
                        cl->barrier(1, &buf, &rtu, &pr);
                        q->flush_immediate_command_list();
                        frame_fed = false;
                    }
                }
            }
        }
    }
    al_main_presented = true;   // (Anti-Latency: this present is the main swap chain's)
    pace::frame_end();          // (Even frame pacing: this game frame's start to its present)
    ++presents;
    page_test_present(rt);
    motion_sync(rt);
    if (session) session->idle();   // NR off for a while: [Network] Residency
}

void on_reshade_overlay(effect_runtime*) {
    std::lock_guard<std::mutex> guard(lock);
    nr::lang::sync(lang_folder(), addon_language());   // the OSD's texts
    nr::control_ui::check_letters();
    for (auto& r : view.layers)
        if (r.number && r.state == 1 && (!layer_at.count(int(r.number)) || layer_at[int(r.number)] != presents)) {
            r.state = 3; r.gpu_ms = r.network_ms = 0.f;
            std::snprintf(r.note, sizeof r.note, "not run on this presented frame");
        }
    {   // [Inspect]'s marks (nr_control_pages.hpp draw_inspect_marks): the comparison's tags, a wilsjo2 layer's outlines
        const nr::pe::InspectConfig& ic = chain.inspect;
        nr::control_ui::InspectMarks mk;
        mk.compare = ic.compare; mk.split = ic.split; mk.swap = ic.swap; mk.tags = ic.tags; mk.tag_scale = ic.tag_scale;
        if (ic.spatial_outlines) {
            const int chosen = std::max(1, ic.layer);   // the final picture: the first layer's
            const nr::pe::Config* c = nullptr;
            if (!layered) c = config.renodx.enabled ? nullptr : &config;
            else
                for (const AddonLayer& l : layers_now)
                    if (l.number == chosen && !l.renodx) c = &l.cfg;
            const ImVec2 ds = ImGui::GetIO().DisplaySize;
            // only while that layer runs (its row: not waiting, off or left out)
            const nr::control::LayerStatus* row = view_row(chosen, false);
            if (c && row && row->state == 1 && spatial_at.count(chosen) && spatial_at[chosen].frame == presents) {
                mk.outlines = nr::control_ui::spatial_rects(spatial_at[chosen].layout, mk.centre, mk.work);
            }
        }
        if (mk.any()) nr::control_ui::draw_inspect_marks(mk);
    }
    nr::pe::watchdog::Phase phase("ReShade overlay (OSD)");
    page_window();   // tests (NR_ADDON_PAGE_SHOTS)
    // [Network] OSD, as NR Control's (nr_control_pages.hpp draw_osd_lines): after a network switch (hotkey, menu or
    // ini) the build's progress, then the running network(s) for 3 s (switch, the default); always (always); always with
    // each layer's GPU time (cost); nothing (off). A layer that only started or went is no switch.
    nr::control_ui::osd_height(0) = 0.f;   // (the Preprocess notice sits above the network OSD only while that shows)
    if (session && config.network.osd != 0) {
        static uint32_t seen_want = ~0u, seen_running = ~0u;
        static std::chrono::steady_clock::time_point show_until{};
        fill_view();
        const auto now = std::chrono::steady_clock::now();
        uint32_t running = 0;   // the layers' running networks as one number, 4 bits a layer by row (0: none yet)
        for (uint32_t i = 0; i < nr::control::kMaxLayers; ++i) {
            const auto& r = view.layers[i];
            if (r.number && r.net < nr::control::kNoNet) running |= (r.net + 1u) << (4 * i);
        }
        if (running && (view.net_want != seen_want || running != seen_running)) {
            bool switched = false;
            for (int i = 0; i < 8 && seen_running != ~0u; ++i) {
                const uint32_t x = (seen_running >> (4 * i)) & 15u, y = (running >> (4 * i)) & 15u;
                switched |= x && y && x != y;
            }
            if (seen_want != ~0u && seen_running != ~0u && (view.net_want != seen_want || switched))
                show_until = now + std::chrono::seconds(3);
            seen_want = view.net_want;
            seen_running = running;
        }
        // a build shows its bar from the first one on (the game's first start: no network has run yet)
        if (nr::control_ui::osd_switching(&view) || (running && (now < show_until || config.network.osd >= 2))) {
            nr::control_ui::osd_window("##nr-osd", 0, [&] { nr::control_ui::draw_osd_lines(&view, config.network.osd); });
        }
    }
    if (prep_switch.since_switch() > 2.0) return;
    nr::control_ui::osd_window("##nr-preprocess", 1, [] { ImGui::Text(tr("NR Preprocess: %s"), prep_switch.on() ? "ON" : "OFF"); });
}

void on_render_technique(effect_runtime* rt, effect_technique t, command_list* cl,
                         resource_view rtv, resource_view /*rtv_srgb*/) {
    nr::pe::watchdog::Phase phase("ReShade technique DLSS5_Feed (NR)");
    std::lock_guard<std::mutex> guard(lock);
    const nr::Controls& controls = settings();
    // With the RenoDX-style option NR's switch is [RenoDX] NeuralUplift ([DlssNr]'s does not apply).
    if (!controls.enabled && !renodx_on && !layered) {
        view.nr_on = 0;
        view_layers({1});
        note_layer(1, true, 3, "[DlssNr] Enabled is off", 0, 0, 0, config.white_point);
        return;
    }
    if (!bound) { bound = rt; resolve(rt); }
    if (rt != bound) return;
    if (technique.handle == 0) {
        // Re-ask once in a while: the effect may have been added after the
        // runtime initialised without a reload event we saw.
        static unsigned since = 0;
        if (++since % 300 == 0) resolve(rt);
        return;
    }
    if (t.handle != technique.handle) {
        // HUD FIX's capture: an effect before DLSS5_Feed changes the frame after the copy (the two are no longer of
        // one stage); the motion-vector providers write their own textures only
        if (cap.armed.load(std::memory_order_relaxed) && cap.earlier_effect.empty() && cap.fed_at != presents) {
            char fx[256] = {};
            size_t n = sizeof fx;
            rt->get_technique_effect_name(t, fx, &n);
            static const char* const providers[] = {"vort_motion", "lumenite_kernel", "lumenite_quantmotion", "martysmods_launchpad",
                                                    "quint_motionvectors", "dh_uber_motion", "reshademotionestimation",
                                                    "dlss5_"};
            bool provider = false;
            for (const char* pv : providers) {
                if (_strnicmp(fx, pv, std::strlen(pv)) == 0) { provider = true; break; }
            }
            if (!provider) cap.earlier_effect = fx;
        }
        return;
    }
    {
        nr::pe::watchdog::Phase probe("motion-vector data check");
        motion_probe(rt, cl, rtv);
    }
    feed(rt, cl, rtv);
    frame_fed = true;
}

}  // namespace

// ReShade calls this before its FreeLibrary of the add-on (addon_manager.cpp unload_addons), outside the loader lock:
// the stall watcher, which holds this module while it runs, ends here, so the FreeLibrary unloads it as before (and
// DLL_PROCESS_DETACH takes the vulkan-1 hooks with it, DIRT 5).
namespace ffxp { void uninstall(); }

extern "C" __declspec(dllexport) void AddonUninit(HMODULE, HMODULE) {
    // (ffxp's DLL notification, Even frame pacing's and Anti-Latency's threads end here, outside the loader lock)
    ffxp::uninstall();
    pace::shutdown();
    al::shutdown();
    nr::pe::watchdog::stop_and_wait();
}

// ---- FidelityFX frame generation's frame pacing while frame reuse runs (nr_ffx_pacing.hpp) ----------------------------------
// The game's FSR frame generation through the FidelityFX API: its swap chain contexts (ffxCreateContext), their owners' tuning
// (ffxConfigure), their end (ffxDestroyContext) - each copy of the libraries hooked when loaded. Set / given back after the
// game's configure calls (its thread, every frame while frame generation is on; outside the library).
namespace ffxp {
namespace fp = nr::pe::ffx_pacing;
constexpr int kSlots = 4;
using Create = int32_t (*)(void**, fp::Header*, const void*);
using Destroy = int32_t (*)(void**, const void*);
Create real_create[kSlots]{};
fp::Configure real_configure[kSlots]{};
Destroy real_destroy[kSlots]{};
template <int S> int32_t create(void** ctx, fp::Header* desc, const void* alloc) {
    const int32_t rc = real_create[S](ctx, desc, alloc);
    if (rc == 0 && ctx && *ctx)
        for (fp::Header* h = desc; h; h = h->next)
            if (fp::swapchain_desc(h->type)) { fp::note_swapchain(*ctx, real_configure[S]); break; }
    return rc;
}
template <int S> int32_t configure(void* ctx, const fp::Header* desc) {
    fp::KeyValue kv{};
    fp::Tuning t{};
    if (ctx && fp::on_configure(*static_cast<void**>(ctx), desc, real_configure[S], kv, t)) return fp::forward(real_configure[S], ctx, kv);
    const int32_t rc = real_configure[S](ctx, desc);
    if (!fp::t_own) fp::update(nr::frame_reuse::ran_lately() && pace::holding());
    return rc;
}
template <int S> int32_t destroy(void** ctx, const void* alloc) {
    if (ctx && *ctx) fp::forget(*ctx);
    return real_destroy[S](ctx, alloc);
}
std::mutex hook_m;
std::set<HMODULE> hooked;
int used = 0;
std::atomic<PVOID> cookie{nullptr};
void hook(HMODULE mod) {
    if (!mod) return;
    wchar_t path[MAX_PATH] = {};
    if (!GetModuleFileNameW(mod, path, MAX_PATH)) return;
    const wchar_t* base = std::wcsrchr(path, L'\\');
    base = base ? base + 1 : path;
    if (_wcsicmp(base, L"amd_fidelityfx_dx12.dll") != 0 && _wcsicmp(base, L"amd_fidelityfx_loader_dx12.dll") != 0 &&
        _wcsicmp(base, L"amd_fidelityfx_framegeneration_dx12.dll") != 0) return;
    std::lock_guard<std::mutex> g(hook_m);
    if (!hooked.insert(mod).second || used >= kSlots || !minhook_start()) return;
    const int s = used++;
    static void* const cr[kSlots] = {reinterpret_cast<void*>(&create<0>), reinterpret_cast<void*>(&create<1>),
                                     reinterpret_cast<void*>(&create<2>), reinterpret_cast<void*>(&create<3>)};
    static void* const cf[kSlots] = {reinterpret_cast<void*>(&configure<0>), reinterpret_cast<void*>(&configure<1>),
                                     reinterpret_cast<void*>(&configure<2>), reinterpret_cast<void*>(&configure<3>)};
    static void* const ds[kSlots] = {reinterpret_cast<void*>(&destroy<0>), reinterpret_cast<void*>(&destroy<1>),
                                     reinterpret_cast<void*>(&destroy<2>), reinterpret_cast<void*>(&destroy<3>)};
    const auto one = [&](const char* fn, void* detour, void** real) {
        void* const f = reinterpret_cast<void*>(GetProcAddress(mod, fn));
        if (!f) return false;
        MH_STATUS st = MH_CreateHook(f, detour, real);
        if (st == MH_OK) st = MH_EnableHook(f);
        return st == MH_OK;
    };
    // (configure first: a context made is noted with it)
    const bool ok = one("ffxConfigure", cf[s], reinterpret_cast<void**>(&real_configure[s])) &&
                    one("ffxDestroyContext", ds[s], reinterpret_cast<void**>(&real_destroy[s])) &&
                    one("ffxCreateContext", cr[s], reinterpret_cast<void**>(&real_create[s]));
    char name[3 * MAX_PATH] = {};
    WideCharToMultiByte(CP_UTF8, 0, path, -1, name, int(sizeof name), nullptr, nullptr);
    nr::pe::log("[nr] FidelityFX frame generation: %s %s", name, ok ? "followed (its frame pacing while frame reuse runs)" : "not followed");
}
struct LdrUnicode { USHORT length, maximum; PWSTR buffer; };
struct LdrLoaded { ULONG flags; const LdrUnicode* full_name; const LdrUnicode* base_name; PVOID base; ULONG size; };
VOID NTAPI loaded(ULONG reason, const LdrLoaded* data, PVOID) {
    if (reason == 1 && data && data->base) hook(static_cast<HMODULE>(data->base));   // LDR_DLL_NOTIFICATION_REASON_LOADED
}
void install() {
    fp::no_wait = true;   // (NR inside FidelityFX's presents: its wait set aside, not narrowed - nr_ffx_pacing.hpp)
    for (const wchar_t* n : {L"amd_fidelityfx_dx12.dll", L"amd_fidelityfx_loader_dx12.dll", L"amd_fidelityfx_framegeneration_dx12.dll"})
        hook(GetModuleHandleW(n));
    using Register = LONG(NTAPI*)(ULONG, VOID(NTAPI*)(ULONG, const LdrLoaded*, PVOID), PVOID, PVOID*);
    const auto reg = reinterpret_cast<Register>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"),
                                                                                       "LdrRegisterDllNotification")));
    PVOID c = nullptr;
    if (reg && reg(0, &loaded, nullptr, &c) == 0) cookie.store(c, std::memory_order_release);
}
void uninstall() {   // (before MinHook goes: the hooks go with it; also when MinHook was never started)
    const PVOID c = cookie.exchange(nullptr, std::memory_order_acq_rel);
    if (!c) return;
    using Unregister = LONG(NTAPI*)(PVOID);
    const auto unreg = reinterpret_cast<Unregister>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"),
                                                                                           "LdrUnregisterDllNotification")));
    if (unreg) unreg(c);
}
}  // namespace ffxp

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        nr::pe::set_module(module);
        nr::pe::set_hudfix_default(0);   // HUD FIX off by default on the ReShade route
        chain.hud.mode = 0;
        if (!reshade::register_addon(module)) return FALSE;
        previous_filter = SetUnhandledExceptionFilter(&crash_filter);
        nr::pe::install_crash_watch(reshade::internal::get_reshade_module_handle());
        log("[nr] ---------------------------------------------------------------");
        log("[nr] ReShade add-on loaded from %s (build %s)", nr::pe::module_folder(), NR_BUILD_STAMP);
        nr::pe::watchdog::start();
        const std::string folder = nr::pe::module_folder();
        if (!folder.empty()) {
            config_path = nr::u8::ini_file(folder);   // (the game's folder read-only: the one in Documents)
            // (the game's folder read-only: the log's first line says where NR's files are)
            if (bool moved = false; (nr::u8::writable_folder(folder, &moved), moved))
                nr::pe::screenshot::set_folder(nr::u8::wide(nr::u8::writable_folder(folder)) + L"\\NR Screenshots");
            nr::pe::restore_ini(folder);   // a deleted dlssnr-amd.ini: the installed one, before it is read
            config.load(config_path);
            {   // HUD FIX at the start: its capture events only for Auto / Captured (registered below)
                nr::pe::ChainFile start_file;
                nr::pe::ChainConfig start;
                start.hud.mode = 0;
                start_file.poll(config_path, start);
                cap_registered = start.hud.mode == 1 || start.hud.mode == 3;
            }
            nr::pe::apply_debug_env(folder);   // [Debug]: before anything reads the environment
            // ACO Mode: decided before any device of ours (or a game's we add features to) is made.
            nr::pe::configure_network(folder);
            log("[nr] settings file %s: enabled=%d intensity=%.2f history=%.2f", config_path.c_str(),
                int(config.controls.enabled), config.controls.intensity, config.history);
            renodx_on = config.renodx.enabled;
            if (renodx_on) log("[nr] RenoDX-style option on ([RenoDX] Enabled = 1 at start)");
            if (page_test.at == 1) page_test_writes();   // tests: before the first frame
        }
        // ReShade as a Vulkan layer loads add-ons inside its vkCreateInstance
        // hook: vulkan-1.dll is in the process and the game's vkCreateDevice
        // has not happened yet, which is exactly when the device watcher's
        // hooks have to go in. ReShade as dxgi.dll over DXVK/vkd3d-proton finds
        // vulkan-1 loaded as well; the hooks are harmless there, as long as
        // they leave with the add-on (DLL_PROCESS_DETACH below).
        if (GetModuleHandleW(L"vulkan-1.dll")) {
            if (minhook_start()) {
                vk_watch = true;
                log("[nr] vulkan-1.dll is loaded: watching the game's device creation (%s)",
                    nr::pe::vkdevice::install() ? "hooks installed" : "hooks FAILED");
                nr::pe::vkdevice::set_device_callback(on_vulkan_device_created);
            }
        }
        ffxp::install();
        reshade::register_event<reshade::addon_event::init_device>(on_init_device);
        reshade::register_event<reshade::addon_event::create_swapchain>(on_create_swapchain);
        reshade::register_event<reshade::addon_event::init_swapchain>(on_init_swapchain);
        reshade::register_event<reshade::addon_event::destroy_swapchain>(on_direct_destroy_swapchain);
        reshade::register_event<reshade::addon_event::init_effect_runtime>(on_init_effect_runtime);
        reshade::register_event<reshade::addon_event::destroy_effect_runtime>(on_destroy_effect_runtime);
        reshade::register_event<reshade::addon_event::reshade_reloaded_effects>(on_reloaded_effects);
        reshade::register_event<reshade::addon_event::reshade_render_technique>(on_render_technique);
        reshade::register_event<reshade::addon_event::reshade_finish_effects>(on_finish_effects);
        reshade::register_event<reshade::addon_event::reshade_present>(on_reshade_present);
        reshade::register_event<reshade::addon_event::finish_present>(on_finish_present);
        reshade::register_event<reshade::addon_event::destroy_device>(on_destroy_device);
        // A destroyed command list: our GPU completion record of it goes (nr::gpu::reset) - always (once a list, not a
        // frame's calls); HUD FIX's state of it too.
        reshade::register_event<reshade::addon_event::destroy_command_list>(on_cap_destroy_list);
        // HUD FIX's capture: the game's writes on its back buffers - only for HUD FIX Auto / Captured at the start
        // (each registered event makes ReShade convert every such call of the game, HUD FIX on or not)
        if (cap_registered) {
            reshade::register_event<reshade::addon_event::barrier>(on_cap_barrier);
            reshade::register_event<reshade::addon_event::bind_pipeline_states>(on_cap_states);
            reshade::register_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(on_cap_bind_targets);
            reshade::register_event<reshade::addon_event::begin_render_pass>(on_cap_begin_pass);
            reshade::register_event<reshade::addon_event::end_render_pass>(on_cap_end_pass);
            reshade::register_event<reshade::addon_event::bind_pipeline>(on_cap_bind_pipeline);
            reshade::register_event<reshade::addon_event::bind_viewports>(on_cap_viewports);
            reshade::register_event<reshade::addon_event::bind_scissor_rects>(on_cap_scissors);
            reshade::register_event<reshade::addon_event::draw>(on_cap_draw);
            reshade::register_event<reshade::addon_event::draw_indexed>(on_cap_draw_indexed);
            reshade::register_event<reshade::addon_event::draw_or_dispatch_indirect>(on_cap_indirect);
            reshade::register_event<reshade::addon_event::clear_render_target_view>(on_cap_clear);
            reshade::register_event<reshade::addon_event::copy_resource>(on_cap_copy_resource);
            reshade::register_event<reshade::addon_event::copy_texture_region>(on_cap_copy_texture);
            reshade::register_event<reshade::addon_event::copy_buffer_to_texture>(on_cap_copy_buffer);
            reshade::register_event<reshade::addon_event::resolve_texture_region>(on_cap_resolve);
            reshade::register_event<reshade::addon_event::update_texture_region>(on_cap_update);
            reshade::register_event<reshade::addon_event::execute_command_list>(on_cap_execute);
            reshade::register_event<reshade::addon_event::execute_secondary_command_list>(on_cap_execute_secondary);
            reshade::register_event<reshade::addon_event::reset_command_list>(on_cap_reset_list);
            reshade::register_event<reshade::addon_event::init_pipeline>(on_cap_init_pipeline);
            reshade::register_event<reshade::addon_event::destroy_pipeline>(on_cap_destroy_pipeline);
            reshade::register_event<reshade::addon_event::destroy_swapchain>(on_cap_destroy_swapchain);
            log("[nr] HUD FIX: Auto / Captured at the start: its capture follows the game's command lists");
        } else {
            log("[nr] HUD FIX off at the start: its capture is not set up (no cost); switching it on needs a game restart on this route");
        }
        reshade::register_overlay(nullptr, draw_overlay);
        reshade::register_event<reshade::addon_event::reshade_overlay>(on_reshade_overlay);
    } else if (reason == DLL_PROCESS_DETACH) {
        // ReShade unloads add-ons when its last device is destroyed, and the
        // game goes on: the vulkan-1 hooks must not outlive this module. At
        // process exit (reserved != null) the other threads are gone and
        // nothing calls into vulkan-1 any more, so it is left alone.
        // At process exit the session is left as it is (its totals logged), not destroyed: the game's other threads
        // are gone, possibly inside vkd3d-proton's / DXVK's locks, and its destructor's GPU waits and queue locks
        // could wait for ever (the game would never end). The process's end frees it.
        if (reserved) {
            if (session) {
                session->log_totals();
                (void)session.release();
            }
            (void)hudfix.stage.release();
            (void)pq.stage.release();
            nr::pe::bridge::Device::abandon_at_exit();
            (void)inspect_fit.stage.release();
        }
        if (!reserved) {
            ffxp::uninstall();
            if (minhook_initialized) {
                unhook_d3dcompile();
                if (vk_watch) nr::pe::vkdevice::uninstall();
                MH_Uninitialize();
                minhook_initialized = false;
                vk_watch = false;
            }
        }
        reshade::unregister_overlay(nullptr, draw_overlay);
        reshade::unregister_event<reshade::addon_event::reshade_overlay>(on_reshade_overlay);
        // First: the filter lives in code that is about to be unmapped.
        SetUnhandledExceptionFilter(previous_filter);
        nr::pe::remove_crash_watch();
        reshade::unregister_event<reshade::addon_event::init_device>(on_init_device);
        reshade::unregister_event<reshade::addon_event::create_swapchain>(on_create_swapchain);
        reshade::unregister_event<reshade::addon_event::init_swapchain>(on_init_swapchain);
        reshade::unregister_event<reshade::addon_event::destroy_swapchain>(on_direct_destroy_swapchain);
        reshade::unregister_event<reshade::addon_event::init_effect_runtime>(on_init_effect_runtime);
        reshade::unregister_event<reshade::addon_event::destroy_effect_runtime>(on_destroy_effect_runtime);
        reshade::unregister_event<reshade::addon_event::reshade_reloaded_effects>(on_reloaded_effects);
        reshade::unregister_event<reshade::addon_event::reshade_render_technique>(on_render_technique);
        reshade::unregister_event<reshade::addon_event::reshade_finish_effects>(on_finish_effects);
        reshade::unregister_event<reshade::addon_event::reshade_present>(on_reshade_present);
        reshade::unregister_event<reshade::addon_event::finish_present>(on_finish_present);
        reshade::unregister_event<reshade::addon_event::destroy_device>(on_destroy_device);
        reshade::unregister_event<reshade::addon_event::barrier>(on_cap_barrier);
        reshade::unregister_event<reshade::addon_event::bind_pipeline_states>(on_cap_states);
        reshade::unregister_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(on_cap_bind_targets);
        reshade::unregister_event<reshade::addon_event::begin_render_pass>(on_cap_begin_pass);
        reshade::unregister_event<reshade::addon_event::end_render_pass>(on_cap_end_pass);
        reshade::unregister_event<reshade::addon_event::bind_pipeline>(on_cap_bind_pipeline);
        reshade::unregister_event<reshade::addon_event::bind_viewports>(on_cap_viewports);
        reshade::unregister_event<reshade::addon_event::bind_scissor_rects>(on_cap_scissors);
        reshade::unregister_event<reshade::addon_event::draw>(on_cap_draw);
        reshade::unregister_event<reshade::addon_event::draw_indexed>(on_cap_draw_indexed);
        reshade::unregister_event<reshade::addon_event::draw_or_dispatch_indirect>(on_cap_indirect);
        reshade::unregister_event<reshade::addon_event::clear_render_target_view>(on_cap_clear);
        reshade::unregister_event<reshade::addon_event::copy_resource>(on_cap_copy_resource);
        reshade::unregister_event<reshade::addon_event::copy_texture_region>(on_cap_copy_texture);
        reshade::unregister_event<reshade::addon_event::copy_buffer_to_texture>(on_cap_copy_buffer);
        reshade::unregister_event<reshade::addon_event::resolve_texture_region>(on_cap_resolve);
        reshade::unregister_event<reshade::addon_event::update_texture_region>(on_cap_update);
        reshade::unregister_event<reshade::addon_event::execute_command_list>(on_cap_execute);
        reshade::unregister_event<reshade::addon_event::execute_secondary_command_list>(on_cap_execute_secondary);
        reshade::unregister_event<reshade::addon_event::reset_command_list>(on_cap_reset_list);
        reshade::unregister_event<reshade::addon_event::destroy_command_list>(on_cap_destroy_list);
        reshade::unregister_event<reshade::addon_event::init_pipeline>(on_cap_init_pipeline);
        reshade::unregister_event<reshade::addon_event::destroy_pipeline>(on_cap_destroy_pipeline);
        reshade::unregister_event<reshade::addon_event::destroy_swapchain>(on_cap_destroy_swapchain);
        reshade::unregister_addon(module);
    }
    return TRUE;
}

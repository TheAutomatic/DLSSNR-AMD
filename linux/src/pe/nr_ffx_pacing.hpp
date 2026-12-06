// FidelityFX frame generation's frame pacing while frame reuse runs (the .asi: nr_asi_main.cpp hk_ffx_create / hk_ffx_destroy,
// nr_asi_hudcap.cpp ffx_configure, the game's Present; the ReShade add-on: its own hooks of the same exports).
//
// FidelityFX's frame generation swap chain (amd_fidelityfx_framegeneration_dx12.dll: a game's FSR 3.1 / 4 frame generation
// through the FidelityFX API, OptiScaler's FSR frame generation) shows a frame's real image a wait after its generated one -
// half its moving average of the frame time, less its variance factor x the frame times' spread, less a safety margin - and
// the game's Present returns only when the frame before's real image is shown. Frame reuse makes the frames' cost alternate
// (unsplit: the network whole on one frame; Bidirectional split: the halves and the rebuilt frames): after a light frame the
// GPU waited idle for that wait, down-clocked, the frames got longer and the average with them - every frame ~60 ms where NR
// on every frame takes 35 (measured: Unidirectional / Bidirectional unsplit 63, Bidirectional split 46; GPU busy 60 % at
// ~1.2 GHz). Its variance factor at 1.0 (FidelityFX's range 0..1, default 0.1) takes the wait down by the spread: 22.9 / 22.6
// ms, GPU busy 98 % (0.3, AMD's "Tuning Set B" and OptiScaler's default, left it locked). So while a frame reuse
// layer runs (nr::frame_reuse::ran_lately) and Even frame pacing holds the game's presents (the .asi's / the add-on's
// pace::holding), each FidelityFX frame generation swap chain seen gets variance factor 1.0, the rest of its tuning its
// owner's - NR's hold evens the presents in place of FidelityFX's wait; without it (split modes, Even frame pacing off,
// native Windows Direct3D games) FidelityFX presented the generated and the real image together (Bidirectional
// split: 0.3 ms apart, judder 1.90 -> 10.31 ms), so there nothing is changed. Otherwise its owner's tuning again (what the game or OptiScaler set,
// recorded at its call; FidelityFX's defaults if it set none). Without frame reuse nothing is called
// (with frame reuse off everything stays as it was). FidelityFX's frame generation compiled into a game or a mod (FSR 3.0 linked,
// Nukem's dlssg-to-fsr3) has no such call: Nukem's - FidelityFX SDK 1.1's swap chain - did not lock.
// The ReShade add-on: ReShade sits under FidelityFX's swap chain, so NR runs inside FidelityFX's own presents (the generated and
// the real image), the game's frames stay even and their spread ~0 - the variance factor takes nothing off the wait (measured,
// Bidirectional unsplit 2 passes: 72.9 ms, GPU busy 74 %, as 79.3 with FidelityFX's defaults; NR on every frame 59.9). Its
// wait is set aside there by a safety margin past any wait it makes (its frame time average restarts over 0.1 s: the wait is at
// most 50 ms) - 35.5 ms, GPU busy 98 % - under the same rule: frame reuse running and Even frame pacing holding the presents.
#pragma once
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include "nr_pe_log.hpp"

namespace nr::pe::ffx_pacing {

struct Header { uint64_t type; Header* next; };   // ffxConfigureDescHeader / ffxCreateContextDescHeader
// FfxApiSwapchainFramePacingTuning (ffx_framegeneration_api_types.h, FidelityFX SDK, MIT)
struct Tuning { float safety_ms; float variance; bool hybrid_spin; uint32_t spin_time; bool wait_object; };
// ffxConfigureDescFrameGenerationSwapChainKeyValueDX12 (ffx_api_framegeneration_dx12.h)
struct KeyValue { Header header; uint64_t key; uint64_t u64; void* ptr; };
constexpr uint64_t kKeyValueDx12 = 0x00030008u;   // FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_KEYVALUE_DX12
constexpr uint64_t kKeyPacing = 2;                // FFX_API_CONFIGURE_FG_SWAPCHAIN_KEY_FRAMEPACINGTUNING
constexpr Tuning kDefault{0.1f, 0.1f, false, 2u, false};   // FidelityFX's own
constexpr float kVariance = 1.0f;
constexpr float kNoWaitMs = 1000.0f;            // (the add-on) a safety margin past any wait FidelityFX makes
inline std::atomic<bool> no_wait{false};        // set by the add-on before it follows any context: its kind, else the variance
// the owner's tuning with ours
inline Tuning ours(const Tuning& own) {
    Tuning t = own;
    if (no_wait.load(std::memory_order_relaxed)) t.safety_ms = kNoWaitMs; else t.variance = kVariance;
    return t;
}
// FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WRAP_DX12 / _NEW_DX12 / _FOR_HWND_DX12
inline bool swapchain_desc(uint64_t type) { return type == 0x00030001u || type == 0x00030005u || type == 0x00030006u; }
using Configure = int32_t (*)(void* context, const Header* desc);   // ffxConfigure(ffxContext*, const ffxConfigureDescHeader*)

struct Ctx {
    Configure configure = nullptr;   // the library's ffxConfigure (past this module's hook)
    Tuning own = kDefault;           // its owner's tuning (the game's, OptiScaler's)
    bool own_set = false;
    bool ours = false;               // the variance factor ours now
};
struct State {
    std::mutex m;
    std::unordered_map<void*, Ctx> ctxs;   // swap chain contexts by handle
    std::atomic<bool> any{false};
};
inline State& state() { static State s; return s; }
inline thread_local bool t_own = false;   // a configure call of ours (or one going on with ours): not the owner's

// A frame generation swap chain context made (ffxCreateContext with a swap chain description; anyone's)
inline void note_swapchain(void* handle, Configure configure) {
    if (!handle || !configure) return;
    State& s = state();
    std::lock_guard<std::mutex> g(s.m);
    Ctx& c = s.ctxs[handle];
    if (!c.configure) c.configure = configure;
    s.any = true;
}
// Its ffxDestroyContext (before the library's: never a call of ours on a context going away)
inline void forget(void* handle) {
    State& s = state();
    if (!handle || !s.any.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> g(s.m);
    s.ctxs.erase(handle);
}
// Someone's ffxConfigure. A swap chain key-value call names a swap chain context (recorded); its frame pacing tuning is its
// owner's (recorded). True: the call goes on as `kv` - the owner's tuning with our variance factor (frame reuse running).
inline bool on_configure(void* handle, const Header* desc, Configure configure, KeyValue& kv, Tuning& t) {
    if (t_own || !handle || !desc || desc->type != kKeyValueDx12) return false;
    const KeyValue* in = reinterpret_cast<const KeyValue*>(desc);
    State& s = state();
    std::lock_guard<std::mutex> g(s.m);
    Ctx& c = s.ctxs[handle];
    if (!c.configure) c.configure = configure;
    s.any = true;
    if (in->key != kKeyPacing || !in->ptr) return false;
    c.own = *static_cast<const Tuning*>(in->ptr);
    c.own_set = true;
    nr::pe::log("[nr] FidelityFX frame generation %p: its frame pacing set by its owner (safety margin %.2f ms, variance factor %.2f)%s",
        handle, double(c.own.safety_ms), double(c.own.variance), !c.ours ? "" : no_wait.load(std::memory_order_relaxed)
            ? " - frame reuse runs: no wait of its own kept" : " - frame reuse runs: variance factor 1.00 kept");
    if (!c.ours) return false;
    kv = *in;
    t = ours(c.own);
    kv.ptr = &t;
    return true;
}
// The owner's call going on with ours (on_configure true)
inline int32_t forward(Configure configure, void* context, KeyValue& kv) {
    t_own = true;
    const int32_t rc = configure(context, &kv.header);
    t_own = false;
    return rc;
}
// On the game's thread, outside the library (the .asi: the game's Present; the add-on: after the game's configure call):
// frame reuse running -> our variance factor on every swap chain context known, else its owner's tuning where ours is on.
// Under the lock: a context's ffxDestroyContext waits for a call of ours on it.
inline void update(bool reuse) {
    State& s = state();
    if (!s.any.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> g(s.m);
    for (auto& [handle, c] : s.ctxs) {
        if (c.ours == reuse || !c.configure) continue;
        Tuning t = reuse ? ours(c.own) : c.own;
        KeyValue kv{};
        kv.header.type = kKeyValueDx12;
        kv.key = kKeyPacing;
        kv.ptr = &t;
        void* h = handle;
        t_own = true;
        const int32_t rc = c.configure(&h, &kv.header);
        t_own = false;
        c.ours = reuse;
        if (no_wait.load(std::memory_order_relaxed)) {
            if (reuse)
                nr::pe::log("[nr] FidelityFX frame generation %p: no frame pacing wait of its own while frame reuse runs (safety margin "
                    "%.0f ms, its own %.2f%s): NR runs inside its presents, Even frame pacing evens them - %d", handle, double(kNoWaitMs),
                    double(c.own.safety_ms), c.own_set ? "" : ", FidelityFX's default", int(rc));
            else
                nr::pe::log("[nr] FidelityFX frame generation %p: frame pacing its own again (safety margin %.2f ms%s): frame reuse not "
                    "running - %d", handle, double(c.own.safety_ms), c.own_set ? "" : ", FidelityFX's default", int(rc));
        } else if (reuse)
            nr::pe::log("[nr] FidelityFX frame generation %p: frame pacing variance factor 1.00 while frame reuse runs (its own %.2f%s): "
                "its wait between the generated and the real image follows the frames' alternating cost - %d", handle,
                double(c.own.variance), c.own_set ? "" : ", FidelityFX's default", int(rc));
        else
            nr::pe::log("[nr] FidelityFX frame generation %p: frame pacing its own again (variance factor %.2f%s): frame reuse not running - %d",
                handle, double(c.own.variance), c.own_set ? "" : ", FidelityFX's default", int(rc));
    }
}

}  // namespace nr::pe::ffx_pacing

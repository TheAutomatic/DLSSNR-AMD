// Anti-Latency, Even frame pacing and the game's frame latency object (the .asi's DXGI Present and the ReShade add-on's
// finish_present).
//
// A game whose swap chain has DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT waits on that object at its frame's start
// - after Anti-Latency's limiter let it go - until fewer than its maximum frame latency (1 unless it sets more) of its
// frames are still out (vkd3d-proton: presented, after the present held by Even frame pacing; DXVK: presented). Its clock
// then moves by its frame before's time, not by the limiter's even period: uneven wherever the frames' cost is uneven
// (unsplit frame reuse: the frame running the network and the light ones) while Even frame pacing shows them evenly - the
// motion steps by uneven amounts at an even rate (measured: judder 16 / 17 ms at latency 1 - Unidirectional / Bidirectional
// unsplit; 0.05 ms at 2 or 3). With Anti-Latency on, the limiter keeps the GPU's queue short; the object's limit is raised
// past what the limiter lets out: the frames a frame start can find still out (the longest start -> done / the limiter's
// period) + 1, never below the game's own, at most 16 (DXGI's limit). With Anti-Latency off and Even frame pacing on, the
// hold keeps a present back one game frame at most - the frame the game's latency would otherwise wait for: its own + 1
// (measured: at its own 1 the game started each frame after the held present, the hold's grid followed its slower
// frames - presents 13 / 32 ms apart, 48 -> 42.6 fps, start -> screen 77 ms). With both off the game's own value again.
// DXGI (vkd3d-proton and DXVK the same) adds the difference to the object's count when the latency goes up and leaves the
// count when it goes down: the count we added is taken back by waits of ours that never block, at the game's next
// presents. A latency the game sets itself meanwhile is its own: nothing of ours is taken back after it (the game may take
// its own share back itself - the count must never end below the game's).
#pragma once
#include <windows.h>
#include <dxgi1_6.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <deque>
#include <mutex>
#include <vector>
#include <unordered_map>
#include "nr_pe_log.hpp"

namespace nr::pe::frame_latency {

struct Chain {
    bool waitable = false;   // the swap chain has the frame latency object
    UINT game = 0;           // the game's maximum frame latency
    UINT seen = 0;           // the swap chain's value as we left it (ours, or the game's)
    UINT count = 0;          // the object's count as we know it: the game's value + what we added
    UINT ours = 0;           // the part of it we added and take back
    HANDLE h = nullptr;      // our own handle of the object (the waits that take ours back)
};
struct State {
    std::mutex m;
    std::unordered_map<const void*, Chain> chains;   // the game's swap chains seen at a present with Anti-Latency on
    std::atomic<bool> any{false};
};

// The longest start -> done of the recent 16 frames (ms; 0 until there are 16), a stall's not counted - more than 2 x the
// 16's median + 5 ms (a network build, a hitch: the pacer's rule), judged against the whole window at every read (measured:
// a network build's 200-224 ms among the first frames set the latency to 10..16 for the run - earlier forms failed: one judged a
// frame only once 8 were in, one fed the pacer's own D, which counts the first frames)
struct Lateness {
    std::deque<double> h;
    double add(double late) {
        h.push_back(late); while (h.size() > 16) h.pop_front();
        if (h.size() < 16) return 0.0;
        std::vector<double> x(h.begin(), h.end());
        std::nth_element(x.begin(), x.begin() + long(x.size() / 2), x.end());
        const double lim = 2.0 * x[x.size() / 2] + 5.0;
        double m = 0.0;
        for (double v : h) if (v <= lim) m = std::max(m, v);
        return m;
    }
};

// A swap chain made (or a proxy adopted) at an address seen before: a new object - nothing of the old one's kept
inline void forget(State& st, const void* sc) {
    if (!st.any.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> g(st.m);
    const auto it = st.chains.find(sc);
    if (it == st.chains.end()) return;
    if (it->second.h) CloseHandle(it->second.h);
    st.chains.erase(it);
}

// At the game's present, after the limiter. al: Anti-Latency on; hold: Even frame pacing holds the presents; late: the
// longest start -> done of the recent frames and T the limiter's period (ms; 0 while not measured)
inline void at_present(State& st, IDXGISwapChain* sc, bool al, bool hold, double late, double T) {
    if (!sc || (!al && !hold && !st.any.load(std::memory_order_relaxed))) return;
    std::lock_guard<std::mutex> g(st.m);
    auto it = st.chains.find(sc);
    if (it == st.chains.end()) {
        if (!al && !hold) return;
        Chain c;
        DXGI_SWAP_CHAIN_DESC d{};
        IDXGISwapChain2* s2 = nullptr;
        const bool flag = SUCCEEDED(sc->GetDesc(&d)) && (d.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT);
        if (flag && SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&s2))) && s2) {
            UINT v = 0;
            if (SUCCEEDED(s2->GetMaximumFrameLatency(&v)) && v > 0) { c.waitable = true; c.game = c.seen = c.count = v; }
            s2->Release();
        }
        if (c.waitable)
            nr::pe::log("[nr] Anti-Latency / even frame pacing: the game's swap chain %p has a frame latency object (maximum frame latency %u)",
                static_cast<void*>(sc), c.game);
        else
            nr::pe::log("[nr] Anti-Latency / even frame pacing: the game's swap chain %p has no frame latency object%s", static_cast<void*>(sc),
                flag ? " (its maximum frame latency not readable)" : "");
        it = st.chains.emplace(sc, c).first;
        st.any = true;
    }
    Chain& c = it->second;
    if (!c.waitable || (!al && !hold && c.ours == 0 && c.seen == c.game)) return;
    IDXGISwapChain2* s2 = nullptr;
    if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&s2))) || !s2) return;
    UINT v = 0;
    if (SUCCEEDED(s2->GetMaximumFrameLatency(&v)) && v > 0 && v != c.seen) {   // the game set its own
        if (v > c.seen) c.count += v - c.seen;
        c.game = c.seen = v;
        if (c.ours) nr::pe::log("[nr] Anti-Latency / even frame pacing: the game set its maximum frame latency to %u: the %u frames added stay",
                        v, c.ours);
        else nr::pe::log("[nr] Anti-Latency / even frame pacing: the game set its maximum frame latency to %u", v);
        c.ours = 0;
    }
    // the count wanted: Anti-Latency's frames out + 1 (never lowered while it is on), the hold's one frame, or the game's own
    UINT need = c.game;
    if (al) {
        need = 2;
        if (late > 0.0 && T > 0.0) need = UINT(std::min(15.0, std::ceil(late / T))) + 1;
        need = std::min(16u, std::max(need, c.game));
    } else if (hold) need = std::min(16u, c.game + 1);
    if (need > c.count) {
        const UINT to = std::min(16u, c.seen + (need - c.count));
        if (to > c.seen && SUCCEEDED(s2->SetMaximumFrameLatency(to))) {
            c.ours += to - c.seen; c.count += to - c.seen; c.seen = to;
            if (!c.h) c.h = s2->GetFrameLatencyWaitableObject();
            if (al) nr::pe::log("[nr] Anti-Latency: the game's maximum frame latency raised to %u (its own %u; frames %.2f ms "
                        "late, period %.2f ms)", to, c.game, late, T);
            else nr::pe::log("[nr] Even frame pacing: the game's maximum frame latency raised to %u (its own %u + the held "
                        "frame)", to, c.game);
        }
    } else if (!al && c.ours > 0 && c.count > need) {
        if (c.seen != need && SUCCEEDED(s2->SetMaximumFrameLatency(need))) c.seen = need;
        // one of ours a present, waited for up to 100 ms (on the game's thread, in its Present): a game running ahead takes
        // every count as it comes back, so waits that never block find none (measured: the 15 added stayed after
        // Anti-Latency went off, start -> screen 38 -> 90 ms); then any more already free
        if (c.h && WaitForSingleObject(c.h, 100) == WAIT_OBJECT_0) { --c.ours; --c.count; }
        while (c.ours > 0 && c.count > need && c.h && WaitForSingleObject(c.h, 0) == WAIT_OBJECT_0) { --c.ours; --c.count; }
        if (c.ours == 0 || c.count <= need) {
            if (c.ours == 0 && c.h) { CloseHandle(c.h); c.h = nullptr; }
            if (hold) nr::pe::log("[nr] Anti-Latency off: the game's maximum frame latency %u (its own %u + the frame Even "
                          "frame pacing holds)", c.seen, c.game);
            else nr::pe::log("[nr] Anti-Latency / even frame pacing off: the game's maximum frame latency %u again", c.game);
        }
    }
    s2->Release();
}

}  // namespace nr::pe::frame_latency

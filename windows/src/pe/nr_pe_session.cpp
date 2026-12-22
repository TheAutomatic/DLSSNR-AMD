#include "nr_frame_pair.hpp"
#include "nr_frame_chain.hpp"
#include "nr_path_win.hpp"
#include "nr_pe_session.hpp"
#include "nr_pe_bridge.hpp"
#include "nr_pe_d3d12split.hpp"
#include "nr_pe_events.hpp"
#include "nr_pe_stats.hpp"
#include "nr_gpu_completion.hpp"
#include "nrvk.hpp"   // nrvk::blit, compute_only_recording
#include "nr_wilsjo2.hpp"
#include "nr_wilsjo2_flow.hpp"
#include "nr_frame_reuse.hpp"
#include "nr_frame_reuse_policy.hpp"
#include "nr_vram_tag.hpp"
#include "nr_vram_ledger.hpp"
#include "nr_ini_network.hpp"
#include "nr_pe_config.hpp"   // NetworkSwitch
#include "nr_pe_log.hpp"
#include "nr_pe_vkdevice.hpp"
#include "nr_pipeline_binary.hpp"
#include "nr_log.hpp"
#include "nr_screenshot.hpp"
#include "nr_test_fault.hpp"
#include <windows.h>
#include <psapi.h>   // K32GetProcessMemoryInfo (kernel32: nothing more to link)
#include <d3d10.h>
#include <d3d11_4.h>
#include <dxgi.h>
#include "nr_pe_watchdog.hpp"
#include "nr_pe_vkdevice.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <set>
#include <new>
#include <string>
#include <thread>
#include <type_traits>
#include <list>
#include <vector>

namespace nr::pe {

// The .asi's D3D12 passthrough is on for this process (set_d3d12_native): what can run is then not decided by
// the bridge's Vulkan device alone. Turned off again when its canary does not hit (the bridge runs every frame): each
// session then checks what can run once more (g_native_epoch).
std::atomic<bool> g_d3d12_native{false};
std::atomic<int> g_d3d12_native_arch{int(nr::arch::GpuArch::unknown)};   // the passthrough's GPU while it is on
std::atomic<uint32_t> g_native_epoch{0};
void set_d3d12_native(bool on, nr::arch::GpuArch arch) {
    // on only for an architecture NR has a network for (the passthrough decides by it, nr_d3d12_passthrough.cpp)
    if (on && !nr::arch::has_network(arch)) on = false;
    const int want = on ? int(arch) : int(nr::arch::GpuArch::unknown);
    const int prev_arch = g_d3d12_native_arch.exchange(want);
    const bool prev_on = g_d3d12_native.exchange(on);
    if (prev_on != on || prev_arch != want) ++g_native_epoch;
}
namespace {
// Session::note_frame_generation / note_hud_fix / frames_delayed (NRFrameReuse's even frames at the Present)
std::atomic<const char*> g_fg_reason{frame_reuse::fg_unsynced};

// Frame reuse's network in parts (nr_frame_reuse.hpp Stage::Split): cut k - in the steps of every pass together - ends the
// part before it, the steps from it on go into cb[k] (the two-sided stage: one cut at its share; the unidirectional stage:
// N - 1 cuts at k / N). `pass` records one pass [lo, lo + steps): `cur` moves into the part of every cut at or before lo; a
// pass with cuts inside is recorded split (the runtime's NetworkSplit chain), `cur` is then the last part's recording.
struct ReuseCuts {
    VkCommandBuffer cb[8]{}; uint32_t at[8]{}; uint32_t n = 0, next = 0;
    void make(const frame_reuse::Stage::Split& s, uint32_t total) {
        n = next = 0;
        if (!s.tail) return;
        cb[n] = s.tail; at[n] = uint32_t(std::lround(double(s.cuts ? s.cuts[0] : s.share) * total)); ++n;
        for (uint32_t r = 0; r < s.rest_count && n < 8; ++r, ++n) {   // (the stage's balanced cuts where it has them)
            cb[n] = s.rest[r]; at[n] = uint32_t(std::lround((s.cuts ? double(s.cuts[r + 1]) : double(s.share) * double(r + 2)) * total));
        }
    }
    template <class Plain, class Split> void pass(uint32_t lo, uint32_t steps, VkCommandBuffer& cur, Plain plain, Split split) {
        while (next < n && at[next] <= lo) cur = cb[next++];
        NetworkSplit chain[8]; uint32_t m = 0;
        while (next < n && at[next] < lo + steps) {
            chain[m] = NetworkSplit{cb[next], at[next] - lo, 0};
            if (m) chain[m - 1].next = &chain[m];
            ++m; ++next;
        }
        if (m) { split(cur, chain[0]); cur = chain[m - 1].second; } else plain(cur);
    }
};
std::atomic<int> g_frame_generation{0};
std::atomic<bool> g_hud_fix{false};
std::atomic<int64_t> g_frames_delayed_ms{0};   // when a Present's NRFrameReuse last ran even (steady clock, ms; 0 not)
std::atomic<int> g_next_frames_delay{0};
std::atomic<int> g_frames_delay{0};            // ... and by how many frames its pictures came late then (1, or 2 two-sided)

using nr::pe::log;

// `f` at the end of the scope unless disarmed: a command buffer of ours recorded and then not submitted (any early
// return, or a failed submit) has its timing discarded (Session::Impl::discard_timing).
template <class F> struct OnExit {
    F f;
    bool armed = true;
    ~OnExit() { if (armed) f(); }
};
template <class F> OnExit<F> on_exit(F f) { return OnExit<F>{std::move(f)}; }

// What the process has left of its own address space.
//
// This exists because of one log line: `neural rendering unavailable:
// std::bad_alloc`, from a 32-bit game at 4K with 11979 MB of VRAM free, 482 ms
// into a build - and nothing else. A `std::bad_alloc` is `operator new`
// refusing, which in a 32-bit process almost always means the 2 GB of virtual
// address space is gone, not that the machine is out of memory; a Vulkan
// failure would have come back through NRVK_CHECK with a VkResult instead. The
// two numbers that tell those apart are the total free and the **largest
// contiguous free block** - a 300 MB request fails against 900 MB of free space
// scattered in 60 MB pieces, and only the second number shows it.
//
// A 64-bit process has terabytes and this reads as such; the walk costs one
// VirtualQuery per region either way, and it is only ever called on a failure.
std::string address_space_report() {
    MEMORY_BASIC_INFORMATION region{};
    unsigned long long free_total = 0, largest = 0;
    void* largest_base = nullptr;
    auto* address = static_cast<unsigned char*>(nullptr);
    while (VirtualQuery(address, &region, sizeof region) == sizeof region) {
        if (region.State == MEM_FREE) {
            free_total += region.RegionSize;
            if (region.RegionSize > largest) { largest = region.RegionSize; largest_base = region.BaseAddress; }
        }
        auto* next = static_cast<unsigned char*>(region.BaseAddress) + region.RegionSize;
        if (next <= address) break;   // no progress, or the pointer wrapped
        address = next;
    }
    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof memory;
    GlobalMemoryStatusEx(&memory);
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const auto* exe = reinterpret_cast<const unsigned char*>(GetModuleHandleW(nullptr));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(exe);
    const auto* pe = reinterpret_cast<const IMAGE_NT_HEADERS*>(exe + dos->e_lfanew);
    char text[256];
    std::snprintf(text, sizeof text,
                  "address space: %.0f MB free in this process, largest contiguous block %.0f MB at %p "
                  "(of %.0f MB total, user VA to %p = LargeAddressAware %d); %.0f MB of RAM free",
                  double(free_total) / (1 << 20), double(largest) / (1 << 20), largest_base,
                  double(memory.ullTotalVirtual) / (1 << 20),
                  si.lpMaximumApplicationAddress,
                  int((pe->FileHeader.Characteristics & IMAGE_FILE_LARGE_ADDRESS_AWARE) != 0),
                  double(memory.ullAvailPhys) / (1 << 20));
    return text;
}

// The machine's memory in one line for the log: system commit (RAM + page file) free and its present limit, this
// process's own commit, physical RAM free. Logged at each phase of a build and every 10 s (the Windows driver charges
// video memory to commit as well: where a game runs short is in this line).
std::string memory_report() {
    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof memory;
    GlobalMemoryStatusEx(&memory);
    PROCESS_MEMORY_COUNTERS_EX own{};
    own.cb = sizeof own;
    const bool have_own = K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&own),
                                                  sizeof own) != 0;
    char text[256];
    std::snprintf(text, sizeof text, "commit %.0f MB free of %.0f MB, this process %s MB; RAM %.0f MB free of %.0f MB",
                  double(memory.ullAvailPageFile) / (1 << 20), double(memory.ullTotalPageFile) / (1 << 20),
                  have_own ? std::to_string(uint64_t(own.PrivateUsage >> 20)).c_str() : "?",
                  double(memory.ullAvailPhys) / (1 << 20), double(memory.ullTotalPhys) / (1 << 20));
    return text;
}

// What the card and the machine have left, in bytes.
//
// **Both, because on Windows the network is charged twice.** WDDM backs every
// video-memory allocation with system commit (RAM plus page file), so the 3.9
// GB arena of a 3818x1998 build takes 3.9 GB of VRAM budget *and* 3.9 GB of
// commit. A tester's machine ran out of the second with VRAM to spare (package
// test 4: 43286 of 43391 MB committed, the game holding 20.8 GB): DXVK's
// vkEndCommandBuffer failed, Dalamud wrote through a null pointer and the
// desktop lost its icons. Earlier "out of VRAM" failures - DXVK refused 108 MB
// with 2.3 GB of budget left, pipelines failed with OUT_OF_HOST_MEMORY - were
// the same thing.
struct MemoryState {
    uint64_t vram_used{}, vram_budget{}, vram_free{};   // largest device-local heap
    uint64_t commit_free{}, commit_limit{};             // this process's view of system commit
    bool vram_known{};
};

MemoryState read_memory(VkPhysicalDevice physical) {
    MemoryState m;
    if (physical) {
        VkPhysicalDeviceMemoryBudgetPropertiesEXT budget{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
        VkPhysicalDeviceMemoryProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2};
        props.pNext = &budget;
        vkGetPhysicalDeviceMemoryProperties2(physical, &props);
        // The largest device-local heap's free space, by budget where the driver
        // reports one and by heap size where it does not.
        const auto& mem = props.memoryProperties;
        for (uint32_t i = 0; i < mem.memoryHeapCount; ++i) {
            if (!(mem.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)) continue;
            const uint64_t cap = budget.heapBudget[i] ? budget.heapBudget[i] : mem.memoryHeaps[i].size;
            const uint64_t used = budget.heapUsage[i];
            const uint64_t free = cap > used ? cap - used : 0;
            if (!m.vram_known || free > m.vram_free) {
                m.vram_free = free; m.vram_used = used; m.vram_budget = cap; m.vram_known = true;
            }
        }
    }
    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof memory;
    if (GlobalMemoryStatusEx(&memory)) {
        m.commit_free = memory.ullAvailPageFile;
        m.commit_limit = memory.ullTotalPageFile;
    }
    return m;
}

double mb(uint64_t bytes) { return double(bytes) / (1 << 20); }

// Memory Guard is as loose as it can be (user 11-06: too many players were held back by it): a build is refused only
// when its own measurement is more than the free video memory (no headroom kept for the game), and a running network
// steps aside only once the process is over its video memory budget. The hold after a step-aside (10 s, doubling) keeps
// a build from being made and dropped on alternate seconds. ([Network] Memory Guard = 0: neither.) System memory is not
// checked: the free commit the system reports is today's limit, not what a system-managed page file grows to, and it
// held NR back on 32 GB machines with room to spare.

}  // namespace

// The network a runtime config builds (RuntimeConfig::network / layers), as nr::NetworkChoice.
static int config_net(const RuntimeConfig& c) {
#if NR_INT4
    if (c.network == 3) return nr::network_with_layers(nr::kSilverAardwoldOptimized, std::max(c.layers, 0));
#else
    if (c.network == 3) return nr::kSilverAardwoldOptimizedFp8;
#endif
    if (c.network == 2) return nr::network_with_layers(nr::kSmallFp8Optimized, std::max(c.layers, 0));
    return c.network == 1 ? nr::kSmallFp8 : nr::kSilverAardwold;
}

struct Session::Impl {
    bool raw_call = false;   // Session::set_raw_call: the network plain this call (no Style grade)
    std::string root;
    std::string status;
    // ---- one built network per extent ----------------------------------------
    //
    // There used to be exactly one, rebuilt whenever anything about it changed.
    // OptiScaler keeps neural-rendering features alive at *two* extents at once
    // - pre-upscale at the render resolution and post-upscale at the display
    // one - and creates and destroys them on every toggle, so a single slot
    // thrashed: 1920x1080, then 3840x2160, then 1920x1080 again, a full rebuild
    // each time, with frames passing through unenhanced in between. That is the
    // stall the user reported and it is also why "passes" appeared to do
    // nothing: the network was never finished long enough to run.
    //
    // So built networks are kept, keyed by everything that makes one different,
    // and a switch between two of them is a pointer assignment. They are
    // evicted least-recently-used, and only when the card cannot hold the next
    // one (fits_in_memory) - the arena is 1.05 GB at 1080p and 4.07 GB at 4K, so
    // this is not a cache that can be allowed to grow.
    struct Built {
        std::unique_ptr<Runtime> runtime;
        uint32_t width{}, height{};
        VkFormat format{VK_FORMAT_UNDEFINED};
        // The NR-chain layers (set_call_layer) that selected it, and when: a network another layer ran lately is that
        // layer's (the ReShade route's layers each have their own).
        std::map<int, std::chrono::steady_clock::time_point> layers;
        int net{};     // the network it runs (nr::NetworkChoice)
        uint64_t used{};   // LRU stamp
        std::chrono::steady_clock::time_point last{};   // when it was last selected
        bool light{};      // built inside a recording (inframe): its images in its network memory's heap
    };
    // A cached network taken up again after serving nothing for this long starts its features fresh (as after a
    // Reset), so no frame is blended with a history that old; RenoDX's own look history uses the same bound.
    static constexpr std::chrono::milliseconds kStaleHistory{250};
    std::vector<Built> cache;
    uint64_t use_stamp{};
    // The NR-chain layers (set_call_layer) seen lately, and when. With two or more running, a network a layer ran within
    // kNetIdle is that layer's: neither the drops of a finished build nor the per-kind limit take it (a slow frame
    // during a build - 32-bit games - is longer than kIdleDrop); short memory is still the residency's.
    std::map<int, std::chrono::steady_clock::time_point> layer_seen;
    // Unidirectional frame reuse keeps its network's values in the network's working memory from one frame to the next
    // (its parts): another layer (seen within kNetIdle) whose network runs in the same memory - the same runtime, or an
    // activation arena lent to it - would overwrite them
    bool uni_memory_shared(const Runtime* rt) const {
        if (!rt) return true;
        const auto mine = rt->act_arena();
        const void* id = mine ? act_arena_id(*mine) : nullptr;
        const auto now = std::chrono::steady_clock::now();
        for (const Built& b : cache) {
            if (!b.runtime) continue;
            const auto a = b.runtime->act_arena();
            if (b.runtime.get() != rt && !(id && a && act_arena_id(*a) == id)) continue;
            for (const auto& [layer, at] : b.layers) if (layer != call_layer && now - at < kNetIdle) return true;
        }
        return false;
    }
    bool chain_active(std::chrono::steady_clock::time_point now) const {
        int n = 0;
        for (const auto& [layer, at] : layer_seen) n += now - at < kNetIdle;
        return n >= 2;
    }
    bool layer_held(const Built& b, std::chrono::steady_clock::time_point now) const {
        if (!chain_active(now)) return false;
        for (const auto& [layer, at] : b.layers) if (now - at < kNetIdle) return true;
        return false;
    }
    // Networks of one kind (a network at one level of its optimized layers) kept at once (see the adoption in ensure_runtime_), and runtimes: those built
    // from another's network (Runtime::share_for, an extent with the same working extent) hold their own images only.
    static constexpr size_t kMaxResident = 2;
    static constexpr size_t kMaxEntries = 4;
    // 0.5 s: OptiScaler's two extents (NR before and after the upscaler) are both used every frame; a game's dynamic
    // resolution leaves sizes behind several times a second (2 s kept 13 networks, 7.2 GB).
    static constexpr std::chrono::milliseconds kIdleDrop{500};
    static constexpr std::chrono::seconds kNetIdle{5};
    // A whole build (another working extent) starts only for an extent asked for kSettle times, at most kSettleGap
    // evaluations apart: a size that moves on every frame (a game's dynamic resolution) asked for one build per frame,
    // never ready before the size had moved again (608 builds in 200 s, a CPU core busy). Counted in evaluations,
    // not time: a game at 5 fps is as entitled to its network as one at 200.
    // ---- the resize path inside the frame --------------------------------------------------------------------
    // Plans (Runtime::plan): one per working extent and configuration, lowered at the tallest frame height of that
    // working extent so it runs every height of it. With one in the cache and a resident network whose memory holds
    // it, a frame at a new size gets its runtime inside the recording (RuntimeConfig::deferred, ~1 ms) and runs the
    // same frame, as NVIDIA's DLL evaluates one feature at any size. A plan is built in the background (~0.15 s) the
    // first time its working extent is asked for.
    struct PlanEntry {
        VkFormat format{}; int net{};
        uint32_t ww{}, wh{}, sh{};   // working extent, tallest frame height
        std::shared_ptr<const RuntimeCore> core;
        uint64_t used{};
    };
    std::vector<PlanEntry> plans;
    static constexpr size_t kMaxPlans = 48;
    bool build_plan{};   // the background build is a plan (RuntimeConfig::plan_only)
    uint64_t inframe_built{}, plans_built{};
    double inframe_ms_max{};
    bool same_config_but_format(const Built& e) const { return same_config(e, e.format); }
    bool same_config(const Built& e, VkFormat f) const { return e.format == f && e.net == net_want; }
    // The network a runtime runs (nr::NetworkChoice).
    static int net_of(const Runtime& r) {
#if NR_INT4
        if (r.silver_aardwold_optimized()) return nr::network_with_layers(nr::kSilverAardwoldOptimized, r.layers());
#endif
        if (r.silver_aardwold_optimized()) return nr::kSilverAardwoldOptimizedFp8;
        if (r.small_fp8_optimized()) return nr::network_with_layers(nr::kSmallFp8Optimized, r.layers());
        return r.network() == NetworkModel::SmallFp8 ? nr::kSmallFp8 : nr::kSilverAardwold;
    }
    RuntimeConfig make_config(uint32_t w, uint32_t h, VkFormat f) const;
    HostDevice make_host() const;
    // Style Grade Acceleration runs on RDNA4 only (user 11-25; NR Control greys it out on RDNA3 / RDNA3.5, whose
    // network has no closed-form grade kernels): false once the GPU NR runs on is known and is not RDNA4 - the D3D12
    // passthrough's GPU while it is on, else the one check_availability found
    bool grade_accel_gpu() const {
        const int a = g_d3d12_native.load() ? g_d3d12_native_arch.load() : checked_arch.load();
        return a == int(nr::arch::GpuArch::rdna4) || a == int(nr::arch::GpuArch::unknown);
    }
    bool pipeline_robustness() const {
        return bdev && bdev->handles().device == handles.device ? bdev->pipeline_robustness_enabled()
                                                              : vkdevice::pipeline_robustness_enabled(handles.device);
    }
    mutable bool bda_probe_failed = false;
    // Who recorded each feature last, across this session's runtimes (Runtime::record carries / restarts a feature
    // that moved to another runtime: [Network] Resize History, read once a second by resize_history_poll)
    std::shared_ptr<FeatureOwners> feature_owners = std::make_shared<FeatureOwners>();
    void resize_history_poll();
    TemporalConfig make_temporal() const {
        TemporalConfig temporal; temporal.enable = true; temporal.owners = feature_owners;
        temporal.history_strength = history_strength;
        return temporal;
    }
    const PlanEntry* plan_for(uint32_t w, uint32_t h, VkFormat f, NetworkModel model);
    // `tried`: the network it would have run on, when building inside the frame failed (a pipeline not made yet):
    // the background build then makes that runtime.
    bool inframe(uint32_t w, uint32_t h, VkFormat f, std::shared_ptr<const RuntimeCore>* tried);
    bool start_plan(uint32_t w, uint32_t h, VkFormat f);
    // While a game's dynamic resolution moves the frame size (a resize in the last kDrsActive): the plans of the
    // working extents nearest the latest size, one at a time in the background, so a sweep finds them made.
    static constexpr std::chrono::seconds kDrsActive{2};
    std::chrono::steady_clock::time_point last_resize{};
    uint32_t last_w{}, last_h{};
    VkFormat last_format{VK_FORMAT_UNDEFINED};
    std::pair<uint32_t, uint32_t> prefetched_around{};   // the size whose neighbourhood is all planned
    bool drs_active() const {
        return last_resize != std::chrono::steady_clock::time_point{} &&
               std::chrono::steady_clock::now() - last_resize < kDrsActive;
    }
    void prefetch();
    // prefetch() goes on this long after the last resize, not only kDrsActive: a game that resizes in short bursts (an
    // aim's zoom: a few frames, then seconds at one size) gave it one or two plans a burst, the whole range never.
    // Plans are CPU work and host memory only (no device memory), one at a time, within the sizes the game has used.
    static constexpr std::chrono::seconds kDrsPrefetch{30};
    bool drs_recent() const {
        return last_resize != std::chrono::steady_clock::time_point{} &&
               std::chrono::steady_clock::now() - last_resize < kDrsPrefetch;
    }
    // Frame sizes that passed through while the one build slot was busy with something else (another size's plan, a
    // prefetch): planned next, the newest first, before prefetch() guesses. The sizes a game actually visits - an aim's
    // zoom steps, which it visits again the next time - are the ones worth the slot (a plan takes ~1 s in a busy game
    // on Windows, so a visit of a few tenths of a second never got its own). One entry per working extent and format.
    struct Demand { uint32_t w{}, h{}, ww{}, wh{}; VkFormat format{}; int net{}; };
    std::vector<Demand> demanded;
    static constexpr size_t kMaxDemanded = 16;
    uint64_t demand_planned{};
    void note_demand(uint32_t w, uint32_t h, VkFormat f);
    bool plan_demanded();
    // The biggest frame each feature has asked for: prefetch() plans nothing bigger (or bigger than the game's guides),
    // a plan above the game's render size is never used and takes the slot from one that is.
    std::map<uint64_t, std::pair<uint32_t, uint32_t>> feature_max;
    // Why frames passed through since the last 10 s line (the status of each), for that line.
    std::map<std::string, uint64_t> pass_why;
    // A whole network while the size moves gets this much room by area (1.25 linear): the plans of a sweep up to that
    // run in it instead of each asking for a bigger network.
    static constexpr double kDrsCapacity = 1.5625;
    // The game's guides' allocation (pixels), when the frame has them: a game with dynamic resolution allocates them
    // once at its biggest render size and renders into a corner. A whole network built while the size moves gets
    // room for that (else kDrsCapacity), so one network and one image heap cover the whole range.
    uint64_t size_hint_px{};
    // [Network] Resize History (dlssnr-amd.ini): 0 (the default) a feature at a new size starts its history afresh, as
    // NVIDIA's DLL; 1 its history is carried over, scaled to the new size (Runtime::carry_history). Re-read at most once
    // a second, on a resize.
    bool resize_history{};
    std::chrono::steady_clock::time_point resize_history_read{};
    // The runtime each feature ran on last, and the one before it (the size before a resize).
    std::map<uint64_t, Runtime*> feature_runtime;
    // The last RenoDX-style frame's decisions (renodx::Stage::facts), for the menus' engine-data panel.
    renodx::Stage::Facts renodx_facts{};
    bool renodx_facts_known{};
    uint32_t reuse_state{};          // frame reuse on the last RenoDX run (Session::State::reuse)
    float reuse_share{-1.f};
    std::string reuse_note_ui;
    // The feature being evaluated, and the network memory each feature last ran in: a new frame size of a feature
    // takes its memory again when it fits (OptiScaler's NR before and after the upscaler keep one each, and one
    // stream does not move between memories).
    uint64_t current_feature{};
    std::map<uint64_t, const void*> feature_slot;
    // The image heap being made in the background for a network memory (Runtime::image_heap_wanted).
    std::thread heap_thread;
    std::mutex heap_lock;
    bool heap_busy{}, heap_done{};
    const void* heap_for{};
    std::shared_ptr<ImageHeapRef> heap_made;
    // The network memory a frame waits for a heap in (inframe, past kOwnImages): asked for by heap_poll whether or not
    // the frame size moves (a placement or colour format of its own needs a runtime there too, not only DRS).
    const void* heap_ask{};
    void heap_poll();
    // Runtimes built inside frames with images of their own (no heap yet) kept at most this many.
    static constexpr size_t kOwnImages = 2;
    bool inframe_waiting{};
    // Since when frames wait for that heap: past kHeapWait the background build serves them instead (frames never
    // pass through for good waiting for a heap that cannot come).
    std::chrono::steady_clock::time_point inframe_wait_since{};
    static constexpr std::chrono::seconds kHeapWait{2};
    static constexpr uint32_t kSettle = 3;
    static constexpr uint64_t kSettleGap = 8;
    std::map<std::pair<uint32_t, uint32_t>, std::pair<uint32_t, uint64_t>> asked;   // extent -> count, last call
    bool settled(uint32_t w, uint32_t h) {
        for (auto it = asked.begin(); it != asked.end();)
            it = calls - it->second.second > kSettleGap ? asked.erase(it) : std::next(it);
        auto& e = asked[{w, h}];
        e.first += 1; e.second = calls;
        return e.first >= kSettle;
    }
    void trim_cache(const Built* adopting = nullptr);
    // Evaluations that ran the network and that passed the frame through (building, freeing, failed): in the log
    // every kPassLog while NR is asked for, and for the whole session at its end.
    uint64_t ran{}, passed{}, ran_total{}, passed_total{};
    // ensure_runtime counted this call's evaluation as run (the network ready); frame reuse refusing it after that (the frame
    // through without NR) counts it as passed instead (reuse_passed, from record_renodx / record_wilsjo2's end)
    bool ran_pending = false;
    void reuse_passed(const std::string& why) {
        if (ran) --ran;
        ++passed; ++pass_why["frame reuse: " + why];
        nr::pe::stats::reclassify(call_layer, "frame reuse: " + why);
    }
    // A frame reuse group that cannot run after all (a member could not add its part): the members counted as run at
    // their calls go back to passed
    void group_broken(frame_pair::PresentAge* age) {
        if (!age) return;
        const std::string why = "frame reuse: Waiting for the other frame reuse layers";
        for (int layer : age->group_counted) {
            nr::pe::stats::reclassify(layer, why);
            if (ran) { --ran; ++passed; ++pass_why[why]; }
        }
        age->group_counted.clear();
    }
    bool totals_logged{};   // Session::log_totals
    std::chrono::steady_clock::time_point pass_logged{};
    static constexpr std::chrono::seconds kPassLog{10};
    // ---- [Network] Residency: the networks not running ------------------------------------------------------------
    // A network of another kind than the running one (and, with no evaluation for kNrOff, the running one too: NR off)
    // is inactive. resident keeps them; offload moves their weights to RAM and minimal frees them; auto keeps them
    // while the device-local heap has room:
    // free = min(budget, heap) - usage under max(1 GiB, 10 % of the heap) frees the least recently used one (one a
    // check; the budget lags a free, so kFreedQuiet after one); at a switch the left network stays only with 1.5x that
    // free; above 70 % of the budget an inactive one stays at most 60 s, down to 1 s at 100 %. The running network is
    // never freed while NR runs.
    static constexpr std::chrono::seconds kNrOff{10};
    static constexpr std::chrono::milliseconds kResidencyCheck{500};
    static constexpr std::chrono::seconds kFreedQuiet{1};
    std::chrono::steady_clock::time_point last_call{}, residency_checked{}, residency_freed{};
    std::string residency_why;   // residency()'s last reason to act (NR Control)
    void publish_residency(int mode, bool nr_off);
    struct Vram { uint64_t heap{}, budget{}, usage{}; };
    bool vram(Vram& v) const;   // the largest device-local heap
    void residency(bool switched, bool nr_off);
    // The activation arena a whole build of network `net` may take (Runtime::act_arena): one of a network of another
    // kind - the feature's last one first, else the biggest - never one a network of `net` runs in (two networks of
    // one kind can run in one frame: OptiScaler's NR before and after the upscaler). A new arena gets kActSlack room
    // so the other kinds fit it (CC_SMALL_FP8 needs 4.6 % more than CC_SILVER_AARDWOLD at 1080p).
    static constexpr double kActSlack = 1.06;
    std::shared_ptr<ActArenaRef> act_for(int net) const;
    // A network kept as its memory alone (auto): its weights, its share of an activation arena and its pipelines, held
    // by a core (Runtime::share_for); its runtimes and images are freed. Asked for again, a runtime is built from it in
    // the background (RuntimeConfig::share, ~10 ms) instead of a whole build.
    struct Parked {
        std::shared_ptr<const RuntimeCore> core;
        VkFormat format{}; int net{};
        uint32_t width{}, height{};
        std::chrono::steady_clock::time_point last{};
    };
    std::vector<Parked> parked;
    // Park entry `index`'s network (once per network) and drop every runtime of it.
    void park(size_t index, const char* why);
    // A parked network's weights moved to RAM (offload_network) on a thread of its own, one at a time, once no runtime
    // of it is left (retired ones included: their frames may be in flight). Polled by residency().
    std::thread offload_thread;
    std::atomic<bool> offload_done{false};
    bool offload_ok{};
    std::shared_ptr<const RuntimeCore> offloading;
    std::vector<uint8_t> offload_weights;   // the read-back, released into the network by poll_offload
    // The parked network a background build makes a runtime from (a failed build drops it: its memory may be half back).
    std::shared_ptr<const RuntimeCore> build_share;
    bool start_offload(Parked& p);
    // The parked network a background build is bringing back from RAM (reload_network writes its memory on that
    // thread): not looked at until the build is adopted.
    bool reloading(const Parked& p) const { return building && p.core == build_share; }
    void poll_offload();
    // RAM below max(2 GiB, 10 %) available: offloaded networks are freed, the oldest first.
    static bool ram_short();
    // NRFrameReuse / a wilsjo2 layer's FrameReuse: around the layer's NR (made at the frame's first use, at its extent,
    // format and guide sizes); the settings it last ran with (any change restarts it); why it cannot run (noted once per
    // change). `S`: the layer's settings (renodx::Settings, nr::wilsjo2::Settings).
    // What a stacked arrangement's pass-1 runtime was made from (first_pass_runtime): the network memory, extent, format
    struct OneOf { const void* net{}; uint32_t w{}, h{}; VkFormat format{}; bool own{}; };
    template <class S> struct ReuseFields {
        std::unique_ptr<frame_reuse::Stage> reuse;
        S reuse_settings{};
        std::string reuse_note;
        std::set<std::string> reuse_said;   // the reasons it could not run, said once each
        std::string reuse_ui;               // NR Control's line while it cannot run
        std::chrono::steady_clock::time_point alloc_retry_after{};
        std::string reuse_failed;           // last allocation error, while the retry interval elapses
        frame_reuse::Stage::Stats reuse_window{};   // the GPU's decisions at the start of NR Control's window
        float reuse_share = -1.f;           // the share of frames with NR over the last window, < 0 none yet
        uint64_t reuse_pauses{};            // frames it was paused for a passing reason (no vectors / depth: menus)
        uint32_t reuse_passing{};           // frames in a row with a passing reason (said from kReusePassingSaid on)
        uint64_t reuse_frames{}, reuse_epoch{};
        frame_reuse::Stage::Stats reuse_logged{};   // the GPU's decisions at the last log line
        VkFormat reuse_motion_format{}, reuse_depth_format{};   // the guides' formats it was made for (a change remakes it)
        // (a dynamic resolution) the most the frames may be (the game's guides' allocation, set by the caller; 0 unknown), and
        // whether the frame size has moved - then its next stage is made for sizes up to that and records any frame inside it
        uint32_t reuse_cap_w{}, reuse_cap_h{};
        bool reuse_drs{};
    };
    // The RenoDX-style option: one stage per feature, made at the frame's extent, format and HDR judgement.
    // A replaced or released one is kept for kRetireCalls more evaluations and kRetireTime, as networks are.
    struct RenoDXEntry : ReuseFields<renodx::Settings> {
        ReuseFields<renodx::Settings> pair_fields;
        std::unique_ptr<renodx::Stage> stage;
        uint32_t w{}, h{}, nw{}, nh{}, present{};
        uint64_t resized{};   // (sizes it was resized to in place: the first one said in the log)
        bool drs{};           // the frame size has moved (a dynamic resolution): its stages made for the game's whole range
        VkFormat format{VK_FORMAT_UNDEFINED};
        bool hdr{};
        // RenoDX's CommitNrResolution: the network's extent in use, and one the game's guides moved to waiting
        // out kContractDebounceFrames (a settings change is taken at once).
        uint32_t applied_w{}, applied_h{}, pending_w{}, pending_h{}, pending_frames{};
        float scale{-1.0f};
        bool follow{};
        uint32_t stack{1};   // the model passes its stack last ran: pass k > 0 keeps a history of its own
        // NRSpatialCompression: this frame's packed layout (renodx_extent; the network's extent is its model extent when
        // active), and the one the stage was made for ("" inactive)
        renodx::SpatialLayout spatial;
        std::string stage_spatial;
        // A replacement with an unsubmitted split still owns both its images and its network recording.
        std::unique_ptr<renodx::Stage> finishing_stage;
        std::unique_ptr<frame_reuse::Stage> finishing_reuse;
        // Unidirectional frame reuse with a stack (uni_stacked): pass 1 runs inside the frame reuse stage (`stage`, set to
        // pass 1 alone) on `one` - the layer's network in an activation arena of its own (its run in parts stays there
        // from one frame to the next) - and passes 2.. run whole on every shown frame (`rest`, set to them as a stack of
        // their own) on the layer's network. `one_of`: what `one` was made from.
        std::unique_ptr<renodx::Stage> rest;
        std::unique_ptr<Runtime> one;
        OneOf one_of;
        bool own_split = false;   // (its last frame: split with one pass on `one` - another layer shared the network's memory)
    };
    std::map<uint64_t, RenoDXEntry> renodx;
    // The stacked arrangement's pass-1 runtimes given up (RenoDXEntry::one, W2Entry::one): freed as networks are (Retired)
    struct RetiredOne { std::unique_ptr<Runtime> runtime; uint64_t call; std::chrono::steady_clock::time_point at; };
    std::vector<RetiredOne> ones_retired;
    void retire_one(std::unique_ptr<Runtime>& one) {
        if (one) ones_retired.push_back({std::move(one), calls, std::chrono::steady_clock::now()});
    }
    // ... a stacked arrangement's pass-1 runtime: `one` again when the layer's network (`runtime`), its extent or its
    // configuration changed - made inside the frame from it; `own`: in an activation arena of its own (RuntimeConfig::own_act:
    // split - its parts' values stay between frames), else in the network's (single-frame: whole in one frame). False: `why`.
    bool first_pass_runtime(std::unique_ptr<Runtime>& one, OneOf& of, bool own, std::string* why);
    // ---- wilsjo2 layers of the ReShade route: nr_wilsjo2_flow.hpp, the flow the .asi runs, around the network (which
    // runs network-only, as for RenoDX). Per feature: the flow's state; the surfaces ours, retired once the GPU is done
    // with them (or, without a proof, after 64 evaluations and 2 s).
    struct W2Surface { VkImage image{}; VkDeviceMemory memory{}; VkFormat format{VK_FORMAT_UNDEFINED}; uint32_t w{}, h{};
                       uint32_t pw{}, ph{}; };   // (a dynamic resolution: the picture it holds when smaller; 0 all of it)
    // (FrameReuse on a wilsjo2 layer of the .asi's Present: ReuseFields, as a RenoDX layer's)
    struct W2Entry : ReuseFields<nr::wilsjo2::Settings> {
        ReuseFields<nr::wilsjo2::Settings> pair_fields;
        nr::wilsjo2::FlowState flow; uint64_t last_present = 0; W2Surface *work{}, *pq_linear{}, *pq_result{}; uint32_t passes{};
        Preprocess reuse_prep{};   // [Preprocess] its frame reuse last ran with (a change restarts it, as a setting's)
        // Unidirectional frame reuse with several passes (as RenoDXEntry's): pass 1's flow inside the frame reuse stage
        // (`flow`) on `one`, passes 2.. as a flow of their own on every shown frame (`rest_flow`) on the layer's network
        std::unique_ptr<Runtime> one;
        OneOf one_of;
        bool own_split = false;   // (its last frame: split with one pass on `one` - another layer shared the network's memory)
        nr::wilsjo2::FlowState rest_flow;
        uint64_t rest_present = 0;
        W2Surface* rest_work{};
    };
    std::map<uint64_t, W2Entry> w2;
    std::unique_ptr<nr::wilsjo2::Stage> w2_stage;
    // the wilsjo2 Stage could not be made: when (steady ms; 0 never), tried again 5 s later; said once
    uint64_t w2_stage_failed_ms{};
    bool w2_stage_said{};
    float w2_fast_passes = 0.f;                 // the last wilsjo2 run: Passes (fast), Session::state()
    bool w2_fast_fallback = false, w2_motion = false;
    uint8_t w2_il_missing = 0;
    bool w2_spatial_missing = false;
    bool w2_fast_fallback_spatial = false;
    nr::wilsjo2::FlowFacts w2_facts{};          // the last wilsjo2 run's flow facts (Session::state())
    bool w2_facts_known = false;
    nr::wilsjo2::SpatialLayout w2_spatial{};    // the last wilsjo2 run's peripheral compression (Session::spatial_layout)
    bool w2_spatial_on = false;
    struct W2Retired { W2Surface* s; nr::gpu::Uses uses; uint64_t call; std::chrono::steady_clock::time_point at; };
    std::vector<W2Retired> w2_retired;
    nr::gpu::Uses w2_uses;
    VkPhysicalDeviceMemoryProperties w2_mem{};
    bool w2_mem_known{};
    void w2_retire(W2Surface*& x) {
        if (x) w2_retired.push_back({x, w2_uses, calls, std::chrono::steady_clock::now()});
        x = nullptr;
    }
    void w2_destroy(W2Surface* x) {
        if (!x) return;
        if (x->image) vkDestroyImage(handles.device, x->image, nullptr);
        if (x->memory) vkFreeMemory(handles.device, x->memory, nullptr);
        delete x;
    }
    void w2_free_retired() {
        const auto now = std::chrono::steady_clock::now();
        for (size_t i = w2_retired.size(); i-- > 0;)
            if (calls - w2_retired[i].call > 64 && now - w2_retired[i].at > std::chrono::seconds(2) && w2_retired[i].uses.ready()) {
                w2_destroy(w2_retired[i].s);
                w2_retired.erase(w2_retired.begin() + std::ptrdiff_t(i));
            }
    }
    W2Surface* w2_make(VkCommandBuffer cmd, VkFormat f, uint32_t w, uint32_t h);
    void wilsjo2_release(uint64_t feature);
    bool wilsjo2_runtime(const Controls& controls, uint32_t w, uint32_t h, VkFormat f, Controls* c);
    bool wilsjo2_prepare(const Session::Wilsjo2Frame& wf, uint64_t feature, uint32_t w, uint32_t h, VkFormat f, bool guides,
                         const Controls& controls, Controls* net);
    bool record_wilsjo2(VkCommandBuffer cmd, const ColourFrame& colour, const EngineFrame& engine, const Controls& net,
                        const Session::Wilsjo2Frame& wf);
    // The flow itself on `colour` in place. `cmd` follows frame reuse's split into its second part (W2Split: the even
    // frames' network split; `history` < 0 the layer's history strength, else this one).
    struct W2Split { VkCommandBuffer tail; float share; const VkCommandBuffer* rest = nullptr; uint32_t rest_count = 0;
                     const float* cuts = nullptr; };
    // `rest`: the stacked arrangement's passes 2.. (W2Entry rest_flow / rest_work / rest_present; its pass k the stack's
    // pass k + 1, on that pass's history)
    bool record_wilsjo2_flow(VkCommandBuffer& cmd, const ColourFrame& colour, const EngineFrame& engine, const Controls& net,
                             const Session::Wilsjo2Frame& wf, const W2Split* split = nullptr, float history = -1.f,
                             bool rest = false);
    // The history pass k of a feature's stack runs on (pass 0: the feature's own).
    static uint64_t stack_feature(uint64_t feature, uint32_t k) {
        return k == 0 ? feature : (uint64_t(1) << 62) | (feature << 8) | k;
    }
    // Pass 1's name on a route whose frames carry none (feature 0), when it stacks; no game feature is numbered so.
    static constexpr uint64_t kUnnamedStack = 0xFFFFFFu;
    void release_everywhere(uint64_t feature) {
        for (auto& e : cache) e.runtime->release_feature(feature);
    }
    // RenoDX's neutral guides (NRPresentGuides): zero motion vectors at the frame's extent, for a Present-path frame
    // without the game's (Optional) or always (Never). Made and cleared on first use, kept.
    struct NeutralRetired { VkImage image; VkDeviceMemory memory; nr::gpu::Uses uses; uint64_t call; std::chrono::steady_clock::time_point at; };
    std::vector<NeutralRetired> neutral_retired;
    nr::gpu::Uses neutral_uses;
    uint64_t neutral_calls = 0;
    VkImage neutral_mv{};
    VkDeviceMemory neutral_mv_memory{};
    uint32_t neutral_w{}, neutral_h{};
    bool neutral_cleared{};
    bool neutral_motion(VkCommandBuffer cmd, uint32_t w, uint32_t h, ColourFrame* out);
    // Whether a RenoDX frame of this route runs without the game's motion vectors (the Present path's Optional and
    // Never; Required, and every other route, need them).
    static bool renodx_needs_motion(const Session::RenoDXFrame& rf) {
        return !rf.present || rf.settings.present_guides == 1u;
    }
    // The RenoDX-style option's cost for NR Control and the log: a timestamp pair around the whole stage and one
    // around each pass's network, in the same frame, a ring of frames read back without waiting, averaged as the
    // runtime averages its own (the runtime's own timing covers one pass at a time).
    // A slot: start, end, a pair a network pass (its first part when split), then the pairs of the second parts the
    // recording before left to run in this one (NRFrameReuse's even frames: their network time is this slot's).
    // (an unsplit network run in parts at the Present - PresentPieces: each part a pair, up to Stage::kMaxPieces - 1 more)
    static constexpr uint32_t kStageSlots = 8, kStagePairs = renodx::kMaxUnlockedPasses + frame_reuse::Stage::kMaxPieces - 1,
                              kStageCarriedAt = 2 + 2 * kStagePairs,
                              kStageQueries = kStageCarriedAt + 2 * renodx::kMaxUnlockedPasses;
    uint32_t stage_slot_carried[kStageSlots] = {};   // second-part pairs written into the slot
    VkQueryPool stage_timing{};
    // Unidirectional frame reuse: the network's parts 3.. run in later recordings (one a frame) - each a pair of its own here,
    // reset in its own recording, read once its frame is long done (`due`: the stage readings by then); its time goes into
    // its layer's network share at the next stage reading (part_ticks)
    static constexpr uint32_t kPartPairs = 32;
    VkQueryPool part_timing{};
    struct PartPair { bool used{}; int layer{}; uint32_t gen{}; uint64_t due{}; };
    PartPair part_pairs[kPartPairs]{};
    uint32_t part_next{};
    std::map<int, uint64_t> part_ticks;
    bool stage_timing_tried{};
    double stage_timestamp_ns{};
    uint32_t stage_slot{};
    uint32_t stage_slot_passes[kStageSlots]{};
    uint64_t stage_recorded{};
    // The averages by NR-chain layer (Session::set_call_layer; 0 outside a chain): every layer's runs apart, and whether
    // its last run was timed here (else the runtime's own timing is its cost)
    struct StageAverage {
        float ms{}, net_ms{};
        float net_run_ms{};   // ... of its recordings with a network run (frame reuse's rebuilt frames have none)
        bool renodx_timed{};
        std::chrono::steady_clock::time_point seen{};   // its last reading
    };
    std::map<int, StageAverage> stage_avg;
    int stage_slot_layer[kStageSlots]{};
    // reset_layer_timing: each layer's measurement generation, and the one each slot was recorded in
    std::map<int, uint32_t> layer_gen;
    uint32_t stage_slot_gen[kStageSlots]{};
    int call_layer{};
    // Session::outer_begin / outer_end: their own ring, in the stage's pool after the stage's queries
    static constexpr uint32_t kOuterSlots = 16;
    // network recordings timed inside one run (wilsjo2: up to 30 passes; an unsplit network in parts at the Present -
    // PresentPieces: a pair each part, up to Stage::kMaxPieces - 1 more)
    static constexpr uint32_t kOuterPasses = 32 + frame_reuse::Stage::kMaxPieces - 1;
    static constexpr uint32_t kOuterQueries = 2 + 2 * kOuterPasses;
    VkQueryPool outer_timing{};
    bool outer_tried{}, outer_open{};
    uint32_t outer_slot{}, outer_passes{};
    uint64_t outer_recorded{};
    int outer_slot_layer[kOuterSlots]{};
    uint32_t outer_slot_gen[kOuterSlots]{};
    uint32_t outer_slot_passes[kOuterSlots]{};
    // a frame reuse stage ran in the open outer run (a wilsjo2 layer's): a rebuilt frame's run has no network and
    // counts as 0 ms of it, as a RenoDX stage's (a split network's second part is timed in its first part's slot)
    bool outer_reuse{};
    bool outer_slot_reuse[kOuterSlots]{};
    std::map<int, float> outer_avg, outer_net_avg;
    std::map<int, float> outer_net_run;   // ... of its runs with a network run
    // When each layer's outer run was last recorded: an average is the layer's only while its runs go on (a layer that
    // was wilsjo2 and is RenoDX now, or removed and added again, must not show the old run's time for good)
    std::map<int, std::chrono::steady_clock::time_point> outer_seen;
    bool outer_fresh(int layer) const {
        const auto s = outer_seen.find(layer);
        return s != outer_seen.end() && std::chrono::steady_clock::now() - s->second < std::chrono::seconds(1);
    }
    // A network recording inside an open outer run: its start (begin) or end timestamp
    void outer_net(VkCommandBuffer cmd, bool begin) {
        if (!outer_open || outer_passes >= kOuterPasses) return;
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, outer_timing,
                            outer_slot * kOuterQueries + 2 + 2 * outer_passes + (begin ? 0u : 1u));
        if (!begin) ++outer_passes;
    }
    bool outer_ready() {
        if (outer_tried) return outer_timing != VK_NULL_HANDLE;
        outer_tried = true;
        if (!stage_timing_ready()) return false;   // its timestamp period, and a queue family with timestamps
        VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        qi.queryType = VK_QUERY_TYPE_TIMESTAMP; qi.queryCount = kOuterSlots * kOuterQueries;
        if (vkCreateQueryPool(handles.device, &qi, nullptr, &outer_timing) != VK_SUCCESS) outer_timing = VK_NULL_HANDLE;
        return outer_timing != VK_NULL_HANDLE;
    }
    void discard_timing() {   // (Session::discard_timing)
        outer_recorded = 0;
        stage_recorded = 0;
        for (Built& b : cache) if (b.runtime) b.runtime->discard_timing();
        for (Evicted& r : retired) if (r.runtime) r.runtime->discard_timing();
        if (built) built->discard_timing();
    }
    void read_outer_timing() {
        if (outer_recorded <= kOuterSlots) return;
        const uint32_t n = 2 + 2 * outer_slot_passes[outer_slot];
        uint64_t stamps[kOuterQueries] = {};
        if (vkGetQueryPoolResults(handles.device, outer_timing, outer_slot * kOuterQueries, n, n * sizeof(uint64_t), stamps,
                                  sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) != VK_SUCCESS || stamps[1] <= stamps[0])
            return;
        if (outer_slot_gen[outer_slot] != layer_gen[outer_slot_layer[outer_slot]]) return;   // of the layer's old setup
        const float ms = float(double(stamps[1] - stamps[0]) * stage_timestamp_ns / 1e6);
        float& a = outer_avg[outer_slot_layer[outer_slot]];
        a = a > 0.0f ? a + (ms - a) * 0.1f : ms;
        if (!outer_slot_passes[outer_slot] && !outer_slot_reuse[outer_slot]) return;
        uint64_t net = 0;
        for (uint32_t p = 0; p < outer_slot_passes[outer_slot]; ++p)
            if (stamps[3 + 2 * p] > stamps[2 + 2 * p]) net += stamps[3 + 2 * p] - stamps[2 + 2 * p];
        const float net_ms = float(double(net) * stage_timestamp_ns / 1e6);
        if (std::getenv("NR_LAYER_TIMING_DIAG"))
            for (uint32_t p = 0; p < outer_slot_passes[outer_slot]; ++p)
                log("[nr] timing layer %d pass %u total %llu %llu network %llu %llu ns %.6f",
                    outer_slot_layer[outer_slot], p, (unsigned long long)stamps[0], (unsigned long long)stamps[1],
                    (unsigned long long)stamps[2 + 2 * p], (unsigned long long)stamps[3 + 2 * p], stage_timestamp_ns);
        float& b = outer_net_avg[outer_slot_layer[outer_slot]];
        b = b > 0.0f ? b + (net_ms - b) * 0.1f : net_ms;
        if (net_ms > 0.0f) { float& r = outer_net_run[outer_slot_layer[outer_slot]]; r = r > 0.0f ? r + (net_ms - r) * 0.1f : net_ms; }
    }
    void read_stage_timing() {
        if (stage_recorded <= kStageSlots) return;
        for (uint32_t i = 0; part_timing && i < kPartPairs; ++i) {   // (the parts 3.. that ran: their time to their layers)
            PartPair& pp = part_pairs[i];
            if (!pp.used || stage_recorded < pp.due) continue;
            uint64_t t[2] = {};
            if (vkGetQueryPoolResults(handles.device, part_timing, 2 * i, 2, sizeof t, t, sizeof(uint64_t),
                                      VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
                if (t[1] > t[0] && pp.gen == layer_gen[pp.layer]) part_ticks[pp.layer] += t[1] - t[0];
                pp.used = false;
            } else if (stage_recorded > pp.due + 64) {
                pp.used = false;   // (never ran: a run left in parts)
            }
        }
        const uint32_t n = 2 + 2 * stage_slot_passes[stage_slot];
        uint64_t stamps[kStageQueries] = {};
        if (vkGetQueryPoolResults(handles.device, stage_timing, stage_slot * kStageQueries, n, n * sizeof(uint64_t), stamps,
                                  sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) != VK_SUCCESS || stamps[1] <= stamps[0])
            return;   // still running: next frame
        if (stage_slot_gen[stage_slot] != layer_gen[stage_slot_layer[stage_slot]]) return;   // of the layer's old setup
        uint64_t net = 0;
        for (uint32_t p = 0; p < stage_slot_passes[stage_slot]; ++p)
            if (stamps[3 + 2 * p] > stamps[2 + 2 * p]) net += stamps[3 + 2 * p] - stamps[2 + 2 * p];
        if (auto pt = part_ticks.find(stage_slot_layer[stage_slot]); pt != part_ticks.end()) { net += pt->second; pt->second = 0; }
        if (const uint32_t c = stage_slot_carried[stage_slot]) {   // the second parts run in this recording
            uint64_t carried[2 * renodx::kMaxUnlockedPasses] = {};
            if (vkGetQueryPoolResults(handles.device, stage_timing, stage_slot * kStageQueries + kStageCarriedAt, 2 * c,
                                      2 * c * sizeof(uint64_t), carried, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
                return;
            for (uint32_t p = 0; p < c; ++p)
                if (carried[1 + 2 * p] > carried[2 * p]) net += carried[1 + 2 * p] - carried[2 * p];
        }
        const float ms = float(double(stamps[1] - stamps[0]) * stage_timestamp_ns / 1e6);
        const float net_ms = float(double(net) * stage_timestamp_ns / 1e6);
        if (std::getenv("NR_LAYER_TIMING_DIAG"))
            for (uint32_t p = 0; p < stage_slot_passes[stage_slot]; ++p)
                log("[nr] timing layer %d pass %u total %llu %llu network %llu %llu ns %.6f",
                    stage_slot_layer[stage_slot], p, (unsigned long long)stamps[0], (unsigned long long)stamps[1],
                    (unsigned long long)stamps[2 + 2 * p], (unsigned long long)stamps[3 + 2 * p], stage_timestamp_ns);
        StageAverage& a = stage_avg[stage_slot_layer[stage_slot]];
        // a layer timed again after a pause (it ran as another processing, or was removed and added): anew
        const auto now = std::chrono::steady_clock::now();
        const bool first = a.ms <= 0.0f || now - a.seen > std::chrono::seconds(1);
        a.seen = now;
        a.ms = first ? ms : a.ms + (ms - a.ms) * 0.1f;
        a.net_ms = first ? net_ms : a.net_ms + (net_ms - a.net_ms) * 0.1f;
        if (net_ms > 0.0f) a.net_run_ms = a.net_run_ms > 0.0f && !first ? a.net_run_ms + (net_ms - a.net_run_ms) * 0.1f : net_ms;
    }
    bool stage_timing_ready() {
        if (stage_timing_tried) return stage_timing != VK_NULL_HANDLE;
        stage_timing_tried = true;
        uint32_t n = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(handles.physical, &n, nullptr);
        std::vector<VkQueueFamilyProperties> families(n);
        vkGetPhysicalDeviceQueueFamilyProperties(handles.physical, &n, families.data());
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(handles.physical, &props);
        if (access.family >= n || !families[access.family].timestampValidBits || props.limits.timestampPeriod <= 0.0f) return false;
        stage_timestamp_ns = props.limits.timestampPeriod;
        VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        qi.queryType = VK_QUERY_TYPE_TIMESTAMP; qi.queryCount = kStageSlots * kStageQueries;
        if (vkCreateQueryPool(handles.device, &qi, nullptr, &stage_timing) != VK_SUCCESS) stage_timing = VK_NULL_HANDLE;
        qi.queryCount = 2 * kPartPairs;
        if (stage_timing && vkCreateQueryPool(handles.device, &qi, nullptr, &part_timing) != VK_SUCCESS) part_timing = VK_NULL_HANDLE;
        return stage_timing != VK_NULL_HANDLE;
    }
    // RenoDX's NR screenshot (nr_screenshot.hpp): one capture's two readbacks in one host-visible buffer (the image
    // before NR at 0, after it at `bytes`), filled by copies recorded in the frame's own command buffer; an event set
    // after them is the proof the GPU ran them (an event starts unset; a new query pool's queries are undefined until
    // the command buffer resetting them has run, and RADV reads them as available). Handed to the worker once it has,
    // freed once the worker has read it; a capture never proven run is kept until the session goes (its command buffer
    // may still run).
    struct Shot {
        VkBuffer buffer{};
        VkDeviceMemory memory{};
        void* mapped{};
        uint64_t bytes{};
        VkEvent done{};
        screenshot::Pair pair;
        uint32_t frames{};
        bool handed{};
        std::atomic_bool read{false};
    };
    static constexpr uint32_t kShotSettleFrames = 240;   // RenoDX's kExactSettlePresents
    std::unique_ptr<Shot> shot;                          // recorded, waiting for the GPU
    std::unique_ptr<Shot> model_shot;
    std::unique_ptr<Shot> outside_shot;                  // capture_begin's, until capture_end
    std::vector<std::unique_ptr<Shot>> shots_out;        // with the worker, or kept
    void shot_free(Shot& sh) {
        if (sh.mapped) vkUnmapMemory(handles.device, sh.memory);
        if (sh.buffer) vkDestroyBuffer(handles.device, sh.buffer, nullptr);
        if (sh.memory) vkFreeMemory(handles.device, sh.memory, nullptr);
        if (sh.done) vkDestroyEvent(handles.device, sh.done, nullptr);
        sh.mapped = nullptr; sh.buffer = VK_NULL_HANDLE; sh.memory = VK_NULL_HANDLE; sh.done = VK_NULL_HANDLE;
    }
    // Readbacks for a w x h pair of `format`, stamped (nr_screenshot.hpp); null when anything fails.
    // The NR screenshot of a session wilsjo2 layer at the upscaler (as Session::capture_begin / capture_end): the frame
    // before NR copied out (null: none wanted, or it cannot be taken), then after it
    std::unique_ptr<Shot> w2_capture_begin(VkCommandBuffer cmd, const ColourFrame& f, uint8_t hdr_mode, const char* path);
    void w2_capture_end(VkCommandBuffer cmd, std::unique_ptr<Shot> sh, const ColourFrame& f);
    std::unique_ptr<Shot> shot_prepare(uint32_t w, uint32_t h, VkFormat format, VkFormat pre = VK_FORMAT_UNDEFINED) {
        auto sh = std::make_unique<Shot>();
        sh->bytes = uint64_t(w) * h * std::max(screenshot::bytes_per_pixel(format), screenshot::bytes_per_pixel(pre));
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = sh->bytes * 2; bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VkMemoryRequirements req{};
        VkPhysicalDeviceMemoryProperties mem{};
        uint32_t type = ~0u;
        const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        VkEventCreateInfo ei{VK_STRUCTURE_TYPE_EVENT_CREATE_INFO};
        if (!sh->bytes || vkCreateBuffer(handles.device, &bi, nullptr, &sh->buffer) != VK_SUCCESS) goto fail;
        vkGetBufferMemoryRequirements(handles.device, sh->buffer, &req);
        vkGetPhysicalDeviceMemoryProperties(handles.physical, &mem);
        for (int pass = 0; pass < 2 && type == ~0u; ++pass)   // host-cached first: the worker reads it all
            for (uint32_t i = 0; i < mem.memoryTypeCount && type == ~0u; ++i) {
                const VkMemoryPropertyFlags f = mem.memoryTypes[i].propertyFlags;
                if ((req.memoryTypeBits & (1u << i)) && (f & want) == want &&
                    (pass == 1 || (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT)))
                    type = i;
            }
        if (type == ~0u) goto fail;
        {
            VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            ai.allocationSize = req.size; ai.memoryTypeIndex = type;
            if (vkAllocateMemory(handles.device, &ai, nullptr, &sh->memory) != VK_SUCCESS ||
                vkBindBufferMemory(handles.device, sh->buffer, sh->memory, 0) != VK_SUCCESS ||
                vkMapMemory(handles.device, sh->memory, 0, VK_WHOLE_SIZE, 0, &sh->mapped) != VK_SUCCESS) {
                sh->mapped = nullptr;
                goto fail;
            }
        }
        if (vkCreateEvent(handles.device, &ei, nullptr, &sh->done) != VK_SUCCESS) goto fail;
        screenshot::stamp(sh->mapped, sh->bytes);
        screenshot::stamp(static_cast<uint8_t*>(sh->mapped) + sh->bytes, sh->bytes);
        sh->pair.width = w; sh->pair.height = h; sh->pair.format = format;
        sh->pair.row_pitch = w * screenshot::bytes_per_pixel(format);
        sh->pair.pre_format = pre; sh->pair.pre_row_pitch = w * screenshot::bytes_per_pixel(pre);
        sh->pair.bytes = sh->bytes;
        sh->pair.pre = sh->mapped;
        sh->pair.post = static_cast<uint8_t*>(sh->mapped) + sh->bytes;
        return sh;
    fail:
        shot_free(*sh);
        return nullptr;
    }
    // `image` (in `layout`, last used by `stage` / `access`) into the readback at `offset`, and back to `layout`.
    static void shot_copy(VkCommandBuffer cmd, Shot& sh, VkImage image, VkImageLayout layout, VkPipelineStageFlags stage,
                          VkAccessFlags access, VkDeviceSize offset) {
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.image = image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.oldLayout = layout; b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b.srcAccessMask = access; b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(cmd, stage, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        VkBufferImageCopy region{};
        region.bufferOffset = offset;
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {sh.pair.width, sh.pair.height, 1};
        vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sh.buffer, 1, &region);
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL; b.newLayout = layout;
        b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT; b.dstAccessMask = access;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, stage | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0,
                             nullptr, 0, nullptr, 1, &b);
    }
    // Both copies recorded: the proof after them, and the capture is no longer armed.
    void shot_recorded(VkCommandBuffer cmd, std::unique_ptr<Shot> sh) {
        VkBufferMemoryBarrier bb{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        bb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; bb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        bb.srcQueueFamilyIndex = bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bb.buffer = sh->buffer; bb.size = VK_WHOLE_SIZE;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &bb, 0, nullptr);
        vkCmdSetEvent(cmd, sh->done, VK_PIPELINE_STAGE_TRANSFER_BIT);
        screenshot::recorded();
        shot = std::move(sh);
    }
    // Once a frame: a recorded capture the GPU has run goes to the worker; one the worker has read is freed.
    void shot_poll() {
        // Freed: one the worker has read, and an abandoned one (never handed) whose copies the GPU has since run.
        for (auto it = shots_out.begin(); it != shots_out.end();)
            if ((*it)->handed ? (*it)->read.load(std::memory_order_acquire)
                              : vkGetEventStatus(handles.device, (*it)->done) == VK_EVENT_SET) {
                shot_free(**it); it = shots_out.erase(it);
            } else ++it;
        if (!shot) return;
        if (vkGetEventStatus(handles.device, shot->done) == VK_EVENT_SET) {
            Shot* sh = shot.get();
            sh->handed = true;
            sh->pair.owner = sh;
            sh->pair.release = [](void* owner) { static_cast<Shot*>(owner)->read.store(true, std::memory_order_release); };
            screenshot::Pair pair = sh->pair;
            shots_out.push_back(std::move(shot));
            screenshot::deliver(std::move(pair));
        } else if (++shot->frames > kShotSettleFrames) {
            screenshot::abandon("gpu_unconfirmed", "the command buffer carrying the copies did not run within 240 frames "
                                "(buffers kept)");
            shots_out.push_back(std::move(shot));
        }
    }
    Controls shot_controls;
    const Controls& capture_controls(const Controls& source) {
        shot_poll();
        Controls& c = shot_controls;
        c = source;
        c.feature = current_feature;
        if (c.history_strength < 0.f) c.history_strength = history_strength;
        c.network_timestamp = [this](VkCommandBuffer cmd, bool begin) { outer_net(cmd, begin); };
        if (!source.model_capture_allowed || !screenshot::wants_model() || shot || outside_shot) return c;
        c.model_capture = [this](VkCommandBuffer cmd, const ColourFrame& in, const ColourFrame& out, bool after) {
            if (!after) {
                if (model_shot) shots_out.push_back(std::move(model_shot));
                if (!screenshot::wants_model()) return;
                if (!screenshot::readable(in.format) || !screenshot::readable(out.format)) {
                    screenshot::fail("unsupported_present", "the model's format cannot be read back"); return;
                }
                model_shot = shot_prepare(in.width, in.height, out.format, in.format);
                if (!model_shot) { screenshot::abandon("allocation_failed", "model readback allocation failed"); return; }
                model_shot->pair.model_diagnostic = true;
                model_shot->pair.meta = "comparison=model-input-output\nprocessing=wilsjo2\n";
                shot_copy(cmd, *model_shot, in.image, in.before, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, 0);
                screenshot::recorded();
            } else if (model_shot) {
                shot_copy(cmd, *model_shot, out.image, out.before, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, model_shot->bytes);
                shot_recorded(cmd, std::move(model_shot));
            }
        };
        return c;
    }
    // NR_DIAG_EXPOSURE=1, a diagnostic (off by default): on the RenoDX-style option, texel (0,0) of the game's exposure
    // texture and 64 points (an 8 x 8 grid) of the frame before NR, the network's input and output (pass 1) and the
    // frame after NR, copied into a host-visible slot in the frame's own command buffer, with DLSS.Pre.Exposure,
    // DLSS.Exposure.Scale and the style. Logged once its event is set: every 30th frame, and every frame for 240 frames
    // after the style or the intensity changed. A slot whose commands never ran stays allocated.
    struct DiagSlot {
        VkBuffer buffer{};
        VkDeviceMemory memory{};
        void* mapped{};
        VkEvent done{};
        bool pending{};
        uint64_t frame{};
        uint32_t style{};
        float intensity{}, pre{}, scale{};
        bool reset{};
        VkFormat format[5]{};
        bool have[5]{};
    };
    static constexpr uint32_t kDiagSlots = 16, kDiagPoints = 64, kDiagStride = 16;
    std::vector<DiagSlot> diag;
    DiagSlot* diag_slot = nullptr;   // this frame's, while it is being recorded
    uint64_t diag_frame = 0, diag_burst_until = 0;
    uint32_t diag_style = ~0u;
    float diag_intensity = -1.0f;
    static bool diag_on() {
        static const bool on = [] { const char* e = std::getenv("NR_DIAG_EXPOSURE"); return e && e[0] == '1'; }();
        return on;
    }
    static uint32_t diag_bytes(VkFormat f) {
        switch (f) {
            case VK_FORMAT_R16_SFLOAT: return 2;
            case VK_FORMAT_R16G16_SFLOAT: case VK_FORMAT_R32_SFLOAT: case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
            case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32: case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
            case VK_FORMAT_A2R10G10B10_UNORM_PACK32: case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_B8G8R8A8_UNORM:
            case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_B8G8R8A8_SRGB: return 4;
            case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R32G32_SFLOAT: return 8;
            case VK_FORMAT_R32G32B32A32_SFLOAT: return 16;
            default: return 0;
        }
    }
    // One texel as linear-looking RGB (8-bit and 10-bit formats: their codes over the maximum, not decoded).
    static bool diag_texel(VkFormat f, const uint8_t* p, float rgb[3]) {
        auto half = [](uint16_t h) {
            const uint32_t e = (h >> 10) & 31u, m = h & 1023u;
            const float v = e == 0 ? std::ldexp(float(m), -24) : e == 31 ? 65504.f : std::ldexp(float(m | 1024u), int(e) - 25);
            return (h & 0x8000u) ? -v : v;
        };
        auto ufloat = [](uint32_t bits, int mbits) {   // no sign, 5-bit exponent
            const uint32_t e = bits >> mbits, m = bits & ((1u << mbits) - 1u);
            return e == 0 ? std::ldexp(float(m), -14 - mbits) : std::ldexp(float(m | (1u << mbits)), int(e) - 15 - mbits);
        };
        uint32_t w = 0;
        std::memcpy(&w, p, 4);
        float a[4]{};
        switch (f) {
            case VK_FORMAT_R16_SFLOAT: { uint16_t h; std::memcpy(&h, p, 2); rgb[0] = rgb[1] = rgb[2] = half(h); return true; }
            case VK_FORMAT_R16G16_SFLOAT: case VK_FORMAT_R16G16B16A16_SFLOAT: {
                uint16_t h[4]{};
                std::memcpy(h, p, f == VK_FORMAT_R16G16_SFLOAT ? 4 : 8);
                if (f == VK_FORMAT_R16G16_SFLOAT) { rgb[0] = rgb[1] = rgb[2] = half(h[0]); return true; }
                for (int i = 0; i < 3; ++i) rgb[i] = half(h[i]);
                return true;
            }
            case VK_FORMAT_R32_SFLOAT: case VK_FORMAT_R32G32_SFLOAT: std::memcpy(a, p, 4); rgb[0] = rgb[1] = rgb[2] = a[0]; return true;
            case VK_FORMAT_R32G32B32A32_SFLOAT: std::memcpy(a, p, 12); for (int i = 0; i < 3; ++i) rgb[i] = a[i]; return true;
            case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
                rgb[0] = ufloat(w & 2047u, 6); rgb[1] = ufloat((w >> 11) & 2047u, 6); rgb[2] = ufloat(w >> 22, 5);
                return true;
            case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32: {
                const float s = std::ldexp(1.0f, int(w >> 27) - 15 - 9);
                rgb[0] = float(w & 511u) * s; rgb[1] = float((w >> 9) & 511u) * s; rgb[2] = float((w >> 18) & 511u) * s;
                return true;
            }
            case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_A2R10G10B10_UNORM_PACK32: {
                const bool bgr = f == VK_FORMAT_A2R10G10B10_UNORM_PACK32;
                const float v[3] = {float(w & 1023u) / 1023.f, float((w >> 10) & 1023u) / 1023.f, float((w >> 20) & 1023u) / 1023.f};
                for (int i = 0; i < 3; ++i) rgb[i] = v[bgr ? 2 - i : i];
                return true;
            }
            case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_B8G8R8A8_SRGB: {
                const bool bgra = f == VK_FORMAT_B8G8R8A8_UNORM || f == VK_FORMAT_B8G8R8A8_SRGB;
                for (int i = 0; i < 3; ++i) rgb[i] = p[bgra ? 2 - i : i] / 255.f;
                return true;
            }
            default: return false;
        }
    }
    bool diag_make(DiagSlot& d) {
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = kDiagStride * (1 + 4 * kDiagPoints); bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (vkCreateBuffer(handles.device, &bi, nullptr, &d.buffer) != VK_SUCCESS) return false;
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(handles.device, d.buffer, &req);
        VkPhysicalDeviceMemoryProperties mem{};
        vkGetPhysicalDeviceMemoryProperties(handles.physical, &mem);
        const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        uint32_t type = ~0u;
        for (uint32_t i = 0; i < mem.memoryTypeCount && type == ~0u; ++i)
            if ((req.memoryTypeBits & (1u << i)) && (mem.memoryTypes[i].propertyFlags & want) == want) type = i;
        if (type == ~0u) return false;
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size; ai.memoryTypeIndex = type;
        VkEventCreateInfo ei{VK_STRUCTURE_TYPE_EVENT_CREATE_INFO};
        return vkAllocateMemory(handles.device, &ai, nullptr, &d.memory) == VK_SUCCESS &&
               vkBindBufferMemory(handles.device, d.buffer, d.memory, 0) == VK_SUCCESS &&
               vkMapMemory(handles.device, d.memory, 0, VK_WHOLE_SIZE, 0, &d.mapped) == VK_SUCCESS &&
               vkCreateEvent(handles.device, &ei, nullptr, &d.done) == VK_SUCCESS;
    }
    void diag_free(DiagSlot& d) {
        if (d.mapped) vkUnmapMemory(handles.device, d.memory);
        if (d.buffer) vkDestroyBuffer(handles.device, d.buffer, nullptr);
        if (d.memory) vkFreeMemory(handles.device, d.memory, nullptr);
        if (d.done) vkDestroyEvent(handles.device, d.done, nullptr);
        d = DiagSlot{};
    }
    // The slots the GPU has filled into the log; then this frame's slot, when this frame is one to log.
    void diag_begin(const renodx::Settings& rs, const Session::RenoDXFrame& rf, bool reset) {
        diag_slot = nullptr;
        if (!diag_on()) return;
        for (DiagSlot& d : diag) {
            if (!d.pending || vkGetEventStatus(handles.device, d.done) != VK_EVENT_SET) continue;
            float mean[5]{};
            const uint32_t count[5] = {1, kDiagPoints, kDiagPoints, kDiagPoints, kDiagPoints};
            for (int k = 0; k < 5; ++k) {
                if (!d.have[k]) continue;
                const auto* base = static_cast<const uint8_t*>(d.mapped) + kDiagStride * (k == 0 ? 0 : 1 + (k - 1) * kDiagPoints);
                double sum = 0;
                for (uint32_t n = 0; n < count[k]; ++n) {
                    float c[3]{};
                    if (!diag_texel(d.format[k], base + kDiagStride * n, c)) { d.have[k] = false; break; }
                    sum += k == 0 ? c[0] : 0.2126 * c[0] + 0.7152 * c[1] + 0.0722 * c[2];
                }
                mean[k] = float(sum / count[k]);
            }
            char v[5][24];
            for (int k = 0; k < 5; ++k) {
                if (d.have[k]) std::snprintf(v[k], sizeof v[k], "%.5g", double(mean[k]));
                else std::snprintf(v[k], sizeof v[k], "-");
            }
            log("[nr] diag frame %llu: style %u intensity %.2f%s | pre-exposure %.5g exposure scale %.4g exposure texel %s "
                "(format %d) | mean luminance: frame in %s, network in %s, network out %s, frame out %s (formats %d %d %d %d)",
                static_cast<unsigned long long>(d.frame), d.style, double(d.intensity), d.reset ? " reset" : "",
                double(d.pre), double(d.scale), v[0], int(d.format[0]), v[1], v[2], v[3], v[4], int(d.format[1]),
                int(d.format[2]), int(d.format[3]), int(d.format[4]));
            vkResetEvent(handles.device, d.done);
            d.pending = false;
        }
        ++diag_frame;
        if (rs.style != diag_style || rs.intensity != diag_intensity) {
            if (diag_style != ~0u)
                log("[nr] diag frame %llu: style %u -> %u, intensity %.2f -> %.2f",
                    static_cast<unsigned long long>(diag_frame), diag_style, rs.style, double(diag_intensity),
                    double(rs.intensity));
            diag_style = rs.style;
            diag_intensity = rs.intensity;
            diag_burst_until = diag_frame + 240;
        }
        if (diag_frame % 30 != 0 && diag_frame > diag_burst_until) return;
        if (diag.empty()) diag.resize(kDiagSlots);
        for (DiagSlot& d : diag) {
            if (d.pending) continue;
            if (!d.buffer && !diag_make(d)) { diag_free(d); continue; }
            d.frame = diag_frame; d.style = rs.style; d.intensity = rs.intensity;
            d.pre = rf.pre_exposure; d.scale = rf.exposure_scale; d.reset = reset;
            for (bool& h : d.have) h = false;
            diag_slot = &d;
            return;
        }
    }
    // `image` (in `layout`, last used by `stage` / `access`): texel (0,0) (k 0) or the 8 x 8 grid (k 1..4) into this
    // frame's slot, and back to `layout`.
    void diag_copy(VkCommandBuffer cmd, int k, VkImage image, VkFormat format, uint32_t w, uint32_t h, VkImageUsageFlags usage,
                   VkImageLayout layout, VkPipelineStageFlags stage, VkAccessFlags access) {
        if (!diag_slot || !image || !w || !h || !diag_bytes(format) || (usage && !(usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)))
            return;
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.image = image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.oldLayout = layout; b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b.srcAccessMask = access; b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(cmd, stage, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        VkBufferImageCopy regions[kDiagPoints]{};
        const uint32_t n = k == 0 ? 1 : kDiagPoints;
        for (uint32_t i = 0; i < n; ++i) {
            VkBufferImageCopy& r = regions[i];
            r.bufferOffset = kDiagStride * (k == 0 ? 0 : 1 + (k - 1) * kDiagPoints + i);
            r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            if (k) r.imageOffset = {int32_t((2 * (i % 8) + 1) * w / 16), int32_t((2 * (i / 8) + 1) * h / 16), 0};
            r.imageExtent = {1, 1, 1};
        }
        vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, diag_slot->buffer, n, regions);
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL; b.newLayout = layout;
        b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT; b.dstAccessMask = access;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, stage | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0,
                             nullptr, 0, nullptr, 1, &b);
        diag_slot->format[k] = format;
        diag_slot->have[k] = true;
    }
    void diag_end(VkCommandBuffer cmd) {
        if (!diag_slot) return;
        VkBufferMemoryBarrier bb{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        bb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; bb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        bb.srcQueueFamilyIndex = bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bb.buffer = diag_slot->buffer; bb.size = VK_WHOLE_SIZE;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &bb, 0, nullptr);
        vkCmdSetEvent(cmd, diag_slot->done, VK_PIPELINE_STAGE_TRANSFER_BIT);
        diag_slot->pending = true;
        diag_slot = nullptr;
    }
    // (a stage's frame reuse goes with it: its anchored answers belong to that stage's histories)
    struct RenoDXRetired { std::unique_ptr<renodx::Stage> stage; uint64_t call; std::chrono::steady_clock::time_point at;
                           std::unique_ptr<frame_reuse::Stage> reuse; };
    std::vector<RenoDXRetired> renodx_retired;
    void retire_stage(std::unique_ptr<renodx::Stage> stage, std::unique_ptr<frame_reuse::Stage> reuse = {}) {
        if (reuse) reuse->cancel();
        if (stage || reuse) renodx_retired.push_back({std::move(stage), calls, std::chrono::steady_clock::now(), std::move(reuse)});
    }
    uint64_t last_advanced_present=0;
    void advance_terminal(VkCommandBuffer cmd) {
        auto* at = frame_pair::PresentAge::active;
        if (!at || at->id==last_advanced_present) return;
        last_advanced_present=at->id;
        const auto advance = [&](auto& entries) {
            for (auto& item : entries) {
                auto& r = item.second.reuse;
                if (r && r->pending() && r->can_flush_on(handles.device, access.family)) r->advance(cmd);
            }
        };
        advance(renodx);
        advance(w2);
    }
    void replace_stage(RenoDXEntry& e) {
        retire_stage(std::move(e.rest));   // (the stacked arrangement's passes 2..: made again with the stage)
        if (e.reuse && e.reuse->pending()) {
            // The next record drains this pair before it can schedule another tail for this feature.
            e.finishing_stage = std::move(e.stage);
            e.finishing_reuse = std::move(e.reuse);
        } else {
            retire_stage(std::move(e.stage), std::move(e.reuse));
        }
    }
    bool finish_replacement(RenoDXEntry& e, VkCommandBuffer cmd) {
        if (!e.finishing_reuse) return true;
        const bool compatible = cmd && e.finishing_reuse->can_flush_on(handles.device, access.family);
        if (compatible) e.finishing_reuse->flush(cmd);
        retire_stage(std::move(e.finishing_stage), std::move(e.finishing_reuse));
        return compatible;
    }
    frame_reuse::Stage* reuse_stage(VkCommandBuffer cmd, RenoDXEntry& e, const renodx::StageFrame& sf,
                                    const renodx::Settings& rs, bool neutral, const char* blocked, bool scrgb);
    // The same for any layer's ReuseFields: `legacy` its Passes legacy, `equal` its settings' compare (a change restarts it).
    template <class S, class Equal>
    frame_reuse::Stage* reuse_stage_for(VkCommandBuffer cmd, ReuseFields<S>& e, const renodx::StageFrame& sf, const S& rs,
                                        bool neutral, const char* blocked, bool scrgb, Equal equal, bool kernel=false);
    bool renodx_runtime(const Controls& controls, uint32_t w, uint32_t h, Controls* c);
    void renodx_ordinary_extent(uint64_t feature, uint32_t w, uint32_t h, uint32_t guide_w, uint32_t guide_h,
                                const renodx::Settings& settings, uint32_t* nw, uint32_t* nh);
    void renodx_extent(uint64_t feature, uint32_t w, uint32_t h, uint32_t guide_w, uint32_t guide_h,
                       const renodx::Settings& settings, uint32_t* nw, uint32_t* nh);
    // cap_w / cap_h: the most the frame may be (a dynamic resolution: the game's guides' allocation; 0 the frame's own)
    renodx::Stage* renodx_stage(uint64_t feature, uint32_t w, uint32_t h, uint32_t nw, uint32_t nh, VkFormat format,
                                const Session::RenoDXFrame& rf, uint32_t cap_w = 0, uint32_t cap_h = 0);
    bool record_renodx(VkCommandBuffer cmd, renodx::Stage& stage, const ColourFrame& colour, const ColourFrame& output,
                       EngineFrame engine, const Controls& c, const Session::RenoDXFrame& rf,
                       const ColourFrame* exposure = nullptr);
    void free_retired_stages() {
        const auto now = std::chrono::steady_clock::now();
        for (size_t i = renodx_retired.size(); i-- > 0;)
            if (calls - renodx_retired[i].call > kRetireCalls && now - renodx_retired[i].at > kRetireTime &&
                (!renodx_retired[i].stage || renodx_retired[i].stage->recordings_done()) &&
                (!renodx_retired[i].reuse || renodx_retired[i].reuse->recordings_done())) {
                if (renodx_retired[i].reuse)
                    log("[nr] frame reuse's %llu MiB freed", (unsigned long long)(renodx_retired[i].reuse->image_bytes() >> 20));
                renodx_retired.erase(renodx_retired.begin() + std::ptrdiff_t(i));
            }
    }
    // The entry in `cache` the run paths are using. Raw, because the cache owns
    // them; null until the first build lands.
    Runtime* runtime{};
    uint32_t width{}, height{};
    VkFormat format{VK_FORMAT_UNDEFINED};
    DeviceHandles handles{};
    // Our own render-resolution image, handed to the upscaler in place of the
    // game's colour. Owned as a D3D12 resource so the upscaler can take it, and
    // used as a VkImage so the network can write it - the same allocation seen
    // from both sides, which is the whole advantage of being inside vkd3d.
    ID3D12Resource* output{};
    ResourceHandle output_vk{};
    bool failed{};   // one hard failure disables the session rather than retrying into a crash
    bool typeless_noted{};
    float history_strength{1.0f};

    // A Vulkan game has no D3D12 allocation to borrow, so the output is ours.
    // Our own command buffer, for the paths that are not handed one.
    VkCommandPool pool{};
    VkCommandBuffer own_cmd{};
    // (run_d3d11) an unsplit frame reuse network run's further parts (PresentPieces): command buffers of `pool`, made when first
    // wanted, submitted after own_cmd, each alone (own_fence on the last: wait_for_own_cmd covers them)
    std::vector<VkCommandBuffer> own_pieces;
    std::vector<VkFence> own_marks;   // (run_d3d11's staged submission: vk_submit_parts_staged; own_fence comes after them)
    // Building the runtime uploads the weights, which is a submit, not a
    // recording. Every path therefore has to find a queue before it can build
    // anything - the earlier code passed VK_NULL_HANDLE here and the runtime
    // rejects that outright, so no path had ever built a network.
    QueueAccess access{};
    ID3D12CommandQueue* owned_queue{};
    // DXVK's interop device, held for the life of the session: the queue lock
    // closures call into it every frame.
    IDXGIVkInteropDevice* dxvk{};
    // record_raw_d3d11's ring (its own pool on DXVK's queue family)
    static constexpr int kRaw11 = 4;
    VkCommandPool raw11_pool{};
    VkCommandBuffer raw11_cmd[kRaw11]{};
    VkFence raw11_fence[kRaw11]{};
    int raw11_slot = 0;
    bool dxvk_setup(IUnknown* device);   // DXVK's Vulkan handles and submission queue, once: run_d3d11 / record_raw_d3d11
    // ReShade's Vulkan path (Session::run_waiting_parts): frame reuse's parts waiting from the Present before run first, in
    // lists of the session's on ReShade's queue (its own list cannot take a secondary list); the stages made then submit so
    bool own_part_lists = false, part_said = false;
    VkQueue part_queue{};
    uint32_t part_family = UINT32_MAX;
    uint64_t parts_present = UINT64_MAX;
    static constexpr int kPartLists = 4;
    VkCommandPool part_pool{};
    VkCommandBuffer part_cmd[kPartLists]{};
    VkFence part_fence[kPartLists]{};
    int part_slot = 0;
    bool submit_part(const std::function<void(VkCommandBuffer)>& record);
    // The ReShade route (Session::pieces_on_queue): an unsplit frame reuse network run's parts after its first (which is in
    // ReShade's list) in lists of the session's, submitted on ReShade's queue right after the run - ReShade's list flushed
    // first - each alone (QueuePiecesRun). A ring of slots, each used again once its last part ran.
    struct QueuePieces { VkQueue vk{}; uint32_t vk_family = UINT32_MAX; ID3D12CommandQueue* d3d12{}; std::function<void()> flush; } qp;
    static constexpr int kQpSlots = 4;
    VkCommandPool qp_pool{};
    uint32_t qp_pool_family = UINT32_MAX;
    std::vector<VkCommandBuffer> qp_vk[kQpSlots], qp_vk_parts;
    VkFence qp_fence[kQpSlots]{};
    std::vector<VkFence> qp_marks[kQpSlots];   // (the staged submission's: vk_submit_parts_staged; each before its slot's fence)
    std::vector<D3d12PieceList> qp_d3d12[kQpSlots];
    std::vector<ID3D12GraphicsCommandList*> qp_d3d12_parts;
    ID3D12Device* qp_d3d12_device{};
    ID3D12Fence* qp_d3d12_fence{};
    HANDLE qp_event{};
    uint64_t qp_d3d12_value = 0, qp_d3d12_done[kQpSlots]{};
    int qp_slot = 0;
    bool qp_said = false;
    bool qp_vk_slot();                          // the slot's ring made and its last use done (Vulkan)
    bool qp_d3d12_slot(ID3D12Device* device);   // ... (D3D12)
    void qp_release();
    struct QueuePiecesRun {   // around a run entry: the parts handed out, then (at its end) submitted
        Impl& s;
        ID3D12Device* device;
        PresentPieces pieces;
        std::optional<PiecesOn> on;
        bool active = false;
        QueuePiecesRun(Impl& impl, ID3D12Device* d3d12_device);
        ~QueuePiecesRun();
    };

    VkImage vk_output{};
    VkImageView vk_output_view{};
    VkDeviceMemory vk_output_memory{};
    uint32_t vk_w{}, vk_h{};
    VkFormat vk_format{VK_FORMAT_UNDEFINED};

    // The one thing vkd3d-proton cannot be told any other way: that the compute
    // bind point of its command buffer no longer holds the pipeline it thinks it
    // does. See `forget_bound_pipeline` below for the whole story; these three
    // objects exist only to give it a ClearUAV to run.
    ID3D12Resource* invalidator{};
    ID3D12DescriptorHeap* invalidator_cpu_heap{};
    ID3D12DescriptorHeap* invalidator_gpu_heap{};
    bool invalidator_failed{};
    bool ensure_invalidator(ID3D12Device* device);
    void forget_bound_pipeline(ID3D12Device* device, ID3D12GraphicsCommandList* list);
    void release_invalidator();

    bool ensure_output(ID3D12Device* device, uint32_t w, uint32_t h, DXGI_FORMAT dxgi);
    void release_output();
    bool vk_output_valid(uint32_t w, uint32_t h, VkFormat format) const {
        return vk_output && vk_w == w && vk_h == h && vk_format == format;
    }
    bool ensure_vk_output(uint32_t w, uint32_t h, VkFormat format);
    void release_vk_output();
    // The network for a frame of w x h in `format` (it runs the network only; the composition is the caller's).
    // Builds in the background: returns false, with `status` saying so, until
    // the network is ready, and the caller leaves the frame alone meanwhile.
    bool ensure_runtime(const Controls& controls, uint32_t w, uint32_t h, VkFormat format);
    bool ensure_runtime_(const Controls& controls, uint32_t w, uint32_t h, VkFormat format);
    // The background build. Everything the thread needs is copied in; it hands
    // back either a runtime or an error under `build_lock`, and the render
    // thread adopts whichever on its next call.
    // Evicted networks wait here before they are destroyed. run_after and run_present record the network into
    // the game's own command list (vkd3d-proton's command buffer), which the game submits and the GPU runs frames
    // later: a network that served the previous frame can still be read by the GPU when its replacement is
    // adopted (an Optimized layers switch, a resolution change). Destroying it then frees memory under in-flight work
    // and hangs the GPU. Freed after kRetireCalls more evaluations and kRetireTime, far past any frame in flight.
    struct Evicted { std::unique_ptr<Runtime> runtime; uint64_t call; std::chrono::steady_clock::time_point at; };
    std::vector<Evicted> retired;
    uint64_t calls{};   // ensure_runtime calls (one per evaluation)
    static constexpr uint64_t kRetireCalls = 16;
    static constexpr std::chrono::seconds kRetireTime{1};
    void free_retired();
    std::thread build_thread;
    std::mutex build_lock;
    // Background threads whose result is handed over but which may still be ending. The game's thread never waits for
    // one to end: a thread's end runs every module's thread detach under the loader lock, and waiting for that inside
    // the game's frame, with the game's and ReShade's locks held, waits on whatever any other thread of the game does
    // under the loader lock. Each is joined once it has ended (reap_threads, every call), the rest when the session goes.
    std::vector<std::thread> ending_threads;
    void let_end(std::thread& t) {
        if (t.joinable()) ending_threads.push_back(std::move(t));
    }
    // A std::thread's Win32 handle under either of mingw's thread models: win32 (the native handle is the HANDLE; the
    // x86_64 toolchain) or posix (winpthreads: a pthread_t, whose HANDLE pthread_gethandle gives; the i686 toolchain).
    static HANDLE os_handle(std::thread& t) {
#ifdef WIN_PTHREADS_H
        return static_cast<HANDLE>(pthread_gethandle(t.native_handle()));
#else
        return reinterpret_cast<HANDLE>(t.native_handle());
#endif
    }
    void reap_threads() {
        for (size_t i = ending_threads.size(); i-- > 0;) {
            std::thread& t = ending_threads[i];
            const HANDLE h = os_handle(t);
            if (!h || WaitForSingleObject(h, 0) != WAIT_OBJECT_0) continue;   // still running (or not known: kept)
            t.join();
            ending_threads.erase(ending_threads.begin() + long(i));
        }
    }
    bool building{}, build_done{};
    bool build_whole{};          // the build in the background is a whole one (not from a parked network's memory)
    // Memory Guard's estimate, measured on this GPU (need_for): what the last whole build of each network took - its
    // own device-local allocations (nr_vram_ledger.hpp build_totals) - per padded pixel of what it was built for.
    struct Measured { bool valid{}; double weights{}, act_per_px{}, rest_per_px{}; };
    Measured measured[nr::kNetworkChoices];
    double table_scale = 1.0;    // measured / the RDNA4 table, the last build measured: shown for a network not built here yet
    uint32_t build_tag{};   // the build's id in the ledger (nr::vram::BuildScope); 0: not measured (Memory Guard off)
    uint64_t build_bytes[nr::vram::kKinds]{};   // its own allocations still held when it ended (set by the build thread)
    double build_px{};           // padded pixels x capacity the build was made for
    double guess_px(uint32_t w, uint32_t h) const;
    uint64_t need_for(int net, uint32_t w, uint32_t h, bool* on_this_gpu = nullptr) const;
    void measure_build(int net, uint32_t w, uint32_t h);
    uint64_t build_usage0{};     // the process's video memory when it started (0: not known)
    int build_layer{};   // the NR-chain layer whose call started the build
    std::chrono::steady_clock::time_point build_started{};
    // [Network] Model: the network the switch asks for, the one being built, and the one running (Built::net).
    NetworkSwitch net_switch;
    int net_want{}, build_net{}, running_net{-1};
    int call_net{-1};   // Session::set_call_network
    // The network this call wants: an NR-chain layer's own (set_call_network) when the run can serve it,
    // else [Network] Model (the switch, which also takes the hotkey: called on every call either way).
    int wanted_network() {
        const int want = wanted_network_(net_switch.frame(nr::u8::ini_file(root)));
        net_users[want][call_layer] = std::chrono::steady_clock::now();
        return want;
    }
    // Which NR-chain layers (Session::set_call_layer) ran each network lately: act_for never gives a network the
    // activation arena of one another layer still runs (every layer's network its own working memory; a
    // shared one is zero-filled at every turn).
    std::map<int, std::map<int, std::chrono::steady_clock::time_point>> net_users;
    int wanted_network_(int model) {
        // a layer's optimized network: at the level its Layers key says (lower when it cannot run)
        int layer = call_net < 0 || call_net >= nr::kNetworkChoices ? call_net
                  : nr::network_with_levels(call_net, net_switch.file().silver_aardwold_layers, net_switch.file().small_fp8_layers);
        if (layer == nr::kSmallFp8OptimizedUltra && !net_switch.available(layer)) layer = nr::kSmallFp8OptimizedPerformance;
        if (layer == nr::kSmallFp8OptimizedPerformance && !net_switch.available(layer)) layer = nr::kSmallFp8Optimized;
        if (layer == nr::kSilverAardwoldOptimizedUltra && !net_switch.available(layer)) layer = nr::kSilverAardwoldOptimizedPerformance;
        if (layer == nr::kSilverAardwoldOptimizedPerformance && !net_switch.available(layer)) layer = nr::kSilverAardwoldOptimized;
        if (layer == nr::kSilverAardwoldOptimized && !net_switch.available(layer)) layer = nr::kSilverAardwoldOptimizedFp8;
        if (layer < 0 || layer >= nr::kNetworkChoices || layer == model) return model;
        if (net_switch.available(layer)) return layer;
        if (said_unavailable.insert(layer).second)
            log("[nr] a layer's network %s cannot run here (%s); it runs %s", nr::network_label(layer),
                net_switch.reason(layer).c_str(), nr::network_label(model));
        return model;
    }
    std::set<int> said_unavailable;
    // What can run in this run, checked once the game's device is known (NetworkSwitch::unavailable).
    bool availability_checked{};
    // The GPU check_availability found (nr::arch::GpuArch; unknown before it ran): Style Grade Acceleration is RDNA4's
    std::atomic<int> checked_arch{int(nr::arch::GpuArch::unknown)};
    uint32_t native_epoch{};   // g_native_epoch when availability was last checked
    void check_availability();
    void recheck_availability();
    uint32_t build_w{}, build_h{};
    VkFormat build_format{VK_FORMAT_UNDEFINED};
    std::unique_ptr<Runtime> built;
    std::string build_error;
    double build_seconds{};
    // A build that ran out of *host* memory is a moment, not a verdict: the one
    // that failed did so 168 ms after a fullscreen transition, while DXVK was
    // re-making a 4K swapchain and the game was reloading into the same 2 GB.
    // The same build a few seconds later may well fit, so it is retried with a
    // backoff instead of latching `failed` and declining every frame for the
    // rest of the session, which is what used to happen. Every other exception
    // still latches - a device that cannot run this network will not start to.
    bool build_oom{};
    unsigned oom_failures{};
    static constexpr unsigned kOomRetries = 4;
    std::chrono::steady_clock::time_point retry_at{};
    bool motion_point{};     // Session::set_motion_point
    bool keep_caller_state{};   // Session::set_keep_caller_state
    // PresentPieces, set by a run entry for its run: the next part's recording of an unsplit frame reuse network
    // run (the host's, begun), and the one the run ended in once it used parts (the entry goes on there)
    std::function<VkCommandBuffer()> piece_next;
    VkCommandBuffer piece_last{};
    bool unpieced_said = false, pieced_said = false;
    struct PieceScope {   // (piece_next for one run; cleared after it)
        Impl& s;
        PieceScope(Impl& i, std::function<VkCommandBuffer()> next) : s(i) { s.piece_next = std::move(next); s.piece_last = {}; }
        ~PieceScope() { s.piece_next = {}; s.piece_last = {}; }
    };
    // The parts an unsplit network run goes in where the host submits its own work: about kPieceMs of the GPU's time each
    // (the calling layer's own measured network time on its frames with a network run), at most Stage::kMaxPieces; whole
    // until it is measured. From the work's length only - nothing of the display's refresh.
    static constexpr float kPieceMs = 2.0f;
    uint32_t pieces_wanted() const {
        float ms = 0.0f;
        if (const auto a = stage_avg.find(call_layer); a != stage_avg.end()) ms = a->second.net_run_ms;
        if (const auto o = outer_net_run.find(call_layer); o != outer_net_run.end()) ms = std::max(ms, o->second);
        if (!(ms > 0.0f)) return 1u;
        return std::clamp(uint32_t(std::ceil(ms / kPieceMs)), 1u, frame_reuse::Stage::kMaxPieces);
    }
    // One raw-Vulkan recording into the caller's list: through vkd3d-proton's interop begin/end when the caller's
    // state is to be kept (and it can), else the plain command buffer; leave_list then puts vkd3d's view of the list
    // right for what comes after.
    struct Twin;
    // One recording of ours on a D3D12 command list. Through vkd3d-proton: the list's own Vulkan command buffer. On the
    // bridge: a job on our device, run when the game executes the list, which is cut there (nr_pe_d3d12split.hpp):
    // the resources the recording looks up (lookup12) are copied into their twins before the cut, the ones it may have
    // written copied back after it.
    struct Recording {
        ID3D12Device* device = nullptr;
        ID3D12GraphicsCommandList* list = nullptr;
        bool interop = false;
        Impl* impl = nullptr;      // set on the bridge
        bridge::Job* job = nullptr;
        std::shared_ptr<split::Snapshot> state;   // the list's state when the recording began (the continuation's)
        struct Use { ID3D12Resource* resource; D3D12_RESOURCE_STATES state; Twin* twin; bool write; ResourceHandle handle; };
        std::vector<Use> uses;
        bool ended = false;
        // a COMPUTE list recorded into through vkd3d-proton (its Vulkan command buffer runs on a compute queue): blits
        // become compute passes while it is (nrvk::blit); the flag as it was before, put back at the end. Not on the
        // bridge: there the recording is a job on our own device's queue.
        bool compute_only_set = false, compute_only_was = false;
        ~Recording() {
            if (interop) end_interop_recording(device, list);
            if (impl && job && !ended) impl->bridge_abandon(*this);
            if (compute_only_set) nrvk::compute_only_recording() = compute_only_was;
        }
    };
    VkCommandBuffer begin_recording(ID3D12Device* device, ID3D12GraphicsCommandList* list, Recording& rec);
    void leave_list(ID3D12Device* device, ID3D12GraphicsCommandList* list, Recording& rec);
    // A D3D12 resource's Vulkan image for a recording: vkd3d-proton's (colour: colour_handle, else resource_handle), or
    // on the bridge its twin's in VK_IMAGE_LAYOUT_GENERAL, its content copied in.
    ResourceHandle lookup12(Recording& rec, ID3D12Resource* resource, D3D12_RESOURCE_STATES state, bool colour);
    // The bridge's end of a recording: the job closed, the list cut, the written twins copied back. A recording given up
    // (bridge_abandon: an early return) leaves the frame as it came.
    void bridge_finish(Recording& rec);
    void bridge_abandon(Recording& rec);
    // The same for a D3D11 game (or a native D3D10 one: ReShade's D3D10 route): through DXVK the textures' own images
    // and a command buffer of ours on DXVK's queue; on the bridge a job on our device, run between the immediate
    // context's work before and after it (D3D11: a shared fence; D3D10: keyed mutexes), the textures looked up copied
    // into twins first and the written ones back after.
    struct Recording11 {
        IUnknown* device = nullptr;
        ID3D11Device* d11 = nullptr;          // the bridge, D3D11 (held)
        ID3D10Device* d10 = nullptr;          // the bridge, D3D10 (held)
        ID3D11DeviceContext* context = nullptr;
        ID3D11Predicate* predicate11 = nullptr;
        ID3D10Predicate* predicate10 = nullptr;
        BOOL predicate_value = FALSE;
        Impl* impl = nullptr;
        bridge::Job* job = nullptr;
        // `d3d`: the texture as ID3D11Texture2D / ID3D10Texture2D (not held: the caller's for the recording's length)
        struct Use { IUnknown* texture; void* d3d; Twin* twin; bool write; ResourceHandle handle; };
        std::vector<Use> uses;
        bool ended = false;
        bool bridge() const { return d11 || d10; }
        ~Recording11() {
            if (impl && job && !ended) impl->abandon11(*this);
            if (impl) impl->close11(*this);
        }
    };
    // Starts a bridge recording on a native D3D11 / D3D10 device (false with `status`: the frame passes through).
    bool begin11(IUnknown* device, Recording11& rec);
    ResourceHandle lookup11(Recording11& rec, IUnknown* texture, bool write);
    // A D3D11 / D3D10 texture's twin (made if needed) and its Vulkan description; `d3d` the texture as
    // ID3D11Texture2D / ID3D10Texture2D. Null when the bridge does not carry it.
    Twin* twin11(ID3D11Device* d11, ID3D10Device* d10, IUnknown* texture, ResourceHandle* h, void** d3d);
    bool finish11(Recording11& rec);   // the job run between the context's work; false when it did not run
    void abandon11(Recording11& rec);
    void close11(Recording11& rec);    // the predicate put back, the devices released
    std::unique_ptr<Recording11> ext11;   // Session::bridge11_*'s
    std::unique_ptr<Recording> ext12;     // Session::bridge12_*'s
    // PresentPieces (D3D12): the host's further lists a run's parts went into (next_d3d12), each begun as the run's own list
    // was; the run ends in the last one, which leave_list then leaves. On the bridge the parts are the job's own
    // (bridge::Device::piece): the run's list and recording stay the last.
    struct D3d12Pieces {
        std::vector<std::unique_ptr<Recording>> recs;
        ID3D12GraphicsCommandList* last_list;
        Recording* last_rec;
        D3d12Pieces(ID3D12GraphicsCommandList* l, Recording& r) : last_list(l), last_rec(&r) {}
    };
    std::function<VkCommandBuffer()> d3d12_piece_next(ID3D12Device* device, D3d12Pieces& p);
    // PresentPieces (Vulkan): the host's further command buffers (next_vk); the run ends in the last one handed
    std::function<VkCommandBuffer()> vk_piece_next();
    bool ensure_own_command_buffer();
    bool ensure_d3d12_device(ID3D12Device* device);
    // The Vulkan device underneath is vkd3d-proton's, which always enables bufferDeviceAddress.
    bool vkd3d_device = false;

    // ---- the bridge (nr_pe_bridge.hpp): the native D3D runtime, our own Vulkan device ----
    enum class Mode { Unknown, Interop, Bridge };
    Mode mode{Mode::Unknown};
    bridge::Device* bdev{};
    // Twins of the D3D resources a recording reads or writes, both APIs seeing each: the D3D side ours (made shared on
    // the resource's own device), the Vulkan side imported into our device. The resource is copied in when a recording
    // looks it up and copied back after the network when the recording may have written it. Kept from frame to frame by
    // the resource they shadow (matched by pointer and description, so a new resource at an old address is a new twin).
    struct Twin {
        const void* resource{};   // the D3D resource (not held)
        uint32_t width{}, height{};
        DXGI_FORMAT source_format{};
        bool depth{};             // a depth buffer, read through depth12 / depth11 as R32_FLOAT
        bridge::Image image;
        uint64_t used{};          // bridge_runs at its last use
    };
    // A list: a recording keeps pointers to the twins it looked up while it adds or replaces others.
    std::list<Twin> twins;
    Twin* twin_for(const void* resource, uint32_t w, uint32_t h, DXGI_FORMAT source_format, bool depth, DXGI_FORMAT format,
                   ID3D12Device* d12, ID3D11Device* d11, ID3D10Device* d10, std::string* why);
    void sweep_twins();
    bridge::DepthCopyD3D12 depth12;
    bridge::DepthCopyD3D11 depth11;
    bool depth_warned{};
    // Shared images replaced by a resize, freed once nothing can still be using them.
    struct RetiredImage {
        bridge::Image image;
        uint64_t after{};
        uint64_t mark{~0ull};   // the hand-over queue's position once no job of ours could use it
    };
    // Runtimes whose recorded frames were dropped (bridge::Device::on_drop, any thread): their temporal
    // state is reset before their next recording. Shared, so a drop after the session is gone is harmless.
    struct Drops {
        std::mutex m;
        std::set<const void*> runtimes;
    };
    std::shared_ptr<Drops> drops = std::make_shared<Drops>();
    // A bridge job, with any pending drop applied to the networks it may record.
    bridge::Job* begin_job(std::string* why);
    // The job's network for busy() and drop_history: the runtime its recording used.
    void own_job(bridge::Job* job);
    // The ReShade D3D12 route's queue: its own lists and their fence belong to that queue alone.
    ID3D12CommandQueue* own_queue{};
    std::vector<RetiredImage> retired_images;
    uint64_t bridge_runs{};
    uint64_t bridge_runs_logged{};   // bridge_runs at the last "last 10 s" line
    bool decide_mode(bool interop_present);
    bool ensure_bridge(const LUID& luid);
    bool ensure_shared(bridge::Image& image, uint32_t w, uint32_t h, DXGI_FORMAT format, ID3D12Device* d12,
                       ID3D11Device* d11, const char* what, ID3D10Device* d10 = nullptr);
    void sweep_retired_images();
    // The ReShade D3D12 route's own command lists on the game's queue.
    struct OwnList {
        ID3D12CommandAllocator* allocator{};
        ID3D12GraphicsCommandList* list{};
        uint64_t done{};
    };
    std::vector<OwnList> own_lists;
    ID3D12Fence* own_lists_fence{};
    uint64_t own_lists_value{};
    ID3D12GraphicsCommandList* next_own_list(ID3D12Device* device);
    void release_bridge();
    bool fits_in_memory(uint32_t w, uint32_t h, bool quiet = false);   // quiet: no log, no status
    // Session::Impl::memory_guard. False while the network is held off.
    bool memory_guard();
    struct Retired {
        Built entry;
        unsigned frames_left{};
        std::chrono::steady_clock::time_point not_before{};
    };
    std::vector<Retired> retiring;
    std::chrono::steady_clock::time_point guard_next{}, hold_until{};
    unsigned guard_trips{};
    // Make `entry` the one the run paths use. Returns false when there is no
    // such entry.
    bool select_runtime(uint32_t w, uint32_t h, VkFormat format);
    // The running network serves while another builds (an Optimized layers or pass-count switch): it is in use.
    void touch_running() {
        for (auto& e : cache)
            if (e.runtime.get() == runtime) { e.last = std::chrono::steady_clock::now(); e.used = ++use_stamp; }
    }
    bool have_runtime(uint32_t w, uint32_t h) const {
        for (const auto& e : cache) if (e.width == w && e.height == h) return true;
        return false;
    }
    // True when the card can hold another network at this extent. Otherwise the
    // least recently used entry is evicted (one per call) and false is returned:
    // the frame passes through and the build is asked for again later.
    bool make_room(uint32_t w, uint32_t h);
    bool last_ok{true};    // the last ensure_runtime ran the network (State::passed)
    bool said_no_room{};   // make_room: a layer's network waits for room (said once until it gets it)
    // fits_in_memory's refusals, by extent: noted once, then at most every 10 s (it is asked every evaluate while the
    // card is full: a stress test, 2723 lines in 900 frames)
    std::map<uint64_t, std::chrono::steady_clock::time_point> vram_said;
    void drop(size_t index, const char* why = "to make room");
    // Feature ids, handed out by Session::create_feature. Monotonic, never
    // reused, so a stale id can only ever miss.
    uint64_t next_feature{1};
    // NVIDIA's resize semantics (310.9 on an RTX 5090): in that fixture, evaluating at another extent matched the first
    // frame of a newly created feature there. We reset history on a size change based on that measurement. `resized`
    // logs it and remembers the extent (the history itself: FeatureOwners in Runtime::record).
    std::map<uint64_t, std::pair<uint32_t, uint32_t>> feature_extent;
    uint64_t resizes{};
    // The extent each feature last asked a network for, run or not: a size change counts for drs_active even when the
    // frame passes through (the bridge hands the first frame over only once the game's command list can be cut, so
    // `resized` may see a feature's second size first, and the frames waiting for memory record nothing).
    std::map<uint64_t, std::pair<uint32_t, uint32_t>> asked_extent;
    bool resized(uint64_t feature, uint32_t w, uint32_t h) {
        auto& e = feature_extent[feature];
        const bool changed = e.first && (e.first != w || e.second != h);
        if (changed) last_resize = std::chrono::steady_clock::now();
        if (changed && ++resizes <= 8)
            log("[nr] feature #%u: %ux%u -> %ux%u (a new frame size; its network history: carried with Resize History = 1, else restarted)%s",
                unsigned(feature), e.first, e.second, w, h, resizes == 8 ? "; not logged again" : "");
        e = {w, h};
        return changed;
    }
    // One of everything per swapchain image. A binary semaphore may have exactly
    // one pending signal-wait pair, and the present waiting on ours is still
    // outstanding when the next frame is recorded - so a single one reused every
    // frame is undefined, which is what a black screen followed by a crash looks
    // like. Same argument for the command buffer and the fence.
    struct PresentSlot {
        VkCommandBuffer cmd{};
        VkFence fence{};
        VkSemaphore done{};
        bool pending{};
    };
    std::vector<PresentSlot> slots;
    VkCommandPool slot_pool{};
    uint32_t slot_family{~0u};
    bool ensure_slots(uint32_t count);
    bool wait_slot(PresentSlot& slot);
    void release_slots();
    // Resetting a command buffer the GPU is still reading is undefined, and at
    // a 4K working extent the GPU is a long way behind by the time the next
    // frame arrives. One fence, waited on before each reuse.
    VkFence own_fence{};
    uint32_t pool_family{~0u};
    // An extent seen but not yet built for, and how many consecutive frames it
    // has held. See run_present_vulkan.
    uint32_t pending_w{}, pending_h{}, pending_frames{};
    bool own_cmd_pending{};
    bool wait_for_own_cmd();
};

void Session::Impl::release_vk_output() {
    if (vk_output_view) { vkDestroyImageView(handles.device, vk_output_view, nullptr); vk_output_view = VK_NULL_HANDLE; }
    if (vk_output) { vkDestroyImage(handles.device, vk_output, nullptr); vk_output = VK_NULL_HANDLE; }
    if (vk_output_memory) { vkFreeMemory(handles.device, vk_output_memory, nullptr); vk_output_memory = VK_NULL_HANDLE; }
    vk_w = vk_h = 0; vk_format = VK_FORMAT_UNDEFINED;
}

bool Session::Impl::ensure_vk_output(uint32_t w, uint32_t h, VkFormat format) {
    release_vk_output();
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D; ci.format = format; ci.extent = {w, h, 1};
    ci.mipLevels = ci.arrayLayers = 1; ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
               VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(handles.device, &ci, nullptr, &vk_output) != VK_SUCCESS) {
        status = "could not create the render-resolution output image";
        return false;
    }
    VkMemoryRequirements req{}; vkGetImageMemoryRequirements(handles.device, vk_output, &req);
    VkPhysicalDeviceMemoryProperties mem{};
    vkGetPhysicalDeviceMemoryProperties(handles.physical, &mem);
    uint32_t type = mem.memoryTypeCount;
    for (uint32_t i = 0; i < mem.memoryTypeCount; ++i)
        if ((req.memoryTypeBits & (1u << i)) &&
            (mem.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) { type = i; break; }
    if (type == mem.memoryTypeCount) { release_vk_output(); status = "no device-local memory"; return false; }
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    alloc.allocationSize = req.size; alloc.memoryTypeIndex = type;
    if (vkAllocateMemory(handles.device, &alloc, nullptr, &vk_output_memory) != VK_SUCCESS ||
        vkBindImageMemory(handles.device, vk_output, vk_output_memory, 0) != VK_SUCCESS) {
        release_vk_output(); status = "could not back the output image"; return false;
    }
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = vk_output; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vkCreateImageView(handles.device, &vi, nullptr, &vk_output_view) != VK_SUCCESS) {
        release_vk_output(); status = "could not view the output image"; return false;
    }
    vk_w = w; vk_h = h; vk_format = format;
    return true;
}

bool Session::Impl::wait_for_own_cmd() {
    if (!own_cmd_pending || !own_fence) return true;
    // A second is far longer than any frame; reaching it means the device is
    // lost or hung, and continuing to submit into that is how a hang becomes a
    // crash.
    const VkResult r = vkWaitForFences(handles.device, 1, &own_fence, VK_TRUE, 1000000000ull);
    if (r != VK_SUCCESS) {
        status = "the previous neural rendering submit never completed";
        failed = true;
        return false;
    }
    vkResetFences(handles.device, 1, &own_fence);
    own_cmd_pending = false;
    return true;
}

bool Session::Impl::ensure_own_command_buffer() {
    // A pool belongs to one queue family for its whole life. If the family we
    // submit on has changed - and it does, because the queue a game presents on
    // is not necessarily the one we found when looking for a compute queue -
    // the pool has to go with it. Submitting a buffer from another family's pool
    // is invalid and takes the process down.
    if (own_cmd && pool_family != access.family) {
        wait_for_own_cmd();
        if (pool) { vkDestroyCommandPool(handles.device, pool, nullptr); pool = VK_NULL_HANDLE; }
        own_cmd = VK_NULL_HANDLE;
        own_pieces.clear();
    }
    if (own_cmd && own_fence) return true;
    if (!own_cmd) {
        VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pi.queueFamilyIndex = access.family;
        pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        if (vkCreateCommandPool(handles.device, &pi, nullptr, &pool) != VK_SUCCESS) {
            pool = VK_NULL_HANDLE;
            status = "could not create a command pool on the game's device";
            return false;
        }
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = pool; ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ai.commandBufferCount = 1;
        if (vkAllocateCommandBuffers(handles.device, &ai, &own_cmd) != VK_SUCCESS) {
            vkDestroyCommandPool(handles.device, pool, nullptr);
            pool = VK_NULL_HANDLE;
            own_cmd = VK_NULL_HANDLE;
            status = "could not allocate a command buffer";
            return false;
        }
        pool_family = access.family;
    }
    if (own_fence) return true;
    VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vkCreateFence(handles.device, &fi, nullptr, &own_fence) != VK_SUCCESS) {
        own_fence = VK_NULL_HANDLE;
        status = "could not create the fence that paces our own submits";
        return false;
    }
    return true;
}

bool Session::Impl::wait_slot(PresentSlot& slot) {
    if (!slot.pending) return true;
    const VkResult r = vkWaitForFences(handles.device, 1, &slot.fence, VK_TRUE, 1000000000ull);
    if (r != VK_SUCCESS) {
        status = "the previous neural rendering submit never completed";
        failed = true;
        return false;
    }
    vkResetFences(handles.device, 1, &slot.fence);
    slot.pending = false;
    return true;
}

void Session::Impl::release_slots() {
    for (auto& slot : slots) {
        wait_slot(slot);
        if (slot.done) vkDestroySemaphore(handles.device, slot.done, nullptr);
        if (slot.fence) vkDestroyFence(handles.device, slot.fence, nullptr);
    }
    slots.clear();
    if (slot_pool) { vkDestroyCommandPool(handles.device, slot_pool, nullptr); slot_pool = VK_NULL_HANDLE; }
    slot_family = ~0u;
}

bool Session::Impl::ensure_slots(uint32_t count) {
    if (count == 0) count = 1;
    if (slots.size() == count && slot_family == access.family) return true;
    release_slots();

    VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pi.queueFamilyIndex = access.family;
    pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    if (vkCreateCommandPool(handles.device, &pi, nullptr, &slot_pool) != VK_SUCCESS) {
        slot_pool = VK_NULL_HANDLE;
        status = "could not create a command pool on the game's present family";
        return false;
    }
    std::vector<VkCommandBuffer> buffers(count);
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = slot_pool; ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = count;
    if (vkAllocateCommandBuffers(handles.device, &ai, buffers.data()) != VK_SUCCESS) {
        vkDestroyCommandPool(handles.device, slot_pool, nullptr);
        slot_pool = VK_NULL_HANDLE;
        status = "could not allocate the per-image command buffers";
        return false;
    }
    slots.resize(count);
    for (uint32_t i = 0; i < count; ++i) {
        slots[i].cmd = buffers[i];
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        if (vkCreateFence(handles.device, &fi, nullptr, &slots[i].fence) != VK_SUCCESS ||
            vkCreateSemaphore(handles.device, &si, nullptr, &slots[i].done) != VK_SUCCESS) {
            status = "could not create the per-image fence and semaphore";
            release_slots();
            return false;
        }
    }
    slot_family = access.family;
    log("[nr] %u present slots on queue family %u", count, access.family);
    return true;
}

// Will the network fit in what is left of the card?
//
// The activation arena scales with the working extent and it is not small: 1.05
// GB at 1920x1088 and 4.07 GB at 3840x2176 with every value in its own bytes,
// about 500 bytes per pixel; 384 MB and 1.53 GB since values share memory by
// lifetime (nr_graph.cpp `reuse`), about 185 bytes per pixel - and less again
// since 0.0.8.2 (below). NR_ARENA_REUSE=0 turns sharing off. A game at 4K has already taken most of a 16 GB card, so the
// fallback - which runs at output resolution, because it works on the finished
// frame - asks for four gigabytes that are not there. Allocation then fails
// somewhere inside the graph build, or succeeds by evicting the game's own
// resources, and what the player sees is a black frame and a crash.
//
// Refusing with a number in the log is strictly better than either.
//
// The estimate is measured on the player's GPU (need_for, measure_build): each whole build's own allocations, so any
// GPU, driver and network path counts as it is (RDNA3 took more than twice RDNA4's); in this session only (no file).
// The table below is only shown before that; Memory Guard never refuses on it.
// The table (11-05): what one whole build of the network asked for takes - its weights, activation arena, images and
// history - as device memory measured around one build of each network at 1920x1080, 2560x1440 and 3840x2160
// (RX 9070 XT): MiB = fixed + per megapixel of the padded working extent, the line through
// the three, plus a quarter. It was 200 bytes a pixel + 300 MB for every network, from before the 0.0.8.2 memory work
// halved a network's memory: about twice what a build takes now (4K: 1894 MB against 0.8 - 1.0 GB measured), and
// switches were refused while the network left still held its memory. A build from a parked network (its weights
// kept) is not checked here (Runtime::share_for); one whose weights went to RAM is, as a whole build (an upper bound).
// NR_ARENA_REUSE=0 (no sharing in the arena): the old 520 bytes a pixel + 300 MB.
// {fixed MiB, MiB per padded megapixel}: measured on an RX 9070 XT (Mesa 26.2.6, cold builds), MiB at
// 1920x1080 / 2560x1440 / 3840x2160: CC_SMALL_FP8 and _OPTIMIZED 320 / 461 / 806, CC_SILVER_AARDWOLD and OPTIMIZED
// Quality 397 / 569 / 934, OPTIMIZED Balanced 421 / 598 / 978; the least-squares line raised to the highest point.
// Performance and Ultra Performance: Balanced's (the biggest measured). Other GPUs can need much more (RDNA3); the
// first build measured on the GPU takes over.
#define NR_MEM_SMALL 171, 78
#define NR_MEM_ORIGINAL 251, 85
#define NR_MEM_OPT_QUALITY 251, 85
#define NR_MEM_OPT_BALANCED 268, 88
#define NR_MEM_OPT_PERFORMANCE 268, 88
#define NR_MEM_OPT_ULTRA 268, 88
#define NR_MEM_LARGEST 268, 88
struct BuildMemory { double fixed_mib, mib_per_mpx; };
static BuildMemory build_memory(int net) {
    switch (net) {
        case nr::kSmallFp8: case nr::kSmallFp8Optimized: case nr::kSmallFp8OptimizedPerformance:
        case nr::kSmallFp8OptimizedUltra: return {NR_MEM_SMALL};
        case nr::kSilverAardwold: return {NR_MEM_ORIGINAL};
        case nr::kSilverAardwoldOptimizedFp8: return {NR_MEM_OPT_QUALITY};
        case nr::kSilverAardwoldOptimized: return {NR_MEM_OPT_BALANCED};
        case nr::kSilverAardwoldOptimizedPerformance: return {NR_MEM_OPT_PERFORMANCE};
        case nr::kSilverAardwoldOptimizedUltra: return {NR_MEM_OPT_ULTRA};
        default: return {NR_MEM_LARGEST};
    }
}
static uint64_t table_need(int net, uint32_t w, uint32_t h) {
    const double px = double((w + 63) / 64 * 64) * double((h + 63) / 64 * 64);
    const char* e = std::getenv("NR_ARENA_REUSE");
    if (e && *e && std::atoi(e) == 0) return uint64_t(px * 520) + (300ull << 20);
    const BuildMemory m = build_memory(net);
    return uint64_t((m.fixed_mib + m.mib_per_mpx * px / 1e6) * 1.25 * double(1 << 20));
}

// The padded pixels a whole build at w x h is made for, with the room the build will add (start_build's capacity:
// the game's guides' size, or kDrsCapacity while the size moves).
double Session::Impl::guess_px(uint32_t w, uint32_t h) const {
    const double px = double(w) * double(h);
    double capacity = 1.0;
    if (size_hint_px > uint64_t(px * 1.02)) capacity = std::min(4.0, double(size_hint_px) / px * 1.02);
    else if (drs_active()) capacity = kDrsCapacity;
    return double((w + 63) / 64 * 64) * double((h + 63) / 64 * 64) * capacity;
}

// What a whole build of `net` at w x h will take. Measured on this GPU once a build of that network was in this session
// (measure_build): its weights, plus its arena and images per padded pixel (an arena another network already
// holds and lends it is not counted again) - no margin on top (user 11-06: as loose as it can be). Before that: the
// RDNA4 table above, scaled by how far the last build measured on this GPU was from it - shown, never refused on
// (fits_in_memory). `on_this_gpu`: this network's own measurement on this GPU was used.
uint64_t Session::Impl::need_for(int net, uint32_t w, uint32_t h, bool* on_this_gpu) const {
    if (on_this_gpu) *on_this_gpu = false;
    const char* e = std::getenv("NR_ARENA_REUSE");
    if (e && *e && std::atoi(e) == 0) return table_need(net, w, h);
    const bool known = net >= 0 && net < nr::kNetworkChoices && measured[net].valid;
    if (!known) return uint64_t(double(table_need(net, w, h)) * table_scale);
    if (on_this_gpu) *on_this_gpu = true;
    const Measured& m = measured[net];
    const double px = guess_px(w, h);
    double act = m.act_per_px * px;
    if (act_for(net)) act = 0;   // another network's arena is lent to it (loose: its size is not compared)
    return uint64_t(m.weights + act + m.rest_per_px * px);
}

// A whole build adopted: what it took on this GPU becomes `net`'s estimate (need_for).
void Session::Impl::measure_build(int net, uint32_t w, uint32_t h) {
    uint64_t total = 0;
    for (uint64_t b : build_bytes) total += b;
    if (!total || build_px <= 0 || net < 0 || net >= nr::kNetworkChoices) return;
    const double weights = double(build_bytes[nr::vram::kWeights]);
    const double act = double(build_bytes[nr::vram::kActivations]);
    if (weights <= 0) return;   // not a whole build's (the weights came from a parked network)
    Measured& m = measured[net];
    m.weights = weights;
    // an arena of its own (none when another network's was lent to it: then the last one measured, or the biggest rate
    // of another network)
    if (act > 0) m.act_per_px = act / build_px;
    else if (!m.valid)
        for (const auto& o : measured) m.act_per_px = std::max(m.act_per_px, o.act_per_px);
    m.rest_per_px = (double(total) - weights - act) / build_px;
    m.valid = true;
    if (act > 0) {   // a whole build with its own arena, as the table's
        table_scale = std::clamp(double(total) / double(table_need(net, w, h)) * 1.25, 0.5, 4.0);
    }
}

bool Session::Impl::fits_in_memory(uint32_t w, uint32_t h, bool quiet) {
    if (!net_switch.file().memory_guard) return true;   // [Network] Memory Guard = 0: nothing of it runs
    // A whole build of the network asked for (need_for: measured on this GPU - RDNA3's FP16 twins of the arena and the
    // weights included). A network never built on this GPU is built and measured: no refusal on a guess.
    bool here = false;
    const uint64_t need = need_for(net_want, w, h, &here);
    const char* source = here ? "measured on this GPU" : "not measured on this GPU yet: built, then measured";

    const MemoryState m = read_memory(handles.physical);
    const bool short_of = here && m.vram_known && need > m.vram_free;
    if (quiet) return !short_of;
    if (short_of) {
        char message[320];
        std::snprintf(message, sizeof message,
                      "the network needs about %.0f MB at %ux%u (measured on this GPU) and only %.0f MB of video memory "
                      "is free; not building it. Running the network before the upscaler (a smaller extent) makes "
                      "room; Memory Guard off builds it anyway.",
                      mb(need), w, h, mb(m.vram_free));
        status = message;
        const auto now = std::chrono::steady_clock::now();
        auto& said = vram_said[uint64_t(w) << 32 | h];
        if (said == std::chrono::steady_clock::time_point{} || now - said >= std::chrono::seconds(10)) {
            said = now;
            events::note(events::kResidency, "%s", message);
        }
        return false;
    }
    vram_said.erase(uint64_t(w) << 32 | h);   // (a later refusal is noted at once)
    log("[nr] %ux%u needs about %.0f MB (%s); free: VRAM %.0f MB, commit %.0f MB", w, h, mb(need), source,
        mb(m.vram_free), mb(m.commit_free));
    return true;
}


// **The running network steps aside when the machine runs short.** Checked at
// most twice a second. The game grows after the build was admitted - loading a
// zone, a resize, another program - and at the limit it is the game that gets
// the failed allocation. So once the process is over its budget every resident network
// is retired: taken out of use at once (frames pass through) and destroyed a
// few frames later, when nothing the GPU still has in flight can reference it
// (on the paths that record into the game's command list there is no fence of
// ours to wait on). A rebuild then has to pass fits_in_memory with its reserves,
// and not before a hold that doubles each time, so a machine that stays short
// is not rebuilt into again and again.
bool Session::Impl::memory_guard() {
    const auto now = std::chrono::steady_clock::now();
    // Retired networks, destroyed once they are surely idle.
    for (auto it = retiring.begin(); it != retiring.end();) {
        if (it->frames_left) --it->frames_left;
        // On the bridge, not while a recorded or running frame of ours still uses it.
        if (!it->frames_left && now >= it->not_before &&
            !(bdev && bdev->busy(it->entry.runtime.get()))) {
            wait_for_own_cmd();
            it = retiring.erase(it);
        } else {
            ++it;
        }
    }
    if (!net_switch.file().memory_guard) {   // [Network] Memory Guard = 0: nothing of it, a hold from when it was on ends
        hold_until = {}; guard_trips = 0;
        return true;
    }
    if (now < guard_next) return now >= hold_until;
    guard_next = now + std::chrono::milliseconds(500);
    if (cache.empty() && parked.empty()) return now >= hold_until;
    const MemoryState m = read_memory(handles.physical);
    if (!(m.vram_known && m.vram_free == 0)) return now >= hold_until;   // at or over its budget only

    const unsigned hold = std::min(10u << std::min(guard_trips, 4u), 160u);
    ++guard_trips;
    log("[nr] memory is running out (VRAM %.0f MB free of %.0f, commit %.0f MB free of %.0f): "
        "the network steps aside for %u s; %u network(s) released, %u parked one(s) freed",
        mb(m.vram_free), mb(m.vram_budget), mb(m.commit_free), mb(m.commit_limit), hold,
        unsigned(cache.size()), unsigned(parked.size()));
    // The networks kept for a switch back ([Network] Residency) go as well: their memory (video memory, or RAM, which
    // WDDM charges to commit too) is held by their cores and freed with the last runtime of each.
    parked.clear();
    for (auto& e : cache) {
        Retired r;
        r.entry = std::move(e);
        r.frames_left = 16;
        r.not_before = now + std::chrono::seconds(2);
        retiring.push_back(std::move(r));
    }
    cache.clear();
    runtime = nullptr; width = height = 0;
    hold_until = now + std::chrono::seconds(hold);
    return false;
}

bool Session::Impl::select_runtime(uint32_t w, uint32_t h, VkFormat format) {
    for (auto& e : cache) {
        if (e.runtime->stale()) continue;   // its images belong to a later runtime (dropped by trim_cache)
        if (e.width != w || e.height != h || e.format != format) continue;
        if (e.net != net_want) continue;   // [Network] Model: the network the switch asks for
        e.used = ++use_stamp;
        const auto now = std::chrono::steady_clock::now();
        if (runtime != e.runtime.get()) {
            const bool stale = e.last != std::chrono::steady_clock::time_point{} && now - e.last > kStaleHistory;
            if (stale) e.runtime->forget_history();
            // Said when a runtime comes back, not on every change: the NR chain's layers take turns every frame.
            if (e.last == std::chrono::steady_clock::time_point{} || now - e.last > std::chrono::seconds(1))
                log("[nr] runtime cache hit: %ux%u, %u built, %u live features%s", e.width, e.height,
                    unsigned(cache.size()), e.runtime->live_features(), stale ? ", history started afresh" : "");
        }
        e.last = now;
        e.layers[call_layer] = now;
        runtime = e.runtime.get();
        width = e.width; height = e.height; this->format = e.format;
        running_net = e.net;
        return true;
    }
    return false;
}

void Session::Impl::drop(size_t index, const char* why) {
    auto& e = cache[index];
    events::note(events::kResidency, "evicting the %ux%u network %s", e.width, e.height, why);
    if (runtime == e.runtime.get()) { runtime = nullptr; width = height = 0; }
    // Nothing of ours may still be reading it. On the paths that submit for
    // themselves this waits on our own fence; on the paths that record into the
    // game's command list the game's frames in flight may still hold it, so it
    // is not destroyed here but retired (see Retired).
    wait_for_own_cmd();
    retired.push_back({std::move(e.runtime), calls, std::chrono::steady_clock::now()});
    cache.erase(cache.begin() + long(index));
}

void Session::Impl::free_retired() {
    const auto now = std::chrono::steady_clock::now();
    for (size_t i = retired.size(); i-- > 0;) {
        if (calls - retired[i].call < kRetireCalls || now - retired[i].at < kRetireTime || !retired[i].runtime->recordings_done()) continue;
        // On the bridge a recorded frame runs when its command list does, which the game decides: not
        // while one that uses this network is recorded and not yet run, or still running.
        if (bdev && bdev->busy(retired[i].runtime.get())) continue;
        { std::lock_guard<std::mutex> guard(drops->m); drops->runtimes.erase(retired[i].runtime.get()); }
        retired.erase(retired.begin() + long(i));
        events::note(events::kResidency, "evicted network freed");
    }
    for (size_t i = ones_retired.size(); i-- > 0;)
        if (calls - ones_retired[i].call >= kRetireCalls && now - ones_retired[i].at >= kRetireTime &&
            ones_retired[i].runtime->recordings_done())
            ones_retired.erase(ones_retired.begin() + long(i));
}

bool Session::Impl::vram(Vram& v) const {
    VkPhysicalDeviceMemoryBudgetPropertiesEXT budget{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
    VkPhysicalDeviceMemoryProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2};
    props.pNext = &budget;
    if (!handles.physical) return false;
    vkGetPhysicalDeviceMemoryProperties2(handles.physical, &props);
    const auto& mem = props.memoryProperties;
    nr::vram::memory_types(mem);   // which of our allocations are video memory (NR Control's breakdown)
    v = {};
    for (uint32_t i = 0; i < mem.memoryHeapCount; ++i) {
        if (!(mem.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) || mem.memoryHeaps[i].size <= v.heap) continue;
        // a driver may report a budget above the heap (llama.cpp's ggml-vulkan clamps it the same way)
        v.heap = mem.memoryHeaps[i].size;
        v.budget = budget.heapBudget[i] ? std::min(budget.heapBudget[i], v.heap) : v.heap;
        v.usage = budget.heapUsage[i];
    }
    // NR_DEBUG_VRAM_BUDGET=<MiB> (tests): a smaller budget, to see Residency under pressure
    static const uint64_t debug_budget = [] {
        char e[24] = {};
        const DWORD n = GetEnvironmentVariableA("NR_DEBUG_VRAM_BUDGET", e, sizeof e);
        return n && n < sizeof e ? uint64_t(std::atoll(e)) << 20 : 0ull;
    }();
    if (debug_budget && v.heap) v.budget = std::min(v.budget, debug_budget);
    return v.heap != 0;
}

void Session::Impl::park(size_t index, const char* why) {
    const void* net = cache[index].runtime->network_id();
    bool held = false;
    for (const auto& p : parked) held |= core_network(*p.core) == net;
    if (!held) {
        const Built& e = cache[index];
        if (auto core = e.runtime->share_for(e.width, e.height)) {
            release_image_heap(*core);
            Parked p;
            p.core = std::move(core);
            p.format = e.format; p.net = e.net; p.width = e.width; p.height = e.height; p.last = e.last;
            parked.push_back(std::move(p));
            events::note(events::kResidency, "%s at %ux%u parked: its weights stay, its runtimes and images go %s", nr::network_label(e.net),
                e.width, e.height, why);
        }
    }
    for (size_t i = cache.size(); i-- > 0;)
        if (cache[i].runtime->network_id() == net) drop(i, why);
}

bool Session::Impl::ram_short() {
    MEMORYSTATUSEX m{};
    m.dwLength = sizeof m;
    if (!GlobalMemoryStatusEx(&m) || !m.ullTotalPhys) return false;
    return m.ullAvailPhys < std::max<uint64_t>(2ull << 30, m.ullTotalPhys / 10);
}

bool Session::Impl::start_offload(Parked& p) {
    // not while a build runs: it may be making a runtime from this very network (a parked one asked for again)
    if (offloading || building || network_offloaded(*p.core)) return false;
    const void* net = core_network(*p.core);
    for (const auto& r : retired)
        if (r.runtime && r.runtime->network_id() == net) return false;   // its frames may still be in flight
    // (a stacked arrangement's pass-1 runtime runs on its weights too, held or given up)
    for (const auto& r : ones_retired)
        if (r.runtime && r.runtime->network_id() == net) return false;
    for (const auto& [k, e] : renodx)
        if (e.one && e.one->network_id() == net) return false;
    for (const auto& [k, e] : w2)
        if (e.one && e.one->network_id() == net) return false;
    offloading = p.core;
    offload_done = false;
    const HostDevice host = make_host();
    const QueueAccess access_copy = access;
    const auto core = p.core;
    offload_weights.clear();
    offload_thread = std::thread([this, host, access_copy, core] {
        // the read-back only: nothing of the network changes on this thread (poll_offload releases it)
        HostDevice locked = host;
        locked.queue_lock = access_copy.lock_quiet;
        locked.queue_unlock = access_copy.unlock_quiet;
        bool ok = false;
        try { ok = download_network_weights(locked, *core, offload_weights); } catch (...) { ok = false; }
        offload_ok = ok;
        offload_done = true;
    });
    return true;
}

void Session::Impl::poll_offload() {
    if (!offloading || !offload_done) return;
    let_end(offload_thread);
    if (offload_ok) {
        release_network(*offloading, std::move(offload_weights));
        offload_ok = network_offloaded(*offloading);
    }
    offload_weights.clear();
    for (const auto& p : parked)
        if (p.core == offloading)
            events::note(events::kResidency, "%s at %ux%u: %s", nr::network_label(p.net), p.width, p.height,
                offload_ok ? "its weights moved to RAM, its video memory freed" : "its weights could not be moved to RAM");
    if (!offload_ok)   // not tried again: freed instead
        for (size_t i = parked.size(); i-- > 0;)
            if (parked[i].core == offloading) parked.erase(parked.begin() + long(i));
    offloading.reset();
}

// What residency() decided, for NR Control (nr_pe_events.hpp): every network held, where it is, the budget and why.
void Session::Impl::publish_residency(int mode, bool nr_off) {
    events::Residency r;
    r.mode = mode;
    if (Vram v; vram(v)) {
        r.budget = v.budget; r.usage = v.usage; r.heap = v.heap;
        r.reserve = std::max<uint64_t>(1ull << 30, v.heap / 10);
    }
    for (const auto& e : cache)
        r.nets.push_back({e.net, e.net == running_net && !nr_off ? 1 : 2, e.width, e.height});
    for (const auto& p : parked)
        r.nets.push_back({p.net, p.core == offloading ? 3 : network_offloaded(*p.core) ? 4 : 2, p.width, p.height});
    if (offloading) {
        for (const auto& p : parked)
            if (p.core == offloading) r.status = std::string("moving ") + nr::network_label(p.net) + "'s weights to RAM";
    } else if (building) {
        r.status = std::string("building ") + (build_net >= 0 ? nr::network_label(build_net) : "a network");
    }
    r.reason = residency_why;
    if (width && height && net_switch.file().memory_guard) {   // fits_in_memory's estimate (Memory Guard on only)
        r.need_w = width; r.need_h = height;
        r.need = need_for(net_want, width, height);
    }
    events::publish(std::move(r));
}

void Session::Impl::residency(bool switched, bool nr_off) {
    const auto now = std::chrono::steady_clock::now();
    residency_checked = now;
    poll_offload();
    const int mode = net_switch.file().residency;   // 0 auto, 1 resident, 2 offload, 3 minimal
    struct Publish { Impl* m; int mode; bool nr_off; ~Publish() { m->publish_residency(mode, nr_off); } } publish{this, mode, nr_off};
    // Of another kind and not used for a second: right after a switch the left network may still serve a feature whose
    // new network is not built yet (net_only, touch_running).
    auto inactive = [&](const Built& e) { return nr_off || (e.net != running_net && now - e.last > std::chrono::seconds(1)); };
    if (mode == 1) return;
    if (mode == 3) {
        for (size_t i = cache.size(); i-- > 0;)
            if (inactive(cache[i]))
                drop(i, nr_off ? "(NR off; [Network] Residency frees it)" : "(another network runs; [Network] Residency frees it)");
        if (!parked.empty() && !offloading) { parked.clear(); events::note(events::kResidency, "parked networks freed ([Network] Residency)"); }
        return;
    }
    // offload and auto: a network of another kind is parked at once (its runtimes and images are of no use until it runs
    // again, and its history restarts then anyway); with NR off the running one too (offload), or when memory is short
    // (auto, below)
    if (!nr_off || mode == 2)
        for (size_t i = cache.size(); i-- > 0;)
            if (i < cache.size() && inactive(cache[i])) park(i, nr_off ? "(NR off)" : "(another network runs)");
    if (mode == 2) {   // offload: every parked network's weights to RAM
        for (auto& p : parked)
            if ((nr_off || p.net != net_want) && start_offload(p)) break;
        if (ram_short() && !parked.empty() && !offloading) {
            size_t lru = 0;
            for (size_t i = 1; i < parked.size(); ++i) if (parked[i].last < parked[lru].last) lru = i;
            events::note(events::kResidency, "parked %s freed (RAM is short)", nr::network_label(parked[lru].net));
            parked.erase(parked.begin() + long(lru));
        }
        return;
    }
    // auto: by the device-local heap's room
    Vram v;
    if (!vram(v) || now - residency_freed < kFreedQuiet) return;
    const uint64_t reserve = std::max<uint64_t>(1ull << 30, v.heap / 10);
    const uint64_t free = v.budget > v.usage ? v.budget - v.usage : 0;
    const double pressure = v.budget ? double(v.usage) / double(v.budget) : 0.0;
    const bool short_now = free < (switched ? reserve + reserve / 2 : reserve);
    residency_why = short_now ? "remaining budget below the reserve" : pressure > 0.7 ? "video memory over 70 % of the budget: idle networks kept for a shorter time" : "";
    // the keep-alive in video memory of what is not running shrinks as the heap fills (the D3D12 Residency Starter
    // Library's grace period): above 70 % of the budget 60 s, down to 1 s at 100 %
    const double keep = pressure > 0.7 ? 60.0 - 59.0 * std::min(1.0, (pressure - 0.7) / 0.3) : 1e30;
    auto log_state = [&] {
        log("[nr] Residency auto: %.0f MiB free of a %.0f MiB budget (%.0f %% used), reserve %.0f MiB",
            double(free) / (1 << 20), double(v.budget) / (1 << 20), pressure * 100.0, double(reserve) / (1 << 20));
    };
    // NR off: the running network is parked when memory is short or it outlived the keep-alive
    if (nr_off && (short_now || std::chrono::duration<double>(now - last_call).count() > keep))
        for (size_t i = cache.size(); i-- > 0;)
            if (i < cache.size()) { log_state(); park(i, "(NR off)"); residency_freed = now; return; }
    // RAM short: the oldest network in RAM goes
    if (ram_short()) {
        size_t lru = parked.size();
        for (size_t i = 0; i < parked.size(); ++i)
            if (!reloading(parked[i]) && network_offloaded(*parked[i].core) && (lru == parked.size() || parked[i].last < parked[lru].last)) lru = i;
        if (lru < parked.size()) {
            events::note(events::kResidency, "%s freed from RAM (RAM is short)", nr::network_label(parked[lru].net));
            parked.erase(parked.begin() + long(lru));
        }
    }
    // video memory: the least recently used parked network still in it moves to RAM - not the one NR asks for now
    // (NR back on: it is about to run again)
    size_t lru = parked.size();
    for (size_t i = 0; i < parked.size(); ++i)
        if (!reloading(parked[i]) && !network_offloaded(*parked[i].core) && parked[i].core != offloading && (nr_off || parked[i].net != net_want) &&
            (lru == parked.size() || parked[i].last < parked[lru].last))
            lru = i;
    if (lru == parked.size()) return;
    const bool old = std::chrono::duration<double>(now - parked[lru].last).count() > keep;
    if (!short_now && !old) return;
    if (ram_short()) {
        log_state();
        events::note(events::kResidency, "parked %s at %ux%u freed (%s; RAM is short too)", nr::network_label(parked[lru].net),
            parked[lru].width, parked[lru].height, short_now ? "video memory is short" : "video memory is getting full");
        parked.erase(parked.begin() + long(lru));
    } else if (start_offload(parked[lru])) {
        log_state();
        events::note(events::kResidency, "parked %s at %ux%u: moving its weights to RAM (%s)", nr::network_label(parked[lru].net),
            parked[lru].width, parked[lru].height, short_now ? "video memory is short" : "video memory is getting full");
    } else {
        return;   // still in flight: next check
    }
    residency_freed = now;
}

std::shared_ptr<ActArenaRef> Session::Impl::act_for(int net) const {
    // every network's arena, resident or parked, with its kind and its memory
    struct Held { int net; const void* network; std::shared_ptr<ActArenaRef> act; };
    std::vector<Held> held;
    for (const auto& e : cache) held.push_back({e.net, e.runtime->network_id(), e.runtime->act_arena()});
    for (const auto& p : parked) held.push_back({p.net, core_network(*p.core), core_act_arena(*p.core)});
    std::set<const void*> busy;
    for (const auto& h : held)
        if (h.net == net && h.act) busy.insert(act_arena_id(*h.act));
    const auto now = std::chrono::steady_clock::now();
    for (const auto& h : held) {   // another layer's network
        if (h.net == net || !h.act) continue;
        const auto users = net_users.find(h.net);
        if (users == net_users.end()) continue;
        for (const auto& [layer, at] : users->second)
            if (layer != call_layer && now - at < std::chrono::seconds(2)) busy.insert(act_arena_id(*h.act));
    }
    const auto pref = feature_slot.find(current_feature);
    std::shared_ptr<ActArenaRef> best;
    for (const auto& h : held) {
        if (h.net == net || !h.act || busy.count(act_arena_id(*h.act))) continue;
        if (pref != feature_slot.end() && h.network == pref->second) return h.act;
        if (!best || act_arena_bytes(*h.act) > act_arena_bytes(*best)) best = h.act;
    }
    return best;
}

// At most kMaxResident networks of each kind (a network at one level of its optimized layers): one per extent the session serves at once (OptiScaler's NR
// before and after the upscaler), and kMaxEntries runtimes (several extents of one working extent share a network).
// Extents left behind - a resolution change, a RenoDX-style resolution scale, a game's dynamic resolution - go least
// recently used first, once unused for kIdleDrop: more extents in use at once than the caps stay, rather than being
// rebuilt every frame. A network goes with all of its runtimes. `adopting`: a runtime about to join the cache
// (counted, not dropped).
void Session::Impl::trim_cache(const Built* adopting) {
    const auto now = std::chrono::steady_clock::now();
    // Runtimes built inside a frame whose images a later one has taken: never selected again.
    for (size_t i = cache.size(); i-- > 0;)
        if (cache[i].runtime->stale()) drop(i, "(its images went to a later frame size)");
    for (int kind = 0; kind < nr::kNetworkChoices; ++kind) {
        const auto of_kind = [kind](const Built& e) {
            return e.net == kind;
        };
        for (;;) {
            // This kind's runtimes, and its networks with their latest use.
            struct Use { uint64_t used{}; std::chrono::steady_clock::time_point last{}; bool held{}; };
            std::map<const void*, Use> nets;
            size_t entries = 0, oldest = cache.size();
            for (size_t i = 0; i < cache.size(); ++i) {
                if (!of_kind(cache[i])) continue;
                ++entries;
                Use& u = nets[cache[i].runtime->network_id()];
                u.used = std::max(u.used, cache[i].used); u.last = std::max(u.last, cache[i].last);
                u.held |= layer_held(cache[i], now);
                if (oldest == cache.size() || cache[i].used < cache[oldest].used) oldest = i;
            }
            if (adopting && of_kind(*adopting)) {
                ++entries;
                Use& u = nets[adopting->runtime->network_id()];
                u.used = ~uint64_t(0); u.last = now;
            }
            // More than one network of a kind: one no feature runs in any more goes once unused for kIdleDrop (a smaller
            // memory an upward sweep left behind), any other once unused for kNetIdle.
            if (nets.size() > 1) {
                const void* idle = nullptr;
                for (const auto& [id, u] : nets) {
                    if (!id || (adopting && id == adopting->runtime->network_id()) || u.held) continue;
                    bool referenced = false;
                    for (const auto& fs : feature_slot) referenced |= fs.second == id;
                    if (now - u.last > (referenced ? std::chrono::duration_cast<std::chrono::milliseconds>(kNetIdle) : kIdleDrop)) {
                        idle = id; break;
                    }
                }
                if (idle) {
                    for (size_t i = cache.size(); i-- > 0;)
                        if (of_kind(cache[i]) && cache[i].runtime->network_id() == idle) drop(i, "(unused for a while; another network serves)");
                    continue;
                }
            }
            if (nets.size() > kMaxResident) {
                const void* victim = nullptr;
                Use v{~uint64_t(0), {}};
                for (const auto& [id, u] : nets) if (!u.held && u.used < v.used) { v = u; victim = id; }
                if (!victim || now - v.last < kIdleDrop) break;
                for (size_t i = cache.size(); i-- > 0;)
                    if (of_kind(cache[i]) && cache[i].runtime->network_id() == victim)
                        drop(i, "(least recently used; more extents than are served at once)");
                continue;
            }
            // One built inside a frame goes as soon as the last few evaluations did not use it (another is a millisecond
            // away); the others once idle.
            if (entries <= kMaxEntries || oldest == cache.size() ||
                (cache[oldest].light ? use_stamp - cache[oldest].used < 4 : now - cache[oldest].last < kIdleDrop))
                break;
            drop(oldest, "(least recently used; more extents of one network than are served at once)");
        }
    }
}

bool Session::Impl::make_room(uint32_t w, uint32_t h) {
    if (fits_in_memory(w, h, said_no_room)) return true;   // (quiet while a layer already waits for room)
    if (cache.empty()) return false;
    // Never a network another NR-chain layer is running: with two layers on two networks that do not both fit, each
    // layer's build evicted the other's network every few frames and NR went on and off for good. The layer whose
    // network does not fit waits (it passes its frame through, said once) until memory frees.
    const auto now = std::chrono::steady_clock::now();
    const auto other_layer = [&](const Built& b) {
        if (!chain_active(now)) return false;
        for (const auto& [layer, at] : b.layers)
            if (layer != call_layer && now - at < kNetIdle) return true;
        return false;
    };
    size_t oldest = cache.size();
    for (size_t i = 0; i < cache.size(); ++i)
        if (!other_layer(cache[i]) && (oldest == cache.size() || cache[i].used < cache[oldest].used)) oldest = i;
    if (oldest == cache.size()) {
        status = "not enough video memory for this layer's network beside the other layers' (it waits for room)";
        if (!said_no_room) {
            said_no_room = true;
            log("[nr] NR-chain layer %d: %s", call_layer, status.c_str());
        }
        return false;
    }
    said_no_room = false;
    // One at a time: an evicted network keeps its memory until it is freed (see Retired), and the build is asked
    // for again once it has been.
    drop(oldest);
    status = "freeing the least recently used network to make room";
    return false;
}

bool Session::Impl::ensure_runtime(const Controls& controls, uint32_t w, uint32_t h, VkFormat format) {
    resize_history_poll();
    {
        auto& e = asked_extent[current_feature];
        if (e.first && (e.first != w || e.second != h)) last_resize = std::chrono::steady_clock::now();
        e = {w, h};
    }
    const bool ok = ensure_runtime_(controls, w, h, format);
    nr::pe::stats::evaluate(call_layer, ok, ok ? std::string() : status);   // the whole session's (NR Control, the report)
    {
        auto& m = feature_max[current_feature];
        m.first = std::max(m.first, w); m.second = std::max(m.second, h);
        if (feature_max.size() > 64) feature_max.erase(feature_max.begin());   // the oldest features (ids only grow)
    }
    last_ok = ok;
    last_w = w; last_h = h; last_format = format;
    if (ok && runtime) {
        runtime->set_style_grade(net_switch.file().style_grade && !raw_call);   // [Network] Style Grade, live (not on a raw call)
        runtime->set_style_grade_acceleration(net_switch.file().style_grade_accel);   // [Network] Style Grade Acceleration, live
        runtime->set_history_f16(net_switch.file().history_f16);   // [Network] History Precision, live
        feature_slot[current_feature] = runtime->network_id();
        Runtime*& last = feature_runtime[current_feature];
        last = runtime;
    }
    heap_poll();
    if (!building && !plan_demanded() && drs_recent()) prefetch();
    {
        const auto now = std::chrono::steady_clock::now();
        if (pass_logged == std::chrono::steady_clock::time_point{}) pass_logged = now;
        if (now - pass_logged >= kPassLog) {
            // every 10 s with NR asked for: a log that shows NR running as well as not (the OptiScaler route has no
            // frame line of its own)
            // on the bridge also the recordings handed to our device (each a cut of a command list and copies)
            char handed[64] = "";
            if (bdev) std::snprintf(handed, sizeof handed, "; %llu hand-overs to our device",
                                    (unsigned long long)(bridge_runs - bridge_runs_logged));
            bridge_runs_logged = bridge_runs;
            if (passed || ran) {
                // (ran = the network was ready for the evaluation; the passes by their reasons, most frequent first)
                std::vector<std::pair<uint64_t, const std::string*>> why;
                for (const auto& [text, n] : pass_why) why.push_back({n, &text});
                std::sort(why.begin(), why.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
                std::string reasons;
                for (size_t i = 0; i < why.size() && i < 4; ++i)
                    reasons += (i ? "; " : "; passed: ") + std::to_string(why[i].first) + " x " + *why[i].second;
                log("[nr] last %.0f s: %llu evaluations ran NR, %llu passed the frame through (%s)%s%s; %s",
                    std::chrono::duration<double>(now - pass_logged).count(), (unsigned long long)ran,
                    (unsigned long long)passed, ok ? "running now" : status.c_str(), reasons.c_str(), handed,
                    memory_report().c_str());
            }
            pass_why.clear();
            ran_total += ran; passed_total += passed; ran = passed = 0;
            if (nr::pe::stats::log_due()) nr::pe::stats::log_text(4);   // every 5 minutes: the whole session's, short
            pass_logged = now;
        }
    }
    // this call counted after the window's line: frame reuse refusing it at its recording's end (reuse_passed) moves it
    // within the same window
    ++(ok ? ran : passed);
    ran_pending = ok;
    if (!ok) ++pass_why[status.empty() ? std::string("no reason recorded") : status];
    return ok;
}

bool Session::Impl::ensure_runtime_(const Controls& controls, uint32_t w, uint32_t h, VkFormat format) {
    ++calls;
    last_call = std::chrono::steady_clock::now();
    layer_seen[call_layer] = last_call;
    if (!ending_threads.empty()) reap_threads();
    if (last_call - residency_checked >= kResidencyCheck) residency(false, false);
    if (!retired.empty()) free_retired();
    if (cache.size() > kMaxResident) trim_cache();
    recheck_availability();
    if (!availability_checked) check_availability();
    net_want = wanted_network();
    // Adopt a finished background build first.
    {
        nr::pe::watchdog::Phase phase("adopting a finished network build (build lock)");
        std::lock_guard<std::mutex> guard(build_lock);
        if (build_done) {
            let_end(build_thread);
            build_done = false; building = false;
            if (build_plan) {
                // A plan (RuntimeConfig::plan_only): cached; its runtimes are built inside the frames that ask.
                build_plan = false;
                if (built && built->plan()) {
                    PlanEntry pe;
                    pe.format = build_format;
                    pe.net = net_of(*built);
                    pe.core = built->plan();
                    plan_extent(*pe.core, &pe.ww, &pe.wh, &pe.sh);
                    pe.used = ++use_stamp;
                    if (plans.size() >= kMaxPlans) {
                        size_t oldest = 0;
                        for (size_t i = 1; i < plans.size(); ++i) if (plans[i].used < plans[oldest].used) oldest = i;
                        plans.erase(plans.begin() + long(oldest));
                    }
                    plans.push_back(std::move(pe));
                    if (++plans_built <= 8 || plans_built % 50 == 0)
                        log("[nr] plan for the working extent %ux%u (frames up to %u rows) in %.2f s; %zu cached",
                            plans.back().ww, plans.back().wh, plans.back().sh, build_seconds, plans.size());
                } else if (build_error == "nothing left to plan around this size") {
                    prefetched_around = {build_w, build_h};
                } else {
                    log("[nr] a plan could not be built: %s", build_error.c_str());
                }
                built.reset();
            } else if (built) {
                Built entry;
                entry.width = build_w; entry.height = build_h; entry.format = build_format;
                // what was built, not what was asked: a network without what it needs is another one (the runtime
                // says why); the one asked for is not asked again this run
                entry.net = net_of(*built);
                if (entry.net != build_net) {
                    net_switch.unavailable(build_net, built->network_note().empty() ? "could not be built (see dlssnr-amd.log)"
                                                                                    : built->network_note());
                    net_want = wanted_network();
                }
                entry.used = ++use_stamp;
                entry.last = std::chrono::steady_clock::now();
                entry.runtime = std::move(built);
                events::note(events::kNetwork, "network built at %ux%u on queue family %u in %.1f s; %u networks resident", entry.width,
                    entry.height, access.family, build_seconds, unsigned(cache.size() + 1));
                trim_cache(&entry);
                cache.push_back(std::move(entry));
                auto& adopted = cache.back();
                adopted.layers[build_layer] = std::chrono::steady_clock::now();
                // a parked network in use again: its runtime holds it now
                for (size_t i = parked.size(); i-- > 0;)
                    if (core_network(*parked[i].core) == adopted.runtime->network_id()) parked.erase(parked.begin() + long(i));
                build_share.reset();   // (held only for a failed build)
                runtime = adopted.runtime.get();
                width = adopted.width; height = adopted.height; this->format = adopted.format;
                running_net = adopted.net;
                // Memory Guard's estimate against the build, before the networks left are let go (the game's own
                // allocations meanwhile count in too)
                if (build_whole && build_tag && net_switch.file().memory_guard) {
                    bool here = false;
                    const double before = double(need_for(adopted.net, adopted.width, adopted.height, &here)) / (1 << 20);
                    measure_build(adopted.net, adopted.width, adopted.height);
                    const double took = double(build_bytes[nr::vram::kWeights] + build_bytes[nr::vram::kActivations] +
                                               build_bytes[nr::vram::kUnset]) / (1 << 20);
                    double grew = -1;
                    if (Vram v0; build_usage0 && vram(v0)) grew = (double(v0.usage) - double(build_usage0)) / (1 << 20);
                    log("[nr] Memory Guard: %s at %ux%u took %.0f MiB of video memory (weights %.0f, activations %.0f, "
                        "images and buffers %.0f; the process grew %.0f MiB meanwhile); estimated %.0f MB before (%s)",
                        nr::network_label(adopted.net), adopted.width, adopted.height, took,
                        double(build_bytes[nr::vram::kWeights]) / (1 << 20),
                        double(build_bytes[nr::vram::kActivations]) / (1 << 20),
                        double(build_bytes[nr::vram::kUnset]) / (1 << 20), grew, before,
                        here ? "from this GPU" : "from the table");
                }
                // A network switch: what happens to the networks it left ([Network] Residency)
                residency(true, false);
                if (Vram v; vram(v))
                    log("[nr] %s serving; %zu runtimes, %zu parked; this process's video memory %.0f MiB (budget %.0f MiB)",
                        nr::network_label(running_net), cache.size(), parked.size(), double(v.usage) / (1 << 20),
                        double(v.budget) / (1 << 20));
                oom_failures = 0;
                retry_at = {};
            } else {
                // a runtime from a parked network that failed: the network goes (its weights may be half back)
                for (size_t i = parked.size(); i-- > 0;)
                    if (build_share && parked[i].core == build_share) parked.erase(parked.begin() + long(i));
                build_share.reset();
                status = build_error;
                events::note(events::kNetwork, "%s", status.c_str());
                if (build_oom && oom_failures < kOomRetries) {
                    // 4, 8, 16, 32 seconds. Long enough that the load or the
                    // resolution change that took the address space has
                    // finished, short enough that a player does not give up on
                    // the feature first.
                    const unsigned wait = 4u << oom_failures;
                    ++oom_failures;
                    retry_at = std::chrono::steady_clock::now() + std::chrono::seconds(wait);
                    events::note(events::kNetwork, "retrying the build in %u s (attempt %u of %u)", wait, oom_failures,
                        kOomRetries);
                } else {
                    failed = true;
                }
                return false;
            }
        }
    }
    if (!memory_guard()) {
        status = "memory is short; the network is held off and frames pass through";
        return false;
    }
    if (select_runtime(w, h, format)) return true;
    // The resize path: a new frame size from a resident network or a cached plan, inside this recording.
    std::shared_ptr<const RuntimeCore> tried;
    inframe_waiting = false;
    if (inframe(w, h, format, &tried)) { inframe_wait_since = {}; return true; }
    if (inframe_waiting) {
        const auto now = std::chrono::steady_clock::now();
        if (inframe_wait_since == std::chrono::steady_clock::time_point{}) inframe_wait_since = now;
        if (now - inframe_wait_since < kHeapWait) {
            status = "making memory for the game's changing frame size; frames pass through until it is ready";
            return false;
        }
        static bool said = false;
        if (!said) {
            said = true;
            log("[nr] %ux%u: no image heap for it after %lld s; built in the background instead", w, h,
                (long long)kHeapWait.count());
        }
    } else {
        inframe_wait_since = {};
    }
    // A network switch: the running network keeps serving its frames while the other one builds, so the
    // comparison has no gap but the build itself (the first int4 build also compiles its pipelines).
    const bool net_only = runtime && running_net >= 0 && running_net != net_want && width == w && height == h &&
                           this->format == format;
    if (building) {
        if (net_only) { touch_running(); return true; }
        note_demand(w, h, format);   // planned once the slot is free, before any guess (plan_demanded)
        status = "building the network in the background; frames pass through until it is ready";
        return false;
    }
    if (!access.valid()) {
        status = "no submittable queue on the game's device; the weights cannot be uploaded";
        failed = true;
        return false;
    }
    // A host-memory failure is waiting out its backoff; the frame passes through
    // with the reason still in `status`, exactly as it does while a build runs.
    if (retry_at != std::chrono::steady_clock::time_point{}) {
        if (std::chrono::steady_clock::now() < retry_at) {
            status = build_error;
            return false;
        }
        retry_at = {};
    }
    // An evicted network still holds its memory until it is freed. If the next one does not fit beside it, wait
    // for that rather than push out another: the switch keeps the running network serving, anything else passes
    // through.
    // The resize path: a cached network of the same working extent and configuration gives this extent its network
    // (Runtime::share_for) - only the images and descriptor sets are made, about 10 ms instead of a whole build, and no
    // more arena memory.
    std::shared_ptr<const RuntimeCore> share = tried;
    for (const auto& e : cache) {
        if (share) break;
        if (!same_config(e, format) || e.runtime->stale()) continue;
        if ((share = e.runtime->share_for(w, h)))
            log("[nr] %ux%u has the working extent of the %ux%u network: built from it", w, h, e.width, e.height);
    }
    // A parked network of this configuration (Residency auto): its memory is still there, only a runtime is made. The
    // runtime checks the core fits this extent and makes a whole network when it does not (the log says so).
    poll_offload();
    int parked_from = -1;
    for (const auto& p : parked) {
        if (share) break;
        if (p.net != net_want || p.format != format || !core_runs(*p.core, w, h))
            continue;
        if (p.core == offloading) {   // its weights are on their way to RAM: built from them once they are there
            if (net_only) { touch_running(); return true; }
            status = "the network's weights are moving to RAM; frames pass through until it is back";
            return false;
        }
        share = p.core;
        parked_from = p.net;   // said once the build starts (below): not on every frame it waits for room
    }
    // A frame size of a working extent no plan covers yet, with a resident network of this configuration: the plan in
    // the background (no device memory, ~0.15 s), then its runtimes inside the frames (inframe).
    if (!share && start_plan(w, h, format)) {
        if (net_only) { touch_running(); return true; }
        status = "building the plan for this frame size in the background; frames pass through until it is ready";
        return false;
    }
    // The size must hold before a whole network is built for it (a size moving every frame asked for one per frame) -
    // unless no network of this configuration is resident (the first; the plans need one), or a plan for it exists and
    // only no resident memory holds it (a sweep past the biggest network so far).
    bool have_network = false;
    const Built* any_net = nullptr;
    for (const auto& e : cache)
        if (same_config(e, format) && !e.runtime->stale()) { have_network = true; any_net = &e; break; }
    const bool capacity_miss = any_net && plan_for(w, h, format, any_net->runtime->network()) != nullptr;
    if (!share && have_network && !capacity_miss && !settled(w, h)) {
        if (net_only) { touch_running(); return true; }
        status = "the frame's size is changing; the network is built once it holds";
        return false;
    }
    if (!share && !retired.empty() && !fits_in_memory(w, h, true)) {
        if (net_only) { touch_running(); return true; }
        status = "freeing the previous network before building another";
        return false;
    }
    // a parked network whose weights are in RAM needs room too (the weights, perhaps an arena)
    if ((!share || network_offloaded(*share)) && !make_room(w, h)) return false;
    if (parked_from >= 0)
        log("[nr] %ux%u: %s is parked (its weights kept): a runtime is made from it", w, h, nr::network_label(parked_from));
    RuntimeConfig config = make_config(w, h, format);
    config.share = share;
    // the activation arena: a whole build's own or another kind's; a parked network moved to RAM gets one back too
    if (!share || network_offloaded(*share)) { config.act_arena = act_for(net_want); config.act_slack = kActSlack; }
    // Room for the game's whole render range: its guides allocated bigger than this frame (a game with dynamic
    // resolution renders into a corner of them) size even the first network, so every later size runs in it; else, while
    // the size moves, kDrsCapacity.
    if (!share) {
        const double px = double(w) * double(h);
        if (size_hint_px > uint64_t(px * 1.02)) config.capacity = std::min(4.0, double(size_hint_px) / px * 1.02);
        else if (capacity_miss || drs_active()) config.capacity = kDrsCapacity;
    }
    const TemporalConfig temporal = make_temporal();
    const HostDevice host = make_host();
    // Off the render thread. Building reads the weights, creates every pipeline
    // and allocates the arena, and doing that inside the upscaler's call froze
    // the game for the duration every time the feature was first turned on. The
    // queue lock is a mutex and is taken from this thread exactly as it would be
    // from the render thread; the game keeps rendering unenhanced frames until
    // the build is adopted above.
    const QueueAccess access_copy = access;
    build_share.reset();
    for (const auto& p : parked) if (p.core == share) build_share = share;
    building = true; build_w = w; build_h = h; build_format = format;
    build_whole = !share || network_offloaded(*share);   // Memory Guard's estimate against what the build took (adoption)
    build_usage0 = 0;
    if (Vram v; build_whole && vram(v)) build_usage0 = v.usage;
    build_started = std::chrono::steady_clock::now();
    nr::g_build_stage = 1; nr::g_build_pipes_done = 0; nr::g_build_pipes_total = 0;
    build_layer = call_layer;
    build_net = net_want;
    status = "building the network in the background; frames pass through until it is ready";
    events::note(events::kNetwork, "network asked for: %s", nr::network_label(net_want));
    {
        VkPhysicalDeviceProperties gpu{};
        vkGetPhysicalDeviceProperties(handles.physical, &gpu);
        events::note(events::kNetwork, "building the network at %ux%u on %s in the background%s", w, h, gpu.deviceName,
                     nr::binary::directory().empty() ? "" : ", ACO's machine code (ACO Mode)");
        static std::string said;
        const std::string why = nr::binary::disabled_why();
        if (!why.empty() && why != said) { said = why; log("[nr] ACO Mode is off for this run: %s", why.c_str()); }
    }
    // Measured only with Memory Guard on; ids unique in the process (the ledger is one for every session).
    static std::atomic<uint32_t> build_ids{0};
    build_tag = 0;
    if (net_switch.file().memory_guard) do build_tag = ++build_ids; while (!build_tag);
    std::fill(std::begin(build_bytes), std::end(build_bytes), 0);
    build_px = double((w + 63) / 64 * 64) * double((h + 63) / 64 * 64) * config.capacity;
    build_thread = std::thread([this, host, config, temporal, access_copy, tag = build_tag] {
        nr::pe::watchdog::Phase phase("building the network (background)");
        nr::vram::BuildScope measured_as(tag);   // its allocations, for Memory Guard's estimate (measure_build; 0: none)
        const auto t0 = std::chrono::steady_clock::now();
        std::unique_ptr<Runtime> made;
        std::string error;
        bool oom = false;
        try {
            // The queue lock around each submit of the build, not around the
            // build: held for the whole of it, the pipeline compile (14-24 s
            // cold at 4K under AMD's Windows compiler) blocked vkd3d's own
            // submissions and presents on the shared queue, and the game froze
            // for as long. **Quiet**: this is not the render thread, and the
            // flush half of the other lock drives DXVK's immediate context,
            // which that thread owns. See QueueAccess::lock_quiet.
            if (test_fault("net_build")) throw std::runtime_error("NR_TEST_FAULT net_build");
            if (test_fault("net_oom")) throw std::bad_alloc();   // (the retried kind: 4, 8, 16, 32 s)
            HostDevice locked = host;
            locked.queue_lock = access_copy.lock_quiet;
            locked.queue_unlock = access_copy.unlock_quiet;
            // a parked network whose weights went to RAM (Residency offload): back first
            if (config.share && network_offloaded(*config.share)) {
                const auto r0 = std::chrono::steady_clock::now();
                nr::vram::Scope owner(nr::vram::kUnset, config_net(config));
                if (!reload_network(locked, *config.share, config.act_arena, config.act_slack))
                    throw std::runtime_error("the network's weights could not be brought back from RAM");
                log("[nr] network weights back from RAM in %.0f ms",
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - r0).count());
            }
            const auto build = [&](const RuntimeConfig& c) {   // its memory under its network in NR Control's VRAM breakdown
                // (the chaos gates: a build that runs out of video memory, and one that fails otherwise)
                if (test_fault("net_vram")) throw nr::binary::VkFailure("NR_TEST_FAULT net_vram", VK_ERROR_OUT_OF_DEVICE_MEMORY);
                if (test_fault("net_other")) throw std::runtime_error("NR_TEST_FAULT net_other");
                nr::vram::Scope owner(nr::vram::kUnset, config_net(c));
                made = std::make_unique<Runtime>(locked, c, ControlMaskConfig{}, temporal);
            };
            // ACO's network did not build: once more with the driver's compiler, ACO Mode off for the process (a
            // runtime from a parked network keeps that network's machine code: no fallback there). Not for a failure
            // that is no fault of ACO's - video memory running short or a lost device: that is this build's error as
            // it would be without ACO, and ACO Mode stays on.
            const auto transient = [](const std::exception& e) {
                VkResult r = VK_SUCCESS;
                if (auto* v = dynamic_cast<const nr::binary::VkFailure*>(&e)) r = v->result;   // nrvk::check's too
                return r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY || r == VK_ERROR_DEVICE_LOST;
            };
            const auto driver_compiler = [&](const std::exception& e, const RuntimeConfig& c) {
                if (nr::binary::directory().empty() || c.share || transient(e)) throw;
                nr::binary::disable(std::string("the ACO network did not build (") + e.what() + ")");
                log("[nr] ACO Mode: %s; building with the driver's compiler", nr::binary::disabled_why().c_str());
                build(c);
            };
            try {
                build(config);
            } catch (const std::bad_alloc&) {
                throw;   // host memory: the whole build is retried later
            } catch (const std::exception& e) {
#if NR_INT4
                // a build with int4 layers (Balanced, Performance) that fails (their weights file damaged, ...) gives Quality
                if (config.network == 3 && config.layers >= nr::kLayersBalanced) {
                    log("[nr] %s failed: %s; building it at Quality (no int4 layers)", nr::network_label(config_net(config)), e.what());
                    RuntimeConfig fallback = config;
                    fallback.layers = nr::kLayersQuality;
                    // A driver that takes no ACO machine code fails the int4 network and then this one as well.
                    try {
                        build(fallback);
                    } catch (const std::bad_alloc&) {
                        throw;
                    } catch (const std::exception& e2) {
                        driver_compiler(e2, fallback);
                    }
                } else
#endif
                    driver_compiler(e, config);
            }
        } catch (const std::bad_alloc& e) {
            // Caught apart from everything else because it is the one failure
            // that is about the *host* and is worth retrying: operator new, or
            // Vulkan's own host-memory / mapping failures (nrvk::HostMemoryError).
            // For a plain bad_alloc `what()` is the useless "std::bad_alloc";
            // what a reader needs is how much address space was left, and the
            // build's own log lines above say what it had just asked for.
            oom = true;
            error = std::string("neural rendering unavailable: out of host memory (") + e.what() + "). " +
                    address_space_report();
        } catch (const std::exception& e) {
            error = std::string("neural rendering unavailable: ") + e.what();
        }
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        uint64_t bytes[nr::vram::kKinds]{};
        if (made && tag) nr::vram::build_totals(tag, bytes);
        std::lock_guard<std::mutex> guard(build_lock);
        std::copy(std::begin(bytes), std::end(bytes), build_bytes);
        built = std::move(made); build_error = error; build_seconds = seconds; build_done = true;
        build_oom = oom;
    });
    if (net_only && runtime != nullptr) { touch_running(); return true; }   // a network switch: the running one serves until the new one is in
    return false;
}

RuntimeConfig Session::Impl::make_config(uint32_t w, uint32_t h, VkFormat f) const {
    RuntimeConfig config;
    config.root = root; config.width = w; config.height = h; config.colour_format = f;
    config.motion_point = motion_point;
    // RuntimeConfig::network: 1 CC_SMALL_FP8, 2 CC_SMALL_FP8_OPTIMIZED, 3 CC_SILVER_AARDWOLD_OPTIMIZED, 0
    // CC_SILVER_AARDWOLD; layers: the optimized networks' level (CC_SILVER_AARDWOLD_OPTIMIZED's above Quality: int4 builds only)
    config.network = net_want == nr::kSmallFp8 ? 1 : nr::network_small_fp8_optimized(net_want) ? 2
                   : nr::network_silver_aardwold_optimized(net_want) ? 3 : 0;
#if NR_INT4
    config.layers = nr::network_levelled(net_want) ? nr::network_layers(net_want) : nr::kLayersQuality;
#else
    if (nr::network_small_fp8_optimized(net_want)) config.layers = nr::network_layers(net_want);
#endif
    return config;
}

HostDevice Session::Impl::make_host() const {
    HostDevice host{};
    host.instance = handles.instance; host.physical = handles.physical; host.device = handles.device;
    host.pipeline_robustness = pipeline_robustness();
    vkdevice::note_gpu(handles.physical);   // NR Control's header: the GPU the network is built on
    // A real queue and its real family. Construction submits the weight upload
    // and waits for it; the game is submitting to the same underlying VkQueue,
    // so each of those submits takes the queue lock (the build thread's).
    host.queue = access.queue; host.queue_family = access.family;
    // The feature being asked for is not the same as the entry point being there: a device whose creator
    // (DXVK, a layer) never enabled bufferDeviceAddress has a null slot for vkGetBufferDeviceAddress, and
    // calling it is an execute-at-0. Ask the device itself, and keep NR_NO_BDA=1's override.
    bool bda = vkd3d_device || mode == Mode::Bridge || vkdevice::network_features_added(handles.device);
    if (bda && !vkGetDeviceProcAddr(handles.device, "vkGetBufferDeviceAddress")) {
        bda = false;
        if (!bda_probe_failed)
            log("[nr] bufferDeviceAddress: the device has no vkGetBufferDeviceAddress entry point; "
                "the storage-buffer builds are used");
        bda_probe_failed = true;
    }
    if (const char* no_bda = std::getenv("NR_NO_BDA"); no_bda && *no_bda == '1') bda = false;
    host.buffer_device_address = bda;
    // the network of the GPU's architecture (nr_gpu_arch.hpp): the bridge's device's, else the game's physical device
    // asked directly - not inferred from whether the device watch added features to it
    host.arch = bdev ? bdev->arch() : handles.physical ? nr::arch::of(handles.physical) : nr::arch::GpuArch::unknown;
    return host;
}

// The cached plan that runs a frame of w x h: its working extent, tall enough. Null: none yet.
const Session::Impl::PlanEntry* Session::Impl::plan_for(uint32_t w, uint32_t h, VkFormat f, NetworkModel model) {
    uint32_t ww = 0, wh = 0;
    bool known = false;
    for (auto& p : plans) {
        if (p.format != f || p.net != net_want || h > p.sh) continue;
        if (!known) { working_extent(model, 1.0f, w, h, &ww, &wh); known = true; }
        if (p.ww == ww && p.wh == wh) { p.used = ++use_stamp; return &p; }
    }
    return nullptr;
}

// A frame at a size no resident runtime serves, run at once: a runtime built inside this recording from a resident
// network of its working extent (Runtime::share_for) or from a cached plan in a resident network's memory
// (Runtime::with_slot_of) - the memory least recently used first, so OptiScaler's NR before and after the upscaler
// keep a memory each. False: nothing fits; the caller builds in the background.
bool Session::Impl::inframe(uint32_t w, uint32_t h, VkFormat f, std::shared_ptr<const RuntimeCore>* tried) {
    // This configuration's resident networks, least recently used first.
    std::vector<Built*> nets;
    for (auto& e : cache)
        if (same_config(e, f) && !e.runtime->stale()) nets.push_back(&e);
    // none for this colour format: a network of another format serves it (the runtime checks it can - the format only
    // sizes its images), as a game switching its colour buffer's format at a camera cut asks
    if (nets.empty())
        for (auto& e : cache)
            if (e.format != f && same_config_but_format(e) && !e.runtime->stale()) nets.push_back(&e);
    if (nets.empty()) return false;
    // The memory this feature ran in last first, then the least recently used.
    const auto pref = feature_slot.find(current_feature);
    const void* want = pref == feature_slot.end() ? nullptr : pref->second;
    std::sort(nets.begin(), nets.end(), [want](const Built* a, const Built* b) {
        const bool pa = a->runtime->network_id() == want, pb = b->runtime->network_id() == want;
        return pa != pb ? pa : a->used < b->used;
    });
    std::shared_ptr<const RuntimeCore> core;
    Built* memory = nullptr;   // the resident network whose memory `core` runs in
    for (Built* e : nets)
        if ((core = e->runtime->share_for(w, h))) { memory = e; break; }
    if (!core)
        if (const PlanEntry* p = plan_for(w, h, f, nets.front()->runtime->network()))
            for (Built* e : nets)
                if ((core = e->runtime->with_slot_of(p->core))) { memory = e; break; }
    if (!core) return false;
    // No heap in that memory yet: a couple of runtimes may take memory of their own meanwhile; then the frames pass
    // through until the heap is made (heap_poll), rather than each new size holding its images until retired.
    if (!image_heap_fits(*core, w, h)) {
        size_t own = 0;
        for (const auto& c : cache) own += c.light && c.runtime->owns_image_memory();
        for (const auto& r : retired) own += r.runtime && r.runtime->owns_image_memory();
        if (own >= kOwnImages) {
            inframe_waiting = true;
            heap_ask = memory->runtime->network_id();
            return false;
        }
    }
    RuntimeConfig config = make_config(w, h, f);
    config.share = core;
    config.deferred = true;
    std::unique_ptr<Runtime> made;
    const auto t0 = std::chrono::steady_clock::now();
    try {
        made = [&] {   // its memory under its network in NR Control's VRAM breakdown
                nr::vram::Scope owner(nr::vram::kUnset, config_net(config));
                return std::make_unique<Runtime>(make_host(), config, ControlMaskConfig{}, make_temporal());
            }();
    } catch (const std::exception& e) {
        // once per extent, format and reason: the frames ask again until the background build is there
        static std::mutex said_lock;
        static std::set<std::string> said;
        const std::string key = std::to_string(w) + "x" + std::to_string(h) + ":" + std::to_string(int(f)) + ":" + e.what();
        bool first = false;
        {
            std::lock_guard<std::mutex> guard(said_lock);
            first = said.size() < 64 && said.insert(key).second;
        }
        if (first)
            log("[nr] %ux%u could not be built inside the frame (%s); building it in the background", w, h, e.what());
        *tried = core;
        return false;
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    inframe_ms_max = std::max(inframe_ms_max, ms);
    if (++inframe_built <= 8 || inframe_built % 100 == 0)
        log("[nr] %ux%u: runtime built inside the frame in %.2f ms (%llu so far, slowest %.2f ms)%s", w, h, ms,
            (unsigned long long)inframe_built, inframe_ms_max, inframe_built == 8 ? "; logged every 100th from here" : "");
    Built entry;
    entry.width = w; entry.height = h; entry.format = f;
    entry.net = net_of(*made);
    entry.used = ++use_stamp;
    entry.last = std::chrono::steady_clock::now();
    entry.light = true;
    entry.runtime = std::move(made);
    trim_cache(&entry);
    cache.push_back(std::move(entry));
    auto& adopted = cache.back();
    runtime = adopted.runtime.get();
    width = adopted.width; height = adopted.height; this->format = adopted.format;
    running_net = adopted.net;
    return true;
}

bool Session::Impl::first_pass_runtime(std::unique_ptr<Runtime>& one, OneOf& of, bool own, std::string* why) {
    if (!runtime) { *why = "the network is not ready"; return false; }
    const uint32_t w = runtime->model_width(), h = runtime->model_height();
    if (one && of.net == runtime->network_id() && of.w == w && of.h == h && of.format == format && of.own == own &&
        net_of(*one) == net_of(*runtime)) {
        // the layer's network's live settings (ensure_runtime gives them to it every frame)
        one->set_style_grade(net_switch.file().style_grade && !raw_call);
        one->set_style_grade_acceleration(net_switch.file().style_grade_accel);
        one->set_history_f16(net_switch.file().history_f16);
        return true;
    }
    retire_one(one);
    of = OneOf{};
    const auto core = runtime->share_for(w, h);
    if (!core) { *why = "the network cannot be shared at its own extent"; return false; }
    // (the format the layer's network was selected for: its images' - RenoDX's proxy, a wilsjo2 flow's network input)
    RuntimeConfig config = make_config(w, h, format != VK_FORMAT_UNDEFINED ? format : VK_FORMAT_R16G16B16A16_SFLOAT);
    config.share = core;
    config.deferred = true;
    config.own_act = own;
    const auto t0 = std::chrono::steady_clock::now();
    try {
        one = [&] {   // its memory under its network in NR Control's VRAM breakdown
            nr::vram::Scope owner(nr::vram::kUnset, config_net(config));
            return std::make_unique<Runtime>(make_host(), config, ControlMaskConfig{}, make_temporal());
        }();
    } catch (const std::exception& e) {
        *why = e.what();
        return false;
    }
    one->set_style_grade(net_switch.file().style_grade && !raw_call);
    one->set_style_grade_acceleration(net_switch.file().style_grade_accel);
    one->set_history_f16(net_switch.file().history_f16);
    of = OneOf{runtime->network_id(), w, h, format, own};
    const auto arena = one->act_arena();
    const double made = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (own)
        log("[nr] frame reuse (unidirectional, stacked passes): pass 1 runs the %ux%u network in an activation arena of its own "
            "(%.0f MiB), made in %.2f ms", w, h, arena ? double(act_arena_bytes(*arena)) / double(1 << 20) : 0.0, made);
    else
        log("[nr] frame reuse (unidirectional, unsplit, stacked passes): pass 1 runs the %ux%u network whole in the "
            "network's memory, made in %.2f ms", w, h, made);
    return true;
}

bool Session::Impl::start_plan(uint32_t w, uint32_t h, VkFormat f) {
    const Built* net = nullptr;
    for (const auto& e : cache)
        if (same_config(e, f) && !e.runtime->stale()) { net = &e; break; }
    if (!net) return false;
    const NetworkModel model = net->runtime->network();
    if (plan_for(w, h, f, model)) return false;   // there is one: no memory holds it (a whole build)
    RuntimeConfig config = make_config(w, h, f);
    config.plan_only = true;
    const TemporalConfig temporal = make_temporal();
    const HostDevice host = make_host();
    building = true; build_plan = true;
    build_w = w; build_h = h; build_format = f;
    build_layer = call_layer;
    build_net = net_want;
    build_started = std::chrono::steady_clock::now();
    build_thread = std::thread([this, host, config, temporal, model]() mutable {
        test_plan_delay();   // NR_TEST_PLAN_DELAY_MS (tests only)
        const auto t0 = std::chrono::steady_clock::now();
        std::unique_ptr<Runtime> made;
        std::string error;
        try {
            // lowered at the tallest frame of this working extent: it runs every height of it
            config.height = plan_height(model, 1.0f, config.width, config.height);
            made = [&] {   // its memory under its network in NR Control's VRAM breakdown
                nr::vram::Scope owner(nr::vram::kUnset, config_net(config));
                return std::make_unique<Runtime>(host, config, ControlMaskConfig{}, temporal);
            }();
        } catch (const std::exception& e) {
            error = e.what();
        }
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        std::lock_guard<std::mutex> guard(build_lock);
        built = std::move(made); build_error = error; build_seconds = seconds; build_done = true; build_oom = false;
    });
    return true;
}

void Session::Impl::note_demand(uint32_t w, uint32_t h, VkFormat f) {
    const Built* net = nullptr;
    for (const auto& e : cache)
        if (same_config(e, f) && !e.runtime->stale()) { net = &e; break; }
    if (!net) return;   // no resident network yet: the network's own build is what the frames wait for
    const NetworkModel model = net->runtime->network();
    if (plan_for(w, h, f, model)) return;   // planned: what is missing is memory, not a plan
    uint32_t ww = 0, wh = 0;
    working_extent(model, 1.0f, w, h, &ww, &wh);
    for (auto i = demanded.begin(); i != demanded.end(); ++i)
        if (i->ww == ww && i->wh == wh && i->format == f && i->net == net_want) { demanded.erase(i); break; }
    if (demanded.size() >= kMaxDemanded) demanded.erase(demanded.begin());
    demanded.push_back(Demand{w, h, ww, wh, f, net_want});   // the newest last
}

// The slot is free: the newest frame size that passed through for want of its plan, planned now. False: none left.
bool Session::Impl::plan_demanded() {
    while (!demanded.empty()) {
        const Demand d = demanded.back();
        demanded.pop_back();
        if (d.net != net_want) continue;
        bool served = false;   // a resident network of this working extent runs it already (Runtime::share_for)
        for (const auto& e : cache)
            if (same_config(e, d.format) && !e.runtime->stale() && e.runtime->share_for(d.w, d.h)) { served = true; break; }
        if (served) continue;
        if (start_plan(d.w, d.h, d.format)) {
            if (++demand_planned <= 8 || demand_planned % 50 == 0)
                log("[nr] planning %ux%u (working extent %ux%u), a size frames passed through at while another was "
                    "being built; %zu more waiting", d.w, d.h, d.ww, d.wh, demanded.size());
            return true;
        }
    }
    return false;
}

void Session::Impl::prefetch() {
    if (prefetched_around == std::make_pair(last_w, last_h)) return;
    const Built* net = nullptr;
    for (const auto& e : cache)
        if (same_config(e, last_format) && !e.runtime->stale()) { net = &e; break; }
    if (!net || plans.size() >= kMaxPlans) return;
    // The working extents planned already for this configuration.
    std::vector<std::pair<uint32_t, uint32_t>> covered;
    for (const auto& p : plans)
        if (p.format == last_format && p.net == net_want)
            covered.push_back({p.ww, p.wh});
    for (const auto& e : cache)
        if (same_config(e, last_format)) {
            uint32_t ww = 0, wh = 0;
            if (const auto c = e.runtime->plan()) { uint32_t sh = 0; plan_extent(*c, &ww, &wh, &sh); covered.push_back({ww, wh}); }
        }
    const NetworkModel model = net->runtime->network();
    RuntimeConfig config = make_config(last_w, last_h, last_format);
    config.plan_only = true;
    const TemporalConfig temporal = make_temporal();
    const HostDevice host = make_host();
    building = true; build_plan = true;
    build_w = last_w; build_h = last_h; build_format = last_format;
    build_layer = call_layer;
    build_net = net_want;
    build_started = std::chrono::steady_clock::now();
    const std::pair<uint32_t, uint32_t> around{last_w, last_h};
    // No bigger than the biggest frame this feature asked for, or the game's guides when they are bigger (allocated at
    // its biggest render size): a plan above the game's render size is never run.
    uint64_t limit_px = 0;
    if (const auto m = feature_max.find(current_feature); m != feature_max.end())
        limit_px = uint64_t(m->second.first) * m->second.second;
    limit_px = std::max({limit_px, size_hint_px, uint64_t(last_w) * last_h});
    build_thread = std::thread([this, host, config, temporal, model, covered, around, limit_px]() mutable {
        test_plan_delay();   // NR_TEST_PLAN_DELAY_MS (tests only)
        const auto t0 = std::chrono::steady_clock::now();
        std::unique_ptr<Runtime> made;
        std::string error;
        try {
            // The nearest working extent not planned, along the frame's aspect, within half to one and a half its size.
            const float scale = 1.0f;
            const double aspect = double(around.first) / double(around.second);
            for (uint32_t step = 8; step <= around.second / 2 && !made; step += 8)
                for (int sign : {-1, 1}) {
                    const int64_t hh = int64_t(around.second) + sign * int64_t(step);
                    const uint32_t ch = uint32_t(hh), cw = uint32_t(std::lround(double(hh) * aspect));
                    if (hh < 64 || cw < 64) continue;
                    if (uint64_t(cw) * ch > limit_px) continue;
                    uint32_t ww = 0, wh = 0;
                    working_extent(model, scale, cw, ch, &ww, &wh);
                    if (std::find(covered.begin(), covered.end(), std::make_pair(ww, wh)) != covered.end()) continue;
                    config.width = cw;
                    config.height = plan_height(model, scale, cw, ch);
                    made = [&] {   // its memory under its network in NR Control's VRAM breakdown
                nr::vram::Scope owner(nr::vram::kUnset, config_net(config));
                return std::make_unique<Runtime>(host, config, ControlMaskConfig{}, temporal);
            }();
                    break;
                }
        } catch (const std::exception& e) {
            error = e.what();
        }
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        std::lock_guard<std::mutex> guard(build_lock);
        if (!made && error.empty()) error = "nothing left to plan around this size";
        built = std::move(made); build_error = error; build_seconds = seconds; build_done = true; build_oom = false;
    });
}

// The image heap for the network memory the running runtime is in: asked for in the background when the frame size
// moves (Runtime::image_heap_wanted), handed over here when made.
void Session::Impl::heap_poll() {
    {
        std::lock_guard<std::mutex> guard(heap_lock);
        if (heap_done) {
            heap_done = false; heap_busy = false;
            let_end(heap_thread);
            for (auto& e : cache)
                if (e.runtime->network_id() == heap_for) { e.runtime->adopt_image_heap(heap_made); break; }
            if (!heap_made) log("[nr] the image heap for the changing frame size could not be made");
            heap_made.reset();
        }
        if (heap_busy) return;
    }
    // the memory a waiting frame asked for (inframe), else the running one's while the size moves
    const Runtime* target = nullptr;
    if (heap_ask) {
        for (auto& e : cache)
            if (e.runtime->network_id() == heap_ask) { target = e.runtime.get(); break; }
        heap_ask = nullptr;
    }
    if (!target && runtime && drs_active()) target = runtime;
    if (!target) return;
    const uint64_t region = target->image_heap_wanted();
    if (!region) return;
    {
        std::lock_guard<std::mutex> guard(heap_lock);
        if (heap_busy) return;
        heap_busy = true;
        heap_for = target->network_id();
    }
    const HostDevice host = make_host();
    const int net = net_of(*target);
    heap_thread = std::thread([this, host, region, net] {
        nr::vram::Scope owner(nr::vram::kUnset, net);
        auto made = allocate_image_heap(host, region);
        std::lock_guard<std::mutex> guard(heap_lock);
        heap_made = std::move(made); heap_done = true;
    });
}

// The D3D12 passthrough is off again (its canary did not hit): what it ruled out is decided as on the bridge.
void Session::Impl::recheck_availability() {
    if (native_epoch == g_native_epoch.load()) return;
    availability_checked = false;
}

void Session::Impl::resize_history_poll() {
    const auto now = std::chrono::steady_clock::now();
    if (now - resize_history_read <= std::chrono::seconds(1)) return;
    resize_history_read = now;
    std::string v = nr::ini_network_key(root + "\\dlssnr-amd.ini", "resize history");
    for (auto& c : v) c = char(std::tolower(static_cast<unsigned char>(c)));
    const bool on = v == "1" || v == "true" || v == "on" || v == "yes";
    if (on != resize_history)
        log("[nr] Resize History = %d: a feature at a new size %s", on ? 1 : 0,
            on ? "keeps its history, scaled to the new size" : "starts its history afresh (as NVIDIA)");
    resize_history = on;
    feature_owners->resize_history.store(on, std::memory_order_relaxed);
}

// What can run in this run, from the files installed, this build and the game's device; a UI shows the reason
// beside a network that cannot, and the hotkey skips it. A build that falls back later says more (network_note).
void Session::Impl::check_availability() {
    if (!handles.device && !g_d3d12_native.load()) return;
    native_epoch = g_native_epoch.load();
    availability_checked = true;
    for (int i = 0; i < nr::kNetworkChoices; ++i) net_switch.unavailable(i, "");
    auto exists = [&](const char* rel) {
        const DWORD a = nr::u8::attributes((root + "\\" + rel).c_str());
        return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
    };
    // CC_SMALL_FP8_OPTIMIZED and CC_SILVER_AARDWOLD_OPTIMIZED read their SPIR-V from dlssnr-amd/ (the Linux
    // network's, RDNA4) and from the ACO bundle's own gfx11 builds on RDNA3 (nr_runtime.cpp): what is installed is
    // the folder that arch reads.
    const nr::arch::GpuArch arch = g_d3d12_native.load() ? nr::arch::GpuArch(g_d3d12_native_arch.load()) : make_host().arch;
    checked_arch.store(int(arch));
    const char* x_attention = nullptr;
    const char* xp_pool = nullptr;   // CC_SMALL_FP8_OPTIMIZED at Performance's own folder
    const char* o_attention = nullptr;
    switch (arch) {
    case nr::arch::GpuArch::rdna4:
        x_attention = "dlssnr-amd\\CC_SMALL_FP8_OPTIMIZED\\shaders\\fixed-attention.txt";
        xp_pool = "dlssnr-amd\\CC_SMALL_FP8_OPTIMIZED-performance\\shaders\\vit-kv-pool.txt";
        o_attention = "dlssnr-amd\\CC_SILVER_AARDWOLD_OPTIMIZED\\shaders\\fixed-attention.txt";
        break;
    case nr::arch::GpuArch::rdna3:
        x_attention = "dlssnr-amd\\aco\\rdna3\\CC_SMALL_FP8_OPTIMIZED\\shaders\\fixed-attention.txt";
        xp_pool = "dlssnr-amd\\aco\\rdna3\\CC_SMALL_FP8_OPTIMIZED-performance\\shaders\\vit-kv-pool.txt";
        o_attention = "dlssnr-amd\\aco\\rdna3\\CC_SILVER_AARDWOLD_OPTIMIZED\\shaders\\fixed-attention.txt";
        break;
    case nr::arch::GpuArch::unknown: case nr::arch::GpuArch::rdna1: case nr::arch::GpuArch::rdna2: {
        const std::string why = std::string("NR has no network for this GPU (") + nr::arch::name(arch) + ")";
        for (int i = 0; i < nr::kNetworkChoices; ++i) net_switch.unavailable(i, why);
        return;
    }
    }
    const bool rdna3 = arch == nr::arch::GpuArch::rdna3;
    if (!exists("dlssnr-amd\\CC_SMALL_FP8.bin"))
        net_switch.unavailable(nr::kSmallFp8, "needs the model of the 310.9.16 nvngx_dlssnr.dll (install.ps1 -Dll)");
    if (!exists("dlssnr-amd\\CC_SILVER_AARDWOLD.bin"))
        net_switch.unavailable(nr::kSilverAardwold, "the model file is missing (run install.bat again)");
    // CC_SMALL_FP8_OPTIMIZED (Quality; ACO Mode only, as CC_SILVER_AARDWOLD_OPTIMIZED), then Performance: Quality's
    // needs and its own shaders, then Ultra Performance: Performance's needs and its int4 layers (RDNA4)
    if (!exists(x_attention))
        net_switch.unavailable(nr::kSmallFp8Optimized, "not installed (run install.bat again)");
    else if (!exists("dlssnr-amd\\CC_SMALL_FP8_OPTIMIZED.bin"))
        net_switch.unavailable(nr::kSmallFp8Optimized, "needs the model of the 310.9.16 nvngx_dlssnr.dll (install.ps1 -Dll)");
    else if (!g_d3d12_native.load() && nr::binary::directory().empty())
        net_switch.unavailable(nr::kSmallFp8Optimized, nr::binary::disabled_why().empty()
            ? std::string("needs ACO Mode, which is off for this run")
            : "needs ACO Mode, which is off for this run: " + nr::binary::disabled_why());
    else if (!g_d3d12_native.load() && !nr::binary::enabled(handles.device))
        net_switch.unavailable(nr::kSmallFp8Optimized, "the game's device has no pipeline binaries (ACO Mode)");
    if (!net_switch.reason(nr::kSmallFp8Optimized).empty())
        net_switch.unavailable(nr::kSmallFp8OptimizedPerformance, net_switch.reason(nr::kSmallFp8Optimized));
    else if (!exists(xp_pool))
        net_switch.unavailable(nr::kSmallFp8OptimizedPerformance, "not installed (run install.bat again)");
    if (!net_switch.reason(nr::kSmallFp8OptimizedPerformance).empty())
        net_switch.unavailable(nr::kSmallFp8OptimizedUltra, net_switch.reason(nr::kSmallFp8OptimizedPerformance));
#if NR_INT4
    else if (rdna3 && !exists("dlssnr-amd\\aco\\rdna3\\CC_SMALL_FP8_OPTIMIZED-ultra\\shaders\\vit-int4.txt"))
        net_switch.unavailable(nr::kSmallFp8OptimizedUltra, "its RDNA3 int4 layers are not installed (run install.bat again)");
    else if (!exists("dlssnr-amd\\CC_SMALL_FP8_OPTIMIZED-ultra\\settings.txt"))
        net_switch.unavailable(nr::kSmallFp8OptimizedUltra, "its int4 layers are not installed (run install.bat again)");
    else if (!exists("dlssnr-amd\\CC_SMALL_FP8_OPTIMIZED_INT4.bin"))
        net_switch.unavailable(nr::kSmallFp8OptimizedUltra, "its int4 weights were not made at install (run install.bat again)");
#else
    else
        net_switch.unavailable(nr::kSmallFp8OptimizedUltra, "its int4 layers are not in this build");
#endif
    // CC_SILVER_AARDWOLD_OPTIMIZED (Quality; ACO Mode only), then its int4 layers on top (Balanced, then Performance,
    // Ultra Performance)
    if (!exists("dlssnr-amd\\CC_SILVER_AARDWOLD.bin"))
        net_switch.unavailable(nr::kSilverAardwoldOptimizedFp8, "the model file is missing (run install.bat again)");
    else if (!exists(o_attention))
        net_switch.unavailable(nr::kSilverAardwoldOptimizedFp8, "not installed (run install.bat again)");
    else if (!exists("dlssnr-amd\\CC_SILVER_AARDWOLD_OPTIMIZED.bin"))
        net_switch.unavailable(nr::kSilverAardwoldOptimizedFp8, "its weights were not made at install (run install.bat again)");
    else if (!g_d3d12_native.load() && nr::binary::directory().empty())
        net_switch.unavailable(nr::kSilverAardwoldOptimizedFp8, nr::binary::disabled_why().empty()
            ? std::string("needs ACO Mode, which is off for this run")
            : "needs ACO Mode, which is off for this run: " + nr::binary::disabled_why());
    else if (!g_d3d12_native.load() && !nr::binary::enabled(handles.device))
        net_switch.unavailable(nr::kSilverAardwoldOptimizedFp8, "the game's device has no pipeline binaries (ACO Mode)");
    if (!net_switch.reason(nr::kSilverAardwoldOptimizedFp8).empty())
        net_switch.unavailable(nr::kSilverAardwoldOptimized, net_switch.reason(nr::kSilverAardwoldOptimizedFp8));
#if NR_INT4
    else if (rdna3 && !exists("dlssnr-amd\\aco\\rdna3\\CC_SILVER_AARDWOLD_OPTIMIZED-balanced\\shaders\\shader-constants.txt"))   // RDNA3: the bundle's gfx11 int4 records
        net_switch.unavailable(nr::kSilverAardwoldOptimized, "its RDNA3 int4 layers are not installed (run install.bat again)");
    else if (!exists("dlssnr-amd\\CC_SILVER_AARDWOLD_OPTIMIZED-balanced\\settings.txt"))
        net_switch.unavailable(nr::kSilverAardwoldOptimized, "its int4 layers are not installed (run install.bat again)");
    else if (!exists("dlssnr-amd\\CC_SILVER_AARDWOLD_OPTIMIZED_INT4.bin"))
        net_switch.unavailable(nr::kSilverAardwoldOptimized, "its int4 weights were not made at install (run install.bat again)");
#else
    else
        net_switch.unavailable(nr::kSilverAardwoldOptimized, "its int4 layers are not in this build");
#endif
    // Performance and Ultra Performance: Balanced's needs (the int4 weights are one file, their FP8 weights in the
    // optimized pack) and their own data
    for (const auto& [lv, dir] : {std::pair<int, const char*>{nr::kSilverAardwoldOptimizedPerformance, "dlssnr-amd\\CC_SILVER_AARDWOLD_OPTIMIZED-performance\\settings.txt"},
                                  std::pair<int, const char*>{nr::kSilverAardwoldOptimizedUltra, "dlssnr-amd\\CC_SILVER_AARDWOLD_OPTIMIZED-ultra\\settings.txt"}}) {
        if (!net_switch.reason(nr::kSilverAardwoldOptimized).empty())
            net_switch.unavailable(lv, net_switch.reason(nr::kSilverAardwoldOptimized));
        else if (!exists(dir))
            net_switch.unavailable(lv, "not installed (run install.bat again)");
    }
}

void Session::Impl::release_output() {
    if (output) { output->Release(); output = nullptr; }
    output_vk = ResourceHandle{};
}

void Session::Impl::release_invalidator() {
    if (invalidator_gpu_heap) { invalidator_gpu_heap->Release(); invalidator_gpu_heap = nullptr; }
    if (invalidator_cpu_heap) { invalidator_cpu_heap->Release(); invalidator_cpu_heap = nullptr; }
    if (invalidator) { invalidator->Release(); invalidator = nullptr; }
}

// A 2x1 R32_UINT texture and the two descriptors a ClearUAV needs. Two texels
// because the clear below asks for ONE of them: see forget_bound_pipeline.
bool Session::Impl::ensure_invalidator(ID3D12Device* device) {
    if (invalidator && invalidator_cpu_heap && invalidator_gpu_heap) return true;
    if (invalidator_failed || !device) return false;

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = 2;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_R32_UINT;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                 IID_PPV_ARGS(&invalidator));
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 1;
    if (SUCCEEDED(hr))
        hr = device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&invalidator_cpu_heap));
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (SUCCEEDED(hr))
        hr = device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&invalidator_gpu_heap));
    if (FAILED(hr)) {
        release_invalidator();
        invalidator_failed = true;
        log("[nr] could not build the pipeline invalidator (0x%08lX); a second neural pass in one "
            "command list will leave the caller's next dispatch bound to our kernel",
            (unsigned long)hr);
        return false;
    }

    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = DXGI_FORMAT_R32_UINT;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    device->CreateUnorderedAccessView(invalidator, nullptr, &uav,
                                      invalidator_cpu_heap->GetCPUDescriptorHandleForHeapStart());
    device->CreateUnorderedAccessView(invalidator, nullptr, &uav,
                                      invalidator_gpu_heap->GetCPUDescriptorHandleForHeapStart());
    return true;
}

// **Why a ClearUAV of two texels is the fix for multipass.** Measured with
// a D3D12 test harness, which drives our _nvngx.dll the way
// OptiScaler does, with OptiScaler's own codec shader between and after the
// evaluates, and reads every surface back:
//
//   one pass  - the caller's dispatch after the evaluate is correct.
//   two passes- the clamp (after the FIRST evaluate) is correct; every dispatch
//               after the SECOND evaluate runs our last network kernel instead
//               of the caller's shader. Its target is never written, so the
//               frame keeps whatever it held: the unedited picture. That is the
//               NR-off picture, exactly as reported in the game.
//
// The cause is in vkd3d-proton (libs/vkd3d/command.c). It tracks TWO pipelines:
// `state`/`current_pipeline`, the D3D12-level one, and `command_buffer_pipeline`,
// what it believes is really bound in the VkCommandBuffer. Our
// SetPipelineState(nullptr) below clears the first, so the caller's next
// SetPipelineState is not deduplicated at the D3D12 level - but the bind itself
// is still skipped, because the recomputed VkPipeline equals
// `command_buffer_pipeline`. The first dispatch after a recording escapes only
// because that caller pipeline had never been bound in this command buffer yet.
//
// vkd3d has exactly one mechanism for "something bound its own pipeline behind
// my back": d3d12_command_list_invalidate_current_pipeline(list, meta_shader=true),
// which sets `command_buffer_pipeline = VK_NULL_HANDLE` - "just pretend we never
// bound anything". It runs when vkd3d dispatches one of its own meta shaders, and
// (newer vkd3d-proton) in ID3D12DXVKInteropDevice1::BeginVkCommandBufferInterop with
// all the list's other bindings - the way Session::set_keep_caller_state records. ClearUnorderedAccessViewUint takes that path whenever
// its fast path cannot serve the clear, and a rect covering PART of the image is
// refused by the fast path (d3d12_command_list_clear_uav_builtin: "Accept a
// single full-subresource rect"). So: two texels, clear one.
//
// It costs one tiny meta dispatch per evaluate and touches no state the caller
// can observe - unlike ClearState, which would do the same job by also throwing
// away the caller's render targets and bindings.
void Session::Impl::forget_bound_pipeline(ID3D12Device* device, ID3D12GraphicsCommandList* list) {
    if (!ensure_invalidator(device)) return;
    const UINT zero[4] = {0, 0, 0, 0};
    const D3D12_RECT rect{0, 0, 1, 1};   // half of a 2x1 image: the fast path must refuse it
    list->ClearUnorderedAccessViewUint(invalidator_gpu_heap->GetGPUDescriptorHandleForHeapStart(),
                                       invalidator_cpu_heap->GetCPUDescriptorHandleForHeapStart(),
                                       invalidator, zero, 1, &rect);
}

bool Session::Impl::ensure_output(ID3D12Device* device, uint32_t w, uint32_t h, DXGI_FORMAT dxgi) {
    if (output) {
        const auto desc = output->GetDesc();
        if (desc.Width == w && desc.Height == h && desc.Format == dxgi) return true;
        release_output();
    }
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = w; desc.Height = h; desc.DepthOrArraySize = 1; desc.MipLevels = 1;
    desc.Format = dxgi; desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (test_fault("d12_resource") ||
        FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                               D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                               __uuidof(ID3D12Resource),
                                               reinterpret_cast<void**>(&output)))) {
        status = "could not allocate the render-resolution output";
        return false;
    }
    output_vk = colour_handle(device, output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (!output_vk.usable()) {
        release_output();
        status = "the output has no Vulkan image; this is not vkd3d-proton";
        return false;
    }
    return true;
}

namespace {

// (the .asi, a dynamic resolution) the call's picture inside a larger texture of its own (EngineResources::picture_*), and a
// frame narrowed to it: width / height the picture, image_width / image_height the texture (read through copies, not in place)
bool picture_inside(const Session::EngineResources& r, uint32_t w, uint32_t h) {
    return r.picture_width && r.picture_height && r.picture_width <= w && r.picture_height <= h &&
           (r.picture_width < w || r.picture_height < h);
}
void narrow(ColourFrame* f, uint32_t w, uint32_t h) {
    f->image_width = f->width; f->image_height = f->height;
    f->width = w; f->height = h;
}

// One place turns a D3D12 resource into the ColourFrame the runtime wants, so
// colour, motion and depth cannot drift apart in layout handling.
bool fill(ColourFrame* out, const ResourceHandle& handle) {
    if (!handle.usable()) return false;
    out->image = handle.image;
    out->format = handle.format;
    out->width = handle.width; out->height = handle.height;
    out->before = out->after = handle.layout;
    out->usage = handle.usage;
    return true;
}

// Narrow a guide to the part of it the game rendered into: its subrect's base and extent, which the
// runtime reads from (EngineFrame::motion_x/depth_x and the narrowed width/height) - its blits take
// the region as their source rectangle, the in-place motion sample maps uv into it. A base outside
// the texture keeps the whole allocation (logged once).
void apply_guide_subrect(ColourFrame* guide, const Session::Subrect& want, const char* what,
                         uint32_t* base_x, uint32_t* base_y) {
    if (!guide->image) return;
    const uint32_t aw = guide->width, ah = guide->height;
    const int which = what[0] == 'd' ? 0 : 1;
    if (want.x >= aw || want.y >= ah) {
        static bool outside[2] = {false, false};
        if (!outside[which]) {
            outside[which] = true;
            log("[nr] the %s guide's subrect starts at (%u,%u), outside its %ux%u texture; the whole texture is used",
                what, want.x, want.y, aw, ah);
        }
        return;
    }
    // The region the game rendered into: from the base, the given extent (or the
    // rest of the texture), clipped to the texture - NVIDIA's own reading of the
    // subrect (base and extent, nvngx_dlssnr.dll 0x180022278).
    const uint32_t w = want.width ? std::min(want.width, aw - want.x) : aw - want.x;
    const uint32_t h = want.height ? std::min(want.height, ah - want.y) : ah - want.y;
    *base_x = want.x; *base_y = want.y;
    // A depth region that is not the whole image is read through the runtime's
    // copy, not sampled in place. Motion keeps its usage: it is sampled in place
    // through the region's base and share of the allocation.
    if (which == 0 && (w < aw || h < ah)) guide->usage = 0;
    guide->width = w; guide->height = h;
    if (want.x || want.y) {
        static bool noted[2] = {false, false};
        if (!noted[which]) {
            noted[which] = true;
            log("[nr] the %s guide's region starts at (%u,%u): %ux%u of the %ux%u texture", what, want.x, want.y,
                w, h, aw, ah);
        }
    }
}

}  // namespace

bool Session::Impl::ensure_d3d12_device(ID3D12Device* device) {
    // The native runtime (or NR_BRIDGE=1): our own device on the game's adapter.
    if (mode == Mode::Unknown) decide_mode(device_handles(device).valid());
    if (mode == Mode::Bridge) {
#if defined(__i386__)
        status = "Native D3D12 is not supported by the 32-bit add-on";
        if (!failed) log("[nr] %s", status.c_str());
        failed = true;
        return false;
#else
        return ensure_bridge(device->GetAdapterLuid());
#endif
    }
    if (handles.valid() && access.valid()) return true;
    if (!handles.valid()) {
        handles = device_handles(device);
        vkd3d_device = handles.valid();
        if (!handles.valid()) {
            status = "no Vulkan device underneath; not running on vkd3d-proton";
            failed = true;
            log("[nr] %s", status.c_str());
            return false;
        }
    }
    if (!access.valid() && !d3d12_queue_access(device, &access, &owned_queue)) {
        status = "vkd3d-proton would not hand out a queue; the weights cannot be uploaded";
        failed = true;
        log("[nr] %s", status.c_str());
        return false;
    }
    return true;
}

// ---- the bridge -------------------------------------------------------------------------------------

bool Session::Impl::decide_mode(bool interop_present) {
    if (mode != Mode::Unknown) return mode == Mode::Bridge;
    static const bool forced = [] {
        char v[4] = {};
        const DWORD n = GetEnvironmentVariableA("NR_BRIDGE", v, sizeof v);
        return n > 0 && n < sizeof v && v[0] == '1';
    }();
    mode = interop_present && !forced ? Mode::Interop : Mode::Bridge;
    if (mode == Mode::Bridge)
        log("[nr] %s: the network runs on a Vulkan device of its own beside the game's D3D device",
            interop_present ? "NR_BRIDGE=1" : "native D3D runtime");
    return mode == Mode::Bridge;
}

bool Session::Impl::ensure_bridge(const LUID& luid) {
    if (bdev) return true;
    std::string why;
    bdev = bridge::Device::get(luid, &why);
    if (!bdev) {
        status = "neural rendering unavailable: " + why;
        failed = true;
        return false;
    }
    handles = bdev->handles();
    access.queue = bdev->queue();
    access.family = bdev->family();
    // Our queue is ours: the only other submitter is the build thread's weight upload.
    bridge::Device* d = bdev;
    access.lock = access.lock_quiet = [d] { d->lock(); };
    access.unlock = access.unlock_quiet = [d] { d->unlock(); };
    return true;
}

bool Session::Impl::ensure_shared(bridge::Image& image, uint32_t w, uint32_t h, DXGI_FORMAT format,
                                  ID3D12Device* d12, ID3D11Device* d11, const char* what, ID3D10Device* d10) {
    const void* device = d12 ? static_cast<const void*>(d12) : d11 ? static_cast<const void*>(d11) : d10;
    if (image.matches(w, h, format, device)) return true;
    if (image) {
        retired_images.push_back({image, bridge_runs + 16});
        image = bridge::Image{};
    }
    std::string why;
    const bool ok = d12 ? bdev->create_d3d12(d12, w, h, format, &image, &why)
                  : d11 ? bdev->create_d3d11(d11, w, h, format, &image, &why)
                        : bdev->create_d3d10(d10, w, h, format, &image, &why);
    if (!ok) {
        status = std::string("the shared ") + what + " image: " + why;
        thread_local std::string said;
        if (said != status) { said = status; log("[nr] bridge: %s", status.c_str()); }
        return false;
    }
    log("[nr] bridge: shared %s image %ux%u, DXGI format %u, VkFormat %u%s", what, w, h, unsigned(format),
        unsigned(image.format), image.storage ? "" : " (no storage use)");
    return true;
}

void Session::Impl::sweep_retired_images() {
    for (auto it = retired_images.begin(); it != retired_images.end();) {
        // Not before 16 more hand-overs, not while a job of ours (recorded or running) uses it, and a
        // D3D12 one not before its queue has got past the frames that copied out of it.
        if (bridge_runs < it->after || bdev->busy(it->image.image)) { ++it; continue; }
        if (it->mark == ~0ull) { it->mark = bdev->hand_over_mark(); ++it; continue; }
        ID3D12Resource* r12 = nullptr;
        const bool d3d12 = it->image.d3d && SUCCEEDED(it->image.d3d->QueryInterface(IID_PPV_ARGS(&r12))) && r12;
        if (r12) r12->Release();
        if (d3d12 && !bdev->hand_over_passed(it->mark)) { ++it; continue; }
        bdev->destroy(it->image);
        it = retired_images.erase(it);
    }
}

namespace {

void add_transition(std::vector<D3D12_RESOURCE_BARRIER>& v, ID3D12Resource* r, D3D12_RESOURCE_STATES from,
                    D3D12_RESOURCE_STATES to) {
    if (!r || from == to) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    v.push_back(b);
}

void flush_barriers(ID3D12GraphicsCommandList* list, std::vector<D3D12_RESOURCE_BARRIER>& v) {
    if (!v.empty()) list->ResourceBarrier(UINT(v.size()), v.data());
    v.clear();
}

ID3D12Resource* d3d12_of(const bridge::Image& image) { return static_cast<ID3D12Resource*>(image.d3d); }

ColourFrame bridge_frame(const bridge::Image& image) {
    ColourFrame f{};
    f.image = image.image;
    f.format = image.format;
    f.width = image.width;
    f.height = image.height;
    f.before = f.after = VK_IMAGE_LAYOUT_GENERAL;
    f.usage = image.usage;
    return f;
}

}  // namespace

ID3D12GraphicsCommandList* Session::Impl::next_own_list(ID3D12Device* device) {
    if (!own_lists_fence &&
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&own_lists_fence))))
        return nullptr;
    const uint64_t completed = own_lists_fence->GetCompletedValue();
    if (completed == UINT64_MAX) { if (bdev) bdev->lost("the game's D3D12 device was removed"); return nullptr; }
    OwnList* pick = nullptr;
    for (auto& l : own_lists)
        if (l.done <= completed && l.done < ~0ull - 1) { pick = &l; break; }
    if (!pick && own_lists.size() >= 8) {
        // Every one is still on the GPU: wait for the oldest, at most a second.
        OwnList* oldest = &own_lists[0];
        for (auto& l : own_lists) if (l.done < oldest->done) oldest = &l;
        HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (event && SUCCEEDED(own_lists_fence->SetEventOnCompletion(oldest->done, event)))
            WaitForSingleObject(event, 1000);
        if (event) CloseHandle(event);
        if (own_lists_fence->GetCompletedValue() < oldest->done) return nullptr;
        pick = oldest;
    }
    if (pick) {
        if (FAILED(pick->allocator->Reset()) || FAILED(pick->list->Reset(pick->allocator, nullptr))) return nullptr;
    } else {
        OwnList l;
        if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&l.allocator))) ||
            FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, l.allocator, nullptr,
                                             IID_PPV_ARGS(&l.list)))) {
            if (l.allocator) l.allocator->Release();
            return nullptr;
        }
        own_lists.push_back(l);
        pick = &own_lists.back();
    }
    pick->done = ~0ull;   // recording; given its value when executed
    return pick->list;
}

void Session::Impl::release_bridge() {
    if (!bdev) return;
    bdev->wait_idle();
    if (own_lists_fence) {
        HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (event && SUCCEEDED(own_lists_fence->SetEventOnCompletion(own_lists_value, event)))
            WaitForSingleObject(event, 1000);
        if (event) CloseHandle(event);
    }
    for (auto& l : own_lists) {
        if (l.list) l.list->Release();
        if (l.allocator) l.allocator->Release();
    }
    own_lists.clear();
    if (own_lists_fence) { own_lists_fence->Release(); own_lists_fence = nullptr; }
    // The D3D sides are released once the game's queue is past what it was given so far (bury): a
    // command list recorded with our copies can still be executed after the session is gone.
    for (auto& t : twins) bdev->bury(t.image);
    twins.clear();
    for (auto& r : retired_images) bdev->bury(r.image);
    retired_images.clear();
    if (own_queue) { own_queue->Release(); own_queue = nullptr; }
}

bridge::Job* Session::Impl::begin_job(std::string* why) {
    {
        // Every network still ours whose recorded frame was not run (not only the current one: another runtime of the
        // same network memory must not take that memory as made ready - Runtime::drop_history).
        std::lock_guard<std::mutex> guard(drops->m);
        for (auto& e : cache)
            if (drops->runtimes.erase(e.runtime.get())) {
                e.runtime->drop_history();
                log("[nr] bridge: a recorded frame was not run; the network's history starts again");
            }
    }
    return bdev->begin(why, nullptr);
}

void Session::Impl::own_job(bridge::Job* job) {
    const void* owner = runtime;
    bdev->set_owner(job, owner);
    if (!owner) return;
    auto box = drops;
    bdev->on_drop(job, [box, owner] {
        std::lock_guard<std::mutex> guard(box->m);
        box->runtimes.insert(owner);
    });
}

namespace {
// A resource the bridge copies whole with CopyResource into its one-mip, one-layer, single-sample twin.
bool plain_2d(const D3D12_RESOURCE_DESC& d) {
    return d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.MipLevels == 1 && d.DepthOrArraySize == 1 &&
           d.SampleDesc.Count == 1;
}
// A state that only reads: what the recording does with such a resource is not copied back.
bool read_only(D3D12_RESOURCE_STATES s) {
    const auto kReads = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_INDEX_BUFFER |
                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                            D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT | D3D12_RESOURCE_STATE_COPY_SOURCE |
                            D3D12_RESOURCE_STATE_DEPTH_READ;
    return s != D3D12_RESOURCE_STATE_COMMON && (s & ~kReads) == 0;
}
}  // namespace

Session::Impl::Twin* Session::Impl::twin_for(const void* resource, uint32_t w, uint32_t h, DXGI_FORMAT source_format,
                                             bool depth, DXGI_FORMAT format, ID3D12Device* d12, ID3D11Device* d11,
                                             ID3D10Device* d10, std::string* why) {
    for (auto it = twins.begin(); it != twins.end(); ++it)
        if (it->resource == resource) {
            if (it->width == w && it->height == h && it->source_format == source_format && it->depth == depth &&
                it->image.matches(w, h, format, d12 ? static_cast<const void*>(d12) : d11 ? static_cast<const void*>(d11) : d10)) {
                it->used = bridge_runs;
                return &*it;
            }
            retired_images.push_back({it->image, bridge_runs + 16});   // the resource changed: a new twin
            twins.erase(it);
            break;
        }
    Twin t;
    t.resource = resource; t.width = w; t.height = h; t.source_format = source_format; t.depth = depth;
    t.used = bridge_runs;
    const bool ok = d12 ? bdev->create_d3d12(d12, w, h, format, &t.image, why, depth)
                  : d11 ? bdev->create_d3d11(d11, w, h, format, &t.image, why, depth)
                        : bdev->create_d3d10(d10, w, h, format, &t.image, why);
    if (!ok) return nullptr;
    if (depth && !t.image.storage) {
        *why = "the shared depth image cannot be written by a shader";
        bdev->destroy(t.image);
        return nullptr;
    }
    log("[nr] bridge: twin %ux%u, DXGI format %u -> %u, VkFormat %u%s", w, h, unsigned(source_format), unsigned(format),
        unsigned(t.image.format), depth ? " (depth)" : "");
    twins.push_back(t);
    return &twins.back();
}

void Session::Impl::sweep_twins() {
    // A twin no recording has looked up for a while: its resource is likely gone (or no longer handed to us).
    for (auto it = twins.begin(); it != twins.end();)
        if (bridge_runs - it->used > 240) {
            retired_images.push_back({it->image, bridge_runs + 16});
            it = twins.erase(it);
        } else {
            ++it;
        }
    sweep_retired_images();
}

ResourceHandle Session::Impl::lookup12(Recording& rec, ID3D12Resource* r, D3D12_RESOURCE_STATES state, bool colour) {
    if (!rec.impl) return colour ? colour_handle(rec.device, r, state) : resource_handle(rec.device, r, state);
    ResourceHandle h{};
    if (!r) return h;
    const bool write = !read_only(state);
    for (auto& u : rec.uses)
        if (u.resource == r) {
            u.write = u.write || (write && !u.twin->depth);
            return u.handle;
        }
    const D3D12_RESOURCE_DESC d = r->GetDesc();
    h.dxgi = d.Format; h.width = uint32_t(d.Width); h.height = d.Height;
    if (!plain_2d(d)) return h;
    const bool depth = (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
    std::string why;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    if (depth) {
        if (d.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) why = "the depth buffer denies shader reads";
        else if (bridge::depth_view_format(d.Format) == DXGI_FORMAT_UNKNOWN)
            why = "the depth buffer's DXGI format " + std::to_string(unsigned(d.Format)) + " cannot be read";
        else if (depth12.ready(rec.device, &why)) format = DXGI_FORMAT_R32_FLOAT;
    } else {
        format = bridge::shared_format(d.Format);
        if (format == DXGI_FORMAT_UNKNOWN) why = "DXGI format " + std::to_string(unsigned(d.Format)) + " is not one the bridge carries";
    }
    // The twin is made on the resource's own device and matched by it, not by the device the caller came with: two
    // paths can hand over the same resource with different device pointers when another component wraps the game's
    // queue or lists (Forza Horizon 6: the Present layer and HUD FIX remade the twin at every hand-over and the game
    // ran out of memory in minutes).
    ID3D12Device* owner = nullptr;
    if (FAILED(r->GetDevice(IID_PPV_ARGS(&owner))) || !owner) { owner = rec.device; owner->AddRef(); }
    Twin* t = format == DXGI_FORMAT_UNKNOWN ? nullptr
            : twin_for(r, h.width, h.height, d.Format, depth, format, owner, nullptr, nullptr, &why);
    owner->Release();   // (the device outlives its resources; the twin keeps the pointer only to match by)
    if (!t) {
        thread_local std::string said;
        if (said != why) { said = why; log("[nr] bridge: a resource is not carried: %s", why.c_str()); }
        return h;
    }
    // Copied in now, before the cut: the recording sees the resource as the list has it at this point.
    constexpr auto kCommon = D3D12_RESOURCE_STATE_COMMON;
    constexpr auto kSrc = D3D12_RESOURCE_STATE_COPY_SOURCE, kDst = D3D12_RESOURCE_STATE_COPY_DEST;
    constexpr auto kRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    ID3D12Resource* tw = static_cast<ID3D12Resource*>(t->image.d3d);
    D3D12_RESOURCE_BARRIER b[4];
    UINT bn = 0;
    auto push_transition = [&](ID3D12Resource* res, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
        if (!res || from == to) return;
        D3D12_RESOURCE_BARRIER& t = b[bn++];
        t = {};
        t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        t.Transition.pResource = res;
        t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        t.Transition.StateBefore = from;
        t.Transition.StateAfter = to;
    };
    auto flush = [&] {
        if (bn) { rec.list->ResourceBarrier(bn, b); bn = 0; }
    };
    if (depth) {
        // A read state gains the compute-read bit; a write state (or none) is left for compute reads alone,
        // since read and write bits cannot be combined.
        const D3D12_RESOURCE_STATES depth_read = (state & kRead) ? state : read_only(state) ? (state | kRead) : kRead;
        push_transition(r, state, depth_read);
        push_transition(tw, kCommon, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        flush();
        if (!depth12.record(rec.device, rec.list, r, tw, &why)) log("[nr] bridge: depth copy failed: %s", why.c_str());
        push_transition(r, depth_read, state);
        push_transition(tw, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kCommon);
    } else {
        push_transition(r, state, kSrc);
        push_transition(tw, kCommon, kDst);
        flush();
        rec.list->CopyResource(tw, r);
        push_transition(r, kSrc, state);
        push_transition(tw, kDst, kCommon);
    }
    flush();
    bdev->acquire(rec.job, {&t->image});
    h.image = t->image.image;
    h.format = t->image.format;
    h.layout = VK_IMAGE_LAYOUT_GENERAL;
    h.usage = t->image.usage;
    rec.uses.push_back({r, state, t, write && !depth, h});
    return h;
}

VkCommandBuffer Session::Impl::begin_recording(ID3D12Device* device, ID3D12GraphicsCommandList* list,
                                               Recording& rec) {
    rec.device = device;
    rec.list = list;
    if (mode == Mode::Bridge) {
        // Native D3D12: the list is cut where this recording is (nr_pe_d3d12split.hpp) and the recording runs between
        // the halves on our own device.
        std::string why;
        if (!split::prepare(list, &why)) { status = "the command list cannot be cut yet: " + why; return VK_NULL_HANDLE; }
        rec.state = split::snapshot(list);
        if (!rec.state) { status = "the command list's state is not known"; return VK_NULL_HANDLE; }
        ++bridge_runs;
        sweep_twins();
        rec.job = begin_job(&why);
        if (!rec.job) { status = "neural rendering skipped: " + why; return VK_NULL_HANDLE; }
        rec.impl = this;
        return bdev->command_buffer(rec.job);
    }
    rec.compute_only_was = nrvk::compute_only_recording();
    rec.compute_only_set = true;
    nrvk::compute_only_recording() = list->GetType() == D3D12_COMMAND_LIST_TYPE_COMPUTE;
    if (nrvk::compute_only_recording()) {
        static bool said = false;
        if (!said) {
            said = true;
            log("[nr] a COMPUTE command list recorded into (its commands run on a compute queue): no graphics commands "
                "go into it");
        }
    }
    if (keep_caller_state) {
        if (const VkCommandBuffer cmd = begin_interop_recording(device, list)) {
            rec.interop = true;
            return cmd;
        }
        static bool said = false;
        if (!said) {
            said = true;
            log("[nr] this vkd3d-proton has no interop begin/end (ID3D12DXVKInteropDevice1): the network's commands "
                "leave the command list's compute pipeline state and root signature nulled");
        }
    }
    return command_buffer(list);
}

void Session::Impl::bridge_abandon(Recording& rec) {
    rec.ended = true;
    bdev->abort(rec.job);
    // The copies into the twins are in the list (harmless); the bindings the depth copy made are taken back.
    split::restore(rec.list, rec.state);
}

void Session::Impl::bridge_finish(Recording& rec) {
    rec.ended = true;
    std::string why;
    own_job(rec.job);
    if (!bdev->end(rec.job, &why)) {
        status = why;
        split::restore(rec.list, rec.state);
        return;
    }
    bridge::Device* d = bdev;
    bridge::Job* job = rec.job;
    const uint64_t gen = d->generation(job);
    split::Job between;
    between.run = [d, job, gen](ID3D12CommandQueue* queue) { d->run_between(queue, job, gen); };
    between.discard = [d, job, gen] { d->discard(job, gen); };
    if (!split::cut(rec.list, std::move(between), rec.state, &why)) {
        d->discard(job, gen);
        split::restore(rec.list, rec.state);
        status = "the command list could not be cut: " + why;
        thread_local std::string said;
        if (said != status) { said = status; log("[nr] bridge: %s", status.c_str()); }
        return;
    }
    // Recorded through the list, so into the continuation, after our work.
    std::vector<D3D12_RESOURCE_BARRIER> b;
    for (const auto& u : rec.uses) {
        if (!u.write) continue;
        ID3D12Resource* tw = static_cast<ID3D12Resource*>(u.twin->image.d3d);
        add_transition(b, tw, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        add_transition(b, u.resource, u.state, D3D12_RESOURCE_STATE_COPY_DEST);
        flush_barriers(rec.list, b);
        rec.list->CopyResource(u.resource, tw);
        add_transition(b, tw, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        add_transition(b, u.resource, D3D12_RESOURCE_STATE_COPY_DEST, u.state);
        flush_barriers(rec.list, b);
    }
    static bool first = true;
    if (first) {
        first = false;
        log("[nr] bridge: first recording cut into the game's command list and handed to our device");
    }
}

void Session::Impl::leave_list(ID3D12Device* device, ID3D12GraphicsCommandList* list, Recording& rec) {
    if (rec.impl) { bridge_finish(rec); return; }
    if (rec.interop) return;   // vkd3d-proton re-emits the list's own bindings at its next draw or dispatch
    list->SetPipelineState(nullptr);
    list->SetComputeRootSignature(nullptr);
    forget_bound_pipeline(device, list);
}

std::function<VkCommandBuffer()> Session::Impl::d3d12_piece_next(ID3D12Device* device, D3d12Pieces& p) {
    if (bridge::Job* const job = p.last_rec->job)   // the bridge: the job's own further command buffers, each submitted alone
        return [this, job]() -> VkCommandBuffer { return bdev->piece(job); };
    PresentPieces* const pieces = t_present_pieces;
    if (!pieces || !pieces->next_d3d12) return {};
    return [this, device, pieces, &p]() -> VkCommandBuffer {
        ID3D12GraphicsCommandList* const next = pieces->next_d3d12();
        if (!next) return VK_NULL_HANDLE;
        ++pieces->parts;
        p.recs.push_back(std::make_unique<Recording>());
        const VkCommandBuffer c = begin_recording(device, next, *p.recs.back());
        if (!c) return VK_NULL_HANDLE;   // (handed out, it stays empty: the host executes it as it is)
        p.last_list = next; p.last_rec = p.recs.back().get();
        pieces->last_d3d12 = next;
        return c;
    };
}

std::function<VkCommandBuffer()> Session::Impl::vk_piece_next() {
    PresentPieces* const pieces = t_present_pieces;
    if (!pieces || !pieces->next_vk) return {};
    return [pieces]() -> VkCommandBuffer {
        const VkCommandBuffer c = pieces->next_vk();
        if (!c) return VK_NULL_HANDLE;
        ++pieces->parts;
        pieces->last_vk = c;
        return c;
    };
}

Session::Session(std::string root) : impl_(std::make_unique<Impl>()) {
    impl_->root = root.empty() ? std::string(nr::pe::module_folder()) : std::move(root);
    // The runtime's own diagnostics - the build's phase breakdown above all -
    // went to a stdout a game does not have. Send them to the same file
    // everything else here writes to.
    nr::set_log_sink([](const char* line) { log("%s", line); });
    // The build logs the machine's memory at each phase (32-bit: the free address space).
    nr::g_memory_note = [] { return sizeof(void*) == 4 ? address_space_report() : memory_report(); };
    log("[nr] session root %s", impl_->root.c_str());
    // NR_INPUT_CHECK=1 (NR_INPUT_CHECK_DEFAULT for a build that has it on without asking):
    // score what the game hands the network and what it gets back; pictures in
    // dlssnr-amd-check\ beside the log. NR_INPUT_CHECK_PICTURES=n sets how many captures
    // are written as pictures (default 4).
    static const bool input_check = [] {
#ifdef NR_INPUT_CHECK_DEFAULT
        bool on = NR_INPUT_CHECK_DEFAULT != 0;
#else
        bool on = false;
#endif
        char v[16] = {};
        if (GetEnvironmentVariableA("NR_INPUT_CHECK", v, sizeof v) > 0) on = v[0] == '1';
        if (!on) return false;
        int pictures = 4;
        if (GetEnvironmentVariableA("NR_INPUT_CHECK_PICTURES", v, sizeof v) > 0) pictures = std::atoi(v);
        std::string folder = nr::pe::module_folder();
        folder += folder.empty() ? "dlssnr-amd-check" : "\\dlssnr-amd-check";
        if (!nr::u8::make_dir(folder.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) folder.clear();
        nr::set_input_check(true, folder, pictures);
        return true;
    }();
    (void)input_check;
}

void Session::set_motion_point(bool v) { impl_->motion_point = v; }
void Session::set_keep_caller_state(bool v) { impl_->keep_caller_state = v; }

void Session::set_call_network(int network) { impl_->call_net = network; }
void Session::reset_layer_timing(int layer) {
    Impl& s = *impl_;
    ++s.layer_gen[layer];
    s.stage_avg.erase(layer);
    s.outer_avg.erase(layer);
    s.outer_net_avg.erase(layer);
    s.outer_net_run.erase(layer);
    s.outer_seen.erase(layer);
}

void Session::note_frame_generation(int kind, const char* reason) {
    g_fg_reason.store(reason?reason:frame_reuse::fg_unsynced,std::memory_order_relaxed);
    g_frame_generation.store(kind,std::memory_order_release);
}
void Session::note_hud_fix(bool on) { g_hud_fix.store(on, std::memory_order_relaxed); }
// (a Present's even frames lately: stopped - no layers run any more - it goes false by itself)
bool Session::frames_delayed() {
    const int64_t at = g_frames_delayed_ms.load(std::memory_order_relaxed);
    const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    return at && now - at < 200;
}
int Session::frames_delay() { return frames_delayed() ? g_frames_delay.load(std::memory_order_relaxed) : 0; }
bool Session::layers_running() const { return impl_->chain_active(std::chrono::steady_clock::now()); }
const char* Session::delay_block() {
    return g_frame_generation.load(std::memory_order_acquire) == 2 ? g_fg_reason.load(std::memory_order_relaxed)
         : g_hud_fix.load(std::memory_order_relaxed) ? frame_reuse::hud_unsynced : nullptr;
}
int Session::next_frames_delay(){return g_next_frames_delay.load(std::memory_order_acquire);}
void Session::publish_delay(unsigned frames,unsigned next) {
    g_frames_delay.store(int(frames),std::memory_order_relaxed);
    g_next_frames_delay.store(int(next),std::memory_order_release);
    g_frames_delayed_ms.store(frames?std::max<int64_t>(1,std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count()):0,std::memory_order_relaxed);
}
void Session::note_frames_delayed(int frames,int next) {
    if (auto* age=frame_pair::PresentAge::active) {
        age->frames+=unsigned(frames);age->next_frames+=unsigned(next);
    } else publish_delay(unsigned(frames),unsigned(next));
}

void Session::set_call_layer(int layer) {
    impl_->call_layer = layer;
    const auto a = impl_->stage_avg.find(layer);   // a run not timed by the RenoDX stage: the runtime's timing
    if (a != impl_->stage_avg.end()) a->second.renodx_timed = false;
}

void Session::set_history_strength(float v) {
    impl_->history_strength = v;
    for (auto& e : impl_->cache) e.runtime->set_history_strength(v);
    for (auto& [k, e] : impl_->renodx) if (e.one) e.one->set_history_strength(v);
    for (auto& [k, e] : impl_->w2) if (e.one) e.one->set_history_strength(v);
}

void Session::log_totals() {
    static_assert(sizeof(impl_->ran_total) == 8, "counters");
    if (impl_->totals_logged) return;
    impl_->totals_logged = true;
    const uint64_t r = impl_->ran_total + impl_->ran, p = impl_->passed_total + impl_->passed;
    if (r + p)
        log("[nr] session: %llu evaluations ran NR, %llu passed the frame through", (unsigned long long)r,
            (unsigned long long)p);
    if (r + p) nr::pe::stats::log_text(12);
}

Session::~Session() {
    log_totals();
    // A build still running owns nothing the session is about to destroy, but
    // it will hand back a runtime that must be destroyed too: wait for it.
    if (impl_->build_thread.joinable()) impl_->build_thread.join();
    if (impl_->heap_thread.joinable()) impl_->heap_thread.join();
    if (impl_->offload_thread.joinable()) impl_->offload_thread.join();
    for (std::thread& t : impl_->ending_threads) t.join();
    impl_->ending_threads.clear();
    impl_->heap_made.reset();
    // On the bridge: frames recorded for these networks and not yet run are given up (a command list
    // that runs later skips them), and our queue may still be running frames that use them.
    if (impl_->bdev) {
        for (auto& e : impl_->cache) impl_->bdev->cancel(e.runtime.get());
        for (auto& e : impl_->retiring) impl_->bdev->cancel(e.entry.runtime.get());
        for (auto& e : impl_->retired) impl_->bdev->cancel(e.runtime.get());
        impl_->bdev->wait_idle();
    }
    impl_->built.reset();
    impl_->runtime = nullptr;
    impl_->cache.clear();
    impl_->retiring.clear();
    impl_->retired.clear();
    impl_->release_output();
    impl_->release_invalidator();
    impl_->release_bridge();
    impl_->release_vk_output();
    if (impl_->stage_timing) vkDestroyQueryPool(impl_->handles.device, impl_->stage_timing, nullptr);
    if (impl_->part_timing) vkDestroyQueryPool(impl_->handles.device, impl_->part_timing, nullptr);
    if (impl_->outer_timing) vkDestroyQueryPool(impl_->handles.device, impl_->outer_timing, nullptr);
    // Screenshot readbacks: the worker may still be reading one it was handed (it finishes on its own).
    if (impl_->shot) impl_->shot_free(*impl_->shot);
    if (impl_->outside_shot) impl_->shot_free(*impl_->outside_shot);
    if (impl_->model_shot) impl_->shot_free(*impl_->model_shot);
    for (auto& d : impl_->diag)   // NR_DIAG_EXPOSURE: a slot still in flight stays allocated
        if (!d.pending || vkGetEventStatus(impl_->handles.device, d.done) == VK_EVENT_SET) impl_->diag_free(d);
    for (auto& sh : impl_->shots_out) {
        for (int i = 0; i < 500 && sh->handed && !sh->read.load(std::memory_order_acquire); ++i) Sleep(10);
        if (!sh->handed || sh->read.load(std::memory_order_acquire)) impl_->shot_free(*sh);
    }
    for (const auto& r : impl_->neutral_retired) {
        if (r.image) vkDestroyImage(impl_->handles.device, r.image, nullptr);
        if (r.memory) vkFreeMemory(impl_->handles.device, r.memory, nullptr);
    }
    {   // the wilsjo2 layers' surfaces and programs (the device is idle by now or never ran them)
        std::vector<uint64_t> features;
        for (const auto& e : impl_->w2) features.push_back(e.first);
        for (uint64_t f : features) impl_->wilsjo2_release(f);
        for (auto& r : impl_->w2_retired) impl_->w2_destroy(r.s);
        impl_->w2_retired.clear();
        impl_->w2_stage.reset();
    }
    if (impl_->neutral_mv) vkDestroyImage(impl_->handles.device, impl_->neutral_mv, nullptr);
    if (impl_->neutral_mv_memory) vkFreeMemory(impl_->handles.device, impl_->neutral_mv_memory, nullptr);
    if (impl_->pool) vkDestroyCommandPool(impl_->handles.device, impl_->pool, nullptr);
    if (impl_->raw11_pool) {   // nothing freed while the GPU may still run it (not done in 2 s: left as it is)
        bool idle = true;
        for (VkFence f : impl_->raw11_fence)
            if (f) idle = vkWaitForFences(impl_->handles.device, 1, &f, VK_TRUE, 2000000000ull) == VK_SUCCESS && idle;
        if (idle) {
            for (VkFence f : impl_->raw11_fence) if (f) vkDestroyFence(impl_->handles.device, f, nullptr);
            vkDestroyCommandPool(impl_->handles.device, impl_->raw11_pool, nullptr);
        }
    }
    impl_->qp_release();   // (the ReShade route's parts of an unsplit network run)
    if (impl_->part_pool) {   // (ReShade's Vulkan path) the same for frame reuse's part lists
        bool idle = true;
        for (VkFence f : impl_->part_fence)
            if (f) idle = vkWaitForFences(impl_->handles.device, 1, &f, VK_TRUE, 2000000000ull) == VK_SUCCESS && idle;
        if (idle) {
            for (VkFence f : impl_->part_fence) if (f) vkDestroyFence(impl_->handles.device, f, nullptr);
            vkDestroyCommandPool(impl_->handles.device, impl_->part_pool, nullptr);
        }
    }
    if (impl_->owned_queue) impl_->owned_queue->Release();
    if (impl_->dxvk) impl_->dxvk->Release();
    if (impl_->own_fence) {
        // Nothing may be freed while the GPU is still reading it.
        impl_->wait_for_own_cmd();
        vkDestroyFence(impl_->handles.device, impl_->own_fence, nullptr);
        for (VkFence f : impl_->own_marks) vkDestroyFence(impl_->handles.device, f, nullptr);
    }
    impl_->release_slots();
}

bool Session::wait_idle() {
    nr::pe::watchdog::Phase phase("waiting for NR's GPU work (session wait_idle)");
    bool done = impl_->wait_for_own_cmd();
    for (auto& slot : impl_->slots) done = impl_->wait_slot(slot) && done;
    if (impl_->raw11_pool)   // the D3D10/11 raw recordings (HUD FIX and the compare tools on the ReShade route)
        for (VkFence f : impl_->raw11_fence)
            if (f) done = vkWaitForFences(impl_->handles.device, 1, &f, VK_TRUE, 2000000000ull) == VK_SUCCESS && done;
    for (VkFence f : impl_->part_fence)   // (ReShade's Vulkan path) frame reuse's parts submitted in lists of the session's
        if (f) done = vkWaitForFences(impl_->handles.device, 1, &f, VK_TRUE, 2000000000ull) == VK_SUCCESS && done;
    if (impl_->bdev) impl_->bdev->wait_idle();
    return done;
}

const std::string& Session::status() const { return impl_->status; }

bool Session::building() const { return impl_->building; }
bool Session::failed() const { return impl_->failed; }

// The runtime that is actually running frames, not the one being built: during a
// rebuild the old one is still the one paying for the picture on screen.
bool Session::video_memory(uint64_t* usage, uint64_t* budget, uint64_t* heap) const {
    Impl::Vram v;
    if (!impl_->vram(v)) return false;
    *usage = v.usage; *budget = v.budget; *heap = v.heap;
    return true;
}

bool Session::capture_begin(VkCommandBuffer cmd, VkImage image, VkFormat format, uint32_t w, uint32_t h,
                            VkImageLayout layout, uint8_t hdr_mode, const char* path) {
    Impl& s = *impl_;
    s.shot_poll();
    if (s.outside_shot || s.shot || !cmd || !image || !screenshot::wants_final()) return false;
    if (!screenshot::readable(format)) {
        screenshot::fail("unsupported_present", "the frame's format cannot be read back");
        return false;
    }
    s.outside_shot = s.shot_prepare(w, h, format);
    if (!s.outside_shot) {
        screenshot::abandon("allocation_failed", "the readback buffers could not be allocated");
        return false;
    }
    Impl::Shot& sh = *s.outside_shot;
    sh.pair.hdr_mode = hdr_mode;
    sh.pair.linear_unit_nits = 80.0f;
    sh.pair.meta = std::string("path=") + (path ? path : "wilsjo2") + "\ncomparison=" +
                   (path && std::string(path) == "present" ? "final-picture-before-after-nr" : "frame-nr-runs-on-before-after-nr") +
                   "\nprocessing=wilsjo2\nwidth=" + std::to_string(w) + "\nheight=" + std::to_string(h) +
                   "\nsource_format=" + std::to_string(int(format)) + "\nhdr_mode=" + std::to_string(hdr_mode) + "\n";
    Impl::shot_copy(cmd, sh, image, layout, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                    VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, 0);
    screenshot::recorded();
    return true;
}

std::unique_ptr<Session::Impl::Shot> Session::Impl::w2_capture_begin(VkCommandBuffer cmd, const ColourFrame& f, uint8_t hdr_mode,
                                                                     const char* path) {
    shot_poll();
    if (outside_shot || shot || !cmd || !f.image || !screenshot::wants_final()) return nullptr;
    if (!screenshot::readable(f.format)) {
        screenshot::fail("unsupported_present", "the frame's format cannot be read back");
        return nullptr;
    }
    std::unique_ptr<Shot> sh = shot_prepare(f.width, f.height, f.format);
    if (!sh) {
        screenshot::abandon("allocation_failed", "the readback buffers could not be allocated");
        return nullptr;
    }
    sh->pair.hdr_mode = hdr_mode;
    sh->pair.linear_unit_nits = 80.0f;
    sh->pair.meta = std::string("path=") + path + "\ncomparison=frame-nr-runs-on-before-after-nr\nprocessing=wilsjo2\nwidth=" +
                    std::to_string(f.width) + "\nheight=" + std::to_string(f.height) + "\nsource_format=" +
                    std::to_string(int(f.format)) + "\nhdr_mode=" + std::to_string(hdr_mode) + "\n";
    shot_copy(cmd, *sh, f.image, f.before, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
              VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, 0);
    screenshot::recorded();
    return sh;
}

void Session::Impl::w2_capture_end(VkCommandBuffer cmd, std::unique_ptr<Shot> sh, const ColourFrame& f) {
    if (!sh || !cmd || !f.image) return;
    shot_copy(cmd, *sh, f.image, f.after, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
              VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, sh->bytes);
    shot_recorded(cmd, std::move(sh));
}

void Session::capture_abort() {
    if (!impl_->outside_shot) return;
    impl_->shots_out.push_back(std::move(impl_->outside_shot));
    screenshot::abandon("run_failed", "the frame's run could not finish");
}

void Session::capture_end(VkCommandBuffer cmd, VkImage image, VkImageLayout layout) {
    Impl& s = *impl_;
    if (!s.outside_shot || !cmd || !image) return;
    std::unique_ptr<Impl::Shot> sh = std::move(s.outside_shot);
    Impl::shot_copy(cmd, *sh, image, layout, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                    VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, sh->bytes);
    s.shot_recorded(cmd, std::move(sh));
}

void Session::discard_timing() { impl_->discard_timing(); }

void Session::outer_begin(VkCommandBuffer cmd) {
    Impl& s = *impl_;
    if (!s.outer_ready()) return;
    vkCmdResetQueryPool(cmd, s.outer_timing, s.outer_slot * Impl::kOuterQueries, Impl::kOuterQueries);
    vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s.outer_timing,
                        s.outer_slot * Impl::kOuterQueries);   // after the work before it
    s.outer_open = true;
    s.outer_passes = 0;
    s.outer_reuse = false;
}

void Session::outer_end(VkCommandBuffer cmd) {
    Impl& s = *impl_;
    if (!s.outer_open) return;
    if (s.piece_last) cmd = s.piece_last;   // (a run whose network went in parts - PresentPieces: it ended in the last one)
    s.outer_open = false;
    vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s.outer_timing, s.outer_slot * Impl::kOuterQueries + 1);
    s.outer_slot_layer[s.outer_slot] = s.call_layer;
    s.outer_slot_gen[s.outer_slot] = s.layer_gen[s.call_layer];
    s.outer_slot_passes[s.outer_slot] = s.outer_passes;
    s.outer_slot_reuse[s.outer_slot] = s.outer_reuse;
    if (!s.outer_fresh(s.call_layer)) {   // runs again after a pause (or as another processing): its average anew
        s.outer_avg.erase(s.call_layer);
        s.outer_net_avg.erase(s.call_layer);
        s.outer_net_run.erase(s.call_layer);
    }
    s.outer_seen[s.call_layer] = std::chrono::steady_clock::now();
    ++s.outer_recorded;
    s.outer_slot = (s.outer_slot + 1) % Impl::kOuterSlots;
    s.read_outer_timing();
}

wilsjo2::SpatialLayout Session::spatial_layout() const { return impl_->w2_spatial; }
bool Session::spatial_active() const { return impl_->w2_spatial_on; }
float Session::gpu_ms() const {
    if (const auto o = impl_->outer_avg.find(impl_->call_layer);
        o != impl_->outer_avg.end() && o->second > 0.0f && impl_->outer_fresh(impl_->call_layer))
        return o->second;
    const auto a = impl_->stage_avg.find(impl_->call_layer);
    if (a != impl_->stage_avg.end() && a->second.renodx_timed) return a->second.ms;
    if (impl_->call_layer > 0) return 0.0f;
    return impl_->runtime ? impl_->runtime->average_gpu_ms() : 0.0f;
}

bool Session::network_ms_whole_run() const {
    const auto o = impl_->outer_avg.find(impl_->call_layer);
    return o != impl_->outer_avg.end() && o->second > 0.0f && impl_->outer_fresh(impl_->call_layer) &&
           impl_->outer_net_avg.count(impl_->call_layer) != 0;
}

float Session::network_ms() const {
    // a layer timed by an outer run (wilsjo2): the sum of its network recordings in it, while its total is that run's
    if (const auto o = impl_->outer_avg.find(impl_->call_layer);
        o != impl_->outer_avg.end() && o->second > 0.0f && impl_->outer_fresh(impl_->call_layer)) {
        const auto n = impl_->outer_net_avg.find(impl_->call_layer);
        return n != impl_->outer_net_avg.end() ? n->second : 0.0f;
    }
    const auto a = impl_->stage_avg.find(impl_->call_layer);
    if (a != impl_->stage_avg.end() && a->second.renodx_timed) return a->second.net_ms;
    if (impl_->call_layer > 0) return 0.0f;
    return impl_->runtime ? impl_->runtime->average_network_ms() : 0.0f;
}

void Session::network_size(uint32_t* width, uint32_t* height) const {
    *width = impl_->runtime ? impl_->runtime->model_width() : 0;
    *height = impl_->runtime ? impl_->runtime->model_height() : 0;
}

Session::State Session::state() const {
    State s;
    const auto& m = *impl_;
    s.bda_probe_failed = m.bda_probe_failed;
    s.running = m.runtime != nullptr;
    if (m.runtime) {
        s.model_w = m.runtime->model_width(); s.model_h = m.runtime->model_height();
    }
    s.running_net = m.runtime ? m.running_net : -1;
    s.want_net = m.net_want;
    for (int n = 0; n < nr::kNetworkChoices; ++n) s.unavailable[n] = m.net_switch.reason(n);
    s.building_net = m.building && !m.build_plan ? m.build_net : -1;
    s.resizes = m.resizes;
    s.carried = m.feature_owners->carried.load(std::memory_order_relaxed);   // (Runtime::record: features carried to another extent)
    s.renodx_known = m.renodx_facts_known;
    s.renodx = m.renodx_facts;
    s.reuse = m.reuse_state; s.reuse_share = m.reuse_share; s.reuse_note = m.reuse_note_ui;
    s.wilsjo2_fast_passes = m.w2_fast_passes; s.wilsjo2_fast_fallback = m.w2_fast_fallback; s.wilsjo2_il_missing = m.w2_il_missing; s.wilsjo2_spatial_missing = m.w2_spatial_missing; s.wilsjo2_fast_fallback_spatial = m.w2_fast_fallback_spatial; s.wilsjo2_motion = m.w2_motion;
    s.wilsjo2_known = m.w2_facts_known;
    s.wilsjo2_hdr = m.w2_facts.hdr; s.wilsjo2_prep_outside = m.w2_facts.prep_outside; s.wilsjo2_prep_missing = m.w2_facts.prep_missing;
    s.wilsjo2_exposure = m.w2_facts.exposure; s.wilsjo2_asked = m.w2_facts.asked; s.wilsjo2_mode = m.w2_facts.mode;
    s.wilsjo2_passes = m.w2_facts.passes; s.wilsjo2_white = m.w2_facts.white; s.wilsjo2_history = m.w2_facts.history;
    s.motion_without_depth = m.runtime ? m.runtime->motion_without_depth() : m.net_switch.file().motion_without_depth;
    s.building = m.building && !m.build_plan;   // a plan is no network to wait for
    if (m.handles.device) {
        s.device_path = m.mode == Impl::Mode::Bridge ? 1 : 2;
        const std::string dir = nr::binary::directory();
        if (dir.empty()) {
            s.aco_why = nr::binary::disabled_why();
            s.aco = s.aco_why.empty() ? 2 : 3;
        } else if (!nr::binary::enabled(m.handles.device)) {
            s.aco = 4;
            s.aco_why = "the device NR runs on was made without pipeline binaries";
        } else {
            s.aco = 1;
            s.aco_rdna3 = nr::binary::is_arch_dir(dir, "rdna3");
        }
    }
    s.passed = !m.last_ok;
    if (s.passed) s.status = m.status;
    if (m.building) {
        s.building_seconds = std::chrono::duration<float>(std::chrono::steady_clock::now() - m.build_started).count();
        s.stage = nr::g_build_stage;
        s.pipes_done = nr::g_build_pipes_done; s.pipes_total = nr::g_build_pipes_total;
    }
    return s;
}

void Session::set_network(int n) { impl_->net_switch.set(n); }
int Session::frame_network() {
    auto& m = *impl_;
    m.recheck_availability();
    if (!m.availability_checked) m.check_availability();
    m.net_want = m.wanted_network();
    return m.net_want;
}

void Session::set_running_network(int net) {
    impl_->running_net = net;
}
bool Session::history_f16() const { return impl_->net_switch.file().history_f16; }
bool Session::style_grade() const { return impl_->net_switch.file().style_grade; }

void Session::idle() {
    auto& m = *impl_;
    const auto now = std::chrono::steady_clock::now();
    if (m.last_call == std::chrono::steady_clock::time_point{} || now - m.last_call < Impl::kNrOff) return;
    if (!m.retired.empty()) {
        // on the bridge not one a recorded frame still uses (free_retired)
        const size_t before = m.retired.size();
        m.retired.erase(std::remove_if(m.retired.begin(), m.retired.end(), [&](const Impl::Evicted& r) {
            return r.runtime->recordings_done() &&
                   !(m.bdev && m.bdev->busy(r.runtime.get()));
        }), m.retired.end());
        if (m.retired.size() != before)
            events::note(events::kResidency, "evicted networks freed (no evaluation for %.0f s)", std::chrono::duration<double>(now - m.last_call).count());
    }
    if ((!m.cache.empty() || !m.parked.empty()) && now - m.residency_checked >= Impl::kResidencyCheck)
        m.residency(false, true);
}

std::string Session::vram_line() const {
    const MemoryState m = read_memory(impl_->handles.physical);
    char line[128];
    if (m.vram_known)
        std::snprintf(line, sizeof line, "VRAM %.0f / %.0f MB, commit %.0f MB free of %.0f",
                      mb(m.vram_used), mb(m.vram_budget), mb(m.commit_free), mb(m.commit_limit));
    else
        std::snprintf(line, sizeof line, "commit %.0f MB free of %.0f", mb(m.commit_free), mb(m.commit_limit));
    return line;
}

uint64_t Session::create_feature() {
    const uint64_t id = impl_->next_feature++;
    log("[nr] feature #%u created", static_cast<unsigned>(id));
    return id;
}

void Session::release_feature(uint64_t feature) {
    if (!feature) return;
    // Every network this feature may have been evaluated against holds a
    // history for it. None of them is freed here; see Runtime::release_feature.
    for (auto& e : impl_->cache) e.runtime->release_feature(feature);
    impl_->feature_extent.erase(feature);
    impl_->asked_extent.erase(feature);
    // what it last ran against: a feature that is gone holds no network (make_room / park count these references)
    const auto forget = [&](uint64_t f) {
        impl_->feature_slot.erase(f);
        impl_->feature_runtime.erase(f);
    };
    forget(feature);
    const auto stage = impl_->renodx.find(feature);
    if (stage != impl_->renodx.end()) {
        for (uint32_t k = 1; k < stage->second.stack; ++k) {
            impl_->release_everywhere(Impl::stack_feature(feature, k));
            forget(Impl::stack_feature(feature, k));
        }
        impl_->finish_replacement(stage->second, VK_NULL_HANDLE);   // terminal release: no successor history
        impl_->retire_stage(std::move(stage->second.stage), std::move(stage->second.reuse));
        impl_->retire_stage(std::move(stage->second.rest));
        impl_->retire_one(stage->second.one);
        impl_->retire_stage({},std::move(stage->second.pair_fields.reuse));
        impl_->renodx.erase(stage);
    }
    impl_->wilsjo2_release(feature);
    log("[nr] feature #%u released", static_cast<unsigned>(feature));
}

// The pixels of the game's guides' allocation (the bigger of motion and depth), 0 without them: Impl::size_hint_px.
static uint64_t guide_pixels(const Session::EngineResources& r) {
    uint64_t px = 0;
    for (ID3D12Resource* g : {r.motion, r.depth})
        if (g) {
            const D3D12_RESOURCE_DESC d = g->GetDesc();
            px = std::max<uint64_t>(px, uint64_t(d.Width) * d.Height);
        }
    return px;
}

// A layer of a chain run through here on its own (the ReShade route's wilsjo2 layers): timed around its recording as an
// outer run (outer_begin / outer_end), so each layer shows its own time - not the runtime's average, which every layer
// on that runtime shares. Nothing when an outer run is open already (the .asi's wilsjo2 times its whole flow) or no
// layer is said (call_layer 0: the route's one layer, the runtime's own timing).
struct OwnOuterRun {
    Session& s;
    VkCommandBuffer cmd;
    bool on;
    OwnOuterRun(Session& session, VkCommandBuffer c, bool want) : s(session), cmd(c), on(want) { if (on) s.outer_begin(cmd); }
    ~OwnOuterRun() { if (on) s.outer_end(cmd); }
};

ID3D12Resource* Session::run(ID3D12Device* device, ID3D12GraphicsCommandList* list,
                             const EngineResources& resources, const Controls& controls) {
    auto& s = *impl_;
    s.current_feature = resources.feature;   // which network memory a new frame size prefers (Impl::inframe)
    ID3D12Resource* const colour = resources.colour;
    const D3D12_RESOURCE_STATES colour_state = resources.colour_state;
    if (s.failed || !device || !list || !colour) return nullptr;
    s.status.clear();

    if (!s.ensure_d3d12_device(device)) return nullptr;
    const VkCommandBuffer cmd = command_buffer(list);
    if (!cmd) {
        s.status = "the command list exposes no Vulkan handle";
        s.failed = true;
        log("[nr] %s", s.status.c_str());
        return nullptr;
    }
    const auto colour_vk = colour_handle(device, colour, colour_state);
    if (!colour_vk.usable()) {
        s.status = describe_rejection(colour_vk, "colour");
        return nullptr;
    }
    if (resource_is_typeless(colour_vk) && !s.typeless_noted) {
        s.typeless_noted = true;
        log("[nr] the colour resource is typeless (DXGI format %u); read through vkd3d's "
            "representative format %u - if the picture is wrong, start here",
            unsigned(colour_vk.dxgi), unsigned(colour_vk.format));
    }
    const auto colour_desc = colour->GetDesc();
    if (!s.ensure_output(device, colour_vk.width, colour_vk.height, colour_desc.Format))
        return nullptr;

    // The network's extent is the *render* resolution, which changes with the
    // upscaler's quality preset. Rebuild rather than scale: this pass is only
    // cheap because it runs at exactly the size the game rendered.
    s.size_hint_px = guide_pixels(resources);
    if (!s.ensure_runtime(controls, colour_vk.width, colour_vk.height, colour_vk.format))
        return nullptr;

    // The game keeps using its own colour buffer, so the network works on our
    // copy and the upscaler is pointed at that instead.
    ColourFrame frame{};
    frame.image = s.output_vk.image;
    frame.format = colour_vk.format;
    frame.width = colour_vk.width; frame.height = colour_vk.height;
    frame.before = frame.after = VK_IMAGE_LAYOUT_GENERAL;

    EngineFrame engine{};
    engine.colour = frame;
    engine.feature = resources.feature;
    engine.reset = resources.reset;
    s.resized(resources.feature, frame.width, frame.height);   // (the network's history: FeatureOwners in Runtime::record)
    engine.motion_scale_x = resources.motion_scale_x;
    engine.motion_scale_y = resources.motion_scale_y;
    engine.depth_inverted = resources.depth_inverted;
    const bool motion_vk = resources.motion &&
        fill(&engine.motion, resource_handle(device, resources.motion, resources.motion_state));
    if (motion_vk) {
        engine.motion_texture_width = engine.motion.width; engine.motion_texture_height = engine.motion.height;
        apply_guide_subrect(&engine.motion, resources.motion_subrect, "motion-vector", &engine.motion_x, &engine.motion_y);
    }
    if (resources.depth &&
        fill(&engine.depth, resource_handle(device, resources.depth, resources.depth_state)))
        apply_guide_subrect(&engine.depth, resources.depth_subrect, "depth", &engine.depth_x, &engine.depth_y);
    // a wilsjo2 layer's Interleaved pass: the history it made (RGBA16F at the network's size, UNORDERED_ACCESS)
    if (resources.history) fill(&engine.history, resource_handle(device, resources.history, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));

    OwnOuterRun timing(*this, cmd, s.call_layer > 0 && !s.outer_open);
    try {
        // Seed our output with the game's colour, then enhance it in place.
        VkImageCopy copy{};
        copy.srcSubresource = copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.extent = {colour_vk.width, colour_vk.height, 1};
        // The caller told us the D3D12 state; vkd3d told us the layout that
        // implies. Transition from it and put it back, or the game's next use
        // of its own buffer sees a layout it never asked for.
        VkImageMemoryBarrier in{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        in.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        in.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        in.oldLayout = colour_vk.layout; in.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        in.srcQueueFamilyIndex = in.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        in.image = colour_vk.image;
        in.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageMemoryBarrier out = in;
        out.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        out.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        out.oldLayout = VK_IMAGE_LAYOUT_GENERAL; out.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        out.image = s.output_vk.image;

        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &in);
        vkCmdCopyImage(cmd, colour_vk.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       s.output_vk.image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
        std::swap(in.oldLayout, in.newLayout);
        in.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        in.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &in);
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &out);

        s.advance_terminal(cmd);
        if (motion_vk) s.runtime->record_engine(cmd, engine, s.capture_controls(controls));
        else s.runtime->record(cmd, frame, s.capture_controls(controls), engine.reset);

    } catch (const std::exception& e) {
        s.status = std::string("neural rendering failed: ") + e.what();
        s.failed = true;
        log("[nr] %s", s.status.c_str());
        return nullptr;
    }
    return s.output;
}

void Session::set_raw_call(bool raw) {
    impl_->raw_call = raw;
    if (impl_->runtime) impl_->runtime->set_style_grade(impl_->net_switch.file().style_grade && !raw);
}
bool Session::style_grade_active() const { return impl_->net_switch.file().style_grade; }
bool Session::style_grade_accelerated() const {
    return impl_->net_switch.file().style_grade && impl_->net_switch.file().style_grade_accel && impl_->grade_accel_gpu();
}

bool Session::run_after(ID3D12Device* device, ID3D12GraphicsCommandList* list,
                        ID3D12Resource* output, D3D12_RESOURCE_STATES output_state,
                        const EngineResources& resources, const Controls& controls,
                        ID3D12Resource* input, D3D12_RESOURCE_STATES input_state) {
    auto& s = *impl_;
    s.current_feature = resources.feature;   // which network memory a new frame size prefers (Impl::inframe)
    if (s.failed || !device || !list || !output) return false;
    s.status.clear();
    if (!s.ensure_d3d12_device(device)) return false;
    Impl::Recording rec;
    const VkCommandBuffer cmd = s.begin_recording(device, list, rec);
    if (!cmd) {   // (the bridge: this list cannot be cut now; the frame passes through)
        if (s.mode != Impl::Mode::Bridge) { s.status = "the command list exposes no Vulkan handle"; s.failed = true; }
        return false;
    }
    const auto target = s.lookup12(rec, output, output_state, true);
    if (!target.usable()) { s.status = describe_rejection(target, "output"); return false; }
    s.size_hint_px = guide_pixels(resources);
    // (the .asi, a dynamic resolution) the picture in a larger texture of its own: its extent
    const bool pictured = picture_inside(resources, target.width, target.height);
    const uint32_t pw = pictured ? resources.picture_width : target.width, ph = pictured ? resources.picture_height : target.height;
    if (resources.wilsjo2) {   // a wilsjo2 layer (the ReShade route): its flow on the output, in place
        Controls net{};
        if (!s.wilsjo2_prepare(*resources.wilsjo2, resources.feature, pw, ph, target.format,
                               resources.motion != nullptr, controls, &net))
            return false;
        ColourFrame frame{};
        frame.image = target.image;
        frame.format = target.format;
        frame.width = target.width; frame.height = target.height;
        frame.before = frame.after = target.layout;
        frame.usage = target.usage;
        if (pictured) narrow(&frame, pw, ph);
        EngineFrame engine{};
        engine.colour = frame;
        engine.feature = resources.feature;
        engine.reset = resources.reset;   // (a size change is the stages' resize; the network's history: FeatureOwners)
        s.resized(resources.feature, frame.width, frame.height);
        engine.motion_scale_x = resources.motion_scale_x;
        engine.motion_scale_y = resources.motion_scale_y;
        engine.depth_inverted = resources.depth_inverted;
        if (resources.motion && fill(&engine.motion, s.lookup12(rec, resources.motion, resources.motion_state, false))) {
            engine.motion_texture_width = engine.motion.width; engine.motion_texture_height = engine.motion.height;
            apply_guide_subrect(&engine.motion, resources.motion_subrect, "motion-vector", &engine.motion_x, &engine.motion_y);
        }
        if (resources.depth && fill(&engine.depth, s.lookup12(rec, resources.depth, resources.depth_state, false)))
            apply_guide_subrect(&engine.depth, resources.depth_subrect, "depth", &engine.depth_x, &engine.depth_y);
        bool ran = false;
        // (PresentPieces) an unsplit frame reuse network run's parts in the host's further lists (as run_renodx's)
        Impl::QueuePiecesRun queue_pieces(s, device);
        Impl::D3d12Pieces piece_lists(list, rec);
        Impl::PieceScope piece_scope(s, s.d3d12_piece_next(device, piece_lists));
        try {
            OwnOuterRun timing(*this, cmd, s.call_layer > 0 && !s.outer_open);
            Session::Wilsjo2Frame w2 = *resources.wilsjo2;
            if (w2.exposure) {   // (the .asi's FrameReuse run) the game's exposure, read as the .asi's own flow reads it
                ResourceHandle h = resource_handle(device, w2.exposure, w2.exposure_state);
                if (h.image && h.format == VK_FORMAT_UNDEFINED) {   // (typeless: as run_renodx / the raw lookup read it)
                    switch (h.dxgi) {
                        case DXGI_FORMAT_R32_TYPELESS: h.format = VK_FORMAT_R32_SFLOAT; break;
                        case DXGI_FORMAT_R16_TYPELESS: h.format = VK_FORMAT_R16_SFLOAT; break;
                        case DXGI_FORMAT_R32G32B32A32_TYPELESS: h.format = VK_FORMAT_R32G32B32A32_SFLOAT; break;
                        default: break;
                    }
                }
                if (!fill(&w2.exposure_frame, h)) w2.exposure_frame = ColourFrame{};
            }
            {   // what became of the game's exposure, once per outcome (as run_renodx's line)
                static int said = -1;
                const int outcome = !w2.exposure ? 0 : w2.exposure_frame.image ? 1 : 2;
                if (outcome != said) {
                    said = outcome;
                    if (outcome == 1) log("[nr] wilsjo2 layer (frame reuse): the game's exposure texture read (VkFormat %d, %ux%u)",
                                          int(w2.exposure_frame.format), w2.exposure_frame.width, w2.exposure_frame.height);
                    else if (outcome == 2) log("[nr] wilsjo2 layer (frame reuse): the game's exposure texture could not be read");
                    else log("[nr] wilsjo2 layer (frame reuse): no exposure texture with this frame");
                }
            }
            ran = s.record_wilsjo2(cmd, frame, engine, net, w2);
        } catch (const std::exception& e) {
            s.status = std::string("neural rendering failed: ") + e.what();
            s.failed = true;
            log("[nr] %s", s.status.c_str());
            return false;
        }
        s.leave_list(device, piece_lists.last_list, *piece_lists.last_rec);
        return ran;
    }
    if (!s.ensure_runtime(controls, pw, ph, target.format)) return false;

    // In place: the upscaler already wrote this and nobody is waiting for a
    // different resource, so there is nothing to rebind.
    ColourFrame frame{};
    frame.image = target.image;
    frame.format = target.format;
    frame.width = target.width; frame.height = target.height;
    frame.before = frame.after = target.layout;
    frame.usage = target.usage;
    if (pictured) narrow(&frame, pw, ph);

    EngineFrame engine{};
    engine.colour = frame;
    // A separate input: the network samples it in place and stores its answer
    // into the output, so the output needs no copy of the colour first. Only
    // the engine path with the model applied; anything else is the caller's
    // seed copy and the in-place run.
    if (input) {
        if (!resources.motion || !s.runtime || !s.runtime->takes_target(controls)) return false;
        const auto source = s.lookup12(rec, input, input_state, true);
        if (!source.usable() || source.format != target.format || source.width != target.width ||
            source.height != target.height || !(source.usage & VK_IMAGE_USAGE_SAMPLED_BIT))
            return false;
        engine.target = frame;
        engine.colour.image = source.image;
        engine.colour.before = engine.colour.after = source.layout;
        engine.colour.usage = source.usage;
    }
    engine.feature = resources.feature;
    engine.reset = resources.reset;
    engine.motion_scale_x = resources.motion_scale_x;
    engine.motion_scale_y = resources.motion_scale_y;
    engine.depth_inverted = resources.depth_inverted;
    const bool motion_vk = resources.motion &&
        fill(&engine.motion, s.lookup12(rec, resources.motion, resources.motion_state, false));
    if (motion_vk) {
        engine.motion_texture_width = engine.motion.width; engine.motion_texture_height = engine.motion.height;
        apply_guide_subrect(&engine.motion, resources.motion_subrect, "motion-vector", &engine.motion_x, &engine.motion_y);
    }
    if (resources.depth &&
        fill(&engine.depth, s.lookup12(rec, resources.depth, resources.depth_state, false)))
        apply_guide_subrect(&engine.depth, resources.depth_subrect, "depth", &engine.depth_x, &engine.depth_y);
    // a wilsjo2 layer's Interleaved pass: the history it made (RGBA16F at the network's size, UNORDERED_ACCESS)
    if (resources.history) fill(&engine.history, resource_handle(device, resources.history, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
    if (pictured && engine.history.image && (engine.history.width > pw || engine.history.height > ph))
        narrow(&engine.history, pw, ph);   // (the network's size: the picture's)
    if (input && !motion_vk) return false;   // the plain path works in place: the caller seeds
    s.resized(resources.feature, frame.width, frame.height);   // (the network's history: FeatureOwners in Runtime::record)
    // Full memory barriers on either side of the network, because the caller's
    // barriers are vkd3d's translation of D3D12 resource states and know
    // nothing about ours. Its "UAV -> SRV" on the output waits for compute
    // shader writes; the network's last write into the output is a
    // vkCmdCopyImage - a TRANSFER-stage write - so a dispatch that follows
    // immediately (OptiScaler's clamp between two NR passes, its resolve) can
    // start before that copy has landed and reads what was there before: the
    // seed copy of the input. One pass survived only because other work
    // happened to sit between the two. The same in reverse for our reads.
    const auto everything = [&](VkAccessFlags src_access, VkAccessFlags dst_access) {
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = src_access; mb.dstAccessMask = dst_access;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             0, 1, &mb, 0, nullptr, 0, nullptr);
    };
    everything(VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    try {
        OwnOuterRun timing(*this, cmd, s.call_layer > 0 && !s.outer_open);

        s.advance_terminal(cmd);
        if (motion_vk) s.runtime->record_engine(cmd, engine, s.capture_controls(controls));
        else s.runtime->record(cmd, frame, s.capture_controls(controls), engine.reset);

    } catch (const std::exception& e) {
        s.status = std::string("neural rendering failed: ") + e.what();
        s.failed = true;
        log("[nr] %s", s.status.c_str());
        return false;
    }
    // The network was recorded as raw Vulkan into vkd3d-proton's command buffer:
    // it bound its own compute pipelines, descriptor sets and push constants.
    // vkd3d does not know, and it de-duplicates state on the D3D12 side -
    // SetPipelineState returns early when `list->state == state`, the root
    // signature likewise - so a caller that sets the SAME pipeline state
    // before and after us (OptiScaler's clamp between two NR passes, then its
    // resolve) never gets vkCmdBindPipeline re-emitted and dispatches our last
    // kernel instead of its own. NVIDIA's DLL never trips this because a cubin
    // launch (vkCmdCuLaunchKernelNVX) touches no Vulkan bind point. Setting the
    // compute bind point's tracked state to null makes the next real set differ
    // and vkd3d re-emits the pipeline, the descriptor offsets and the push
    // constants (SetComputeRootSignature -> invalidate_root_parameters). The
    // graphics bind point was not touched by us and is left alone.
    everything(VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    // (leave_list: SetPipelineState(nullptr), SetComputeRootSignature(nullptr), and the part those two cannot
    // reach: vkd3d's memory of what is bound in the Vulkan command buffer itself. Without that, the second neural
    // pass in one command list leaves every following caller dispatch running our kernel. Through the interop
    // begin/end none of it is needed.)
    s.leave_list(device, list, rec);
    return true;
}

bool Session::bridged(ID3D12Device* device) {
    auto& s = *impl_;
    if (s.mode != Impl::Mode::Unknown) return s.mode == Impl::Mode::Bridge;
    return s.decide_mode(device_handles(device).valid());
}

bool Session::run_d3d12_queue(const D3D12QueueFrame& f, const Controls& controls) {
    auto& s = *impl_;
    s.current_feature = f.feature;   // which network memory a new frame size prefers (Impl::inframe)
    if (s.failed || !f.device || !f.queue || !f.target) return false;
    s.status.clear();
    if (!bridged(f.device)) { s.status = "the queue-level hand-over is for the native D3D12 runtime"; return false; }
    if (!s.ensure_d3d12_device(f.device)) return false;
    // Our lists and their completion fence follow one queue's order: frames on any other queue pass through.
    if (!s.own_queue) { s.own_queue = f.queue; f.queue->AddRef(); }
    if (f.queue != s.own_queue) { s.status = "the frame is on another D3D12 queue than the network's"; return false; }
    // A list of our own on the game's queue (nothing recorded into a list ReShade keeps state for), cut like a game's
    // list (the generic bridge recording) and executed after everything ReShade recorded so far.
    ID3D12GraphicsCommandList* list = s.next_own_list(f.device);
    if (!list) { s.status = "no command list of our own on the game's device"; return false; }
    EngineResources r{};
    r.motion = f.motion; r.motion_state = f.motion_state;
    r.depth = f.depth; r.depth_state = f.depth_state;
    r.depth_inverted = f.depth_inverted;
    r.motion_scale_x = f.motion_scale_x; r.motion_scale_y = f.motion_scale_y;
    r.reset = f.reset;
    r.feature = f.feature;
    r.colour_encoded = !f.linear_hdr;
    r.wilsjo2 = f.wilsjo2;
    const bool ran = f.renodx ? run_renodx(f.device, list, f.target, f.target_state, r, controls, f.target, f.target_state,
                                           *f.renodx)
                              : run_after(f.device, list, f.target, f.target_state, r, controls);
    const std::string status = s.status;
    const HRESULT closed = list->Close();
    if (FAILED(closed)) {
        for (auto& o : s.own_lists) if (o.list == list) o.done = ~0ull - 1;   // never handed out again
        s.status = "our command list would not close";
        return false;
    }
    if (f.flush) f.flush();
    ID3D12CommandList* one = list;
    f.queue->ExecuteCommandLists(1, &one);
    if (FAILED(f.queue->Signal(s.own_lists_fence, s.own_lists_value + 1))) {
        for (auto& o : s.own_lists) if (o.list == list) o.done = ~0ull - 1;
        s.status = "the D3D12 queue refused a signal";
        return false;
    }
    ++s.own_lists_value;
    for (auto& o : s.own_lists) if (o.list == list) o.done = s.own_lists_value;
    s.status = status;
    return ran;
}

namespace {
LUID adapter_luid(IUnknown* device) {
    LUID luid{};
    IDXGIDevice* dxgi = nullptr;
    IDXGIAdapter* adapter = nullptr;
    DXGI_ADAPTER_DESC ad{};
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) && dxgi && SUCCEEDED(dxgi->GetAdapter(&adapter)) &&
        adapter && SUCCEEDED(adapter->GetDesc(&ad)))
        luid = ad.AdapterLuid;
    if (adapter) adapter->Release();
    if (dxgi) dxgi->Release();
    return luid;
}

// The keyed mutexes of the shared images, as one transaction: either every one is taken at `key`, or
// none is (those already taken are handed back at `key`).
enum class Keyed { Ok, Timeout, Abandoned, Failed };
Keyed acquire_all(const std::vector<const bridge::Image*>& images, UINT64 key, DWORD ms) {
    std::vector<IDXGIKeyedMutex*> taken;
    Keyed result = Keyed::Ok;
    for (const bridge::Image* i : images) {
        IDXGIKeyedMutex* km = nullptr;
        if (FAILED(i->d3d->QueryInterface(IID_PPV_ARGS(&km))) || !km) { result = Keyed::Failed; break; }
        const HRESULT hr = km->AcquireSync(key, ms);
        if (hr == S_OK) { taken.push_back(km); continue; }
        km->Release();
        result = hr == static_cast<HRESULT>(WAIT_ABANDONED) ? Keyed::Abandoned
               : hr == static_cast<HRESULT>(WAIT_TIMEOUT) ? Keyed::Timeout : Keyed::Failed;
        break;
    }
    for (IDXGIKeyedMutex* km : taken) {
        if (result != Keyed::Ok) km->ReleaseSync(key);
        km->Release();
    }
    return result;
}
// Every image handed over at `key`. False if any refused; the ones that refused are still ours (at the
// key they were acquired with), the others are at `key`.
bool release_all(const std::vector<const bridge::Image*>& images, UINT64 key, std::vector<bool>* released = nullptr) {
    bool ok = true;
    if (released) released->assign(images.size(), false);
    for (size_t n = 0; n < images.size(); ++n) {
        IDXGIKeyedMutex* km = nullptr;
        if (FAILED(images[n]->d3d->QueryInterface(IID_PPV_ARGS(&km))) || !km) { ok = false; continue; }
        const bool done = SUCCEEDED(km->ReleaseSync(key));
        km->Release();
        if (released) (*released)[n] = done;
        ok = ok && done;
    }
    return ok;
}
const char* keyed_text(Keyed k) {
    return k == Keyed::Timeout ? "timed out" : k == Keyed::Abandoned ? "was abandoned" : "failed";
}
}  // namespace

bool Session::run_d3d10(const D3D11Frame& frame, const Controls& controls) { return run_d3d11(frame, controls); }

bool Session::Impl::begin11(IUnknown* device, Recording11& rec) {
    rec.device = device;
    ID3D11Device* d11 = nullptr;
    ID3D10Device* d10 = nullptr;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&d11))) || !d11) {
        d11 = nullptr;
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(&d10))) || !d10) {
            status = "the device is neither a D3D11 nor a D3D10 device";
            return false;
        }
    }
    rec.d11 = d11; rec.d10 = d10; rec.impl = this;
    if (!ensure_bridge(adapter_luid(device))) return false;
    if (d10 && !bdev->keyed_mutex()) {
        status = "neural rendering unavailable in D3D10: the driver has no VK_KHR_win32_keyed_mutex";
        failed = true;
        log("[nr] %s", status.c_str());
        return false;
    }
    ++bridge_runs;
    sweep_twins();
    std::string why;
    rec.job = begin_job(&why);
    if (!rec.job) { status = "neural rendering skipped: " + why; return false; }
    // Our copies (and the depth pass) must not be skipped by a predicate the game left set; it is put back (close11).
    if (d11) {
        d11->GetImmediateContext(&rec.context);
        rec.context->GetPredication(&rec.predicate11, &rec.predicate_value);
        if (rec.predicate11) rec.context->SetPredication(nullptr, FALSE);
    } else {
        d10->GetPredication(&rec.predicate10, &rec.predicate_value);
        if (rec.predicate10) d10->SetPredication(nullptr, FALSE);
    }
    return true;
}

void Session::Impl::close11(Recording11& rec) {
    if (rec.context) {
        if (rec.predicate11) { rec.context->SetPredication(rec.predicate11, rec.predicate_value); rec.predicate11->Release(); }
        rec.context->Release();
    }
    if (rec.d10 && rec.predicate10) { rec.d10->SetPredication(rec.predicate10, rec.predicate_value); rec.predicate10->Release(); }
    if (rec.d11) rec.d11->Release();
    if (rec.d10) rec.d10->Release();
    rec.context = nullptr; rec.predicate11 = nullptr; rec.predicate10 = nullptr; rec.d11 = nullptr; rec.d10 = nullptr;
    rec.impl = nullptr;
}

Session::Impl::Twin* Session::Impl::twin11(ID3D11Device* d11, ID3D10Device* d10, IUnknown* texture, ResourceHandle* h,
                                           void** d3d) {
    DXGI_FORMAT source = DXGI_FORMAT_UNKNOWN;
    uint32_t w = 0, hh = 0, samples = 0, mips = 0, layers = 0, bind = 0;
    ID3D11Texture2D* t11 = nullptr;
    ID3D10Texture2D* t10 = nullptr;
    if (d11 && SUCCEEDED(texture->QueryInterface(IID_PPV_ARGS(&t11))) && t11) {
        D3D11_TEXTURE2D_DESC d{};
        t11->GetDesc(&d);
        source = d.Format; w = d.Width; hh = d.Height; samples = d.SampleDesc.Count; mips = d.MipLevels;
        layers = d.ArraySize; bind = d.BindFlags & D3D11_BIND_DEPTH_STENCIL ? 1 : 0;
    } else if (d10 && SUCCEEDED(texture->QueryInterface(IID_PPV_ARGS(&t10))) && t10) {
        D3D10_TEXTURE2D_DESC d{};
        t10->GetDesc(&d);
        source = d.Format; w = d.Width; hh = d.Height; samples = d.SampleDesc.Count; mips = d.MipLevels;
        layers = d.ArraySize; bind = d.BindFlags & D3D10_BIND_DEPTH_STENCIL ? 1 : 0;
    }
    // The texture is the caller's for as long as this is used (a reference is not kept).
    if (t11) t11->Release();
    if (t10) t10->Release();
    *d3d = t11 ? static_cast<void*>(t11) : static_cast<void*>(t10);
    h->dxgi = source; h->width = w; h->height = hh;
    if ((!t11 && !t10) || samples != 1 || mips != 1 || layers != 1) return nullptr;
    const bool depth = bind != 0;
    std::string why;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    if (depth) {
        // D3D10 has no compute shaders: its depth is not carried.
        if (d10) why = "D3D10 has no compute shaders to read the depth buffer with";
        else if (bridge::depth_view_format(source) == DXGI_FORMAT_UNKNOWN)
            why = "the depth buffer's DXGI format " + std::to_string(unsigned(source)) + " cannot be read";
        else format = DXGI_FORMAT_R32_FLOAT;
    } else {
        format = bridge::shared_format(source);
        if (format == DXGI_FORMAT_UNKNOWN) why = "DXGI format " + std::to_string(unsigned(source)) + " is not one the bridge carries";
    }
    Twin* t = format == DXGI_FORMAT_UNKNOWN ? nullptr : twin_for(texture, w, hh, source, depth, format, nullptr, d11, d10, &why);
    if (!t) {
        if (depth && !depth_warned) { depth_warned = true; log("[nr] bridge: running without depth: %s", why.c_str()); }
        else if (!depth) {
            thread_local std::set<std::string> said;
            if (said.size() < 16 && said.insert(why).second)
                log("[nr] bridge: a texture is not carried: %s", why.c_str());
        }
        return nullptr;
    }
    h->image = t->image.image;
    h->format = t->image.format;
    h->layout = VK_IMAGE_LAYOUT_GENERAL;
    h->usage = t->image.usage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    return t;
}

ResourceHandle Session::Impl::lookup11(Recording11& rec, IUnknown* texture, bool write) {
    if (!rec.bridge()) return d3d11_image(texture, rec.device);
    ResourceHandle h{};
    if (!texture) return h;
    for (auto& u : rec.uses)
        if (u.texture == texture) {
            u.write = u.write || (write && !u.twin->depth);
            return u.handle;
        }
    void* d3d = nullptr;
    Twin* t = twin11(rec.d11, rec.d10, texture, &h, &d3d);
    if (!t) return h;
    // The D3D side's copy into the twin is made by finish11, right before the job runs: everything the context does
    // before then (the upscaler's work on its output, for one) is in it.
    bdev->acquire(rec.job, {&t->image});
    rec.uses.push_back({texture, d3d, t, write && !t->depth, h});
    return h;
}

void Session::Impl::abandon11(Recording11& rec) {
    rec.ended = true;
    bdev->abort(rec.job);
}

bool Session::Impl::finish11(Recording11& rec) {
    rec.ended = true;
    std::string why;
    own_job(rec.job);
    if (!bdev->end(rec.job, &why)) {
        status = why;
        return false;
    }
    const uint64_t gen = bdev->generation(rec.job);
    const auto copy_into_twins = [&] {
        // The twins' content, by the context: after everything it was given so far.
        for (const auto& u : rec.uses) {
            if (rec.d10) {
                rec.d10->CopyResource(static_cast<ID3D10Texture2D*>(u.twin->image.d3d),
                                      static_cast<ID3D10Texture2D*>(u.d3d));
                continue;
            }
            auto* tw = static_cast<ID3D11Texture2D*>(u.twin->image.d3d);
            if (!u.twin->depth) {
                rec.context->CopyResource(tw, static_cast<ID3D11Texture2D*>(u.d3d));
            } else if (!depth11.run(rec.d11, rec.context, static_cast<ID3D11Texture2D*>(u.d3d), tw, &why) && !depth_warned) {
                depth_warned = true;
                log("[nr] bridge: running without depth: %s", why.c_str());
            }
        }
    };
    const auto copy_from_twins = [&] {
        for (const auto& u : rec.uses) {
            if (!u.write) continue;
            if (rec.d10) {
                rec.d10->CopyResource(static_cast<ID3D10Texture2D*>(u.d3d),
                                      static_cast<ID3D10Texture2D*>(u.twin->image.d3d));
            } else {
                rec.context->CopyResource(static_cast<ID3D11Texture2D*>(u.d3d), static_cast<ID3D11Texture2D*>(u.twin->image.d3d));
            }
        }
    };
    bool keyed = !rec.d11 || bdev->d3d11_keyed_handover(rec.d11);
    for (const auto& u : rec.uses) keyed = keyed && u.twin->image.keyed;
    if (rec.d11 && !keyed) {
        copy_into_twins();
        if (!bdev->run_between(rec.context, rec.job, gen)) return false;
        copy_from_twins();
        static bool first = true;
        if (first) { first = false; log("[nr] bridge: first D3D11 frame handed over through the shared fence"); }
        return true;
    }
    // Keyed hand-over: take the twins at key 0 on the D3D side, copy into them and hand them to our queue at key 1. A
    // texture that refused stays ours at 0, the rest are taken back to 0. A key that was abandoned (a holder died) is
    // not used again.
    std::vector<const bridge::Image*> images;
    for (const auto& u : rec.uses) images.push_back(&u.twin->image);
    const Keyed took = acquire_all(images, 0, bridge::kKeyedTimeoutMs);
    if (took != Keyed::Ok) {
        bdev->discard(rec.job, gen);
        status = std::string("the shared textures' keyed mutex ") + keyed_text(took);
        if (took != Keyed::Timeout) { failed = true; log("[nr] bridge: %s", status.c_str()); }
        return false;
    }
    copy_into_twins();
    std::vector<bool> released;
    if (!release_all(images, 1, &released)) {
        bdev->discard(rec.job, gen);
        std::vector<const bridge::Image*> back;
        for (size_t n = 0; n < images.size(); ++n) if (released[n]) back.push_back(images[n]);
        const bool recovered = acquire_all(back, 1, bridge::kKeyedTimeoutMs) == Keyed::Ok && release_all(images, 0);
        status = "a shared texture's keyed mutex could not be handed over";
        if (!recovered) failed = true;
        log("[nr] bridge: %s%s", status.c_str(), recovered ? "" : "; the textures are lost to us");
        return false;
    }
    if (rec.context) rec.context->Flush();
    else rec.d10->Flush();
    VkResult submitted = VK_NOT_READY;
    if (!bdev->submit_keyed(rec.job, gen, images, 1, 2, &submitted)) {
        // Take the textures back at the key we left them at, so the next frame starts from 0.
        const bool recovered = acquire_all(images, 1, bridge::kKeyedTimeoutMs) == Keyed::Ok && release_all(images, 0);
        status = submitted == VK_NOT_READY ? "the keyed-mutex command buffer was not ready" :
                 "keyed-mutex vkQueueSubmit returned " + std::to_string(int(submitted));
        if (!recovered) { failed = true; log("[nr] bridge: %s; the shared textures are lost to us", status.c_str()); }
        return false;
    }
    // Key 2: the network has finished and released the textures back to D3D.
    const Keyed back = acquire_all(images, 2, bridge::kKeyedTimeoutMs);
    if (back != Keyed::Ok) {
        status = std::string("the network did not hand the frame back (") + keyed_text(back) + ")";
        failed = true;
        log("[nr] bridge: %s", status.c_str());
        return false;
    }
    copy_from_twins();
    if (!release_all(images, 0)) {
        status = "a shared texture's keyed mutex was not handed back after the frame";
        failed = true;
        log("[nr] bridge: %s", status.c_str());
        return false;
    } else if (rec.d11) {
        static std::once_flag first;
        std::call_once(first, [] { log("[nr] bridge: first D3D11 frame handed over through shared texture keyed mutexes"); });
    }
    return true;
}

// The RenoDX-style option, shared by every route: the network at the frame's extent on RenoDX's proxy
// (RGBA16F, the DLL's own composition), ready or building in the background.
std::atomic<int> g_motion_without_depth_now{-1};
bool Session::Impl::renodx_runtime(const Controls& controls, uint32_t w, uint32_t h, Controls* c) {
    // The network sees RenoDX's proxy and answers into the stage's own image, one pass: what RenoDX's
    // feature 18 evaluate is. Preprocess runs inside RenoDX's processing (RenoDXFrame::preprocess), not here.
    *c = controls;
    c->preprocess = Preprocess{};
    c->passes = 1;
    // NR's switch is [RenoDX] NeuralUplift (the stage passes the frame through when it is off); the route's own
    // Enabled / Apply model do not apply.
    c->enabled = true;
    c->apply_model = true;
    const bool ok = ensure_runtime(*c, w, h, VK_FORMAT_R16G16B16A16_SFLOAT);
    if (ok && runtime) g_motion_without_depth_now = runtime->motion_without_depth() ? 1 : 0;
    return ok && runtime->takes_target(*c);   // the model not applied: the frame stays as it is
}

// The network's extent for this feature's frame: RenoDX's working resolution (renodx_ordinary_extent), packed by
// NRSpatialCompression when that is on (its layout kept in the entry for the stage).
void Session::Impl::renodx_extent(uint64_t feature, uint32_t w, uint32_t h, uint32_t guide_w, uint32_t guide_h,
                                  const renodx::Settings& settings, uint32_t* nw, uint32_t* nh) {
    renodx_ordinary_extent(feature, w, h, guide_w, guide_h, settings, nw, nh);
    auto& e = renodx[feature];
    e.spatial = renodx::spatial_layout(settings, w, h, *nw, *nh);
    if (e.spatial.active) { *nw = e.spatial.model_w; *nh = e.spatial.model_h; }
}

// The network's extent for this feature's frame (RenoDX's ComputeNrWorkingResolution + CommitNrResolution).
void Session::Impl::renodx_ordinary_extent(uint64_t feature, uint32_t w, uint32_t h, uint32_t guide_w, uint32_t guide_h,
                                           const renodx::Settings& settings, uint32_t* nw, uint32_t* nh) {
    auto& e = renodx[feature];
    // Only changes in the game's input activate nearby-size prefetching. A user scale/follow change is
    // deliberate, so planning dozens of sizes around it consumes host memory without helping a later frame.
    const bool input_resize = e.scale == settings.resolution_scale && e.follow == settings.follow_input_res;
    struct Resize {
        Impl& s; const RenoDXEntry& e; uint32_t w, h; bool input_resize;
        ~Resize() { if (input_resize && w && (e.applied_w != w || e.applied_h != h))
            s.last_resize = std::chrono::steady_clock::now(); }
    } resize{*this, e, e.applied_w, e.applied_h, input_resize};
    renodx::working_resolution(settings, w, h, guide_w, guide_h, nw, nh);
    const bool settings_changed = e.scale != settings.resolution_scale || e.follow != settings.follow_input_res ||
                                  e.w != w || e.h != h;
    e.scale = settings.resolution_scale; e.follow = settings.follow_input_res;
    if (e.applied_w == 0 || settings_changed || (*nw == e.applied_w && *nh == e.applied_h)) {
        e.applied_w = *nw; e.applied_h = *nh;
        e.pending_frames = 0;
        return;
    }
    // The game's guides changed size: taken only once it has held.
    if (*nw != e.pending_w || *nh != e.pending_h) { e.pending_w = *nw; e.pending_h = *nh; e.pending_frames = 0; }
    if (++e.pending_frames >= renodx::kContractDebounceFrames) {
        e.applied_w = *nw; e.applied_h = *nh;
        e.pending_frames = 0;
        return;
    }
    *nw = e.applied_w; *nh = e.applied_h;
}

// This feature's stage at the frame's extent, the network's, format and HDR judgement (a new one, the old
// retired, when any of them changes), with this frame's settings.
renodx::Stage* Session::Impl::renodx_stage(uint64_t feature, uint32_t w, uint32_t h, uint32_t nw, uint32_t nh,
                                           VkFormat format, const Session::RenoDXFrame& rf, uint32_t cap_w, uint32_t cap_h) {
    free_retired_stages();
    auto& e = renodx[feature];
    const std::string spatial = e.spatial.active ? e.spatial.signature : std::string();
    renodx::StageConfig sc;
    sc.shaders = root + "\\dlssnr-amd\\shaders\\renodx";
    sc.width = w; sc.height = h; sc.nr_width = nw; sc.nr_height = nh;
    sc.frame_format = format;
    sc.hdr_flag = rf.hdr_flag;
    sc.present = rf.present;
    sc.settings = rf.settings;   // the units it is made for
    if (e.spatial.active) sc.spatial = e.spatial;   // NRSpatialCompression: the packed grid (nw x nh its extent)
    HostDevice host{};
    host.instance = handles.instance; host.physical = handles.physical; host.device = handles.device;
    host.pipeline_robustness = pipeline_robustness();
    host.queue = access.queue; host.queue_family = access.family;
    // a dynamic resolution: the same kind of stage at another size inside its capacity - resized in place (its images and
    // histories stay); else a new one, made for sizes up to the capacity
    // (made at the frame's own size - the production images - until the size moves; then for the game's whole range)
    const bool same_kind = e.stage && e.format == format && e.hdr == rf.hdr_flag && e.present == rf.present &&
                           e.stage_spatial == spatial;
    const bool sized = e.w == w && e.h == h && e.nw == nw && e.nh == nh;
    if (same_kind && !sized) e.drs = true;
    e.reuse_cap_w = cap_w; e.reuse_cap_h = cap_h; e.reuse_drs = e.reuse_drs || e.drs;
    sc.cap_width = e.drs ? std::max(cap_w, w) : w; sc.cap_height = e.drs ? std::max(cap_h, h) : h;
    if (nw == w && nh == h) { sc.cap_nr_width = sc.cap_width; sc.cap_nr_height = sc.cap_height; }
    else if (!e.drs) { sc.cap_nr_width = nw; sc.cap_nr_height = nh; }
    else {   // (another working extent than the frame's: in proportion, + a tile)
        sc.cap_nr_width = std::max(nw, uint32_t((uint64_t(nw) * sc.cap_width + w - 1) / w) + 8u);
        sc.cap_nr_height = std::max(nh, uint32_t((uint64_t(nh) * sc.cap_height + h - 1) / h) + 8u);
    }
    if (same_kind && !sized && e.stage->resize(w, h, nw, nh) && (!e.rest || e.rest->resize(w, h, nw, nh))) {
        if (!e.resized++)
            log("[nr] feature #%u: RenoDX-style processing resized in place to %ux%u (network %ux%u): the size moves "
                "(a dynamic resolution) - its histories carried", unsigned(feature), w, h, nw, nh);
        e.w = w; e.h = h; e.nw = nw; e.nh = nh;
    }
    if (!same_kind || !(e.w == w && e.h == h && e.nw == nw && e.nh == nh)) {
        replace_stage(e);
        try {
            e.stage = std::make_unique<renodx::Stage>(host, sc);
        } catch (const std::exception& x) {
            status = std::string("RenoDX-style processing unavailable: ") + x.what();
            log("[nr] %s", status.c_str());
            failed = true;
            return nullptr;
        }
        e.w = w; e.h = h; e.nw = nw; e.nh = nh; e.format = format; e.hdr = rf.hdr_flag; e.present = rf.present;
        e.stage_spatial = spatial;
        log("[nr] feature #%u: RenoDX-style processing at %ux%u (network %ux%u%s), format %d, %s", unsigned(feature), w,
            h, nw, nh, e.spatial.active ? ", peripheral compression" : "", int(format), rf.hdr_flag ? "HDR" : "not HDR");
    }
    // Unidirectional frame reuse with a stack: `stage` runs pass 1 alone, `rest` passes 2.. (uni_stacked) - made as the
    // stage is, given up with it or when the arrangement ends
    const bool stacked = renodx::uni_stacked(rf.settings);
    if (!stacked && e.rest) retire_stage(std::move(e.rest));
    const frame_pair::PresentAge* const group = frame_pair::PresentAge::active;   // (a split group's member with a layer after it: its own)
    if (!stacked && e.one && !(rf.settings.frame_reuse && (rf.settings.frame_reuse_mode == 1u || rf.settings.frame_reuse_mode == 0u)) &&
        !(group && group->gathering() && !group->group_whole && group->group_followed))
        retire_one(e.one);   // (split - either kind, or a member of a split group with a layer after it: record_renodx)
    if (stacked && !e.rest) {
        try {
            e.rest = std::make_unique<renodx::Stage>(host, sc);
        } catch (const std::exception& x) {
            status = std::string("RenoDX-style processing unavailable: ") + x.what();
            log("[nr] %s", status.c_str());
            failed = true;
            return nullptr;
        }
    }
    try {
        e.stage->set(stacked ? renodx::first_pass_settings(rf.settings) : rf.settings);
        if (e.rest) e.rest->set(renodx::rest_pass_settings(rf.settings));
    } catch (const std::exception&) {
        // Relative <-> absolute units (NRLinearUnitNits, NRSourceEncoding): a new stage next frame.
        replace_stage(e);
        return nullptr;
    }
    return e.stage.get();
}

bool Session::Impl::neutral_motion(VkCommandBuffer cmd, uint32_t w, uint32_t h, ColourFrame* out) {
    ++neutral_calls;
    const auto now = std::chrono::steady_clock::now();
    for (auto i = neutral_retired.begin(); i != neutral_retired.end();) {
        if (neutral_calls - i->call < 64 || now - i->at < std::chrono::seconds(2) || !i->uses.ready()) { ++i; continue; }
        if (i->image) vkDestroyImage(handles.device, i->image, nullptr);
        if (i->memory) vkFreeMemory(handles.device, i->memory, nullptr);
        i = neutral_retired.erase(i);
    }
    if (!neutral_mv || neutral_w != w || neutral_h != h) {
        if (neutral_mv || neutral_mv_memory) neutral_retired.push_back({neutral_mv, neutral_mv_memory, neutral_uses, neutral_calls, now});
        neutral_mv = VK_NULL_HANDLE; neutral_mv_memory = VK_NULL_HANDLE; neutral_uses = {};
        VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ci.imageType = VK_IMAGE_TYPE_2D; ci.format = VK_FORMAT_R16G16_SFLOAT; ci.extent = {w, h, 1};
        ci.mipLevels = ci.arrayLayers = 1; ci.samples = VK_SAMPLE_COUNT_1_BIT; ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                   VK_IMAGE_USAGE_STORAGE_BIT;
        if (vkCreateImage(handles.device, &ci, nullptr, &neutral_mv) != VK_SUCCESS) {
            neutral_mv = VK_NULL_HANDLE;
            neutral_w = neutral_h = 0; neutral_cleared = false;
            status = "could not create the neutral motion vectors";
            return false;
        }
        VkMemoryRequirements req{}; vkGetImageMemoryRequirements(handles.device, neutral_mv, &req);
        VkPhysicalDeviceMemoryProperties mem{}; vkGetPhysicalDeviceMemoryProperties(handles.physical, &mem);
        uint32_t type = mem.memoryTypeCount;
        for (uint32_t i = 0; i < mem.memoryTypeCount; ++i)
            if ((req.memoryTypeBits & (1u << i)) && (mem.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
                type = i; break;
            }
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size; ai.memoryTypeIndex = type;
        if (type == mem.memoryTypeCount || vkAllocateMemory(handles.device, &ai, nullptr, &neutral_mv_memory) != VK_SUCCESS ||
            vkBindImageMemory(handles.device, neutral_mv, neutral_mv_memory, 0) != VK_SUCCESS) {
            if (neutral_mv) vkDestroyImage(handles.device, neutral_mv, nullptr);
            if (neutral_mv_memory) vkFreeMemory(handles.device, neutral_mv_memory, nullptr);
            neutral_mv = VK_NULL_HANDLE; neutral_mv_memory = VK_NULL_HANDLE;
            neutral_w = neutral_h = 0; neutral_cleared = false;
            status = "could not back the neutral motion vectors";
            return false;
        }
        neutral_w = w; neutral_h = h; neutral_cleared = false;
    }
    neutral_uses.touch();
    if (!neutral_cleared) {
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; b.newLayout = VK_IMAGE_LAYOUT_GENERAL; b.image = neutral_mv;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                             nullptr, 1, &b);
        const VkClearColorValue zero{};
        vkCmdClearColorImage(cmd, neutral_mv, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &b.subresourceRange);
        b.oldLayout = VK_IMAGE_LAYOUT_GENERAL; b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                             nullptr, 1, &b);
        neutral_cleared = true;
    }
    *out = {};
    out->image = neutral_mv; out->format = VK_FORMAT_R16G16_SFLOAT; out->width = w; out->height = h;
    out->before = out->after = VK_IMAGE_LAYOUT_GENERAL;
    out->before_stage = out->after_stage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    out->before_access = out->after_access = VK_ACCESS_SHADER_READ_BIT;
    out->usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    return true;
}

namespace {
// Frame reuse restarts on any settings change (the research adapter's rule, the settings as nr_renodx.hpp has them).
bool reuse_settings_equal(const renodx::Settings& a, const renodx::Settings& b) {
    return a.nr_enabled==b.nr_enabled &&
           a.intensity==b.intensity &&
           a.style==b.style &&
           a.local_tone==b.local_tone &&
           a.local_structure==b.local_structure &&
           a.skin_structure==b.skin_structure &&
           a.auto_mask==b.auto_mask &&
           a.passes==b.passes &&
           a.passes_mode==b.passes_mode &&
           a.fast_method==b.fast_method &&
           std::equal(std::begin(a.fast_passes),std::end(a.fast_passes),std::begin(b.fast_passes)) &&
           std::equal(std::begin(a.fast_halo_limit),std::end(a.fast_halo_limit),std::begin(b.fast_halo_limit)) &&
           std::equal(std::begin(a.fast_fine),std::end(a.fast_fine),std::begin(b.fast_fine)) &&
           a.fast_edit_strength==b.fast_edit_strength &&
           a.fast_interleaved_passes==b.fast_interleaved_passes &&
           a.fast_interleaved_preset==b.fast_interleaved_preset &&
           a.fast_interleaved_depth_disocclusion==b.fast_interleaved_depth_disocclusion &&
           a.unlock_passes==b.unlock_passes &&
           std::equal(std::begin(a.pass_intensity),std::end(a.pass_intensity),std::begin(b.pass_intensity)) &&
           std::equal(std::begin(a.pass_follow),std::end(a.pass_follow),std::begin(b.pass_follow)) &&
           std::equal(std::begin(a.pass_style),std::end(a.pass_style),std::begin(b.pass_style)) &&
           std::equal(std::begin(a.pass_local_tone),std::end(a.pass_local_tone),std::begin(b.pass_local_tone)) &&
           std::equal(std::begin(a.pass_local_structure),std::end(a.pass_local_structure),std::begin(b.pass_local_structure)) &&
           std::equal(std::begin(a.pass_skin_structure),std::end(a.pass_skin_structure),std::begin(b.pass_skin_structure)) &&
           std::equal(std::begin(a.pass_auto_mask),std::end(a.pass_auto_mask),std::begin(b.pass_auto_mask)) &&
           a.hook_point==b.hook_point &&
           a.present_guides==b.present_guides &&
           a.present_frames==b.present_frames &&
           a.present_fg_source==b.present_fg_source &&
           a.depth_mode==b.depth_mode &&
           a.mvec_scale_x==b.mvec_scale_x &&
           a.codec_mode==b.codec_mode &&
           a.source_encoding==b.source_encoding &&
           a.linear_unit_nits==b.linear_unit_nits &&
           a.proxy_anchor_nits==b.proxy_anchor_nits &&
           a.paper_white_scale==b.paper_white_scale &&
           a.diffuse_white_nits==b.diffuse_white_nits &&
           a.pq_calibration==b.pq_calibration &&
           a.transfer_strength==b.transfer_strength &&
           a.color_strength==b.color_strength &&
           a.chroma_clamp_stops==b.chroma_clamp_stops &&
           a.transfer_mode==b.transfer_mode &&
           a.style_highlight_guard==b.style_highlight_guard &&
           a.display_pedestal==b.display_pedestal &&
           a.sdr_black_restore==b.sdr_black_restore &&
           a.neural_floor_guard==b.neural_floor_guard &&
           a.feed_mode==b.feed_mode &&
           a.norm_governor==b.norm_governor &&
           a.norm_cut_aware==b.norm_cut_aware &&
           a.norm_attack_stops==b.norm_attack_stops &&
           a.norm_release_stops==b.norm_release_stops &&
           a.norm_slew_stops==b.norm_slew_stops &&
           a.detail_stability==b.detail_stability &&
           a.resolution_scale==b.resolution_scale &&
           a.follow_input_res==b.follow_input_res &&
           a.spatial==b.spatial &&
           std::equal(std::begin(a.spatial_centre),std::end(a.spatial_centre),std::begin(b.spatial_centre)) &&
           std::equal(std::begin(a.spatial_work),std::end(a.spatial_work),std::begin(b.spatial_work)) &&
           std::equal(std::begin(a.spatial_offset),std::end(a.spatial_offset),std::begin(b.spatial_offset)) &&
           std::equal(std::begin(a.spatial_shift),std::end(a.spatial_shift),std::begin(b.spatial_shift)) &&
           a.spatial_upsample==b.spatial_upsample &&
           a.look_upsample==b.look_upsample &&
           a.look_mode==b.look_mode &&
           a.look_strength==b.look_strength &&
           a.look_brighten==b.look_brighten &&
           a.look_darken==b.look_darken &&
           a.look_max_brighten==b.look_max_brighten &&
           a.look_max_darken==b.look_max_darken &&
           a.look_colour==b.look_colour &&
           a.look_hue==b.look_hue &&
           a.look_max_colour==b.look_max_colour &&
           a.look_shadows==b.look_shadows &&
           a.look_midtones==b.look_midtones &&
           a.look_highlights==b.look_highlights &&
           a.look_tone==b.look_tone &&
           a.look_detail==b.look_detail &&
           a.look_detail_radius==b.look_detail_radius &&
           a.look_halo==b.look_halo &&
           a.look_halo_bright==b.look_halo_bright &&
           a.look_stabilize==b.look_stabilize &&
           a.look_stabilize_ms==b.look_stabilize_ms &&
           a.look_stabilize_detail==b.look_stabilize_detail &&
           std::equal(std::begin(a.pass_transfer),std::end(a.pass_transfer),std::begin(b.pass_transfer)) &&
           std::equal(std::begin(a.pass_color),std::end(a.pass_color),std::begin(b.pass_color)) &&
           a.chained_history==b.chained_history &&
           a.noise_every_frame==b.noise_every_frame &&
           a.pre_history==b.pre_history && a.post_history==b.post_history &&
           a.debug_view==b.debug_view &&
           a.skin_independent==b.skin_independent &&
           a.present_encoding==b.present_encoding &&
           a.present_white_nits==b.present_white_nits &&
           a.present_white_source==b.present_white_source &&
           a.mvec_scale_y==b.mvec_scale_y;
}
}
bool Session::reuse_settings_equal(const renodx::Settings& a, const renodx::Settings& b) {
    return nr::pe::reuse_settings_equal(a, b);
}

// This feature's frame reuse for the frame (made at its extent, format and guide sizes; a new one when they change),
// or null with the reason noted once: it runs on Passes (legacy), on 8-bit frames with the game's motion vectors and
// depth when available. The selected layer reports any admission failure.
// Even frames (`even`: at the Present with one NR layer running): the network split over two frames, every frame shown
// one frame later (frame_reuse::Stage::Config::delay). A stage given up or remade first runs what its frame before left
// (flush: the network's state then is all on the GPU before NR runs without it).
template <class S, class Equal>
frame_reuse::Stage* Session::Impl::reuse_stage_for(VkCommandBuffer cmd, ReuseFields<S>& e, const renodx::StageFrame& sf,
                                                   const S& rs, bool neutral, const char* blocked, bool scrgb, Equal equal, bool kernel) {
    const bool batch=!kernel && frame_pair::PresentAge::active && frame_pair::PresentAge::active->gathering() && frame_pair::PresentAge::active->paired;
    const bool missing_motion = neutral || !sf.motion.image || !sf.fast_motion_available;
    const char* why = blocked ? blocked
                    : rs.passes_mode == 1u && rs.fast_method == 0u ? frame_reuse::interleaved
                    : !frame_reuse::Stage::supports(sf.colour.format, sf.output.format) ? frame_reuse::unsupported_format
                    : missing_motion ? frame_reuse::motion_missing : nullptr;
    if (!e.reuse_failed.empty() && std::chrono::steady_clock::now() >= e.alloc_retry_after) e.reuse_failed.clear();
    if (why || !e.reuse_failed.empty()) {
        const bool passing = why == frame_reuse::motion_missing;
        // (unidirectional refused for another layer on the same network memory after it began: that layer's run may have
        // gone between its parts - every arena made afresh before its next run)
        if ((why == frame_reuse::uni_alone || why == frame_reuse::uni_between) && e.reuse && e.reuse->pending())
            nr::gpu::split_runs_abandoned.fetch_add(1, std::memory_order_acq_rel);
        e.reuse_ui = why ? std::string(why) : "Cannot run: " + e.reuse_failed;
        if (e.reuse && passing) {
            if (!e.reuse_passing) { e.reuse->flush(cmd); e.reuse->reset(); }   // the first frame of the pause: afresh after it
            ++e.reuse_pauses;
        } else if (e.reuse) {
            e.reuse->flush(cmd);
            retire_stage({}, std::move(e.reuse));
        }
        // a passing reason is said once it lasts: the first frame after the switch went on can come without the depth
        // the Present copies only from then on (and a menu's frame or two is no news)
        e.reuse_passing = passing ? e.reuse_passing + 1 : 0;
        if (e.reuse_note != e.reuse_ui) {
            e.reuse_note = e.reuse_ui;
            log("[nr] frame reuse: %s (format %d)", e.reuse_ui.c_str(), int(sf.colour.format));
            events::note(events::kSettings, "Frame reuse: %s", e.reuse_ui.c_str());
        }
        return nullptr;
    }
    e.reuse_note.clear();
    e.reuse_passing = 0;
    // the guides' grid: the largest motion / depth rect seen at this extent - a dynamic resolution's smaller rect is
    // resampled into it (guides.comp; vectors in UV units), only a larger one remakes the stage
    frame_reuse::Stage::GuideExtent grid{sf.motion.width, sf.motion.height, std::max(1u, sf.depth.width), std::max(1u, sf.depth.height)};
    if (e.reuse) {
        const auto& k = e.reuse->config();
        const bool same_size = k.width == sf.colour.width && k.height == sf.colour.height;
        // (unidirectional: a frame inside the size it was made for - a dynamic resolution - is recorded as it is)
        const bool fits = !k.bidi && sf.colour.width <= std::max(k.cap_width, k.width) &&
                          sf.colour.height <= std::max(k.cap_height, k.height);
        if (!same_size) e.reuse_drs = true;
        if (same_size || fits)
            grid = {std::max(grid.motion_width, k.guides.motion_width), std::max(grid.motion_height, k.guides.motion_height),
                    std::max(grid.depth_width, k.guides.depth_width), std::max(grid.depth_height, k.guides.depth_height)};
        if ((!same_size && !fits) || k.frame_format != sf.colour.format ||
            k.guides.motion_width < sf.motion.width || k.guides.motion_height < sf.motion.height ||
            k.guides.depth_width < std::max(1u, sf.depth.width) || k.guides.depth_height < std::max(1u, sf.depth.height) || k.scrgb != scrgb || k.batch_only!=batch || k.pair_kernel!=kernel ||
            k.bidi != !frame_reuse::mode_uni(rs.frame_reuse_mode) || (k.bidi && k.bidi_whole != (rs.frame_reuse_mode == 3u)) ||
            (!k.bidi && (k.period != std::clamp(rs.frame_reuse_frames, 1u, 7u) + 1u ||
                                                       k.uni_whole != (rs.frame_reuse_mode == 2u))) ||
            e.reuse_motion_format != sf.motion.format || e.reuse_depth_format != sf.depth.format) {
            e.reuse->flush(cmd);
            retire_stage({}, std::move(e.reuse));
        }
    }
    if (!e.reuse) {
        frame_reuse::Stage::Config k;
        k.width = sf.colour.width; k.height = sf.colour.height; k.frame_format = sf.colour.format;
        if (e.reuse_drs && frame_reuse::mode_uni(rs.frame_reuse_mode)) {   // (the size moves: unidirectional made for the game's whole range)
            k.cap_width = std::max(e.reuse_cap_w, k.width); k.cap_height = std::max(e.reuse_cap_h, k.height);
            grid = {std::max(grid.motion_width, e.reuse_cap_w), std::max(grid.motion_height, e.reuse_cap_h),
                    std::max(grid.depth_width, e.reuse_cap_w), std::max(grid.depth_height, e.reuse_cap_h)};
        }
        k.guides = grid;
        k.delay = true;
        k.scrgb = scrgb; k.batch_only=batch; k.pair_kernel=kernel;
        k.context = sf.depth.image != VK_NULL_HANDLE;
        k.fwd_check = !k.context;
        // NR on every other frame whatever the motion (user 11-19: the fast-motion rule took NR back to every frame as
        // soon as the view moved): the cadence alone, decided on the CPU
        k.fast_speed = 0.0f;
        // with the even frames the rebuilt frames are made from the NR frames before AND after them (every frame shown
        // two frames later), and a fixed overlay may change a little in place (a translucent HUD over a moving world)
        k.bidi = true;
        k.stay_fixed = 6.0f;
        if (rs.frame_reuse_mode == 3u) {   // Bidirectional, unsplit: the network whole on its frame, every picture one frame late
            k.delay = false;
            k.bidi_whole = true;
        }
        if (frame_reuse::mode_uni(rs.frame_reuse_mode)) {   // unidirectional: no picture delay, NR on 1 frame of reused + 1 (1..7 reused)
            k.bidi = false;
            k.period = std::clamp(rs.frame_reuse_frames, 1u, 7u) + 1u;
            k.display_filter = false;
            k.uni_whole = rs.frame_reuse_mode == 2u;   // single-frame: the network whole on its frame (1: split over the frames)
        }
        if (own_part_lists)   // (ReShade's Vulkan path) a part waiting from the Present before: run_waiting_parts, first
            k.submit_now = [this](const std::function<void(VkCommandBuffer)>& record) { return submit_part(record); };
        if (frame_reuse::mode_whole(rs.frame_reuse_mode)) {   // unsplit: its network in parts where the run's host offers them
            k.pieces = [this] {
                if (piece_next) {
                    const PresentPieces* const host = t_present_pieces;
                    if (!host || !host->staged) return 1u;   // (no present held to put between parts: whole)
                    const uint32_t n = pieces_wanted();
                    if (n > 1 && !pieced_said) {   // (once: the first run in parts)
                        pieced_said = true;
                        log("[nr] frame reuse (unsplit): the network runs in %u parts here, each its own GPU job", n);
                    }
                    return n;
                }
                if (!unpieced_said) {   // (once: where the run's recording is not one NR or its host submits)
                    unpieced_said = true;
                    log("[nr] frame reuse (unsplit): a network run here goes in one GPU job - its recording is not one NR "
                        "submits (a game's command list, DLSS-G's evaluate, a list not ReShade's own)");
                }
                return 1u;
            };
            k.next_piece = [this] { return piece_next ? piece_next() : VkCommandBuffer{}; };
        }
        HostDevice host{};
        host.instance = handles.instance; host.physical = handles.physical; host.device = handles.device;
        host.pipeline_robustness = pipeline_robustness();
        host.arch = bdev ? bdev->arch() : handles.physical ? nr::arch::of(handles.physical) : nr::arch::GpuArch::unknown;
        host.queue = access.queue; host.queue_family = access.family;
        try {
            nr::vram::Scope kind(nr::vram::kRenoDX, -1);   // the RenoDX processing's memory, not a network's
            e.reuse = std::make_unique<frame_reuse::Stage>(host, k, root + "\\dlssnr-amd\\shaders\\frame-reuse");
        } catch (const std::exception& x) {   // NR goes on every frame; the switch's line says it cannot run
            e.reuse_failed = x.what();
            e.alloc_retry_after = std::chrono::steady_clock::now() + std::chrono::seconds(1);
            log("[nr] frame reuse could not be made: %s (retrying after one second)", x.what());
            events::note(events::kSettings, "Frame reuse could not be made: %s", x.what());
            e.reuse_note = "could not be made";
            e.reuse_said.insert(e.reuse_note);
            e.reuse_ui = "Cannot run: " + e.reuse_failed;
            return nullptr;
        }
        e.reuse_settings = rs;
        e.reuse_frames = 0; e.reuse_logged = {}; e.reuse_window = {}; e.reuse_share = -1.f;
        e.reuse_motion_format = sf.motion.format; e.reuse_depth_format = sf.depth.format;
        if (k.cap_width > k.width || k.cap_height > k.height)
            log("[nr] frame reuse: made for frame sizes up to %ux%u (the size moves: a dynamic resolution)", k.cap_width, k.cap_height);
        log("[nr] frame reuse at %ux%u, format %d, guides %ux%u / %ux%u: NR on 1 frame of %u (%llu MiB)%s", k.width, k.height,
            int(k.frame_format), k.guides.motion_width,
            k.guides.motion_height, k.guides.depth_width, k.guides.depth_height, k.period,
            (unsigned long long)(e.reuse->image_bytes() >> 20),
            !k.bidi && k.uni_whole ? "; unidirectional, unsplit: the network whole on that frame, which shows its answer at "
                      "once; the frames after it shown at once with that answer's change carried along the game's vectors"
            : !k.bidi ? "; unidirectional, split: the network split over that many frames, every frame shown at once with the newest "
                      "finished NR frame's change carried along the game's vectors"
            : k.bidi_whole ? "; Bidirectional, unsplit: the network whole on that frame, each rebuilt frame made from the NR "
                      "frames before and after it, every frame shown one frame later"
            : "; even frames: the network split over two frames, each rebuilt frame made from the NR frames before and "
                      "after it, every frame shown two frames later");
    } else if (!equal(e.reuse_settings, rs)) {
        e.reuse->reset();
        e.reuse_settings = rs;
    }
    return e.reuse.get();
}
frame_reuse::Stage* Session::Impl::reuse_stage(VkCommandBuffer cmd, RenoDXEntry& e, const renodx::StageFrame& sf,
                                               const renodx::Settings& rs, bool neutral, const char* blocked, bool scrgb) {
    return reuse_stage_for(cmd, e, sf, rs, neutral, blocked, scrgb, reuse_settings_equal);
}

// The stage around the network, `colour` read and `output` written (they may be one image). `engine` carries
// the motion and depth; its colour and target are the stage's.
bool Session::Impl::record_renodx(VkCommandBuffer cmd, renodx::Stage& stage, const ColourFrame& colour,
                                  const ColourFrame& output, EngineFrame engine, const Controls& c,
                                  const Session::RenoDXFrame& rf, const ColourFrame* exposure) {
    // NR Control's stage timing of this recording: its slot reset and its start stamped BEFORE frame reuse's waiting
    // second part runs here (advance_terminal), so that part is timed with this frame - and its carried network pairs
    // (written into this slot's carried range, reset where the part was recorded: the end of the recording before) are
    // not wiped (else the rebuilt frames' timings would be dropped and NR Control would show the computed frames alone).
    // (this run's frame reuse state from here on: a frame it could not run on is said in the evaluate's log line)
    reuse_state = 0u; reuse_note_ui.clear();
    struct BlockedNote {
        Impl& s;
        ~BlockedNote() {
            std::snprintf(frame_reuse::last_blocked, sizeof frame_reuse::last_blocked, "%s",
                          s.reuse_state == 2u ? s.reuse_note_ui.c_str() : "");
            if (s.reuse_state == 2u && s.ran_pending) s.reuse_passed(s.reuse_note_ui);
            s.ran_pending = false;
        }
    } blocked_note{*this};
    const bool timed = stage_timing_ready();
    const uint32_t slot = stage_slot, base = slot * kStageQueries;
    if (timed) {
        vkCmdResetQueryPool(cmd, stage_timing, base, kStageCarriedAt);
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, stage_timing, base);
    }
    advance_terminal(cmd);
    // The Present path without the game's motion vectors (NRPresentGuides Optional), or set to Never: neutral guides
    // for the network - zero motion, no depth - and none for the look (its Detail stability is the game's vectors').
    const bool neutral = rf.present && (rf.settings.present_guides == 2u || !engine.motion.image);
    ColourFrame look_motion = engine.motion;
    if (neutral) {
        if (!neutral_motion(cmd, colour.width, colour.height, &engine.motion)) return false;
        engine.motion_x = engine.motion_y = 0;
        engine.motion_texture_width = colour.width; engine.motion_texture_height = colour.height;
        engine.motion_scale_x = engine.motion_scale_y = 1.0f;
        engine.depth = ColourFrame{};
        look_motion = ColourFrame{};
    }
    renodx::StageFrame sf;
    sf.fast_motion_available = rf.fast_motion_available;
    sf.colour = colour;
    sf.output = output;
    sf.reset = engine.reset;
    sf.after_upscale = rf.after_upscale;
    sf.motion = look_motion;
    sf.motion_x = engine.motion_x; sf.motion_y = engine.motion_y;
    sf.motion_scale_x = engine.motion_scale_x; sf.motion_scale_y = engine.motion_scale_y;
    if (!neutral) { sf.depth = engine.depth; sf.depth_x = engine.depth_x; sf.depth_y = engine.depth_y; sf.depth_inverted = engine.depth_inverted; }
    if (exposure) sf.exposure = *exposure;
    sf.pre_exposure = rf.pre_exposure;
    sf.exposure_scale = rf.exposure_scale;
    sf.auto_exposure = rf.auto_exposure;
    sf.create_flags_known = rf.create_flags_known;
    sf.preprocess = rf.preprocess;
    sf.present_white_nits = rf.present_white_nits;
    const renodx::Settings& rs = rf.settings;
    const uint32_t passes = renodx::stack_passes(rs);
    // A shorter stack than last frame: the passes it no longer runs give their histories back (a longer one starts
    // its new passes fresh, as RenoDX's own does).
    // Each pass on a history of its own. The ReShade routes run as feature 0, the runtime's own unnamed history,
    // which it neither saves nor restores around a named one: stacked there, pass 1 takes a name too (else passes 1
    // and 2 would read each other's history every frame).
    // Passes (fast) Interleaved runs its legacy passes one a frame, each on its own history as legacy's.
    const uint64_t named = engine.feature ? engine.feature : kUnnamedStack;
    const uint32_t histories = rs.passes_mode == 1u && rs.fast_method == 0u ? std::clamp(rs.fast_interleaved_passes, 2u, 8u) : passes;
    const auto pass_feature = [&](uint32_t k) { return engine.feature || histories > 1 ? stack_feature(named, k) : 0; };
    auto& entry = renodx[engine.feature];
    if (!finish_replacement(entry, cmd)) sf.reset = engine.reset = true;
    for (uint32_t k = histories; k < entry.stack; ++k) release_everywhere(stack_feature(named, k));
    if (!engine.feature && histories == 1 && entry.stack > 1) release_everywhere(named);
    entry.stack = histories;
    // RenoDX's guides: NRDepthMode overrides the game's depth direction, NRMVecScaleX / Y scale its motion vectors
    // (the network's and the look's).
    if (rs.depth_mode == 1u) engine.depth_inverted = false;
    if (rs.depth_mode == 2u) engine.depth_inverted = true;
    engine.motion_scale_x *= rs.mvec_scale_x;
    engine.motion_scale_y *= rs.mvec_scale_y;
    sf.motion_scale_x = engine.motion_scale_x; sf.motion_scale_y = engine.motion_scale_y;
    sf.depth_inverted = engine.depth_inverted;
    sf.style_grade = runtime && runtime->style_grade_active();
    sf.style_grade_accel = runtime && runtime->style_grade_accelerated();
    // Pass k's controls, RenoDX's (the route's own do not apply with the option on): pass 1's, or pass k's once its
    // "Same as pass 1" is off (PassModel; the intensity is always the pass's own, PassIntensity); with
    // NRSkinIndependent and the Character mask on, Structure at most 1 and a stock Skin sent as 1 (SentSkinSteering).
    const auto pass_controls = [&](uint32_t pass) {
        const uint32_t k = std::min(pass, 3u);   // passes 5.. (NRUnlockPasses) take pass 4's controls
        Controls ck = c;
        ck.per_pass.clear();
        ck.passes = 1;
        ck.history_strength = rs.post_history;   // NRPostHistory (0: the post block's gate closed)
        const bool own = k > 0 && !rs.pass_follow[k - 1];
        ck.intensity = k == 0 ? rs.intensity : rs.pass_intensity[k - 1];
        ck.style = int(own ? rs.pass_style[k - 1] : rs.style);
        ck.local_tone = own ? rs.pass_local_tone[k - 1] : rs.local_tone;
        ck.local_structure = own ? rs.pass_local_structure[k - 1] : rs.local_structure;
        ck.skin_structure = own ? rs.pass_skin_structure[k - 1] : rs.skin_structure;
        ck.automatic_mask = own ? rs.pass_auto_mask[k - 1] : rs.auto_mask;
        ck.seed_fixed = !rs.noise_every_frame;
        ck.pre_history = rs.pre_history;
        if (rs.skin_independent && ck.automatic_mask) {
            ck.local_structure = std::min(ck.local_structure, 1.0f);
            if (ck.skin_structure < 0.0f) ck.skin_structure = 1.0f;
        }
        return ck;
    };
    using VkJobs=frame_pair::ChainJobs<VkCommandBuffer,renodx::StageFrame>;
    VkJobs* jobs=nullptr;
    auto* age=frame_pair::PresentAge::active;
    if ((!age || !age->paired || !age->gathering() || !rs.frame_reuse) && entry.pair_fields.reuse)
        retire_stage({},std::move(entry.pair_fields.reuse));
    if (age && age->gathering()) {
        if (!age->group_index) age->group_counted.clear();
        if (!runtime || !rs.nr_enabled || !c.enabled || !c.apply_model) {
            group_broken(age); reuse_state=2; reuse_note_ui="Waiting for the other frame reuse layers"; return true;
        }
        // (a unidirectional layer between bidirectional ones - inside their group: its frame reuse cannot run there, said;
        // it passes its frame as a member that leaves the picture as it is, and the group around it runs)
        const bool other_kind = rs.frame_reuse && !frame_reuse::mode_uni(rs.frame_reuse_mode) &&
                                (rs.frame_reuse_mode == 3u) != age->group_whole;
        if (rs.frame_reuse && (frame_reuse::mode_uni(rs.frame_reuse_mode) || other_kind)) {
            reuse_stage_for(cmd,entry.pair_fields,sf,rs,neutral,other_kind?frame_reuse::bidi_kinds:frame_reuse::uni_between,
                            rf.present==3,reuse_settings_equal,true);
            jobs=VkJobs::add(handles.device,uint32_t(colour.format),1u,uintptr_t(&stage),
                [](VkCommandBuffer& cur,const renodx::StageFrame& a,VkCommandBuffer,uint32_t,uint32_t){
                    frame_reuse::Stage::pass_input(cur,a); return 0u; });
            frame_reuse::Stage::pass_input(cmd,sf);
            reuse_state=2; reuse_share=-1.f; reuse_note_ui=entry.pair_fields.reuse_ui;
            return true;
        }
        VkJobs::Pair pair;
        if (age->paired && rs.frame_reuse) {
            // (a unidirectional layer between bidirectional ones: inside their group - refused, nothing in its place)
            auto* kernel=reuse_stage_for(cmd,entry.pair_fields,sf,rs,neutral,frame_reuse::mode_uni(rs.frame_reuse_mode)?frame_reuse::uni_between:nullptr,
                                         rf.present==3,reuse_settings_equal,true);
            if (!kernel) { group_broken(age); reuse_state=2;reuse_note_ui=entry.pair_fields.reuse_ui;return true; }
            pair=[kernel](VkCommandBuffer& c,renodx::StageFrame* o,renodx::StageFrame& e,const VkJobs::Execute& run){
                return kernel->render_pair(c,o,e,run);
            };
        }
        std::vector<Controls> controls;
        std::vector<uint64_t> features;
        for (uint32_t k=0;k<passes;++k) { controls.push_back(pass_controls(k)); features.push_back(pass_feature(k)); }
        // (a split group with a layer after it at this Present: this member's network on an arena of its own - the later
        // layer's network on the same memory would take the scratch a member's second part continues from)
        const bool group_own=!age->group_whole && age->group_followed;
        if (group_own) {   // (kept while compatible with the layer's network, extent and format)
            std::string why;
            if (!first_pass_runtime(entry.one, entry.one_of, true, &why)) {
                log("[nr] frame reuse (a group with a layer after it): a member's own network memory could not be made: %s", why.c_str());
                group_broken(age); reuse_state=2; reuse_note_ui=std::string("Cannot run: its own network memory: ")+why; return true;
            }
        }
        Runtime* rt=group_own && entry.one ? entry.one.get() : runtime;
        rt->touch_submission();
        stage.touch_submission();
        const uint32_t steps=rt->network_steps();
        jobs=VkJobs::add(handles.device,uint32_t(colour.format),steps*passes,uintptr_t(&stage)^uintptr_t(rt),
            [rt,&stage,sf,engine,controls,features,steps](VkCommandBuffer& cur,const renodx::StageFrame& a,
                                                        VkCommandBuffer tail,uint32_t cut,uint32_t gap) {
                auto f=sf; f.colour=a.colour; f.output=a.output; f.reset=a.reset;
                f.motion=a.motion; f.motion_x=a.motion_x; f.motion_y=a.motion_y;
                f.motion_scale_x=a.motion_scale_x; f.motion_scale_y=a.motion_scale_y;
                f.depth=a.depth; f.depth_x=a.depth_x; f.depth_y=a.depth_y; f.exposure=a.exposure;
                rt->touch_submission(); stage.touch_submission();
                return stage.record_split(cur,f,[&](uint32_t k,const ColourFrame& proxy,const ColourFrame& target,bool reset){
                    auto e=engine;
                    e.colour=proxy; e.target=target; e.reset=reset; e.feature=features.at(k);
                    e.motion=f.motion; e.motion_x=f.motion_x; e.motion_y=f.motion_y;
                    e.motion_texture_width=e.motion.width; e.motion_texture_height=e.motion.height;
                    e.motion_scale_x=f.motion_scale_x; e.motion_scale_y=f.motion_scale_y;
                    e.depth=f.depth; e.depth_x=f.depth_x; e.depth_y=f.depth_y;
                    auto c=controls.at(k);
                    if (gap>=2) c.history_strength=.5f*(c.history_strength>=0.f?c.history_strength:1.f);
                    auto nm=stage.network_motion();
                    if (nm.use) {
                        e.motion=nm.motion; e.motion_texture_width=e.motion.width; e.motion_texture_height=e.motion.height;
                        e.motion_x=e.motion_y=0; e.motion_scale_x=e.motion_scale_y=1.f;
                    }
                    if (nm.history.image) e.history=nm.history;
                    if (nm.depth.image) { e.depth=nm.depth; e.depth_x=e.depth_y=0; }   // (NRSpatialCompression: packed)
                    const bool grade=rt->style_grade_active();
                    if (nm.raw) { c.intensity=1; rt->set_style_grade(false); }
                    const uint32_t start=k*steps;
                    if (tail && cut<=start) cur=tail;
                    if (tail && cur!=tail && cut<start+steps) {
                        NetworkSplit part{tail,cut-start,0}; rt->record_engine_split(cur,e,c,part); cur=tail;
                    } else rt->record_engine(cur,e,c);
                    if (nm.raw) rt->set_style_grade(grade);
                },[&](VkCommandBuffer){return cur;});
            },std::move(pair));
        if (!jobs || !jobs->ready) {
            frame_reuse::Stage::pass_input(cmd,sf);
            // (its part taken: its NR runs in the group at the last member's call - counted as run; else the group breaks)
            const bool added=jobs && jobs->members.size()==size_t(age->group_index)+1u;
            if (added) age->group_counted.push_back(call_layer); else group_broken(age);
            reuse_state=added?1u:2u; reuse_share=-1.f; reuse_note_ui=added?std::string():std::string("Waiting for the other frame reuse layers");
            return true;
        }
        age->group_counted.clear();   // (the group runs: its members stay counted as run)
    }
    uint32_t timed_passes = 0, carried_passes = 0;   // (carried: second parts' pairs, written into the next slot)
    std::map<VkCommandBuffer, uint32_t> part_at;   // (parts 3..: their pairs in part_timing)
    // NR_DIAG_EXPOSURE: the game's exposure and the frame before NR (before the stage's own transitions).
    diag_begin(rs, rf, engine.reset);
    if (exposure)
        diag_copy(cmd, 0, exposure->image, exposure->format, 1, 1, exposure->usage,
                  exposure->before, exposure->before_stage, exposure->before_access);
    diag_copy(cmd, 1, colour.image, colour.format, colour.width, colour.height, colour.usage, colour.before,
              colour.before_stage, colour.before_access);
    // RenoDX's NR screenshot. The final picture before and after NR: the presented frame on the ReShade route,
    // OptiScaler's finished picture on its route (NR moved there for the capture, nr_pe_optifix.cpp; `clean`: no NR
    // ran on it inline). The model's input and output: the last pass's, after it ran.
    shot_poll();
    std::unique_ptr<Shot> capture;
    const bool final_frame = rf.present != 0 || rf.finished || rf.capture_at;
    if (!shot && rs.nr_enabled && !nr::frame_pair::Observation::current && screenshot::wants_final() && final_frame && rf.clean) {
        if (!screenshot::readable(colour.format)) {
            screenshot::fail("unsupported_present", "the frame's format cannot be read back");
        } else if ((colour.usage && !(colour.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) ||
                   (output.usage && !(output.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT))) {
            screenshot::fail("unsupported_present", "the frame cannot be copied (no transfer use)");
        } else if (!(capture = shot_prepare(colour.width, colour.height, colour.format))) {
            screenshot::abandon("allocation_failed", "the readback buffers could not be allocated");
        } else {
            // HDR stays HDR: PQ codes as they are, scRGB (1.0 = 80 nits) encoded to PQ; SDR as display codes. The
            // Present path knows the swap chain's encoding; OptiScaler's finished picture is the back buffer, where a
            // float format is scRGB (DXGI's only float encoding) and 10 bits are PQ when OptiScaler judged it HDR.
            const bool pq = colour.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 ||
                            colour.format == VK_FORMAT_A2R10G10B10_UNORM_PACK32;
            const bool linear = colour.format == VK_FORMAT_R16G16B16A16_SFLOAT ||
                                colour.format == VK_FORMAT_R32G32B32A32_SFLOAT ||
                                colour.format == VK_FORMAT_B10G11R11_UFLOAT_PACK32 ||
                                colour.format == VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;
            capture->pair.hdr_mode = rf.present ? (rf.present == 2 ? 2 : rf.present == 3 ? 1 : 0)
                                                : linear ? 1 : pq && rf.hdr_flag ? 2 : 0;
            capture->pair.linear_unit_nits = 80.0f;
            // A frame inside the game's pipeline (Vulkan / D3D11 games, the frame NR runs on): read as the stage reads
            // it. Relative linear light (before the game's tone mapping) has no nits: shown with 1.0 = 80 nits.
            const char* units = "";
            if (!rf.present && !rf.finished && rf.capture_at) {
                const renodx::FrameUnits u = renodx::frame_units(rf.settings, colour.format, rf.hdr_flag);
                capture->pair.hdr_mode = u.mode;
                if (u.mode == 1 && u.unit_nits > 0.f) capture->pair.linear_unit_nits = u.unit_nits;
                units = u.mode == 1 ? (u.unit_nits > 0.f ? "\nlinear_units=absolute" : "\nlinear_units=relative-shown-as-80-nits")
                                    : u.mode == 2 ? "\nlinear_units=pq" : "\nlinear_units=display-codes";
            }
            const bool mid = !rf.present && !rf.finished && rf.capture_at;
            capture->pair.meta = std::string("path=") + (rf.present ? "present" : rf.capture_at ? rf.capture_at : "optiscaler-finished-picture") +
                                 (mid ? "\ncomparison=frame-nr-runs-on-before-after-nr" : "\ncomparison=final-picture-before-after-nr") +
                                 units + "\nstack=" + std::to_string(passes) +
                                 "\nwidth=" + std::to_string(colour.width) + "\nheight=" + std::to_string(colour.height) +
                                 "\nsource_format=" + std::to_string(int(colour.format)) +
                                 "\nhdr_mode=" + std::to_string(capture->pair.hdr_mode) + "\n";
            shot_copy(cmd, *capture, colour.image, colour.before, colour.before_stage, colour.before_access, 0);
        }
    } else if (screenshot::armed() && !rs.nr_enabled) {
        screenshot::fail("nr_disabled", "enable NR before taking a comparison");
    }
    const bool model_capture = !shot && !capture && rs.nr_enabled && screenshot::wants_model();
    // Frame reuse: the frame it hands the stage (an anchored copy, its guides: two frames' vectors after a rebuilt frame)
    // (made in the try below: a frame reuse that cannot be made is a failure, shown)
    frame_reuse::Stage* reuse = nullptr;
    // switched off: what its frame before left runs once this frame's timing began (its second part's timestamps go into
    // this recording's slot, reset there), then the stage goes
    std::unique_ptr<frame_reuse::Stage> reuse_going;
    if (!rs.frame_reuse) {   // switched off (NR Control, live): the stage and its memory go; on again starts afresh
        if (entry.reuse) {
            log("[nr] frame reuse switched off: its %llu MiB go once the GPU is done with them",
                (unsigned long long)(entry.reuse->image_bytes() >> 20));
            reuse_going = std::move(entry.reuse);
        }
        entry.reuse_note.clear(); entry.reuse_said.clear(); entry.reuse_failed.clear(); entry.reuse_ui.clear();
    }
    const renodx::StageFrame* reuse_frame = nullptr;
    // Frame reuse's even frames: the recording the network goes on in after its split (the stage's second part), where
    // (the share of the steps of every pass together), and the recording in use now
    frame_reuse::Stage::Split reuse_split{};
    VkCommandBuffer net_cmd = cmd;
    uint32_t net_steps = 0, net_cut = 0;
    ReuseCuts reuse_cuts;
    // Unidirectional frame reuse with a stack (uni_stacked; `stacked_run`: this frame): pass 1 on the entry's own runtime
    // (`one`) inside the frame reuse stage - `stage` is set to it alone - and passes 2.. after it on every shown frame (the
    // entry's `rest`, its pass k the stack's pass k + 1) on the layer's network. `net_stage`: the stage whose pass runs.
    bool stacked_run = false;
    // (split with one pass beside a layer sharing its network's memory: its one pass on `one`, an arena of its own)
    bool own_run = false;
    renodx::Stage* net_stage = &stage;
    const renodx::Stage::Network network = [&](uint32_t k, const ColourFrame& proxy, const ColourFrame& neural, bool reset) {
        Runtime* const rt = (stacked_run && k == 0) || own_run ? entry.one.get() : runtime;   // (own: every pass - one for unidirectional)
        EngineFrame e = engine;
        e.colour = proxy;
        e.target = neural;
        e.reset = reset;
        e.feature = pass_feature(k);
        if (reuse_frame) {
            const renodx::StageFrame& f = *reuse_frame;
            e.motion = f.motion; e.motion_x = f.motion_x; e.motion_y = f.motion_y;
            e.motion_scale_x = f.motion_scale_x; e.motion_scale_y = f.motion_scale_y;
            if (f.motion.image != engine.motion.image) {   // (the game's own: its allocation's extent, as read above)
                e.motion_texture_width = f.motion.width; e.motion_texture_height = f.motion.height;
            }
            e.depth = f.depth; e.depth_x = f.depth_x; e.depth_y = f.depth_y;
        }
        // Interleaved: the history the stage made for this pass (one frame old, the frame's own vectors)
        const renodx::Stage::NetworkMotion nm = net_stage->network_motion();
        if (nm.use) {
            e.motion = nm.motion;
            e.motion_scale_x = e.motion_scale_y = 1.0f;
            e.motion_texture_width = nm.motion.width; e.motion_texture_height = nm.motion.height;
            e.motion_x = e.motion_y = 0;
        }
        if (nm.history.image) e.history = nm.history;
        if (nm.depth.image) { e.depth = nm.depth; e.depth_x = e.depth_y = 0; }   // (NRSpatialCompression: the packed grid's)
        const bool time_net = timed && timed_passes < kStagePairs;
        Controls controls = pass_controls(k);
        // Frame reuse: a history two frames old (after a rebuilt frame) is followed half as strongly (N frames old:
        // 1 / N - the unidirectional stage)
        if (reuse_frame && reuse->gap() >= 2)
            controls.history_strength = (1.0f / float(reuse->gap())) * (controls.history_strength >= 0.f ? controls.history_strength : 1.f);
        // Interleaved composes the passes itself: the network's own output, no Intensity compose, no grade (the Style
        // stays: the network takes it as an input too)
        if (nm.raw) { controls.intensity = 1.0f; rt->set_style_grade(false); }
        if (time_net) controls.network_timestamp = [&](VkCommandBuffer c, bool begin) {
            // (parts run now - PresentPieces: each part a pair of this recording's slot, as a pass's)
            for (uint32_t r = 0; !reuse_split.now && r < reuse_split.rest_count; ++r) if (c == reuse_split.rest[r]) {   // (parts 3..: pairs of their own)
                if (!part_timing) return;
                if (begin && !part_at.count(c)) {
                    const uint32_t i = part_next % kPartPairs;
                    if (part_pairs[i].used) return;   // (the ring full: untimed)
                    ++part_next;
                    vkCmdResetQueryPool(c, part_timing, 2 * i, 2);
                    vkCmdWriteTimestamp(c, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, part_timing, 2 * i);
                    part_at[c] = i;
                    part_pairs[i] = {true, call_layer, layer_gen[call_layer], stage_recorded + 2 + r + kStageSlots};
                } else if (!begin) {
                    if (const auto it = part_at.find(c); it != part_at.end())
                        vkCmdWriteTimestamp(c, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, part_timing, 2 * it->second + 1);
                }
                return;
            }
            if (reuse_split.tail && !reuse_split.now && c == reuse_split.tail) {   // a second part: it runs in the next recording, after
                // that one's reset of its slot - its pair goes there (the next stage recording is this layer's alone)
                if (carried_passes >= renodx::kMaxUnlockedPasses) return;
                vkCmdWriteTimestamp(c, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, stage_timing,
                                    ((slot + 1) % kStageSlots) * kStageQueries + kStageCarriedAt + 2 * carried_passes +
                                        (begin ? 0u : 1u));
                if (!begin) ++carried_passes;
                return;
            }
            if (timed_passes >= kStagePairs) return;   // (a long stack in parts: its last pairs untimed)
            vkCmdWriteTimestamp(c, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, stage_timing,
                                base + 2 + 2 * timed_passes + (begin ? 0u : 1u));
            if (!begin) ++timed_passes;
        };
        if (reuse_split.tail) {   // the passes before a cut in the part before it, the one with cuts split, the rest after
            reuse_cuts.pass(k * net_steps, net_steps, net_cmd,
                [&](VkCommandBuffer c) { rt->record_engine(c, e, controls); },
                [&](VkCommandBuffer c, NetworkSplit& s) { rt->record_engine_split(c, e, controls, s); });
        } else {
            rt->record_engine(cmd, e, controls);
        }
        if (nm.raw) rt->set_style_grade(net_switch.file().style_grade);
        if (k == 0) {
            diag_copy(net_cmd, 2, proxy.image, proxy.format, proxy.width, proxy.height, proxy.usage, proxy.after,
                      proxy.after_stage, proxy.after_access);
            diag_copy(net_cmd, 3, neural.image, neural.format, neural.width, neural.height, neural.usage, neural.after,
                      neural.after_stage, neural.after_access);
        }
        // RenoDX's model diagnostic: the last pass's proxy and network output, sRGB previews (not the displayed frame).
        if (model_capture && k + 1 == passes && !shot && proxy.format == neural.format && proxy.width == neural.width &&
            proxy.height == neural.height && screenshot::readable(proxy.format)) {
            if (auto sh = shot_prepare(proxy.width, proxy.height, proxy.format)) {
                sh->pair.model_diagnostic = true;
                sh->pair.hdr_mode = 0;
                sh->pair.meta = std::string("path=") + (rf.present ? "present" : "optiscaler") +
                                "\ncomparison=model-pass-input-output\ndisplay_reference=0"
                                "\nsource=model-proxy-and-neural-output\npng=rgb8-srgb-clipped-preview"
                                "\nencoding=srgb\nunits=model-proxy-relative"
                                "\nstage=before-look-transfer-and-game-tonemap"
                                "\nexcluded=look,transfer,pedestal,game-upscale,game-tonemap,UI"
                                "\ninput_includes_previous_stack_passes=" + std::string(k ? "1" : "0") +
                                "\nstack_pass=" + std::to_string(k + 1) + "\nstack=" + std::to_string(passes) +
                                "\nwidth=" + std::to_string(proxy.width) + "\nheight=" + std::to_string(proxy.height) +
                                "\nsource_format=" + std::to_string(int(proxy.format)) + "\n";
                shot_copy(net_cmd, *sh, proxy.image, proxy.after, proxy.after_stage, proxy.after_access, 0);
                shot_copy(net_cmd, *sh, neural.image, neural.after, neural.after_stage, neural.after_access, sh->bytes);
                shot_recorded(net_cmd, std::move(sh));
            } else {
                screenshot::abandon("allocation_failed", "model diagnostic readback buffers could not be allocated");
            }
        }
    };
    if (reuse_going) { reuse_going->flush(cmd); retire_stage({}, std::move(reuse_going)); }
    try {
        // even frames at the Present while it is the only NR layer running (another layer's network between a frame's
        // two parts could take the scratch memory the second part continues from)
        // (unidirectional: nothing shown late - frame generation and HUD FIX as without frame reuse; its network is in
        // parts at every Present, so no other NR layer may run at it)
        const bool uni = frame_reuse::mode_uni(rs.frame_reuse_mode);
        // (single-frame: its network whole inside the frame - nothing of it left in the network's memory between frames)
        const bool single = rs.frame_reuse_mode == 2u;
        // (with a stack: pass 1's run in parts in an arena of its own - no other layer's network can reach it)
        const bool stacked = uni && renodx::uni_stacked(rs);
        const bool multiple = frame_pair::PresentAge::active ? frame_pair::PresentAge::active->multiple : chain_active(std::chrono::steady_clock::now());
        // (split with one pass beside another layer working in its network's memory: its run in parts on an arena of its own;
        // Bidirectional's run in parts too, not the chain's last nor a group's member: a later layer's network on the same
        // memory would overwrite the scratch its second part continues from at the next Present - all its passes there)
        const bool bidi_own = rs.frame_reuse && !uni && rs.frame_reuse_mode == 0u && multiple && !frame_pair::PresentAge::terminal() &&
                              !(age && age->gathering()) && (age || uni_memory_shared(runtime));   // (the Present's plan: a layer after it)
        const bool own_split = (uni && !single && !stacked && multiple && uni_memory_shared(runtime)) || bidi_own;
        if (!stacked && !own_split && entry.one && !(age && age->gathering() && !age->group_whole && age->group_followed))
            retire_one(entry.one);
        // (unidirectional shows nothing late: at every placement - at the Present, on the upscaler's output, and on its
        // input: jittered there, the edits carried along the game's vectors as NR's own history reads them)
        const bool uni_placed = uni;
        const char* blocked = !rf.present && !uni_placed ? frame_reuse::placement
            : rf.present && rs.present_guides==2 ? frame_reuse::guides_off
            : !uni && age && age->interleaved_conflict ? frame_reuse::interleaved   // (unidirectional: nothing late)
            : uni && multiple && age && age->gathering() ? frame_reuse::uni_between
            : (!uni && multiple && !frame_pair::PresentAge::terminal() && !frame_pair::PresentAge::isolated()) ? frame_reuse::chain_busy
            : uni ? nullptr
            : g_frame_generation.load(std::memory_order_acquire) == 2 ? g_fg_reason.load(std::memory_order_relaxed)
            : g_hud_fix.load(std::memory_order_relaxed) ? frame_reuse::hud_unsynced : nullptr;
        bool delayed_now = false;   // (frames_delayed: this Present's)
        // The stacked arrangement's pass-1 runtime, before the frame reuse stage: when it cannot be made, frame reuse
        // cannot run (said as its other failures are, tried again a second later) - nothing in its place
        if ((stacked || own_split) && rs.frame_reuse && !blocked && entry.reuse_failed.empty() && rs.nr_enabled && c.enabled && c.apply_model) {
            std::string why;
            if (!first_pass_runtime(entry.one, entry.one_of, !single, &why)) {
                entry.reuse_failed = std::string(single ? "pass 1's network: " : "pass 1's own network memory: ") + why;
                entry.alloc_retry_after = std::chrono::steady_clock::now() + std::chrono::seconds(1);
                log("[nr] frame reuse (unidirectional, stacked passes): pass 1's network could not be made: %s "
                    "(retrying after one second)", why.c_str());
            }
        }
        // (SDR: the frame in display codes - frame reuse's rules are in codes; an HDR frame is linear or PQ)
        if (rs.frame_reuse)
            // (linear HDR - the rules on a PQ-coded copy - as the RenoDX stage reads the frame: scRGB at the Present, before /
            // after the upscaler its format, HDR flag and NRSourceEncoding)
            reuse = reuse_stage(cmd, entry, sf, rs, neutral, blocked,
                                rf.present ? rf.present == 3 : renodx::frame_units(rs, sf.colour.format, rf.hdr_flag).mode == 1u);
        if (reuse && entry.reuse_epoch!=(jobs?jobs->epoch:0)) {
            reuse->reset(); entry.reuse_epoch=jobs?jobs->epoch:0;
        }
        reuse_state = !rs.frame_reuse ? 0u : reuse ? 1u : 2u;
        reuse_note_ui = reuse_state == 2u ? entry.reuse_ui : std::string();
    if (age && age->gathering() && reuse_state==2) age->group_reason=entry.reuse_ui;
        reuse_share = reuse_state == 1u ? entry.reuse_share : -1.f;
        stacked_run = stacked && reuse && entry.one && entry.rest;
        own_run = own_split && reuse && entry.one;
        if (reuse && own_split != entry.own_split) {   // (the memory its parts run in changes: what waits runs, then afresh)
            if (reuse->pending()) { reuse->flush(cmd); nr::gpu::split_runs_abandoned.fetch_add(1, std::memory_order_acq_rel); }
            reuse->reset();
            if (own_split) log("[nr] frame reuse (%s): another NR layer works in this network's memory - its parts run on an "
                               "activation arena of their own", uni ? "unidirectional, split" : "Bidirectional, with a layer after it");
        }
        entry.own_split = own_split;
        if (((stacked && !stacked_run) || (own_split && !own_run)) && reuse && rs.nr_enabled && c.enabled && c.apply_model) {
            // (never pass 1 in parts on the layer's own memory with passes 2.. between them: the frame as it came)
            frame_reuse::Stage::pass_input(cmd, sf);
        } else if (reuse && rs.nr_enabled && c.enabled && c.apply_model) {
            // the passes' features this recording (their history slots: carried when the GPU skips the network); the
            // GPU's choice of the history weight after a GPU-decided frame (the runtime's hook, this recording only)
            const auto paired=[&](VkCommandBuffer& c,renodx::StageFrame* o,renodx::StageFrame& e,VkCommandBuffer tail,float share){
                return jobs->record_pair(c,o,e,tail,share);
            };
            const frame_reuse::Stage::Result r = jobs && age->paired ? reuse->record_batch(cmd,sf,paired) : reuse->record(cmd, sf, [&](VkCommandBuffer, const renodx::StageFrame& f) {
                if (jobs) {
                    const auto part=reuse->split();
                    return jobs->record(cmd,f,part.tail,part.tail?part.share:1.f,reuse->gap());
                }
                reuse_frame = &f;
                reuse_split = reuse->split();
                net_cmd = cmd;
                uint32_t n = 0;
                if (reuse_split.tail) {
                    // (the stacked arrangement: pass 1 alone, on its own runtime)
                    net_steps = (stacked_run || own_run ? entry.one.get() : runtime)->network_steps();
                    const uint32_t total = (stacked_run ? 1u : std::max(1u, passes)) * net_steps;
                    net_cut = uint32_t(std::lround(double(reuse_split.share) * total));
                    reuse_cuts.make(reuse_split, total);
                    n = stage.record_split(cmd, f, network, [&](VkCommandBuffer) { return net_cmd; });
                } else {
                    n = stage.record(cmd, f, network);
                }
                reuse_frame = nullptr;
                reuse_split = {};
                net_cmd = cmd;
                return n;
            }, {});
            // (its network in parts - PresentPieces: the stage ended in the host's last part, the rest of this run goes there)
            if (r.last) { cmd = r.last; piece_last = r.last; }
            if (jobs) {
                age->group_written=r.ok; age->group_share=entry.reuse_share;
                if (entry.reuse_frames==118 && r.completed)
                    log("[nr] frame reuse anchor: %u network calls across %u layers",r.network_calls,unsigned(jobs->members.size()));
            }
            if (!r.ok) {
                reuse_state=2;
                reuse_note_ui=entry.reuse_ui=age && !age->group_reason.empty() ? age->group_reason : frame_reuse::anchor_error;
                if(age)age->group_reason=entry.reuse_ui;
                log("[nr] frame reuse: %s",entry.reuse_ui.c_str());
            } else if (stacked_run) {
                // the stacked arrangement's passes 2..: on the frame the stage shows, in place, whole, on the layer's
                // network every frame (their own histories; NRChainedHistory off: restarted every frame, as in a stack)
                renodx::StageFrame shown = sf;
                ColourFrame& o = shown.output;
                o.before = o.after; o.before_stage = o.after_stage; o.before_access = o.after_access;
                shown.colour = o;
                net_stage = entry.rest.get();
                entry.rest->record(cmd, shown, [&](uint32_t k, const ColourFrame& proxy, const ColourFrame& neural, bool reset) {
                    network(k + 1, proxy, neural, reset || !rs.chained_history);
                });
                net_stage = &stage;
            }
            delayed_now = r.shown_late != 0;
            if (delayed_now) g_frames_delay.store(r.shown_late, std::memory_order_relaxed);
            if (auto* a=frame_pair::PresentAge::active)a->next_frames+=r.next_late;
            if (delayed_now) frame_pair::PresentAge::record(r.shown_late);
            // NR Control's share of frames with NR: over windows of 60 frames (the GPU's counters, read a frame late)
            if ((entry.reuse_frames + 1) % 60 == 0) {
                const frame_reuse::Stage::Stats st = reuse->stats();
                if (st.frames > entry.reuse_window.frames)
                    entry.reuse_share = float(double(st.computed - entry.reuse_window.computed) / double(st.frames - entry.reuse_window.frames));
                entry.reuse_window = st;
            }
            if (++entry.reuse_frames == 120 || entry.reuse_frames % 600 == 0) {   // (early once: it runs at all)
                const frame_reuse::Stage::Stats st = reuse->stats(), d{st.frames - entry.reuse_logged.frames,
                    st.computed - entry.reuse_logged.computed, st.planned - entry.reuse_logged.planned};
                log("[nr] feature #%u: frame reuse, last %llu frames: NR on %llu, rebuilt %llu", unsigned(engine.feature),
                        (unsigned long long)d.frames, (unsigned long long)d.computed, (unsigned long long)(d.frames - d.computed));
                entry.reuse_logged = st;
            }
        } else if (rs.frame_reuse && !reuse) {
            frame_reuse::Stage::pass_input(cmd, sf);
        } else {
            if (reuse) { reuse->flush(cmd); reuse->reset(); }   // NR off for this frame: the next frame with NR starts afresh
            else if (entry.reuse) entry.reuse->flush(cmd);      // paused (no vectors / depth): what waits runs first
            stage.record(cmd, sf, network);
        }
        if (rf.present)
            g_frames_delayed_ms.store((delayed_now || (frame_pair::PresentAge::active && frame_pair::PresentAge::active->frames)) ? std::max<int64_t>(1, std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch()).count()) : 0,
                                      std::memory_order_relaxed);
        renodx_facts = stage.facts();
        renodx_facts_known = true;
        diag_copy(cmd, 4, output.image, output.format, output.width, output.height, output.usage, output.after,
                  output.after_stage, output.after_access);
        diag_end(cmd);
        if (capture) {
            shot_copy(cmd, *capture, output.image, output.after, output.after_stage, output.after_access, capture->bytes);
            shot_recorded(cmd, std::move(capture));
        }
        if (timed) {
            vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, stage_timing, base + 1);
            stage_slot_passes[slot] = timed_passes;
            stage_slot_layer[slot] = call_layer;
            stage_slot_gen[slot] = layer_gen[call_layer];
            ++stage_recorded;
            stage_slot = (slot + 1) % kStageSlots;
            read_stage_timing();   // (the oldest recording's, in the slot the next one takes)
            stage_slot_carried[stage_slot] = carried_passes;
            // (the next slot's carried range, reset here - before the second part recorded now runs, wherever it runs)
            if (carried_passes)
                vkCmdResetQueryPool(cmd, stage_timing, stage_slot * kStageQueries + kStageCarriedAt, 2 * carried_passes);
        }
        stage_avg[call_layer].renodx_timed = timed;
    } catch (const std::exception& x) {
        if (capture) {   // its pre-NR copy may be in the command buffer: kept until the session goes
            screenshot::abandon("failed", "RenoDX-style processing failed during the capture");
            shots_out.push_back(std::move(capture));
        }
        status = std::string("RenoDX-style processing failed: ") + x.what();
        failed = true;
        log("[nr] %s", status.c_str());
        return false;
    }
    return true;
}

// ---- wilsjo2 layers of the ReShade route (nr_wilsjo2_flow.hpp) ---------------------------------------------------------
namespace {
VkFormat w2_storage_twin(VkFormat f) {   // a format the stage can store into: an sRGB one's UNORM twin (same bytes)
    switch (f) {
        case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
        case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
        case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return VK_FORMAT_A8B8G8R8_UNORM_PACK32;
        default: return f;
    }
}
// The format the stage works a frame of format `f` in: `f` or its sRGB twin when the stage can store into it (sampled +
// storage); else a wider format holding every value of `f`, copied in and back by blits (`*blit`; 0.0.7's ReShade
// route went through such an intermediate with a blit, Transfer::DirectBlit) - when `f` can be blitted from and into.
// UNDEFINED: neither.
VkFormat w2_work_format(VkPhysicalDevice physical, VkFormat f, bool* blit) {
    const auto has = [physical](VkFormat x, VkFormatFeatureFlags need) {
        VkFormatProperties fp{};
        vkGetPhysicalDeviceFormatProperties(physical, x, &fp);
        return (fp.optimalTilingFeatures & need) == need;
    };
    const VkFormatFeatureFlags work = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    *blit = false;
    const VkFormat twin = w2_storage_twin(f);
    if (has(twin, work)) return twin;
    VkFormat wide = VK_FORMAT_R32G32B32A32_SFLOAT;   // any other colour format's values
    switch (f) {
        case VK_FORMAT_B10G11R11_UFLOAT_PACK32: case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32: case VK_FORMAT_R16G16B16_SFLOAT:
            wide = VK_FORMAT_R16G16B16A16_SFLOAT;
            break;
        case VK_FORMAT_R5G6B5_UNORM_PACK16: case VK_FORMAT_B5G6R5_UNORM_PACK16: case VK_FORMAT_R5G5B5A1_UNORM_PACK16:
        case VK_FORMAT_B5G5R5A1_UNORM_PACK16: case VK_FORMAT_A1R5G5B5_UNORM_PACK16: case VK_FORMAT_R4G4B4A4_UNORM_PACK16:
        case VK_FORMAT_B4G4R4A4_UNORM_PACK16: case VK_FORMAT_A4R4G4B4_UNORM_PACK16: case VK_FORMAT_A4B4G4R4_UNORM_PACK16:
        case VK_FORMAT_R8G8B8_UNORM: case VK_FORMAT_B8G8R8_UNORM:
            wide = VK_FORMAT_R8G8B8A8_UNORM;
            break;
        case VK_FORMAT_R16G16B16_UNORM:
            wide = VK_FORMAT_R16G16B16A16_UNORM;
            break;
        default:
            break;
    }
    if (!has(f, VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT) ||
        !has(wide, work | VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT))
        return VK_FORMAT_UNDEFINED;
    *blit = true;
    return wide;
}
bool w2_unorm(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_A8B8G8R8_UNORM_PACK32:
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_A2R10G10B10_UNORM_PACK32: case VK_FORMAT_R16G16B16A16_UNORM:
            return true;
        default:
            return false;
    }
}
void w2_layout(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = from; b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &b);
}
void w2_everything(VkCommandBuffer cmd) {
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, nullptr,
                         0, nullptr);
}
}  // namespace

Session::Impl::W2Surface* Session::Impl::w2_make(VkCommandBuffer cmd, VkFormat f, uint32_t w, uint32_t h) {
    if (!handles.device || !handles.physical || !f || !w || !h) return nullptr;
    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(handles.physical, f, &fp);
    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    if ((fp.optimalTilingFeatures & need) != need) return nullptr;
    if (!w2_mem_known) { vkGetPhysicalDeviceMemoryProperties(handles.physical, &w2_mem); w2_mem_known = true; }
    auto* x = new W2Surface{};
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D; ii.format = f; ii.extent = {w, h, 1}; ii.mipLevels = 1; ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT; ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
               VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (vkCreateImage(handles.device, &ii, nullptr, &x->image) != VK_SUCCESS) { x->image = VK_NULL_HANDLE; w2_destroy(x); return nullptr; }
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(handles.device, x->image, &req);
    uint32_t type = ~0u;
    for (uint32_t i = 0; i < w2_mem.memoryTypeCount; ++i)
        if ((req.memoryTypeBits & (1u << i)) && (w2_mem.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            type = i;
            break;
        }
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size; ai.memoryTypeIndex = type;
    {
        nr::vram::Scope tag(nr::vram::kWilsjo2);
        if (type == ~0u || vkAllocateMemory(handles.device, &ai, nullptr, &x->memory) != VK_SUCCESS) {
            x->memory = VK_NULL_HANDLE;
            w2_destroy(x);
            return nullptr;
        }
    }
    if (vkBindImageMemory(handles.device, x->image, x->memory, 0) != VK_SUCCESS) { w2_destroy(x); return nullptr; }
    x->format = f; x->w = w; x->h = h;
    w2_layout(cmd, x->image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    return x;
}

namespace {
// SessionW2Io's split (frame reuse's even frames): the network's steps before `cut` in the recording it began in, the rest
// in `tail` (with everything the flow records after them)
struct W2IoSplit { VkCommandBuffer tail; uint32_t cut, steps; ReuseCuts cuts{}; };
// The flow's route inside the session (the ReShade route's wilsjo2 layers): our surfaces GENERAL throughout, the frame
// moved to GENERAL for the run and back after, the guides read in their layouts, the stage on the session's device and
// the network through the session's runtime, network-only (Session::Impl::wilsjo2_runtime).
class SessionW2Io final : public nr::wilsjo2::FlowIo {
public:
    using Impl = Session::Impl;
    // Frame reuse's even frames (Impl::W2Reuse): the network split at `cut` of all its passes' steps; from there on this
    // flow records into the stage's second part (`cmd_` is the caller's: the copy back after the flow follows it).
    // `history`: the network's history strength in its place (frame reuse: a history two frames old), < 0 the layer's.
    SessionW2Io(Impl& s, VkCommandBuffer& cmd, const ColourFrame& target, const EngineFrame& engine, const Controls& net,
                const nr::wilsjo2::Settings& settings, uint64_t feature, bool estimate,
                W2IoSplit split = W2IoSplit{VK_NULL_HANDLE, 0, 0}, float history = -1.f, bool asi = false,
                uint32_t first_pass = 0)
        : s_(s), cmd_(cmd), target_(target), engine_(engine), net_(net), settings_(settings), feature_(feature),
          estimate_(estimate), split_(split), history_(history), asi_(asi), first_pass_(first_pass) {
        target_now_ = target.before;
    }
    nr::wilsjo2::Surf target() { return {&target_}; }
    nr::wilsjo2::Surf depth() { return engine_.depth.image ? nr::wilsjo2::Surf{&engine_.depth} : nr::wilsjo2::Surf{}; }
    // the game's exposure (the .asi's FrameReuse run; an outside image, read in its layout as the guides are)
    void set_exposure(const ColourFrame& e) { exposure_ = e; }
    nr::wilsjo2::Surf exposure() { return exposure_.image ? nr::wilsjo2::Surf{&exposure_} : nr::wilsjo2::Surf{}; }
    nr::wilsjo2::Surf motion() { return engine_.motion.image ? nr::wilsjo2::Surf{&engine_.motion} : nr::wilsjo2::Surf{}; }

    nr::wilsjo2::Surf make(nr::wilsjo2::Fmt format, uint32_t w, uint32_t h, bool) override {
        VkFormat f = target_.format;
        switch (format) {
            case nr::wilsjo2::Fmt::kFrame: break;
            case nr::wilsjo2::Fmt::kHalf: f = VK_FORMAT_R16G16B16A16_SFLOAT; break;
            case nr::wilsjo2::Fmt::kR32F: f = VK_FORMAT_R32_SFLOAT; break;
            case nr::wilsjo2::Fmt::kRG32F: f = VK_FORMAT_R32G32_SFLOAT; break;
            case nr::wilsjo2::Fmt::kF32: f = VK_FORMAT_R32G32B32A32_SFLOAT; break;
            case nr::wilsjo2::Fmt::kRG16F: f = VK_FORMAT_R16G16_SFLOAT; break;
            case nr::wilsjo2::Fmt::kR16F: f = VK_FORMAT_R16_SFLOAT; break;
        }
        return {s_.w2_make(cmd_, f, w, h)};
    }
    void retire(nr::wilsjo2::Surf& x) override {
        auto* p = static_cast<Impl::W2Surface*>(x.h);
        s_.w2_retire(p);
        x = {};
    }
    // (a dynamic resolution) our surfaces may be larger than their pictures
    bool sized() const override { return true; }
    void resize(nr::wilsjo2::Surf x, uint32_t w, uint32_t h) override {
        if (!x || x.h == &target_ || x.h == &engine_.depth || x.h == &engine_.motion || x.h == &exposure_) return;
        auto* p = static_cast<Impl::W2Surface*>(x.h);
        if (w < p->w || h < p->h) { p->pw = w; p->ph = h; } else { p->pw = p->ph = 0; }
    }
    void use(nr::wilsjo2::Surf x, nr::wilsjo2::Access) override {
        if (x.h == &target_ && target_now_ != VK_IMAGE_LAYOUT_GENERAL) {
            w2_layout(cmd_, target_.image, target_now_, VK_IMAGE_LAYOUT_GENERAL);
            target_now_ = VK_IMAGE_LAYOUT_GENERAL;
        }
    }
    bool record(const Recorder& fn) override {
        if (!s_.w2_stage) return false;
        const ImageOf image_of = [&](nr::wilsjo2::Surf x) {
            nr::wilsjo2::Image i;
            if (!x) return i;
            if (x.h == &target_) {
                i.image = target_.image; i.format = target_.format; i.width = target_.width; i.height = target_.height;
                i.layout = target_now_;
                // (a dynamic resolution: the frame in the .asi's copy made for a range of sizes - run_after narrowed it)
                if (target_.image_width > target_.width || target_.image_height > target_.height) {
                    i.extent_w = std::max(target_.image_width, target_.width);
                    i.extent_h = std::max(target_.image_height, target_.height);
                }
            } else if (x.h == &engine_.depth || x.h == &engine_.motion || x.h == &exposure_) {
                const ColourFrame& g = *static_cast<const ColourFrame*>(x.h);
                i.image = g.image; i.format = g.format; i.width = g.width; i.height = g.height; i.layout = g.before;
            } else {
                const auto* p = static_cast<const Impl::W2Surface*>(x.h);
                i.image = p->image; i.format = p->format; i.width = p->w; i.height = p->h; i.layout = VK_IMAGE_LAYOUT_GENERAL;
                if (p->pw && p->ph) { i.extent_w = p->w; i.extent_h = p->h; i.width = p->pw; i.height = p->ph; }   // (a dynamic resolution)
            }
            return i;
        };
        // one stage recording a call (its descriptor sets and views by recording: a frame with many passes needs more
        // sets than one recording's pool holds)
        bool ok = false;
        try {
            ok = fn(cmd_, *s_.w2_stage, image_of);
        } catch (const std::exception& e) {
            log("[nr] wilsjo2 (ReShade route): %s", e.what());
            ok = false;
        }
        s_.w2_stage->end_recording();
        return ok;
    }
    bool has(nr::wilsjo2::Mode mode) const override { return s_.w2_stage && s_.w2_stage->has(mode); }
    bool has_fast() const override { return !s_.w2_stage || s_.w2_stage->has_fast(); }
    bool has_il() const override { return !s_.w2_stage || s_.w2_stage->has_il(); }
    bool style_graded() const override { return s_.net_switch.file().style_grade; }
    bool style_grade_accelerated() const override {
        return s_.net_switch.file().style_grade && s_.net_switch.file().style_grade_accel && s_.grade_accel_gpu();
    }
    bool stage_failed() const override { return !s_.w2_stage; }
    nr::wilsjo2::PassReady pass(uint32_t, const nr::wilsjo2::PassControls&, uint32_t, uint32_t) override {
        return nr::wilsjo2::PassReady::kReady;   // the network runtime is made before the recording (wilsjo2_prepare)
    }
    void release_passes(size_t from) override {
        for (uint32_t k = uint32_t(from) + first_pass_; k < nr::wilsjo2::kMaxPasses; ++k)
            s_.release_everywhere(Impl::stack_feature(feature_, k));
    }
    int network(const nr::wilsjo2::NetCall& c) override {
        ColourFrame in = frame_of(c.input), out = frame_of(c.output);
        EngineFrame e = engine_;
        e.colour = in;
        e.target = out;
        e.reset = c.reset;
        e.feature = Impl::stack_feature(feature_, c.pass + first_pass_);   // (the stacked arrangement's passes 2..: one on)
        if (c.history) e.history = frame_of(c.history);   // Interleaved: the history it made for this pass (GENERAL)
        if (c.depth.h && c.depth.h != &engine_.depth) {   // peripheral compression: the packed guides at the model extent
            e.depth = frame_of(c.depth);
            e.motion = frame_of(c.motion);
            e.depth_x = e.depth_y = e.motion_x = e.motion_y = 0;
            e.motion_texture_width = e.motion.width; e.motion_texture_height = e.motion.height;
            e.motion_scale_x = c.motion_rect.width ? c.mv_x / float(c.motion_rect.width) : c.mv_x;
            e.motion_scale_y = c.motion_rect.height ? c.mv_y / float(c.motion_rect.height) : c.mv_y;
        }
        // Otherwise the route's own scales (normalized screen units, at any model extent), as this route ran them - an
        // .asi layer's as the .asi's flow hands them to the model (NetCall.mv_x over the vectors' region,
        // nr_dlssnr_model.cpp normalized_mv_scale): the two routes of one layer the same
        else if (asi_) {
            const uint32_t mw = c.motion_rect.width ? c.motion_rect.width : e.motion_texture_width;
            const uint32_t mh = c.motion_rect.height ? c.motion_rect.height : e.motion_texture_height;
            e.motion_scale_x = mw ? c.mv_x / float(mw) : c.mv_x;
            e.motion_scale_y = mh ? c.mv_y / float(mh) : c.mv_y;
        }
        Controls k = net_;
        k.intensity = c.controls.intensity;
        k.style = int(c.controls.style);
        k.local_structure = c.controls.local_structure;
        k.local_tone = c.controls.local_tone;
        k.skin_structure = c.controls.skin_structure;
        k.automatic_mask = c.controls.auto_mask;
        k.noise_every_frame = c.noise_every_frame;
        k.reversible_mode = int(c.proxy_curve);
        k.model_capture_allowed = c.last;
        k.history_strength = history_ >= 0.f ? history_ : settings_.history_strength;
        k.pre_history = settings_.pre_history;
        k.seed_fixed = !c.noise_every_frame;   // (a wilsjo2 layer's NoiseEveryFrame off: the same seed always)
        try {
            if (e.motion.image && split_.tail) {   // frame reuse's parts: the passes before a cut in the part before it
                split_.cuts.pass(c.pass * split_.steps, split_.steps, cmd_,
                    [&](VkCommandBuffer x) { s_.runtime->record_engine(x, e, s_.capture_controls(k)); },
                    [&](VkCommandBuffer x, NetworkSplit& s) { s_.runtime->record_engine_split(x, e, s_.capture_controls(k), s); });
            } else if (e.motion.image) {
                // Interleaved with a Style / Intensity: the network plain (no Style grade; Intensity 1 came in controls)
                if (c.raw) s_.runtime->set_style_grade(false);
                s_.runtime->record_engine(cmd_, e, s_.capture_controls(k));
                if (c.raw) s_.runtime->set_style_grade(s_.net_switch.file().style_grade);
            } else {
                if (in.image != out.image) {
                    w2_everything(cmd_);
                    VkImageCopy region{};
                    region.srcSubresource = region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                    region.extent = {in.width, in.height, 1};
                    vkCmdCopyImage(cmd_, in.image, VK_IMAGE_LAYOUT_GENERAL, out.image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
                    w2_everything(cmd_);
                }
                if (estimate_) {
                    TemporalFrame t{c.reset, e.feature};
                    s_.runtime->record_temporal(cmd_, out, s_.capture_controls(k), t);
                } else {
                    s_.runtime->record(cmd_, out, s_.capture_controls(k), c.reset);
                }
            }
        } catch (const std::exception& x) {
            log("[nr] wilsjo2 (ReShade route): the network: %s", x.what());
            return 1;
        }
        return 0;
    }
    void passes_begin(const nr::wilsjo2::FlowFacts& x) override {
        s_.w2_facts = x;
        s_.w2_facts.passes += first_pass_;   // (the stacked arrangement's passes 2..: the stack's count, for NR Control)
        s_.w2_facts_known = true;
        s_.w2_fast_passes = x.fast_passes;
        s_.w2_fast_fallback = x.fast_fallback;
        s_.w2_il_missing = x.il_missing;
        s_.w2_spatial_missing = x.spatial_missing;
        s_.w2_fast_fallback_spatial = x.fast_fallback_spatial;
    }
    void spatial_ran(const nr::wilsjo2::SpatialLayout& layout) override {
        s_.w2_spatial = layout;
        s_.w2_spatial_on = true;
    }
    void finish() override {
        if (target_now_ != target_.after) {
            w2_layout(cmd_, target_.image, target_now_, target_.after);
            target_now_ = target_.after;
        }
    }
    void say(const char* text) override { log("[nr] wilsjo2 (ReShade route): %s", text); }

private:
    ColourFrame frame_of(nr::wilsjo2::Surf x) const {
        ColourFrame f{};
        if (!x) return f;
        if (x.h == &target_) {
            f = target_;
            f.before = f.after = target_now_;
            return f;
        }
        if (x.h == &engine_.depth || x.h == &engine_.motion || x.h == &exposure_) return *static_cast<const ColourFrame*>(x.h);
        const auto* p = static_cast<const Impl::W2Surface*>(x.h);
        f.image = p->image; f.format = p->format; f.width = p->w; f.height = p->h;
        if (p->pw && p->ph) { f.image_width = p->w; f.image_height = p->h; f.width = p->pw; f.height = p->ph; }   // (a dynamic resolution)
        f.before = f.after = VK_IMAGE_LAYOUT_GENERAL;
        f.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                  VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        return f;
    }
    Impl& s_;
    VkCommandBuffer& cmd_;
    ColourFrame target_;
    VkImageLayout target_now_;
    EngineFrame engine_;
    ColourFrame exposure_{};
    Controls net_;
    const nr::wilsjo2::Settings& settings_;
    uint64_t feature_;
    bool estimate_;
    W2IoSplit split_;
    float history_;
    bool asi_;
    uint32_t first_pass_;   // the stack's pass this flow's pass 0 is (the stacked arrangement's passes 2..: 1)
};
}  // namespace

void Session::Impl::wilsjo2_release(uint64_t feature) {
    const auto it = w2.find(feature);
    if (it == w2.end()) return;
    // its frame reuse (a wilsjo2 layer's FrameReuse) goes with the GPU's last use of it, as a RenoDX layer's does
    retire_stage({},std::move(it->second.pair_fields.reuse));
    if (it->second.reuse) retire_stage({}, std::move(it->second.reuse));
    retire_one(it->second.one);
    for (nr::wilsjo2::FlowState* flow : {&it->second.flow, &it->second.rest_flow}) {
    nr::wilsjo2::FlowState& o = *flow;
    {   // Passes (fast) Interleaved's surfaces too (the flow's il_release1, through the surfaces' own retirement)
        VkCommandBuffer none = VK_NULL_HANDLE;
        static const nr::wilsjo2::Settings kNone{};
        SessionW2Io io(*this, none, ColourFrame{}, EngineFrame{}, Controls{}, kNone, feature, false);
        nr::wilsjo2::il_release1(io, o.il1);
    }
    for (W2Surface** x : {reinterpret_cast<W2Surface**>(&o.proxy.h), reinterpret_cast<W2Surface**>(&o.keep.h),
                          reinterpret_cast<W2Surface**>(&o.answer.h), reinterpret_cast<W2Surface**>(&o.scratch.h),
                          reinterpret_cast<W2Surface**>(&o.clamp.h), reinterpret_cast<W2Surface**>(&o.small.h),
                          reinterpret_cast<W2Surface**>(&o.native.h), reinterpret_cast<W2Surface**>(&o.sp_colour.h),
                          reinterpret_cast<W2Surface**>(&o.sp_depth.h), reinterpret_cast<W2Surface**>(&o.sp_motion.h),
                          reinterpret_cast<W2Surface**>(&o.sp_proxy.h), reinterpret_cast<W2Surface**>(&o.sp_answer.h),
                          reinterpret_cast<W2Surface**>(&o.sp_proxy_native.h),
                          reinterpret_cast<W2Surface**>(&o.sp_answer_native.h), reinterpret_cast<W2Surface**>(&o.meter.h),
                          reinterpret_cast<W2Surface**>(&o.exposure.h), reinterpret_cast<W2Surface**>(&o.p_light.h),
                          reinterpret_cast<W2Surface**>(&o.p_light_m.h), reinterpret_cast<W2Surface**>(&o.p_in.h),
                          reinterpret_cast<W2Surface**>(&o.p_out.h), reinterpret_cast<W2Surface**>(&o.p_scratch.h),
                          reinterpret_cast<W2Surface**>(&o.p_clamp.h), reinterpret_cast<W2Surface**>(&o.p_m.h),
                          reinterpret_cast<W2Surface**>(&o.p_state.h), reinterpret_cast<W2Surface**>(&o.small_raw.h),
                          reinterpret_cast<W2Surface**>(&o.small_keep.h), reinterpret_cast<W2Surface**>(&o.classic.h),
                          reinterpret_cast<W2Surface**>(&o.f_in.h), reinterpret_cast<W2Surface**>(&o.f_out.h),
                          reinterpret_cast<W2Surface**>(&o.f_net.h), reinterpret_cast<W2Surface**>(&o.f_ans.h)})
        w2_retire(*x);
    for (nr::wilsjo2::Surf& x : o.fast) w2_retire(*reinterpret_cast<W2Surface**>(&x.h));
    }
    w2_retire(it->second.work); w2_retire(it->second.rest_work); w2_retire(it->second.pq_linear); w2_retire(it->second.pq_result);
    for (uint32_t k = 1; k < nr::wilsjo2::kMaxPasses; ++k) release_everywhere(stack_feature(feature, k));
    w2.erase(it);
}

// The network at the model's extent, network-only (as RenoDX's): the flow shows it the proxy and composes the answer.
bool Session::Impl::wilsjo2_runtime(const Controls& controls, uint32_t w, uint32_t h, VkFormat f, Controls* c) {
    *c = controls;
    c->preprocess = Preprocess{};   // the flow runs [Preprocess] itself, from the frame's light
    c->passes = 1;
    c->per_pass.clear();
    c->enabled = true;
    c->apply_model = true;
    c->debug_view = 0;
    c->show_skin_mask = false;
    const bool ok = ensure_runtime(*c, w, h, f);
    return ok && runtime->takes_target(*c);
}

bool Session::Impl::wilsjo2_prepare(const Session::Wilsjo2Frame& wf, uint64_t feature, uint32_t w, uint32_t h, VkFormat f,
                                    bool guides, const Controls& controls, Controls* net) {
    if (!wf.settings) return false;
    w2_free_retired();
    free_retired_stages();   // (frame reuse's retired stages: a session running wilsjo2 layers only sweeps them here)
    const auto& e = w2[feature];
    uint32_t mw = w, mh = h;
    bool spatial = false;
    nr::wilsjo2::flow_model_extent(*wf.settings, w, h, e.flow, guides, &mw, &mh, &spatial);
    // the network made for the format the flow will show it (its input and answer)
    namespace w2f = nr::wilsjo2;
    const bool prep = wf.preprocess.active() && (!w2_stage || w2_stage->has(w2f::kPrepBack));
    if (wf.hdr && frame_pair::PresentAge::active && frame_pair::PresentAge::active->gathering() &&
        (f==VK_FORMAT_A2B10G10R10_UNORM_PACK32 || f==VK_FORMAT_A2R10G10B10_UNORM_PACK32 || wf.pq)) f=VK_FORMAT_R16G16B16A16_SFLOAT;
    const w2f::Fmt nf = w2f::flow_network_format(*wf.settings, spatial, !w2_stage || w2_stage->has_fast(), prep);
    const VkFormat vf = nf == w2f::Fmt::kHalf ? VK_FORMAT_R16G16B16A16_SFLOAT
                      : nf == w2f::Fmt::kF32 ? VK_FORMAT_R32G32B32A32_SFLOAT : [&] {
                            bool blit = false;
                            const VkFormat x = w2_work_format(handles.physical, f, &blit);
                            return x ? x : w2_storage_twin(f);
                        }();
    return wilsjo2_runtime(controls, mw, mh, vf, net);
}

bool Session::Impl::record_wilsjo2_flow(VkCommandBuffer& cmd, const ColourFrame& colour, const EngineFrame& engine,
                                        const Controls& net, const Session::Wilsjo2Frame& wf, const W2Split* split,
                                        float history, bool rest) {
    if (!wf.settings || !runtime) return false;
    const uint64_t now_ms = uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::steady_clock::now().time_since_epoch()).count());
    if (!w2_stage && (!w2_stage_failed_ms || now_ms - w2_stage_failed_ms >= 5000)) {
        try {
            w2_stage = std::make_unique<nr::wilsjo2::Stage>(make_host(), root + "\\dlssnr-amd\\shaders\\wilsjo2");
            if (w2_stage_failed_ms) log("[nr] wilsjo2 (ReShade route) available again");
            w2_stage_failed_ms = 0;
        } catch (const std::exception& x) {
            if (!w2_stage_said) { w2_stage_said = true; log("[nr] wilsjo2 (ReShade route) unavailable: %s (tried again every 5 s)", x.what()); }
            w2_stage_failed_ms = std::max<uint64_t>(now_ms, 1);
        }
    }
    if (!w2_stage) return false;
    w2_uses.touch();
    W2Entry& entry = w2[engine.feature];
    if (wf.hdr && (colour.format==VK_FORMAT_A2B10G10R10_UNORM_PACK32 || colour.format==VK_FORMAT_A2R10G10B10_UNORM_PACK32 || wf.pq) &&
        frame_pair::PresentAge::active && frame_pair::PresentAge::active->gathering()) {
        const uint32_t width=colour.width,height=colour.height;
        auto& buffers=w2[engine.feature];
        const auto surface=[&](W2Surface*& im,VkFormat format) {
            if (im && (im->w!=width || im->h!=height || im->format!=format)) w2_retire(im);
            if (!im) im=w2_make(cmd,format,width,height);
            return im!=nullptr;
        };
        if (!w2_stage || !surface(buffers.pq_linear,VK_FORMAT_R16G16B16A16_SFLOAT) ||
            !surface(buffers.pq_result,colour.format)) return false;
        ColourFrame linear=colour;
        linear.image=buffers.pq_linear->image;linear.format=VK_FORMAT_R16G16B16A16_SFLOAT;
        linear.before=linear.after=VK_IMAGE_LAYOUT_GENERAL;
        ColourFrame encoded=colour; encoded.image=buffers.pq_result->image;
        encoded.before=encoded.after=VK_IMAGE_LAYOUT_GENERAL;
        nr::wilsjo2::Dispatch pass{};
        pass.t0={colour.image,colour.format,width,height,colour.before};
        pass.u0={linear.image,linear.format,width,height,VK_IMAGE_LAYOUT_GENERAL};
        pass.constants.width=width;pass.constants.height=height;
        pass.constants.mode=nr::wilsjo2::kFinishedToLinear;
        w2_everything(cmd); w2_stage->record(cmd,pass); w2_everything(cmd);
        EngineFrame e=engine;e.colour=linear;
        Session::Wilsjo2Frame lin=wf;lin.pq=false;   // (the linear copy: its flow as on an scRGB frame)
        if (!record_wilsjo2_flow(cmd,linear,e,net,lin,split,history,rest)) return false;
        pass.t2=pass.t0;pass.t0=pass.u0;
        pass.u0={encoded.image,encoded.format,width,height,VK_IMAGE_LAYOUT_GENERAL};
        pass.constants.mode=nr::wilsjo2::kFinishedToPq;
        w2_stage->record(cmd,pass); w2_everything(cmd);
        renodx::StageFrame copy{};copy.colour=encoded;copy.output=colour;
        frame_reuse::Stage::pass_input(cmd,copy);
        return true;
    }
    w2_everything(cmd);
    // The frame read and written in place when the stage can (sampled + storage, a storable format); else through an
    // image of ours (an sRGB view's bytes as UNORM), copied in before and back after.
    // A format the stage cannot store into goes through a wider one by blits (w2_work_format).
    const VkImageUsageFlags rw = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
    bool blit = false;
    const VkFormat twin = w2_work_format(handles.physical, colour.format, &blit);
    if (!twin) {
        status = "wilsjo2: the stage can neither store into the frame's format nor blit it into one it can";
        return false;
    }
    const bool in_place = twin == colour.format && (colour.usage & rw) == rw;
    ColourFrame target = colour;
    const auto copy = [&](VkImage from, VkImageLayout from_layout, VkImage to, VkImageLayout to_layout) {
        if (blit) {
            VkImageBlit b{};
            b.srcSubresource = b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            b.srcOffsets[1] = b.dstOffsets[1] = {int32_t(colour.width), int32_t(colour.height), 1};
            // (the frame in its format, our working copy in `twin`; nrvk::blit: a compute pass on a compute-only list)
            nrvk::blit(handles.physical, handles.device, cmd, from, from == colour.image ? colour.format : twin, from_layout,
                       to, to == colour.image ? colour.format : twin, to_layout, 1, &b, VK_FILTER_NEAREST);
            return;
        }
        VkImageCopy region{};
        region.srcSubresource = region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.extent = {colour.width, colour.height, 1};
        vkCmdCopyImage(cmd, from, from_layout, to, to_layout, 1, &region);
    };
    if (!in_place) {
        if (!(colour.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) || !(colour.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
            status = "the frame cannot be read and written in place or copied (its usage)";
            return false;
        }
        W2Surface*& work = rest ? entry.rest_work : entry.work;
        if (work && (work->format != twin || work->w != colour.width || work->h != colour.height)) w2_retire(work);
        if (!work && !(work = w2_make(cmd, twin, colour.width, colour.height))) {
            status = "wilsjo2: the frame's working copy could not be made";
            return false;
        }
        if (blit) {
            static bool said = false;
            if (!said) { said = true; log("[nr] wilsjo2 (ReShade route): the frame's format %d is worked in format %d (blits in and back)", int(colour.format), int(twin)); }
        }
        w2_layout(cmd, colour.image, colour.before, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        copy(colour.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, work->image, VK_IMAGE_LAYOUT_GENERAL);
        w2_layout(cmd, colour.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, colour.before);
        target.image = work->image; target.format = work->format;
        target.before = target.after = VK_IMAGE_LAYOUT_GENERAL;
        target.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                       VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    }
    W2IoSplit io_split{VK_NULL_HANDLE, 0, 0};
    if (split && split->tail) {   // the cut in all the passes' steps together, as a RenoDX layer's (record_renodx)
        const uint32_t steps = runtime->network_steps();
        const uint32_t passes = std::max(1u, nr::wilsjo2::passes_requested(*wf.settings));
        io_split = {split->tail, uint32_t(std::lround(double(split->cuts ? split->cuts[0] : split->share) * double(passes * steps))), steps};
        const frame_reuse::Stage::Split reuse_parts{split->tail, split->share, split->rest, split->rest_count, split->cuts};
        io_split.cuts.make(reuse_parts, passes * steps);
    }
    SessionW2Io io(*this, cmd, target, engine, net, *wf.settings, engine.feature, wf.estimate_motion, io_split, history, wf.asi,
                   rest ? 1u : 0u);
    w2_fast_passes = 0.f; w2_fast_fallback = false; w2_il_missing = 0; w2_spatial_missing = false; w2_fast_fallback_spatial = false; w2_spatial_on = false;
    w2_facts_known = false;
    w2_motion = engine.motion.image != VK_NULL_HANDLE && wf.fast_motion;
    nr::wilsjo2::FlowFrame ff;
    ff.target = io.target();
    ff.width = target.width; ff.height = target.height;
    ff.cap_w = std::max(target.image_width, target.width); ff.cap_h = std::max(target.image_height, target.height);   // (its image)
    ff.unorm = w2_unorm(target.format);
    ff.direct_ok = true;   // the stage reads and writes it in GENERAL at its extent (SessionW2Io::use)
    ff.depth = io.depth();
    ff.motion = io.motion();
    char g[160];
    if (wf.asi)   // (as the .asi's flow: a region that moves restarts the history too)
        std::snprintf(g, sizeof g, "%d:%ux%u:%d:%ux%u:%u,%u,%u,%u:%u,%u,%u,%u", int(engine.depth.format), engine.depth.width,
                      engine.depth.height, int(engine.motion.format), engine.motion_texture_width, engine.motion_texture_height,
                      engine.depth_x, engine.depth_y, engine.depth.width, engine.depth.height, engine.motion_x, engine.motion_y,
                      engine.motion.width, engine.motion.height);
    else
        std::snprintf(g, sizeof g, "%d:%ux%u:%d:%ux%u", int(engine.depth.format), engine.depth.width, engine.depth.height,
                      int(engine.motion.format), engine.motion.width, engine.motion.height);
    ff.guide_signature = g;
    ff.depth_rect = {engine.depth_x, engine.depth_y, engine.depth.width, engine.depth.height};
    ff.motion_rect = {engine.motion_x, engine.motion_y, engine.motion.width, engine.motion.height};
    ff.flags = engine.depth_inverted ? (1u << 3) : 0u;
    ff.hdr = wf.hdr;
    if (wf.exposure_frame.image) {   // (the .asi's FrameReuse run: as its own flow, any size - texel (0, 0) is read)
        io.set_exposure(wf.exposure_frame);
        ff.exposure = io.exposure();
        ff.exposure_valid = true;
    }
    uint64_t& last_present = rest ? entry.rest_present : entry.last_present;
    ff.reset = engine.reset || (wf.present_id && last_present + 1 != wf.present_id);
    last_present = wf.present_id;
    // the flow's MV scale in pixels of the motion region (as an NGX scale is), so that its peripheral compression maps
    // them to native pixels; the network is given this route's own normalized scale (SessionW2Io::network)
    ff.mv_x = engine.motion_scale_x * float(std::max(engine.motion.width, 1u));
    ff.mv_y = engine.motion_scale_y * float(std::max(engine.motion.height, 1u));
    ff.preprocess = wf.preprocess;
    ff.pre_exposure = wf.pre_exposure;
    ff.before_upscale = wf.before_upscale;
    ff.at_present = wf.at_present;
    ff.fast_motion = wf.fast_motion;
    nr::wilsjo2::FlowState& flow = rest ? entry.rest_flow : entry.flow;
    const bool ran = nr::wilsjo2::flow_run(io, flow, ff, *wf.settings, uint64_t(target.format));
    if (!ran && flow.reuse_failure && frame_pair::PresentAge::active && frame_pair::PresentAge::active->gathering())
        frame_pair::PresentAge::active->group_reason=flow.reuse_failure;
    w2_everything(cmd);
    if (!in_place) {   // the answer (or the frame as it came) back into the frame
        w2_layout(cmd, colour.image, colour.before, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        copy((rest ? entry.rest_work : entry.work)->image, VK_IMAGE_LAYOUT_GENERAL, colour.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        w2_layout(cmd, colour.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, colour.after);
    }
    return ran;
}

// A wilsjo2 layer: the flow (record_wilsjo2_flow); an .asi layer with FrameReuse, inside frame reuse as a RenoDX layer's
// runs (record_renodx): two neighbouring NR results per reconstructed frame, shown at Present.
bool Session::Impl::record_wilsjo2(VkCommandBuffer cmd, const ColourFrame& colour, const EngineFrame& engine,
                                   const Controls& net, const Session::Wilsjo2Frame& wf) {
    advance_terminal(cmd);
    frame_reuse::last_blocked[0] = 0;
    if (!(wf.asi || wf.reuse_host) || !wf.settings) {   // a route that runs no frame reuse: the flow alone
        VkCommandBuffer c = cmd;
        return record_wilsjo2_flow(c, colour, engine, net, wf);
    }
    // (this run's frame reuse state from here on: a frame it could not run on is said in the evaluate's log line)
    reuse_state = 0u; reuse_note_ui.clear();
    struct BlockedNote {
        Impl& s;
        ~BlockedNote() {
            std::snprintf(frame_reuse::last_blocked, sizeof frame_reuse::last_blocked, "%s",
                          s.reuse_state == 2u ? s.reuse_note_ui.c_str() : "");
            if (s.reuse_state == 2u && s.ran_pending) s.reuse_passed(s.reuse_note_ui);
            s.ran_pending = false;
        }
    } blocked_note{*this};
    const nr::wilsjo2::Settings& ws = *wf.settings;
    W2Entry& entry = w2[engine.feature];
    if (!ws.frame_reuse && (entry.reuse || !entry.reuse_failed.empty() || !entry.reuse_ui.empty())) {   // switched off (NR Control, live): the stage and its memory go; on again: afresh
        if (entry.reuse) {
            log("[nr] frame reuse switched off (wilsjo2 layer): its %llu MiB go once the GPU is done with them",
                (unsigned long long)(entry.reuse->image_bytes() >> 20));
            entry.reuse->flush(cmd);
            retire_stage({}, std::move(entry.reuse));
        }
        entry.reuse_note.clear(); entry.reuse_said.clear(); entry.reuse_failed.clear(); entry.reuse_ui.clear();
    }
    // F5 (nr_screenshot.hpp): a layer at the upscaler - the frame NR runs on before and after it (the .asi's own flow
    // took the pair in its run_begin / run_end); a Present layer's pair is the Present's
    struct Capture {   // (a pair begun and not finished - the run failed or threw - is abandoned, its buffers retired)
        Impl& s;
        std::unique_ptr<Shot> sh;
        ~Capture() {
            if (!sh) return;
            s.shots_out.push_back(std::move(sh));
            screenshot::abandon("run_failed", "the frame's run could not finish");
        }
    } capture{*this, wf.at_present ? nullptr
                     : w2_capture_begin(cmd, colour, wf.hdr ? 1 : 0, wf.before_upscale ? "nr-before-upscaler" : "nr-after-upscaler")};
    frame_reuse::Stage* reuse = nullptr;
    renodx::StageFrame sf;
    sf.colour = colour; sf.output = colour; sf.reset = engine.reset;
    sf.motion = engine.motion; sf.motion_x = engine.motion_x; sf.motion_y = engine.motion_y;
    sf.motion_scale_x = engine.motion_scale_x; sf.motion_scale_y = engine.motion_scale_y;
    sf.fast_motion_available = wf.fast_motion && engine.motion.image != VK_NULL_HANDLE;
    sf.depth = engine.depth; sf.depth_x = engine.depth_x; sf.depth_y = engine.depth_y;
    sf.depth_inverted = engine.depth_inverted;
    // (the game's exposure: the stage keeps the anchor's copy - its flow reads that one, below)
    if (wf.exposure_frame.image) sf.exposure = wf.exposure_frame;
    // (even frames: as record_renodx's at the Present - no other NR layer running, frame generation off or followed,
    // HUD FIX off)
    const bool w2_uni = frame_reuse::mode_uni(ws.frame_reuse_mode);
    const bool w2_single = ws.frame_reuse_mode == 2u;   // (single-frame: as record_renodx's)
    // (with several passes: pass 1's run in parts in an arena of its own - no other layer's network can reach it)
    const bool w2_stacked = w2_uni && nr::wilsjo2::uni_stacked(ws);
    const bool w2_multiple = frame_pair::PresentAge::active ? frame_pair::PresentAge::active->multiple : chain_active(std::chrono::steady_clock::now());
    // (split with one pass beside another layer working in its network's memory: its parts on an arena of its own;
    // Bidirectional's run in parts too, not the chain's last nor a group's member - as record_renodx's)
    const bool w2_bidi_own = ws.frame_reuse && !w2_uni && ws.frame_reuse_mode == 0u && w2_multiple && !frame_pair::PresentAge::terminal() &&
                             !(frame_pair::PresentAge::active && frame_pair::PresentAge::active->gathering()) &&
                             (frame_pair::PresentAge::active || uni_memory_shared(runtime));   // (the Present's plan)
    const bool w2_own = (w2_uni && !w2_single && !w2_stacked && w2_multiple && uni_memory_shared(runtime)) || w2_bidi_own;
    // (unidirectional: at the Present and after the upscaler - as the RenoDX layers')
    const char* blocked = !wf.at_present && !w2_uni ? frame_reuse::placement
            : !w2_uni && frame_pair::PresentAge::active && frame_pair::PresentAge::active->interleaved_conflict ? frame_reuse::interleaved
            : w2_uni && w2_multiple && frame_pair::PresentAge::active && frame_pair::PresentAge::active->gathering() ? frame_reuse::uni_between
            : (!w2_uni && w2_multiple && !frame_pair::PresentAge::terminal() && !frame_pair::PresentAge::isolated()) ? frame_reuse::chain_busy
            : w2_uni ? nullptr
            : g_frame_generation.load(std::memory_order_acquire) == 2 ? g_fg_reason.load(std::memory_order_relaxed)
            : g_hud_fix.load(std::memory_order_relaxed) ? frame_reuse::hud_unsynced : nullptr;
    using VkJobs=frame_pair::ChainJobs<VkCommandBuffer,renodx::StageFrame>;
    VkJobs* jobs=nullptr;
    auto* age=frame_pair::PresentAge::active;
    if ((!age || !age->paired || !age->gathering() || !ws.frame_reuse) && entry.pair_fields.reuse)
        retire_stage({},std::move(entry.pair_fields.reuse));
    if (age && age->gathering()) {
        if (!age->group_index) age->group_counted.clear();
        if (!runtime) { group_broken(age); reuse_state=2; reuse_note_ui="Waiting for the other frame reuse layers"; return true; }
        // (unidirectional between bidirectional layers, or the other bidirectional kind: as RenoDX's)
        const bool w2_other_kind = ws.frame_reuse && !frame_reuse::mode_uni(ws.frame_reuse_mode) &&
                                   (ws.frame_reuse_mode == 3u) != age->group_whole;
        if (ws.frame_reuse && (frame_reuse::mode_uni(ws.frame_reuse_mode) || w2_other_kind)) {
            reuse_stage_for(cmd,entry.pair_fields,sf,ws,!sf.motion.image,w2_other_kind?frame_reuse::bidi_kinds:frame_reuse::uni_between,
                            wf.hdr && colour.format==VK_FORMAT_R16G16B16A16_SFLOAT,wilsjo2::reuse_equal,true);
            jobs=VkJobs::add(handles.device,uint32_t(colour.format),1u,uintptr_t(runtime)^engine.feature,
                [](VkCommandBuffer& cur,const renodx::StageFrame& a,VkCommandBuffer,uint32_t,uint32_t){
                    frame_reuse::Stage::pass_input(cur,a); return 0u; });
            reuse_state=2; reuse_share=-1.f; reuse_note_ui=entry.pair_fields.reuse_ui;
            return true;
        }
        VkJobs::Pair pair;
        if (age->paired && ws.frame_reuse) {
            auto* kernel=reuse_stage_for(cmd,entry.pair_fields,sf,ws,!sf.motion.image,
                                         frame_reuse::mode_uni(ws.frame_reuse_mode)?frame_reuse::uni_between:nullptr,   // (unidirectional between bidirectional)
                                         wf.hdr && colour.format==VK_FORMAT_R16G16B16A16_SFLOAT,wilsjo2::reuse_equal,true);
            if (!kernel) {group_broken(age);reuse_state=2;reuse_note_ui=entry.pair_fields.reuse_ui;return true;}
            pair=[kernel](VkCommandBuffer& c,renodx::StageFrame* o,renodx::StageFrame& e,const VkJobs::Execute& run){
                return kernel->render_pair(c,o,e,run);
            };
        }
        // (a split group with a layer after it: this member's network on an arena of its own - as a RenoDX member's)
        const bool group_own=!age->group_whole && age->group_followed;
        if (group_own) {   // (kept while compatible with the layer's network, extent and format)
            std::string why;
            if (!first_pass_runtime(entry.one, entry.one_of, true, &why)) {
                log("[nr] frame reuse (a group with a layer after it): a member's own network memory could not be made: %s", why.c_str());
                group_broken(age); reuse_state=2; reuse_note_ui=std::string("Cannot run: its own network memory: ")+why; return true;
            }
        }
        Runtime* rt=group_own && entry.one ? entry.one.get() : runtime;
        rt->touch_submission();
        const int row=call_layer;
        const uint32_t count=std::max(1u,wilsjo2::passes_requested(ws));
        const uint32_t steps=rt->network_steps()*count;
        jobs=VkJobs::add(handles.device,uint32_t(colour.format),steps,uintptr_t(rt)^engine.feature,
            [this,row,rt,engine,wf,net,ws,steps,count](VkCommandBuffer& cur,const renodx::StageFrame& a,
                                                      VkCommandBuffer tail,uint32_t cut,uint32_t gap) {
                struct Restore { Impl& impl; Runtime* rt; int layer;
                    ~Restore(){impl.runtime=rt;impl.call_layer=layer;}
                } restore{*this,runtime,call_layer};
                runtime=rt; call_layer=row; rt->touch_submission();
                auto e=engine;
                e.colour=a.output; e.reset=a.reset; e.motion=a.motion; e.motion_x=a.motion_x; e.motion_y=a.motion_y;
                e.motion_texture_width=e.motion.width; e.motion_texture_height=e.motion.height;
                e.motion_scale_x=a.motion_scale_x; e.motion_scale_y=a.motion_scale_y;
                e.depth=a.depth; e.depth_x=a.depth_x; e.depth_y=a.depth_y;
                if(a.output.image!=a.colour.image) frame_reuse::Stage::pass_input(cur,a);
                // a member without the game's depth (wilsjo2 needs it; frame reuse's own run does not): the anchor as it is
                if (!a.depth.image && !ws.frame_reuse) { if (tail) cur = tail; return 0u; }   // (the cursor past the cut)
                const W2Split part{tail,steps?float(cut)/float(steps):0.f};
                auto frame=wf; frame.settings=&ws;
                // (the member's frame: its own exposure copy - the stage's - as the single layer's callback reads it)
                if (a.exposure.image && wf.exposure_frame.image) frame.exposure_frame=a.exposure;
                if (!record_wilsjo2_flow(cur,a.output,e,net,frame,tail?&part:nullptr,gap>=2?.5f*ws.history_strength:-1.f))
                    return frame_pair::failed_calls;
                return count;
            },std::move(pair));
        if (!jobs || !jobs->ready) {
            const bool added=jobs && jobs->members.size()==size_t(age->group_index)+1u;   // (as RenoDX's members)
            if (added) age->group_counted.push_back(call_layer); else group_broken(age);
            reuse_state=added?1u:2u; reuse_share=-1.f; reuse_note_ui=added?std::string():std::string("Waiting for the other frame reuse layers");
            return true;
        }
        age->group_counted.clear();
    }
    // The stacked arrangement's pass-1 runtime (RenoDX layers': record_renodx); given up when the arrangement ends
    if (!w2_stacked && !w2_own && entry.one && !(frame_pair::PresentAge::active && frame_pair::PresentAge::active->gathering() &&
                                                  !frame_pair::PresentAge::active->group_whole && frame_pair::PresentAge::active->group_followed))
        retire_one(entry.one);
    if ((w2_stacked || w2_own) && ws.frame_reuse && !blocked && entry.reuse_failed.empty() && runtime) {
        std::string why;
        if (!first_pass_runtime(entry.one, entry.one_of, !w2_single, &why)) {
            entry.reuse_failed = std::string(w2_single ? "pass 1's network: " : "pass 1's own network memory: ") + why;
            entry.alloc_retry_after = std::chrono::steady_clock::now() + std::chrono::seconds(1);
            log("[nr] frame reuse (unidirectional, wilsjo2 layer, several passes): pass 1's network could not be made: %s "
                "(retrying after one second)", why.c_str());
        }
    }
    if (ws.frame_reuse) {
        // (a dynamic resolution: once the size moves, made for the game's whole range - the guides' allocation, as RenoDX's)
        entry.reuse_cap_w = std::max(engine.motion_texture_width, sf.colour.width);
        entry.reuse_cap_h = std::max(engine.motion_texture_height, sf.colour.height);
        reuse = reuse_stage_for(cmd, entry, sf, ws, engine.motion.image == VK_NULL_HANDLE, blocked, wf.hdr && frame_reuse::Stage::float_colour(sf.colour.format), nr::wilsjo2::reuse_equal);
    }
    if (reuse && entry.reuse_epoch!=(jobs?jobs->epoch:0)) {
        reuse->reset(); entry.reuse_epoch=jobs?jobs->epoch:0;
    }
    if (reuse) {   // ([Preprocess] changed: as a setting's change, afresh)
        const Preprocess& a = entry.reuse_prep;
        const Preprocess& b = wf.preprocess;
        if (a.enabled != b.enabled || a.exposure != b.exposure || a.bias_ev != b.bias_ev || a.curve != b.curve ||
            a.contrast != b.contrast || a.saturation != b.saturation || a.inverse != b.inverse) {
            reuse->reset();
            entry.reuse_prep = b;
        }
    }
    reuse_state = !ws.frame_reuse ? 0u : reuse ? 1u : 2u;
    reuse_note_ui = reuse_state == 2u ? entry.reuse_ui : std::string();
    if (age && age->gathering() && reuse_state==2) age->group_reason=entry.reuse_ui;
    reuse_share = reuse_state == 1u ? entry.reuse_share : -1.f;
    bool ran = false, delayed_now = false;
    const bool stacked_run = w2_stacked && reuse && entry.one;
    const bool own_run = w2_own && reuse && entry.one;
    if (reuse && w2_own != entry.own_split) {   // (the memory its parts run in changes: what waits runs, then afresh)
        if (reuse->pending()) { reuse->flush(cmd); nr::gpu::split_runs_abandoned.fetch_add(1, std::memory_order_acq_rel); }
        reuse->reset();
        if (w2_own) log("[nr] frame reuse (%s, wilsjo2 layer): another NR layer works in this network's memory - its parts "
                        "run on an activation arena of their own", w2_uni ? "unidirectional, split" : "Bidirectional, with a layer after it");
    }
    entry.own_split = w2_own;
    // (the stacked arrangement: pass 1's flow alone on its own runtime inside the stage; passes 2.. after it)
    const nr::wilsjo2::Settings first_ws = nr::wilsjo2::first_pass_settings(ws);
    Session::Wilsjo2Frame first_wf = wf;
    if (stacked_run) first_wf.settings = &first_ws;
    if (((w2_stacked && !stacked_run) || (w2_own && !own_run)) && reuse) {
        // (never pass 1 in parts on the layer's own memory with passes 2.. between them: the frame as it came)
        reuse_state = 2u;
    } else if (reuse) {
        const auto paired=[&](VkCommandBuffer& c,renodx::StageFrame* o,renodx::StageFrame& e,VkCommandBuffer tail,float share){
            return jobs->record_pair(c,o,e,tail,share);
        };
        const auto r = jobs && age->paired ? reuse->record_batch(cmd,sf,paired) : reuse->record(cmd, sf, [&](VkCommandBuffer c, const renodx::StageFrame& f) -> uint32_t {
            if (jobs) {
                const auto part=reuse->split();
                return jobs->record(c,f,part.tail,part.tail?part.share:1.f,reuse->gap());
            }
            // the stage's copy of the frame (its anchor, kept for the rebuilt frames) into its answer image; the flow runs
            // in place there
            w2_everything(c);
            VkImageCopy region{};
            region.srcSubresource = region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.extent = {f.colour.width, f.colour.height, 1};
            vkCmdCopyImage(c, f.colour.image, VK_IMAGE_LAYOUT_GENERAL, f.output.image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
            w2_everything(c);
            EngineFrame e = engine;
            e.colour = f.output; e.reset = f.reset;
            e.motion = f.motion; e.motion_x = f.motion_x; e.motion_y = f.motion_y;
            e.motion_scale_x = f.motion_scale_x; e.motion_scale_y = f.motion_scale_y;
            // (the game's own vectors: their allocation's extent, as run_after read it; the stage's images: theirs)
            if (f.motion.image != engine.motion.image) {
                e.motion_texture_width = f.motion.width; e.motion_texture_height = f.motion.height;
            }
            e.depth = f.depth; e.depth_x = f.depth_x; e.depth_y = f.depth_y;
            const frame_reuse::Stage::Split sp = reuse->split();
            VkCommandBuffer cur = c;
            // a history two frames old (after a rebuilt frame) followed half as strongly (the layer's History halved)
            const W2Split part{sp.tail, sp.share, sp.rest, sp.rest_count, sp.cuts};
            struct Restore { Impl& impl; Runtime* rt; ~Restore() { impl.runtime = rt; } } restore{*this, runtime};
            if (stacked_run || own_run) runtime = entry.one.get();   // (pass 1's own runtime: its flow's network calls and split)
            // (the anchor's exposure: the stage's copy of the game's at this frame - a network in parts reads it in its later
            // parts, not the texture the game writes again every frame)
            Session::Wilsjo2Frame anchor_wf = first_wf;
            if (f.exposure.image && first_wf.exposure_frame.image) anchor_wf.exposure_frame = f.exposure;
            const bool ok = record_wilsjo2_flow(cur, f.output, e, net, anchor_wf, &part,
                                                reuse->gap() >= 2 ? (1.0f / float(reuse->gap())) * ws.history_strength : -1.f);
            return ok ? std::max(1u, nr::wilsjo2::passes_requested(*first_wf.settings)) : frame_pair::failed_calls;
        }, {});
        // (its network in parts - PresentPieces: the stage ended in the host's last part, the rest of this run goes there)
        if (r.last) { cmd = r.last; piece_last = r.last; }
        if (jobs) {
            age->group_written=r.ok; age->group_share=entry.reuse_share;
            if (entry.reuse_frames==118 && r.completed)
                log("[nr] frame reuse anchor: %u network calls across %u layers",r.network_calls,unsigned(jobs->members.size()));
        }
        if (!r.ok) {
            reuse_state=2;
            const char* detail=entry.flow.reuse_failure ? entry.flow.reuse_failure : frame_reuse::anchor_error;
            reuse_note_ui=entry.reuse_ui=age && !age->group_reason.empty() ? age->group_reason : detail;
            if(age)age->group_reason=entry.reuse_ui;
            log("[nr] frame reuse: %s",entry.reuse_ui.c_str());
        }
        ran = r.ok;   // (the frame the stage shows: NR's or rebuilt)
        if (r.ok && stacked_run) {
            // the stacked arrangement's passes 2..: a flow of their own on the frame the stage shows, whole, on the layer's
            // network every frame (their own histories)
            const nr::wilsjo2::Settings rest_ws = nr::wilsjo2::rest_pass_settings(ws);
            Session::Wilsjo2Frame rest_wf = wf;
            rest_wf.settings = &rest_ws;
            ColourFrame shown = colour;   // (as the stage left it)
            shown.before = colour.after; shown.before_stage = colour.after_stage; shown.before_access = colour.after_access;
            VkCommandBuffer c = cmd;
            ran = record_wilsjo2_flow(c, shown, engine, net, rest_wf, nullptr, -1.f, true);
        }
        outer_reuse = outer_open;
        delayed_now = r.shown_late != 0;
        if (delayed_now) g_frames_delay.store(r.shown_late, std::memory_order_relaxed);
        if (auto* a=frame_pair::PresentAge::active)a->next_frames+=r.next_late;
        if (delayed_now) frame_pair::PresentAge::record(r.shown_late);
        // NR Control's share of frames with NR: over windows of 60 frames (the GPU's counters, read a frame late)
        if ((entry.reuse_frames + 1) % 60 == 0) {
            const frame_reuse::Stage::Stats st = reuse->stats();
            if (st.frames > entry.reuse_window.frames)
                entry.reuse_share = float(double(st.computed - entry.reuse_window.computed) / double(st.frames - entry.reuse_window.frames));
            entry.reuse_window = st;
        }
        if (++entry.reuse_frames == 120 || entry.reuse_frames % 600 == 0) {   // (early once: it runs at all)
            const frame_reuse::Stage::Stats st = reuse->stats();
            log("[nr] wilsjo2 layer %d: frame reuse, last %llu frames: NR on %llu, rebuilt %llu", call_layer,
                (unsigned long long)(st.frames - entry.reuse_logged.frames),
                (unsigned long long)(st.computed - entry.reuse_logged.computed),
                (unsigned long long)((st.frames - entry.reuse_logged.frames) - (st.computed - entry.reuse_logged.computed)));
            entry.reuse_logged = st;
        }
    } else {
        if (entry.reuse) entry.reuse->flush(cmd);   // paused (no vectors / depth): what waits runs first
        VkCommandBuffer c = cmd;
        if (!ws.frame_reuse) ran = record_wilsjo2_flow(c, colour, engine, net, wf);
    }
    if (wf.at_present)   // (the Present's pictures: only a Present layer says how late they come)
        g_frames_delayed_ms.store((delayed_now || (frame_pair::PresentAge::active && frame_pair::PresentAge::active->frames)) ? std::max<int64_t>(1, std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::steady_clock::now().time_since_epoch()).count()) : 0,
                                  std::memory_order_relaxed);
    if (capture.sh && ran) w2_capture_end(cmd, std::move(capture.sh), colour);
    return ran;
}

bool Session::run_renodx(ID3D12Device* device, ID3D12GraphicsCommandList* list,
                         ID3D12Resource* output, D3D12_RESOURCE_STATES output_state,
                         const EngineResources& resources, const Controls& controls,
                         ID3D12Resource* input, D3D12_RESOURCE_STATES input_state, const RenoDXFrame& rf) {
    auto& s = *impl_;
    s.current_feature = resources.feature;   // which network memory a new frame size prefers (Impl::inframe)
    if (s.failed || !device || !list || !output || !input) return false;
    if (!resources.motion && Impl::renodx_needs_motion(rf)) return false;
    s.status.clear();
    if (!s.ensure_d3d12_device(device)) return false;
    Impl::Recording rec;
    const VkCommandBuffer cmd = s.begin_recording(device, list, rec);
    if (!cmd) {   // (the bridge: this list cannot be cut now; the frame passes through)
        if (s.mode != Impl::Mode::Bridge) { s.status = "the command list exposes no Vulkan handle"; s.failed = true; }
        return false;
    }
    const auto target = s.lookup12(rec, output, output_state, true);
    if (!target.usable()) { s.status = describe_rejection(target, "output"); return false; }
    const auto source = input == output ? target : s.lookup12(rec, input, input_state, true);
    if (!source.usable()) { s.status = describe_rejection(source, "colour"); return false; }
    if (source.format != target.format || source.width != target.width || source.height != target.height) {
        s.status = "RenoDX-style: the colour and the output differ in format or extent";
        return false;
    }
    // (the .asi, a dynamic resolution) the picture in a larger texture of its own: its extent
    const bool pictured = picture_inside(resources, target.width, target.height);
    const uint32_t w = pictured ? resources.picture_width : target.width, h = pictured ? resources.picture_height : target.height;
    const auto motion_vk = resources.motion ? s.lookup12(rec, resources.motion, resources.motion_state, false)
                                            : decltype(s.lookup12(rec, resources.motion, resources.motion_state, false)){};
    uint32_t nw = w, nh = h;
    s.renodx_extent(resources.feature, w, h,
                    resources.motion_subrect.width ? resources.motion_subrect.width : motion_vk.width,
                    resources.motion_subrect.height ? resources.motion_subrect.height : motion_vk.height,
                    rf.settings, &nw, &nh);
    Controls c;
    // NR off (NeuralUplift): the stage copies the frame through and never asks for the network - none is made or
    // kept in use for it, so [Network] Residency sees NR off
    if (rf.settings.nr_enabled && !s.renodx_runtime(controls, nw, nh, &c)) return false;
    renodx::Stage* stage = s.renodx_stage(resources.feature, w, h, nw, nh, target.format, rf, motion_vk.width, motion_vk.height);
    if (!stage) return false;
    ColourFrame colour{}, out{};
    fill(&colour, source);
    fill(&out, target);
    if (pictured) { narrow(&colour, w, h); narrow(&out, w, h); }
    EngineFrame engine{};
    engine.feature = resources.feature;
    engine.reset = resources.reset;
    engine.motion_scale_x = resources.motion_scale_x;
    engine.motion_scale_y = resources.motion_scale_y;
    engine.depth_inverted = resources.depth_inverted;
    if (resources.motion) {
        if (!fill(&engine.motion, motion_vk)) return false;
        engine.motion_texture_width = engine.motion.width; engine.motion_texture_height = engine.motion.height;
        apply_guide_subrect(&engine.motion, resources.motion_subrect, "motion-vector", &engine.motion_x, &engine.motion_y);
    }
    if (resources.depth &&
        fill(&engine.depth, s.lookup12(rec, resources.depth, resources.depth_state, false)))
        apply_guide_subrect(&engine.depth, resources.depth_subrect, "depth", &engine.depth_x, &engine.depth_y);
    // a wilsjo2 layer's Interleaved pass: the history it made (RGBA16F at the network's size, UNORDERED_ACCESS)
    if (resources.history) fill(&engine.history, resource_handle(device, resources.history, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
    // As run_after: full barriers on both sides, vkd3d's tracked compute state forgotten afterwards.
    const auto everything = [&](VkCommandBuffer into, VkAccessFlags src_access, VkAccessFlags dst_access) {
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = src_access; mb.dstAccessMask = dst_access;
        vkCmdPipelineBarrier(into, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             0, 1, &mb, 0, nullptr, 0, nullptr);
    };
    // (PresentPieces) the host's further lists for an unsplit frame reuse network run's parts: the run goes on in the last
    // one handed (the host's continuation, PresentPieces::last_d3d12)
    Impl::QueuePiecesRun queue_pieces(s, device);   // (the ReShade route: Session::pieces_on_queue)
    Impl::D3d12Pieces piece_lists(list, rec);
    Impl::PieceScope piece_scope(s, s.d3d12_piece_next(device, piece_lists));
    ColourFrame exposure{};
    ResourceHandle exposure_vk = rf.exposure ? s.lookup12(rec, rf.exposure, rf.exposure_state, false) : ResourceHandle{};
    // An exposure is a float (DLSS's ExposureTexture, as OptiScaler reads it); a typeless one is read as its float
    // format. Safe for any VkFormat vkd3d-proton made it (R32_TYPELESS: R32_UINT): the stage copies its texel
    // (vkCmdCopyImage, same size class) into its own image of this format.
    bool exposure_typeless = false;
    if (exposure_vk.image && exposure_vk.format == VK_FORMAT_UNDEFINED) {
        switch (exposure_vk.dxgi) {
            case DXGI_FORMAT_R32_TYPELESS: exposure_vk.format = VK_FORMAT_R32_SFLOAT; break;
            case DXGI_FORMAT_R16_TYPELESS: exposure_vk.format = VK_FORMAT_R16_SFLOAT; break;
            case DXGI_FORMAT_R32G32B32A32_TYPELESS: exposure_vk.format = VK_FORMAT_R32G32B32A32_SFLOAT; break;
            default: break;
        }
        exposure_typeless = exposure_vk.format != VK_FORMAT_UNDEFINED;
    }
    const bool have_exposure = rf.exposure && fill(&exposure, exposure_vk);
    {   // what became of the game's exposure texture, once per outcome (the stage's feed line says only "none")
        static int logged = -1;
        const int outcome = !rf.exposure ? 0 : have_exposure ? 1 : 2;
        if (outcome != logged) {
            logged = outcome;
            if (outcome == 0) log("[nr] RenoDX stage: OptiScaler handed no exposure texture with this frame");
            else if (outcome == 1) log("[nr] RenoDX stage: the game's exposure texture read (DXGI format %u, %ux%u%s)",
                                       unsigned(exposure_vk.dxgi), exposure_vk.width, exposure_vk.height,
                                       exposure_typeless ? ", typeless: read as float" : "");
            else log("[nr] RenoDX stage: the game's exposure texture could not be read (DXGI format %u, %ux%u, %s)",
                     unsigned(exposure_vk.dxgi), exposure_vk.width, exposure_vk.height,
                     exposure_vk.image ? "a format not mapped" : "no Vulkan image");
        }
    }
    everything(cmd, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    if (!s.record_renodx(cmd, *stage, colour, out, engine, c, rf, have_exposure ? &exposure : nullptr)) return false;
    everything(s.piece_last ? s.piece_last : cmd, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    s.leave_list(device, piece_lists.last_list, *piece_lists.last_rec);
    return true;
}

bool Session::record_raw(ID3D12Device* device, ID3D12GraphicsCommandList* list, const RawRecorder& recorder) {
    auto& s = *impl_;
    s.free_retired_stages();   // (frame reuse switched off on the .asi's wilsjo2 layers: their stages go here)
    if (!device || !list || !recorder) return false;
    if (!s.ensure_d3d12_device(device)) return false;
    Impl::Recording rec;
    const VkCommandBuffer cmd = s.begin_recording(device, list, rec);
    if (!cmd) return false;
    HostDevice host{};
    host.instance = s.handles.instance; host.physical = s.handles.physical; host.device = s.handles.device;
    host.pipeline_robustness = s.pipeline_robustness();
    host.queue = s.access.queue; host.queue_family = s.access.family;
    const RawLookup lookup = [&s, &rec](ID3D12Resource* r, D3D12_RESOURCE_STATES state, bool colour) {
        RawImage out{};
        if (!r) return out;
        ResourceHandle h = s.lookup12(rec, r, state, colour);
        if (!colour && h.image && h.format == VK_FORMAT_UNDEFINED) {   // as run_renodx reads an exposure texture
            switch (h.dxgi) {
                case DXGI_FORMAT_R32_TYPELESS: h.format = VK_FORMAT_R32_SFLOAT; break;
                case DXGI_FORMAT_R16_TYPELESS: h.format = VK_FORMAT_R16_SFLOAT; break;
                case DXGI_FORMAT_R32G32B32A32_TYPELESS: h.format = VK_FORMAT_R32G32B32A32_SFLOAT; break;
                default: break;
            }
        }
        out.image = h.image; out.format = h.format; out.width = h.width; out.height = h.height; out.layout = h.layout;
        return out;
    };
    const auto everything = [&] {
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             0, 1, &mb, 0, nullptr, 0, nullptr);
    };
    everything();
    bool ok = false;
    try {
        ok = recorder(cmd, host, lookup);
    } catch (const std::exception& e) {
        log("[nr] %s", e.what());
        ok = false;
    }
    everything();
    s.leave_list(device, list, rec);
    return ok;
}

bool Session::record_raw_vk(VkCommandBuffer cmd, const RawRecorderVk& recorder) {
    auto& s = *impl_;
    s.free_retired_stages();   // (frame reuse switched off on the .asi's wilsjo2 layers: their stages go here)
    if (!cmd || !recorder || !s.handles.valid() || !s.access.queue) return false;
    HostDevice host{};
    host.instance = s.handles.instance; host.physical = s.handles.physical; host.device = s.handles.device;
    host.pipeline_robustness = s.pipeline_robustness();
    host.queue = s.access.queue; host.queue_family = s.access.family;
    const auto everything = [&] {
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             0, 1, &mb, 0, nullptr, 0, nullptr);
    };
    everything();
    bool ok = false;
    try {
        ok = recorder(cmd, host);
    } catch (const std::exception& e) {
        log("[nr] %s", e.what());
        ok = false;
    }
    everything();
    return ok;
}

VkCommandBuffer Session::bridge11_begin(IUnknown* device) {
    auto& s = *impl_;
    s.ext11.reset();   // one not submitted: given up
    if (!device || s.failed) return VK_NULL_HANDLE;
    s.mode = Impl::Mode::Bridge;   // the caller runs on the bridge's device
    s.ext11 = std::make_unique<Impl::Recording11>();
    if (!s.begin11(device, *s.ext11)) { s.ext11.reset(); return VK_NULL_HANDLE; }
    return s.bdev->command_buffer(s.ext11->job);
}

Session::RawImage Session::bridge11_twin(IUnknown* device, IUnknown* texture) {
    auto& s = *impl_;
    RawImage out;
    if (!device || !texture || s.failed) return out;
    ID3D11Device* d11 = nullptr;
    ID3D10Device* d10 = nullptr;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&d11))) || !d11) {
        d11 = nullptr;
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(&d10))) || !d10) return out;
    }
    struct Release { IUnknown* p; ~Release() { if (p) p->Release(); } } hold11{d11}, hold10{d10};
    s.mode = Impl::Mode::Bridge;
    if (!s.ensure_bridge(adapter_luid(device))) return out;
    ResourceHandle h{};
    void* d3d = nullptr;
    if (!s.twin11(d11, d10, texture, &h, &d3d)) return out;
    out.image = h.image; out.format = h.format; out.width = h.width; out.height = h.height; out.layout = h.layout;
    out.usage = h.usage;
    return out;
}

Session::RawImage Session::bridge11_image(IUnknown* texture, bool write) {
    auto& s = *impl_;
    RawImage out;
    if (!s.ext11 || !texture) return out;
    const ResourceHandle h = s.lookup11(*s.ext11, texture, write);
    if (!h.image) return out;
    out.image = h.image; out.format = h.format; out.width = h.width; out.height = h.height; out.layout = h.layout;
    out.usage = h.usage;
    return out;
}

VkCommandBuffer Session::bridge11_piece() {
    auto& s = *impl_;
    return s.ext11 && s.bdev ? s.bdev->piece(s.ext11->job) : VK_NULL_HANDLE;
}

bool Session::bridge11_submit(std::function<bool()>* done) {
    auto& s = *impl_;
    if (!s.ext11) return false;
    bridge::Device* d = s.bdev;
    bridge::Job* job = s.ext11->job;
    const uint64_t gen = d->generation(job);
    const bool ran = s.finish11(*s.ext11);
    s.ext11.reset();
    if (done) *done = [d, job, gen] { return !d->busy(job, gen); };
    return ran;
}

void Session::bridge11_abandon() { impl_->ext11.reset(); }

VkCommandBuffer Session::bridge12_begin(ID3D12Device* device, ID3D12GraphicsCommandList* list) {
    auto& s = *impl_;
    s.ext12.reset();   // one not ended: given up
    if (!device || !list || s.failed || !s.ensure_d3d12_device(device) || s.mode != Impl::Mode::Bridge)
        return VK_NULL_HANDLE;
    s.ext12 = std::make_unique<Impl::Recording>();
    const VkCommandBuffer cmd = s.begin_recording(device, list, *s.ext12);
    if (!cmd) s.ext12.reset();
    return cmd;
}

Session::RawImage Session::bridge12_twin(ID3D12Resource* resource, D3D12_RESOURCE_STATES state, bool colour) {
    auto& s = *impl_;
    RawImage out;
    if (!s.ext12 || !resource) return out;
    ResourceHandle h = s.lookup12(*s.ext12, resource, state, colour);
    if (!colour && h.image && h.format == VK_FORMAT_UNDEFINED) {   // as record_raw's lookup reads an exposure texture
        switch (h.dxgi) {
            case DXGI_FORMAT_R32_TYPELESS: h.format = VK_FORMAT_R32_SFLOAT; break;
            case DXGI_FORMAT_R16_TYPELESS: h.format = VK_FORMAT_R16_SFLOAT; break;
            case DXGI_FORMAT_R32G32B32A32_TYPELESS: h.format = VK_FORMAT_R32G32B32A32_SFLOAT; break;
            default: break;
        }
    }
    if (!h.image) return out;
    out.image = h.image; out.format = h.format; out.width = h.width; out.height = h.height; out.layout = h.layout;
    out.usage = h.usage;
    return out;
}

void Session::bridge12_end() {
    auto& s = *impl_;
    if (!s.ext12) return;
    s.leave_list(s.ext12->device, s.ext12->list, *s.ext12);
    s.ext12.reset();
}

void Session::bridge12_abandon() { impl_->ext12.reset(); }

DeviceHandles Session::vulkan_handles() const { return impl_->handles; }

bool Session::record_raw_d3d11(IUnknown* device, const RawRecorder11& recorder) {
    auto& s = *impl_;
    if (!device || !recorder) return false;
    if (s.mode == Impl::Mode::Unknown && !s.dxvk) {   // a recording before any run (a wilsjo2 layer's HDR10 conversion)
        IDXGIVkInteropDevice* probe = nullptr;
        const bool interop = d3d11_handles(device, &probe).valid();
        if (probe) probe->Release();
        (void)s.decide_mode(interop);
    }
    if (s.mode == Impl::Mode::Bridge) {
        Impl::Recording11 rec;
        if (!s.begin11(device, rec)) return false;
        HostDevice host{};
        host.instance = s.handles.instance; host.physical = s.handles.physical; host.device = s.handles.device;
        host.pipeline_robustness = s.pipeline_robustness();
        host.queue = s.access.queue; host.queue_family = s.access.family;
        // What the recorder may write: a texture that can be a render target or an unordered-access view is copied
        // back after it (a copy of an unchanged twin gives the texture its own content).
        const auto writable = [](IUnknown* t) {
            ID3D11Texture2D* t11 = nullptr;
            ID3D10Texture2D* t10 = nullptr;
            bool w = false;
            if (SUCCEEDED(t->QueryInterface(IID_PPV_ARGS(&t11))) && t11) {
                D3D11_TEXTURE2D_DESC d{}; t11->GetDesc(&d); t11->Release();
                w = (d.BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS)) != 0;
            } else if (SUCCEEDED(t->QueryInterface(IID_PPV_ARGS(&t10))) && t10) {
                D3D10_TEXTURE2D_DESC d{}; t10->GetDesc(&d); t10->Release();
                w = (d.BindFlags & D3D10_BIND_RENDER_TARGET) != 0;
            }
            return w;
        };
        const RawLookup11 lookup = [&](IUnknown* texture) {
            RawImage out;
            if (!texture) return out;
            const ResourceHandle h = s.lookup11(rec, texture, writable(texture));
            if (!h.image) return out;
            out.image = h.image; out.format = h.format; out.width = h.width; out.height = h.height; out.layout = h.layout;
            out.usage = h.usage;
            return out;
        };
        const VkCommandBuffer cmd = s.bdev->command_buffer(rec.job);
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT;
        mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0,
                             nullptr, 0, nullptr);
        bool ok = false;
        try {
            ok = recorder(cmd, host, lookup);
        } catch (const std::exception& e) {
            log("[nr] %s", e.what());
            ok = false;
        }
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0,
                             nullptr, 0, nullptr);
        if (!ok) { s.discard_timing(); return false; }
        if (!s.finish11(rec)) { s.discard_timing(); return false; }
        return true;
    }
    if (!s.dxvk_setup(device)) return false;
    if (!s.handles.valid() || !s.access.queue) return false;
    if (!s.raw11_pool) {
        VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pci.queueFamilyIndex = s.access.family;
        if (vkCreateCommandPool(s.handles.device, &pci, nullptr, &s.raw11_pool) != VK_SUCCESS) { s.raw11_pool = {}; return false; }
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = s.raw11_pool; ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ai.commandBufferCount = Impl::kRaw11;
        bool made = vkAllocateCommandBuffers(s.handles.device, &ai, s.raw11_cmd) == VK_SUCCESS;
        for (int i = 0; made && i < Impl::kRaw11; ++i) {
            VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
            made = vkCreateFence(s.handles.device, &fi, nullptr, &s.raw11_fence[i]) == VK_SUCCESS;
        }
        if (!made) {
            for (VkFence& f : s.raw11_fence) if (f) { vkDestroyFence(s.handles.device, f, nullptr); f = {}; }
            vkDestroyCommandPool(s.handles.device, s.raw11_pool, nullptr);
            s.raw11_pool = {};
            return false;
        }
    }
    const int slot = s.raw11_slot;
    if (!s.raw11_fence[slot]) {   // a failed submit's fence that could not be made again (below): made here, or no NR now
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        if (test_fault("raw11_fence") || vkCreateFence(s.handles.device, &fi, nullptr, &s.raw11_fence[slot]) != VK_SUCCESS) {
            s.raw11_fence[slot] = {};
            return false;
        }
    }
    if (vkWaitForFences(s.handles.device, 1, &s.raw11_fence[slot], VK_TRUE, 2000000000ull) != VK_SUCCESS) return false;
    const VkCommandBuffer cmd = s.raw11_cmd[slot];
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkResetCommandBuffer(cmd, 0) != VK_SUCCESS || vkBeginCommandBuffer(cmd, &bi) != VK_SUCCESS) return false;
    auto unsubmitted = on_exit([&s] { s.discard_timing(); });
    HostDevice host{};
    host.instance = s.handles.instance; host.physical = s.handles.physical; host.device = s.handles.device;
    host.pipeline_robustness = s.pipeline_robustness();
    host.queue = s.access.queue; host.queue_family = s.access.family;
    const auto everything = [&] {
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT;
        mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             0, 1, &mb, 0, nullptr, 0, nullptr);
    };
    const RawLookup11 lookup = [&](IUnknown* texture) {
        RawImage out;
        const ResourceHandle h = d3d11_image(texture, device);
        if (!h.image) return out;
        out.image = h.image; out.format = h.format; out.width = h.width; out.height = h.height; out.layout = h.layout;
        out.usage = h.usage;
        return out;
    };
    everything();
    bool ok = false;
    try {
        ok = recorder(cmd, host, lookup);
    } catch (const std::exception& e) {
        log("[nr] %s", e.what());
        ok = false;
    }
    everything();
    if (vkEndCommandBuffer(cmd) != VK_SUCCESS) return false;
    if (!ok) return false;   // nothing submitted (the slot's fence stays signalled)
    if (vkResetFences(s.handles.device, 1, &s.raw11_fence[slot]) != VK_SUCCESS) return false;
    VkResult r;
    {
        QueueAccess::Held held(s.access);   // the game's recorded work goes in front (DXVK's flush in the lock)
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1; si.pCommandBuffers = &cmd;
        r = test_fault("raw11_submit") ? VK_ERROR_OUT_OF_DEVICE_MEMORY : vkQueueSubmit(s.access.queue, 1, &si, s.raw11_fence[slot]);
    }
    if (r != VK_SUCCESS) {   // the fence stays unsignalled: made again signalled so the slot is not waited on for ever
        vkDestroyFence(s.handles.device, s.raw11_fence[slot], nullptr);
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        if (test_fault("raw11_fence") || vkCreateFence(s.handles.device, &fi, nullptr, &s.raw11_fence[slot]) != VK_SUCCESS)
            s.raw11_fence[slot] = {};
        return false;
    }
    s.raw11_slot = (slot + 1) % Impl::kRaw11;
    unsubmitted.armed = false;
    return true;
}

bool Session::run_present(ID3D12Device* device, ID3D12GraphicsCommandList* list,
                          ID3D12Resource* back_buffer, unsigned width, unsigned height,
                          const Controls& controls) {
    auto& s = *impl_;
    s.current_feature = Impl::kUnnamedStack;   // legacy Present entry, private to this session
    if (s.failed || !device || !list || !back_buffer) return false;
    s.status.clear();
    if (!s.ensure_d3d12_device(device)) return false;
    const VkCommandBuffer cmd = command_buffer(list);
    if (!cmd) {   // (the bridge: this list cannot be cut now; the frame passes through)
        if (s.mode != Impl::Mode::Bridge) { s.status = "the command list exposes no Vulkan handle"; s.failed = true; }
        return false;
    }
    const auto target = colour_handle(device, back_buffer, D3D12_RESOURCE_STATE_PRESENT);
    if (!target.usable()) { s.status = describe_rejection(target, "back buffer"); return false; }
    if (!s.ensure_runtime(controls, target.width, target.height, target.format)) return false;

    // Here the network works on the game's own buffer: there is nothing to hand
    // anyone afterwards, the frame just has to come out enhanced.
    ColourFrame frame{};
    frame.image = target.image;
    frame.format = target.format;
    frame.width = target.width; frame.height = target.height;
    frame.before = frame.after = target.layout;
    try {
        TemporalFrame temporal{false, s.current_feature};
        s.runtime->record_temporal(cmd, frame, s.capture_controls(controls), temporal);
    } catch (const std::exception& e) {
        s.status = std::string("neural rendering failed: ") + e.what();
        s.failed = true;
        log("[nr] %s", s.status.c_str());
        return false;
    }
    return true;
}

// DXVK's Vulkan handles and its submission queue (once): a run's first need, and a raw recording's - which can come before
// any run (a wilsjo2 layer's HDR10 conversion on the ReShade route records before its first run)
bool Session::Impl::dxvk_setup(IUnknown* device) {
    if (dxvk) return true;
    if (failed) return false;
    log("[nr] d3d11: asking DXVK for its Vulkan handles");
    handles = d3d11_handles(device, &dxvk);
    log("[nr] d3d11: instance %p physical %p device %p interop %p",
        static_cast<void*>(handles.instance), static_cast<void*>(handles.physical),
        static_cast<void*>(handles.device), static_cast<void*>(dxvk));
    if (!handles.valid() || !dxvk) {
        if (dxvk) { dxvk->Release(); dxvk = nullptr; }
        status = "no Vulkan device underneath; this D3D11 game is not on DXVK";
        failed = true;
        log("[nr] %s", status.c_str());
        return false;
    }
    if (!d3d11_queue_access(dxvk, &access)) {
        status = "DXVK would not hand out its submission queue";
        failed = true;
        log("[nr] %s", status.c_str());
        return false;
    }
    return true;
}

bool Session::run_d3d11(const D3D11Frame& frame, const Controls& controls) {
    auto& s = *impl_;
    s.current_feature = frame.feature;   // which network memory a new frame size prefers (Impl::inframe)
    if (s.failed || !frame.device || !frame.target) return false;
    s.status.clear();

    // The native D3D11 (or D3D10) runtime: the bridge, on a Vulkan device of our own.
    Impl::Recording11 rec;
    rec.device = frame.device;   // on DXVK too: d3d11_image hides ReShade's device proxy from DXVK's interop call with it
    bool bridge = false;
    if (!s.dxvk && s.mode != Impl::Mode::Interop) {
        IDXGIVkInteropDevice* probe = nullptr;
        const bool interop = d3d11_handles(frame.device, &probe).valid();
        if (probe) probe->Release();
        if (s.decide_mode(interop)) {
            if (!s.begin11(frame.device, rec)) return false;
            bridge = true;
        }
    }
    // DXVK's interop device is the whole of this path: it is where the Vulkan
    // handles, the submission queue and the queue lock all come from.
    if (!bridge && !s.dxvk_setup(frame.device)) return false;

    // Said once per target, not once per frame: this pair used to be two of the
    // fifteen flushed lines every frame wrote (see first_sight in
    // nr_pe_interop.cpp). What the target is only changes when it changes.
    static VkImage traced_target = VK_NULL_HANDLE;
    const auto target = s.lookup11(rec, frame.target, true);
    if (!target) {
        s.status = "the D3D11 texture exposes no Vulkan image";
        return false;
    }
    if (target.image != traced_target) {
        traced_target = target.image;
        log("[nr] d3d11: queue family %u; target %ux%u format %u layout %u usage 0x%x",
            s.access.family, target.width, target.height, unsigned(target.format),
            unsigned(target.layout), unsigned(target.usage));
    }
    // The pass transfers into and out of whatever image it is given. DXVK tells
    // us what the image may be used for, so this is a check rather than a hope -
    // and a texture without these bits gets declined with a reason instead of
    // producing validation errors inside somebody's game.
    constexpr VkImageUsageFlags required =
        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if ((target.usage & required) != required) {
        s.status = "the game's texture cannot be copied to and from; nothing to run on";
        return false;
    }
    Controls renodx_controls{}, w2_controls{};
    renodx::Stage* renodx_stage = nullptr;
    if (frame.renodx) {
        if (!frame.motion && Impl::renodx_needs_motion(*frame.renodx)) {
            s.status = "the RenoDX-style option needs the motion vectors";
            return false;
        }
        const auto mv = frame.motion ? s.lookup11(rec, frame.motion, false) : ResourceHandle{};
        uint32_t nw = target.width, nh = target.height;
        s.renodx_extent(frame.feature, target.width, target.height, mv.width, mv.height, frame.renodx->settings, &nw, &nh);
        if (frame.renodx->settings.nr_enabled && !s.renodx_runtime(controls, nw, nh, &renodx_controls)) return false;
        if (!(renodx_stage = s.renodx_stage(frame.feature, target.width, target.height, nw, nh, target.format, *frame.renodx,
                                            mv.width, mv.height)))
            return false;
    } else if (frame.wilsjo2) {
        if (!s.wilsjo2_prepare(*frame.wilsjo2, frame.feature, target.width, target.height, target.format,
                               frame.motion != nullptr, controls, &w2_controls))
            return false;
    } else if (!s.ensure_runtime(controls, target.width, target.height, target.format)) return false;
    if (!bridge && (!s.ensure_own_command_buffer() || !s.wait_for_own_cmd())) return false;

    ColourFrame colour{};
    colour.image = target.image;
    colour.format = target.format;
    colour.width = target.width; colour.height = target.height;
    // Transition from the layout DXVK believes the image is in, and put it back:
    // the game's next use of its own texture must see what it left there.
    colour.before = colour.after = target.layout;
    // What DXVK says the image may be used for: with SAMPLED and STORAGE the runtime reads and
    // writes it in place at Model resolution below 100% instead of copying it out and back.
    colour.usage = target.usage;

    EngineFrame engine{};
    engine.feature = frame.feature;
    engine.colour = colour;
    engine.reset = frame.reset;   // (a size change is the stages' resize; the network's history: FeatureOwners)
    s.resized(frame.feature, colour.width, colour.height);
    bool w2_ran = true;   // a wilsjo2 layer's flow ran (else the frame was left as it came; its commands still go in)
    engine.motion_scale_x = frame.motion_scale_x;
    engine.motion_scale_y = frame.motion_scale_y;
    engine.depth_inverted = frame.depth_inverted;
    const bool motion = frame.motion && fill(&engine.motion, s.lookup11(rec, frame.motion, false));
    if (frame.depth) fill(&engine.depth, s.lookup11(rec, frame.depth, false));

    auto unsubmitted = on_exit([&s] { s.discard_timing(); });
    const VkCommandBuffer cmd = bridge ? s.bdev->command_buffer(rec.job) : s.own_cmd;
    // An unsplit frame reuse network run's parts (PresentPieces): this path submits its own work - the further command
    // buffers go after the first, each alone (its own GPU job); the run ends in the last one handed out. On the bridge
    // they are the job's own (bridge::Device::piece), submitted with it by finish11.
    std::vector<VkCommandBuffer> parts;
    PresentPieces pieces;
    pieces.next_vk = [&s, &parts] { return vk_piece_begin(s.handles.device, s.pool, s.own_pieces, parts, "D3D11 (ReShade)"); };
    pieces.staged = staged_host_parts_possible();   // (the ReShade route's pacer holds a present that can go between the parts:
                                                    // the parts staged at the submit below)
    const PiecesOn pieces_on(bridge ? nullptr : &pieces);
    bridge::Job* const job = bridge ? rec.job : nullptr;
    Impl::PieceScope piece_scope(s, bridge ? std::function<VkCommandBuffer()>([&s, job] { return s.bdev->piece(job); })
                                           : s.vk_piece_next());
    try {
        if (!bridge) {
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            vkResetCommandBuffer(cmd, 0);
            vkBeginCommandBuffer(cmd, &bi);
        }
        if (frame.wilsjo2) {
            OwnOuterRun timing(*this, cmd, s.call_layer > 0 && !s.outer_open);
            Wilsjo2Frame wf = *frame.wilsjo2;
            wf.estimate_motion = wf.estimate_motion || frame.estimate_motion;
            w2_ran = s.record_wilsjo2(cmd, colour, engine, w2_controls, wf);
        } else if (renodx_stage) {
            if (!motion && Impl::renodx_needs_motion(*frame.renodx)) { if (!bridge) vkEndCommandBuffer(cmd); return false; }
            if (!s.record_renodx(cmd, *renodx_stage, colour, colour, engine, renodx_controls, *frame.renodx)) {
                if (!bridge) vkEndCommandBuffer(cmd);
                return false;
            }
        } else {
            OwnOuterRun timing(*this, cmd, s.call_layer > 0 && !s.outer_open);

            s.advance_terminal(cmd);
            if (motion) s.runtime->record_engine(cmd, engine, s.capture_controls(controls));
            else if (frame.estimate_motion) {
                TemporalFrame temporal{engine.reset, frame.feature};
                s.runtime->record_temporal(cmd, colour, s.capture_controls(controls), temporal);
            } else s.runtime->record(cmd, colour, s.capture_controls(controls), frame.reset);

        }
        if (!bridge) {
            vkEndCommandBuffer(s.own_cmd);
            if (!vk_end_parts(parts)) {   // (nothing of this run is submitted: as a failed submit)
                static std::atomic<bool> said{false};
                if (!said.exchange(true))
                    log("[nr] D3D11 (ReShade): a command buffer of a network run in parts could not be ended; that frame goes "
                        "on without NR's work");
                s.status = "its run could not be recorded (see the log)";
                return false;
            }
        }
    } catch (const std::exception& e) {
        s.status = std::string("neural rendering failed: ") + e.what();
        s.failed = true;
        log("[nr] %s", s.status.c_str());
        return false;
    }

    if (bridge) {
        if (!s.finish11(rec)) return false;
        unsubmitted.armed = false;
        return w2_ran;
    }
    // Everything the game has recorded goes in front of us - that is what the
    // flush inside the lock is for - and then our submit happens with the queue
    // held, because DXVK shares one VkQueue with everything else in the process.
    VkResult r = VK_SUCCESS;
    PartsGate gate;   // (staged: the parts with a present held - pieces.staged)
    if (pieces.staged && !parts.empty()) {
        gate = staged_host_parts_gate();
        if (!gate.active && gate.now) staged_count(StagedOutcome::closed, gate.now());
    }
    bool staged = false;
    if (gate.active) {   // DXVK's flush on this thread (the game's work first), then its submission lock per submit
        { QueueAccess::Held flushed(s.access); }
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1; si.pCommandBuffers = &s.own_cmd;
        bool went = false;
        staged = vk_submit_parts_staged(s.handles.device, s.access.queue, si, VkSubmitInfo{VK_STRUCTURE_TYPE_SUBMIT_INFO},
                                        parts, s.own_fence, s.own_marks, gate, s.access.lock_quiet, s.access.unlock_quiet,
                                        r, went, "own_submit", "D3D11 (ReShade)");
        if (staged && r == VK_SUCCESS) s.own_cmd_pending = true;
    }
    if (!staged) {
        QueueAccess::Held held(s.access);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1; si.pCommandBuffers = &s.own_cmd;
        r = test_fault("own_submit") ? VK_ERROR_OUT_OF_DEVICE_MEMORY
            : vkQueueSubmit(s.access.queue, 1, &si, parts.empty() ? s.own_fence : VK_NULL_HANDLE);
        if (r == VK_SUCCESS && !parts.empty())   // (the parts, each alone; the fence on the last)
            r = vk_submit_parts(s.access.queue, VkSubmitInfo{VK_STRUCTURE_TYPE_SUBMIT_INFO}, parts, s.own_fence, "D3D11 (ReShade)");
        if (r == VK_SUCCESS) s.own_cmd_pending = true;
    }
    if (r != VK_SUCCESS) {
        s.status = "the submit on the game's queue failed";
        return false;
    }
    unsubmitted.armed = false;
    return w2_ran;
}

bool Session::run_present_vulkan(const DeviceHandles& handles, VkQueue queue, uint32_t family,
                                 VkImage image, VkFormat format, uint32_t width, uint32_t height,
                                 uint32_t slot_index, uint32_t slot_count,
                                 const VkSemaphore* wait, uint32_t wait_count,
                                 VkSemaphore* signalled, bool temporal,
                                 const Controls& controls) {
    auto& s = *impl_;
    s.current_feature = Impl::kUnnamedStack;   // legacy Present entry, private to this session
    if (s.failed || !image || !queue || !handles.valid() || !signalled) return false;
    s.status.clear();
    s.handles = handles;
    s.access.queue = queue;
    s.access.family = family;
    s.access.lock = nullptr;      // this queue is the game's and we are inside its present
    s.access.unlock = nullptr;

    // A game that alternates between two swapchain extents - 007 First Light
    // cycles 3840x2160 and 3840x2096 at startup and on every mode change - would
    // otherwise rebuild the whole network on each one: four gigabytes
    // reallocated, the weights re-uploaded, and the history thrown away. A
    // discarded history closes the temporal gate for that frame, which changes
    // the picture visibly, and doing it every other frame is exactly what a
    // flicker is.
    //
    // So an extent that does not match the built network does not rebuild it: it
    // is counted, the frame is left alone, and the rebuild happens only once the
    // new extent has actually settled. A real resolution change costs half a
    // second of untouched frames; an alternation costs nothing at all.
    if (s.runtime && (s.width != width || s.height != height) && !s.have_runtime(width, height)) {
        if (s.pending_w != width || s.pending_h != height) {
            s.pending_w = width; s.pending_h = height; s.pending_frames = 0;
        }
        if (++s.pending_frames < 30) return false;
        log("[nr] the swapchain has been %ux%u for %u frames; rebuilding from %ux%u",
            width, height, s.pending_frames, s.width, s.height);
    }
    s.pending_frames = 0;

    if (!s.ensure_slots(slot_count)) return false;
    if (slot_index >= s.slots.size()) return false;
    auto& slot = s.slots[slot_index];

    // Every slot, not just this one.
    //
    // The runtime's contract is explicit that the caller serialises uses of its
    // scratch arena, and the per-image slots defeat exactly that: with three
    // swapchain images, three of our command buffers can be executing at once,
    // all reading and writing one activation arena and one history image. The
    // result is frames that alternate between right and wrong, which is what a
    // flickering picture is.
    //
    // So the slots stay - a binary semaphore still needs one per image, and the
    // present depends on that - but only one pass is ever in flight. It costs a
    // pipeline bubble, which is the price of the arena being shared.
    for (auto& other : s.slots) if (!s.wait_slot(other)) return false;
    // Only after the slot is free: rebuilding the runtime destroys images this
    // slot's command buffer may still be reading.
    if (!s.ensure_runtime(controls, width, height, format)) return false;

    // A swapchain image at present time is in PRESENT_SRC. The pass transfers in
    // and out of it, and leaves it exactly as it found it: the present that
    // follows is entitled to the layout it was promised.
    ColourFrame colour{};
    colour.image = image;
    colour.format = format;
    colour.width = width; colour.height = height;
    colour.before = colour.after = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

    static bool first = true;
    if (first) log("[nr] first fallback frame: %ux%u format %d on queue family %u, image %u of %u",
                   width, height, int(format), family, slot_index, slot_count);
    auto unsubmitted = on_exit([&s] { s.discard_timing(); });
    try {
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkResetCommandBuffer(slot.cmd, 0);
        vkBeginCommandBuffer(slot.cmd, &bi);
        if (temporal) {
            TemporalFrame frame{false, s.current_feature};
            s.runtime->record_temporal(slot.cmd, colour, s.capture_controls(controls), frame);
        } else {
            s.runtime->record(slot.cmd, colour, s.capture_controls(controls));
        }
        vkEndCommandBuffer(slot.cmd);
    } catch (const std::exception& e) {
        s.status = std::string("neural rendering failed: ") + e.what();
        s.failed = true;
        log("[nr] %s", s.status.c_str());
        return false;
    }

    // One wait stage per semaphore, as the spec requires.
    std::vector<VkPipelineStageFlags> stages(wait_count, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.waitSemaphoreCount = wait_count;
    si.pWaitSemaphores = wait_count ? wait : nullptr;
    si.pWaitDstStageMask = wait_count ? stages.data() : nullptr;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &slot.cmd;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &slot.done;
    if (test_fault("slot_submit") || vkQueueSubmit(queue, 1, &si, slot.fence) != VK_SUCCESS) {
        s.status = "the submit before present failed";
        return false;
    }
    slot.pending = true;
    unsubmitted.armed = false;
    *signalled = slot.done;
    if (first) { first = false; log("[nr] first fallback frame submitted"); }
    return true;
}

void Session::set_vulkan_queue(VkQueue queue, uint32_t family) {
    if (!queue) return;
    impl_->access.queue = queue;
    impl_->access.family = family;
    // The caller records into the command buffer the upscaler handed over, which the game submits itself; only the
    // builds submit here (the weight upload, on the background thread), onto the game's own queue. Vulkan wants
    // every call on one queue serialised: on the .asi route the game's queue calls take the queue's lock
    // (vkdevice::enable_queue_locks), and ours take it too. Elsewhere (ReShade as a Vulkan layer serialises its own)
    // there is no lock to take, as before.
    if (vkdevice::queue_locks_enabled()) {
        impl_->access.lock = impl_->access.lock_quiet = [queue] { vkdevice::lock_queue(queue); };
        impl_->access.unlock = impl_->access.unlock_quiet = [queue] { vkdevice::unlock_queue(queue); };
    } else {
        impl_->access.lock = nullptr;
        impl_->access.unlock = nullptr;
    }
}

void Session::set_queue_lock(std::function<void()> lock, std::function<void()> unlock) {
    impl_->access.lock = impl_->access.lock_quiet = lock;
    impl_->access.unlock = impl_->access.unlock_quiet = unlock;
}

void Session::set_vulkan_handles(const DeviceHandles& handles) {
    if (handles.valid()) impl_->handles = handles;
}

void Session::run_waiting_parts(uint64_t present, VkQueue queue, uint32_t family) {
    auto& s = *impl_;
    s.own_part_lists = true;
    s.part_queue = queue; s.part_family = family;
    if (present == s.parts_present) return;   // (once a Present: the parts its own recordings leave wait for the next)
    s.parts_present = present;
    const auto run = [](std::unique_ptr<frame_reuse::Stage>& r) { if (r && r->pending()) (void)r->advance_now(); };
    for (auto& item : s.renodx) { run(item.second.reuse); run(item.second.pair_fields.reuse); run(item.second.finishing_reuse); }
    for (auto& item : s.w2) { run(item.second.reuse); run(item.second.pair_fields.reuse); }
}

// A waiting frame reuse part (Session::run_waiting_parts): recorded by the stage into a list of the session's, of the
// session's queue family (its parts' lists are), submitted now on ReShade's queue. False: none went (the stage lets it go).
bool Session::Impl::submit_part(const std::function<void(VkCommandBuffer)>& record) {
    if (!part_queue || part_family != access.family || !handles.device) {
        if (!part_said) {
            part_said = true;
            log("[nr] frame reuse (the ReShade route, Vulkan): ReShade's queue %s - a network run in parts cannot go on",
                part_queue ? "is not of the queue family NR records for" : "was not seen");
        }
        return false;
    }
    if (!part_pool) {
        VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pci.queueFamilyIndex = part_family;
        if (vkCreateCommandPool(handles.device, &pci, nullptr, &part_pool) != VK_SUCCESS) { part_pool = {}; return false; }
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = part_pool; ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ai.commandBufferCount = kPartLists;
        bool made = vkAllocateCommandBuffers(handles.device, &ai, part_cmd) == VK_SUCCESS;
        for (int i = 0; made && i < kPartLists; ++i) {
            VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
            made = vkCreateFence(handles.device, &fi, nullptr, &part_fence[i]) == VK_SUCCESS;
        }
        if (!made) {
            for (VkFence& f : part_fence) if (f) { vkDestroyFence(handles.device, f, nullptr); f = {}; }
            vkDestroyCommandPool(handles.device, part_pool, nullptr);
            part_pool = {};
            return false;
        }
    }
    const int slot = part_slot;
    if (!part_fence[slot]) {   // a failed submit's fence that could not be made again (below): made here, or none goes now
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        if (vkCreateFence(handles.device, &fi, nullptr, &part_fence[slot]) != VK_SUCCESS) { part_fence[slot] = {}; return false; }
    }
    if (vkWaitForFences(handles.device, 1, &part_fence[slot], VK_TRUE, 2000000000ull) != VK_SUCCESS) return false;
    const VkCommandBuffer cmd = part_cmd[slot];
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkResetCommandBuffer(cmd, 0) != VK_SUCCESS || vkBeginCommandBuffer(cmd, &bi) != VK_SUCCESS) return false;
    try {
        record(cmd);
    } catch (const std::exception& e) {
        log("[nr] %s", e.what());
        vkEndCommandBuffer(cmd);
        return false;
    }
    if (vkEndCommandBuffer(cmd) != VK_SUCCESS) return false;
    if (vkResetFences(handles.device, 1, &part_fence[slot]) != VK_SUCCESS) return false;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1; si.pCommandBuffers = &cmd;
    vkdevice::lock_queue(part_queue);   // (the game's queue calls take it while Even frame pacing holds presents)
    const VkResult r = test_fault("part_submit") ? VK_ERROR_OUT_OF_DEVICE_MEMORY : vkQueueSubmit(part_queue, 1, &si, part_fence[slot]);
    vkdevice::unlock_queue(part_queue);
    if (r != VK_SUCCESS) {   // the fence stays unsignalled: made again signalled so the slot is not waited on for ever
        vkDestroyFence(handles.device, part_fence[slot], nullptr);
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        if (vkCreateFence(handles.device, &fi, nullptr, &part_fence[slot]) != VK_SUCCESS) part_fence[slot] = {};
        return false;
    }
    part_slot = (slot + 1) % kPartLists;
    return true;
}

void Session::pieces_on_queue(VkQueue queue, uint32_t family, ID3D12CommandQueue* d3d12_queue, std::function<void()> flush) {
    auto& s = *impl_;
    s.qp = {};
    if (!flush || (!queue && !d3d12_queue)) return;
    if (d3d12_queue) {   // (DIRECT lists: only on a DIRECT queue)
        const D3D12_COMMAND_QUEUE_DESC d = d3d12_queue->GetDesc();
        if (d.Type != D3D12_COMMAND_LIST_TYPE_DIRECT) return;
    }
    s.qp.vk = queue; s.qp.vk_family = family; s.qp.d3d12 = d3d12_queue; s.qp.flush = std::move(flush);
}

bool Session::Impl::qp_vk_slot() {
    if (!qp_vk_parts.empty()) return true;   // (checked at this run's first part)
    if (qp_pool && qp_pool_family != qp.vk_family) {   // ReShade's queue of another family: the ring anew
        bool idle = true;
        for (VkFence f : qp_fence) if (f) idle = vkWaitForFences(handles.device, 1, &f, VK_TRUE, 2000000000ull) == VK_SUCCESS && idle;
        if (!idle) return false;
        for (VkFence& f : qp_fence) if (f) { vkDestroyFence(handles.device, f, nullptr); f = {}; }
        for (auto& v : qp_marks) { for (VkFence f : v) vkDestroyFence(handles.device, f, nullptr); v.clear(); }
        vkDestroyCommandPool(handles.device, qp_pool, nullptr);
        qp_pool = {};
        for (auto& v : qp_vk) v.clear();
    }
    if (!qp_pool) {
        VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pci.queueFamilyIndex = qp.vk_family;
        if (vkCreateCommandPool(handles.device, &pci, nullptr, &qp_pool) != VK_SUCCESS) { qp_pool = {}; return false; }
        qp_pool_family = qp.vk_family;
    }
    VkFence& f = qp_fence[qp_slot];
    if (!f) {
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        if (vkCreateFence(handles.device, &fi, nullptr, &f) != VK_SUCCESS) { f = {}; return false; }
    }
    return vkWaitForFences(handles.device, 1, &f, VK_TRUE, 2000000000ull) == VK_SUCCESS;
}

bool Session::Impl::qp_d3d12_slot(ID3D12Device* device) {
    if (!qp_d3d12_parts.empty()) return true;   // (checked at this run's first part)
    if (qp_d3d12_device && qp_d3d12_device != device) {
        qp_release();   // (another device: its objects go)
        if (qp_d3d12_device && qp_d3d12_device != device) return false;
    }
    if (!qp_d3d12_fence) {
        if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&qp_d3d12_fence)))) { qp_d3d12_fence = nullptr; return false; }
        qp_d3d12_device = device;
        qp_d3d12_value = 0;
        std::fill(std::begin(qp_d3d12_done), std::end(qp_d3d12_done), 0);
    }
    const UINT64 completed = qp_d3d12_fence->GetCompletedValue();
    if (completed == UINT64_MAX) return false;
    if (completed >= qp_d3d12_done[qp_slot]) return true;
    if (!qp_event) qp_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!qp_event || FAILED(qp_d3d12_fence->SetEventOnCompletion(qp_d3d12_done[qp_slot], qp_event))) return false;
    return WaitForSingleObject(qp_event, 2000) == WAIT_OBJECT_0;
}

void Session::Impl::qp_release() {
    if (qp_pool) {   // nothing freed while the GPU may still run it (not done in 2 s: left as it is)
        bool idle = true;
        for (VkFence f : qp_fence) if (f) idle = vkWaitForFences(handles.device, 1, &f, VK_TRUE, 2000000000ull) == VK_SUCCESS && idle;
        if (idle) {
            for (VkFence& f : qp_fence) if (f) { vkDestroyFence(handles.device, f, nullptr); f = {}; }
        for (auto& v : qp_marks) { for (VkFence f : v) vkDestroyFence(handles.device, f, nullptr); v.clear(); }
            vkDestroyCommandPool(handles.device, qp_pool, nullptr);
            qp_pool = {};
            for (auto& v : qp_vk) v.clear();
        }
    }
    if (qp_d3d12_fence) {
        const UINT64 completed = qp_d3d12_fence->GetCompletedValue();
        bool idle = completed != UINT64_MAX;
        if (idle)
            for (uint64_t v : qp_d3d12_done) idle = idle && completed >= v;
        if (!idle && completed != UINT64_MAX && (qp_event || (qp_event = CreateEventW(nullptr, FALSE, FALSE, nullptr))) &&
            SUCCEEDED(qp_d3d12_fence->SetEventOnCompletion(qp_d3d12_value, qp_event)))
            idle = WaitForSingleObject(qp_event, 2000) == WAIT_OBJECT_0;
        if (idle) {
            for (auto& v : qp_d3d12) d3d12_release_pieces(v);
            qp_d3d12_fence->Release();
            qp_d3d12_fence = nullptr;
            qp_d3d12_device = nullptr;
        }
    }
    if (qp_event && !qp_d3d12_fence) { CloseHandle(qp_event); qp_event = nullptr; }
}

Session::Impl::QueuePiecesRun::QueuePiecesRun(Impl& impl, ID3D12Device* d3d12_device) : s(impl), device(d3d12_device) {
    // (only where the session was asked to - Session::pieces_on_queue - and no host gives parts of its own)
    if (!s.qp.flush || t_present_pieces || (d3d12_device ? !s.qp.d3d12 : !s.qp.vk)) { s.qp = {}; return; }
    active = true;
    s.qp_vk_parts.clear();
    s.qp_d3d12_parts.clear();
    if (device) pieces.next_d3d12 = [this]() -> ID3D12GraphicsCommandList* {
        if (!s.qp_d3d12_slot(device)) return nullptr;
        return d3d12_piece_begin(device, s.qp_d3d12[s.qp_slot], s.qp_d3d12_parts, "the ReShade route (D3D12)");
    };
    else pieces.next_vk = [this]() -> VkCommandBuffer {
        if (!s.qp_vk_slot()) return VK_NULL_HANDLE;
        return vk_piece_begin(s.handles.device, s.qp_pool, s.qp_vk[s.qp_slot], s.qp_vk_parts, "the ReShade route (Vulkan)");
    };
    pieces.staged = staged_host_parts_possible();   // (the ReShade route's pacer holds a present that can go between the parts:
                                                    // the parts staged at the end)
    on.emplace(&pieces);
}

Session::Impl::QueuePiecesRun::~QueuePiecesRun() {
    if (!active) return;
    on.reset();
    const std::function<void()> flush = std::move(s.qp.flush);
    const QueuePieces q = s.qp;
    s.qp = {};
    if (device) {
        if (s.qp_d3d12_parts.empty()) return;
        std::vector<ID3D12GraphicsCommandList*> parts;
        parts.swap(s.qp_d3d12_parts);
        if (!d3d12_close_parts(parts)) {   // (its recording lost: the parts never run - the network starts afresh)
            if (!s.qp_said) { s.qp_said = true; log("[nr] the ReShade route (D3D12): a list of a network run in parts could not be closed; that frame's later parts did not run"); }
            nr::gpu::split_runs_abandoned.fetch_add(1, std::memory_order_acq_rel);
            return;
        }
        PartsGate gate;   // (staged: the parts with a present held - pieces.staged)
        if (pieces.staged) {
            gate = staged_host_parts_gate();
            if (gate.active && !s.qp_event) s.qp_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (gate.active && !s.qp_event) {
                gate.active = false;
                static std::atomic<bool> said{false};
                if (!said.exchange(true))
                    log("[nr] the ReShade route (D3D12): the parts' event could not be made: the network's parts go to the "
                        "GPU at once (the held present waits for all of them)");
            }
            if (!gate.active && gate.now) staged_count(StagedOutcome::closed, gate.now());
        }
        if (gate.active)   // (ReShade's list - the run's first part - goes first: the head)
            d3d12_execute_parts_staged(q.d3d12, flush, parts, s.qp_d3d12_fence, s.qp_event, s.qp_d3d12_value, gate,
                                       "the ReShade route (D3D12)");
        else {
            flush();   // ReShade's list - the run's first part - goes first
            d3d12_execute_parts(q.d3d12, parts);
        }
        const uint64_t v = ++s.qp_d3d12_value;
        if (SUCCEEDED(q.d3d12->Signal(s.qp_d3d12_fence, v))) s.qp_d3d12_done[s.qp_slot] = v;
        s.qp_slot = (s.qp_slot + 1) % kQpSlots;
        return;
    }
    if (s.qp_vk_parts.empty()) return;
    std::vector<VkCommandBuffer> parts;
    parts.swap(s.qp_vk_parts);
    if (!vk_end_parts(parts) || vkResetFences(s.handles.device, 1, &s.qp_fence[s.qp_slot]) != VK_SUCCESS) {
        if (!s.qp_said) { s.qp_said = true; log("[nr] the ReShade route (Vulkan): a command buffer of a network run in parts could not be ended; that frame's later parts did not run"); }
        nr::gpu::split_runs_abandoned.fetch_add(1, std::memory_order_acq_rel);
        return;
    }
    PartsGate gate;   // (staged: the parts with a present held - pieces.staged)
    if (pieces.staged) {
        gate = staged_host_parts_gate();
        if (!gate.active && gate.now) staged_count(StagedOutcome::closed, gate.now());
    }
    VkResult r = VK_SUCCESS;
    bool staged = false;
    if (gate.active) {   // (ReShade's list - the run's first part - flushed after the mark before it; the head: its mark)
        const VkQueue vq = q.vk;
        bool went = false;
        staged = vk_submit_parts_staged(s.handles.device, vq, VkSubmitInfo{VK_STRUCTURE_TYPE_SUBMIT_INFO},
                                        VkSubmitInfo{VK_STRUCTURE_TYPE_SUBMIT_INFO}, parts, s.qp_fence[s.qp_slot],
                                        s.qp_marks[s.qp_slot], gate, [vq] { vkdevice::lock_queue(vq); },
                                        [vq] { vkdevice::unlock_queue(vq); }, r, went, nullptr, "the ReShade route (Vulkan)",
                                        flush);
        if (staged && !went) {   // (the mark after ReShade's list did not go: nor did the parts)
            static std::atomic<bool> said{false};
            if (!said.exchange(true))
                log("[nr] the ReShade route (Vulkan): a part of a network run in parts could not be submitted (%d); that "
                    "frame's later parts did not run (the network starts afresh)", int(r));
            nr::gpu::split_runs_abandoned.fetch_add(1, std::memory_order_acq_rel);
        }
    }
    if (!staged) {
        flush();   // ReShade's list - the run's first part - goes first
        vkdevice::lock_queue(q.vk);   // (the game's queue calls take it while Even frame pacing holds presents)
        r = vk_submit_parts(q.vk, VkSubmitInfo{VK_STRUCTURE_TYPE_SUBMIT_INFO}, parts, s.qp_fence[s.qp_slot],
                            "the ReShade route (Vulkan)");
        vkdevice::unlock_queue(q.vk);
    }
    if (r != VK_SUCCESS) {   // the fence stays unsignalled: made again signalled so the slot is not waited on for ever
        vkDestroyFence(s.handles.device, s.qp_fence[s.qp_slot], nullptr);
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        if (vkCreateFence(s.handles.device, &fi, nullptr, &s.qp_fence[s.qp_slot]) != VK_SUCCESS) s.qp_fence[s.qp_slot] = {};
    }
    s.qp_slot = (s.qp_slot + 1) % kQpSlots;
}

VkImageView Session::vulkan_output_view() const { return impl_->vk_output_view; }

VkImage Session::run_vulkan(const DeviceHandles& handles, VkCommandBuffer cmd,
                            const VulkanFrame& frame, const Controls& controls) {
    auto& s = *impl_;
    s.current_feature = frame.feature;   // which network memory a new frame size prefers (Impl::inframe)
    if (s.failed || !cmd || !frame.colour || !handles.valid()) return VK_NULL_HANDLE;
    s.status.clear();
    s.handles = handles;

    // A Vulkan game gives us no D3D12 resource to hand back, so the output is a
    // plain VkImage of our own rather than one borrowed from a D3D12 allocation -
    // unless the caller takes the answer in its own image (VulkanFrame::in_place).
    Controls renodx_controls{}, w2_controls{};
    renodx::Stage* renodx_stage = nullptr;
    if (frame.renodx) {
        if (!frame.motion && Impl::renodx_needs_motion(*frame.renodx)) {
            s.status = "the RenoDX-style option needs the motion vectors";
            return VK_NULL_HANDLE;
        }
        uint32_t nw = frame.width, nh = frame.height;
        s.renodx_extent(frame.feature, frame.width, frame.height,
                        frame.motion_subrect.width ? frame.motion_subrect.width : frame.motion_width,
                        frame.motion_subrect.height ? frame.motion_subrect.height : frame.motion_height,
                        frame.renodx->settings, &nw, &nh);
        if (frame.renodx->settings.nr_enabled && !s.renodx_runtime(controls, nw, nh, &renodx_controls))
            return VK_NULL_HANDLE;
        if (!(renodx_stage = s.renodx_stage(frame.feature, frame.width, frame.height, nw, nh, frame.colour_format,
                                            *frame.renodx, frame.motion_width, frame.motion_height)))
            return VK_NULL_HANDLE;
    } else if (frame.wilsjo2) {
        if (!s.wilsjo2_prepare(*frame.wilsjo2, frame.feature, frame.width, frame.height, frame.colour_format,
                               frame.motion != VK_NULL_HANDLE, controls, &w2_controls))
            return VK_NULL_HANDLE;
    } else {
    if (!frame.in_place && !s.vk_output_valid(frame.width, frame.height, frame.colour_format)) {
        if (!s.ensure_vk_output(frame.width, frame.height, frame.colour_format))
            return VK_NULL_HANDLE;
    }
    s.size_hint_px = std::max(uint64_t(frame.motion ? frame.motion_width : 0) * (frame.motion ? frame.motion_height : 0),
                              uint64_t(frame.depth ? frame.depth_width : 0) * (frame.depth ? frame.depth_height : 0));
    if (!s.ensure_runtime(controls, frame.width, frame.height, frame.colour_format))
        return VK_NULL_HANDLE;
    }

    ColourFrame colour{};
    colour.image = frame.in_place ? frame.colour : s.vk_output;
    colour.format = frame.colour_format;
    colour.width = frame.width; colour.height = frame.height;
    colour.before = colour.after = frame.in_place ? frame.colour_layout : VK_IMAGE_LAYOUT_GENERAL;
    if (frame.in_place) colour.usage = frame.colour_usage;
    // (the .asi, a dynamic resolution) an image of its own larger than the picture: its extent (read through copies)
    const auto vk_extent = [](ColourFrame& c, uint32_t iw, uint32_t ih) { if (iw || ih) { c.image_width = std::max(iw, c.width); c.image_height = std::max(ih, c.height); } };
    if (frame.in_place) vk_extent(colour, frame.colour_image_width, frame.colour_image_height);

    EngineFrame engine{};
    engine.colour = colour;
    // The caller's colour read in place and its output written directly (the engine path with
    // the model applied): the copy into vk_output, the copy into the runtime's input and the
    // write-back all go. Anything else keeps the copies below.
    const bool direct = !frame.in_place && frame.output && frame.motion && s.runtime && s.runtime->takes_target(controls) &&
                        (frame.colour_usage & VK_IMAGE_USAGE_SAMPLED_BIT) &&
                        !(std::getenv("NR_VK_COPY") && std::atoi(std::getenv("NR_VK_COPY")));
    if (direct) {
        engine.colour.image = frame.colour;
        engine.colour.before = engine.colour.after = frame.colour_layout;
        engine.colour.usage = frame.colour_usage;
        vk_extent(engine.colour, frame.colour_image_width, frame.colour_image_height);
        engine.target = colour;
        engine.target.image = frame.output;
        engine.target.before = engine.target.after = frame.output_layout;
        engine.target.usage = frame.output_usage;
        engine.target.image_width = engine.target.image_height = 0;
        vk_extent(engine.target, frame.output_image_width, frame.output_image_height);
    }
    engine.feature = frame.feature;
    engine.reset = frame.reset;
    s.resized(frame.feature, frame.width, frame.height);   // (the network's history: FeatureOwners in Runtime::record)
    engine.motion_scale_x = frame.motion_scale_x;
    engine.motion_scale_y = frame.motion_scale_y;
    engine.depth_inverted = frame.depth_inverted;
    if (frame.motion) {
        engine.motion.image = frame.motion;
        engine.motion.format = frame.motion_format;
        engine.motion.width = frame.motion_width;
        engine.motion.height = frame.motion_height;
        engine.motion.before = engine.motion.after = frame.motion_layout;
        engine.motion.usage = frame.motion_usage;
        engine.motion_texture_width = engine.motion.width; engine.motion_texture_height = engine.motion.height;
        apply_guide_subrect(&engine.motion, frame.motion_subrect, "motion-vector", &engine.motion_x, &engine.motion_y);
    }
    if (frame.history) {   // a wilsjo2 layer's Interleaved pass: the history it made (GENERAL)
        engine.history.image = frame.history;
        engine.history.format = frame.history_format;
        engine.history.width = frame.history_width;
        engine.history.height = frame.history_height;
        vk_extent(engine.history, frame.history_image_width, frame.history_image_height);
        engine.history.before = engine.history.after = VK_IMAGE_LAYOUT_GENERAL;
        engine.history.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
    }
    if (frame.depth) {
        engine.depth.image = frame.depth;
        engine.depth.format = frame.depth_format;
        engine.depth.width = frame.depth_width;
        engine.depth.height = frame.depth_height;
        engine.depth.before = engine.depth.after = frame.depth_layout;
        engine.depth.usage = frame.depth_usage;
        apply_guide_subrect(&engine.depth, frame.depth_subrect, "depth", &engine.depth_x, &engine.depth_y);
    }

    if (frame.wilsjo2) {   // a wilsjo2 layer (the ReShade route): its flow on `colour`, in place
        ColourFrame in{};
        in.image = frame.colour; in.format = frame.colour_format; in.width = frame.width; in.height = frame.height;
        in.before = in.after = frame.colour_layout; in.usage = frame.colour_usage;
        vk_extent(in, frame.colour_image_width, frame.colour_image_height);
        engine.colour = in;
        bool ran = false;
        Impl::QueuePiecesRun queue_pieces(s, nullptr);
        Impl::PieceScope piece_scope(s, s.vk_piece_next());   // (PresentPieces: an unsplit network's parts, as below)
        try {
            OwnOuterRun timing(*this, cmd, s.call_layer > 0 && !s.outer_open);
            ran = s.record_wilsjo2(cmd, in, engine, w2_controls, *frame.wilsjo2);
        } catch (const std::exception& e) {
            s.status = std::string("neural rendering failed: ") + e.what();
            s.failed = true;
            log("[nr] %s", s.status.c_str());
            return VK_NULL_HANDLE;
        }
        return ran ? frame.colour : VK_NULL_HANDLE;
    }
    if (renodx_stage) {
        ColourFrame in{}, out{};
        in.image = frame.colour; in.format = frame.colour_format; in.width = frame.width; in.height = frame.height;
        in.before = in.after = frame.colour_layout; in.usage = frame.colour_usage;
        vk_extent(in, frame.colour_image_width, frame.colour_image_height);
        const bool to_output = !frame.in_place && frame.output;
        out = in;
        if (to_output) {
            out.image = frame.output; out.before = out.after = frame.output_layout; out.usage = frame.output_usage;
            out.image_width = out.image_height = 0;
            vk_extent(out, frame.output_image_width, frame.output_image_height);
        }
        ColourFrame exposure{};
        const ColourFrame* ex = nullptr;
        if (frame.renodx->vk_exposure) {
            exposure.image = frame.renodx->vk_exposure; exposure.format = frame.renodx->vk_exposure_format;
            exposure.width = frame.renodx->vk_exposure_width; exposure.height = frame.renodx->vk_exposure_height;
            exposure.before = exposure.after = VK_IMAGE_LAYOUT_GENERAL;
            ex = &exposure;
        }
        // (PresentPieces) the host's further command buffers for an unsplit frame reuse network run's parts: the run goes on
        // in the last one handed (the host's continuation, PresentPieces::last_vk); the ReShade route's: the session's own
        Impl::QueuePiecesRun queue_pieces(s, nullptr);
        Impl::PieceScope piece_scope(s, s.vk_piece_next());
        if (!s.record_renodx(cmd, *renodx_stage, in, out, engine, renodx_controls, *frame.renodx, ex)) return VK_NULL_HANDLE;
        return out.image;
    }
    OwnOuterRun timing(*this, cmd, s.call_layer > 0 && !s.outer_open);
    if (direct) {
        try {

            s.runtime->record_engine(cmd, engine, s.capture_controls(controls));

        } catch (const std::exception& e) {
            s.status = std::string("neural rendering failed: ") + e.what();
            s.failed = true;
            log("[nr] %s", s.status.c_str());
            return VK_NULL_HANDLE;
        }
        return frame.output;
    }
    if (frame.in_place) {
        try {

            s.advance_terminal(cmd);
            if (frame.motion) s.runtime->record_engine(cmd, engine, s.capture_controls(controls));
            else s.runtime->record(cmd, colour, s.capture_controls(controls), engine.reset);

        } catch (const std::exception& e) {
            s.status = std::string("neural rendering failed: ") + e.what();
            s.failed = true;
            log("[nr] %s", s.status.c_str());
            return VK_NULL_HANDLE;
        }
        return frame.colour;
    }
    try {
        VkImageCopy copy{};
        copy.srcSubresource = copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.extent = {frame.width, frame.height, 1};
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        b.oldLayout = frame.colour_layout; b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = frame.colour;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &b);
        vkCmdCopyImage(cmd, frame.colour, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       s.vk_output, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
        std::swap(b.oldLayout, b.newLayout);
        b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &b);

        s.advance_terminal(cmd);
        if (frame.motion) s.runtime->record_engine(cmd, engine, s.capture_controls(controls));
        else s.runtime->record(cmd, colour, s.capture_controls(controls), engine.reset);

    } catch (const std::exception& e) {
        s.status = std::string("neural rendering failed: ") + e.what();
        s.failed = true;
        log("[nr] %s", s.status.c_str());
        return VK_NULL_HANDLE;
    }
    return s.vk_output;
}

}  // namespace nr::pe

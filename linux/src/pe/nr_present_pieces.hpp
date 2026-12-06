#pragma once
// An unsplit frame reuse run (Bidirectional, unsplit / Unidirectional, unsplit) recorded where a host submits its own work
// records its network in parts, each in a recording of the host's that the host submits after the one before - short
// separate GPU jobs, so another process's GPU work (a compositor's) waits for one part instead of the whole network.
// The session's side: frame_reuse::Stage::Config::pieces, Session::Impl::PieceScope. The hosts' side: below.
#include "nr_gpu_completion.hpp"
#include "nr_pe_interop.hpp"
#include "nr_pe_log.hpp"
#include "nr_test_fault.hpp"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <functional>
#include <mutex>
#include <vector>

namespace nr::pe {
// Set by a host around its runs (this thread, PiecesOn); the run says where its recording ended - the host goes on there and
// submits every recording it handed out, in order. Null: one recording, as before.
struct PresentPieces {
    std::function<ID3D12GraphicsCommandList*()> next_d3d12;   // a list of the host's, reset (null: none)
    std::function<VkCommandBuffer()> next_vk;                  // a primary of the host's, begun (null: none)
    ID3D12GraphicsCommandList* last_d3d12 = nullptr;           // (set by a run that used parts) the list it ended in
    VkCommandBuffer last_vk = VK_NULL_HANDLE;                  // ... the command buffer it ended in
    uint32_t parts = 0;                                        // (set by the runs) parts handed out so far
    // (set by the host) its even frame pacing holds a present now, which its staged submission puts in between the parts;
    // false: a run goes whole (in parts it would gain nothing - the held present would wait for them all)
    bool staged = false;
};
inline thread_local PresentPieces* t_present_pieces = nullptr;
// A host's PresentPieces for the runs inside this scope (null: none - one recording)
struct PiecesOn {
    PresentPieces* was;
    explicit PiecesOn(PresentPieces* p) : was(t_present_pieces) { t_present_pieces = p; }
    ~PiecesOn() { t_present_pieces = was; }
    PiecesOn(const PiecesOn&) = delete;
    PiecesOn& operator=(const PiecesOn&) = delete;
};
// Where a host goes on after something that may have run such a network (its own recording `at`, or the last part handed)
inline ID3D12GraphicsCommandList* present_tail(ID3D12GraphicsCommandList* at) {
    const PresentPieces* p = t_present_pieces;
    return p && p->last_d3d12 ? p->last_d3d12 : at;
}
inline VkCommandBuffer present_tail(VkCommandBuffer at) {
    const PresentPieces* p = t_present_pieces;
    return p && p->last_vk ? p->last_vk : at;
}

// ---- Vulkan hosts ---------------------------------------------------------------------------------------------------
// The next of a ring slot's further command buffers (`slot`, of `pool`, a pool whose buffers can be reset one by one; made
// when there are too few), begun, for a run's next part (PresentPieces::next_vk); added to `parts` (what this recording
// handed out, in order). Null when it could not be made or begun (said once): the run's parts so far take the rest of it.
// The host's fence on the last part covers them all (the slot is used again only after it).
inline VkCommandBuffer vk_piece_begin(VkDevice device, VkCommandPool pool, std::vector<VkCommandBuffer>& slot,
                                      std::vector<VkCommandBuffer>& parts, const char* who) {
    static std::atomic<bool> said{false};
    if (parts.size() >= slot.size()) {
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = pool; ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ai.commandBufferCount = 1;
        VkCommandBuffer c = VK_NULL_HANDLE;
        if (const VkResult e = vkAllocateCommandBuffers(device, &ai, &c); e != VK_SUCCESS) {
            if (!said.exchange(true))
                log("[nr] %s: a further command buffer for a network run in parts could not be made (%d); the run's parts "
                    "so far take the rest of it", who, int(e));
            return VK_NULL_HANDLE;
        }
        slot.push_back(c);
    }
    const VkCommandBuffer c = slot[parts.size()];
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkResetCommandBuffer(c, 0) != VK_SUCCESS || vkBeginCommandBuffer(c, &bi) != VK_SUCCESS) {
        if (!said.exchange(true))
            log("[nr] %s: a further command buffer for a network run in parts could not be begun; the run's parts so far "
                "take the rest of it", who);
        return VK_NULL_HANDLE;
    }
    nr::gpu::reset(c);
    nr::gpu::share(c, nr::gpu::current());   // (what the run touches lives until this part has run too)
    parts.push_back(c);
    return c;
}
// Ends the parts' command buffers (vk_piece_begin's): false when one could not be (its recording is lost).
inline bool vk_end_parts(const std::vector<VkCommandBuffer>& parts) {
    for (VkCommandBuffer c : parts) if (vkEndCommandBuffer(c) != VK_SUCCESS) return false;
    return true;
}
// Submits a recording's parts after its first command buffer went (`work`: that batch, its waits taken; the caller holds
// whatever lock the queue needs): each part in a vkQueueSubmit of its own - its own GPU job (one call's batches may be
// merged into one job by the driver's queue) - the last one with `work`'s signals and `fence`. A part that cannot be
// submitted (tried twice) leaves that frame's later parts unrun: the signals and the fence then go alone, so nothing waits
// for ever (said once; the network's state starts afresh: nr::gpu::split_runs_abandoned). VK_SUCCESS unless even that failed.
inline VkResult vk_submit_parts(VkQueue queue, const VkSubmitInfo& work, const std::vector<VkCommandBuffer>& parts,
                                VkFence fence, const char* who) {
    VkResult r = VK_SUCCESS;
    for (size_t i = 0; i < parts.size() && r == VK_SUCCESS; ++i) {
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1; si.pCommandBuffers = &parts[i];
        const bool last = i + 1 == parts.size();
        if (last) { si.signalSemaphoreCount = work.signalSemaphoreCount; si.pSignalSemaphores = work.pSignalSemaphores; }
        r = VK_ERROR_UNKNOWN;
        for (int attempt = 0; attempt < 2 && r != VK_SUCCESS; ++attempt)
            r = test_fault("present_part") ? VK_ERROR_OUT_OF_DEVICE_MEMORY
                                           : vkQueueSubmit(queue, 1, &si, last ? fence : VK_NULL_HANDLE);
    }
    if (r == VK_SUCCESS) return r;
    static std::atomic<bool> said{false};
    if (!said.exchange(true))
        log("[nr] %s: a part of a network run in parts could not be submitted (%d); that frame's later parts did not run "
            "(the network starts afresh)", who, int(r));
    nr::gpu::split_runs_abandoned.fetch_add(1, std::memory_order_acq_rel);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.signalSemaphoreCount = work.signalSemaphoreCount; si.pSignalSemaphores = work.pSignalSemaphores;
    return vkQueueSubmit(queue, 1, &si, fence);
}

// ---- Staged submission ---------------------------------------------------------------------------------------------
// A host whose even frame pacing holds a present (PresentPieces::staged) puts that present in between a network run's
// parts: the screen waits for all GPU work queued before a present goes in, so the held light frame's present - made while
// the heavy frame's network goes in - would wait for the whole network. The parts go in one by one (about two on the GPU at
// a time), none while the held present is due (within kStageHorizonMs) until it has gone in + kStageGraceMs, then the rest
// at once; the frame's deadline, or nothing held any more, sends the rest at once too. The host's thread waits meanwhile.
// (Vulkan hosts: vk_submit_parts_staged; D3D12 hosts: d3d12_execute_parts_staged - the same steps.)
inline constexpr double kStageGraceMs = 1.5, kStageHorizonMs = 2.5;
// The host's pacer for one run (open: a held present waits). check: 0 go on (imminent: the held present is due, or was
// made less than the grace ago; cap_ms: how long to wait at most), 1 the rest at once (made + grace past, or nothing held),
// 2 the rest at once (the frame's deadline). wait: until a present is made or its time is set, at most max_ms.
struct PartsGate {
    bool active = false;
    std::function<int(double grace_ms, double horizon_ms, bool& imminent, bool& presented, double& cap_ms)> check;
    std::function<void(double max_ms)> wait;
    std::function<double()> now;
    std::function<void(double t)> sleep_until;
};
// What a staged submission did with a run, counted for the log every 10 s (every host's runs together): the gate not open
// (no present held), every part in before the held present was due, the held present in between them, the rest at once
// because the worker held nothing any more, or because of the frame's deadline.
enum class StagedOutcome { closed, before, held, idle, late };
inline void staged_count(StagedOutcome o, double now_ms) {
    static std::mutex lock;
    static uint32_t counts[5] = {};
    static double from = 0.0;
    std::lock_guard<std::mutex> g(lock);
    ++counts[int(o)];
    if (from == 0.0) from = now_ms;
    if (now_ms - from < 10000.0) return;
    log("[nr] frame reuse (unsplit) parts (10 s): %u network runs; the held present went in between them %u, they were all "
        "in before it was due %u; at once: no present held %u, the present had already gone %u, past the frame's time %u",
        counts[0] + counts[1] + counts[2] + counts[3] + counts[4], counts[int(StagedOutcome::held)],
        counts[int(StagedOutcome::before)], counts[int(StagedOutcome::closed)], counts[int(StagedOutcome::idle)],
        counts[int(StagedOutcome::late)]);
    for (auto& c : counts) c = 0;
    from = now_ms;
}
// The ReShade route's pacer (nr_reshade_addon.cpp namespace pace) for the session's own parts hosts there (QueuePiecesRun,
// run_d3d11): whether a run asks for parts now (a present held that the staged submission can put between them: its
// pace::parts_possible), and its gate for a run (its `now` set even when not open). Set by the add-on as its pacer is
// installed; unset in the .asi (its hosts stage with their own pacer).
inline std::atomic<bool (*)()> staged_host_possible{nullptr};
inline std::atomic<PartsGate (*)()> staged_host_gate{nullptr};
inline bool staged_host_parts_possible() {
    bool (*const f)() = staged_host_possible.load(std::memory_order_acquire);
    return f && f();
}
inline PartsGate staged_host_parts_gate() {
    PartsGate (*const f)() = staged_host_gate.load(std::memory_order_acquire);
    return f ? f() : PartsGate{};
}

// A recording's first command buffer (`head`: its waits, no signals) and its parts, staged at `gate` (open), the last part
// with `work`'s signals and `fence`. `marks`: the host slot's own fences (made here when too few) - [0] signalled when
// everything before the first is done, [1 + k] after submission k (0: the first), but the last; the slot is used again only
// after `fence`, which every mark comes before. `lock` / `unlock` (may be empty): around each vkQueueSubmit (DXVK's queue).
// A part that cannot be submitted (tried twice) leaves the later parts unrun, as vk_submit_parts; `head_fault`: the
// first's test fault site (the host's; null: none). `before_head` (may be empty): run between the mark before the first and
// the first (the ReShade route: ReShade's list - the run's first part - flushed; `head` then an empty submit, its mark).
// `head_went`: the first
// went (its waits are taken); `result`: the first's result when it did not, else the parts'. False: the marks could not be
// made or reset - nothing submitted, the host submits as without staging (said once).
inline bool vk_submit_parts_staged(VkDevice device, VkQueue queue, const VkSubmitInfo& head, const VkSubmitInfo& work,
                                   const std::vector<VkCommandBuffer>& parts, VkFence fence, std::vector<VkFence>& marks,
                                   const PartsGate& gate, const std::function<void()>& lock,
                                   const std::function<void()>& unlock, VkResult& result, bool& head_went,
                                   const char* head_fault, const char* who,
                                   const std::function<void()>& before_head = {}) {
    const size_t N = 1 + parts.size();
    static std::atomic<bool> said_marks{false};
    while (marks.size() < N) {
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VkFence f = VK_NULL_HANDLE;
        if (vkCreateFence(device, &fi, nullptr, &f) != VK_SUCCESS) {
            if (!said_marks.exchange(true))
                log("[nr] %s: the parts' fences could not be made: the network's parts go to the GPU at once (the held "
                    "present waits for all of them)", who);
            return false;
        }
        marks.push_back(f);
    }
    if (vkResetFences(device, uint32_t(N), marks.data()) != VK_SUCCESS) {
        if (!said_marks.exchange(true))
            log("[nr] %s: the parts' fences could not be reset: the network's parts go to the GPU at once (the held present "
                "waits for all of them)", who);
        return false;
    }
    static std::atomic<bool> said{false};
    if (!said.exchange(true))
        log("[nr] frame reuse (unsplit): the network's %zu parts go to the GPU around the held present, which goes in "
            "between them (%s)", N, who);
    std::vector<char> marked(N, 0);   // the mark went (a mark that did not is taken as done)
    auto locked = [&](const VkSubmitInfo* si, VkFence f) {
        if (lock) lock();
        const VkResult r = vkQueueSubmit(queue, si ? 1u : 0u, si, f);
        if (unlock) unlock();
        return r;
    };
    auto done = [&](size_t i) {
        if (!marked[i]) return true;
        const VkResult r = vkWaitForFences(device, 1, &marks[i], VK_TRUE, 0);   // (its status: VK_TIMEOUT not yet)
        return r != VK_TIMEOUT;   // (an error - a lost device - never signals: taken as done)
    };
    auto wait_mark = [&](size_t i, double max_ms) {
        if (!marked[i] || max_ms <= 0.05) return;
        vkWaitForFences(device, 1, &marks[i], VK_TRUE, uint64_t(max_ms * 1e6));
    };
    bool failed = false;
    auto submit_part = [&](size_t k) {   // part k (1..N-1); the last with the signals and the fence
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1; si.pCommandBuffers = &parts[k - 1];
        const bool last = k + 1 == N;
        if (last) { si.signalSemaphoreCount = work.signalSemaphoreCount; si.pSignalSemaphores = work.pSignalSemaphores; }
        VkResult r = VK_ERROR_UNKNOWN;
        for (int attempt = 0; attempt < 2 && r != VK_SUCCESS; ++attempt)
            r = test_fault("present_part") ? VK_ERROR_OUT_OF_DEVICE_MEMORY : locked(&si, last ? fence : marks[k + 1]);
        if (r == VK_SUCCESS) { if (!last) marked[k + 1] = 1; return true; }
        static std::atomic<bool> said_part{false};
        if (!said_part.exchange(true))
            log("[nr] %s: a part of a network run in parts could not be submitted (%d); that frame's later parts did not "
                "run (the network starts afresh)", who, int(r));
        nr::gpu::split_runs_abandoned.fetch_add(1, std::memory_order_acq_rel);
        VkSubmitInfo alone{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        alone.signalSemaphoreCount = work.signalSemaphoreCount; alone.pSignalSemaphores = work.pSignalSemaphores;
        result = locked(&alone, fence);
        failed = true;
        return false;
    };
    bool held = false;
    auto rest_at_once = [&](size_t k, int st) {
        for (size_t j = k; j < N && submit_part(j); ++j) {}
        staged_count(held ? StagedOutcome::held : st == 2 ? StagedOutcome::late : StagedOutcome::idle, gate.now());
    };
    marked[0] = locked(nullptr, marks[0]) == VK_SUCCESS;
    if (before_head) before_head();
    result = head_fault && test_fault(head_fault) ? VK_ERROR_OUT_OF_DEVICE_MEMORY : locked(&head, marks[1]);
    head_went = result == VK_SUCCESS;
    if (!head_went) {   // nothing more goes: the mark before it is let finish (the slot's fences are reset next time)
        if (marked[0]) vkWaitForFences(device, 1, &marks[0], VK_TRUE, 2000000000ull);
        return true;
    }
    marked[1] = 1;
    for (size_t k = 1; k < N; ++k) {
        bool imminent = false, presented = false;
        double cap = 0.0;
        int st = gate.check(kStageGraceMs, kStageHorizonMs, imminent, presented, cap);
        held = held || presented;
        if (st != 0) { rest_at_once(k, st); return true; }
        const size_t start_mark = k == 1 ? 0 : k - 1;   // everything before the first / submission k-2 done
        while (!done(start_mark)) {
            st = gate.check(kStageGraceMs, kStageHorizonMs, imminent, presented, cap);
            held = held || presented;
            if (st != 0) { rest_at_once(k, st); return true; }
            wait_mark(start_mark, std::min(1.5, cap));
        }
        for (;;) {   // the held present due: no part in until it has gone in (+ grace), unless the GPU ran dry
            st = gate.check(kStageGraceMs, kStageHorizonMs, imminent, presented, cap);
            held = held || presented;
            if (st != 0) { rest_at_once(k, st); return true; }
            if (!imminent) break;
            if (presented) {
                gate.sleep_until(gate.now() + std::min(cap, 0.5));
                continue;
            }
            if (done(k)) break;   // submission k-1 done
            gate.wait(std::min(cap, 1.0));
        }
        if (!submit_part(k)) return true;
    }
    if (!failed) staged_count(held ? StagedOutcome::held : StagedOutcome::before, gate.now());
    return true;
}

// ---- D3D12 hosts ----------------------------------------------------------------------------------------------------
// A ring slot's further lists (an allocator and a DIRECT list each), made when first wanted; the host's fence after the
// last part's ExecuteCommandLists covers them (the slot is used again only after it).
struct D3d12PieceList { ID3D12CommandAllocator* allocator = nullptr; ID3D12GraphicsCommandList* list = nullptr; };
inline void d3d12_release_pieces(std::vector<D3d12PieceList>& slot) {
    for (D3d12PieceList& p : slot) { if (p.list) p.list->Release(); if (p.allocator) p.allocator->Release(); }
    slot.clear();
}
// The next of a slot's further lists, reset, for a run's next part (PresentPieces::next_d3d12); added to `parts`. Null when
// it could not be made or reset (said once): the run's parts so far take the rest of it.
inline ID3D12GraphicsCommandList* d3d12_piece_begin(ID3D12Device* device, std::vector<D3d12PieceList>& slot,
                                                    std::vector<ID3D12GraphicsCommandList*>& parts, const char* who) {
    static std::atomic<bool> said{false};
    if (parts.size() >= slot.size()) {
        D3d12PieceList p;
        const bool made = SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&p.allocator))) &&
                          SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, p.allocator, nullptr,
                                                              IID_PPV_ARGS(&p.list))) &&
                          SUCCEEDED(p.list->Close());
        if (!made) {
            if (p.list) p.list->Release();
            if (p.allocator) p.allocator->Release();
            if (!said.exchange(true))
                log("[nr] %s: a further command list for a network run in parts could not be made; the run's parts so far "
                    "take the rest of it", who);
            return nullptr;
        }
        slot.push_back(p);
    }
    D3d12PieceList& p = slot[parts.size()];
    if (FAILED(p.allocator->Reset()) || FAILED(p.list->Reset(p.allocator, nullptr))) {
        if (!said.exchange(true))
            log("[nr] %s: a further command list for a network run in parts could not be reset; the run's parts so far take "
                "the rest of it", who);
        return nullptr;
    }
    nr::gpu::reset(p.list);
    nr::gpu::share(p.list, nr::gpu::current());   // (what the run touches lives until this part has run too)
    parts.push_back(p.list);
    return p.list;
}
// Closes the parts' lists: false when one could not be (its recording is lost).
inline bool d3d12_close_parts(const std::vector<ID3D12GraphicsCommandList*>& parts) {
    for (ID3D12GraphicsCommandList* p : parts) if (FAILED(p->Close())) return false;
    return true;
}
// Executes each part in an ExecuteCommandLists of its own, in order (vkd3d-proton submits every call apart: its own GPU
// job), after the caller's own lists went.
inline void d3d12_execute_parts(ID3D12CommandQueue* queue, const std::vector<ID3D12GraphicsCommandList*>& parts) {
    for (ID3D12GraphicsCommandList* p : parts) {
        ID3D12CommandList* one[] = {p};
        queue->ExecuteCommandLists(1, one);
    }
}
// The staged submission's steps for a D3D12 host (vk_submit_parts_staged's, with a D3D12 fence for the marks): `head` submits
// the run's first part (and what goes before it), the parts follow each in an ExecuteCommandLists of its own. `fence` /
// `event` the host's (the event: this thread's), `value` the fence's last value (a mark per submission, from value + 1).
// `gate` open (a host whose gate is not open submits the head and the parts at once, counted as closed).
inline void d3d12_execute_parts_staged(ID3D12CommandQueue* queue, const std::function<void()>& head,
                                       const std::vector<ID3D12GraphicsCommandList*>& parts, ID3D12Fence* fence,
                                       HANDLE event, uint64_t& val, const PartsGate& gate, const char* who) {
    static std::atomic<bool> said{false};
    if (!said.exchange(true))
        log("[nr] frame reuse (unsplit): the network's %zu parts go to the GPU around the held present, which goes in "
            "between them (%s)", parts.size() + 1, who);
    const size_t N = 1 + parts.size();
    std::vector<uint64_t> sig(N, 0);
    auto submit_part = [&](size_t k) {   // part k (1..N-1)
        ID3D12CommandList* one[] = {parts[k - 1]};
        queue->ExecuteCommandLists(1, one);
    };
    auto wait_fence = [&](uint64_t target_val, double max_ms) -> bool {
        if (!target_val) return true;
        const uint64_t cur = fence->GetCompletedValue();
        if (cur == UINT64_MAX || cur >= target_val) return true;   // (UINT64_MAX: a lost device)
        if (max_ms <= 0.05) return false;
        ResetEvent(event);
        if (FAILED(fence->SetEventOnCompletion(target_val, event))) return true;
        const DWORD ms = DWORD(std::clamp(std::ceil(max_ms), 1.0, 50.0));
        WaitForSingleObject(event, ms);
        const uint64_t after = fence->GetCompletedValue();
        return after == UINT64_MAX || after >= target_val;
    };
    auto fence_done = [&](uint64_t target_val) -> bool {
        if (!target_val) return true;
        const uint64_t cur = fence->GetCompletedValue();
        return cur == UINT64_MAX || cur >= target_val;
    };
    bool held = false;   // (the count only: the held present went in while parts were still out)
    auto rest_at_once = [&](size_t k, int st) {
        for (size_t j = k; j < N; ++j) submit_part(j);
        staged_count(held ? StagedOutcome::held : st == 2 ? StagedOutcome::late : StagedOutcome::idle, gate.now());
    };
    uint64_t v_pre = 0;
    if (SUCCEEDED(queue->Signal(fence, ++val))) v_pre = val;
    head();
    if (SUCCEEDED(queue->Signal(fence, ++val))) sig[0] = val;
    for (size_t k = 1; k < N; ++k) {
        bool imminent = false, presented = false;
        double cap = 0.0;
        int st = gate.check(kStageGraceMs, kStageHorizonMs, imminent, presented, cap);
        held = held || presented;
        if (st != 0) { rest_at_once(k, st); return; }
        const uint64_t start_mark = (k == 1) ? v_pre : sig[k - 2];
        while (!fence_done(start_mark)) {   // part k-2 done: about two parts on the GPU at a time
            st = gate.check(kStageGraceMs, kStageHorizonMs, imminent, presented, cap);
            held = held || presented;
            if (st != 0) { rest_at_once(k, st); return; }
            wait_fence(start_mark, std::min(1.5, cap));
        }
        for (;;) {   // the held present due: no part in until it has gone in (+ grace), unless the GPU ran dry
            st = gate.check(kStageGraceMs, kStageHorizonMs, imminent, presented, cap);
            held = held || presented;
            if (st != 0) { rest_at_once(k, st); return; }
            if (!imminent) break;
            if (presented) {
                gate.sleep_until(gate.now() + std::min(cap, 0.5));
                continue;
            }
            if (fence_done(sig[k - 1])) break;
            gate.wait(std::min(cap, 1.0));
        }
        submit_part(k);
        if (k + 1 < N && SUCCEEDED(queue->Signal(fence, ++val))) sig[k] = val;
    }
    staged_count(held ? StagedOutcome::held : StagedOutcome::before, gate.now());
}
}  // namespace nr::pe

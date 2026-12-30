#include "nr_d3d12_direct_state.hpp"
#include "nr_hud_method_hook.hpp"
#include "nr_path_u8.hpp"
#include "nr_pe_crash.hpp"
#include "nr_pe_d3d12split.hpp"
#include "nr_pe_log.hpp"

#include <MinHook.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <functional>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

// D3D12 pieces this MinGW's headers do not have: the state object SetPipelineState1 binds (only its pointer is kept;
// ID3D12GraphicsCommandList4::SetPipelineState1 is slot 75, called through the vtable).
struct ID3D12StateObject;

namespace nr::pe::d3d12_direct {
namespace {

bool in_d3d12_core_module(const void* fn, std::string* out_mod = nullptr) {
    if (!fn) return false;
    HMODULE mod = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(fn), &mod) || !mod) {
        return false;
    }
    wchar_t path[MAX_PATH]{};
    if (!GetModuleFileNameW(mod, path, MAX_PATH)) return false;
    const wchar_t* base = std::wcsrchr(path, L'\\');
    base = base ? base + 1 : path;
    if (out_mod) *out_mod = nr::u8::narrow(base);
    // The runtime's own code: D3D12Core.dll (System32's or a game's Agility SDK copy), vkd3d(-proton), and d3d12.dll
    // only where it is the system's - the name is a proxy's too (ReShade installs itself as d3d12.dll beside the game,
    // and its command lists are wrappers whose state Direct cannot follow).
    if (_wcsnicmp(base, L"d3d12core", 9) == 0) return true;
    for (const wchar_t* p = base; *p; ++p)
        if (_wcsnicmp(p, L"vkd3d", 5) == 0) return true;
    if (_wcsicmp(base, L"d3d12.dll") == 0) {
        wchar_t sys[MAX_PATH]{};
        const UINT n = GetSystemDirectoryW(sys, MAX_PATH);
        return n && n < MAX_PATH && _wcsnicmp(path, sys, n) == 0 && path[n] == L'\\';
    }
    return false;
}

struct DirectRootArgs {
    ID3D12RootSignature* rs = nullptr;
    bool rs_set = false;
    uint64_t mask = 0;
    uint8_t kind[64]{};   // 1 table, 2 CBV, 3 SRV, 4 UAV
    uint64_t value[64]{};
    uint64_t const_param_mask = 0;
    uint64_t const_dword_mask[64]{};
    std::unique_ptr<std::array<uint32_t, 64>> const_vals[64]{};

    void clear_bindings() {
        mask = 0;
        const_param_mask = 0;
    }

    void set_rs(ID3D12RootSignature* r) {
        if (!rs_set || r != rs) clear_bindings();
        rs = r;
        rs_set = true;
    }

    void set(UINT index, uint8_t k, uint64_t v) {
        if (index >= 64) return;
        mask |= (1ull << index);
        kind[index] = k;
        value[index] = v;
    }

    void constant(UINT index, UINT offset, uint32_t v) {
        if (index >= 64 || offset >= 64) return;
        if (!const_vals[index]) const_vals[index] = std::make_unique<std::array<uint32_t, 64>>();
        if (!(const_param_mask & (1ull << index))) {
            const_dword_mask[index] = 0;
            const_param_mask |= (1ull << index);
        }
        (*const_vals[index])[offset] = v;
        const_dword_mask[index] |= (1ull << offset);
    }

    void clear_root_view(UINT index, uint8_t k) {
        if (index >= 64) return;
        if ((mask & (1ull << index)) && (k == 0 || kind[index] == k)) {
            mask &= ~(1ull << index);
        }
    }
};

struct DirectCmdSigInfo {
    uint8_t pipeline_kind = 0;   // 1 = graphics, 2 = compute
    uint64_t view_clear_mask = 0;
    uint8_t view_clear_kind[64]{};
    uint64_t const_clear_param_mask = 0;
    uint64_t const_clear_dword_mask[64]{};
};

void apply_cmd_sig_to_root(DirectRootArgs& r, const DirectCmdSigInfo* sig) {
    if (!sig || (!sig->view_clear_mask && !sig->const_clear_param_mask)) return;
    for (UINT i = 0; i < 64; ++i) {
        if (sig->view_clear_mask & (1ull << i)) {
            r.clear_root_view(i, sig->view_clear_kind[i]);
        }
        if (sig->const_clear_param_mask & (1ull << i)) {
            const uint64_t dm = sig->const_clear_dword_mask[i];
            for (UINT off = 0; off < 64; ++off) {
                if (dm & (1ull << off)) r.constant(i, off, 0u);
            }
        }
    }
}

constexpr uint8_t kUnknownIndirect = 1u;
constexpr uint8_t kUnknownBundle = 2u;

struct DirectListState {
    bool valid = false;
    uint8_t unknown_flags = 0;
    UINT heap_count = 0;
    ID3D12DescriptorHeap* heaps[2]{};
    DirectRootArgs compute_root{};
    ID3D12PipelineState* pso = nullptr;
    bool pso_set = false;
    ID3D12StateObject* state_object = nullptr;
    bool so_set = false;
    bool so_last = false;

    void reset(ID3D12PipelineState* initial) {
        valid = true;
        unknown_flags = 0;
        heap_count = 0;
        heaps[0] = heaps[1] = nullptr;
        compute_root.rs = nullptr;
        compute_root.rs_set = false;
        compute_root.clear_bindings();
        pso = initial;
        pso_set = (initial != nullptr);
        state_object = nullptr;
        so_set = false;
        so_last = false;
    }

    void clear_state(ID3D12PipelineState* initial) {
        const bool v = valid;
        const uint8_t u = unknown_flags;
        reset(initial);
        valid = v;
        unknown_flags = u;
    }
};

struct DirectStateShard {
    std::mutex mutex;
    std::unordered_map<void*, DirectListState*> map;
};
struct QueueFence {
    ID3D12Fence* fence = nullptr;
    uint64_t value = 0;
};
struct DirectGlobals {
    DirectStateShard direct_shards[16];
    std::mutex direct_cmd_sig_mutex;
    std::unordered_map<void*, DirectCmdSigInfo> direct_cmd_sigs;
    std::mutex track_mutex;
    std::unordered_map<ID3D12CommandList*, nr::gpu::Ticket> recordings;
    std::unordered_map<ID3D12CommandQueue*, QueueFence> queue_fences;
    std::unordered_map<ID3D12CommandList*, ID3D12CommandAllocator*> list_to_alloc;
    std::mutex hook_install_mutex;
};
// Intentionally heap-allocated and never destroyed: D3D12Core detours (Release/Reset) continue
// firing during CRT atexit destructors of other translation units and DLL_PROCESS_DETACH.
DirectGlobals& globals() {
    static DirectGlobals* g = new DirectGlobals();
    return *g;
}
thread_local void* t_direct_last_key = nullptr;
thread_local DirectListState* t_direct_last_state = nullptr;
thread_local uint64_t t_direct_last_epoch = 0;
std::atomic<uint64_t> g_list_forget_epoch{1};
std::atomic<uint64_t> g_cmd_sig_epoch{1};
thread_local void* t_last_cmd_sig = nullptr;
thread_local DirectCmdSigInfo t_last_cmd_sig_info{};
thread_local uint64_t t_last_cmd_sig_epoch = 0;

DirectListState* direct_state_of(void* list) {
    if (!list) return nullptr;
    const uint64_t ep = g_list_forget_epoch.load(std::memory_order_acquire);
    if (ep == t_direct_last_epoch && list == t_direct_last_key && t_direct_last_state) return t_direct_last_state;
    const size_t idx = (reinterpret_cast<uintptr_t>(list) >> 4) & 15u;
    DirectStateShard& shard = globals().direct_shards[idx];
    DirectListState* s = nullptr;
    uint64_t post_ep = 0;
    {
        std::lock_guard<std::mutex> lock(shard.mutex);
        auto& ptr = shard.map[list];
        if (!ptr) ptr = new DirectListState();
        s = ptr;
        post_ep = g_list_forget_epoch.load(std::memory_order_acquire);
    }
    t_direct_last_epoch = post_ep;
    t_direct_last_key = list;
    t_direct_last_state = s;
    return s;
}

void forget_direct_list(void* list) {
    if (!list) return;
    if (list == t_direct_last_key) {
        t_direct_last_key = nullptr;
        t_direct_last_state = nullptr;
        t_direct_last_epoch = 0;
    }
    const size_t idx = (reinterpret_cast<uintptr_t>(list) >> 4) & 15u;
    DirectStateShard& shard = globals().direct_shards[idx];
    std::lock_guard<std::mutex> lock(shard.mutex);
    const auto it = shard.map.find(list);
    if (it != shard.map.end()) {
        g_list_forget_epoch.fetch_add(1, std::memory_order_release);
        delete it->second;
        shard.map.erase(it);
    }
}

void register_direct_cmd_sig(void* sig, const D3D12_COMMAND_SIGNATURE_DESC* desc) {
    if (!sig || !desc) return;
    DirectCmdSigInfo info{};
    if (desc->pArgumentDescs && desc->NumArgumentDescs > 0) {
        for (UINT i = 0; i < desc->NumArgumentDescs; ++i) {
            const D3D12_INDIRECT_ARGUMENT_DESC& a = desc->pArgumentDescs[i];
            switch (static_cast<uint32_t>(a.Type)) {
            case 0:    // DRAW
            case 1:    // DRAW_INDEXED
            case 3:    // VERTEX_BUFFER_VIEW
            case 4:    // INDEX_BUFFER_VIEW
            case 10:   // DISPATCH_MESH
                info.pipeline_kind = 1;
                break;
            case 2:    // DISPATCH
            case 9:    // DISPATCH_RAYS
                info.pipeline_kind = 2;
                break;
            case 5:    // CONSTANT
            case 11: { // INCREMENTING_CONSTANT
                const UINT idx = a.Constant.RootParameterIndex;
                const UINT off = a.Constant.DestOffsetIn32BitValues;
                const UINT cnt = (static_cast<uint32_t>(a.Type) == 11) ? 1u : a.Constant.Num32BitValuesToSet;
                if (idx < 64 && off < 64 && cnt > 0) {
                    info.const_clear_param_mask |= (1ull << idx);
                    for (UINT k = 0; k < cnt && (off + k) < 64; ++k)
                        info.const_clear_dword_mask[idx] |= (1ull << (off + k));
                }
                break;
            }
            case 6: { // CBV
                const UINT idx = a.ConstantBufferView.RootParameterIndex;
                if (idx < 64) { info.view_clear_mask |= (1ull << idx); info.view_clear_kind[idx] = 2; }
                break;
            }
            case 7: { // SRV
                const UINT idx = a.ShaderResourceView.RootParameterIndex;
                if (idx < 64) { info.view_clear_mask |= (1ull << idx); info.view_clear_kind[idx] = 3; }
                break;
            }
            case 8: { // UAV
                const UINT idx = a.UnorderedAccessView.RootParameterIndex;
                if (idx < 64) { info.view_clear_mask |= (1ull << idx); info.view_clear_kind[idx] = 4; }
                break;
            }
            default:
                break;
            }
        }
    }
    DirectGlobals& d = globals();
    std::lock_guard<std::mutex> lock(d.direct_cmd_sig_mutex);
    d.direct_cmd_sigs[sig] = info;
    g_cmd_sig_epoch.fetch_add(1, std::memory_order_release);
}

void apply_direct_execute_indirect(DirectListState* s, void* sig) {
    if (!s) return;
    DirectCmdSigInfo info{};
    bool found = false;
    if (sig) {
        const uint64_t ep = g_cmd_sig_epoch.load(std::memory_order_acquire);
        if (ep == t_last_cmd_sig_epoch && sig == t_last_cmd_sig) {
            info = t_last_cmd_sig_info;
            found = true;
        } else {
            DirectGlobals& d = globals();
            std::lock_guard<std::mutex> lock(d.direct_cmd_sig_mutex);
            const auto it = d.direct_cmd_sigs.find(sig);
            if (it != d.direct_cmd_sigs.end()) {
                info = it->second;
                found = true;
                t_last_cmd_sig = sig;
                t_last_cmd_sig_info = info;
                t_last_cmd_sig_epoch = g_cmd_sig_epoch.load(std::memory_order_acquire);
            }
        }
    }
    if (!found) {
        s->unknown_flags |= kUnknownIndirect;
        return;
    }
    if (info.pipeline_kind == 2) {
        apply_cmd_sig_to_root(s->compute_root, &info);
    }
}

// ---- recording completion tracking (independent of nr_pe_d3d12split.cpp) ----
std::atomic<bool> g_booked{false};
std::atomic<uint64_t> g_host_table_replays{0};
std::atomic<uint64_t> g_nr_heap_sets{0};
std::atomic<uint64_t> g_nr_table_sets{0};

thread_local ID3D12CommandQueue* t_last_seen = nullptr;
thread_local ID3D12CommandQueue* t_last_direct = nullptr;
thread_local int t_in_split_execute = 0;

QueueFence* completion_fence_locked(ID3D12CommandQueue* q) {
    DirectGlobals& d = globals();
    auto it = d.queue_fences.find(q);
    if (it != d.queue_fences.end()) return &it->second;
    ID3D12Device* dev = nullptr;
    if (FAILED(q->GetDevice(IID_PPV_ARGS(&dev))) || !dev) return nullptr;
    QueueFence f;
    const HRESULT hr = dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f.fence));
    dev->Release();
    if (FAILED(hr) || !f.fence) return nullptr;
    return &d.queue_fences.emplace(q, f).first->second;
}

void forget_direct_queue(void* q) {
    if (!q) return;
    ID3D12Fence* fence = nullptr;
    {
        DirectGlobals& d = globals();
        std::lock_guard<std::mutex> lock(d.track_mutex);
        const auto it = d.queue_fences.find(static_cast<ID3D12CommandQueue*>(q));
        if (it != d.queue_fences.end()) {
            fence = it->second.fence;
            d.queue_fences.erase(it);
        }
    }
    // Release outside track_mutex: ID3D12Fence::Release may share CDeviceChild::Release with hooked objects.
    if (fence) fence->Release();
}

void stamp_bookings_locked(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists) {
    DirectGlobals& d = globals();
    bool any = false;
    for (UINT i = 0; i < n && !any; ++i) {
        const auto it = d.recordings.find(lists[i]);
        if (it != d.recordings.end() && it->second && !it->second->sealed) any = true;
    }
    if (!any) return;
    QueueFence* f = completion_fence_locked(q);
    const bool signalled = f && f->fence && SUCCEEDED(q->Signal(f->fence, f->value + 1));
    if (signalled) ++f->value;
    for (UINT i = 0; i < n; ++i) {
        const auto it = d.recordings.find(lists[i]);
        if (it == d.recordings.end() || !it->second || it->second->sealed) continue;
        if (!signalled) {
            it->second->submitted(nullptr);
            { static std::atomic<bool> said{false}; if (!said.exchange(true)) log("[nr] D3D12 passthrough: a queue's completion fence could not be signalled: the recordings it ran then are never taken as finished (what they use stays)"); }
            continue;
        }
        it->second->submitted(nr::gpu::Recording::fence_wait(f->fence, f->value));
    }
}

void seal_list_recording(ID3D12CommandList* cl) {
    if (!cl || !g_booked.load(std::memory_order_acquire)) return;
    DirectGlobals& d = globals();
    std::lock_guard<std::mutex> lock(d.track_mutex);
    const auto it = d.recordings.find(cl);
    if (it != d.recordings.end() && it->second) it->second->seal();
}

void forget_list_recording(ID3D12CommandList* cl) {
    if (!cl || !g_booked.load(std::memory_order_acquire)) return;
    DirectGlobals& d = globals();
    std::lock_guard<std::mutex> lock(d.track_mutex);
    const auto it = d.recordings.find(cl);
    if (it != d.recordings.end()) {
        if (it->second) it->second->seal();
        d.recordings.erase(it);
    }
}

void note_list_alloc(ID3D12CommandList* cl, ID3D12CommandAllocator* alloc) {
    if (!cl) return;
    DirectGlobals& d = globals();
    std::lock_guard<std::mutex> lock(d.track_mutex);
    if (alloc) d.list_to_alloc[cl] = alloc;
    else d.list_to_alloc.erase(cl);
}

void note_allocator_reset(ID3D12CommandAllocator* alloc) {
    if (!alloc || !g_booked.load(std::memory_order_acquire)) return;
    DirectGlobals& d = globals();
    std::lock_guard<std::mutex> lock(d.track_mutex);
    for (const auto& [cl, a] : d.list_to_alloc) {
        if (a != alloc) continue;
        const auto it = d.recordings.find(cl);
        if (it != d.recordings.end() && it->second) it->second->seal();
    }
}

void note_allocator_released(ID3D12CommandAllocator* alloc) {
    if (!alloc) return;
    DirectGlobals& d = globals();
    std::lock_guard<std::mutex> lock(d.track_mutex);
    for (auto it = d.list_to_alloc.begin(); it != d.list_to_alloc.end();) {
        if (it->second == alloc) {
            const auto rit = d.recordings.find(it->first);
            if (rit != d.recordings.end() && rit->second) rit->second->seal();
            it = d.list_to_alloc.erase(it);
        } else {
            ++it;
        }
    }
}

// ---- MinHook installation & detours ----
std::atomic<bool> g_hooks_installed{false};
std::atomic<bool> g_hooks_ok{false};
std::atomic<void*> g_failed_device{nullptr};
using PeerInRecordFn = int (*)();
std::atomic<PeerInRecordFn> g_peer_in_record{nullptr};
thread_local int t_in_direct_record = 0;
thread_local bool t_in_direct_restore = false;

inline bool in_direct_or_peer_record() {
    if (t_in_direct_record != 0) return true;
    const PeerInRecordFn fn = g_peer_in_record.load(std::memory_order_acquire);
    return fn && fn() != 0;
}

const GUID kIID_List4 = {0x8754318e, 0xd3a9, 0x4541, {0x98, 0xcf, 0x64, 0x5b, 0x50, 0xdc, 0x48, 0x74}};
const GUID kIID_Dev4 = {0xe865df17, 0xa9ee, 0x46f9, {0xa4, 0x63, 0x30, 0x98, 0x31, 0x5a, 0xa2, 0xe5}};

using PFN_CL_Release = ULONG(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*);
using PFN_CL_Reset = HRESULT(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12CommandAllocator*, ID3D12PipelineState*);
using PFN_CL_ClearState = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12PipelineState*);
using PFN_CL_SetPso = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12PipelineState*);
using PFN_CL_SetPso1 = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12StateObject*);
using PFN_CL_ExecBundle = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12GraphicsCommandList*);
using PFN_CL_SetHeaps = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, ID3D12DescriptorHeap* const*);
using PFN_CL_SetComputeRs = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12RootSignature*);
using PFN_CL_SetComputeTable = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
using PFN_CL_SetComputeConst = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT);
using PFN_CL_SetComputeConsts = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, const void*, UINT);
using PFN_CL_SetComputeView = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_VIRTUAL_ADDRESS);
using PFN_CL_ExecIndirect = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12CommandSignature*, UINT,
                                                       ID3D12Resource*, UINT64, ID3D12Resource*, UINT64);
using PFN_CA_Reset = HRESULT(STDMETHODCALLTYPE*)(ID3D12CommandAllocator*);
using PFN_CA_Release = ULONG(STDMETHODCALLTYPE*)(ID3D12CommandAllocator*);
using PFN_Queue_Release = ULONG(STDMETHODCALLTYPE*)(ID3D12CommandQueue*);
using PFN_Dev_CreateCL = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, D3D12_COMMAND_LIST_TYPE,
                                                     ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID, void**);
using PFN_Dev4_CreateCL1 = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, D3D12_COMMAND_LIST_TYPE, UINT, REFIID, void**);
using PFN_Dev_CreateCmdSig = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_COMMAND_SIGNATURE_DESC*,
                                                         ID3D12RootSignature*, REFIID, void**);
using PFN_Queue_Execute = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);

PFN_CL_Release real_cl_release = nullptr;
PFN_CL_Reset real_cl_reset = nullptr;
PFN_CL_ClearState real_cl_clear_state = nullptr;
PFN_CL_SetPso real_cl_set_pso = nullptr;
PFN_CL_SetPso1 real_cl_set_pso1 = nullptr;
PFN_CL_ExecBundle real_cl_exec_bundle = nullptr;
PFN_CL_SetHeaps real_cl_set_heaps = nullptr;
PFN_CL_SetComputeRs real_cl_set_compute_rs = nullptr;
PFN_CL_SetComputeTable real_cl_set_compute_table = nullptr;
PFN_CL_SetComputeConst real_cl_set_compute_const = nullptr;
PFN_CL_SetComputeConsts real_cl_set_compute_consts = nullptr;
PFN_CL_SetComputeView real_cl_set_compute_cbv = nullptr;
PFN_CL_SetComputeView real_cl_set_compute_srv = nullptr;
PFN_CL_SetComputeView real_cl_set_compute_uav = nullptr;
PFN_CL_ExecIndirect real_cl_exec_indirect = nullptr;
PFN_CA_Reset real_ca_reset = nullptr;
PFN_CA_Release real_ca_release = nullptr;
PFN_Queue_Release real_queue_release = nullptr;
PFN_Dev_CreateCL real_dev_create_cl = nullptr;
PFN_Dev4_CreateCL1 real_dev4_create_cl1 = nullptr;
PFN_Dev_CreateCmdSig real_dev_create_cmd_sig = nullptr;
PFN_Queue_Execute real_queue_execute = nullptr;
void* g_hooked_ca_release_fn = nullptr;
void* g_hooked_cl_release_fn = nullptr;
void* g_hooked_cl_close_fn = nullptr;
void* g_hooked_cl_reset_fn = nullptr;

void on_object_destroyed(void* obj) {
    if (!obj) return;
    auto* cl = static_cast<ID3D12CommandList*>(obj);
    forget_list_recording(cl);
    note_list_alloc(cl, nullptr);
    forget_direct_list(obj);
    note_allocator_released(static_cast<ID3D12CommandAllocator*>(obj));
    forget_direct_queue(obj);
}

ULONG STDMETHODCALLTYPE hk_cl_release(ID3D12GraphicsCommandList* cl) {
    const ULONG left = real_cl_release(cl);
    if (left == 0 && cl) on_object_destroyed(cl);
    return left;
}

HRESULT STDMETHODCALLTYPE hk_cl_reset(ID3D12GraphicsCommandList* cl, ID3D12CommandAllocator* alloc, ID3D12PipelineState* pso) {
    const HRESULT hr = real_cl_reset(cl, alloc, pso);
    if (SUCCEEDED(hr) && cl && !in_direct_or_peer_record()) {
        seal_list_recording(cl);
        note_list_alloc(cl, alloc);
        if (g_hooks_installed.load(std::memory_order_acquire))
            direct_state_of(cl)->reset(pso);
        else
            direct_state_of(cl)->valid = false;
    }
    return hr;
}

void STDMETHODCALLTYPE hk_cl_clear_state(ID3D12GraphicsCommandList* cl, ID3D12PipelineState* pso) {
    if (cl && !in_direct_or_peer_record()) direct_state_of(cl)->clear_state(pso);
    real_cl_clear_state(cl, pso);
}

void STDMETHODCALLTYPE hk_cl_set_pso(ID3D12GraphicsCommandList* cl, ID3D12PipelineState* pso) {
    if (cl && !in_direct_or_peer_record()) {
        DirectListState* s = direct_state_of(cl);
        s->pso = pso;
        s->pso_set = true;
        s->so_last = false;
    }
    real_cl_set_pso(cl, pso);
}

void STDMETHODCALLTYPE hk_cl_set_pso1(ID3D12GraphicsCommandList* cl, ID3D12StateObject* so) {
    if (cl && !in_direct_or_peer_record()) {
        DirectListState* s = direct_state_of(cl);
        s->state_object = so;
        s->so_set = true;
        s->so_last = true;
    }
    real_cl_set_pso1(cl, so);
}

void STDMETHODCALLTYPE hk_cl_exec_bundle(ID3D12GraphicsCommandList* cl, ID3D12GraphicsCommandList* bundle) {
    if (cl && !in_direct_or_peer_record()) {
        DirectListState* s = direct_state_of(cl);
        const DirectListState* bs = (bundle && bundle != cl) ? direct_state_of(bundle) : nullptr;
        if (bundle && bundle != cl) direct_state_of(cl);
        if (bs && bs->valid) {
            if (bs->unknown_flags) {
                s->unknown_flags |= bs->unknown_flags;
            } else {
                const DirectRootArgs& br = bs->compute_root;
                if (br.rs_set) s->compute_root.set_rs(br.rs);
                for (UINT i = 0; i < 64; ++i) {
                    if (br.mask & (1ull << i)) s->compute_root.set(i, br.kind[i], br.value[i]);
                    if ((br.const_param_mask & (1ull << i)) && br.const_vals[i]) {
                        const uint64_t dm = br.const_dword_mask[i];
                        for (UINT off = 0; off < 64; ++off)
                            if (dm & (1ull << off)) s->compute_root.constant(i, off, (*br.const_vals[i])[off]);
                    }
                }
                if (bs->pso_set) { s->pso = bs->pso; s->pso_set = true; s->so_last = false; }
                if (bs->so_set) { s->state_object = bs->state_object; s->so_set = true; s->so_last = bs->so_last; }
            }
        } else if (bundle && bundle != cl) {
            s->unknown_flags |= kUnknownBundle;
        }
    }
    real_cl_exec_bundle(cl, bundle);
}

// Read-only SetDescriptorHeaps observation: invalidates stale compute descriptor table handles when heaps change.
void STDMETHODCALLTYPE hk_cl_set_heaps(ID3D12GraphicsCommandList* cl, UINT count, ID3D12DescriptorHeap* const* heaps) {
    if (cl && !in_direct_or_peer_record()) {
        DirectListState* s = direct_state_of(cl);
        const UINT n = (std::min)(count, 2u);
        bool same = (n == s->heap_count);
        for (UINT i = 0; same && i < n; ++i) same = (s->heaps[i] == (heaps ? heaps[i] : nullptr));
        if (!same) {
            for (UINT i = 0; i < 64; ++i) {
                if ((s->compute_root.mask & (1ull << i)) && s->compute_root.kind[i] == 1)
                    s->compute_root.mask &= ~(1ull << i);
            }
        }
        s->heap_count = n;
        for (UINT i = 0; i < n; ++i) s->heaps[i] = heaps ? heaps[i] : nullptr;
    } else if (cl && t_in_direct_record) {
        g_nr_heap_sets.fetch_add(1, std::memory_order_relaxed);
    }
    real_cl_set_heaps(cl, count, heaps);
}

void STDMETHODCALLTYPE hk_cl_set_compute_rs(ID3D12GraphicsCommandList* cl, ID3D12RootSignature* rs) {
    if (cl && !in_direct_or_peer_record()) direct_state_of(cl)->compute_root.set_rs(rs);
    real_cl_set_compute_rs(cl, rs);
}

void STDMETHODCALLTYPE hk_cl_set_compute_table(ID3D12GraphicsCommandList* cl, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE h) {
    if (cl && !in_direct_or_peer_record()) direct_state_of(cl)->compute_root.set(index, 1, h.ptr);
    else if (cl && t_in_direct_record && !t_in_direct_restore) g_nr_table_sets.fetch_add(1, std::memory_order_relaxed);
    real_cl_set_compute_table(cl, index, h);
}

void STDMETHODCALLTYPE hk_cl_set_compute_const(ID3D12GraphicsCommandList* cl, UINT index, UINT val, UINT offset) {
    if (cl && !in_direct_or_peer_record()) direct_state_of(cl)->compute_root.constant(index, offset, val);
    real_cl_set_compute_const(cl, index, val, offset);
}

void STDMETHODCALLTYPE hk_cl_set_compute_consts(ID3D12GraphicsCommandList* cl, UINT index, UINT count, const void* data, UINT offset) {
    if (cl && data && !in_direct_or_peer_record()) {
        DirectRootArgs& r = direct_state_of(cl)->compute_root;
        const auto* v = static_cast<const uint32_t*>(data);
        for (UINT i = 0; i < count; ++i) r.constant(index, offset + i, v[i]);
    }
    real_cl_set_compute_consts(cl, index, count, data, offset);
}

void STDMETHODCALLTYPE hk_cl_set_compute_cbv(ID3D12GraphicsCommandList* cl, UINT index, D3D12_GPU_VIRTUAL_ADDRESS va) {
    if (cl && !in_direct_or_peer_record()) direct_state_of(cl)->compute_root.set(index, 2, va);
    real_cl_set_compute_cbv(cl, index, va);
}

void STDMETHODCALLTYPE hk_cl_set_compute_srv(ID3D12GraphicsCommandList* cl, UINT index, D3D12_GPU_VIRTUAL_ADDRESS va) {
    if (cl && !in_direct_or_peer_record()) direct_state_of(cl)->compute_root.set(index, 3, va);
    real_cl_set_compute_srv(cl, index, va);
}

void STDMETHODCALLTYPE hk_cl_set_compute_uav(ID3D12GraphicsCommandList* cl, UINT index, D3D12_GPU_VIRTUAL_ADDRESS va) {
    if (cl && !in_direct_or_peer_record()) direct_state_of(cl)->compute_root.set(index, 4, va);
    real_cl_set_compute_uav(cl, index, va);
}

void STDMETHODCALLTYPE hk_cl_exec_indirect(ID3D12GraphicsCommandList* cl, ID3D12CommandSignature* sig,
                                           UINT max_count, ID3D12Resource* arg_buf, UINT64 arg_offset,
                                           ID3D12Resource* count_buf, UINT64 count_offset) {
    if (cl && !in_direct_or_peer_record()) apply_direct_execute_indirect(direct_state_of(cl), sig);
    real_cl_exec_indirect(cl, sig, max_count, arg_buf, arg_offset, count_buf, count_offset);
}

HRESULT STDMETHODCALLTYPE hk_ca_reset(ID3D12CommandAllocator* ca) {
    const HRESULT hr = real_ca_reset(ca);
    if (SUCCEEDED(hr) && ca) note_allocator_reset(ca);
    return hr;
}

ULONG STDMETHODCALLTYPE hk_ca_release(ID3D12CommandAllocator* ca) {
    const ULONG left = real_ca_release(ca);
    if (left == 0 && ca) on_object_destroyed(ca);
    return left;
}

ULONG STDMETHODCALLTYPE hk_queue_release(ID3D12CommandQueue* q) {
    const ULONG left = real_queue_release(q);
    if (left == 0 && q) on_object_destroyed(q);
    return left;
}

HRESULT STDMETHODCALLTYPE hk_dev_create_cmd_sig(ID3D12Device* dev, const D3D12_COMMAND_SIGNATURE_DESC* desc,
                                                ID3D12RootSignature* rs, REFIID riid, void** out) {
    const HRESULT hr = real_dev_create_cmd_sig(dev, desc, rs, riid, out);
    if (SUCCEEDED(hr) && out && *out && desc) {
        ID3D12CommandSignature* sig = nullptr;
        if (SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&sig))) && sig) {
            register_direct_cmd_sig(sig, desc);
            sig->Release();
        } else {
            register_direct_cmd_sig(*out, desc);
        }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE hk_dev_create_cl(ID3D12Device* dev, UINT mask, D3D12_COMMAND_LIST_TYPE type,
                                           ID3D12CommandAllocator* alloc, ID3D12PipelineState* pso, REFIID riid, void** out) {
    const HRESULT hr = real_dev_create_cl(dev, mask, type, alloc, pso, riid, out);
    if (SUCCEEDED(hr) && out && *out && !in_direct_or_peer_record()) {
        ID3D12GraphicsCommandList* list = nullptr;
        if (SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&list))) && list) {
            note_list_alloc(list, alloc);
            if (g_hooks_installed.load(std::memory_order_acquire))
                direct_state_of(list)->reset(pso);
            else
                direct_state_of(list)->valid = false;
            list->Release();
        }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE hk_dev4_create_cl1(void* dev4, UINT mask, D3D12_COMMAND_LIST_TYPE type, UINT flags,
                                             REFIID riid, void** out) {
    const HRESULT hr = real_dev4_create_cl1(dev4, mask, type, flags, riid, out);
    if (SUCCEEDED(hr) && out && *out && !in_direct_or_peer_record()) {
        ID3D12GraphicsCommandList* list = nullptr;
        if (SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&list))) && list) {
            note_list_alloc(list, nullptr);
            if (g_hooks_installed.load(std::memory_order_acquire))
                direct_state_of(list)->reset(nullptr);
            else
                direct_state_of(list)->valid = false;
            list->Release();
        }
    }
    return hr;
}

void STDMETHODCALLTYPE hk_queue_execute(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists) {
    real_queue_execute(q, n, lists);
    if (q != t_last_seen) {
        t_last_seen = q;
        if (q && q->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) t_last_direct = q;
    }
    if (t_in_split_execute == 0 && g_booked.load(std::memory_order_acquire) && q && lists && n) {
        std::lock_guard<std::mutex> lock(globals().track_mutex);
        stamp_bookings_locked(q, n, lists);
    }
}

bool restore_direct_state(ID3D12GraphicsCommandList* cmd) {
    ID3D12GraphicsCommandList* const real_cmd = nr::pe::split::unwrap_d3d12_object(cmd);
    if (!real_cmd) return false;
    const DirectListState* s = direct_state_of(real_cmd);
    if (!s || !s->valid || s->unknown_flags != 0) return false;

    ++t_in_direct_record;
    t_in_direct_restore = true;
    const DirectRootArgs& r = s->compute_root;
    if (r.rs_set && r.rs) {
        real_cmd->SetComputeRootSignature(r.rs);
        for (UINT i = 0; i < 64; ++i) {
            if (r.mask & (1ull << i)) {
                switch (r.kind[i]) {
                case 1:
                    g_host_table_replays.fetch_add(1, std::memory_order_relaxed);
                    real_cmd->SetComputeRootDescriptorTable(i, {r.value[i]});
                    break;
                case 2: real_cmd->SetComputeRootConstantBufferView(i, r.value[i]); break;
                case 3: real_cmd->SetComputeRootShaderResourceView(i, r.value[i]); break;
                case 4: real_cmd->SetComputeRootUnorderedAccessView(i, r.value[i]); break;
                default: break;
                }
            }
            if ((r.const_param_mask & (1ull << i)) && r.const_vals[i]) {
                uint64_t dm = r.const_dword_mask[i];
                while (dm) {
                    const UINT start = UINT(__builtin_ctzll(dm));
                    UINT count = 0;
                    while (start + count < 64 && (dm & (1ull << (start + count)))) ++count;
                    real_cmd->SetComputeRoot32BitConstants(i, count, &(*r.const_vals[i])[start], start);
                    const uint64_t run = (count == 64) ? ~0ull : ((1ull << count) - 1ull);
                    dm &= ~(run << start);
                }
            }
        }
    }
    if (s->so_last && s->so_set && s->state_object) {
        ID3D12GraphicsCommandList* cl4 = nullptr;
        if (SUCCEEDED(real_cmd->QueryInterface(kIID_List4, reinterpret_cast<void**>(&cl4))) && cl4) {
            reinterpret_cast<PFN_CL_SetPso1>((*reinterpret_cast<void***>(cl4))[75])(cl4, s->state_object);
            cl4->Release();
        }
    } else if (s->pso_set && s->pso) {
        real_cmd->SetPipelineState(s->pso);
    }
    t_in_direct_restore = false;
    --t_in_direct_record;
    return true;
}

bool validate_core_method_fn(void* fn, const char* name, std::string* why) {
    if (!fn) {
        if (why) *why = std::string("direct state hook failed: null slot for ") + name;
        return false;
    }
    std::string mod;
    if (!in_d3d12_core_module(fn, &mod)) {
        if (why) *why = std::string("direct state hook refused: ") + name + " outside D3D12 module (" + mod + ")";
        return false;
    }
    return true;
}

struct HookCommit {
    const char* name;
    std::function<MH_STATUS()> fn;
};

template <class Fn>
bool queue_core_method_fn(void* fn, Fn detour, Fn* real, const char* name,
                          std::vector<std::function<void()>>& cancels,
                          std::vector<HookCommit>& commits,
                          std::vector<std::function<void()>>& undo,
                          bool& any_queued,
                          std::string* why) {
    if (!validate_core_method_fn(fn, name, why)) return false;
    // Pin the hooked D3D12 runtime module (D3D12Core.dll / d3d12.dll) so it cannot be unloaded under active hooks.
    HMODULE pinned = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                       reinterpret_cast<LPCWSTR>(fn), &pinned);
    nr::pe::set_diag_stage(name);
    typename nr::hudcap::MethodHook<Fn>::QueuedRaw pending{};
    const MH_STATUS st = nr::hudcap::MethodHook<Fn>::queue_raw(fn, detour, real, &pending);
    if (st != MH_OK) {
        if (why) *why = std::string("direct state hook failed on ") + name + " (" + MH_StatusToString(st) + ")";
        return false;
    }
    if (pending.queued_mh) {
        any_queued = true;
        cancels.push_back([pending]() { nr::hudcap::MethodHook<Fn>::cancel_raw(pending); });
    }
    if (pending.needs_commit) {
        commits.push_back({name, [pending, fn, detour, real, &undo]() -> MH_STATUS {
            const MH_STATUS commit_st = nr::hudcap::MethodHook<Fn>::commit_raw(pending);
            if (commit_st == MH_OK)
                undo.push_back([fn, detour, real]() { nr::hudcap::MethodHook<Fn>::remove_raw(fn, detour, real); });
            return commit_st;
        }});
    }
    return true;
}

}  // namespace

bool install_hooks(ID3D12Device* dev, ID3D12GraphicsCommandList* cl, std::string* why) {
    if (g_hooks_installed.load(std::memory_order_acquire))
        return g_hooks_ok.load(std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(globals().hook_install_mutex);
    if (g_hooks_installed.load(std::memory_order_relaxed))
        return g_hooks_ok.load(std::memory_order_relaxed);
    if (!dev) {
        if (why) *why = "direct state hooks: null device";
        return false;
    }
    struct ScopedDiagStage {
        const char* prev;
        explicit ScopedDiagStage(const char* s) : prev(nr::pe::diag_stage()) { nr::pe::set_diag_stage(s); }
        ~ScopedDiagStage() { nr::pe::set_diag_stage(prev); }
    } stage_guard("direct: probe_objects");
    // Also pin d3d12.dll if present in the process so Streamline unload cannot drop D3D12 exports.
    HMODULE d3d12_pinned = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN, L"d3d12.dll", &d3d12_pinned);
    dev = nr::pe::split::unwrap_d3d12_object(dev);
    cl = nr::pe::split::unwrap_d3d12_object(cl);
    if (g_failed_device.load(std::memory_order_acquire) == dev) {
        if (why) *why = "direct state hooks previously failed on this device";
        return false;
    }

    ID3D12CommandAllocator* temp_alloc = nullptr;
    ID3D12GraphicsCommandList* temp_cl = nullptr;
    if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&temp_alloc))) || !temp_alloc) {
        if (why) *why = "direct state hooks: CreateCommandAllocator failed";
        return false;
    }
    if (!cl) {
        if (SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, temp_alloc, nullptr, IID_PPV_ARGS(&temp_cl))) && temp_cl) {
            temp_cl->Close();
            cl = temp_cl;
        }
    }
    ID3D12CommandQueue* temp_q = nullptr;
    D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
    dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&temp_q));

    struct Hold {
        ID3D12GraphicsCommandList* l;
        ID3D12CommandAllocator* a;
        ID3D12CommandQueue* q;
        ~Hold() {
            nr::pe::set_diag_stage("direct: release_probes");
            if (l) l->Release();
            if (a) a->Release();
            if (q) q->Release();
        }
    } hold{temp_cl, temp_alloc, temp_q};

    if (!cl || !temp_q) {
        if (why) *why = "direct state hooks: probe object creation failed";
        return false;
    }

    void** cavt = *reinterpret_cast<void***>(temp_alloc);
    void** clvt = *reinterpret_cast<void***>(cl);
    void** qvt = *reinterpret_cast<void***>(temp_q);
    void** dvt = *reinterpret_cast<void***>(dev);

    void* ca_reset_fn = cavt[8];
    void* ca_rel_fn = cavt[2];
    void* dev_cmd_sig_fn = dvt[41];
    void* close_fn = nr::pe::split::unwrap_peer_list_method(clvt, 9);
    void* reset_fn = nr::pe::split::unwrap_peer_list_method(clvt, 10);
    void* clear_state_fn = nr::pe::split::unwrap_peer_list_method(clvt, 11);
    void* set_pso_fn = nr::pe::split::unwrap_peer_list_method(clvt, 25);
    void* exec_bundle_fn = nr::pe::split::unwrap_peer_list_method(clvt, 27);
    void* set_heaps_fn = nr::pe::split::unwrap_peer_list_method(clvt, 28);
    void* set_compute_rs_fn = nr::pe::split::unwrap_peer_list_method(clvt, 29);
    void* set_compute_table_fn = nr::pe::split::unwrap_peer_list_method(clvt, 31);
    void* set_compute_const_fn = nr::pe::split::unwrap_peer_list_method(clvt, 33);
    void* set_compute_consts_fn = nr::pe::split::unwrap_peer_list_method(clvt, 35);
    void* set_compute_cbv_fn = nr::pe::split::unwrap_peer_list_method(clvt, 37);
    void* set_compute_srv_fn = nr::pe::split::unwrap_peer_list_method(clvt, 39);
    void* set_compute_uav_fn = nr::pe::split::unwrap_peer_list_method(clvt, 41);
    void* exec_indirect_fn = nr::pe::split::unwrap_peer_list_method(clvt, 59);
    void* cl_rel_fn = nr::pe::split::unwrap_peer_list_method(clvt, 2);
    void* cl4_pso1_fn = nullptr;
    bool has_cl4 = false;
    {
        ID3D12GraphicsCommandList* cl4 = nullptr;
        if (SUCCEEDED(cl->QueryInterface(kIID_List4, reinterpret_cast<void**>(&cl4))) && cl4) {
            void** vt4 = *reinterpret_cast<void***>(cl4);
            cl4_pso1_fn = nr::pe::split::unwrap_peer_list_method(vt4, 75);
            has_cl4 = true;
            cl4->Release();
        }
    }
    void* dev_create_cl_fn = nr::pe::split::orig_device_create_cl(dvt);
    void* dev4_create_cl1_fn = nullptr;
    bool has_dev4 = false;
    {
        IUnknown* dev4 = nullptr;
        if (SUCCEEDED(dev->QueryInterface(kIID_Dev4, reinterpret_cast<void**>(&dev4))) && dev4) {
            void** dvt4 = *reinterpret_cast<void***>(dev4);
            dev4_create_cl1_fn = dvt4[51];
            has_dev4 = true;
            dev4->Release();
        }
    }
    void* queue_exec_fn = nr::pe::split::unwrap_peer_queue_execute(qvt);
    void* q_rel_fn = qvt[2];

    // Pre-validate every target module address before patching any live D3D12 method so a peer
    // wrapper (e.g. wrapped ExecuteCommandLists) rejects cleanly with zero MinHook rollback churn.
    const struct { void* fn; const char* name; bool active; } checks[] = {
        {ca_reset_fn, "Allocator::Reset", true},
        {ca_rel_fn, "Allocator::Release", true},
        {dev_cmd_sig_fn, "CreateCommandSignature", true},
        {close_fn, "Close", true},
        {reset_fn, "Reset", true},
        {clear_state_fn, "ClearState", true},
        {set_pso_fn, "SetPipelineState", true},
        {exec_bundle_fn, "ExecuteBundle", true},
        {set_heaps_fn, "SetDescriptorHeaps", true},
        {set_compute_rs_fn, "SetComputeRootSignature", true},
        {set_compute_table_fn, "SetComputeRootDescriptorTable", true},
        {set_compute_const_fn, "SetComputeRoot32BitConstant", true},
        {set_compute_consts_fn, "SetComputeRoot32BitConstants", true},
        {set_compute_cbv_fn, "SetComputeRootConstantBufferView", true},
        {set_compute_srv_fn, "SetComputeRootShaderResourceView", true},
        {set_compute_uav_fn, "SetComputeRootUnorderedAccessView", true},
        {exec_indirect_fn, "ExecuteIndirect", true},
        {cl_rel_fn, "CommandList::Release", cl_rel_fn != ca_rel_fn},
        {cl4_pso1_fn, "SetPipelineState1", has_cl4},
        {dev_create_cl_fn, "CreateCommandList", true},
        {dev4_create_cl1_fn, "CreateCommandList1", has_dev4},
        {queue_exec_fn, "ExecuteCommandLists", true},
        {q_rel_fn, "CommandQueue::Release", q_rel_fn != ca_rel_fn && q_rel_fn != cl_rel_fn},
    };
    bool ok = true;
    for (const auto& c : checks) {
        if (!c.active) continue;
        if (!validate_core_method_fn(c.fn, c.name, why)) {
            ok = false;
            break;
        }
    }

    std::vector<std::function<void()>> cancels;
    std::vector<HookCommit> commits;
    std::vector<std::function<void()>> undo;
    bool any_queued = false;
    void* hooked_cl_rel = nullptr;
    if (ok) {
        ok = ok && queue_core_method_fn(ca_reset_fn, &hk_ca_reset, &real_ca_reset, "Allocator::Reset", cancels, commits, undo, any_queued, why);
        ok = ok && queue_core_method_fn(ca_rel_fn, &hk_ca_release, &real_ca_release, "Allocator::Release", cancels, commits, undo, any_queued, why);
        ok = ok && queue_core_method_fn(dev_cmd_sig_fn, &hk_dev_create_cmd_sig, &real_dev_create_cmd_sig, "CreateCommandSignature", cancels, commits, undo, any_queued, why);
        ok = ok && queue_core_method_fn(reset_fn, &hk_cl_reset, &real_cl_reset, "Reset", cancels, commits, undo, any_queued, why);
        ok = ok && queue_core_method_fn(clear_state_fn, &hk_cl_clear_state, &real_cl_clear_state, "ClearState", cancels, commits, undo, any_queued, why);
        ok = ok && queue_core_method_fn(set_pso_fn, &hk_cl_set_pso, &real_cl_set_pso, "SetPipelineState", cancels, commits, undo, any_queued, why);
        ok = ok && queue_core_method_fn(exec_bundle_fn, &hk_cl_exec_bundle, &real_cl_exec_bundle, "ExecuteBundle", cancels, commits, undo, any_queued, why);
        ok = ok && queue_core_method_fn(set_heaps_fn, &hk_cl_set_heaps, &real_cl_set_heaps, "SetDescriptorHeaps", cancels, commits, undo, any_queued, why);
        ok = ok && queue_core_method_fn(set_compute_rs_fn, &hk_cl_set_compute_rs, &real_cl_set_compute_rs, "SetComputeRootSignature", cancels, commits, undo, any_queued, why);
        ok = ok && queue_core_method_fn(set_compute_table_fn, &hk_cl_set_compute_table, &real_cl_set_compute_table, "SetComputeRootDescriptorTable", cancels, commits, undo, any_queued, why);
        ok = ok && queue_core_method_fn(set_compute_const_fn, &hk_cl_set_compute_const, &real_cl_set_compute_const, "SetComputeRoot32BitConstant", cancels, commits, undo, any_queued, why);
        ok = ok && queue_core_method_fn(set_compute_consts_fn, &hk_cl_set_compute_consts, &real_cl_set_compute_consts, "SetComputeRoot32BitConstants", cancels, commits, undo, any_queued, why);
        ok = ok && queue_core_method_fn(set_compute_cbv_fn, &hk_cl_set_compute_cbv, &real_cl_set_compute_cbv, "SetComputeRootConstantBufferView", cancels, commits, undo, any_queued, why);
        ok = ok && queue_core_method_fn(set_compute_srv_fn, &hk_cl_set_compute_srv, &real_cl_set_compute_srv, "SetComputeRootShaderResourceView", cancels, commits, undo, any_queued, why);
        ok = ok && queue_core_method_fn(set_compute_uav_fn, &hk_cl_set_compute_uav, &real_cl_set_compute_uav, "SetComputeRootUnorderedAccessView", cancels, commits, undo, any_queued, why);
        ok = ok && queue_core_method_fn(exec_indirect_fn, &hk_cl_exec_indirect, &real_cl_exec_indirect, "ExecuteIndirect", cancels, commits, undo, any_queued, why);
        if (ok && cl_rel_fn != ca_rel_fn) {
            ok = queue_core_method_fn(cl_rel_fn, &hk_cl_release, &real_cl_release, "CommandList::Release", cancels, commits, undo, any_queued, why);
            if (ok) hooked_cl_rel = cl_rel_fn;
        }
        if (ok && has_cl4) {
            ok = queue_core_method_fn(cl4_pso1_fn, &hk_cl_set_pso1, &real_cl_set_pso1, "SetPipelineState1", cancels, commits, undo, any_queued, why);
        }
        ok = ok && queue_core_method_fn(dev_create_cl_fn, &hk_dev_create_cl, &real_dev_create_cl, "CreateCommandList", cancels, commits, undo, any_queued, why);
        if (ok && has_dev4) {
            ok = queue_core_method_fn(dev4_create_cl1_fn, &hk_dev4_create_cl1, &real_dev4_create_cl1, "CreateCommandList1", cancels, commits, undo, any_queued, why);
        }
        ok = ok && queue_core_method_fn(queue_exec_fn, &hk_queue_execute, &real_queue_execute, "ExecuteCommandLists", cancels, commits, undo, any_queued, why);
        if (ok && q_rel_fn != ca_rel_fn && q_rel_fn != hooked_cl_rel) {
            ok = queue_core_method_fn(q_rel_fn, &hk_queue_release, &real_queue_release, "CommandQueue::Release", cancels, commits, undo, any_queued, why);
        }
    }

    bool apply_attempted = false;
    if (ok && any_queued) {
        nr::pe::set_diag_stage("direct: MH_ApplyQueued");
        apply_attempted = true;
        const MH_STATUS apply_st = MH_ApplyQueued();
        if (apply_st != MH_OK) {
            ok = false;
            if (why) *why = std::string("direct state hooks MH_ApplyQueued failed (") + MH_StatusToString(apply_st) + ")";
        }
    }

    if (ok) {
        for (const auto& c : commits) {
            nr::pe::set_diag_stage(c.name);
            const MH_STATUS commit_st = c.fn();
            if (commit_st != MH_OK) {
                ok = false;
                if (why) *why = std::string("direct state hook commit failed on ") + c.name + " (" + MH_StatusToString(commit_st) + ")";
                break;
            }
        }
    }

    if (!ok) {
        for (auto it = undo.rbegin(); it != undo.rend(); ++it) (*it)();
        for (auto it = cancels.rbegin(); it != cancels.rend(); ++it) (*it)();
        if (apply_attempted) MH_ApplyQueued();
        g_hooked_ca_release_fn = nullptr;
        g_hooked_cl_release_fn = nullptr;
        g_hooked_cl_close_fn = nullptr;
        g_hooked_cl_reset_fn = nullptr;
        g_failed_device.store(dev, std::memory_order_release);
        g_hooks_ok.store(false, std::memory_order_relaxed);
        if (why && !why->empty()) log("[nr] %s", why->c_str());
        return false;
    }

    g_hooked_ca_release_fn = ca_rel_fn;
    g_hooked_cl_release_fn = hooked_cl_rel;
    g_hooked_cl_close_fn = close_fn;
    g_hooked_cl_reset_fn = reset_fn;
    g_failed_device.store(nullptr, std::memory_order_release);
    g_hooks_ok.store(true, std::memory_order_relaxed);
    g_hooks_installed.store(true, std::memory_order_release);
    refresh_peer();
    nr::pe::split::set_split_execution_hooks(&begin_split_execution, &end_split_execution);
    log("[nr] Direct compute-state hooks active (compute-only tracking, read-only heap observer)");
    return true;
}

bool in_record() { return t_in_direct_record != 0; }

// OtterRR (OtterRR.asi) / legacy OpenRR (openrr-amd.asi) records its own lists on the D3D12 Direct route too: while it
// does, its calls are not the game's state (its OpenRR_IsInDirectRecord; it asks ours, NR_IsInDirectRecord, the same).
// Looked for at each feature creation until found; without it in_direct_or_peer_record() is this module's flag alone.
void refresh_peer() {
    if (g_peer_in_record.load(std::memory_order_acquire)) return;
    for (const wchar_t* name : {L"OtterRR.asi", L"OtterRR-loadlate.asi", L"openrr-amd.asi", L"openrr-amd-loadlate.asi"})
        if (HMODULE mod = GetModuleHandleW(name))
            if (auto fn = reinterpret_cast<PeerInRecordFn>(GetProcAddress(mod, "OpenRR_IsInDirectRecord"))) {
                g_peer_in_record.store(fn, std::memory_order_release);
                return;
            }
}

void note_command_signature(ID3D12CommandSignature* sig, const D3D12_COMMAND_SIGNATURE_DESC* desc) {
    register_direct_cmd_sig(sig, desc);
    ID3D12CommandSignature* const real_sig = nr::pe::split::unwrap_d3d12_object(sig);
    if (real_sig && real_sig != sig) register_direct_cmd_sig(real_sig, desc);
}

bool ready(ID3D12Device* dev, ID3D12GraphicsCommandList* cl, std::string* why, bool* waiting_reset) {
    if (waiting_reset) *waiting_reset = false;
    dev = nr::pe::split::unwrap_d3d12_object(dev);
    ID3D12GraphicsCommandList* const real_cl = nr::pe::split::unwrap_d3d12_object(cl);
    if (!install_hooks(dev, real_cl, why)) return false;
    if (!cl) {
        if (why) *why = "null command list";
        return false;
    }
    bool outer_cut_active = false;
    if (*reinterpret_cast<void***>(cl) && nr::pe::split::is_split_list(cl, &outer_cut_active) && outer_cut_active) {
        if (why) *why = "the command list has an active bridge cut";
        return false;
    }
    cl = real_cl;
    if (!cl) {
        if (why) *why = "null command list";
        return false;
    }
    void** vt = *reinterpret_cast<void***>(cl);
    bool split_cut_active = false;
    const bool split_vt = vt && nr::pe::split::is_split_list(cl, &split_cut_active);
    if (split_vt && split_cut_active) {
        if (why) *why = "the command list has an active bridge cut";
        return false;
    }
    // The bridge's split patches any command list class it is given, a wrapper's too (as 0.0.9: the bridge cuts such
    // lists). Direct follows a list's state through D3D12's own methods, so a split-patched class qualifies only when
    // the Close / Reset under it are D3D12's (or ours): a Streamline proxy list is unwrapped above, a peer's vtable
    // hooks are looked through by its CUX_OrigD3D12ListMethod export; any other wrapper's list goes to the bridge.
    if (!vt) {
        if (why) *why = "the command list vtable is wrapped outside D3D12 module";
        return false;
    }
    void* close_fn = split_vt ? nr::pe::split::orig_list_method(vt, 9) : vt[9];
    void* reset_fn = split_vt ? nr::pe::split::orig_list_method(vt, 10) : vt[10];
    if (close_fn != g_hooked_cl_close_fn || reset_fn != g_hooked_cl_reset_fn) {
        struct PeerVtCache {
            void** vt = nullptr;
            void* raw_close = nullptr;
            void* raw_reset = nullptr;
        };
        thread_local PeerVtCache tl_peer[4]{};
        thread_local unsigned tl_peer_next = 0;
        bool cached = false;
        for (const auto& e : tl_peer) {
            if (e.vt == vt && e.raw_close == vt[9] && e.raw_reset == vt[10]) {
                cached = true;
                break;
            }
        }
        if (!cached) {
            auto core_or_hooked = [](void* c, void* r) {
                return (c == g_hooked_cl_close_fn && r == g_hooked_cl_reset_fn) ||
                       (in_d3d12_core_module(c) && in_d3d12_core_module(r));
            };
            bool ok = core_or_hooked(close_fn, reset_fn);
            if (!ok) {
                close_fn = nr::pe::split::unwrap_peer_list_method(vt, 9);
                reset_fn = nr::pe::split::unwrap_peer_list_method(vt, 10);
                ok = core_or_hooked(close_fn, reset_fn);
            }
            if (!ok) {
                if (why) *why = "the command list vtable is wrapped outside D3D12 module";
                return false;
            }
            tl_peer[tl_peer_next++ & 3u] = {vt, vt[9], vt[10]};
        }
    }
    const DirectListState* s = direct_state_of(cl);
    if (!s || !s->valid) {
        if (waiting_reset) *waiting_reset = true;
        if (why) *why = "the command list was made before the direct state hooks";
        return false;
    }
    if (s->unknown_flags) {
        if (why) {
            if (s->unknown_flags == kUnknownIndirect)
                *why = "the command list recorded an unknown ExecuteIndirect signature";
            else if (s->unknown_flags == kUnknownBundle)
                *why = "the command list executed an untracked bundle";
            else
                *why = "the command list recorded an unknown ExecuteIndirect signature and executed an untracked bundle";
        }
        return false;
    }
    return true;
}

Scope::Scope(ID3D12GraphicsCommandList* cl, bool restore) : cl_(cl), restore_(restore), entered_(true) {
    ++t_in_direct_record;
}

Scope::~Scope() {
    release();
}

void Scope::release() {
    if (!entered_) return;
    entered_ = false;
    const int after = --t_in_direct_record;
    if (after == 0 && restore_ && cl_) restore_direct_state(cl_);
    cl_ = nullptr;
    restore_ = false;
}

nr::gpu::Ticket book(ID3D12CommandList* list) {
    list = nr::pe::split::unwrap_d3d12_object(list);
    if (!list) return nullptr;
    DirectGlobals& d = globals();
    std::lock_guard<std::mutex> lock(d.track_mutex);
    const auto it = d.recordings.find(list);
    if (it != d.recordings.end() && it->second && !it->second->sealed) return it->second;
    auto rec = std::make_shared<nr::gpu::Recording>();
    d.recordings[list] = rec;
    g_booked.store(true, std::memory_order_release);
    return rec;
}

void own_list_opened(ID3D12GraphicsCommandList* list, ID3D12CommandAllocator* alloc) {
    list = nr::pe::split::unwrap_d3d12_object(list);
    alloc = nr::pe::split::unwrap_d3d12_object(alloc);
    if (!list) return;
    seal_list_recording(list);
    note_list_alloc(list, alloc);
    direct_state_of(list)->reset(nullptr);
}

bool completed(const nr::gpu::Ticket& rec) {
    if (!rec) return false;
    if (rec->strict_ready()) return true;
    if (!rec->quiet_ready()) return false;
    static int said = 0;
    if (said < 3) {
        ++said;
        log("[nr] D3D12 passthrough: a recorded command list ran and finished but was not reset for 2 s (%s); taken as finished",
            rec->sealed ? "sealed" : rec->ever_submitted ? "executed, kept by the game" : "never executed");
    }
    return true;
}

void note_execution(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists) {
    if (!queue || !lists || !count || !g_booked.load(std::memory_order_acquire)) return;
    queue = nr::pe::split::unwrap_d3d12_object(queue);
    std::vector<ID3D12CommandList*> unwrapped;
    ID3D12CommandList* const* target_lists = lists;
    for (UINT i = 0; i < count; ++i) {
        ID3D12CommandList* u = nr::pe::split::unwrap_d3d12_object(lists[i]);
        if (u != lists[i] && unwrapped.empty()) unwrapped.assign(lists, lists + count);
        if (!unwrapped.empty()) unwrapped[i] = u;
    }
    if (!unwrapped.empty()) target_lists = unwrapped.data();
    std::lock_guard<std::mutex> lock(globals().track_mutex);
    stamp_bookings_locked(queue, count, target_lists);
}

void begin_split_execution() { ++t_in_split_execute; }

void end_split_execution(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists) {
    if (t_in_split_execute > 0 && --t_in_split_execute == 0)
        note_execution(queue, count, lists);
}

void seal(const nr::gpu::Ticket& rec) { if (rec) rec->seal(); }
void invalidate(const nr::gpu::Ticket& rec) { if (rec) rec->seal(); }
ID3D12CommandQueue* last_direct_queue() { return t_last_direct; }

bool hooks_installed() {
    return g_hooks_installed.load(std::memory_order_acquire) && g_hooks_ok.load(std::memory_order_relaxed);
}
uint64_t host_table_replays() { return g_host_table_replays.load(std::memory_order_relaxed); }
uint64_t nr_set_heap_count() { return g_nr_heap_sets.load(std::memory_order_relaxed); }
uint64_t nr_set_table_count() { return g_nr_table_sets.load(std::memory_order_relaxed); }
void reset_counters() {
    g_host_table_replays.store(0, std::memory_order_relaxed);
    g_nr_heap_sets.store(0, std::memory_order_relaxed);
    g_nr_table_sets.store(0, std::memory_order_relaxed);
}
size_t tracked_list_count() {
    DirectGlobals& d = globals();
    size_t n = 0;
    for (DirectStateShard& shard : d.direct_shards) {
        std::lock_guard<std::mutex> lock(shard.mutex);
        n += shard.map.size();
    }
    return n;
}
size_t tracked_recording_count() {
    DirectGlobals& d = globals();
    std::lock_guard<std::mutex> lock(d.track_mutex);
    return d.recordings.size();
}
size_t tracked_queue_fence_count() {
    DirectGlobals& d = globals();
    std::lock_guard<std::mutex> lock(d.track_mutex);
    return d.queue_fences.size();
}

}  // namespace nr::pe::d3d12_direct

extern "C" __declspec(dllexport) int NR_IsInDirectRecord() {
    return nr::pe::d3d12_direct::in_record() ? 1 : 0;
}

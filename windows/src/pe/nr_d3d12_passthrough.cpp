// The D3D12 passthrough's switch and canary (nr_d3d12_passthrough.hpp): the switch from dlssnr-amd.ini, the canary on
// the game's own D3D12 device and queue.
#include "nr_d3d12_passthrough.hpp"
#include "nr_d3d12_passthrough_elf.hpp"
#include "nr_d3d12_canary_records.hpp"
#include "nr_gpu_arch.hpp"
#include "nr_pipeline_binary.hpp"
#include "nr_path_u8.hpp"
#include "nr_path_win.hpp"
#include "nr_d3d12_direct_state.hpp"
#include "nr_pe_crash.hpp"
#include "nr_pe_d3d12split.hpp"
#include "nr_pe_log.hpp"
#include "nr_pe_session.hpp"
#include "nr_pe_vkdevice.hpp"
#include <dxgi1_4.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>
#include <vector>

namespace nr::pe::d3d12_passthrough {
namespace {

using nr::pe::log;

constexpr const char* kSection = "D3D12Passthrough";

std::mutex g_lock;            // the strings below
std::string g_ini;            // dlssnr-amd.ini (UTF-8)
bool g_enabled = false;
std::string g_backend = "not run", g_network, g_adapter;
constexpr size_t kMaxBackendLogged = 16;
std::vector<std::string> g_backend_logged;
std::atomic<int> g_canary{int(Canary::kNotRun)};
std::atomic<bool> g_canary_started{false};
std::string g_canary_line = "not run";
std::atomic<int> g_arch{int(nr::arch::GpuArch::unknown)};   // arch(): set by on_device
std::atomic<uint32_t> g_gfx11_mach{0};
std::atomic<uint64_t> g_runs{0}, g_fallbacks{0}, g_waits{0};
std::atomic<bool> g_produced{false};   // the last recorded frame actually carried NR (not a copy-through)
std::atomic<ULONGLONG> g_fallback_ms{0};   // note_bridge_fallback: when a frame last went through the bridge instead

std::string hr_text(HRESULT hr) {
    char b[16];
    std::snprintf(b, sizeof b, "0x%08lX", static_cast<unsigned long>(hr));
    return b;
}
std::string lower(std::string s) {
    for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
std::string trim(const std::string& s) {
    const size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}
std::string read_file(const std::string& path) {
    std::string text;
    if (FILE* f = nr::u8::fopen(path.c_str(), "rb")) {
        char buf[4096];
        size_t got;
        while ((got = std::fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, got);
        std::fclose(f);
    }
    return text;
}
// [D3D12Passthrough] Enabled as the file says it; `def` when the key is not there (an ini of an older version).
bool read_enabled(const std::string& path, bool def) {
    const std::string text = read_file(path);
    std::string section;
    size_t at = 0;
    while (at < text.size()) {
        size_t eol = text.find('\n', at);
        const std::string line = text.substr(at, eol == std::string::npos ? std::string::npos : eol - at);
        at = eol == std::string::npos ? text.size() : eol + 1;
        const std::string t = trim(line.substr(0, line.find_first_of(";#")));
        if (t.empty()) continue;
        if (t.front() == '[') {
            const auto e = t.find(']');
            section = lower(trim(t.substr(1, e == std::string::npos ? std::string::npos : e - 1)));
            continue;
        }
        const auto eq = t.find('=');
        if (section == lower(kSection) && eq != std::string::npos && lower(trim(t.substr(0, eq))) == "enabled") {
            const std::string v = trim(t.substr(eq + 1));
            if (v == "1") return true;
            if (v == "0") return false;
            log("[d3d12] dlssnr-amd.ini [%s] Enabled = %s not understood: %d", kSection, v.c_str(), def ? 1 : 0);
            return def;
        }
    }
    return def;
}
// [D3D12Passthrough] Enabled in the file, everything else as it was (the line rewritten in place, or added to its
// section, or the section added at the end) - as NetworkSwitch::write_key does for [Network].
DWORD write_enabled(const std::string& path, bool on) {
    const std::string text = read_file(path), value = on ? "1" : "0";
    const bool crlf = text.find("\r\n") != std::string::npos;
    const std::string nl = crlf ? "\r\n" : "\n";
    std::string out, section;
    bool done = false;
    size_t at = 0;
    while (at < text.size()) {
        size_t eol = text.find('\n', at);
        const std::string line = text.substr(at, eol == std::string::npos ? std::string::npos : eol - at + 1);
        at = eol == std::string::npos ? text.size() : eol + 1;
        const std::string t = trim(line.substr(0, line.find_first_of(";#")));
        if (!t.empty() && t.front() == '[') {
            if (!done && section == lower(kSection)) { out += "Enabled = " + value + nl; done = true; }
            const auto e = t.find(']');
            section = lower(trim(t.substr(1, e == std::string::npos ? std::string::npos : e - 1)));
        } else if (!done && section == lower(kSection)) {
            const auto eq = t.find('=');
            if (eq != std::string::npos && lower(trim(t.substr(0, eq))) == "enabled") {
                out += "Enabled = " + value + (line.size() && line.back() == '\n' ? nl : "");
                done = true;
                continue;
            }
        }
        out += line;
    }
    if (!done) {
        if (section != lower(kSection)) {
            if (!out.empty() && out.back() != '\n') out += nl;
            out += nl + "[" + kSection + "]" + nl;
        }
        out += "Enabled = " + value + nl;
    }
    return nr::u8::write_whole(path, out);   // (0, else the Windows error)
}
template <class T> void release(T*& p) { if (p) { p->Release(); p = nullptr; } }

// ---- the canary on the game's device ------------------------------------------------------------------------------
// One small kernel (windows/shaders/canary/canary.comp) whose ACO record exists for every architecture NR runs
// (nr_d3d12_canary_records.hpp: gfx12, gfx11), run on the game's GPU exactly as the network's kernels are - the record of
// the GPU's architecture built into the carrier ELF with its prologue (build_model_elf_from_nrp), the network's root
// signature (one constant and the binding table as root UAV), the binding table's descriptors, push block and grid at
// the network's offsets - on a known input and read back: the passthrough runs only when the driver took that ELF and
// the GPU computed exactly what the kernel computes (every value compared, no tolerance).
constexpr uint32_t kN = 128, kWords = 32;
void fill_push(uint32_t* p) {
    p[0] = 3; p[1] = 0x21; p[2] = kN; p[3] = 0x100;
    for (uint32_t k = 4; k < kWords; ++k) p[k] = 0x30 + k;
}
uint32_t aco_value(uint32_t i, uint32_t in, const uint32_t* p) {
    uint32_t x = in ^ (p[3] + i);
    for (uint32_t k = 4; k < kWords; ++k) x ^= p[k] + (i << (k & 7));
    return x * p[0] + p[1] + i;
}

ID3D12Resource* buffer(ID3D12Device* device, D3D12_HEAP_TYPE heap, uint64_t size, D3D12_RESOURCE_STATES state, bool uav) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = heap;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = size; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
    ID3D12Resource* r = nullptr;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(&r)))) return nullptr;
    return r;
}

struct CanaryJob { ID3D12Device* device; ID3D12CommandQueue* queue; nr::arch::GpuArch arch; };

void finish_canary(Canary c, const std::string& line) {
    { std::lock_guard<std::mutex> g(g_lock); g_canary_line = std::string(canary_name(c)) + ": " + line; }
    g_canary = int(c);
    if (c != Canary::kHit) {   // what can run: as on the bridge (nr_pe_session.cpp)
        g_arch = int(nr::arch::GpuArch::unknown);
        nr::pe::set_d3d12_native(false, nr::arch::GpuArch::unknown);
    }
    log("[d3d12] canary %s: %s%s", canary_name(c), line.c_str(),
        c == Canary::kHit ? " - the D3D12 passthrough may run" : " - the D3D12 passthrough stays off");
}

// Minimal 2-strike crash marker around the Direct-ELF canary probe and Direct hook installation (init-time only,
// zero per-frame cost). Scoped to amdxc64.dll + D3D12Core.dll file identities (size + write time) and GPU
// architecture so driver or Agility SDK updates start fresh.
// Every canary launch appends a strike to `.running` and deletes it on clean completion (resetting consecutive
// crashes to 0); 2 consecutive crashes, hangs, or TDRs trip the guard and fall back to the Vulkan bridge.
struct CanaryCrashGuard {
    std::string run_path;
    HANDLE handle = INVALID_HANDLE_VALUE;
    ID3D12Device* dev = nullptr;
    bool tripped = false;
    bool stuck = false;

    static void file_identity(const wchar_t* module_name, DWORD out[4]) {
        out[0] = out[1] = out[2] = out[3] = 0;
        HMODULE mod = GetModuleHandleW(module_name);
        if (!mod) return;
        const std::string path = nr::u8::module_file(mod);
        if (path.empty()) return;
        WIN32_FILE_ATTRIBUTE_DATA info{};
        if (!nr::u8::attributes_ex(path, &info)) return;
        out[0] = info.nFileSizeLow;
        out[1] = info.nFileSizeHigh;
        out[2] = info.ftLastWriteTime.dwLowDateTime;
        out[3] = info.ftLastWriteTime.dwHighDateTime;
    }

    static std::string driver_fingerprint(nr::arch::GpuArch arch) {
        struct {
            DWORD amdxc[4];
            DWORD d3d12core[4];
            int arch_id;
        } key{};
        file_identity(L"amdxc64.dll", key.amdxc);
        file_identity(L"D3D12Core.dll", key.d3d12core);
        if (!key.amdxc[0] && !key.amdxc[1]) return {};
        key.arch_id = int(arch);
        const uint64_t h = elf::fnv_hash(reinterpret_cast<const uint8_t*>(&key), sizeof key);
        char b[24];
        std::snprintf(b, sizeof b, "%s-%016llx", nr::arch::name(arch), (unsigned long long)h);
        return b;
    }

    CanaryCrashGuard(ID3D12Device* d, nr::arch::GpuArch arch) : dev(d) {
        const std::string sig = driver_fingerprint(arch);
        if (sig.empty()) return;
        const std::string dir = nr::u8::writable_data(nr::pe::module_folder()) + "\\aco-cache";
        if (!nr::u8::make_dirs(dir)) {
            log("[d3d12] canary guard: could not create %s (error %lu)", dir.c_str(), GetLastError());
            return;
        }
        run_path = dir + "\\d3d12-canary-" + sig + ".running";
        handle = nr::u8::create_file(run_path, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
                                     FILE_FLAG_WRITE_THROUGH, nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            log("[d3d12] canary guard: could not open %s (error %lu)", run_path.c_str(), GetLastError());
            return;
        }
        LARGE_INTEGER sz{};
        if (!GetFileSizeEx(handle, &sz)) {
            log("[d3d12] canary guard: GetFileSizeEx failed for %s (error %lu)", run_path.c_str(), GetLastError());
        } else if (sz.QuadPart >= 2) {
            tripped = true;
            CloseHandle(handle);
            handle = INVALID_HANDLE_VALUE;
            return;
        }
        LARGE_INTEGER zero{};
        DWORD written = 0;
        SetFilePointerEx(handle, zero, nullptr, FILE_END);
        if (!WriteFile(handle, "1", 1, &written, nullptr) || written != 1)
            log("[d3d12] canary guard: could not write strike to %s (error %lu)", run_path.c_str(), GetLastError());
        FlushFileBuffers(handle);
    }

    CanaryCrashGuard(const CanaryCrashGuard&) = delete;

    ~CanaryCrashGuard() {
        if (handle == INVALID_HANDLE_VALUE) return;
        CloseHandle(handle);
        handle = INVALID_HANDLE_VALUE;
        if (stuck || (dev && FAILED(dev->GetDeviceRemovedReason()))) return;
        if (!DeleteFileW(nr::u8::wide(run_path).c_str()))
            log("[d3d12] canary guard: could not delete %s (error %lu)", run_path.c_str(), GetLastError());
    }
};

// One attempt of the canary of `arch` on `device` with `queue`.
// When `force_plain` is false, chains our root signature via CreateComputePipelineState so D3D12 Debug Layer
// Root Signature validation passes; when true, falls back to CreateComputePipelineFromElf.
Canary run_canary_once(ID3D12Device* device, ID3D12CommandQueue* queue, nr::arch::GpuArch arch, bool force_plain,
                       bool* out_stuck, std::string* out_line) {
    if (out_stuck) *out_stuck = false;
    std::string why;
    ID3D12RootSignature* rs = nullptr;
    ID3D12PipelineState* pso = nullptr;
    ID3D12Resource *in = nullptr, *out = nullptr, *table = nullptr, *readback = nullptr;
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE event = nullptr;
    Canary result = Canary::kFail;
    std::string line;
    do {
        // the architecture's record, as the network's kernels are made for it (gfx11: the machine the driver named)
        const uint8_t* record = nullptr;
        size_t record_bytes = 0;
        uint32_t gfx11 = 0;
        switch (arch) {
        case nr::arch::GpuArch::rdna4:
            record = canary_records::kGfx12; record_bytes = sizeof canary_records::kGfx12;
            break;
        case nr::arch::GpuArch::rdna3:
            record = canary_records::kGfx11; record_bytes = sizeof canary_records::kGfx11;
            gfx11 = gfx11_mach() ? gfx11_mach() : uint32_t(elf::kGfx11Mach[0]);
            break;
        case nr::arch::GpuArch::unknown: case nr::arch::GpuArch::rdna1: case nr::arch::GpuArch::rdna2:
            break;
        }
        if (!record) { line = std::string("no canary for ") + nr::arch::name(arch); break; }
        nr::pe::set_diag_stage("canary: build_elf");
        elf::Bytes kernel;
        const uint32_t spv_dims[3] = {64, 1, 1};
        uint32_t dims[3] = {};
        if (!elf::build_model_elf_from_nrp(record, record_bytes, spv_dims, &kernel, dims, &why, gfx11)) {
            line = "the canary's ELF: " + why; break;
        }
        nr::pe::set_diag_stage("canary: create_rs");
        if (!elf::create_carrier_root_signature(device, 1, &rs, &why)) { line = why; break; }
        uint32_t taken = 0;
        const ULONGLONG t0 = GetTickCount64();
        const bool chained = !force_plain && elf::rs_chain_enabled();
        nr::pe::set_diag_stage("canary: create_pso");
        const bool pso_ok = elf::create_pso_from_elf(device, kernel.data(), kernel.size(), dims, &pso, &why, &taken, rs,
                                                     force_plain);
        log("[d3d12] canary (%s): %s %s in %llu ms, machine 0x%02x", nr::arch::name(arch),
            chained ? "CreateComputePipelineState(ELF)" : "CreateComputePipelineFromElf",
            pso_ok ? "0x00000000" : why.c_str(), (unsigned long long)(GetTickCount64() - t0), unsigned(taken & 0xffu));
        if (!pso_ok) { line = why; break; }
        if (arch == nr::arch::GpuArch::rdna3 && taken && !gfx11_mach()) set_gfx11_mach(taken & 0xffu);
        nr::pe::set_diag_stage("canary: create_buffers");
        in = buffer(device, D3D12_HEAP_TYPE_UPLOAD, kN * 4, D3D12_RESOURCE_STATE_GENERIC_READ, false);
        table = buffer(device, D3D12_HEAP_TYPE_UPLOAD, elf::kTableGridOff + 256, D3D12_RESOURCE_STATE_GENERIC_READ, false);
        out = buffer(device, D3D12_HEAP_TYPE_DEFAULT, kN * 4, D3D12_RESOURCE_STATE_COMMON, true);
        readback = buffer(device, D3D12_HEAP_TYPE_READBACK, kN * 4, D3D12_RESOURCE_STATE_COPY_DEST, false);
        if (!in || !table || !out || !readback) { line = "the canary's buffers could not be made"; break; }
        nr::pe::set_diag_stage("canary: map_inputs");
        uint32_t input[kN], push[kWords] = {};
        for (uint32_t i = 0; i < kN; ++i) input[i] = 0x11110000u + i;
        fill_push(push);
        const uint64_t in_va = in->GetGPUVirtualAddress(), out_va = out->GetGPUVirtualAddress();
        const uint64_t table_va = table->GetGPUVirtualAddress();
        void* map = nullptr;
        const D3D12_RANGE none{0, 0};
        if (FAILED(in->Map(0, &none, &map))) { line = "Map(input)"; break; }
        std::memcpy(map, input, sizeof input);
        in->Unmap(0, nullptr);
        // the binding table as the network's (nr_d3d12_passthrough_net.cpp): the bindings' descriptors from 0 in binding
        // order (canary.comp: 0 input, 1 output), the push block, the grid
        const uint32_t groups = (kN + 63) / 64;
        if (FAILED(table->Map(0, &none, &map))) { line = "Map(table)"; break; }
        auto* t = static_cast<uint8_t*>(map);
        std::memset(t, 0, elf::kTableGridOff + 256);
        elf::put_buf(reinterpret_cast<uint32_t*>(t), in_va, kN * 4);
        elf::put_buf(reinterpret_cast<uint32_t*>(t + 16), out_va, kN * 4);
        std::memcpy(t + elf::kTablePushOff, push, sizeof push);
        const uint32_t grid[3] = {groups, 1, 1};
        std::memcpy(t + elf::kTableGridOff, grid, sizeof grid);
        table->Unmap(0, nullptr);

        nr::pe::set_diag_stage("canary: create_cmdlist");
        if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) ||
            FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, IID_PPV_ARGS(&list))) ||
            FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))) ||
            !(event = CreateEventW(nullptr, FALSE, FALSE, nullptr))) { line = "the canary's command list could not be made"; break; }
        nr::pe::set_diag_stage("canary: record_dispatch");
        list->SetComputeRootSignature(rs);
        list->SetPipelineState(pso);
        const uint32_t tag = 1;
        list->SetComputeRoot32BitConstants(0, 1, &tag, 0);
        list->SetComputeRootUnorderedAccessView(1, table_va);
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = out;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        list->ResourceBarrier(1, &b);
        list->Dispatch(groups, 1, 1);
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        list->ResourceBarrier(1, &b);
        list->CopyBufferRegion(readback, 0, out, 0, kN * 4);
        if (FAILED(list->Close())) { line = "Close(the canary's list)"; break; }
        ID3D12CommandList* lists[] = {list};
        nr::pe::set_diag_stage("canary: execute");
        queue->ExecuteCommandLists(1, lists);
        nr::pe::set_diag_stage("canary: wait_fence");
        const bool sig_ok = SUCCEEDED(queue->Signal(fence, 1)) && SUCCEEDED(fence->SetEventOnCompletion(1, event));
        if (!sig_ok || WaitForSingleObject(event, 5000) != WAIT_OBJECT_0) {
            if (out_stuck) *out_stuck = true;
            line = sig_ok ? "the GPU did not finish the canary within 5 s" : "Signal";
            // Once submitted, any resource the GPU may still use is retained (never released under it).
            fence = nullptr;
            in = out = table = readback = nullptr; list = nullptr; alloc = nullptr; pso = nullptr; rs = nullptr;
            break;
        }
        nr::pe::set_diag_stage("canary: readback");
        if (FAILED(readback->Map(0, nullptr, &map))) { line = "Map(readback)"; break; }
        uint32_t got[kN];
        std::memcpy(got, map, sizeof got);
        readback->Unmap(0, nullptr);
        uint32_t mismatch = 0, first = ~0u;
        for (uint32_t i = 0; i < kN; ++i)
            if (got[i] != aco_value(i, input[i], push)) { ++mismatch; if (first == ~0u) first = i; }
        char text[200];
        std::snprintf(text, sizeof text, "%s: %u values, %u differ from the kernel's (first difference at %d)",
                      nr::arch::name(arch), kN, mismatch, first == ~0u ? -1 : int(first));
        line = text;
        result = mismatch == 0 ? Canary::kHit : Canary::kFail;
    } while (false);
    nr::pe::set_diag_stage("canary: release_resources");
    if (event) CloseHandle(event);
    release(fence); release(list); release(alloc); release(readback); release(table); release(out); release(in);
    release(pso); release(rs);
    *out_line = line;
    return result;
}

// The canary of `arch` on `device` with `queue`: kHit or kFail, and the line saying why.
Canary run_canary(ID3D12Device* device, ID3D12CommandQueue* queue, nr::arch::GpuArch arch, bool* out_stuck,
                  std::string* out_line) {
    bool stuck = false;
    Canary result = run_canary_once(device, queue, arch, /*force_plain=*/false, &stuck, out_line);
    if (result != Canary::kHit && !stuck && elf::rs_chain_enabled() &&
        SUCCEEDED(device->GetDeviceRemovedReason())) {
        log("[d3d12] canary: CreateComputePipelineState(ELF) path did not pass (%s); retrying CreateComputePipelineFromElf",
            out_line->c_str());
        elf::set_rs_chain_enabled(false);
        std::string plain_line;
        result = run_canary_once(device, queue, arch, /*force_plain=*/true, &stuck, &plain_line);
        if (result == Canary::kHit) *out_line = plain_line + " (plain ELF)";
        else *out_line = plain_line;
    }
    if (out_stuck) *out_stuck = stuck;
    return result;
}

DWORD WINAPI canary_thread(void* p) {
    CanaryJob job = *static_cast<CanaryJob*>(p);
    delete static_cast<CanaryJob*>(p);
    struct DiagScope {
        DiagScope() { nr::pe::set_diag_thread(GetCurrentThreadId()); }
        ~DiagScope() {
            nr::pe::set_diag_stage(nullptr);
            nr::pe::set_diag_thread(0);
        }
    } diag_scope;

    Canary result = Canary::kFail;
    std::string line;
    {
        CanaryCrashGuard guard(job.device, job.arch);
        if (guard.tripped) {
            log("[d3d12] canary skipped: 2 previous crashes/hangs on this driver/D3D12Core (delete %s to retry)",
                guard.run_path.c_str());
            line = "skipped after 2 previous canary/hook crashes or hangs on this driver/D3D12Core";
        } else {
            bool stuck = false;
            result = run_canary(job.device, job.queue, job.arch, &stuck, &line);
            guard.stuck = stuck;
            if (result == Canary::kHit) {
                nr::pe::set_diag_stage("canary: install_hooks");
                std::string hook_why;
                if (!nr::pe::d3d12_direct::install_hooks(job.device, nullptr, &hook_why) && !hook_why.empty())
                    log("[d3d12] %s", hook_why.c_str());
            }
        }
        nr::pe::set_diag_stage("canary: release_queue");
        job.queue->Release();
    }
    nr::pe::set_diag_stage("canary: finish");
    finish_canary(result, line);
    job.device->Release();
    return 0;
}

// The PCI vendor and device IDs of the adapter with `luid` as the kernel reports them (D3DKMT, gdi32): OptiScaler's
// DXGI spoofing rewrites GetDesc / GetDesc1 of every adapter (TargetVendorId auto = all), so an RDNA3 card reads as
// an NVIDIA one there and RDNA4's canary ran on it (an RX 7800 XT log, 11-08: 128 of 128 differ, passthrough off).
// They can be spoofed too (an RX 9070 log, 11-10: 10de:2684 here as well, OptiScaler with its AmdSpoofing plugin), so
// they are only the fallback behind AMD's driver (nr_gpu_arch.hpp identify). False when they cannot be had (the caller
// keeps what DXGI said).
bool kernel_ids(LUID luid, UINT* vendor, UINT* device_id) {
    HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
    if (!gdi) gdi = LoadLibraryW(L"gdi32.dll");
    if (!gdi) return false;
    // D3DKMT_OPENADAPTERFROMLUID, _DEVICE_IDS, _QUERY_DEVICE_IDS, _QUERYADAPTERINFO, _CLOSEADAPTER (d3dkmthk.h)
    struct OpenFromLuid { LUID AdapterLuid; UINT hAdapter; };
    struct DeviceIds { UINT VendorID, DeviceID, SubVendorID, SubSystemID, RevisionID, BusType; };
    struct QueryDeviceIds { UINT PhysicalAdapterIndex; DeviceIds Ids; };
    struct QueryInfo { UINT hAdapter; UINT Type; void* pPrivateDriverData; UINT PrivateDriverDataSize; };
    struct CloseAdapter { UINT hAdapter; };
    using Open = LONG(APIENTRY*)(OpenFromLuid*);
    using Query = LONG(APIENTRY*)(const QueryInfo*);
    using Close = LONG(APIENTRY*)(const CloseAdapter*);
    const auto open = reinterpret_cast<Open>(reinterpret_cast<void*>(GetProcAddress(gdi, "D3DKMTOpenAdapterFromLuid")));
    const auto query = reinterpret_cast<Query>(reinterpret_cast<void*>(GetProcAddress(gdi, "D3DKMTQueryAdapterInfo")));
    const auto close = reinterpret_cast<Close>(reinterpret_cast<void*>(GetProcAddress(gdi, "D3DKMTCloseAdapter")));
    if (!open || !query || !close) return false;
    OpenFromLuid o{luid, 0};
    if (open(&o) != 0) return false;
    QueryDeviceIds ids{};
    const QueryInfo q{o.hAdapter, 31u /* KMTQAITYPE_PHYSICALADAPTERDEVICEIDS */, &ids, UINT(sizeof ids)};
    const bool ok = query(&q) == 0 && ids.Ids.VendorID != 0;
    const CloseAdapter c{o.hAdapter};
    close(&c);
    if (ok) { *vendor = ids.Ids.VendorID; *device_id = ids.Ids.DeviceID; }
    return ok;
}

// The adapter behind `device`, its name and architecture (nr_gpu_arch.hpp identify: the machine AMD's driver compiles
// for, else the exact PCI IDs - the kernel's, which OptiScaler's DXGI spoofing cannot change, else DXGI's). OptiScaler
// may report the adapter as another vendor's (spoofed as NVIDIA); then the system's AMD adapter is named instead - the
// name is only shown, it decides nothing.
nr::arch::Identity adapter_arch(ID3D12Device* device, std::string* name) {
    UINT dxgi_vendor = 0, dxgi_device = 0;
    bool dxgi = false;
    IDXGIFactory4* fac = nullptr;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&fac))) && fac) {
        IDXGIAdapter1* ad = nullptr;
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(fac->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&ad))) && ad) {
            if (SUCCEEDED(ad->GetDesc1(&desc))) {
                dxgi = true;
                dxgi_vendor = desc.VendorId;
                dxgi_device = desc.DeviceId;
                if (desc.VendorId != 0x1002) {
                    for (UINT i = 0;; ++i) {
                        IDXGIAdapter1* a2 = nullptr;
                        if (fac->EnumAdapters1(i, &a2) != S_OK) break;
                        DXGI_ADAPTER_DESC1 d2{};
                        const bool amd = SUCCEEDED(a2->GetDesc1(&d2)) && d2.VendorId == 0x1002;
                        a2->Release();
                        if (amd) { desc = d2; break; }
                    }
                }
                *name = nr::u8::narrow(desc.Description);
            }
            ad->Release();
        }
        fac->Release();
    }
    UINT vendor = 0, device_id = 0;
    const bool kernel = kernel_ids(device->GetAdapterLuid(), &vendor, &device_id);
    const nr::arch::Identity id = kernel
        ? nr::arch::identify(device->GetAdapterLuid(), "the kernel reports them", vendor, device_id)
        : nr::arch::identify(device->GetAdapterLuid(), dxgi ? "DXGI reports them" : nullptr, dxgi_vendor, dxgi_device);
    log("[d3d12] the adapter is %s", nr::arch::describe(id).c_str());
    return id;
}

}  // namespace

const char* canary_name(Canary c) {
    switch (c) {
    case Canary::kHit: return "ok";
    case Canary::kFail: return "failed";
    case Canary::kRunning: return "running";
    default: return "not run";
    }
}

bool enabled() { return g_enabled; }
nr::arch::GpuArch arch() { return nr::arch::GpuArch(g_arch.load()); }
uint32_t gfx11_mach() { return g_gfx11_mach.load(); }
void set_gfx11_mach(uint32_t mach) { g_gfx11_mach = mach; }
Canary canary() { return Canary(g_canary.load()); }

void start() {
    g_ini = nr::u8::ini_file(nr::pe::module_folder());
    g_enabled = read_enabled(g_ini, kDefaultEnabled);
    log("[d3d12] D3D12 passthrough %s (dlssnr-amd.ini [%s] Enabled = %d)", g_enabled ? "on" : "off", kSection,
        g_enabled ? 1 : 0);
}

// An adapter AMD's driver could not be asked about yet (no architecture, no driver answer, none set by hand): asked
// again after this, not refused for the process (the bridge's own Vulkan device may load AMD's driver meanwhile).
std::atomic<uint64_t> g_ask_again_ms{0};
std::atomic<int> g_asked{0};
constexpr uint64_t kAskAgainMs = 10000;
constexpr int kAskTimes = 6;   // (then refused as before: a GPU nothing can identify is not asked about all game long)

void on_device(ID3D12Device* device) {
    device = nr::pe::split::unwrap_d3d12_object(device);
    if (!g_enabled || !device) return;
    if (g_canary_started.load()) return;
    if (const uint64_t at = g_ask_again_ms.load(); at && GetTickCount64() < at) return;
    std::string name;
    const nr::arch::Identity id = adapter_arch(device, &name);
    if (id.arch == nr::arch::GpuArch::unknown && !id.mach && nr::arch::manual() == nr::arch::GpuArch::unknown &&
        ++g_asked < kAskTimes) {
        static int told = 0;
        if (told++ < 3)
            log("[d3d12] the adapter could not be identified yet: asked again in %u s; until then the bridge serves",
                unsigned(kAskAgainMs / 1000));
        g_ask_again_ms = GetTickCount64() + kAskAgainMs;
        return;
    }
    if (!name.empty()) nr::pe::vkdevice::note_d3d12_gpu_name(name);
    { std::lock_guard<std::mutex> g(g_lock); g_adapter = name + " (" + nr::arch::name(id.arch) + ")"; }
    // The game's direct queue when this thread has handed it frames (as NR's Present layers find it); otherwise a
    // queue of ours on the game's device. Never a device of ours.
    ID3D12CommandQueue* queue = nr::pe::d3d12_direct::last_direct_queue();
    if (queue) {
        ID3D12Device* owner = nullptr;
        if (FAILED(queue->GetDevice(IID_PPV_ARGS(&owner))) || !owner) queue = nullptr;
        else {
            if (nr::pe::split::unwrap_d3d12_object(owner) != device) queue = nullptr;
            owner->Release();
        }
    }
    if (g_canary_started.exchange(true)) return;
    // Pin d3d12.dll once a live D3D12 device is seen so Streamline / late unloads cannot drop it under active hooks.
    HMODULE d3d12_pinned = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN, L"d3d12.dll", &d3d12_pinned);
    // The architecture decides the network and its canary; each has its own case, none is another's default.
    switch (id.arch) {
    case nr::arch::GpuArch::rdna4:
        break;
    case nr::arch::GpuArch::rdna3: {
        // RDNA3: the network runs as the bundle's RDNA3 records in gfx11 ELFs, for the machine the driver compiles for
        std::string why;
        if (!nr::binary::use_rdna3(&why)) {
            finish_canary(Canary::kFail, "RDNA3: " + why);
            return;
        }
        if (elf::is_gfx11_mach(id.mach)) set_gfx11_mach(id.mach);
        break;
    }
    case nr::arch::GpuArch::unknown: case nr::arch::GpuArch::rdna1: case nr::arch::GpuArch::rdna2:
        finish_canary(Canary::kFail, name + ": NR has no network for this GPU (" + nr::arch::describe(id) + ")");
        return;
    }
    // the architecture's canary on a thread of ours (run_canary)
    g_arch = int(id.arch);
    // From here NR's network choice is the passthrough's (nr_pe_session.cpp: what can run is not the Vulkan device's),
    // until the check says otherwise (finish_canary). Only here: a game that never evaluates on D3D12 (D3D11 - also
    // with OptiScaler's D3D11-with-D3D12 upscalers, whose D3D12 device is OptiScaler's own -, Vulkan) keeps the bridge's.
    nr::pe::set_d3d12_native(true, id.arch);
    g_canary = int(Canary::kRunning);
    if (queue) {
        queue->AddRef();
    } else {
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        const HRESULT hr = device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue));
        if (FAILED(hr) || !queue) { finish_canary(Canary::kFail, "CreateCommandQueue " + hr_text(hr)); return; }
        log("[d3d12] canary: on a queue of ours (the game's direct queue is not known on this thread)");
    }
    device->AddRef();
    auto* job = new CanaryJob{device, queue, id.arch};
    if (HANDLE t = CreateThread(nullptr, 0, &canary_thread, job, 0, nullptr)) {
        CloseHandle(t);
    } else {
        queue->Release();
        device->Release();
        delete job;
        finish_canary(Canary::kFail, "no thread");
    }
}

uint32_t set_enabled(bool on) {
    if (g_ini.empty()) return ERROR_FILE_NOT_FOUND;
    const DWORD e = write_enabled(g_ini, on);
    if (e) log("[d3d12] dlssnr-amd.ini [%s] Enabled = %d could not be written (error %lu)", kSection, on ? 1 : 0, e);
    else log("[d3d12] dlssnr-amd.ini [%s] Enabled = %d written (from the next launch)", kSection, on ? 1 : 0);
    return e;
}

std::wstring aco_folder() {
    return nr::u8::wide(std::string(nr::pe::module_folder()) + "\\dlssnr-amd\\aco");
}

Status status() {
    Status s;
    std::lock_guard<std::mutex> g(g_lock);
    s.enabled = g_enabled;
    s.adapter = g_adapter;
    s.canary = g_canary_line;
    s.backend = g_backend;
    s.network = g_network;
    s.runs = g_runs.load();
    s.fallbacks = g_fallbacks.load();
    s.waits = g_waits.load();
    return s;
}
bool backend_produced() { return g_produced.load(); }
void note_backend_produced(bool produced) { g_produced = produced; }
void note_bridge_fallback() { g_fallback_ms = GetTickCount64(); }
bool fell_back_recently() {
    const ULONGLONG t = g_fallback_ms.load();
    return g_enabled && t && GetTickCount64() - t < 2000;
}
void note_backend(const char* line, bool ran, bool waiting) {
    const char* msg = line ? line : "";
    (ran ? g_runs : waiting ? g_waits : g_fallbacks)++;
    if (!ran && !waiting) note_bridge_fallback();
    std::lock_guard<std::mutex> g(g_lock);
    if (g_backend != msg) g_backend = msg;
    const auto it = std::find(g_backend_logged.begin(), g_backend_logged.end(), msg);
    if (it != g_backend_logged.end()) {
        if (std::next(it) != g_backend_logged.end()) std::rotate(it, std::next(it), g_backend_logged.end());
        return;
    }
    if (g_backend_logged.size() >= kMaxBackendLogged) g_backend_logged.erase(g_backend_logged.begin());
    g_backend_logged.emplace_back(msg);
    log("[d3d12] backend: %s", msg);
}
void note_network(const char* name) {
    std::lock_guard<std::mutex> g(g_lock);
    g_network = name ? name : "";
}

}  // namespace nr::pe::d3d12_passthrough

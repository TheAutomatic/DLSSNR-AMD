// Frame reuse on the D3D12 passthrough (nr_frame_reuse_d3d12.hpp): windows/src/core/nr_frame_reuse.cpp's record() on
// the path the product takes (the cadence decided on the CPU, fast_speed 0; no GPU decision, no conditional rendering),
// its dispatches and copies in the same order with the same push blocks, the kernels the outer archive's frame_reuse/*
// (the frame-reuse/*.spv the Vulkan routes run). Where D3D12 differs:
//   - the images are typeless in the frame's format group (copies to and from the game's textures need one), viewed
//     UNORM; the filter's output in that group too (the Vulkan stage's RGBA8 + a blit into a BGRA8 frame: the same codes)
//   - a blit that converts (the RGBA16F answer into the frame's format) is frame_copy.spv's store (the GPU decision's
//     copy on Vulkan, "as a rebuilt frame stores it")
//   - the second side's mode 2 writes the merged side into an image of its own (on Vulkan into Side0 it reads, per
//     texel): a resource is not read and written at once on D3D12; mode 3 reads it from there - the same values
//   - no clear of the images when made: every read of one is behind a write or a valid flag (D3D12 zeroes committed
//     resources besides)
//   - the even frames (delay): the second part is a direct list of the stage's own the caller submits on the frame's
//     queue before the next Present's list (Vulkan: a secondary buffer the next recording runs first - the same GPU
//     order); the frame's output (the picture the previous second part left in `held`) is stored right after the frame's
//     colour was copied, before the split - every command of the first list is recorded before any of the second, so the
//     states tracked here follow the GPU's order; the balance times a frame from its previous second part's start (that
//     list's first command) to the end of its first part (Vulkan: the recording's start, the waiting part run first)
#include "nr_frame_reuse_d3d12.hpp"
#include "nr_frame_pair.hpp"
#include "nr_frame_reuse_policy.hpp"
#include "nr_d3d12_direct_state.hpp"
#include "nr_d3d12_il.hpp"
#include "nr_d3d12_outer_elf.hpp"
#include "nr_pe_log.hpp"
#include "nr_vram_ledger.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <initializer_list>
#include <map>
#include <optional>
#include <utility>
#include <vector>

namespace nr::pe::d3d12_passthrough::frame_reuse12 {
namespace {
template <class T> void release(T*& p) { if (p) { p->Release(); p = nullptr; } }

// The frame's format group: the typeless format of the stage's own frame images (copies with the game's textures)
DXGI_FORMAT group_of(DXGI_FORMAT view) {
    switch (view) {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UNORM: return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM: return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    // 16-bit UNORM stays typed: the stages handed these frames view a typeless 16-bit image as FLOAT
    case DXGI_FORMAT_R16G16B16A16_UNORM: return DXGI_FORMAT_R16G16B16A16_UNORM;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return DXGI_FORMAT_R16G16B16A16_TYPELESS;
    case DXGI_FORMAT_R11G11B10_FLOAT: return DXGI_FORMAT_R11G11B10_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_UNORM: return DXGI_FORMAT_R10G10B10A2_TYPELESS;
    // (unidirectional only - the Direct RenoDX stage's other formats: before / after the upscaler)
    case DXGI_FORMAT_R32G32B32A32_FLOAT: return DXGI_FORMAT_R32G32B32A32_TYPELESS;
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_UNORM: return DXGI_FORMAT_B8G8R8X8_TYPELESS;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}
// Bidirectional's formats (a Present's swap chain's)
bool two_sided_format(DXGI_FORMAT view) {
    return view != DXGI_FORMAT_R32G32B32A32_FLOAT && view != DXGI_FORMAT_B8G8R8X8_UNORM && view != DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
}
// a float frame (its values may lie outside [0, 1]: the shown frames keep them, scrgb or not - uni.comp flag 1)
bool float_frame(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R11G11B10_FLOAT: case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
        return true;
    default:
        return false;
    }
}
DXGI_FORMAT code_view(DXGI_FORMAT f) {
    if (f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) return DXGI_FORMAT_R8G8B8A8_UNORM;
    if (f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) return DXGI_FORMAT_B8G8R8A8_UNORM;
    if (f == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB) return DXGI_FORMAT_B8G8R8X8_UNORM;
    return f;
}
const char* kernel_suffix(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R16G16B16A16_UNORM: return "16u";
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return "16f";
    case DXGI_FORMAT_R11G11B10_FLOAT: return "11f";
    case DXGI_FORMAT_R32G32B32A32_FLOAT: return "32f";
    case DXGI_FORMAT_R10G10B10A2_UNORM: return "10";
    default: return "";
    }
}

// The push blocks (nr_frame_reuse.cpp's, the shaders' layouts)
struct GuidePush {
    uint32_t mgrid[2], dgrid[2], mbase[2], msize[2], dbase[2], dsize[2]; float scale[2]; uint32_t flags;
};
struct ComposePush {
    uint32_t size[2], grid[2], mode, current_motion, bank, age, valid, previous; float blend, stay_margin; uint32_t protection, inverted;
    uint32_t side; float merge_k; float stay_fixed; uint32_t rebuild_flags;
};
struct ContextPush { uint32_t size[2], mode, which, inverted; };
struct DisplayPush { uint32_t size[2], mbase[2], mgrid[2]; float mscale[2]; uint32_t dbase[2], dgrid[2], flags, pad[3]; };
static_assert(sizeof(GuidePush) == 60 && sizeof(ComposePush) == 72 && sizeof(DisplayPush) == 64 && sizeof(ContextPush) == 20);
}  // namespace

bool Stage::supports(DXGI_FORMAT view) { return group_of(view) != DXGI_FORMAT_UNKNOWN; }

struct Stage::Impl {
    nr::frame_pair::Sources pair_sources;
    Config cfg;
    ID3D12Device* device = nullptr;
    std::function<void(IUnknown*)> retire;
    ID3D12RootSignature* rs = nullptr;
    std::shared_ptr<d3d12_outer::OuterArchive> arch;
    d3d12_outer::OuterHeapPool pool;
    d3d12_outer::OuterKernel k_guides, k_compose, k_context, k_display, k_copy, k_encode, k_decode;
    // k_copy / k_encode / k_decode's push: the logical extent they write (frame_copy.comp / scrgb.comp)
    struct Sz { uint32_t v[2]; };
    nr::gpu::Ticket ticket;
    bool rs_bound = false;
    bool ok = true;
    uint64_t bytes = 0;

    // A texture of the stage's own: the state it is in (tracked here), its views.
    struct Tex {
        ID3D12Resource* res = nullptr;
        DXGI_FORMAT srv = DXGI_FORMAT_UNKNOWN, uav = DXGI_FORMAT_UNKNOWN;
        uint32_t w = 0, h = 0;
        D3D12_RESOURCE_STATES st = D3D12_RESOURCE_STATE_COMMON;
    };
    Tex native_input, native_answer;
    Tex current, anchor[2], edit[2], rendered, shown, motion[3], composed, depth, anchor_depth[2], exposure, anchor_exposure[2];
    Tex display_history[2], display_out, output_copy;
    // the two-sided rebuild: the kept frame's depth, the first side and its match, the merge of both by the second side
    // (side_merged: this file's, see the head), the rebuilt answer in the frame's format, the picture shown one recording later; the outline
    // context classes of the kept depth and of the anchors' depths and their tiles; the nearer surface near each pixel of
    // the kept frame (compose's mode 6, read by both sides' mode 2) and its depth at every pixel (mode 7: read by mode 6,
    // the sides and the fill)
    Tex pend_depth, side, side_match, side_merged, rebuilt8, bidi_held, context[3], context_tile, pick, depth_full;
    Frame pending_input{};
    bool bidi_pending = false, bidi_held_valid = false;
    uint32_t pend_slot = 0, pend_age = 1;
    bool display_valid = false;
    uint32_t display_bank = 0, display_prev = 0;
    uint64_t serial = 0;
    uint32_t phase = 0, latest = 0, age = 0, guide_count = 0, inverted = 0, current_gap = 1;
    bool valid = false, previous = false, reset_requested = false;
    uint64_t cpu_frames = 0, cpu_computed = 0;

    // The game's textures this record: the state each is in now (put back to the frame's at the end)
    std::map<ID3D12Resource*, D3D12_RESOURCE_STATES> game;

    // ---- the even frames (Config::delay) ----
    // A second part's list: its allocator, the recording's ticket (reused once it has run), whether it leaves a picture
    struct Tail {
        ID3D12CommandAllocator* alloc = nullptr;
        ID3D12GraphicsCommandList* list = nullptr;
        nr::gpu::Ticket ticket;
        bool picture = true;
        bool from_bidi = false;   // its picture is `bidi_held` itself (nothing after it in the part writes that image)
        bool broken = false;      // its Close failed: never Reset again (D3D12 gives that error back), never taken
    };
    std::vector<Tail> tails;
    ID3D12GraphicsCommandList* pending = nullptr;   // the last record's second part, closed, not taken yet
    bool held_from_tail = false;                    // the second part submitted before this record leaves a picture in `held`
    bool held_from_bidi = false, held_bidi = false; // ... in `bidi_held` instead (that part's flag; this record's)
    Tex held;
    ID3D12GraphicsCommandList* splitting = nullptr;   // inside Complete: where the network's second part goes
    nr::gpu::Ticket splitting_ticket;                 // ... and its recording
    // Config::pieces: this run's parts 2.. (the host's lists, in order, booked), where they begin (fractions of the steps),
    // and - once the network went in parts - the last one and its ticket (the stage goes on there)
    std::vector<ID3D12GraphicsCommandList*> pieces_l; std::vector<nr::gpu::Ticket> pieces_t; std::vector<float> pieces_cut;
    bool pieces_now = false;
    ID3D12GraphicsCommandList* pieces_last = nullptr; nr::gpu::Ticket pieces_last_ticket;
    // the parts of a network run whole now (none: false - whole in the list handed)
    bool begin_pieces() {
        pieces_l.clear(); pieces_t.clear(); pieces_cut.clear(); pieces_now = false;
        if (!cfg.pieces || !cfg.next_piece) return false;
        const uint32_t n = (std::min)(cfg.pieces(), Stage::kMaxPieces);
        for (uint32_t k = 1; k < n; ++k) {
            ID3D12GraphicsCommandList* const l = cfg.next_piece();
            if (!l) break;
            const nr::gpu::Ticket t = nr::pe::d3d12_direct::book(l);
            if (!t) break;   // (handed out, it stays empty: the host executes it as it is)
            pieces_l.push_back(l); pieces_t.push_back(t);
        }
        if (pieces_l.empty()) return false;
        const uint32_t m = uint32_t(pieces_l.size()) + 1u;
        for (uint32_t k = 1; k < m; ++k) pieces_cut.push_back(float(k) / float(m));
        pieces_now = true;
        return true;
    }
    std::function<void(ID3D12GraphicsCommandList*, bool)> tail_mark;   // the caller's timing of the second part
    float share = 0.5f;
    std::vector<float> balance_errors;
    uint32_t balance_moves = 0;
    // the balance's times: per frame its start (the previous second part's first command, else its own first) and the
    // end of its first part (kTimed slots; ticks per ms), read once the frame's first part has run
    static constexpr uint32_t kTimed = 16;
    ID3D12QueryHeap* qheap = nullptr;
    ID3D12Resource* qread = nullptr;
    const uint64_t* qmap = nullptr;
    double ticks_per_ms = 0.0;
    struct Timed { uint64_t serial = ~0ull; char kind = 0; nr::gpu::Ticket done; };   // 'C' computed, 'R' rebuilt
    std::array<Timed, kTimed> timed{};
    std::array<bool, kTimed> start_in_tail{};   // this slot's start was written by the second part before it


    std::vector<Tex*> images() {
        return {&native_input, &native_answer, &current, &anchor[0], &anchor[1], &edit[0], &edit[1], &rendered, &shown, &motion[0], &motion[1], &motion[2],
                &composed, &depth, &anchor_depth[0], &anchor_depth[1], &exposure, &anchor_exposure[0], &anchor_exposure[1],
                &display_history[0], &display_history[1], &display_out, &output_copy, &pend_depth, &side, &side_match,
                &side_merged, &rebuilt8, &bidi_held, &context[0], &context[1], &context[2], &context_tile, &pick, &depth_full};
    }
    ~Impl() {
        // (`pending` is one of `tails`, the caller takes it after every record: never left here) - parts of a network run
        // that began and will not run: every arena made afresh before its next run
        if (!uqueue.empty() || pending) nr::gpu::split_runs_abandoned.fetch_add(1, std::memory_order_acq_rel);
        auto gone = [&](IUnknown* r) { if (r) { if (retire) retire(r); else r->Release(); } };
        for (Tail& t : tails) { gone(t.list); gone(t.alloc); }
        gone(qheap);
        if (qread && qmap) qread->Unmap(0, nullptr);
        gone(qread);
        if (held.res) gone(held.res);
        for (Tex* t : images()) if (t->res) { if (retire) retire(t->res); else release(t->res); }
        for (Tex* t : uni_images()) if (t->res) { if (retire) retire(t->res); else release(t->res); }
        for (auto& k : k_uni) if (k.pso) { if (retire) retire(k.pso); else release(k.pso); }
        pool.reset();
        for (auto* k : {&k_guides, &k_compose, &k_context, &k_display, &k_copy, &k_encode, &k_decode})
            if (k->pso) { if (retire) retire(k->pso); else release(k->pso); }
        if (rs) { if (retire) retire(rs); else release(rs); }
    }

    bool make(Tex& t, uint32_t w, uint32_t h, DXGI_FORMAT res_format, DXGI_FORMAT view, std::string* why) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = w; rd.Height = h; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = res_format; rd.SampleDesc.Count = 1;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                   IID_PPV_ARGS(&t.res))) || !t.res) {
            *why = "frame reuse: an image could not be made (" + std::to_string(w) + "x" + std::to_string(h) + ", format " +
                   std::to_string(int(res_format)) + ")";
            return false;
        }
        t.srv = t.uav = view; t.w = w; t.h = h; t.st = D3D12_RESOURCE_STATE_COMMON;
        nr::vram::track_d3d12(device, t.res, nr::vram::kRenoDX);
        const D3D12_RESOURCE_ALLOCATION_INFO ai = device->GetResourceAllocationInfo(0, 1, &rd);
        bytes += ai.SizeInBytes;
        return true;
    }
    // unidirectional's working copy (the rules'): linear HDR PQ-coded in RGBA16F, else the frame's own format
    bool work_image(Tex& t, std::string* why) {
        const DXGI_FORMAT f = cfg.scrgb ? DXGI_FORMAT_R16G16B16A16_FLOAT : cfg.frame_format;
        return make(t, ucapw ? ucapw : cfg.width, ucaph ? ucaph : cfg.height, group_of(f), code_view(f), why);
    }
    bool frame_image(Tex& t, std::string* why) {
        return make(t, ucapw ? ucapw : cfg.width, ucaph ? ucaph : cfg.height, group_of(cfg.frame_format), code_view(cfg.frame_format), why);
    }
    // (a dynamic resolution) the frame's extent: unidirectional's this frame's, else the stage's
    uint32_t fw() const { return uni && ucw ? ucw : cfg.width; }
    uint32_t fh() const { return uni && uch ? uch : cfg.height; }

    bool build(std::string* why) {
        if (uni) return build_uni(why);
        const Config& c = cfg;
        if (!d3d12_outer::create_outer_root_signature(device, &rs, why)) return false;
        arch = d3d12_outer::shared_archive(why);
        if (!arch) return false;
        const std::string suffix = kernel_suffix(c.frame_format);
        if (!arch->build_kernel(device, "frame_reuse/guides", &k_guides, why, rs) ||
            !arch->build_kernel(device, c.frame_format==DXGI_FORMAT_R16G16B16A16_UNORM ? "frame_reuse/compose16u" : "frame_reuse/compose", &k_compose, why, rs) ||
            (c.two_sided && c.context && !arch->build_kernel(device, "frame_reuse/context", &k_context, why, rs)) ||
            (c.display_filter && !arch->build_kernel(device, "frame_reuse/display" + suffix, &k_display, why, rs)) ||
            !arch->build_kernel(device, "frame_reuse/frame_copy" + suffix, &k_copy, why, rs))
            return false;
        if (c.scrgb && (!arch->build_kernel(device, "frame_reuse/scrgb_encode", &k_encode, why, rs) ||
                        !arch->build_kernel(device, "frame_reuse/scrgb_decode", &k_decode, why, rs))) return false;
        if (!pool.init(device, 64, [](const nr::gpu::Ticket& t) { return nr::pe::d3d12_direct::completed(t); },
                       [this](IUnknown* r) { if (retire) retire(r); else r->Release(); }, why))
            return false;
        const uint32_t mw = c.motion_width, mh = c.motion_height, dw = c.depth_width, dh = c.depth_height;
        const DXGI_FORMAT f16 = DXGI_FORMAT_R16G16B16A16_FLOAT, rg32 = DXGI_FORMAT_R32G32_FLOAT, r32 = DXGI_FORMAT_R32_FLOAT;
        bool good;
        if (c.batch_only) {
            good=frame_image(current,why) && frame_image(anchor[0],why) && frame_image(bidi_held,why);
            for (auto& m:motion)good=good && make(m,mw,mh,rg32,rg32,why);
            good=good && make(depth,dw,dh,r32,r32,why) && make(pend_depth,dw,dh,r32,r32,why) &&
                 make(exposure,1,1,r32,r32,why) && make(anchor_exposure[1],1,1,r32,r32,why);
        } else {
            good = frame_image(current, why) && frame_image(rendered, why) && (c.frame_format==DXGI_FORMAT_R16G16B16A16_UNORM?frame_image(shown,why):make(shown,c.width,c.height,f16,f16,why));
            if (c.scrgb) good = good && frame_image(native_input, why) && frame_image(native_answer, why);
            for (Tex& x : anchor) good = good && frame_image(x, why);
            for (Tex& x : edit) good = good && make(x, c.width, c.height, f16, f16, why);
            for (Tex& x : motion) good = good && make(x, mw, mh, rg32, rg32, why);
            good = good && make(composed, mw, mh, rg32, rg32, why) && make(depth, dw, dh, r32, r32, why);
            for (Tex& x : anchor_depth) good = good && make(x, dw, dh, r32, r32, why);
            good = good && make(exposure, 1, 1, r32, r32, why);
            for (Tex& x : anchor_exposure) good = good && make(x, 1, 1, r32, r32, why);
            if (!c.display_filter && !c.delay) good = good && frame_image(output_copy, why);
            if (c.two_sided) {
                good = good && make(side, c.width, c.height, f16, f16, why) &&
                       make(side_match, c.width, c.height, DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R16_FLOAT, why);
                good = good && make(side_merged, c.width, c.height, f16, f16, why) && make(pend_depth, dw, dh, r32, r32, why) &&
                       frame_image(rebuilt8, why) && frame_image(bidi_held, why) &&
                       make(pick, c.width, c.height, DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8_UNORM, why) &&
                       make(depth_full, c.width, c.height, r32, r32, why);
                if (c.context) {
                    for (Tex& x : context) good = good && make(x, dw, dh, DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8_UNORM, why);
                    good = good && make(context_tile, (dw + 15) / 16, (dh + 15) / 16, r32, r32, why);
                }
            }
            if (c.display_filter) {
                for (Tex& x : display_history) good = good && make(x, c.width, c.height, f16, f16, why);
                if (!c.delay || c.pair_kernel) good = good && frame_image(display_out, why);   // (else: held / bidi_held)
            }
        }
        // (Bidirectional, unsplit as a group's scheduler: the rebuilt member's picture goes through `held` to the output now)
        if (good && !c.delay && c.batch_only) good = frame_image(held, why);
        if (good && c.delay && !c.pair_kernel) {
            if (!c.two_sided || !(c.split >= 0.f && c.split <= 1.f)) { *why = "frame reuse: even frames need the two-sided rebuild"; return false; }
            share = c.split;
            good = frame_image(held, why);
            D3D12_QUERY_HEAP_DESC qh{};
            qh.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
            qh.Count = 2 * kTimed;
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_READBACK;
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            rd.Width = 16 * kTimed; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
            rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            void* m = nullptr;
            ID3D12CommandQueue* q = nullptr;
            D3D12_COMMAND_QUEUE_DESC qd{};
            qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            UINT64 hz = 0;
            if (SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&q))) && q) { q->GetTimestampFrequency(&hz); q->Release(); }
            if (SUCCEEDED(device->CreateQueryHeap(&qh, IID_PPV_ARGS(&qheap))) &&
                SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                          IID_PPV_ARGS(&qread))) &&
                SUCCEEDED(qread->Map(0, nullptr, &m)) && m && hz) {
                qmap = static_cast<const uint64_t*>(m);
                ticks_per_ms = double(hz) / 1000.0;
            } else {
                nr::pe::log("[nr] frame reuse (D3D12): no timestamp queries - the network's split stays at %.2f", double(share));
            }
        }
        return good;
    }
    // A second part's list: one whose last recording has run, else a new one; opened (Reset) and booked.
    int begin_tail(std::string* why) {
        size_t i = 0;
        for (; i < tails.size(); ++i)
            if (!tails[i].broken && tails[i].list != pending && (!tails[i].ticket || nr::pe::d3d12_direct::completed(tails[i].ticket))) break;
        if (i == tails.size()) {
            Tail t;
            if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&t.alloc))) || !t.alloc ||
                FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, t.alloc, nullptr, IID_PPV_ARGS(&t.list))) ||
                !t.list) {
                if (t.alloc) t.alloc->Release();
                *why = "a command list for the second part could not be made";
                return -1;
            }
            tails.push_back(t);   // (made open)
        } else if (FAILED(tails[i].alloc->Reset()) || FAILED(tails[i].list->Reset(tails[i].alloc, nullptr))) {
            *why = "the second part's command list could not be reset";
            return -1;
        }
        // (made / Reset inside the frame's Scope, which the passthrough's hooks do not track: told so - else its last
        // recording's ticket came back for this one and its state stayed unknown to whatever records into it)
        nr::pe::d3d12_direct::own_list_opened(tails[i].list, tails[i].alloc);
        tails[i].ticket = nr::pe::d3d12_direct::book(tails[i].list);
        if (!tails[i].ticket) {
            tails[i].list->Close();
            *why = "the second part's command list is not tracked by the direct state";
            return -1;
        }
        tails[i].picture = true;
        tails[i].from_bidi = false;
        return int(i);
    }
    // The balance (nr_frame_reuse.cpp balance): a computed frame after a rebuilt one and before a rebuilt one - its slot
    // (the rebuilt frame's second part + its own first part) against the next (its second part + the rebuilt frame's
    // first part); the median of 9 such pairs moves the share.
    void balance() {
        if (serial < 6 || !qmap) return;
        const auto slot_ms = [&](uint64_t f, double* out) -> bool {
            const Timed& t = timed[f % kTimed];
            if (t.serial != f || !t.done || !nr::pe::d3d12_direct::completed(t.done)) return false;
            const uint64_t a = qmap[(f % kTimed) * 2], b = qmap[(f % kTimed) * 2 + 1];
            if (!a || b <= a) return false;
            *out = double(b - a) / ticks_per_ms;
            return true;
        };
        const auto rebuilt = [&](uint64_t f) { const Timed& t = timed[f % kTimed]; return t.serial == f && t.kind == 'R'; };
        const uint64_t a = serial - 4, b = serial - 3;
        if (timed[a % kTimed].serial != a || timed[a % kTimed].kind != 'C' || !rebuilt(a - 1) || !rebuilt(b)) return;
        double sa = 0, sb = 0;
        if (!slot_ms(a, &sa) || !slot_ms(b, &sb) || sa + sb <= 0) return;
        balance_errors.push_back(float((sa - sb) / (sa + sb)));
        if (balance_errors.size() < 9) return;
        std::sort(balance_errors.begin(), balance_errors.end());
        const float e = balance_errors[balance_errors.size() / 2];
        balance_errors.clear();
        share = std::clamp(share - 0.5f * e, 0.05f, 0.95f);
        ++balance_moves;
    }

    // ---- states and barriers ----------------------------------------------------------------------------------------
    void transition(ID3D12GraphicsCommandList* cmd, ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
        if (from == to) return;   // (a transition to the state a resource is in is an invalid call on D3D12)
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = r;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = from;
        b.Transition.StateAfter = to;
        cmd->ResourceBarrier(1, &b);
    }
    void to(ID3D12GraphicsCommandList* cmd, Tex& t, D3D12_RESOURCE_STATES s) { transition(cmd, t.res, t.st, s); t.st = s; }
    void to(ID3D12GraphicsCommandList* cmd, const Image& g, D3D12_RESOURCE_STATES s) {
        auto [it, fresh] = game.emplace(g.res, g.state);
        (void)fresh;
        transition(cmd, g.res, it->second, s);
        it->second = s;
    }
    void uav_barrier(ID3D12GraphicsCommandList* cmd) {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        cmd->ResourceBarrier(1, &b);
    }

    // ---- dispatches -------------------------------------------------------------------------------------------------
    // One binding of a dispatch: a texture of the stage's or the game's, read (SRV) or written (UAV). Only the images
    // the dispatch's mode reads or writes are bound and transitioned (the others' descriptors stay zero, never read).
    struct Use {
        uint32_t binding;
        Tex* tex;
        const Image* game;
        bool write;
    };
    static Use rd(uint32_t b, Tex& t) { return {b, &t, nullptr, false}; }
    static Use wr(uint32_t b, Tex& t) { return {b, &t, nullptr, true}; }
    static Use grd(uint32_t b, const Image& g) { return {b, nullptr, &g, false}; }
    void dispatch(ID3D12GraphicsCommandList* cmd, const d3d12_outer::OuterKernel& k, std::initializer_list<Use> uses,
                  const void* push, uint32_t push_bytes, uint32_t w, uint32_t h) {
        dispatch(cmd, k, uses.begin(), uses.size(), push, push_bytes, w, h, true);
    }
    // (`after`: the UAV barrier after it - without, the next dispatch may run beside it)
    void dispatch(ID3D12GraphicsCommandList* cmd, const d3d12_outer::OuterKernel& k, const Use* use_list, size_t use_count,
                  const void* push, uint32_t push_bytes, uint32_t w, uint32_t h, bool after) {
        if (!ok) return;
        if (!k.pso || !rs) { ok = false; nr::pe::log("[nr] frame reuse (D3D12): a kernel is missing"); return; }
        std::vector<d3d12_il::Bind> binds;
        for (size_t i = 0; i < use_count; ++i) {
            const Use& u = use_list[i];
            const D3D12_RESOURCE_STATES s = u.write ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            if (u.tex) { to(cmd, *u.tex, s); binds.push_back({u.binding, u.tex->res, u.write ? u.tex->uav : u.tex->srv, u.write}); }
            else if (u.game && u.game->res) { to(cmd, *u.game, s); binds.push_back({u.binding, u.game->res, u.game->view, u.write}); }
        }
        std::string err;
        const d3d12_outer::OuterSlot slot = pool.acquire(ticket, &err, k.desc_zero_bytes);
        if (!slot.cpu) {
            ok = false;
            nr::pe::log("[nr] frame reuse (D3D12): %s", err.empty() ? "no outer descriptor slot" : err.c_str());
            return;
        }
        d3d12_il::write_outer_binds(device, slot, k, binds.data(), binds.size());
        if (push_bytes) slot.write_push(push, push_bytes, &k);
        slot.dispatch(cmd, rs, k, (w + 15) / 16, (h + 15) / 16, 1u, !rs_bound);
        rs_bound = true;
        if (after) uav_barrier(cmd);   // (the Vulkan stage's memory barrier after every dispatch)
    }

    // ---- copies -----------------------------------------------------------------------------------------------------
    // `src` (w x h from its origin) into `dst`: the same format group
    void copy_region(ID3D12GraphicsCommandList* cmd, ID3D12Resource* src, ID3D12Resource* dst, uint32_t w, uint32_t h) {
        D3D12_TEXTURE_COPY_LOCATION s{}, d{};
        s.pResource = src; s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; s.SubresourceIndex = 0;
        d.pResource = dst; d.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; d.SubresourceIndex = 0;
        const D3D12_BOX box{0, 0, 0, w, h, 1};
        cmd->CopyTextureRegion(&d, 0, 0, 0, &s, &box);
    }
    void copy(ID3D12GraphicsCommandList* cmd, Tex& src, Tex& dst) {
        to(cmd, src, D3D12_RESOURCE_STATE_COPY_SOURCE);
        to(cmd, dst, D3D12_RESOURCE_STATE_COPY_DEST);
        copy_region(cmd, src.res, dst.res, dst.w, dst.h);
    }
    void copy(ID3D12GraphicsCommandList* cmd, const Image& src, Tex& dst) {   // the game's colour into one of ours
        to(cmd, src, D3D12_RESOURCE_STATE_COPY_SOURCE);
        to(cmd, dst, D3D12_RESOURCE_STATE_COPY_DEST);
        // (a frame inside an image made at a capacity: the frame's extent)
        copy_region(cmd, src.res, dst.res, src.width ? (std::min)(dst.w, src.width) : dst.w, src.height ? (std::min)(dst.h, src.height) : dst.h);
    }
    // `src` into the frame's output: a copy (a frame image), else frame_copy's store (the RGBA16F answer)
    void store_out(ID3D12GraphicsCommandList* cmd, Tex& src, const Image& out) {
        if (src.srv != code_view(out.view)) {
            // Only an unfiltered, undelayed frame can arrive in the compose
            // kernel's float format. Keep the computed answer alive for the
            // two-sided hold; the game's typed sRGB image is copy-only.
            store(cmd, src, output_copy);
            store_out(cmd, output_copy, out);
            return;
        }
        to(cmd, src, D3D12_RESOURCE_STATE_COPY_SOURCE);
        to(cmd, out, D3D12_RESOURCE_STATE_COPY_DEST);
        copy_region(cmd, src.res, out.res, fw(), fh());
    }
    // ... into one of ours
    void store(ID3D12GraphicsCommandList* cmd, Tex& src, Tex& dst) {
        if (src.srv == dst.srv) { copy(cmd, src, dst); return; }
        dispatch(cmd, k_copy, {rd(0, src), wr(1, dst)}, Sz{{uint32_t(fw()), uint32_t(fh())}}.v, 8, fw(), fh());
    }

    // ---- the steps (nr_frame_reuse.cpp's) ---------------------------------------------------------------------------
    void record_guides(ID3D12GraphicsCommandList* cmd, const Frame& fr) {
        const GuidePush p{{motion[0].w, motion[0].h}, {depth.w, depth.h}, {fr.motion_x, fr.motion_y}, {fr.motion_w, fr.motion_h},
                          {fr.depth_x, fr.depth_y}, {fr.depth_w, fr.depth_h}, {fr.motion_scale_x, fr.motion_scale_y},
                          (fr.depth.res ? 1u : 0u) | (fr.exposure.res ? 2u : 0u)};
        Tex& mv = motion[uni ? 0u : uint32_t(serial % 3)];
        dispatch(cmd, k_guides, {grd(0, fr.motion), grd(1, fr.depth), grd(2, fr.exposure), wr(3, mv), wr(4, depth), wr(5, exposure)},
                 &p, sizeof p, std::max(motion[0].w, depth.w), std::max(motion[0].h, depth.h));
    }
    ComposePush push(uint32_t mode, uint32_t bank, uint32_t a) const {
        return {{cfg.width, cfg.height}, {motion[0].w, motion[0].h}, mode, uint32_t(serial % 3), bank, a, valid ? 1u : 0u,
                previous ? 1u : 0u, .5f, 1.f / 255.f, cfg.protection, inverted, 0u, 0.f, cfg.stay_fixed / 255.f,
                ((cfg.context ? 2u : 1u) | ((cfg.scrgb || !cfg.context) ? 4u : 0u))};
    }
    // compose's mode 0 / 4 (the vectors composed: every motion bank read)
    void compose_field(ID3D12GraphicsCommandList* cmd, const ComposePush& p) {
        dispatch(cmd, k_compose, {rd(5, motion[0]), rd(6, motion[1]), rd(7, motion[2]), wr(12, composed)}, &p, sizeof p,
                 composed.w, composed.h);
    }
    // compose's mode 1: the completed answer's edit in its anchor's coordinates
    void compose_edit(ID3D12GraphicsCommandList* cmd, uint32_t bank) {
        const ComposePush p = push(1, bank, 0);
        dispatch(cmd, k_compose, {rd(bank ? 2 : 1, anchor[bank]), rd(8, rendered), wr(bank ? 11 : 10, edit[bank])}, &p, sizeof p,
                 cfg.width, cfg.height);
    }
    // compose's mode 2 from `bank` (side 0: into `shown`, the fill store into the other edit bank; side 1 / 2: the sides),
    // its depth `dep` (this frame's, or the kept frame's)
    void compose_rebuild(ID3D12GraphicsCommandList* cmd, const ComposePush& p, Tex& dep) {
        const uint32_t b = p.bank;
        const bool ctx = (p.rebuild_flags & 2u) && p.side != 0u;
        if (p.side == 0u) {
            dispatch(cmd, k_compose, {rd(0, current), rd(b ? 2 : 1, anchor[b]), rd(b ? 4 : 3, edit[b]), rd(5, motion[0]),
                                      rd(6, motion[1]), rd(7, motion[2]), rd(13, dep), rd(b ? 15 : 14, anchor_depth[b]),
                                      wr(9, shown), wr(b ? 10 : 11, edit[b ^ 1u])},
                     &p, sizeof p, cfg.width, cfg.height);
            return;
        }
        // side 1: (edit, trust) and its match term stored; side 2: merged with them into side_merged
        if (p.side == 1u && ctx)
            dispatch(cmd, k_compose, {rd(0, current), rd(b ? 2 : 1, anchor[b]), rd(b ? 4 : 3, edit[b]), rd(5, motion[0]),
                                      rd(6, motion[1]), rd(7, motion[2]), rd(13, dep), rd(b ? 15 : 14, anchor_depth[b]),
                                      rd(24, context[0]), rd(b ? 26 : 25, context[1u + b]), rd(28, pick), rd(30, depth_full),
                                      wr(16, side), wr(20, side_match)},
                     &p, sizeof p, cfg.width, cfg.height);
        else if (p.side == 1u)
            dispatch(cmd, k_compose, {rd(0, current), rd(b ? 2 : 1, anchor[b]), rd(b ? 4 : 3, edit[b]), rd(5, motion[0]),
                                      rd(6, motion[1]), rd(7, motion[2]), rd(13, dep), rd(b ? 15 : 14, anchor_depth[b]),
                                      rd(28, pick), rd(30, depth_full), wr(16, side), wr(20, side_match)},
                     &p, sizeof p, cfg.width, cfg.height);
        else if (ctx)
            dispatch(cmd, k_compose, {rd(0, current), rd(b ? 2 : 1, anchor[b]), rd(b ? 4 : 3, edit[b]), rd(5, motion[0]),
                                      rd(6, motion[1]), rd(7, motion[2]), rd(13, dep), rd(b ? 15 : 14, anchor_depth[b]),
                                      rd(24, context[0]), rd(b ? 26 : 25, context[1u + b]), rd(28, pick), rd(30, depth_full),
                                      rd(18, side), rd(22, side_match), wr(16, side_merged)},
                     &p, sizeof p, cfg.width, cfg.height);
        else
            dispatch(cmd, k_compose, {rd(0, current), rd(b ? 2 : 1, anchor[b]), rd(b ? 4 : 3, edit[b]), rd(5, motion[0]),
                                      rd(6, motion[1]), rd(7, motion[2]), rd(13, dep), rd(b ? 15 : 14, anchor_depth[b]),
                                      rd(28, pick), rd(30, depth_full), rd(18, side), rd(22, side_match), wr(16, side_merged)},
                     &p, sizeof p, cfg.width, cfg.height);
    }
    // compose's mode 3: the fill of the rebuilt frame's untrusted pixels (side 0: from the other edit bank; side 3: from
    // the merged side), weighed by depth `dep`
    void compose_fill(ID3D12GraphicsCommandList* cmd, const ComposePush& p, Tex& dep) {
        if (p.side == 3u && (p.rebuild_flags & 4u))
            dispatch(cmd, k_compose, {rd(0,current),rd(1,anchor[0]),rd(2,anchor[1]),rd(3,edit[0]),rd(4,edit[1]),
                                      rd(5,motion[0]),rd(6,motion[1]),rd(7,motion[2]),rd(13,dep),rd(18,side_merged),
                                      rd(30,depth_full),wr(9,shown)},
                     &p, sizeof p, cfg.width, cfg.height);
        else if (p.side == 3u)
            dispatch(cmd, k_compose, {rd(0, current), rd(13, dep), rd(18, side_merged), rd(30, depth_full), wr(9, shown)}, &p, sizeof p,
                     cfg.width, cfg.height);
        else
            dispatch(cmd, k_compose, {rd(0, current), rd(13, dep), rd(p.bank ^ 1u ? 4 : 3, edit[p.bank ^ 1u]), wr(9, shown)},
                     &p, sizeof p, cfg.width, cfg.height);
    }
    // the two-sided rebuild of the kept frame (current, pend_depth, vectors in motion[pend_slot]) from the answers in
    // banks `past` and `next` (this recording's) -> `shown` (nr_frame_reuse.cpp compose_two_sided; modes 7 and 6 before the sides)
    void compose_two_sided(ID3D12GraphicsCommandList* cmd, uint32_t past, uint32_t next) {
        const uint32_t now = uint32_t(serial % 3), free = (now + 1u) % 3u;
        if (pend_slot != (now + 2u) % 3u) { ok = false; nr::pe::log("[nr] frame reuse (D3D12): the kept frame is not the one before"); return; }
        ComposePush f = push(4, next, 1); f.current_motion = now; f.previous = pend_slot;
        compose_field(cmd, f);
        copy(cmd, composed, motion[free]);
        const ComposePush z = push(7, next, 0);   // the kept frame's depth at every pixel
        dispatch(cmd, k_compose, {rd(13, pend_depth), wr(29, depth_full)}, &z, sizeof z, cfg.width, cfg.height);
        const ComposePush n = push(6, next, 0);   // the nearer surfaces of the kept frame's pixels (both sides read them)
        dispatch(cmd, k_compose, {rd(30, depth_full), wr(27, pick)}, &n, sizeof n, cfg.width, cfg.height);
        ComposePush a = push(2, past, pend_age); a.current_motion = pend_slot; a.previous = 0; a.blend = 1; a.side = 1;
        compose_rebuild(cmd, a, pend_depth);
        ComposePush b = push(2, next, 1); b.current_motion = free; b.previous = now; b.blend = 1; b.side = 2;
        compose_rebuild(cmd, b, pend_depth);   // (the merge of both into side_merged)
        ComposePush fl = push(3, next, 0); fl.side = 3;
        compose_fill(cmd, fl, pend_depth);
    }
    // context.comp of the kept depth (which 0) or an anchor's depth (1 + its bank)
    void context_map(ID3D12GraphicsCommandList* cmd, uint32_t which) {
        if (!cfg.two_sided || !cfg.context) return;
        Tex& src = which == 0u ? pend_depth : anchor_depth[which - 1u];
        ContextPush c{{cfg.width, cfg.height}, 0, which, inverted};
        dispatch(cmd, k_context, {rd(which, src), wr(6, context_tile)}, &c, sizeof c, context[which].w, context[which].h);
        c.mode = 1;
        dispatch(cmd, k_context, {rd(which, src), rd(7, context_tile), wr(3u + which, context[which])}, &c, sizeof c,
                 context[which].w, context[which].h);
    }
    // display.comp into `out` (display_out, or a delayed stage's shown picture): input 0 / 1 the anchor banks, 2 `current`
    void filter_image(ID3D12GraphicsCommandList* cmd, uint32_t input, Tex& nr_answer, Tex& mot, Tex& dep, Tex& out) {
        Tex* inputs[3] = {&anchor[0], &anchor[1], &current};
        const DisplayPush p{{cfg.width, cfg.height}, {0, 0}, {motion[0].w, motion[0].h}, {1.f, 1.f}, {0, 0}, {depth.w, depth.h},
                            (display_valid ? 1u : 0u) | (inverted ? 4u : 0u), {0, 0, 0}};
        if (display_valid)
            dispatch(cmd, k_display, {rd(0, *inputs[input]), rd(1, nr_answer), rd(2, mot), rd(3, dep),
                                      rd(4, display_history[display_bank ^ 1u]), rd(5, *inputs[display_prev]),
                                      wr(6, display_history[display_bank]), wr(7, out)},
                     &p, sizeof p, cfg.width, cfg.height);
        else   // (no history yet: HistPrev and InputPrev are not read)
            dispatch(cmd, k_display, {rd(0, *inputs[input]), rd(1, nr_answer), rd(2, mot), rd(3, dep),
                                      wr(6, display_history[display_bank]), wr(7, out)},
                     &p, sizeof p, cfg.width, cfg.height);
        display_valid = true;
        display_bank ^= 1u;
        display_prev = input;
    }
    // The game's textures back in the states the frame gave them: `final` - the output's (colour and output one texture:
    // it leaves in the output's state), else as they came (before the Complete callback, which does not touch them)
    void restore_game(ID3D12GraphicsCommandList* cmd, const Frame& fr, bool final) {
        for (auto& [r, s] : game) {
            const Image* g = final && r == fr.output.res ? &fr.output : r == fr.colour.res ? &fr.colour
                           : r == fr.output.res ? &fr.output : r == fr.motion.res ? &fr.motion
                           : r == fr.depth.res ? &fr.depth : r == fr.exposure.res ? &fr.exposure : nullptr;
            if (g && s != g->state) { transition(cmd, r, s, g->state); s = g->state; }
        }
    }
    // this recording's output: the picture held from the recording before, else the game's frame
    void out_held(ID3D12GraphicsCommandList* cmd, const Frame& fr, bool native = false) {
        if (bidi_held_valid) { present_now(cmd, bidi_held, fr, native); return; }
        out_game(cmd, fr);
    }
    // Bidirectional, unsplit (two_sided, no delay): a picture into the output now - scRGB's working copy decoded first (as
    // delayed_output's); `native`: a group's, in the frame's own format already
    bool shown_now = false;   // (this record showed a picture one frame late)
    void present_now(ID3D12GraphicsCommandList* cmd, Tex& picture, const Frame& fr, bool native = false) {
        if (cfg.scrgb && !native) {
            dispatch(cmd, k_decode, {rd(0, picture), wr(1, shown)}, Sz{{uint32_t(cfg.width), uint32_t(cfg.height)}}.v, 8, cfg.width, cfg.height);
            store_out(cmd, shown, fr.output);
        } else store_out(cmd, picture, fr.output);
        shown_now = true;
    }
    void out_game(ID3D12GraphicsCommandList* cmd, const Frame& fr) {
        if (fr.output.res == fr.colour.res) return;
        to(cmd, fr.colour, D3D12_RESOURCE_STATE_COPY_SOURCE);
        to(cmd, fr.output, D3D12_RESOURCE_STATE_COPY_DEST);
        copy_region(cmd, fr.colour.res, fr.output.res, fw(), fh());
    }

    // A delayed stage: the frame's output - the picture the second part before left in `held`, else the game's frame
    // (Vulkan finish()), stored right after the frame's colour was copied: before any command of the second part
    void delayed_output(ID3D12GraphicsCommandList* cmd, const Frame& fr, bool held_valid,bool native=false) {
        pair_sources.show(held_valid, cfg.two_sided);
        Tex& picture = held_bidi ? bidi_held : held;
        if (held_valid && cfg.scrgb && !native) {
            dispatch(cmd, k_decode, {rd(0, picture), wr(1, shown)}, Sz{{uint32_t(cfg.width), uint32_t(cfg.height)}}.v, 8, cfg.width, cfg.height);
            store_out(cmd, shown, fr.output);
        } else if (held_valid) store_out(cmd, picture, fr.output);
        else out_game(cmd, fr);
    }
    // The shown picture: into the output (a delayed stage: into `held`, the next frame's output)
    void show_out(ID3D12GraphicsCommandList* cmd, Tex& src, const Frame& fr) {
        if (cfg.delay) store(cmd, src, held);
        else present_now(cmd, src, fr);
    }
    // ... no new picture: the one held from the computed frame before (none yet: the game's frame / a second part
    // without one); in_place: nothing after this in the part writes bidi_held - the output is stored from it (no copy)
    void show_held(ID3D12GraphicsCommandList* cmd, const Frame& fr, int tail_i, bool in_place = false) {
        if (!cfg.delay) { out_held(cmd, fr); return; }
        if (bidi_held_valid && in_place && tail_i >= 0) tails[size_t(tail_i)].from_bidi = true;
        else if (bidi_held_valid) copy(cmd, bidi_held, held);
        else if (tail_i >= 0) tails[size_t(tail_i)].picture = false;
    }

    Image as_image(ID3D12GraphicsCommandList* cmd,Tex& t,D3D12_RESOURCE_STATES desired) {
        to(cmd,t,desired);
        return {t.res,t.st,t.srv,t.w,t.h};
    }
    void copy_owned(ID3D12GraphicsCommandList* cmd,const Image& src,Tex& dst) {
        transition(cmd,src.res,src.state,D3D12_RESOURCE_STATE_COPY_SOURCE);
        to(cmd,dst,D3D12_RESOURCE_STATE_COPY_DEST);
        copy_region(cmd,src.res,dst.res,src.width?(std::min)(dst.w,src.width):dst.w,src.height?(std::min)(dst.h,src.height):dst.h);
        transition(cmd,src.res,D3D12_RESOURCE_STATE_COPY_SOURCE,src.state);
    }
    void input_colour(ID3D12GraphicsCommandList* cmd,const Image& source,Tex& work) {
        if (cfg.scrgb) {
            copy(cmd,source,native_input);
            dispatch(cmd,k_encode,{rd(0,native_input),wr(1,work)},Sz{{uint32_t(fw()), uint32_t(fh())}}.v, 8, fw(), fh());
        } else copy(cmd,source,work);
    }
    void write_native(ID3D12GraphicsCommandList* cmd,Tex& source,Tex& result) {
        if (cfg.scrgb) dispatch(cmd,k_decode,{rd(0,source),wr(1,result)},Sz{{uint32_t(fw()), uint32_t(fh())}}.v, 8, fw(), fh());
        else store(cmd,source,result);
    }
    uint32_t render_pair(ID3D12GraphicsCommandList*& cmd,Frame* odd,Frame& even,const PairNetwork& network) {
        ticket=nr::pe::d3d12_direct::book(cmd);rs_bound=false;ok=bool(ticket);game.clear();
        if(even.reset || reset_requested || !odd){valid=false;display_valid=false;reset_requested=false;}
        inverted=even.depth_inverted?1u:0u;
        if(odd) {
            record_guides(cmd,*odd);input_colour(cmd,odd->colour,current);copy(cmd,depth,pend_depth);context_map(cmd,0);
            pend_slot=uint32_t(serial++%3);pend_age=1;restore_game(cmd,*odd,true);game.clear();
        }
        const uint32_t past=latest,bank=valid?(past^1u):0u;
        record_guides(cmd,even);input_colour(cmd,even.colour,anchor[bank]);
        copy(cmd,depth,anchor_depth[bank]);context_map(cmd,bank+1); restore_game(cmd,even,true);game.clear();
        Frame f=even;
        constexpr auto read=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        constexpr auto write=D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        f.colour=as_image(cmd,cfg.scrgb?native_input:anchor[bank],read);
        f.output=as_image(cmd,cfg.scrgb?native_answer:rendered,write);
        Tex* mv=&motion[serial%3];
        if(odd && valid){compose_field(cmd,push(0,bank,2));mv=&composed;}
        f.motion=as_image(cmd,*mv,read);f.motion_x=f.motion_y=0;f.motion_w=mv->w;f.motion_h=mv->h;
        f.motion_scale_x=f.motion_scale_y=1.f;f.motion_composed=true;
        if(even.depth.res){f.depth=as_image(cmd,anchor_depth[bank],read);f.depth_x=f.depth_y=0;}
        const uint32_t calls=network(cmd,f);
        if(!ok || calls==nr::frame_pair::failed_calls){reset_requested=true;return nr::frame_pair::failed_calls;}
        ticket=nr::pe::d3d12_direct::book(cmd);rs_bound=false;uav_barrier(cmd);
        if(cfg.scrgb)dispatch(cmd,k_encode,{rd(0,native_answer),wr(1,rendered)},Sz{{uint32_t(cfg.width), uint32_t(cfg.height)}}.v, 8, cfg.width, cfg.height);
        compose_edit(cmd,bank);
        const bool had=valid;previous=valid;valid=true;latest=bank;
        if(odd && had) {
            compose_two_sided(cmd,past,bank);store(cmd,shown,rebuilt8);filter_image(cmd,2,rebuilt8,motion[pend_slot],pend_depth,display_out);
            write_native(cmd,display_out,rebuilt8);odd->colour=odd->output=as_image(cmd,rebuilt8,write);
        }
        filter_image(cmd,bank,rendered,motion[serial%3],depth,display_out);
        write_native(cmd,display_out,bidi_held);even.colour=even.output=as_image(cmd,bidi_held,write);
        ++serial;return calls;
    }

    // ---- unidirectional (Config::two_sided false): no picture delay (nr_frame_reuse.cpp's construct_uni / record_uni) --
    // The network of every N-th frame in N parts: the first in that frame's list, the others in lists of the stage's
    // own handed to the caller one per record (take_pending: the part due before the next frame's NR), the last storing
    // the answer's edit in its bank (3 banks). uni.comp's six programs (frame_reuse/uni_*).
    struct UniPush {
        uint32_t size[2],mgrid[2],dgrid[2],mode,inverted,a,b,c,d,flags,age_new,age_old,levels,g0[2],g1[2],s0,s1;
    };
    bool uni = false;
    uint32_t uN = 2;
    d3d12_outer::OuterKernel k_uni[10];   // uni.comp's groups: field .. quantiles, screen layer, joint fill, unsplit's display
    // (unsplit's display, Config::uni_filter) the shown edit's history (ping-pong: uhist_cur this frame's), the final picture
    Tex uhist[2], ushown2;
    bool uhist_valid = false;
    uint32_t uhist_cur = 0, ulast_age = 0;
    Tex uanchor[3], uedit[3], uadepth[3], uctx[3], uexpo[3], unative[3], uctxnow, ufield[6], unetuv, ucarry, uaux, uthr,
        ulev[7], unout;
    // the fields' chained validity (a slot each), the frame before's depth, this frame's splat (uni.comp modes 8 / 9) and
    // vectors; the screen layer (modes 10 / 11 / 12: the frame before's colour, the running value, the gradient, the rows'
    // maxima, this frame's 5 x 5 / 13 x 13) and each anchor's; the joint fill (mode 14)
    Tex ufieldv[6], udprev, usplat, umv, uprev, uraw, ugrad, utmp, uscreen, uscr[3], ujfill;
    Tex ulow;   // the structural low-pass (mode 10): rows [0, H) the frame's, [(1 + b) H, (2 + b) H) answer b's - the carry reads it
    bool uscreen_fresh = true;   // no frame before to compare with (the first frame, a restart)
    uint32_t ulevels = 7;
    // (a dynamic resolution) the images' capacity, this frame's / the frame before's / each bank's (its answer's frame) size,
    // this frame's top push-pull level (ulevels: the most made), the size unsplit's display history was made at
    uint32_t ucapw = 0, ucaph = 0, ucw = 0, uch = 0, upw = 0, uph = 0, ubw[3]{}, ubh[3]{}, ulv = 7, uhist_w = 0, uhist_h = 0;
    uint64_t uframe = 0;
    int64_t ubank_frame[3]{-1, -1, -1}, ulast_net = -1;
    bool ubank_ready[3]{};
    uint32_t uslot[3]{};
    struct UniPart { int tail; int completes; };
    std::vector<UniPart> uqueue;      // closed parts, in order (the front is handed out after each record)
    int uhanded = -1;                 // the bank the part handed out last completes (set ready at the next record)
    std::vector<ID3D12GraphicsCommandList*> urest;   // inside Complete: parts 3..N (Split::rest)
    // The parts balanced on the GPU's times (the Vulkan stage's ucuts / uni_balance): each frame's slot of the query heap
    // from the start of the part list run before it (stamped when that part was recorded: ustart_in_part) or of its own
    // list, to the end of its own list, per cycle and position; a restart drops what was open.
    std::vector<float> ucuts; std::vector<std::vector<float>> uerr;
    struct UTimed { uint64_t serial = ~0ull, frame = 0; uint32_t gen = 0; nr::gpu::Ticket done; };
    std::array<UTimed, kTimed> utimed{}; std::array<bool, kTimed> ustart_in_part{}; uint32_t ugen = 0;
    std::map<uint64_t, std::vector<double>> ucycle;
    void uni_balance() {
        if (!qmap) return;
        for (auto& t : utimed) {
            if (t.serial == ~0ull || t.serial + 2 > serial || !t.done || !nr::pe::d3d12_direct::completed(t.done)) continue;
            const uint64_t q = t.serial % kTimed, a = qmap[q * 2], b = qmap[q * 2 + 1];
            if (t.gen == ugen && a && b > a && t.frame >= uN) {   // (the first cycle after a restart: its network ran whole)
                auto& c = ucycle[t.frame / uN]; if (c.empty()) c.assign(uN, -1.0);
                c[t.frame % uN] = double(b - a) / ticks_per_ms;
            }
            t.serial = ~0ull;
        }
        for (auto it = ucycle.begin(); it != ucycle.end();) {
            const auto& c = it->second;
            if (std::any_of(c.begin(), c.end(), [](double v) { return v < 0; })) {
                if (it->first + 4 < uframe / uN) it = ucycle.erase(it); else ++it;
                continue;
            }
            for (uint32_t k = 0; k + 1 < uN; ++k) uerr[k].push_back(float((c[k] - c[k + 1]) / (std::max)(c[k] + c[k + 1], 1e-9)));
            it = ucycle.erase(it);
        }
        if (uerr.empty() || uerr[0].size() < 5) return;
        std::vector<float> nc = ucuts;
        for (uint32_t k = 0; k + 1 < uN; ++k) {   // a heavier frame before the cut: the cut earlier
            auto& e = uerr[k]; std::sort(e.begin(), e.end()); const float m = e[e.size() / 2]; e.clear();
            const float lo = k ? ucuts[k - 1] : 0.f, hi = k + 2 < uN ? ucuts[k + 1] : 1.f;
            nc[k] = ucuts[k] - 0.5f * m * (hi - lo);
        }
        for (uint32_t k = 0; k + 1 < uN; ++k) nc[k] = std::clamp(nc[k], (k ? nc[k - 1] : 0.f) + 0.02f, 1.f - 0.02f * float(uN - 1 - k));
        ucuts = nc; ++balance_moves;
    }
    std::vector<nr::gpu::Ticket> urest_tickets;
    static void level_size(uint32_t w, uint32_t h, uint32_t l, uint32_t* o) { for (uint32_t k = 0; k < l; ++k) { w = (w + 1) / 2; h = (h + 1) / 2; } o[0] = w; o[1] = h; }
    std::vector<Tex*> uni_images() {
        std::vector<Tex*> v{&uctxnow, &unetuv, &ucarry, &uaux, &uthr, &unout, &udprev, &usplat, &umv, &uprev, &uraw, &ugrad, &utmp,
                            &uscreen, &ujfill, &ulow, &uhist[0], &uhist[1], &ushown2};
        for (int b = 0; b < 3; ++b) for (Tex* t : {&uanchor[b], &uedit[b], &uadepth[b], &uctx[b], &uexpo[b], &unative[b], &uscr[b]}) v.push_back(t);
        for (Tex& t : ufield) v.push_back(&t);
        for (Tex& t : ufieldv) v.push_back(&t);
        for (Tex& t : ulev) v.push_back(&t);
        return v;
    }
    bool build_uni(std::string* why) {
        const Config& c = cfg;
        if (!d3d12_outer::create_outer_root_signature(device, &rs, why)) return false;
        arch = d3d12_outer::shared_archive(why);
        if (!arch) return false;
        static const char* const group[9] = {"frame_reuse/uni_field", "frame_reuse/uni_context", "frame_reuse/uni_edit",
                                             "frame_reuse/uni_carry", "frame_reuse/uni_fill", "frame_reuse/uni_shown",
                                             "frame_reuse/uni_quant", "frame_reuse/uni_screen", "frame_reuse/uni_join"};
        for (uint32_t g = 0; g < 9; ++g)
            if (!arch->build_kernel(device, g == 5 && c.frame_format == DXGI_FORMAT_R16G16B16A16_UNORM ? "frame_reuse/uni_shown16u" : group[g],
                                    &k_uni[g], why, rs)) return false;
        if (c.uni_filter && !arch->build_kernel(device, c.frame_format == DXGI_FORMAT_R16G16B16A16_UNORM ? "frame_reuse/uni_display16u"
                                                                                                        : "frame_reuse/uni_display",
                                                &k_uni[9], why, rs)) return false;
        if (!arch->build_kernel(device, "frame_reuse/guides", &k_guides, why, rs) ||
            !arch->build_kernel(device, std::string("frame_reuse/frame_copy") + kernel_suffix(c.frame_format), &k_copy, why, rs)) return false;
        if (c.scrgb && (!arch->build_kernel(device, "frame_reuse/scrgb_encode", &k_encode, why, rs) ||
                        !arch->build_kernel(device, "frame_reuse/scrgb_decode", &k_decode, why, rs))) return false;
        if (!pool.init(device, 64, [](const nr::gpu::Ticket& t) { return nr::pe::d3d12_direct::completed(t); },
                       [this](IUnknown* r) { if (retire) retire(r); else r->Release(); }, why))
            return false;
        // (made at the capacity: a dynamic resolution's frames recorded inside it)
        const uint32_t W = (std::max)(c.cap_width, c.width), H = (std::max)(c.cap_height, c.height), mw = c.motion_width,
                       mh = c.motion_height, dw = c.depth_width, dh = c.depth_height;
        ucapw = W; ucaph = H; ucw = upw = c.width; uch = uph = c.height;
        for (uint32_t b = 0; b < 3; ++b) { ubw[b] = c.width; ubh[b] = c.height; }
        const DXGI_FORMAT f16 = DXGI_FORMAT_R16G16B16A16_FLOAT, rg32 = DXGI_FORMAT_R32G32_FLOAT, r32 = DXGI_FORMAT_R32_FLOAT,
                          r8 = DXGI_FORMAT_R8_UNORM, rg16 = DXGI_FORMAT_R16G16_FLOAT, f32 = DXGI_FORMAT_R32G32B32A32_FLOAT;
        bool good = work_image(current, why) && work_image(rendered, why) && frame_image(output_copy, why) &&
                    (c.frame_format == DXGI_FORMAT_R16G16B16A16_UNORM ? frame_image(shown, why) : make(shown, W, H, f16, f16, why));
        // (scrgb: the network on the frame's own format, the decoded picture RGBA16F, into the frame's by frame_copy<suffix>)
        if (c.scrgb) good = good && frame_image(native_input, why) && frame_image(native_answer, why) && work_image(unout, why);
        for (Tex& m : motion) good = good && make(m, mw, mh, rg32, rg32, why);
        good = good && make(depth, dw, dh, r32, r32, why) && make(exposure, 1, 1, r32, r32, why);
        for (int b = 0; b < 3; ++b) {
            good = good && work_image(uanchor[b], why) && make(uedit[b], W, H, f16, f16, why) && make(uadepth[b], dw, dh, r32, r32, why) &&
                   make(uctx[b], dw, dh, r8, r8, why) && make(uexpo[b], 1, 1, r32, r32, why);
            if (c.scrgb) good = good && frame_image(unative[b], why);
        }
        good = good && make(uctxnow, dw, dh, r8, r8, why);
        for (Tex& f : ufield) good = good && make(f, mw, mh, rg32, rg32, why);
        good = good && make(unetuv, mw, mh, rg32, rg32, why) && make(ucarry, W, H, f16, f16, why) && make(uaux, W, H, rg16, rg16, why) &&
               make(uthr, 16, 1, r32, r32, why);   // (0..11 the fill's limits)
        {
            const DXGI_FORMAT u32 = DXGI_FORMAT_R32_UINT, r16 = DXGI_FORMAT_R16_FLOAT, rg8 = DXGI_FORMAT_R8G8_UNORM;
            for (Tex& v : ufieldv) good = good && make(v, mw, mh, r8, r8, why);
            good = good && make(udprev, dw, dh, r32, r32, why) && make(usplat, mw, mh, u32, u32, why) && make(umv, mw, mh, rg32, rg32, why) &&
                   work_image(uprev, why) && make(uraw, W, H, rg16, rg16, why) && make(ugrad, W, H, r16, r16, why) &&
                   make(utmp, W, H, rg16, rg16, why) && make(uscreen, W, H, rg8, rg8, why) && make(ujfill, W, H, f16, f16, why);
            for (Tex& x : uscr) good = good && make(x, W, H, rg8, rg8, why);
            const DXGI_FORMAT rgba8 = DXGI_FORMAT_R8G8B8A8_UNORM;
            good = good && make(ulow, W, 4u * H, rgba8, rgba8, why);
            if (c.uni_filter) {   // (unsplit's display)
                for (Tex& x : uhist) good = good && make(x, W, H, f16, f16, why);
                good = good && (c.frame_format == DXGI_FORMAT_R16G16B16A16_UNORM ? frame_image(ushown2, why) : make(ushown2, W, H, f16, f16, why));
            }
        }
        ulevels = W > 2000 ? 8u : 7u; ulv = c.width > 2000 ? 8u : 7u;
        for (uint32_t l = 2; l <= 8; ++l) {
            uint32_t s[2]; level_size(W, H, l, s);
            good = good && (l <= ulevels ? make(ulev[l - 2], s[0], s[1] * 12u, f16, f16, why) : make(ulev[l - 2], 1, 1, f16, f16, why));
        }
        return good;
    }
    UniPush upush(uint32_t mode) const {
        UniPush p{}; p.size[0] = ucw; p.size[1] = uch; p.mgrid[0] = motion[0].w; p.mgrid[1] = motion[0].h;
        p.dgrid[0] = depth.w; p.dgrid[1] = depth.h; p.mode = mode; p.inverted = inverted; p.levels = ulv;
        const auto pk = [&](uint32_t w, uint32_t h) { return w == ucw && h == uch ? 0u : w | (h << 16); };   // (0: this frame's size)
        p.g0[0] = pk(upw, uph); p.g0[1] = pk(ucapw, ucaph); p.g1[0] = pk(ubw[0], ubh[0]); p.g1[1] = pk(ubw[1], ubh[1]);
        p.s0 = pk(ubw[2], ubh[2]);
        return p;
    }
    void udisp(ID3D12GraphicsCommandList* cmd, const UniPush& p, std::initializer_list<Use> uses, uint32_t w, uint32_t h,
               bool after = true) {
        const uint32_t g = p.mode <= 3u ? p.mode : p.mode == 13u ? 5u : p.mode == 15u ? 9u : p.mode == 4u ? 6u : p.mode == 8u || p.mode == 9u ? 0u :
                           p.mode >= 10u && p.mode <= 12u ? 7u : p.mode == 14u ? 8u : 4u;
        dispatch(cmd, k_uni[g], uses.begin(), uses.size(), &p, sizeof p, w, h, after);
    }
    void uni_restart() {
        ++ugen; ucycle.clear(); ustart_in_part.fill(false); uscreen_fresh = true; uhist_valid = false;
        for (auto& f : ubank_frame) f = -1;
        for (auto& r : ubank_ready) r = false;
        for (auto& s : uslot) s = 0;
        uframe = 0; ulast_net = -1; uhanded = -1;
    }
    int uni_newest() const {   // the newest finished answer's bank (none: -1)
        int bn = -1;
        for (int b = 0; b < 3; ++b) if (ubank_ready[b] && ubank_frame[b] >= 0 && (bn < 0 || ubank_frame[b] > ubank_frame[bn])) bn = b;
        return bn;
    }
    // the frame's picture (the fields, this frame's context and the quantiles are made before)
    bool uni_rebuild(ID3D12GraphicsCommandList* cmd, bool context_on) {
        const int bn = uni_newest(); int bo = -1;
        if (bn < 0) return false;
        for (int b = 0; b < 3; ++b) if (ubank_ready[b] && ubank_frame[b] == ubank_frame[bn] - int64_t(uN)) bo = b;
        const uint32_t W = ucw, H = uch;
        auto p = upush(3); p.a = uint32_t(bn); p.b = uint32_t(bn) * 2u + uslot[bn];
        p.age_new = uint32_t(int64_t(uframe) - ubank_frame[bn]);
        ulast_age = p.age_new;   // (unsplit's display: the newest answer's age this frame)
        const int o = bo >= 0 ? bo : bn;
        if (bo >= 0) { p.c = uint32_t(bo); p.d = uint32_t(bo) * 2u + uslot[bo]; p.age_old = uint32_t(int64_t(uframe) - ubank_frame[bo]); p.flags |= 1u; }
        const uint32_t od = bo >= 0 ? p.d : p.b;
        if (context_on) p.flags |= 2u;
        // the carry; in the same pass level 2 of the fill's push-pull
        udisp(cmd, p, {rd(0, current), rd(12, depth), rd(1u + bn, uanchor[bn]), rd(4u + bn, uedit[bn]), rd(13u + bn, uadepth[bn]),
                       wr(17u + bn, uctx[bn]), wr(20u + p.b, ufield[p.b]), rd(1u + o, uanchor[o]), rd(4u + o, uedit[o]),
                       rd(13u + o, uadepth[o]), wr(17u + o, uctx[o]), wr(20u + od, ufield[od]),
                       wr(16, uctxnow), wr(27, ucarry), wr(28, uaux), wr(29, uthr), wr(30, ulev[0]),
                       wr(41u + p.b, ufieldv[p.b]), wr(41u + od, ufieldv[od]), rd(52, uscreen), rd(53u + bn, uscr[bn]),
                       rd(53u + o, uscr[o]), wr(60, ulow)}, W, H);
        for (uint32_t l = 2; l < ulv; ++l) { uint32_t s[2]; level_size(W, H, l + 1, s); auto q = upush(6); q.a = l;
            udisp(cmd, q, {wr(30 + l - 2, ulev[l - 2]), wr(30 + l - 1, ulev[l - 1])}, s[0], s[1]); }
        for (uint32_t l = ulv; l >= 2; --l) { uint32_t s[2]; level_size(W, H, l, s); auto q = upush(7); q.a = l;
            if (l == ulv) udisp(cmd, q, {wr(30 + l - 2, ulev[l - 2])}, s[0], s[1]);
            else udisp(cmd, q, {wr(30 + l - 2, ulev[l - 2]), wr(30 + l - 1, ulev[l - 1])}, s[0], s[1]); }
        { auto q = upush(14); udisp(cmd, q, {rd(0, current), rd(57, ucarry), rd(58, uaux), wr(59, ujfill)}, W, H); }   // the joint fill
        { auto q = upush(13); if (cfg.scrgb || float_frame(cfg.frame_format)) q.flags |= 1u; udisp(cmd, q, {rd(0, current), wr(27, ucarry), wr(28, uaux), wr(29, uthr), wr(30, ulev[0]), wr(37, shown),
                                             wr(59, ujfill)}, W, H); }
        return true;
    }
    // the network of frame f (input bank nb): split into the N parts (the first in `cmd`, the others handed out one per
    // record; the last stores the answer's edit) or, `split` false, whole in `cmd` (its answer ready now, shown this frame)
    void uni_network(ID3D12GraphicsCommandList* cmd, const Frame& fr, const Complete& complete, uint64_t f, uint32_t nb,
                     bool context_on, bool split, Result& result) {
        const Config& c = cfg;
        ID3D12GraphicsCommandList* const head = cmd;
        copy(cmd, depth, uadepth[nb]);
        if (context_on) { auto p = upush(1); p.a = 1u + nb; p.b = 1u + nb; udisp(cmd, p, {rd(13u + nb, uadepth[nb]), wr(17u + nb, uctx[nb])}, depth.w, depth.h); }
        if (fr.exposure.res) copy(cmd, exposure, uexpo[nb]);
        ubank_frame[nb] = int64_t(f); ubank_ready[nb] = false; uslot[nb] = 0;
        std::vector<int> parts;
        for (uint32_t k = 1; split && k < uN; ++k) {
            std::string why;
            const int t = begin_tail(&why);
            if (t < 0) { nr::pe::log("[nr] frame reuse (D3D12): %s - the frame's network is not recorded", why.c_str()); ok = false; break; }
            parts.push_back(t);
            if (qmap) {   // (part k + 1 runs before the frame k after this one: that frame's start)
                const uint32_t qn = uint32_t((serial + k) % kTimed);
                tails[size_t(t)].list->EndQuery(qheap, D3D12_QUERY_TYPE_TIMESTAMP, qn * 2); ustart_in_part[qn] = true;
            }
        }
        if (ok) {
            const bool gapped = ulast_net >= 0 && ulast_net + int64_t(uN) == int64_t(f);
            Tex& input = c.scrgb ? unative[nb] : uanchor[nb];
            Tex& answer = c.scrgb ? native_answer : rendered;
            Frame nf = fr;
            to(cmd, input, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            to(cmd, answer, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            nf.colour = {input.res, input.st, input.srv, ucw, uch};   // (a dynamic resolution: the frame inside the capacity)
            nf.output = {answer.res, answer.st, answer.uav, ucw, uch};
            nf.reset = fr.reset;
            Tex& nm = gapped ? unetuv : motion[0];
            current_gap = gapped ? uN : 1u;
            to(cmd, nm, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            nf.motion = {nm.res, nm.st, nm.srv, nm.w, nm.h};
            nf.motion_x = nf.motion_y = 0; nf.motion_w = nm.w; nf.motion_h = nm.h;
            nf.motion_scale_x = nf.motion_scale_y = 1.f; nf.motion_composed = true;
            if (fr.depth.res) {
                to(cmd, uadepth[nb], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                nf.depth = {uadepth[nb].res, uadepth[nb].st, uadepth[nb].srv, uadepth[nb].w, uadepth[nb].h};
                nf.depth_x = nf.depth_y = 0; nf.depth_w = uadepth[nb].w; nf.depth_h = uadepth[nb].h;
            }
            if (fr.exposure.res) {
                to(cmd, uexpo[nb], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                nf.exposure = {uexpo[nb].res, uexpo[nb].st, uexpo[nb].srv, 1, 1};
            }
            restore_game(cmd, fr, false);
            const bool pieced = !split && begin_pieces();   // (whole: Config::pieces - in parts executed one after another)
            if (split) { splitting = tails[size_t(parts[0])].list; splitting_ticket = tails[size_t(parts[0])].ticket; }
            else if (pieced) { splitting = pieces_l[0]; splitting_ticket = pieces_t[0]; }
            urest.clear(); urest_tickets.clear();
            for (size_t k = 1; k < parts.size(); ++k) { urest.push_back(tails[size_t(parts[k])].list); urest_tickets.push_back(tails[size_t(parts[k])].ticket); }
            result.network_calls = complete(cmd, nf);
            ok = ok && result.network_calls != nr::frame_pair::failed_calls;
            splitting = nullptr; splitting_ticket = {}; urest.clear(); urest_tickets.clear(); pieces_now = false;
            // (in parts: the rest of the frame in the last one - its ticket for what is recorded there; the caller goes on there)
            std::optional<nr::pe::d3d12_direct::Scope> piece_scope;
            if (pieced) {
                uav_barrier(cmd);
                cmd = pieces_l.back(); ticket = pieces_t.back(); rs_bound = false; piece_scope.emplace(cmd);
                pieces_last = cmd; pieces_last_ticket = ticket;
            }
            // the rest of the frame's work in the last part (whole: here, shown this frame): the answer's edit into its bank
            if (!split) {
                rs_bound = false; uav_barrier(cmd);
                if (c.scrgb) dispatch(cmd, k_encode, {rd(0, answer), wr(1, rendered)}, Sz{{uint32_t(ucw), uint32_t(uch)}}.v, 8, ucw, uch);
                auto p = upush(2); p.a = nb;
                udisp(cmd, p, {rd(1u + nb, uanchor[nb]), rd(10, rendered), wr(7u + nb, uedit[nb])}, ucw, uch);
                ubank_ready[nb] = ok;
            } else {
            Tail& last = tails[size_t(parts.back())];
                nr::pe::d3d12_direct::Scope tail_scope(last.list);
                ticket = last.ticket; rs_bound = false; uav_barrier(last.list);
                if (c.scrgb) dispatch(last.list, k_encode, {rd(0, answer), wr(1, rendered)}, Sz{{uint32_t(ucw), uint32_t(uch)}}.v, 8, ucw, uch);
                auto p = upush(2); p.a = nb;
                udisp(last.list, p, {rd(1u + nb, uanchor[nb]), rd(10, rendered), wr(7u + nb, uedit[nb])}, ucw, uch);
                ticket = nr::pe::d3d12_direct::book(head); rs_bound = false;
            }
            result.completed = ok;
        }
        for (size_t k = 0; k < parts.size(); ++k) {
            Tail& t = tails[size_t(parts[k])];
            if (FAILED(t.list->Close())) { ok = false; t.broken = true; nr::pe::log("[nr] frame reuse (D3D12): a network part's list could not be closed"); continue; }
            uqueue.push_back({parts[k], k + 1 == parts.size() && ok ? int(nb) : -1});
        }
        ulast_net = int64_t(f);
        if (!ok) { result.completed = false; result.network_calls = 0; reset_requested = true; }
    }
    Result record_uni(ID3D12GraphicsCommandList* cmd, const Frame& fr, const Complete& complete) {
        Result result;
        const Config& c = cfg;
        if (!cmd || !complete || !fr.colour.res || !fr.output.res || fr.colour.view != c.frame_format ||
            code_view(fr.output.view) != code_view(c.frame_format) || !fr.motion.res || fr.motion_w > c.motion_width ||
            fr.motion_h > c.motion_height || (fr.depth.res && (fr.depth_w > c.depth_width || fr.depth_h > c.depth_height)) ||
            !fr.colour.width || !fr.colour.height || fr.colour.width > ucapw || fr.colour.height > ucaph ||
            fr.output.width != fr.colour.width || fr.output.height != fr.colour.height) {
            nr::pe::log("[nr] frame reuse (D3D12): the frame does not match the stage (extent, format or guides)");
            return result;
        }
        // (a dynamic resolution) this frame's size; the frame before's is the one `current` still holds
        upw = ucw; uph = uch; ucw = fr.colour.width; uch = fr.colour.height; ulv = (std::min)(ulevels, ucw > 2000 ? 8u : 7u);
        ID3D12GraphicsCommandList* head = cmd;   // (a network in parts: its last part once it ran - go_piece)
        ticket = nr::pe::d3d12_direct::book(cmd);
        if (!ticket) return result;
        nr::pe::d3d12_direct::Scope scope(cmd);
        ok = true; rs_bound = false; game.clear();
        if (uhanded >= 0) { ubank_ready[uhanded] = true; uhanded = -1; }   // (the part handed out last ran before this list)
        if (fr.reset || reset_requested) {   // (parts not handed out go: their run is left unfinished - arenas afresh)
            if (!uqueue.empty()) nr::gpu::split_runs_abandoned.fetch_add(1, std::memory_order_acq_rel);
            uqueue.clear(); uni_restart(); reset_requested = false;
        }
        uni_balance();
        const uint32_t tq = uint32_t(serial % kTimed);   // (this frame's time: from the part list run before it, else here)
        utimed[tq] = UTimed{serial, uframe, ugen, {}};
        if (qmap && !ustart_in_part[tq]) head->EndQuery(qheap, D3D12_QUERY_TYPE_TIMESTAMP, tq * 2);
        ustart_in_part[tq] = false;
        inverted = fr.depth_inverted ? 1u : 0u;
        copy(cmd, depth, udprev);     // (the frame before's depth, for the fields' validity; uni.comp mode 0)
        record_guides(cmd, fr);
        copy(cmd, current, uprev);    // (the frame before's colour, for the screen layer; mode 10)
        const uint64_t f = uframe;
        const bool net = f % uN == 0;
        const uint32_t nb = uint32_t((f / uN) % 3u);
        // scrgb: the game's colour encoded where it is (no copy of it) when its view is the frame's; a network frame copies it
        // into its bank's native input straight
        const bool read_in_place = c.scrgb && fr.colour.view == code_view(c.frame_format);
        if (read_in_place) {
            dispatch(cmd, k_encode, {grd(0, fr.colour), wr(1, current)}, Sz{{uint32_t(ucw), uint32_t(uch)}}.v, 8, ucw, uch);
            if (net) copy(cmd, fr.colour, unative[nb]);
        } else input_colour(cmd, fr.colour, current);
        const bool context_on = c.context && fr.depth.res;
        if (net) { copy(cmd, current, uanchor[nb]); if (c.scrgb && !read_in_place) copy(cmd, native_input, unative[nb]);
                   ubw[nb] = ucw; ubh[nb] = uch; }
        // A network frame with no finished answer to show (the first frame, after the game's reset or a restart): its
        // network runs whole now, before the picture, and the picture shows its answer - NR never drops out (the scene
        // before is gone: nothing of it is carried). The cost of the whole network falls on that frame.
        const bool whole = net && uni_newest() < 0;
        // (a network in parts - Config::pieces: the frame's rest in its last part, booked and scoped there)
        std::optional<nr::pe::d3d12_direct::Scope> piece_scope;
        const auto go_piece = [&] {
            if (!pieces_last) return;
            cmd = head = pieces_last; ticket = pieces_last_ticket; rs_bound = false; piece_scope.emplace(cmd);
            result.last = cmd; pieces_last = nullptr; pieces_last_ticket = {};
        };
        if (whole) { uni_network(cmd, fr, complete, f, nb, context_on, false, result); go_piece(); }
        const bool rebuilding = uni_newest() >= 0;
        {   // this frame's vectors and splat (modes 8 / 9), then the running screen layer (10 / 11 / 12; an anchor keeps its
            // frame's) - every frame
            { auto q = upush(8); udisp(cmd, q, {wr(39, usplat)}, motion[0].w, motion[0].h); }
            { auto q = upush(9); udisp(cmd, q, {rd(11, motion[0]), rd(12, depth), wr(39, usplat), wr(40, umv)}, motion[0].w, motion[0].h); }
            // (the frame before at another size: its running value read through a copy - mode 10 writes in place)
            const bool resized = !uscreen_fresh && (upw != ucw || uph != uch);
            if (resized) copy(cmd, uraw, utmp);
            { auto q = upush(10); q.flags = uscreen_fresh ? 0u : resized ? 3u : 1u; q.c = net ? 1u + nb : 0u;
              udisp(cmd, q, {rd(0, current), rd(47, uprev), wr(40, umv), wr(48, uraw), wr(49, ugrad), wr(50, utmp), wr(60, ulow)}, ucw, uch); }
            { auto q = upush(11); udisp(cmd, q, {wr(48, uraw), wr(50, utmp)}, ucw, uch); }
            { auto q = upush(12); udisp(cmd, q, {wr(50, utmp), wr(51, uscreen)}, ucw, uch); }
            uscreen_fresh = false;
            if (net) copy(cmd, uscreen, uscr[nb]);
        }
        // the frame's log-nearness quantiles (one workgroup) beside the fields and this frame's context (the rebuild's):
        // every image the three touch in its state first (a transition between them would wait for the one before)
        to(cmd, depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); to(cmd, motion[0], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        for (Tex* t : {&uthr, &uctxnow, &unetuv, &ufield[0], &ufield[1], &ufield[2], &ufield[3], &ufield[4], &ufield[5], &usplat, &umv,
                       &ufieldv[0], &ufieldv[1], &ufieldv[2], &ufieldv[3], &ufieldv[4], &ufieldv[5]})
            to(cmd, *t, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        to(cmd, udprev, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (rebuilding) { auto p = upush(4); udisp(cmd, p, {rd(12, depth), wr(29, uthr)}, 1, 1, false); }
        {   // the running fields: every anchor of the last three network frames, one step on to this frame (one dispatch)
            auto p = upush(0);
            for (uint32_t b = 0; b < 3; ++b) if (ubank_frame[b] >= 0 && int64_t(f) > ubank_frame[b] && !(net && b == nb)) {
                p.c |= 1u << b; p.a |= (b * 2u + uslot[b]) << (8u * b); p.b |= (b * 2u + (uslot[b] ^ 1u)) << (8u * b);
                if (int64_t(f) == ubank_frame[b] + 1) p.d |= 1u << b;
                if (net && int64_t(f) == ubank_frame[b] + int64_t(uN)) p.flags = b + 1u;
                uslot[b] ^= 1u;
            }
            const bool ctx_after = rebuilding && context_on;
            if (p.c) udisp(cmd, p, {rd(11, motion[0]), rd(12, depth), wr(20, ufield[0]), wr(21, ufield[1]), wr(22, ufield[2]), wr(23, ufield[3]),
                                    wr(24, ufield[4]), wr(25, ufield[5]), wr(26, unetuv), rd(38, udprev), wr(39, usplat), wr(40, umv),
                                    wr(41, ufieldv[0]), wr(42, ufieldv[1]), wr(43, ufieldv[2]), wr(44, ufieldv[3]), wr(45, ufieldv[4]),
                                    wr(46, ufieldv[5])}, motion[0].w, motion[0].h, !ctx_after);
            if (ctx_after) { auto q = upush(1); q.a = 0; q.b = 0; udisp(cmd, q, {rd(12, depth), wr(16, uctxnow)}, depth.w, depth.h); }
            else if (rebuilding && !p.c) uav_barrier(cmd);
        }
        // single-frame (Config::uni_whole): the network of a network frame whole now - after this frame's vectors composed
        // from the answer before (its history's motion: mode 0 above) - and the picture below shows its answer
        const bool single = net && !whole && c.uni_whole;
        if (single) { uav_barrier(cmd); uni_network(cmd, fr, complete, f, nb, context_on, false, result); go_piece(); }
        if (uni_rebuild(cmd, context_on)) {
            // (unsplit's display, Config::uni_filter) the shown edit's temporal filter and the handover split -> ushown2
            Tex* fin = &shown;
            if (c.uni_filter) {
                auto q = upush(15);
                // (the history made at another size - a dynamic resolution: afresh)
                const bool hv = uhist_valid && uhist_w == ucw && uhist_h == uch;
                q.flags = ((c.scrgb || float_frame(c.frame_format)) ? 1u : 0u) | (hv ? 2u : 0u) | ((c.uni_filter & 1u) ? 4u : 0u) |
                          (c.uni_handover_full ? 8u : 0u) | (uhist_cur ? 16u : 0u);
                const float hw = (c.uni_filter & 2u) && ulast_age < 2u ? c.uni_handover[ulast_age] : 0.f;
                q.a = uint32_t(std::clamp(hw, 0.f, 1.f) * 1000.f + .5f);
                uav_barrier(cmd);
                udisp(cmd, q, {rd(0, current), rd(12, depth), wr(37, shown), wr(40, umv), rd(47, uprev), wr(61, uhist[0]),
                               wr(62, uhist[1]), wr(63, ushown2)}, ucw, uch);
                uhist_cur ^= 1u; uhist_valid = true; uhist_w = ucw; uhist_h = uch; fin = &ushown2;
            }
            // scrgb: the decoded picture straight into the game's output when it takes unordered access in the decode's format
            if (c.scrgb && fr.output.view == DXGI_FORMAT_R16G16B16A16_FLOAT &&
                (fr.output.res->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
                dispatch(cmd, k_decode, {rd(0, *fin), Use{1, nullptr, &fr.output, true}}, Sz{{uint32_t(ucw), uint32_t(uch)}}.v, 8, ucw, uch);
            else if (c.scrgb) { dispatch(cmd, k_decode, {rd(0, *fin), wr(1, unout)}, Sz{{uint32_t(ucw), uint32_t(uch)}}.v, 8, ucw, uch); store_out(cmd, unout, fr.output); }
            else store_out(cmd, *fin, fr.output);
        } else { uhist_valid = false; out_game(cmd, fr); }
        if (net && !whole && !single) uni_network(cmd, fr, complete, f, nb, context_on, true, result);
        restore_game(head, fr, true);
        if (qmap) {
            head->EndQuery(qheap, D3D12_QUERY_TYPE_TIMESTAMP, tq * 2 + 1);
            head->ResolveQueryData(qheap, D3D12_QUERY_TYPE_TIMESTAMP, tq * 2, 2, qread, uint64_t(tq) * 16);
        }
        utimed[tq].done = ticket;
        ++cpu_frames; if (net) ++cpu_computed;
        ++uframe; ++serial;
        result.ok = ok;
        return result;
    }
    Result record(ID3D12GraphicsCommandList* cmd, const Frame& fr, const Complete& complete,const Batch& batch={}) {
        Result result;
        const Config& c = cfg;
        if (c.pair_kernel || c.batch_only!=bool(batch) || !cmd || (!complete && !batch) || !fr.colour.res || !fr.output.res || fr.colour.view != c.frame_format ||
            code_view(fr.output.view) != code_view(c.frame_format) || !fr.motion.res || fr.motion_w > c.motion_width ||
            fr.motion_h > c.motion_height || (fr.depth.res && (fr.depth_w > c.depth_width || fr.depth_h > c.depth_height))) {
            nr::pe::log("[nr] frame reuse (D3D12): the frame does not match the stage (extent, format or guides)");
            return result;
        }
        // (a delayed stage goes on in its second part after the split; a network in parts - Config::pieces - in its last
        // part, which takes the frame's end too)
        ID3D12GraphicsCommandList* head = cmd;
        ticket = nr::pe::d3d12_direct::book(cmd);
        if (!ticket) return result;
        const nr::gpu::Ticket head_ticket = ticket;
        nr::pe::d3d12_direct::Scope scope(cmd);
        ok = true;
        rs_bound = false;
        game.clear();
        const bool reset = fr.reset || reset_requested;
        if (reset) {
            valid = previous = false; phase = age = guide_count = 0; reset_requested = false; display_valid = false;
            bidi_pending = bidi_held_valid = false;
        }
        shown_now = false;
        // The even frames: this frame's slot timed (its start written by the second part before, else here), the
        // output that part left, this frame's second part opened (its first command: the next frame's start)
        int tail_i = -1;
        ID3D12GraphicsCommandList* tail = nullptr;
        std::optional<nr::pe::d3d12_direct::Scope> tail_scope, piece_scope;
        bool held_valid = false;
        const uint32_t q = uint32_t(serial % kTimed);
        if (c.delay) {
            balance();
            held_valid = held_from_tail && !reset;
            result.shown_late = held_valid ? 2 : 0;
            held_from_tail = false;
            held_bidi = held_from_bidi; held_from_bidi = false;
            timed[q] = Timed{serial, 0, {}};
            if (qmap && !start_in_tail[q]) head->EndQuery(qheap, D3D12_QUERY_TYPE_TIMESTAMP, q * 2);
            start_in_tail[q] = false;
            std::string why;
            tail_i = begin_tail(&why);
            if (tail_i < 0) {
                nr::pe::log("[nr] frame reuse (D3D12): %s - the frame is not recorded", why.c_str());
                return result;
            }
            tail = tails[size_t(tail_i)].list;
            tail_scope.emplace(tail);
            uav_barrier(tail);   // (it runs after this frame's first part and the game's next frame)
            const uint32_t qn = uint32_t((serial + 1) % kTimed);
            if (qmap) { tail->EndQuery(qheap, D3D12_QUERY_TYPE_TIMESTAMP, qn * 2); start_in_tail[qn] = true; }
            if (tail_mark) tail_mark(tail, false);
        }
        // the second part from here on: its own descriptor slots' ticket, no root signature bound in it yet
        const auto go_tail = [&] {
            if (!tail || cmd == tail) return;
            cmd = tail;
            ticket = tails[size_t(tail_i)].ticket;
            rs_bound = false;
        };
        // a delayed stage's end (every way out once its second part is open): the second part closed for the caller,
        // the first part's end stamped and resolved with its start
        const auto finish = [&](bool evaluated) {
            if (!tail) return;
            held_from_tail = tails[size_t(tail_i)].picture && ok;
            held_from_bidi = tails[size_t(tail_i)].from_bidi;
            if (tail_mark) tail_mark(tail, true);
            tail_scope.reset();
            if (FAILED(tail->Close())) {   // (not handed over: a list that did not close is never submitted)
                ok = false;
                tails[size_t(tail_i)].broken = true;
                held_from_tail = held_from_bidi = false;   // (no picture of it is left for the next record)
                nr::pe::log("[nr] frame reuse (D3D12): the second part's list could not be closed");
            } else {
                pending = tail;
            }
            timed[q].kind = evaluated ? 'C' : 'R';
            timed[q].done = head_ticket;
            if (qmap) {
                head->EndQuery(qheap, D3D12_QUERY_TYPE_TIMESTAMP, q * 2 + 1);
                head->ResolveQueryData(qheap, D3D12_QUERY_TYPE_TIMESTAMP, q * 2, 2, qread, uint64_t(q) * 16);
            }
        };
        inverted = fr.depth_inverted ? 1u : 0u;
        record_guides(cmd, fr);
        guide_count = std::min(guide_count + 1u, 3u);
        // the cadence: 1 computed frame of 2 (the Vulkan stage's compute 1, period 2)
        const bool evaluate = phase < 1u || !valid;
        if (batch) {
            Frame f=fr;
            constexpr auto read=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            f.motion=as_image(cmd,motion[serial%3],read);f.motion_composed=true;
            f.motion_x=f.motion_y=0;f.motion_scale_x=f.motion_scale_y=1.f;f.depth_x=f.depth_y=0;
            Tex& raw=evaluate?anchor[0]:current;
            copy(cmd,fr.colour,raw);f.colour=f.output=as_image(cmd,raw,read);
            if(c.delay)delayed_output(cmd,fr,held_valid,true);
            if(evaluate) {
                if(fr.depth.res)f.depth=as_image(cmd,depth,read);
                if(fr.exposure.res)f.exposure=as_image(cmd,exposure,read);
                f.reset=reset || !valid;
                auto* odd=bidi_pending && valid?&pending_input:nullptr;
                auto* cur=cmd;
                // (Bidirectional, unsplit: every member's network in this list - share 1, no second part)
                result.network_calls=batch(cur,odd,f,tail,tail?share:1.f);
                ok=ok && result.network_calls!=nr::frame_pair::failed_calls;
                result.completed=ok;go_tail();rs_bound=false;
                if(c.delay) {
                    if(odd)copy_owned(cmd,odd->colour,held);else tails[size_t(tail_i)].picture=false;
                } else if(odd && ok) {   // the kept frame before, rebuilt by the group: shown now
                    copy_owned(cmd,odd->colour,held);present_now(cmd,held,fr,true);
                } else out_game(cmd,fr);
                copy_owned(cmd,f.colour,bidi_held);
                valid=bidi_held_valid=true;bidi_pending=false;
            } else {
                if(fr.depth.res){copy(cmd,depth,pend_depth);f.depth=as_image(cmd,pend_depth,read);}
                if(fr.exposure.res){copy(cmd,exposure,anchor_exposure[1]);f.exposure=as_image(cmd,anchor_exposure[1],read);}
                pending_input=f;bidi_pending=true;go_tail();
                if(c.delay)show_held(cmd,fr,tail_i,true);
                else out_held(cmd,fr,true);
            }
        } else if (evaluate) {
            const uint32_t bank = valid ? (latest ^ 1u) : 0u, past = latest;
            const bool had_valid = valid;
            Tex& input = c.scrgb ? native_input : anchor[bank];
            Tex& answer = c.scrgb ? native_answer : rendered;
            copy(cmd, fr.colour, input);
            if (c.scrgb) dispatch(cmd, k_encode, {rd(0, input), wr(1, anchor[bank])}, Sz{{uint32_t(c.width), uint32_t(c.height)}}.v, 8, c.width, c.height);
            if (c.delay) delayed_output(cmd, fr, held_valid);
            copy(cmd, depth, anchor_depth[bank]);
            context_map(cmd, 1u + bank);
            if (fr.exposure.res) copy(cmd, exposure, anchor_exposure[bank]);
            // the network's histories go on from the frames before; only the game's own reset restarts them
            Frame nf = fr;
            to(cmd, input, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            to(cmd, answer, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            nf.colour = {input.res, input.st, input.srv, input.w, input.h};
            nf.output = {answer.res, answer.st, answer.uav, answer.w, answer.h};
            nf.reset = fr.reset;
            const uint32_t gap = std::min(guide_count, 2u);
            current_gap = std::max(gap, 1u);
            // Both the head and tail read private guides. On the first anchor
            // the sampled field already has the game's vectors in screen units.
            Tex& network_motion=gap==1u?motion[serial%3]:composed;
            if (gap!=1u) compose_field(cmd,push(0,bank,gap));
            to(cmd,network_motion,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            nf.motion={network_motion.res,network_motion.st,network_motion.srv,network_motion.w,network_motion.h};
            nf.motion_x=nf.motion_y=0; nf.motion_w=network_motion.w; nf.motion_h=network_motion.h;
            nf.motion_scale_x=nf.motion_scale_y=1.f; nf.motion_composed=true;
            if (fr.depth.res) {
                to(cmd, anchor_depth[bank], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                nf.depth = {anchor_depth[bank].res, anchor_depth[bank].st, anchor_depth[bank].srv, anchor_depth[bank].w, anchor_depth[bank].h};
                nf.depth_x = nf.depth_y = 0; nf.depth_w = anchor_depth[bank].w; nf.depth_h = anchor_depth[bank].h;
            }
            if (fr.exposure.res) {
                to(cmd, anchor_exposure[bank], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                nf.exposure = {anchor_exposure[bank].res, anchor_exposure[bank].st, anchor_exposure[bank].srv, 1, 1};
            }
            restore_game(cmd, fr, false);   // (gap 1: the game's vectors go to Complete in their own state)
            if (!ok) { finish(true); restore_game(head, fr, true); return result; }
            const bool pieced = !tail && begin_pieces();   // (unsplit: Config::pieces - in parts executed one after another)
            splitting = tail ? tail : pieced ? pieces_l[0] : nullptr;
            splitting_ticket = tail ? tails[size_t(tail_i)].ticket : pieced ? pieces_t[0] : nr::gpu::Ticket{};
            result.network_calls = complete(cmd, nf);   // (it leaves every image in the state it was handed)
            ok=ok && result.network_calls!=nr::frame_pair::failed_calls;
            splitting = nullptr;
            splitting_ticket = {};
            pieces_now = false;
            if (pieced) {   // (the rest of the frame, its end included, in the last part: booked and scoped there)
                uav_barrier(cmd);
                cmd = head = pieces_l.back(); ticket = pieces_t.back(); rs_bound = false; piece_scope.emplace(cmd);
                result.last = cmd;
            }
            go_tail();   // (a delayed stage: the rest of the frame in its second part, as the network's rest)
            if (!ok && !c.delay) {   // (Bidirectional, unsplit: a failed anchor - nothing of it is shown: the game's frame now)
                out_game(cmd, fr);
            } else {
            if (c.scrgb) dispatch(cmd, k_encode, {rd(0, answer), wr(1, rendered)}, Sz{{uint32_t(c.width), uint32_t(c.height)}}.v, 8, c.width, c.height);
            if (phase == 0u) compose_edit(cmd, bank);   // (phase + 1 == compute)
            previous = valid; valid = true; latest = bank; age = 0; guide_count = 0; result.completed = true;
            if (fr.reset) display_valid = false;
            if (bidi_pending && had_valid) {
                compose_two_sided(cmd, past, bank);
                if (c.display_filter && c.delay) {   // (into `held`: the next frame's output)
                    store(cmd, shown, rebuilt8);
                    filter_image(cmd, 2, rebuilt8, motion[pend_slot], pend_depth, held);
                } else if (c.display_filter) {
                    store(cmd, shown, rebuilt8);
                    filter_image(cmd, 2, rebuilt8, motion[pend_slot], pend_depth, display_out);
                    show_out(cmd, display_out, fr);
                } else {
                    show_out(cmd, shown, fr);
                }
            } else {
                show_held(cmd, fr, tail_i);
            }
            if (c.display_filter) {
                filter_image(cmd, bank, rendered, motion[serial % 3], depth, bidi_held);
            } else {
                copy(cmd, rendered, bidi_held);
            }
            bidi_held_valid = true; bidi_pending = false;
            }
        } else {   // kept for the next recording (composed there from both answers); the held picture out
            if (c.scrgb) {
                copy(cmd, fr.colour, native_input);
                dispatch(cmd, k_encode, {rd(0, native_input), wr(1, current)}, Sz{{uint32_t(c.width), uint32_t(c.height)}}.v, 8, c.width, c.height);
            } else copy(cmd, fr.colour, current);
            if (c.delay) delayed_output(cmd, fr, held_valid);
            copy(cmd, depth, pend_depth);
            context_map(cmd, 0);
            age = phase;   // (phase + 1 - compute)
            pend_slot = uint32_t(serial % 3); pend_age = age; bidi_pending = true;
            go_tail();   // (delayed: the computed frame before's picture shown from `bidi_held` by the next frame)
            show_held(cmd, fr, tail_i, true);
        }
        if (result.network_calls == nr::frame_pair::failed_calls || (!ok && !c.delay)) {   // (the Vulkan stage's rule: afresh, nothing shown late)
            result.network_calls = nr::frame_pair::failed_calls;
            ok = false; result.completed = false; result.network_calls = 0; result.shown_late = 0;
            if (tail_i >= 0) tails[size_t(tail_i)].picture = false;
            held_valid = false; valid = false; display_valid = false;
            reset_requested = true;
            if (!c.delay) { bidi_pending = bidi_held_valid = false; shown_now = false; }
        }
        if (c.delay) result.next_late=tails[size_t(tail_i)].picture && ok?2u:0u;
        else {   // Bidirectional, unsplit: this record's picture one frame late (or the game's), the next one's too once valid
            pair_sources.show(shown_now, false);
            result.shown_late = shown_now ? 1u : 0u;
            result.next_late = valid && ok ? 1u : 0u;
        }
        finish(evaluate);
        if (c.delay && tail && !held_from_tail) result.next_late = 0u;   // (its second part's list did not close: nothing of it next)
        restore_game(head, fr, true);
        ++cpu_frames;
        if (evaluate) ++cpu_computed;
        phase = (phase + 1u) % 2u;
        ++serial;
        result.ok = ok;
        return result;
    }
};

std::unique_ptr<Stage> Stage::make(const Config& c, std::function<void(IUnknown*)> retire, std::string* why) {
    if (!c.device || !c.width || !c.height || !supports(c.frame_format) || !c.motion_width || !c.motion_height ||
        !c.depth_width || !c.depth_height || (!c.delay && !c.two_sided) || (c.two_sided && (!two_sided_format(c.frame_format) || (c.scrgb && c.frame_format != DXGI_FORMAT_R16G16B16A16_FLOAT))) ||
        (!c.two_sided && (c.period < 2 || c.period > 8 || c.pair_kernel || c.batch_only))) {
        *why = "frame reuse: invalid format, guide extent or schedule";
        return nullptr;
    }
    std::unique_ptr<Stage> s(new Stage());
    s->impl_ = std::make_unique<Impl>();
    s->impl_->cfg = c;
    s->impl_->device = c.device;
    s->impl_->retire = std::move(retire);
    s->impl_->uni = !c.two_sided; s->impl_->uN = c.period;
    if (s->impl_->uni) {   // (the parts' cuts start even in steps; uni_balance moves them)
        s->impl_->ucuts.resize(c.period - 1); s->impl_->uerr.assign(c.period - 1, {});
        for (uint32_t k = 0; k + 1 < c.period; ++k) s->impl_->ucuts[k] = float(k + 1) / float(c.period);
    }
    if (!s->impl_->build(why)) return nullptr;
    return s;
}
bool Stage::ensure_pair(std::unique_ptr<Stage>& stage,const Config& c,std::function<void(IUnknown*)> retire,std::string* why) {
    if(stage) {
        const auto& k=stage->config();
        if(k.device==c.device && k.width==c.width && k.height==c.height && k.frame_format==c.frame_format &&
           k.scrgb==c.scrgb && k.context==c.context && k.motion_width>=c.motion_width && k.motion_height>=c.motion_height &&
           k.depth_width>=c.depth_width && k.depth_height>=c.depth_height) return true;
    }
    auto inner=c;inner.pair_kernel=true;
    if(stage && stage->config().width==c.width && stage->config().height==c.height) {   // (the guides' grid: the largest rect)
        const auto& k=stage->config();
        inner.motion_width=std::max(inner.motion_width,k.motion_width);inner.motion_height=std::max(inner.motion_height,k.motion_height);
        inner.depth_width=std::max(inner.depth_width,k.depth_width);inner.depth_height=std::max(inner.depth_height,k.depth_height);
    }
    stage=make(inner,std::move(retire),why);return bool(stage);
}
uint32_t Stage::render_pair(ID3D12GraphicsCommandList*& cmd,Frame* o,Frame& e,const PairNetwork& run) {
    return impl_->render_pair(cmd,o,e,run);
}
Stage::Result Stage::record_batch(ID3D12GraphicsCommandList* cmd,const Frame& f,const Batch& batch) {
    const Result r = impl_->record(cmd,f,{},batch);
    if (r.ok) nr::frame_reuse::note_ran();   // (nr_frame_reuse_policy.hpp: FidelityFX frame generation's pacing follows it)
    return r;
}
Stage::~Stage() = default;
Stage::Result Stage::record(ID3D12GraphicsCommandList* cmd, const Frame& f, const Complete& complete) {
    const Result r = impl_->uni ? impl_->record_uni(cmd, f, complete) : impl_->record(cmd, f, complete);
    if (r.ok) nr::frame_reuse::note_ran();
    return r;
}
void Stage::reset() { impl_->reset_requested = true; }
void Stage::flush() {   // (Vulkan: the waiting part run with its answer going nowhere; nothing of before the gap shown after it)
    if (impl_->uni) {   // (unidirectional: its parts not handed out go - their run left unfinished: arenas afresh)
        if (!impl_->uqueue.empty()) nr::gpu::split_runs_abandoned.fetch_add(1, std::memory_order_acq_rel);
        impl_->uqueue.clear(); impl_->uni_restart(); return;
    }
    impl_->held_from_tail = false;
    impl_->bidi_pending = impl_->bidi_held_valid = false;
    impl_->start_in_tail.fill(false);
}
Stage::Split Stage::split() const {
    if (impl_->pieces_now) {   // (Config::pieces) the parts of a network run whole now, executed in order at this Present
        const auto& p = impl_->pieces_l;
        return {p[0], 1.f / float(p.size() + 1), impl_->pieces_t[0], p.data() + 1, impl_->pieces_t.data() + 1,
                uint32_t(p.size() - 1), impl_->pieces_cut.data(), true};
    }
    if (impl_->uni)
        return {impl_->splitting, impl_->splitting ? 1.f / float(impl_->uN) : 0.f, impl_->splitting ? impl_->splitting_ticket : nr::gpu::Ticket{},
                impl_->urest.data(), impl_->urest_tickets.data(), uint32_t(impl_->urest.size()), impl_->ucuts.data()};
    return {impl_->splitting, impl_->splitting ? impl_->share : 0.f, impl_->splitting ? impl_->splitting_ticket : nr::gpu::Ticket{}};
}
Stage::Pending Stage::take_pending() {
    Pending p;
    if (impl_->uni) {   // the part due before the next frame's NR (its answer counted from the next record on)
        if (impl_->uqueue.empty()) return p;
        const auto part = impl_->uqueue.front();
        impl_->uqueue.erase(impl_->uqueue.begin());
        p.list = impl_->tails[size_t(part.tail)].list;
        p.list->AddRef();
        p.ticket = impl_->tails[size_t(part.tail)].ticket;
        impl_->uhanded = part.completes;
        return p;
    }
    p.list = std::exchange(impl_->pending, nullptr);
    if (!p.list) return p;
    p.list->AddRef();
    for (const auto& t : impl_->tails) if (t.list == p.list) p.ticket = t.ticket;
    return p;
}
void Stage::set_tail_marks(std::function<void(ID3D12GraphicsCommandList*, bool)> f) { impl_->tail_mark = std::move(f); }
float Stage::balance(uint32_t* moves) const { if (moves) *moves = impl_->balance_moves; return impl_->share; }
uint32_t Stage::gap() const { return impl_->current_gap; }
uint64_t Stage::image_bytes() const { return impl_->bytes; }
const Stage::Config& Stage::config() const { return impl_->cfg; }
Stage::Stats Stage::stats() const { return {impl_->cpu_frames, impl_->cpu_computed}; }

}  // namespace nr::pe::d3d12_passthrough::frame_reuse12

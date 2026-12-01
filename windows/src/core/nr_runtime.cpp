#include "nr_path_u8.hpp"
#include "nr_runtime.hpp"
#include "nr_d3d12_net_plan.hpp"
#include "nr_gpu_completion.hpp"
#include "nr_native_plan.hpp"
#include "nr_runtime_dispatch.hpp"
#include "nr_vram_tag.hpp"
#define NR_NO_MAIN 1
#include "nr_graph.cpp"
#include "nr_input_check.hpp"
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <string>
#include <mutex>
#include <map>
#include <algorithm>
#include "nr_ini_network.hpp"
#include "nr_ini_int4.hpp"   // [CC_SILVER_AARDWOLD_OPTIMIZED] / [CC_SMALL_FP8_OPTIMIZED] Layers
#ifdef _WIN32
extern "C" __declspec(dllimport) unsigned long __stdcall GetEnvironmentVariableA(const char*, char*, unsigned long);
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "nr_path_win.hpp"   // (nr::u8::writable_folder: the game's folder read-only)
#endif

// Arena reuse: byte-identical to one value one slot at 16 extents, first and fourth
// frame, model scale 1 and 0.5.
constexpr bool kArenaReuseDefault = true;

namespace nr {

// What Runtime::act_arena / RuntimeConfig::act_arena pass around (GraphAct).
struct ActArenaRef { std::shared_ptr<GraphAct> act; };
namespace {
std::mutex build_mutex;

// The game's folder (data's parent) cannot be written (nr::u8::writable_folder): dlssnr-amd.ini and what NR writes
// under dlssnr-amd\ (the pipeline caches, the int4 layers' pipeline binaries) are in NR's folder in Documents; else
// where they always were.
std::string ini_of(const std::filesystem::path& game) {
#ifdef _WIN32
    const std::string g = nr::u8::narrow(game.wstring());
    bool moved = false;
    nr::u8::writable_folder(g, &moved);
    if (moved) return nr::u8::ini_file(g);
#endif
    return (game / "dlssnr-amd.ini").string();
}
std::filesystem::path writable_under(const std::filesystem::path& data, const std::filesystem::path& p) {
#ifdef _WIN32
    const std::string g = nr::u8::narrow(data.parent_path().wstring());
    bool moved = false;
    nr::u8::writable_folder(g, &moved);
    if (!moved) return p;
    // p's place under data, the two compared as nr::u8::dir_key has them (no \\?\, one kind of slash, no case): data is
    // canonical, the ACO bundle's folders (RDNA3's networks) are the game's folder as the process names it - through
    // p's folder's canonical name when that differs more (a junction)
    const std::string d = nr::u8::dir_key(nr::u8::narrow(data.wstring()));
    const auto under = [&](const std::filesystem::path& q) {
        const std::string s = nr::u8::dir_key(nr::u8::narrow(q.wstring()));
        return s.size() > d.size() + 1 && _strnicmp(s.c_str(), d.c_str(), d.size()) == 0 && s[d.size()] == '\\'
                   ? s.substr(d.size() + 1) : std::string();
    };
    std::string rel = under(p);
    if (rel.empty()) {
        std::error_code ec;
        const std::filesystem::path c = std::filesystem::canonical(p.parent_path(), ec);
        if (!ec) rel = under(c / p.filename());
    }
    if (!rel.empty()) {
        const std::filesystem::path to = nr::u8::path(nr::u8::writable_data(g) + "\\" + rel);
        std::error_code ec;
        std::filesystem::create_directories(to.parent_path(), ec);
        return to;
    }
#endif
    return p;
}

void validate(const Controls& c) {
    auto range = [](float v, float lo, float hi) { return std::isfinite(v) && v >= lo && v <= hi; };
    if (!range(c.intensity, 0, 2) || !range(c.detail_strength, 0, 2) || !range(c.colour_strength, 0, 4) ||
        !range(c.max_ratio, 1, 8) || !range(c.local_tone, 0, 2) ||
        !range(c.local_structure, 0, 2) || !range(c.skin_structure, -1, 2) ||
        c.style < 0 || c.style > 2 || c.passes < 1)
        throw std::invalid_argument("invalid NR controls");
}

void barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout old_layout,
             VkImageLayout new_layout, VkPipelineStageFlags src_stage,
             VkAccessFlags src_access, VkPipelineStageFlags dst_stage, VkAccessFlags dst_access,
             VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = src_access; b.dstAccessMask = dst_access;
    b.oldLayout = old_layout; b.newLayout = new_layout;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image; b.subresourceRange = {aspect, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

// The aspects of a depth/stencil format (zero for a colour one). A barrier on
// such an image has to name them all; a view that samples it names DEPTH only.
VkImageAspectFlags depth_stencil_aspects(VkFormat f) {
    switch (f) {
        case VK_FORMAT_D16_UNORM: case VK_FORMAT_X8_D24_UNORM_PACK32: case VK_FORMAT_D32_SFLOAT:
            return VK_IMAGE_ASPECT_DEPTH_BIT;
        case VK_FORMAT_D16_UNORM_S8_UINT: case VK_FORMAT_D24_UNORM_S8_UINT: case VK_FORMAT_D32_SFLOAT_S8_UINT:
            return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
        default:
            return 0;
    }
}

// `exec_only` drops the memory half. That is correct only between two network
// steps whose pipelines were built with `NR_COHERENT_ACT=1` - every activation
// load and store then carries device scope and reaches L2 itself - which is
// what `s.runner.exec_barrier` says after `build()` read `coherent-act.txt`
// beside the SPVs. Measured in `nr_graph` at -3.7% of the 1080p frame, byte-
// identical; the passes around the network keep the full barrier.
//
// `inv_only` drops the *source* half instead, which is what ships:
// the destination invalidate stays and the availability operation goes, because
// on gfx1201 there is nothing to make available - every cache below the device
// coherence point is write-through. See `runner.inv_barrier` in nr_graph.cpp for
// the argument and the numbers (1080p 7.947 -> 7.829 ms, 4K 29.457 -> 28.939).
void compute_barrier(VkCommandBuffer cmd, bool exec_only = false, bool inv_only = false) {
    VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    b.srcAccessMask = inv_only ? 0u : VK_ACCESS_SHADER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, exec_only ? 0u : 1u, &b,
                         0, nullptr, 0, nullptr);
}

// ReversibleMode 0..4 (another value: 0), as the original reads it: part of the input domain a history was made under.
inline uint32_t reversible_of(const Controls& c) { return c.reversible_mode >= 0 && c.reversible_mode <= 4 ? uint32_t(c.reversible_mode) : 0u; }

void dispatch(VkCommandBuffer cmd, const nrvk::Kernel& k, uint32_t x, uint32_t y,
              uint32_t z, const void* push, uint32_t bytes, VkDescriptorSet set = VK_NULL_HANDLE) {
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, k.pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, k.layout, 0, 1, set ? &set : &k.set, 0, nullptr);
    k.push_constants(cmd, bytes, push);
    vkCmdDispatch(cmd, x, y, z);
}

// Another descriptor set for a kernel's layout, over other resources: buffers
// first, then images in binding order, exactly as nrvk::Kernel::create writes
// its own (a sampler makes a combined image sampler, none a storage image). The e4m3 bindings
// read the FP16 twin of their arena and the alias bindings the arena itself, as `create` binds
// them (RDNA3); a set that skipped this made the kernel treat a byte arena as FP16.
VkDescriptorSet kernel_set(VkDevice device, VkDescriptorPool pool, const nrvk::Kernel& k,
                           const std::vector<VkBuffer>& buffers,
                           const std::vector<const nrvk::Context::Image*>& images) {
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = pool; ai.descriptorSetCount = 1; ai.pSetLayouts = &k.dsl;
    VkDescriptorSet set{};
    if (vkAllocateDescriptorSets(device, &ai, &set) != VK_SUCCESS) return VK_NULL_HANDLE;
    const uint32_t nb = uint32_t(buffers.size()), ni = uint32_t(images.size());
    std::vector<VkBuffer> bound(buffers);
    if (k.twin_map && !k.twin_map->empty())
        for (uint32_t b : k.twin_bindings) {
            const auto twin = b < nb ? k.twin_map->find(buffers[b]) : k.twin_map->end();
            if (twin != k.twin_map->end()) bound[b] = twin->second;
        }
    std::vector<uint32_t> alias_slots;
    for (uint32_t a : k.alias_bindings)
        if (a >= nrvk::Kernel::kAliasBase && a - nrvk::Kernel::kAliasBase < nb) alias_slots.push_back(a);
    const uint32_t na = uint32_t(alias_slots.size());
    std::vector<VkDescriptorBufferInfo> bi(nb + na);
    std::vector<VkDescriptorImageInfo> ii(ni);
    std::vector<VkWriteDescriptorSet> w(nb + ni + na);
    for (uint32_t i = 0; i < nb; ++i) {
        bi[i] = {bound[i], 0, VK_WHOLE_SIZE};
        w[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w[i].dstSet = set; w[i].dstBinding = i; w[i].descriptorCount = 1;
        w[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; w[i].pBufferInfo = &bi[i];
    }
    for (uint32_t i = 0; i < ni; ++i) {
        ii[i] = {images[i]->sampler, images[i]->view, images[i]->layout};
        w[nb + i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w[nb + i].dstSet = set; w[nb + i].dstBinding = nb + i; w[nb + i].descriptorCount = 1;
        w[nb + i].descriptorType = images[i]->sampler ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                                                      : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        w[nb + i].pImageInfo = &ii[i];
    }
    for (uint32_t i = 0; i < na; ++i) {
        bi[nb + i] = {buffers[alias_slots[i] - nrvk::Kernel::kAliasBase], 0, VK_WHOLE_SIZE};
        w[nb + ni + i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w[nb + ni + i].dstSet = set; w[nb + ni + i].dstBinding = alias_slots[i]; w[nb + ni + i].descriptorCount = 1;
        w[nb + ni + i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; w[nb + ni + i].pBufferInfo = &bi[nb + i];
    }
    vkUpdateDescriptorSets(device, nb + ni + na, w.data(), 0, nullptr);
    return set;
}

// How a caller's colour format reaches the network's RGBA32F image.
//
//   identical   - RGBA32F: this input step is a plain copy with no conversion.
//   through a   - the four 8-bit formats: the bits are copied into a private
//   transfer      UNORM image and blitted from there, so an *_SRGB view never
//   image         applies its transfer function to the stored values. This is
//                 the existing path.
//   direct blit - the wide formats a Wayland surface offers first: FP16, 16-bit
//                 UNORM and the two 10-bit packed ones, plus the packed 11/11/10
//                 float an engine renders into before its upscaler. None of them
//                 carries an sRGB transfer function, so there is no hazard to
//                 route around and `vkCmdBlitImage` converts directly. The
//                 swapchain layer only accepts these with SRGB_NONLINEAR; the
//                 engine-data path hands over linear scene-referred values and
//                 nothing here rescales or encodes them.
enum class Transfer { Identical, Encoded, DirectBlit };
#ifndef NR_DIRECT_IN
#define NR_DIRECT_IN 1
#endif
#ifndef NR_DIRECT_OUT
#define NR_DIRECT_OUT 1
#endif
#ifndef NR_DIRECT_MOTION
// The engine's motion vectors sampled by the pre and post blocks at full resolution, in place,
// as the original reads them; 0: the old blit into the estimator's quarter-resolution field.
#define NR_DIRECT_MOTION 1
#endif
#ifndef NR_DIRECT_SAMPLE
#define NR_DIRECT_SAMPLE 1
#endif

Transfer transfer_mode(VkFormat format) {
    switch(format) {
        case VK_FORMAT_R32G32B32A32_SFLOAT: return Transfer::Identical;
        // Only an *_SRGB frame needs the private UNORM image: a UNORM frame's own
        // blit is the same UNORM <-> float conversion, without the two copies.
        case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_B8G8R8A8_SRGB: case VK_FORMAT_A8B8G8R8_SRGB_PACK32:
            return Transfer::Encoded;
        case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_B8G8R8A8_UNORM:
        case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R16G16B16A16_UNORM:
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
        // The engine-data path's usual colour buffer (DXGI R11G11B10_FLOAT):
        // unsigned floats, no alpha, no transfer function, values above 1.0
        // allowed. The blit in carries them unchanged and the blit out clamps
        // anything negative to zero, which is what the format can hold.
        case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
            return Transfer::DirectBlit;
        default:
            break;
    }
    // Every other RGB colour format a frame can come in, if NR_FORMAT_FALLBACK is
    // not 0. The cases above keep their paths; this is only reached by a format
    // that used to be refused here. Blitting converts each of these to RGBA32F
    // and back by the format's own definition, and the constructor checks this
    // GPU can blit it before anything is built. Left out on purpose: integer
    // formats (a blit cannot convert them to float), sRGB ones other than the
    // two above (a blit would decode their transfer function, which the network
    // must not see), block-compressed and depth formats.
    const char* fallback = std::getenv("NR_FORMAT_FALLBACK");
    if (!(fallback && fallback[0] == '0')) switch(format) {
        case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32:
        case VK_FORMAT_R32G32B32_SFLOAT: case VK_FORMAT_R16G16B16_SFLOAT:
        case VK_FORMAT_R16G16B16A16_SNORM: case VK_FORMAT_R16G16B16_UNORM: case VK_FORMAT_R16G16B16_SNORM:
        case VK_FORMAT_R8G8B8A8_SNORM: case VK_FORMAT_B8G8R8A8_SNORM:
        case VK_FORMAT_A8B8G8R8_UNORM_PACK32: case VK_FORMAT_A8B8G8R8_SNORM_PACK32:
        case VK_FORMAT_R8G8B8_UNORM: case VK_FORMAT_R8G8B8_SNORM:
        case VK_FORMAT_B8G8R8_UNORM: case VK_FORMAT_B8G8R8_SNORM:
        case VK_FORMAT_A2R10G10B10_SNORM_PACK32: case VK_FORMAT_A2B10G10R10_SNORM_PACK32:
        case VK_FORMAT_R5G6B5_UNORM_PACK16: case VK_FORMAT_B5G6R5_UNORM_PACK16:
        case VK_FORMAT_R5G5B5A1_UNORM_PACK16: case VK_FORMAT_B5G5R5A1_UNORM_PACK16:
        case VK_FORMAT_A1R5G5B5_UNORM_PACK16:
        case VK_FORMAT_R4G4B4A4_UNORM_PACK16: case VK_FORMAT_B4G4R4A4_UNORM_PACK16:
        case VK_FORMAT_A4R4G4B4_UNORM_PACK16: case VK_FORMAT_A4B4G4R4_UNORM_PACK16:
            return Transfer::DirectBlit;
        default:
            break;
    }
    throw std::invalid_argument("unsupported NR colour format, VkFormat " + std::to_string(unsigned(format)));
}

VkFormat encoded_format(VkFormat format) {
    switch(format) {
        case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
        case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
        case VK_FORMAT_A8B8G8R8_UNORM_PACK32: case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return VK_FORMAT_A8B8G8R8_UNORM_PACK32;
        default: return format;
    }
}
}  // namespace

// The fallback motion estimator's pyramid, as measured:
// base /4 with four levels, and a per-level
// search radius that a /2 base was shown to be *worse* than, not cheaper than.
constexpr unsigned kTemporalLevels = 4;
constexpr unsigned kTemporalBase = 4;
constexpr int kTemporalRadius[kTemporalLevels] = {2, 3, 3, 4};
constexpr float kTemporalReject = 0.50f;
// The post block's history weight is sigmoid(net) * clamp(s, 0, 1), where s is
// the model's own f16 weight <post block>.layer0.blend_scale (the post kernel's
// +104 pointer; the DLL looks it up next to the layer's weights). Both models
// are pinned by their SHA-256, so these are constants: 310.8.0 block70 0x39EB,
// CC_SMALL_FP8's (310.9) block30 0x3A23. TemporalConfig::history_strength scales it.
constexpr float kPostBlendScale = 0.73974609375f;
constexpr float kPostBlendScaleSmallFp8 = 0.76708984375f;
// The pre block's push, PushFSwin + PushPreImage (nr_graph.cpp).
constexpr uint32_t kPrePushBytes = sizeof(PushFSwin) + sizeof(PushPreImage);
constexpr uint32_t kPreSeedAt = sizeof(PushFSwin) + offsetof(PushPreImage, seed);
constexpr uint32_t kPreNoiseFieldAt = sizeof(PushFSwin) + offsetof(PushPreImage, noise_off);

// The pass's model controls into one dispatch's push block (Runtime::Impl::patch_push; the D3D12 passthrough through
// d3d12_net_controls). post_alpha / round_u8: the post block restores the alpha (and the 8-bit rounding) itself; grade:
// the Style grade pipelines exist and are on.
void patch_push_controls(std::vector<uint8_t>& blob, const std::string& kern, int style, float intensity, float tone,
                         float structure, float skin_in, bool mask, bool post_alpha, bool round_u8, bool grade) {
    const struct { int style; float intensity, tone, structure, skin_in; bool mask; } r{style, intensity, tone, structure, skin_in, mask};
    const float skin = r.mask ? (r.skin_in < 0 ? r.structure : r.skin_in) : -1.0f;
    const float background = r.mask ? r.structure : -1.0f;
    if (kern.rfind("fswinimagepreds32", 0) == 0) {
        PushPreImage p{};
        std::memcpy(&p, blob.data() + sizeof(PushFSwin), sizeof p);
        p.style = float(r.style) / 128; p.tone = r.tone;
        p.structure = r.mask ? 1 : r.structure;
        p.skin = skin; p.other = background;
        std::memcpy(blob.data() + sizeof(PushFSwin), &p, sizeof p);
    } else if (kern.rfind("imgin", 0) == 0) {
        PushImgIn p{}; std::memcpy(&p, blob.data(), sizeof p);
        p.s434 = float(r.style) / 128; p.aux0 = r.tone;
        p.aux1 = r.mask ? 1 : r.structure;
        p.gate0 = skin; p.gate1 = background;
        std::memcpy(blob.data(), &p, sizeof p);
    } else if (kern == "fswinimagepost32") {
        constexpr size_t offset = sizeof(PushFSwin) + sizeof(PushUps);
        PushImageTail p{}; std::memcpy(&p, blob.data() + offset, sizeof p);
        // Native compose (the OptiScaler and ReShade routes): the fused
        // tail's own blend IS the DLL's post-block Intensity. **Not clamped
        // to 1**: that clamp came from one post variant's `sat(Intensity)`
        // in the PTX, which governs that variant's lerp and not the
        // control - the DLL copies Intensity out of its settings
        // unsaturated (18001cf07) and the Toolkit documents 0..2. The tail
        // takes 0..1 as the lerp and past it as a luminance-ratio power;
        // see windows/shaders/rdna4/fswin_t.comp.
        // Every route, every pass: each pass carries its own Intensity
        // into this blend, as each OptiScaler DLSS-NR pass is its own DLL
        // feature with its own Intensity.
        p.intensity = std::clamp(r.intensity, 0.0f, 2.0f);
        // Bits 28-29: the Style. For Natural and Cinematic the DLL grades the composed answer after the post
        // block (cg2r_post_process_kernel); the *_grade post pipelines do the same
        // (windows/shaders/rdna4/include/nr_style_grade.glsl). Non-zero bits select that pipeline at dispatch;
        // they stay 0 without it. Controls are checked to 0..2 before they get here; the DLL clamps to its
        // style count, 3.
        p.w_off = (p.w_off & 0x0FFFFFFFu) |
                  (post_alpha ? 0x80000000u | (round_u8 ? 0x40000000u : 0u) : 0u) |
                  (grade ? uint32_t(std::clamp(r.style, 0, 2)) << 28 : 0u);
        std::memcpy(blob.data() + offset, &p, sizeof p);
    } else if (kern.rfind("imgout", 0) == 0) {
        PushImgOut p{}; std::memcpy(&p, blob.data(), sizeof p);
        p.nr_intensity = std::clamp(r.intensity, 0.0f, 2.0f);
        std::memcpy(blob.data(), &p, sizeof p);
    }
}

// The model extent. At scale 1 it is the frame's own, unaligned, as every
// game has run so far; below 1 it is rounded to a multiple of 8 (the
// network's tile) and never above the frame; above 1 (supersampling) it is
// OptiScaler DLSS-NR's work extent, the f32 product rounded to nearest.
uint32_t model_extent(uint32_t v, float scale) {
    if (scale == 1.0f) return v;
    if (scale > 1.0f) return uint32_t(float(v) * scale + 0.5f);
    uint32_t m = uint32_t(std::lround(double(v) * scale));
    m = (m + 4) / 8 * 8;
    return std::min(std::max(m, 8u), v);
}

struct Temporal {
    struct LumaPush { uint32_t dst_w, dst_h, src_w, src_h, mode; };
    struct FlowPush {
        uint32_t level_w, level_h, coarse_w, coarse_h;
        int32_t radius; uint32_t first, last; float reject;
    };

    bool enabled{};
    uint32_t lw[kTemporalLevels]{}, lh[kTemporalLevels]{};
    // Ping-pong: this frame's pyramid becomes next frame's previous one. The
    // descriptor sets are baked at creation, so each parity needs its own
    // pipelines; they are four tiny dispatches each and cost nothing to hold.
    nrvk::Context::Image luma[2][kTemporalLevels]{};
    nrvk::Context::Image flow[kTemporalLevels]{};
    nrvk::Context::Image flow0_sampled{};   // the same image, sampled alias
    VkSampler motion_sampler{};             // owned here; the alias does not own its image
    VkSampler motion_point_sampler{};       // RuntimeConfig::motion_point: the game's vectors sampled in place
    nrvk::Context::Image history{};
    // One pass: two history images in turn. The post variant writes the model's
    // image straight into the one the next frame reads (pre/post read
    // hist(cur), post writes hist(cur ^ 1)), instead of into surf1 and a copy -
    // a whole RGBA32F frame read and written once a frame (1080p 0.085 ms).
    nrvk::Context::Image history_b{};
    nrvk::Kernel pre_pp[2], post_pp[2];
    // What pre_pp/post_pp were built over, so a set can be made that swaps the
    // colour (and depth) for the caller's own images; see Impl::DirectSrc.
    std::vector<VkBuffer> pre_buffers, post_buffers;
    nrvk::Context::Image hist_store[2]{};
    // the post block's history, reconstructed by the pre block (RGBA32F storage,
    // model extent) when the package has the *hp variants; else an empty image.
    nrvk::Context::Image hpass{};
    bool hp{};
    // The one-pass history images in RGBA16F, as NVIDIA's DLL keeps its own (dlssnr_prev_output, RGBA16F): half the
    // bytes (4K: 2 x 66 MB instead of 2 x 133). [Network] History Precision = 32 (live, Runtime::set_history_f16) or
    // NR_HIST16=0 keeps RGBA32F. h16_ok: the folder has the RGBA16F post (and its grade twin where the RGBA32F one
    // has one); then both posts are built - post_pp the RGBA32F history's, post16_pp the RGBA16F one's, the same sets -
    // and a switch is new history images and the sets pointing at them (Impl::switch_history), no build.
    bool h16{};
    bool h16_ok{}, h16_want{true};
    nrvk::Kernel post16_pp[2], post16_grade_pp[2];
    // the grade twins in closed form (*_grade_accel.spv, [Network] Style Grade Acceleration): Impl::accel_of
    nrvk::Kernel post16_grade_accel_pp[2];
    bool pingpong{};
    uint32_t hcur{};
    // the history images rotate among the features (NR passes, layers) instead of one bound pair with every
    // feature's own image copied in and out at each change (4K RGBA16F: two 66 MB copies per change, 3 passes ~1.3 ms
    // a frame). A feature reads the image that holds its last frame (hread) and its post writes a free one (hwrite),
    // which becomes the feature's; the one it read is free again. One feature: hist(0) / hist(1) in turn, as before.
    // N features: N + 1 images (extra = the third and later), sets for each (read, write) pair made when first used.
    std::vector<nrvk::Context::Image> extra;
    struct Var { nrvk::Kernel pre, post, post_grade, post16, post16_grade, post_grade_accel, post16_grade_accel; };
    std::map<std::pair<uint32_t, uint32_t>, Var> vars;
    uint32_t hread{}, hwrite{1};
    bool hfresh{};   // hread starts from zeros this recording (a feature without history yet)
    uint32_t hist_count() const { return 2u + uint32_t(extra.size()); }
    nrvk::Context::Image& hist(uint32_t i) { return i == 0 ? history : i == 1 ? history_b : extra[i - 2u]; }
    // Where the engine's depth is put, so the consumer has one descriptor
    // whether a game supplies depth or not. Allocated always and left cleared
    // when it is not; the shader is told which by the parameter buffer rather
    // than by reading the contents, because an all-zero depth is a legitimate
    // depth.
    nrvk::Context::Image depth{};
    nrvk::Buffer params;
    // The pre block's own copy of `params` (binding 6 of the temporal pre): the same bytes but the gate, which is
    // Controls::pre_history's - the post reads `params`, its gate closed at history strength 0. No shader tells the two
    // blocks' gates apart; they read the same term from two buffers.
    nrvk::Buffer pre_params;
    nrvk::Kernel luma_kernel[2][kTemporalLevels];
    nrvk::Kernel flow_kernel[2][kTemporalLevels];
    nrvk::Kernel pre, post;
    // post / post_pp with the Style grade (temporal_post_*_grade.spv), when the folder has them.
    nrvk::Kernel post_grade, post_grade_pp[2];
    nrvk::Kernel post_grade_accel, post_grade_accel_pp[2];
    const nrvk::Kernel* original_pre{};
    const nrvk::Kernel* original_post{};
    float history_strength{1.0f};
    uint32_t parity{};
    // The first-frame latch, the original's plan +0x68. Set after any recorded
    // frame, never cleared by `reset` - reset suppresses consumption, it does
    // not un-write the history buffer.
    bool latch{};
    // The pre block's noise seed for the next frame: frames since the first one
    // or the last reset (FeatureState::seed per feature).
    uint32_t seed{};

    void destroy(nrvk::Context& ctx) {
        for (unsigned p = 0; p < 2; ++p)
            for (unsigned k = 0; k < kTemporalLevels; ++k) {
                if (luma_kernel[p][k].device) luma_kernel[p][k].destroy();
                if (flow_kernel[p][k].device) flow_kernel[p][k].destroy();
                ctx.destroy(luma[p][k]);
            }
        for (unsigned k = 0; k < kTemporalLevels; ++k) ctx.destroy(flow[k]);
        ctx.destroy(depth);
        if (pre.device) pre.destroy();
        if (post.device) post.destroy();
        if (post_grade.device) post_grade.destroy();
        if (post_grade_accel.device) post_grade_accel.destroy();
        for (unsigned c = 0; c < 2; ++c) {
            if (pre_pp[c].device) pre_pp[c].destroy();
            if (post_pp[c].device) post_pp[c].destroy();
            if (post_grade_pp[c].device) post_grade_pp[c].destroy();
            if (post16_pp[c].device) post16_pp[c].destroy();
            if (post16_grade_pp[c].device) post16_grade_pp[c].destroy();
            if (post_grade_accel_pp[c].device) post_grade_accel_pp[c].destroy();
            if (post16_grade_accel_pp[c].device) post16_grade_accel_pp[c].destroy();
        }
        if (history_b.handle) ctx.destroy(history_b);
        for (auto& v : vars)
            for (nrvk::Kernel* k : {&v.second.pre, &v.second.post, &v.second.post_grade, &v.second.post16,
                                    &v.second.post16_grade, &v.second.post_grade_accel, &v.second.post16_grade_accel})
                if (k->device) k->destroy();
        vars.clear();
        for (auto& e : extra) { e.sampler = VK_NULL_HANDLE; ctx.destroy(e); }   // (the sampler is history's)
        extra.clear();
        if (hpass.handle) ctx.destroy(hpass);
        // flow0_sampled aliases flow[0]; only its sampler is ours to free.
        if (motion_sampler) vkDestroySampler(ctx.device, motion_sampler, nullptr);
        if (motion_point_sampler) vkDestroySampler(ctx.device, motion_point_sampler, nullptr);
        ctx.destroy(history);
        ctx.destroy(params);
        ctx.destroy(pre_params);
    }
};

struct Runtime::Impl {
    NetworkModel network = NetworkModel::SilverAardwold;
    float post_blend_scale = kPostBlendScale;   // this network's blend_scale
    NrSession session;
    nrvk::Kernel alpha, mask_pre, mask_resolve;
    // The input copy (tex_in) and the answer image (surf0) when a frame first needs them (--lazy-images): until then
    // 1x1 stand-ins fill the descriptors. A frame sampled in place needs no input copy and one whose answer is stored
    // in place no answer image - most game frames (4K RGBA16F: 2 x 66 MB). NVIDIA's DLL makes its colour snapshot
    // on demand as well. The kernels' sets from before go to retired_pools (a recording in flight may hold them), the
    // stand-ins to retired_images; both with the runtime.
    std::vector<VkDescriptorPool> retired_pools;
    std::vector<nrvk::Context::Image> retired_images;
    // The noise table (NrSession::noise_buf) once frames keep seed 0: consecutive recordings whose pre block ran
    // seed 0 (the first after a reset is every feature's, so it takes two), and the table then made at the start
    // of the next recording - before its in-place sets, which bind t.pre_buffers. The stand-in to retired_buffers.
    uint32_t seed0_run{};
    bool want_noise{};
    std::vector<nrvk::Buffer> retired_buffers;
    void make_noise(VkCommandBuffer cmd) {
        auto& s = session;
        want_noise = false;
        if (s.noise_real || s.noise_jobs.empty() || !s.noise_fill.device) return;
        const nrvk::Buffer stand = s.noise_buf;
        nrvk::Buffer made = s.ctx.buffer(s.noise_bytes());
        s.noise_fill.retarget_buffer(stand.handle, made.handle, retired_pools);
        s.noise_buf = made;
        // after whatever the queue ran before reads binding 5 again, the fill, then its barrier (fill_noise)
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0,
                             nullptr, 0, nullptr);
        s.fill_noise(cmd);
        for (auto& kv : s.kern) kv.second.retarget_buffer(stand.handle, made.handle, retired_pools);
        auto& t = temporal;
        nrvk::Kernel* ks[] = {&mask_pre, &t.pre, &t.pre_pp[0], &t.pre_pp[1]};
        for (nrvk::Kernel* k : ks) k->retarget_buffer(stand.handle, made.handle, retired_pools);
        for (VkBuffer& b : t.pre_buffers) if (b == stand.handle) b = made.handle;
        retired_buffers.push_back(stand);
        s.noise_real = true;
        nr::logf("[nr] noise table made (%.1f MB): frames keep the network's seed 0", double(s.noise_bytes()) / 1e6);
    }
    void materialize(VkCommandBuffer cmd, bool want_tex_in, bool want_surf0) {
        auto& s = session;
        if (!(want_tex_in && !s.tex_in_real) && !(want_surf0 && !s.surf0_real)) return;
        const bool defer = s.ctx.defer_transitions;
        s.ctx.defer_transitions = true;   // inside a recording: the first transitions are recorded below, into cmd
        auto rebind = [&](nrvk::Context::Image& im, nrvk::Context::Image made) {
            const nrvk::Context::Image stand = im;
            im = made;
            for (auto& kv : s.kern) kv.second.retarget(stand, im, retired_pools);
            auto& t = temporal;
            nrvk::Kernel* ks[] = {&alpha, &mask_pre, &mask_resolve, &post_grade, &t.pre, &t.post, &t.post_grade,
                                  &t.pre_pp[0], &t.pre_pp[1], &t.post_pp[0], &t.post_pp[1],
                                  &t.post_grade_pp[0], &t.post_grade_pp[1], &t.post16_pp[0], &t.post16_pp[1],
                                  &t.post16_grade_pp[0], &t.post16_grade_pp[1], &post_grade_accel, &t.post_grade_accel,
                                  &t.post_grade_accel_pp[0], &t.post_grade_accel_pp[1], &t.post16_grade_accel_pp[0],
                                  &t.post16_grade_accel_pp[1]};
            for (nrvk::Kernel* k : ks) k->retarget(stand, im, retired_pools);
            for (auto& row : t.luma_kernel) for (auto& k : row) k.retarget(stand, im, retired_pools);
            retired_images.push_back(stand);
        };
        try {
            if (want_tex_in && !s.tex_in_real) {
                rebind(s.tex_in, s.real_tex_in());
                s.tex_in_real = true;
                nr::logf("[nr] input copy made (%ux%u): a frame not sampled in place", s.tex_in.w, s.tex_in.h);
            }
            if (want_surf0 && !s.surf0_real) {
                rebind(s.surf0, s.real_surf0());
                s.surf0_real = true;
                nr::logf("[nr] answer image made (%ux%u): an answer not stored in place", s.surf0.w, s.surf0.h);
            }
        } catch (...) { s.ctx.defer_transitions = defer; throw; }
        s.ctx.defer_transitions = defer;
        if (!s.ctx.pending.empty()) {
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
                                 0, nullptr, uint32_t(s.ctx.pending.size()), s.ctx.pending.data());
            s.ctx.pending.clear();
        }
    }
    // [Network] History Precision changed (Runtime::set_history_f16): history images in the other format, cleared,
    // every temporal kernel's set pointing at them (the sampled read of hist(c) in the [c] kernels, the storage write
    // of hist(c) in the post's [c ^ 1] ones), the old images retired. Each feature's own image goes too and every
    // history starts afresh (latch off): a switch is a cut, as a network switch is.
    bool switch_history(VkCommandBuffer cmd) {
        auto& t = temporal;
        auto& s = session;
        if (!t.enabled || !t.pingpong || t.hp || !t.h16_ok || t.h16 == t.h16_want) return false;
        drop_rotation();   // the images beyond the pair and their sets go; every feature starts afresh below
        const VkFormat fmt = t.h16_want ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R32G32B32A32_SFLOAT;
        nrvk::Context::Image old[2] = {t.history, t.history_b}, made[2];
        const bool defer = s.ctx.defer_transitions;
        s.ctx.defer_transitions = true;   // inside a recording: the first transitions go into cmd
        try {
            for (unsigned c = 0; c < 2; ++c) {
                made[c] = s.ctx.image(old[c].w, old[c].h, fmt, true);
                vkDestroySampler(s.ctx.device, made[c].sampler, nullptr);
                made[c].sampler = old[c].sampler;   // the LINEAR sampler the history is read with, now the new image's
                s.ctx.transition(made[c], VK_IMAGE_LAYOUT_GENERAL);
            }
        } catch (...) { s.ctx.defer_transitions = defer; throw; }
        s.ctx.defer_transitions = defer;
        if (!s.ctx.pending.empty()) {
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
                                 0, nullptr, uint32_t(s.ctx.pending.size()), s.ctx.pending.data());
            s.ctx.pending.clear();
        }
        const VkClearColorValue zero{};
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        for (unsigned c = 0; c < 2; ++c)
            vkCmdClearColorImage(cmd, made[c].handle, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT |
                           VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr,
                             0, nullptr);
        auto store = [](nrvk::Context::Image im) { im.sampler = VK_NULL_HANDLE; return im; };
        for (unsigned c = 0; c < 2; ++c) {
            nrvk::Kernel* reads[] = {&t.pre_pp[c], &t.post_pp[c], &t.post_grade_pp[c], &t.post16_pp[c],
                                     &t.post16_grade_pp[c], &t.post_grade_accel_pp[c], &t.post16_grade_accel_pp[c]};
            for (nrvk::Kernel* k : reads) k->retarget(old[c], made[c], retired_pools);
            nrvk::Kernel* writes[] = {&t.post_pp[c ^ 1u], &t.post_grade_pp[c ^ 1u], &t.post16_pp[c ^ 1u],
                                      &t.post16_grade_pp[c ^ 1u], &t.post_grade_accel_pp[c ^ 1u],
                                      &t.post16_grade_accel_pp[c ^ 1u]};
            for (nrvk::Kernel* k : writes) k->retarget(store(old[c]), store(made[c]), retired_pools);
        }
        t.history = made[0];
        t.history_b = made[1];
        t.hist_store[0] = store(made[0]);
        t.hist_store[1] = store(made[1]);
        for (unsigned c = 0; c < 2; ++c) {
            old[c].sampler = VK_NULL_HANDLE;   // the new image's now
            retiring.emplace_back(old[c], recordings + kRetireAfter, gpu_uses);
        }
        for (auto& f : features) {
            if (f.second.history.handle) retiring.emplace_back(f.second.history, recordings + kRetireAfter, gpu_uses);
            f.second.history = {};
            f.second.cleared = false;
            f.second.latch = false;
        }
        t.latch = false;
        t.h16 = t.h16_want;
        nr::logf("[nr] history images %s ([Network] History Precision %s): the history starts afresh",
                 t.h16 ? "RGBA16F" : "RGBA32F", t.h16 ? "16" : "32");
        return true;
    }
    // Tag history with its input domain, per feature. A global counter would reset alternating layers that use
    // different encodings even when neither layer's settings changed.
    struct InputDomain {
        bool valid{};
        uint32_t reversible{};
        bool operator==(const InputDomain& o) const { return valid && o.valid && reversible == o.reversible; }
    } input_single{};
    // The pre block's noise seed on frames without a motion source (Runtime::record, Controls::noise_every_frame):
    // the DLL's counter moves on every launch whatever the motion vectors (FUN_180060cf0 copies +0xc8 into the
    // packet and increments it), and Reset zeroes it (FUN_1800616e0).
    uint32_t plain_seed{};
    // The network's extent: the frame's (mw x mh = width x height).
    uint32_t mw{}, mh{};
    // Why this runtime runs another network than it was asked for ("" when it runs the one asked for).
    std::string network_note;
    // The resize path: this runtime's images in a network memory's heap (nrvk::ImageHeap), when built inside a
    // recording; stale once another runtime took the same region (Runtime::stale).
    std::shared_ptr<nrvk::ImageHeap> heap;
    uint32_t heap_region{};
    uint64_t heap_gen{};
    // The resize path (Runtime::share_for): the build's arguments without the source extent, its working extent
    // (the native plan's padded one) and Model Resolution.
    std::vector<std::string> share_arguments;
    uint32_t work_w{}, work_h{};
    // ---- [Reuse] Every N + Split (RuntimeConfig::reuse, Controls::reuse_every) -------------------------------------
    //
    // After a network run: `reuse_edit` = its answer - what it was shown (RGBA16F, model extent). On a frame that
    // carries it: the motion since the edit's frame is accumulated in `reuse_acc` (RG32F at the motion field's extent,
    // uv units; two images, the step reads the previous one at other pixels), the fade's measure taken
    // (runtime_reuse_stat_max / stat) and the answer rebuilt from this frame's own `tex_in` plus the warped edit. One
    // state per runtime: it belongs to the first feature that used it; others run the network as usual.
    bool reuse{};
    nrvk::Context::Image reuse_edit{}, reuse_acc[2]{};
    nrvk::Kernel reuse_store, reuse_motion[2], reuse_stat_max[2], reuse_stat[2], reuse_warp[2];
    nrvk::Buffer reuse_stat_buffer{};   // word 0: the accumulated motion's largest length, word 1: its mean (the fade's)
    bool reuse_have{};              // an edit is stored
    uint32_t reuse_since{};         // frames that carried it since it was made
    uint32_t reuse_acc_cur{};       // which accumulator holds the latest accumulation
    uint64_t reuse_feature{};       // the feature that owns the stored edit
    bool reuse_owned{};
    uint64_t reuse_ran{}, reuse_carried{};
    // The carried-frame fixes (runtime_reuse_warp_fix.comp; missing: none of them, said once): the stored edit's frame's
    // depth and input colour, kept where the edit is stored, and the frame the edit's input belongs to.
    nrvk::Kernel reuse_warp_fix[2];
    nrvk::Context::Image reuse_dep{}, reuse_src{};
    bool reuse_dep_ok{}, reuse_fix_said{};
    // Blend (Controls::reuse_blend): the previous edit's copy and the store that mixes it in
    nrvk::Kernel reuse_store_blend;
    nrvk::Context::Image reuse_carry{};
    // Snap: the guided filter's passes and its cell images (4x4 cells of the network's extent)
    nrvk::Kernel reuse_snap_prep, reuse_snap_coef, reuse_snap_mean, reuse_snap_apply;
    nrvk::Context::Image reuse_snap_img[6]{};
    uint32_t reuse_snap_cw{}, reuse_snap_ch{};
    // cut drop: the detector (runtime_reuse_cut_terms + _sum; words 2-4 of the stat buffer) on a half-size luma grid
    nrvk::Kernel reuse_cut_terms[2], reuse_cut_sum;
    nrvk::Buffer reuse_cut_tbuf{};
    nrvk::Context::Image reuse_cut_luma[2]{};
    bool reuse_cut_have{};
    uint32_t reuse_cut_k{}, reuse_cut_seen{};
    uint64_t reuse_cuts{};
    int64_t reuse_edit_from = -1;
    // Split (Controls::reuse_split): a cycle runs the input of one frame - its capture: the network's input image,
    // the motion field, depth when the network reads it, the parameters and the noise seed - through the network in
    // `n` parts on `n` consecutive frames, one part per frame; the last part stores the edit, the motion of the frames
    // since the capture (kept in `ring`) is replayed into the accumulator and that frame's own picture is rebuilt from
    // it. The frames of a cycle show the previous edit. The images are made at the first split frame (outside the
    // image heap).
    static constexpr int kSplitRing = 9;
    // dep_ok: dep[] holds the capture's depth for Disocclusion; hg: its motion field is the motion back to the previous run's
    // input frame and its gate is open (Controls::reuse_history_gate)
    struct SplitSlot { int64_t frame = -1; uint32_t seed = 0; float params[12] = {}; bool aligned = false, dep_ok = false, hg = false; };
    struct SplitState {
        bool made = false, laid = false;
        nrvk::Context::Image col[2]{}, flow[2]{}, dep[2]{}, live_col{}, live_flow{}, ring[kSplitRing]{};
        SplitSlot slot[2];
        int64_t frame = -1;                 // frames of the owning feature with reuse
        bool active = false; int cs = -1, j = 0, n = 0;
        int pending = -1;                   // a capture whose cycle has not started
        int64_t next_slot = 0;              // the first frame a cycle may start on
        int ring_n = 0;                     // motion fields kept: frames capture + 1 ..
        uint64_t last_serial = 0;
        int64_t ideal = -1;                 // Split off with Phase: the next scheduled network frame
        int64_t last_aligned = -100;        // the last frame Phase could align to
        std::map<int, std::vector<uint32_t>> cuts;
        uint64_t cycles{}, dropped{}, whole{}, waits{}, aligned{};
        int last_parts = 0;
        bool off = false;                   // another runtime used this network memory between two parts
    } split;
    // The post block restores the frame's alpha (and the 8-bit rounding) in its
    // own store, so the alpha pass is skipped: native compose, one pass, no
    // Model Resolution - there the answer is the post block's output as it is.
    bool post_alpha{};
    std::map<uint64_t, uint32_t> plain_seeds;
    bool unnamed_temporal_used{};
    // ---- what the pass costs, measured on the GPU ----------------------------
    //
    // A timestamp pair around everything `record_all` puts in the caller's
    // command buffer. A **ring** of them, read several recordings behind and
    // never with the WAIT bit: the point of the number is to be free to ask for,
    // and a query that is still in flight must not stall the render thread that
    // is asking. `timing_ok` is false on a queue family with no timestamp bits,
    // and then every accessor answers zero rather than a wrong number.
    static constexpr uint32_t kTimingSlots = 4;
    VkQueryPool timing{};
    bool timing_ok{};
    double timestamp_ns{};       // VkPhysicalDeviceLimits::timestampPeriod
    uint32_t timing_slot{};      // the slot the next recording writes
    uint64_t timings_recorded{};
    float gpu_ms{}, gpu_ms_avg{};
    // Each pass's network is timed too: a pair around its dispatches, after the pair for the
    // whole. network_ms is their sum, the rest of gpu_ms is the route's own work (input,
    // enlargement and composition, copies).
    bool split_timing{};
    uint32_t timing_stride{2};             // queries per slot: 2 + 2 for the network
    uint32_t slot_passes[kTimingSlots]{};  // passes timed in each slot
    float net_ms{}, net_ms_avg{};
    // Read the oldest slot in the ring, if its recording has finished. Called
    // once per recording, from the thread that records.
    void read_timing() {
        if (!timing_ok || timings_recorded <= kTimingSlots) return;
        const uint32_t oldest = timing_slot;   // the next to be overwritten
        const uint32_t n = 2 + 2 * slot_passes[oldest];
        uint64_t stamps[4] = {};   // the recording's pair, the network's pair
        if (n > sizeof stamps / sizeof stamps[0]) return;
        if (vkGetQueryPoolResults(session.ctx.device, timing, oldest * timing_stride, n, n * sizeof(uint64_t), stamps,
                                  sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
            return;   // VK_NOT_READY: still running, ask again next frame
        if (stamps[1] <= stamps[0]) return;
        gpu_ms = float(double(stamps[1] - stamps[0]) * timestamp_ns / 1e6);
        if (slot_passes[oldest]) {
            uint64_t net = 0;
            for (uint32_t p = 0; p < slot_passes[oldest]; ++p)
                if (stamps[3 + 2 * p] > stamps[2 + 2 * p]) net += stamps[3 + 2 * p] - stamps[2 + 2 * p];
            net_ms = float(double(net) * timestamp_ns / 1e6);
            net_ms_avg = net_ms_avg > 0.0f ? net_ms_avg + (net_ms - net_ms_avg) * 0.1f : net_ms;
        }
        if (std::getenv("NR_LAYER_TIMING_DIAG"))
            for (uint32_t p = 0; p < slot_passes[oldest]; ++p)
                nr::logf("[nr] timing runtime %p pass %u total %llu %llu network %llu %llu ns %.6f",
                         static_cast<void*>(this), p, (unsigned long long)stamps[0], (unsigned long long)stamps[1],
                         (unsigned long long)stamps[2 + 2 * p], (unsigned long long)stamps[3 + 2 * p], timestamp_ns);
        // A plain exponential average. Ten frames is enough to stop the last
        // digit dancing and short enough that a resolution change shows up
        // immediately rather than being dragged in from before it.
        gpu_ms_avg = gpu_ms_avg > 0.0f ? gpu_ms_avg + (gpu_ms - gpu_ms_avg) * 0.1f : gpu_ms;
    }
    // ---- one temporal state per feature -------------------------------------
    //
    // NVIDIA's DLL gives every NGX feature its own object, and OptiScaler builds
    // on that: one feature per model pass, features at two extents alive at
    // once, features destroyed and rebuilt whenever a control moves. What makes
    // a feature independent is its temporal state and nothing else - the
    // weights, the pipelines and the activation arena are properties of the
    // network and the extent, not of the handle.
    //
    // A feature keeps one history image per active pass, the first-frame
    // latch and the estimator's parity. `temporal.history` stays the image the
    // pre/post descriptor sets are baked against - it is the *bound* history -
    // and a feature's own image is copied into it on the way in and back out on
    // the way out, but only when the bound feature actually changes. With one
    // feature, which is every caller that does not use this, nothing is copied
    // and the recording is byte-identical to what it always was.
    struct FeatureState {
        nrvk::Context::Image history{};
        std::vector<nrvk::Context::Image> estimator_luma;
        bool estimated_previous{};
        bool latch{};
        uint32_t parity{};
        bool cleared{};
        InputDomain input{};   // the encoding its history was made under
        uint32_t seed{};       // Temporal::seed
        int slot{-1};          // the history image holding its last frame (Temporal::hist), -1 none yet
    };
    std::map<uint64_t, FeatureState> features;
    // A feature's own history image is made when it first has to leave the bound history (another feature binds
    // over it) - never while it is the only one, which is every single-layer caller: there it would only hold the
    // zeros its first frame starts from (4K: a whole RGBA16F image). A feature without one has never been
    // swapped out, so binding it means starting from zeros (record_all clears the bound history).
    FeatureState make_feature() { return FeatureState{}; }
    void ensure_history(FeatureState& f) {
        if (f.history.handle) return;
        const auto& h = temporal.history;
        f.history = session.ctx.image(h.w, h.h, h.format, true, false);
        f.cleared = false;   // still UNDEFINED: record_all brings it to GENERAL before its first copy
    }
    uint64_t bound_feature{};
    // Frame reuse: each feature's last recording's history slots (read, written); the history weight hook
    std::map<uint64_t, std::pair<uint32_t, uint32_t>> slot_pairs;
    Runtime::HistoryWeightHook weight_hook;
    // History rotation (Temporal::extra): on for the one-pass ping-pong history (the product's), off for the
    // research NR_HPASS path, which keeps the copies.
    bool rotation() const { return temporal.pingpong && !temporal.hp; }
    bool slot_taken(uint32_t i, const FeatureState* except) const {
        for (const auto& f : features) if (&f.second != except && f.second.slot == int(i)) return true;
        return false;
    }
    // A free image other than `not_this`, preferring `want`; made (UNDEFINED -> GENERAL in cmd) when none is free.
    uint32_t free_slot(VkCommandBuffer cmd, const FeatureState* fs, uint32_t want, uint32_t not_this) {
        auto& t = temporal;
        if (want < t.hist_count() && want != not_this && !slot_taken(want, fs)) return want;
        for (uint32_t i = 0; i < t.hist_count(); ++i)
            if (i != not_this && !slot_taken(i, fs)) return i;
        nrvk::Context::Image im = session.ctx.image(t.history.w, t.history.h, t.history.format, true, false);
        vkDestroySampler(session.ctx.device, im.sampler, nullptr);
        im.sampler = t.history.sampler;   // LINEAR, history's (borrowed)
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = im.handle; b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
                             0, nullptr, 1, &b);
        im.layout = VK_IMAGE_LAYOUT_GENERAL;
        t.extra.push_back(im);
        return t.hist_count() - 1u;
    }
    // This recording's history pair for feature `fs` (null: the unnamed caller, hist(hcur) / hist(hcur ^ 1)).
    void select_history(VkCommandBuffer cmd, FeatureState* fs) {
        auto& t = temporal;
        if (!rotation() || !fs) { t.hread = t.hcur; t.hwrite = t.hcur ^ 1u; t.hfresh = false; return; }
        t.hfresh = fs->slot < 0;
        // a feature without history takes hist(hcur) when it is free, as the bound history it used to clear
        t.hread = t.hfresh ? free_slot(cmd, fs, t.hcur, ~0u) : uint32_t(fs->slot);
        t.hwrite = free_slot(cmd, fs, t.hread < 2u ? t.hread ^ 1u : ~0u, t.hread);
        if (!(t.hread < 2u && t.hwrite == (t.hread ^ 1u))) variant(t.hread, t.hwrite);
    }
    // pre_pp / post_pp for a pair other than (0, 1) and (1, 0): copies of pre_pp[0] / post*_pp[0] with the history
    // read (hist(0)) and write (hist_store[1]) bindings pointing at hist(r) / hist(w).
    static void clone_kernel(const nrvk::Kernel& base, nrvk::Kernel& out,
                             const std::vector<std::pair<VkImageView, nrvk::Context::Image>>& changes) {
        out = base;
        out.pool = VK_NULL_HANDLE; out.set = VK_NULL_HANDLE;
        VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dpi.maxSets = 1; dpi.poolSizeCount = uint32_t(base.pool_sizes.size()); dpi.pPoolSizes = base.pool_sizes.data();
        NRVK_CHECK(vkCreateDescriptorPool(base.device, &dpi, nullptr, &out.pool));
        VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dai.descriptorPool = out.pool; dai.descriptorSetCount = 1; dai.pSetLayouts = &base.dsl;
        NRVK_CHECK(vkAllocateDescriptorSets(base.device, &dai, &out.set));
        std::vector<VkCopyDescriptorSet> copies(base.binding_ids.size());
        for (size_t b = 0; b < base.binding_ids.size(); ++b) {
            copies[b] = {VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET};
            copies[b].srcSet = base.set; copies[b].srcBinding = base.binding_ids[b];
            copies[b].dstSet = out.set; copies[b].dstBinding = base.binding_ids[b];
            copies[b].descriptorCount = 1;
        }
        vkUpdateDescriptorSets(base.device, 0, nullptr, uint32_t(copies.size()), copies.data());
        std::vector<VkDescriptorImageInfo> infos(base.image_views.size());
        std::vector<VkWriteDescriptorSet> w;
        for (uint32_t i = 0; i < uint32_t(base.image_views.size()); ++i)
            for (const auto& ch : changes)
                if (base.image_views[i] == ch.first) {
                    infos[i] = {ch.second.sampler, ch.second.view, VK_IMAGE_LAYOUT_GENERAL};
                    out.image_views[i] = ch.second.view;
                    VkWriteDescriptorSet x{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                    x.dstSet = out.set; x.dstBinding = base.buffer_bindings + i; x.descriptorCount = 1;
                    x.descriptorType = ch.second.sampler ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                                                         : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                    x.pImageInfo = &infos[i];
                    w.push_back(x);
                    break;
                }
        vkUpdateDescriptorSets(base.device, uint32_t(w.size()), w.data(), 0, nullptr);
    }
    Temporal::Var& variant(uint32_t r, uint32_t w) {
        auto& t = temporal;
        auto it = t.vars.find({r, w});
        if (it != t.vars.end()) return it->second;
        Temporal::Var& v = t.vars[{r, w}];
        nrvk::Context::Image rd = t.hist(r), wr = t.hist(w);
        wr.sampler = VK_NULL_HANDLE;   // the storage view the post writes
        const VkImageView read0 = t.hist(0).view, write1 = t.hist(1).view;
        const std::vector<std::pair<VkImageView, nrvk::Context::Image>> pre_ch{{read0, rd}};
        clone_kernel(t.pre_pp[0], v.pre, pre_ch);
        // post_pp[0]: hist(0) sampled (read), hist(1) storage (write) - matched by view and kind
        const auto post = [&](const nrvk::Kernel& base, nrvk::Kernel& out) {
            if (!base.device) return;
            clone_kernel(base, out, {{read0, rd}});
            // the write binding: the storage descriptor showing hist(1)'s view (after the read was moved, a read of
            // hist(1) - r == 1 - shows hist(1)'s view too: only the storage one is the write)
            std::vector<VkDescriptorImageInfo> one(1, VkDescriptorImageInfo{VK_NULL_HANDLE, wr.view, VK_IMAGE_LAYOUT_GENERAL});
            for (uint32_t i = 0; i < uint32_t(base.image_views.size()); ++i) {
                if (base.image_views[i] != write1) continue;
                VkWriteDescriptorSet x{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                x.dstSet = out.set; x.dstBinding = base.buffer_bindings + i; x.descriptorCount = 1;
                x.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; x.pImageInfo = one.data();
                vkUpdateDescriptorSets(base.device, 1, &x, 0, nullptr);
                out.image_views[i] = wr.view;
            }
        };
        post(t.post_pp[0], v.post);
        post(t.post_grade_pp[0], v.post_grade);
        post(t.post16_pp[0], v.post16);
        post(t.post16_grade_pp[0], v.post16_grade);
        post(t.post_grade_accel_pp[0], v.post_grade_accel);
        post(t.post16_grade_accel_pp[0], v.post16_grade_accel);
        return v;
    }
    const nrvk::Kernel& pre_for(uint32_t r, uint32_t w) {
        auto& t = temporal;
        return r < 2u && (!rotation() || w == (r ^ 1u)) ? t.pre_pp[r] : variant(r, w).pre;
    }
    nrvk::Kernel& post_for(uint32_t r, uint32_t w, bool h16) {
        auto& t = temporal;
        if (r < 2u && (!rotation() || w == (r ^ 1u))) return h16 ? t.post16_pp[r] : t.post_pp[r];
        Temporal::Var& v = variant(r, w);
        return h16 ? v.post16 : v.post;
    }
    // The grade twin of a post kernel post_for returned (null: none).
    nrvk::Kernel* grade_of(const nrvk::Kernel* k) {
        auto& t = temporal;
        for (unsigned c = 0; c < 2; ++c) {
            if (k == &t.post_pp[c]) return &t.post_grade_pp[c];
            if (k == &t.post16_pp[c]) return &t.post16_grade_pp[c];
        }
        for (auto& v : t.vars) {
            if (k == &v.second.post) return &v.second.post_grade;
            if (k == &v.second.post16) return &v.second.post16_grade;
        }
        return nullptr;
    }
    // The closed-form twin of a grade kernel ([Network] Style Grade Acceleration), when it was built; else g itself.
    const nrvk::Kernel* accel_of(const nrvk::Kernel* g) {
        auto& t = temporal;
        const nrvk::Kernel* a = nullptr;
        if (g == &post_grade) a = &post_grade_accel;
        else if (g == &t.post_grade) a = &t.post_grade_accel;
        for (unsigned c = 0; c < 2 && !a; ++c) {
            if (g == &t.post_grade_pp[c]) a = &t.post_grade_accel_pp[c];
            if (g == &t.post16_grade_pp[c]) a = &t.post16_grade_accel_pp[c];
        }
        for (auto& v : t.vars) {
            if (a) break;
            if (g == &v.second.post_grade) a = &v.second.post_grade_accel;
            if (g == &v.second.post16_grade) a = &v.second.post16_grade_accel;
        }
        return a && a->device ? a : g;
    }
    // The history images and sets beyond the pair, all at once (a precision switch).
    void drop_rotation() {
        auto& t = temporal;
        for (auto& v : t.vars)
            for (nrvk::Kernel* k : {&v.second.pre, &v.second.post, &v.second.post_grade, &v.second.post16,
                                    &v.second.post16_grade, &v.second.post_grade_accel, &v.second.post16_grade_accel})
                if (k->pool) { retired_pools.push_back(k->pool); k->pool = VK_NULL_HANDLE; k->set = VK_NULL_HANDLE; k->shared.reset(); }
        t.vars.clear();
        for (auto& e : t.extra) { e.sampler = VK_NULL_HANDLE; retiring.emplace_back(e, recordings + kRetireAfter, gpu_uses); }
        t.extra.clear();
        for (auto& f : features) f.second.slot = -1;
    }
    // Released features, and the recording count at which their images may be
    // destroyed. Never a wait: the render thread that releases a feature must
    // not block on the GPU, and OptiScaler has already parked the feature for 32
    // evaluates before it gets here (DlssNr_Dx12.cpp ParkNrFeature).
    static constexpr uint64_t kRetireAfter = 64;
    struct Retiring { nrvk::Context::Image first; uint64_t second; nr::gpu::Uses uses;
        Retiring(nrvk::Context::Image im, uint64_t at, const nr::gpu::Uses& u) : first(im), second(at), uses(u) {} };
    nr::gpu::Uses gpu_uses;
    std::vector<Retiring> retiring;
    uint64_t recordings{};
    // A runtime built inside a recording (RuntimeConfig::deferred): its images' first layout transitions as the first
    // recording made them, kept to make again when a recording is dropped (drop_history).
    std::vector<VkImageMemoryBarrier> first_transitions;
    nrvk::Context::Image mask_image;
    nrvk::Buffer mask_rect;
    // the plain path's pre and post (the graph's own pipelines), for sampling the
    // caller's colour in place without the temporal path (Impl::DirectSrc, plain sets).
    const nrvk::Kernel* plain_pre{};
    const nrvk::Kernel* plain_post{};
    const nrvk::Kernel* original_pre{};
    // The post block with the Style grade (g_fswinimagepost32_grade.spv, NR_STYLE_GRADE): dispatched in place of
    // the graph's fswinimagepost32 for a pass whose Style is Natural or Cinematic, so Standard runs the pipeline
    // without the grade's code. `graph_post` is the graph's own; no grade when the shader folder has none.
    const nrvk::Kernel* graph_post{};
    nrvk::Kernel post_grade;
    bool style_grade{};
    // [Network] Style Grade (Runtime::set_style_grade): false = the post block without the grade, as 0.0.6 ran it
    bool style_grade_on{true};
    // The grade in closed form (g_fswinimagepost32_grade_accel.spv and the temporal *_grade_accel twins, built when the
    // folder has them: style_grade_accel); [Network] Style Grade Acceleration (Runtime::set_style_grade_acceleration):
    // true (default) dispatches them for Natural / Cinematic, false the table form (*_grade.spv) as before.
    nrvk::Kernel post_grade_accel;
    bool style_grade_accel{};
    bool style_grade_accel_on{true};
    int grade_form_said{};   // the grade's form last said in the log (1 step by step, 2 closed form)
    nrvk::Context::Image encoded;
    // An 8-bit frame: the answer is rounded as frame_image.py does before the
    // format-converting blit (alpha pass or the post block's store).
    bool round_u8{};
    Transfer transfer{Transfer::Identical};
    // The network's input image is in the frame's own format (its UNORM twin
    // for *_SRGB) and a plain copy fills it; see the graph's --tex-in-format.
    bool direct_in{};
#if NR_INT4
    bool int4{};   // CC_SILVER_AARDWOLD_OPTIMIZED's int4 layers (Runtime::int4)
#endif
    int layers{};  // an optimized network's level (Runtime::layers)
    bool small_fp8_optimized{};   // CC_SMALL_FP8_OPTIMIZED (Runtime::experimental)
    bool small_fp8_performance{};   // it at Performance or Ultra Performance (CC_SMALL_FP8_OPTIMIZED-performance/)
    bool small_fp8_ultra{};   // it at Ultra Performance (Runtime::layers: kLayersUltra; CC_SMALL_FP8_OPTIMIZED-ultra/)
    bool silver_aardwold_optimized{};   // CC_SILVER_AARDWOLD_OPTIMIZED (Runtime::optimized)
    // The post block stores into an image in the frame's (UNORM) format and the
    // write-back is a copy; see the graph's --out0-format.
    bool direct_out{};
    // The engine path with one pass, native compose and ping-pong history can
    // sample the caller's colour and depth in place: the pre and post blocks
    // only sample them (texel centres, the same samplers), so a view of the
    // caller's image gives the values the copy into our own image gave, and
    // the copies go.
    //
    // **The views are made every frame, from the image handed over that frame,
    // and never looked up by handle.** A game (OptiScaler, toggling its NR
    // mode) destroys and recreates these resources, and the driver hands the
    // same VkImage value back for a new image - a cached view keyed by handle
    // then samples memory the old image no longer owns (in game: vertical
    // bands of another frame). Each recording takes the next slot of a ring
    // and retires what that slot held kRetireAfter + 2 recordings ago, the
    // rule the retired feature histories already live by.
    //
    // The same slots carry the game's motion vectors (mview), which the pre
    // and post blocks sample in place whenever the frame allows it, whether or
    // not the colour is: the original reads them per pixel at full resolution,
    // and the estimator's quarter-resolution field they used to be blitted into
    // blended foreground and background vectors at every silhouette and left the
    // five-tap depth choice a quarter of a texel to work with.
    struct DirectSrc { nr::gpu::Ticket gpu;
        VkImageView cview{}, dview{}, mview{}, tview{};
        VkDescriptorPool pool{};
        VkDescriptorSet pre[2]{}, post[2]{};
        // the post block stores into the caller's image through cview
        // (a storage descriptor) and the write-back copy goes.
        bool store{};
    };
    std::vector<DirectSrc> direct_ring;
    bool direct_src_failed{}, direct_src_logged{};
    bool motion_src_failed{}, motion_src_logged{};
    // Formats whose sampled view filters linearly (the motion sampler is linear).
    std::map<VkFormat, bool> linear_ok;
    bool filters_linearly(VkFormat f) {
        auto it = linear_ok.find(f);
        if (it != linear_ok.end()) return it->second;
        VkFormatProperties fp{};
        vkGetPhysicalDeviceFormatProperties(session.ctx.physical, f, &fp);
        const bool ok = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
        linear_ok[f] = ok;
        return ok;
    }
    // A depth/stencil depth buffer is read through a depth-aspect view by
    // runtime_depth.comp (see there). The view is over the caller's image and
    // made per recording, in a ring retired like DirectSrc's.
    nrvk::Kernel depth_copy;
    struct DepthSrc { VkImageView view{}; VkDescriptorPool pool{}; };
    std::vector<DepthSrc> depth_ring;
    bool depth_src_failed{}, depth_src_logged{};
    bool depth_unread{};   // this recording's depth/stencil buffer could not be read
    bool motion_without_depth{};   // [Network] Motion Without Depth: the pre block ignores the depth, as the DLL
    VkDescriptorSet depth_source(VkImage image, VkFormat format) {
        if (depth_src_failed || !depth_copy.device) return VK_NULL_HANDLE;
        auto& t = temporal;
        const VkDevice dev = session.ctx.device;
        if (depth_ring.empty()) depth_ring.resize(size_t(kRetireAfter) + 2);
        DepthSrc& d = depth_ring[size_t(recordings % depth_ring.size())];
        if (d.view) { vkDestroyImageView(dev, d.view, nullptr); d.view = VK_NULL_HANDLE; }
        bool ok = true;
        if (!d.pool) {
            const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1},
                                                  {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1}};
            VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
            pi.maxSets = 1; pi.poolSizeCount = 2; pi.pPoolSizes = sizes;
            ok = vkCreateDescriptorPool(dev, &pi, nullptr, &d.pool) == VK_SUCCESS;
        } else {
            ok = vkResetDescriptorPool(dev, d.pool, 0) == VK_SUCCESS;
        }
        if (ok) {
            VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            vi.image = image; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = format;
            vi.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
            ok = vkCreateImageView(dev, &vi, nullptr, &d.view) == VK_SUCCESS;
        }
        VkDescriptorSet set = VK_NULL_HANDLE;
        if (ok) {
            nrvk::Context::Image src = t.depth;           // its sampler; texelFetch ignores filtering
            src.handle = image; src.view = d.view; src.layout = VK_IMAGE_LAYOUT_GENERAL;
            nrvk::Context::Image dst = t.depth;
            dst.sampler = VK_NULL_HANDLE;                  // the storage alias
            set = kernel_set(dev, d.pool, depth_copy, {}, {&src, &dst});
            ok = set != VK_NULL_HANDLE;
        }
        if (!ok) {
            if (d.view) { vkDestroyImageView(dev, d.view, nullptr); d.view = VK_NULL_HANDLE; }
            depth_src_failed = true;
            nr::logf("[nr] the depth/stencil depth buffer could not be read (VkFormat %u); running without depth",
                     unsigned(format));
            return VK_NULL_HANDLE;
        }
        if (!depth_src_logged) {
            depth_src_logged = true;
            nr::logf("[nr] depth read from a depth/stencil buffer (VkFormat %u)", unsigned(format));
        }
        return set;
    }
    void direct_slot_release(DirectSrc& d) {
        const VkDevice dev = session.ctx.device;
        if (d.cview) vkDestroyImageView(dev, d.cview, nullptr);
        if (d.dview) vkDestroyImageView(dev, d.dview, nullptr);
        if (d.mview) vkDestroyImageView(dev, d.mview, nullptr);
        if (d.tview) vkDestroyImageView(dev, d.tview, nullptr);
        d.cview = d.dview = d.mview = d.tview = VK_NULL_HANDLE;
        d.pre[0] = d.pre[1] = d.post[0] = d.post[1] = VK_NULL_HANDLE;
        d.store = false;
    }
    // Any of colour (with its depth) and motion may be null: that one is our
    // own image, bound as in the sets made at creation.
    const DirectSrc* direct_source(VkImage colour, VkFormat format, VkImage depth, VkImage motion,
                                   VkFormat mformat, uint32_t c, uint32_t cw, bool store = false,
                                   VkImage target = VK_NULL_HANDLE, bool plain = false) {
        if (!colour && !motion) return nullptr;
        auto& s = session; auto& t = temporal;
        const VkDevice dev = s.ctx.device;
        if (direct_ring.empty()) direct_ring.resize(size_t(kRetireAfter) + 2);
        DirectSrc& d = nr::gpu::slot(direct_ring, size_t(recordings % direct_ring.size()));
        direct_slot_release(d);
        d.gpu = nr::gpu::current();
        auto view = [&](VkImage im, VkFormat f, VkImageView* out) {
            VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            vi.image = im; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = f;
            vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            return vkCreateImageView(dev, &vi, nullptr, out) == VK_SUCCESS;
        };
        bool ok = true;
        if (!d.pool) {
            const VkDescriptorPoolSize sizes[] = {
                {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 16},
                {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 8}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 4}};
            VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
            pi.maxSets = 2; pi.poolSizeCount = 3; pi.pPoolSizes = sizes;
            ok = vkCreateDescriptorPool(dev, &pi, nullptr, &d.pool) == VK_SUCCESS;
        } else {
            ok = vkResetDescriptorPool(dev, d.pool, 0) == VK_SUCCESS;
        }
        const bool colour_ok = ok && (!colour || (view(colour, format, &d.cview) &&
                                                  (!depth || view(depth, VK_FORMAT_R32_SFLOAT, &d.dview))));
        const bool motion_ok = ok && (!motion || view(motion, mformat, &d.mview));
        ok = colour_ok && motion_ok && (!(colour && store && target) || view(target, format, &d.tview));
        if (ok) {
            // The caller's images, with our own samplers, in GENERAL; this
            // frame's history parity only.
            nrvk::Context::Image cim = s.tex_in, dim = t.depth, mim = t.flow0_sampled;
            if (colour) { cim.handle = colour; cim.view = d.cview; cim.layout = VK_IMAGE_LAYOUT_GENERAL; }
            if (depth) { dim.handle = depth; dim.view = d.dview; dim.layout = VK_IMAGE_LAYOUT_GENERAL; }
            if (motion) {
                mim.handle = motion; mim.view = d.mview; mim.layout = VK_IMAGE_LAYOUT_GENERAL;
                if (t.motion_point_sampler) mim.sampler = t.motion_point_sampler;   // RuntimeConfig::motion_point
            }
            nrvk::Context::Image surf0 = s.surf0;
            // the answer straight into the caller's image (same format as our own
            // answer image, storage usage): the post samples its own pixel's centre with
            // a NEAREST sampler before it stores that pixel, so nothing reads a stored texel.
            if (colour && store) {
                surf0.handle = target ? target : colour; surf0.view = target ? d.tview : d.cview;
                surf0.layout = VK_IMAGE_LAYOUT_GENERAL; surf0.sampler = VK_NULL_HANDLE; d.store = true;
            }
            if (plain) {
                // The graph's own pre and post: the buffers and images they were created with
                // (nr_graph.cpp), the caller's colour for tex_in.
                const VkBuffer a = s.act.handle, w = s.wgt.handle;
                nrvk::Context::Image surf1 = s.surf1;
                d.pre[0] = kernel_set(dev, d.pool, *plain_pre, {a, a, w, w, w, s.noise_buf.handle}, {&cim});
                d.post[0] = kernel_set(dev, d.pool, *plain_post, {a, a, w, w, w}, {&surf0, &surf1, &cim});
                ok = d.pre[0] && d.post[0];
            } else {
            // One pass: this parity's ping-pong pre and post. More (no ping-pong, `c` 0): the pre and post
            // every pass runs, the model's write going to surf1 as in their own sets.
            // this recording's history pair (c read, cw written; Temporal::hread / hwrite), its sets in [0]
            const nrvk::Kernel& pre_k = t.pingpong ? pre_for(c, cw) : t.pre;
            const nrvk::Kernel& post_k = t.pingpong ? post_for(c, cw, false) : t.post;
            nrvk::Context::Image surf1 = s.surf1;
            nrvk::Context::Image hw = t.pingpong ? t.hist(cw) : surf1;
            hw.sampler = t.pingpong ? VK_NULL_HANDLE : hw.sampler;
            nrvk::Context::Image* written = t.pingpong ? &hw : &surf1;
            d.pre[0] = t.hp ? kernel_set(dev, d.pool, pre_k, t.pre_buffers, {&cim, &mim, &t.hist(c), &dim, &t.hpass})
                            : kernel_set(dev, d.pool, pre_k, t.pre_buffers, {&cim, &mim, &t.hist(c), &dim});
            d.post[0] = t.hp ? kernel_set(dev, d.pool, post_k, t.post_buffers,
                                          {&surf0, written, &cim, &mim, &t.hist(c), &t.hpass})
                             : kernel_set(dev, d.pool, post_k, t.post_buffers,
                                          {&surf0, written, &cim, &mim, &t.hist(c)});
            ok = d.pre[0] && d.post[0];
            }
        }
        if (!ok) {
            direct_slot_release(d);
        d.gpu = nr::gpu::current();
            // Whichever view could not be made stops being tried; a set that
            // could not be written (both views made) stops both.
            if (colour && (!colour_ok || motion_ok)) direct_src_failed = true;
            if (motion && (!motion_ok || colour_ok)) motion_src_failed = true;
            nr::logf("[nr] sampling the caller's %s in place failed; copying instead",
                     colour && motion ? "colour and motion vectors" : colour ? "colour" : "motion vectors");
            return nullptr;
        }
        if (colour && !direct_src_logged) {
            direct_src_logged = true;
            nr::logf("[nr] colour%s sampled in place", depth ? " and depth" : "");
        }
        if (motion && !motion_src_logged) {
            motion_src_logged = true;
            nr::logf("[nr] motion vectors sampled in place at full resolution (VkFormat %u)", unsigned(mformat));
        }
        return &d;
    }
    Temporal temporal;
    VkFormat colour_format{};
    uint32_t width{}, height{};

    // ---- the in-game check (diagnostic) --------------------------------------
    //
    // For the in-game green screen (2026-09): a feature that stays wrong until
    // the next one, and nothing in the log. Every kEvery recordings the
    // recording also copies, after the network, the tile-counter region (frame
    // word, the waits' error words, the counters), each persistent run's epoch
    // and error word, and an 8x8 grid of the history the next frame reads, into
    // a host-visible buffer. kLag recordings later - that submission has long
    // run - the render thread reads it and logs whatever is off: a wait that
    // ran out of its bound (it then reads whatever is there), a counter that is
    // not need x frames, a run whose epoch is not the frame count, a history
    // holding NaN/Inf. Never a wait. Off unless NR_GAME_CHECK=1.
    struct Check {
        static constexpr uint64_t kEvery = 32, kLag = 16, kBeat = 1920;
        static constexpr uint32_t kGrid = 8;
        bool off{};
        nrvk::Buffer buf{};
        VkDeviceSize persist_at{}, hist_at{};
        uint64_t written_at{~0ull};   // the recording that copied, until read
        uint64_t feature{};           // the feature bound at that recording
        bool hist{};                  // that copy took the history
        size_t tc_errors{}, persist_errors{};
        size_t off_count{~size_t(0)};
        uint64_t beat_at{};
        std::set<uint64_t> hist_bad;
        std::map<uint64_t, int> feature_checks;
    };
    Check check;
    // NR_INPUT_CHECK (nr_input_check.hpp): what the engine path is handed and hands back.
    incheck::State incheck;
    void check_record(VkCommandBuffer cmd) {
        auto& k = check;
        auto& s = session;
        if (k.off) return;
        if (!k.buf.handle) {
            const char* e = std::getenv("NR_GAME_CHECK");
            if (!e || std::atoi(e) != 1) { k.off = true; return; }
            VkDeviceSize n = VkDeviceSize(s.tc_words) * 4;
            k.persist_at = n;
            n += VkDeviceSize(s.persist_err.size()) * 8;
            k.hist_at = n = (n + 15) & ~VkDeviceSize(15);
            n += VkDeviceSize(Check::kGrid) * Check::kGrid * 16;
            try {
                k.buf = s.ctx.buffer(n, true);
            } catch (const std::exception& x) {
                nr::logf("[nr] check: no host-visible buffer (%s), off", x.what());
                k.off = true;
                return;
            }
            nr::logf("[nr] check on (%ux%u): %zu chained pairs, %zu counters, %zu persistent runs, history %s",
                     width, height, s.tc_pair.size(), s.tc_expect.size(), s.persist_err.size(),
                     temporal.enabled ? "8x8 texels" : "none");
        }
        if (recordings % Check::kEvery) return;
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
        std::vector<VkBufferCopy> r;
        if (s.tc_words) r.push_back({VkDeviceSize(s.tc_base) * 4, 0, VkDeviceSize(s.tc_words) * 4});
        for (size_t i = 0; i < s.persist_err.size(); ++i)   // epoch word, error word
            r.push_back({VkDeviceSize(s.persist_err[i]) - 4, k.persist_at + VkDeviceSize(i) * 8, 8});
        if (!r.empty()) vkCmdCopyBuffer(cmd, s.act.handle, k.buf.handle, uint32_t(r.size()), r.data());
        k.hist = temporal.enabled;
        if (k.hist) {
            const auto& h = temporal.hist(temporal.hcur);   // what the next frame reads
            std::vector<VkBufferImageCopy> ir;
            for (uint32_t y = 0; y < Check::kGrid; ++y)
                for (uint32_t x = 0; x < Check::kGrid; ++x) {
                    VkBufferImageCopy c{};
                    c.bufferOffset = k.hist_at + VkDeviceSize(y * Check::kGrid + x) * 16;
                    c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                    c.imageOffset = {int32_t((2 * x + 1) * h.w / (2 * Check::kGrid)),
                                     int32_t((2 * y + 1) * h.h / (2 * Check::kGrid)), 0};
                    c.imageExtent = {1, 1, 1};
                    ir.push_back(c);
                }
            vkCmdCopyImageToBuffer(cmd, h.handle, VK_IMAGE_LAYOUT_GENERAL, k.buf.handle,
                                   uint32_t(ir.size()), ir.data());
        }
        mb.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 1, &mb, 0, nullptr, 0, nullptr);
        k.written_at = recordings;
        k.feature = bound_feature;
    }
    void check_read() {
        auto& k = check;
        auto& s = session;
        if (!k.buf.handle || k.written_at == ~0ull || recordings < k.written_at + Check::kLag) return;
        const uint64_t at = k.written_at;
        k.written_at = ~0ull;
        const unsigned long long fid = (unsigned long long)k.feature;
        const uint32_t* w = k.buf.as<uint32_t>();
        const std::vector<uint32_t> v(w, w + s.tc_words);
        const uint32_t* p = w + k.persist_at / 4;
        const bool have_f = s.tc_words != 0;
        const uint32_t f = have_f ? v[0] : (s.persist_err.empty() ? 0u : p[0]);
        // Waits that ran out: sticky words, so the count only grows.
        size_t te = 0;
        std::string names;
        for (size_t i = 0; i < s.tc_err.size(); ++i)
            if (v[s.tc_err[i]]) {
                ++te;
                if (names.size() < 300 && i < s.tc_pair.size()) names += (names.empty() ? "" : ", ") + s.tc_pair[i];
            }
        if (te > k.tc_errors) {
            nr::logf("[nr] check: %zu tile-counter waits ran out by frame %u (recording %llu, feature %llx): %s",
                     te, f, (unsigned long long)at, fid, names.c_str());
            k.tc_errors = te;
        }
        size_t pe = 0;
        std::string layers;
        for (size_t i = 0; i < s.persist_err.size(); ++i)
            if (p[2 * i + 1]) {
                ++pe;
                layers += " run " + std::to_string(i) + " layer " + std::to_string(p[2 * i + 1] - 1u);
            }
        if (pe > k.persist_errors) {
            nr::logf("[nr] check: %zu persistent-run waits ran out by frame %u (recording %llu, feature %llx):%s",
                     pe, f, (unsigned long long)at, fid, layers.c_str());
            k.persist_errors = pe;
        }
        // After whole frames every counter holds need x frames and every run's epoch is the frame count.
        size_t bad = 0, epoch_bad = 0;
        std::string ex;
        if (have_f) {
            for (const auto& e : s.tc_expect) {
                const uint32_t want = e.need * f;
                if (v[e.word] == want) continue;
                if (bad < 4) {
                    char b[160];
                    std::snprintf(b, sizeof b, " [%s: counter %u = %u, want %u x %u]",
                                  e.pair < s.tc_pair.size() ? s.tc_pair[e.pair].c_str() : "?", e.word, v[e.word], e.need, f);
                    ex += b;
                }
                ++bad;
            }
            for (size_t i = 0; i < s.persist_err.size(); ++i)
                if (p[2 * i] != f) {
                    if (epoch_bad < 4) ex += " [run " + std::to_string(i) + " epoch " + std::to_string(p[2 * i]) + "]";
                    ++epoch_bad;
                }
        }
        if (have_f && bad + epoch_bad != k.off_count) {
            if (bad + epoch_bad)
                nr::logf("[nr] check: frame %u (recording %llu, feature %llx): %zu of %zu counters and %zu of %zu "
                         "run epochs off:%s", f, (unsigned long long)at, fid, bad, s.tc_expect.size(), epoch_bad,
                         s.persist_err.size(), ex.c_str());
            else
                nr::logf("[nr] check: frame %u: all %zu counters = need x frames, %zu run epochs = frames%s", f,
                         s.tc_expect.size(), s.persist_err.size(), k.off_count == ~size_t(0) ? "" : " again");
            k.off_count = bad + epoch_bad;
        }
        // The history the next frame reads.
        if (!k.hist) return;
        const float* h = reinterpret_cast<const float*>(w + k.hist_at / 4);
        const uint32_t n = Check::kGrid * Check::kGrid;
        uint32_t nonfinite = 0;
        float peak = 0.0f;
        double mean[3] = {};
        for (uint32_t i = 0; i < n; ++i)
            for (uint32_t c = 0; c < 4; ++c) {
                const float x = h[i * 4 + c];
                if (!std::isfinite(x)) { ++nonfinite; continue; }
                peak = std::max(peak, std::fabs(x));
                if (c < 3) mean[c] += x / n;
            }
        const bool weird = nonfinite || peak > 1024.0f;
        int& seen = k.feature_checks[k.feature];
        ++seen;
        if (weird && k.hist_bad.insert(k.feature).second)
            nr::logf("[nr] check: history of feature %llx at frame %u: %u NaN/Inf of %u values, max |v| %g, "
                     "mean %.4f %.4f %.4f", fid, f, nonfinite, n * 4, double(peak), mean[0], mean[1], mean[2]);
        else if (seen <= 2 || at >= k.beat_at + Check::kBeat) {
            // A new feature's first two looks, then a heartbeat.
            nr::logf("[nr] check: frame %u, feature %llx: history mean %.4f %.4f %.4f, max %.4g; waits ran out "
                     "%zu+%zu, counters off %zu", f, fid, mean[0], mean[1], mean[2], double(peak), k.tc_errors,
                     k.persist_errors, k.off_count == ~size_t(0) ? size_t(0) : k.off_count);
            if (seen > 2) k.beat_at = at;
        }
        if (k.feature_checks.size() > 256) k.feature_checks.clear();
    }

    ~Impl() {
        // Caller has already completed its submitted command buffers.
        auto& s = session;
        if (!s.ctx.device) return;
        for (auto& d : direct_ring) {
            direct_slot_release(d);
        d.gpu = nr::gpu::current();
            if (d.pool) vkDestroyDescriptorPool(s.ctx.device, d.pool, nullptr);
        }
        for (auto& d : depth_ring) {
            if (d.view) vkDestroyImageView(s.ctx.device, d.view, nullptr);
            if (d.pool) vkDestroyDescriptorPool(s.ctx.device, d.pool, nullptr);
        }
        if (depth_copy.device) depth_copy.destroy();
        if (alpha.device) alpha.destroy();
        for (auto& f : features) {
            if (f.second.history.handle) session.ctx.destroy(f.second.history);
            for (auto& p : f.second.estimator_luma) if (p.handle) session.ctx.destroy(p);
        }
        for (auto& r : retiring) if (r.first.handle) session.ctx.destroy(r.first);
        if (mask_pre.device) mask_pre.destroy();
        if (post_grade.device) post_grade.destroy();
        if (post_grade_accel.device) post_grade_accel.destroy();
        if (mask_resolve.device) mask_resolve.destroy();
        for (nrvk::Kernel* k : {&reuse_store, &reuse_motion[0], &reuse_motion[1], &reuse_stat_max[0], &reuse_stat_max[1],
                                &reuse_stat[0], &reuse_stat[1], &reuse_warp[0], &reuse_warp[1]})
            if (k->device) k->destroy();
        for (auto* im : {&reuse_edit, &reuse_acc[0], &reuse_acc[1], &split.col[0], &split.col[1], &split.flow[0],
                         &split.flow[1], &split.dep[0], &split.dep[1], &split.live_col, &split.live_flow})
            if (im->handle) s.ctx.destroy(*im);
        for (auto& im : split.ring) if (im.handle) s.ctx.destroy(im);
        if (reuse_stat_buffer.handle) s.ctx.destroy(reuse_stat_buffer);
        for (auto& k : reuse_warp_fix) if (k.device) k.destroy();
        for (auto* im : {&reuse_dep, &reuse_src, &reuse_cut_luma[0], &reuse_cut_luma[1]}) if (im->handle) s.ctx.destroy(*im);
        for (nrvk::Kernel* k : {&reuse_cut_terms[0], &reuse_cut_terms[1], &reuse_cut_sum}) if (k->device) k->destroy();
        if (reuse_cut_tbuf.handle) s.ctx.destroy(reuse_cut_tbuf);
        if (reuse_store_blend.device) reuse_store_blend.destroy();
        for (nrvk::Kernel* k : {&reuse_snap_prep, &reuse_snap_coef, &reuse_snap_mean, &reuse_snap_apply}) if (k->device) k->destroy();
        for (auto& im : reuse_snap_img) if (im.handle) s.ctx.destroy(im);
        if (reuse_carry.handle) s.ctx.destroy(reuse_carry);
        if (timing) { vkDestroyQueryPool(s.ctx.device, timing, nullptr); timing = VK_NULL_HANDLE; }
        if (check.buf.handle) s.ctx.destroy(check.buf);
        incheck.destroy(s.ctx);
        temporal.destroy(s.ctx);
        if (s.ctx.pipeline_cache) {
            vkDestroyPipelineCache(s.ctx.device, s.ctx.pipeline_cache, nullptr);
            s.ctx.pipeline_cache = VK_NULL_HANDLE;
        }
        s.ctx.destroy(mask_image);
        s.ctx.destroy(mask_rect);
        if (s.runner.ctx) s.runner.destroy();
        for (auto& entry : s.kern) if (entry.second.device) entry.second.destroy();
        for (VkDescriptorPool p : retired_pools) vkDestroyDescriptorPool(s.ctx.device, p, nullptr);
        for (auto& im : retired_images) s.ctx.destroy(im);
        if (s.noise_fill.device) s.noise_fill.destroy();
        for (auto& b : retired_buffers) s.ctx.destroy(b);
        s.ctx.destroy(s.noise_buf);
        s.ctx.destroy(s.tex_in); s.ctx.destroy(s.surf0); s.ctx.destroy(s.surf1);
        s.ctx.destroy(encoded);
        // The arenas go with the last runtime that uses them (NrSession::arenas, the resize path).
        s.share.reset(); s.core.reset(); s.arenas.reset();
        s.act = {}; s.wgt = {};
        // Do not destroy the host's instance, device or queue.
    }

    // The pass's resolved model controls.
    struct Resolved { int style; float intensity, tone, structure, skin_in; bool mask; };

    void patch_push(std::vector<uint8_t>& blob, const std::string& kern, const Resolved& r) const {
        patch_push_controls(blob, kern, r.style, r.intensity, r.tone, r.structure, r.skin_in, r.mask, post_alpha, round_u8,
                            style_grade && style_grade_on);
    }

    void controls(const Controls& c) {
        const Resolved r{c.style, c.intensity, c.local_tone, c.local_structure, c.skin_structure, c.automatic_mask};
        for (auto& d : session.disp) patch_push(d.push, d.kern, r);
    }
};

// What RuntimeConfig::share carries: a full build's lowered network (GraphCore in nr_graph.cpp) and what the build
// that takes it must match - the same arguments but for the source extent, the same model and working extent, and a
// source no taller than the one the network was built for.
struct RuntimeCore {
    std::shared_ptr<const GraphCore> graph;
    std::shared_ptr<GraphArenas> slot;   // the network memory it runs in (null: the graph's own build's)
    std::vector<std::string> arguments;
    NetworkModel network{};
    uint32_t work_w{}, work_h{}, source_w{}, source_h{};
};

Runtime::Runtime(const HostDevice& host, const RuntimeConfig& config) : Runtime(host,config,ControlMaskConfig{}) {}
Runtime::Runtime(const HostDevice& host, const RuntimeConfig& config, const ControlMaskConfig& mask_config)
    : Runtime(host,config,mask_config,TemporalConfig{}) {}
Runtime::Runtime(const HostDevice& host, const RuntimeConfig& config, const ControlMaskConfig& mask_config,
                 const TemporalConfig& temporal_config)
    : impl_(std::make_unique<Impl>()) {
    runtime_dispatch::Scope physical_scope(host.instance, host.physical_dispatch);
    if (!host.instance || !host.physical || !host.device || !host.queue || !config.width || !config.height)
        throw std::invalid_argument("NR requires complete host device and source extent");
    if (config.accumulation != "fp32" && config.accumulation != "round-fp16")
        throw std::invalid_argument("unsupported accumulation policy");
    const Transfer transfer = transfer_mode(config.colour_format);
    const VkFormat unorm = encoded_format(config.colour_format);
    impl_->transfer = transfer;
    impl_->round_u8 = config.colour_format == VK_FORMAT_R8G8B8A8_UNORM || config.colour_format == VK_FORMAT_R8G8B8A8_SRGB ||
                      config.colour_format == VK_FORMAT_B8G8R8A8_UNORM || config.colour_format == VK_FORMAT_B8G8R8A8_SRGB ||
                      config.colour_format == VK_FORMAT_A8B8G8R8_UNORM_PACK32 || config.colour_format == VK_FORMAT_A8B8G8R8_SRGB_PACK32;
    impl_->colour_format = config.colour_format;
    const auto root = std::filesystem::canonical(config.root);
    // An installed copy keeps everything it loads in dlssnr-amd/ beside the DLL:
    // the model pack and shaders/ (network, runtime/ passes, temporal/). A
    // development tree has build/ and artifacts/ at its root instead.
    const auto data = std::filesystem::is_directory(root / "dlssnr-amd") ? root / "dlssnr-amd" : root;
    const bool installed = data != root;

    // The network of the GPU's architecture (nr_gpu_arch.hpp); RDNA3's is ACO's machine code only, from the bundle's
    // rdna3 folder.
    {
        std::string why;
        if (!impl_->session.ctx.set_arch(host.arch, &why)) throw std::runtime_error(why);
    }
    // The ACO network (nr_pipeline_binary.hpp) needs a device created with pipeline binaries; one that
    // was not (a game's device made before we could add them) builds with the driver's compiler.
    if (!nr::binary::directory().empty() && !nr::binary::enabled(host.device))
        nr::binary::disable("the device was created without pipeline binaries");
    // The ACO folder is the architecture's own: RDNA3's records are gfx11 code, the bundle's own (RDNA4's) gfx12.
    switch (host.arch) {
    case nr::arch::GpuArch::rdna3:
        if (!nr::binary::directory().empty()) {
            std::string why;
            if (!nr::binary::use_rdna3(&why)) nr::binary::disable(why);
        }
        if (nr::binary::directory().empty())
            throw std::runtime_error("this GPU (RDNA3) runs NR as ACO's machine code only, and ACO Mode is off" +
                                     (nr::binary::disabled_why().empty() ? std::string()
                                                                         : " (" + nr::binary::disabled_why() + ")"));
        break;
    case nr::arch::GpuArch::rdna4: {
        const std::string d = nr::binary::directory();
        if (d.size() > 6 && d.compare(d.size() - 6, 6, "/rdna3") == 0)
            throw std::runtime_error("this GPU (RDNA4) needs the bundle's own ACO network, and the process's ACO folder is "
                                     "RDNA3's (" + d + ")");
        break;
    }
    case nr::arch::GpuArch::unknown: case nr::arch::GpuArch::rdna1: case nr::arch::GpuArch::rdna2:
        break;   // refused above
    }
    const std::string aco = nr::binary::directory();
    const auto native_shaders = installed ? data / "shaders" : root / "build";
    const auto network_shaders = !aco.empty() ? std::filesystem::path(aco) / "shaders" : native_shaders;
    // Shaders are read from inside the NR root, or from the ACO bundle when one is in use.
    const auto inside = [&](const std::filesystem::path& p) {
        for (const auto& base : {root, aco.empty() ? root : std::filesystem::canonical(aco)}) {
            const auto rel = p.lexically_relative(base);
            if (!rel.empty() && *rel.begin() != "..") return true;
        }
        return false;
    };
    // The network runs at the frame's own extent; the composition around it is its callers' (nr_renodx.cpp,
    // nr_wilsjo2_flow.hpp): the runtime hands back the post block's answer, the DLL's own composition.
    const uint32_t mw = config.width, mh = config.height;
    impl_->mw = mw; impl_->mh = mh;
    // The model: the caller's choice over DLSSNR_MODEL over dlssnr-amd.ini [Network] Model; none of them: the
    // CC_SMALL_FP8. Its weights (CC_SMALL_FP8.bin, made by install.ps1 from the 310.9 DLL) are only in an installed
    // tree; missing: CC_SILVER_AARDWOLD, and the log says why.
    NetworkModel network = NetworkModel::SmallFp8;
    bool small_fp8_optimized = false, silver_aardwold_optimized = false;
    // Their SPIR-V: the Linux network's in a dlssnr-amd folder on RDNA4, and on RDNA3 the bundle's own gfx11 builds
    // (aco/rdna3/CC_SMALL_FP8_OPTIMIZED/shaders, .../CC_SILVER_AARDWOLD_OPTIMIZED/shaders: the records are
    // aco/rdna3/records, found by hash).
    const bool aco_rdna3 = host.arch == nr::arch::GpuArch::rdna3 && !aco.empty();
    const std::filesystem::path xroot = aco_rdna3 ? std::filesystem::path(aco) / "CC_SMALL_FP8_OPTIMIZED" : data / "CC_SMALL_FP8_OPTIMIZED";
    const std::filesystem::path oroot = aco_rdna3 ? std::filesystem::path(aco) / "CC_SILVER_AARDWOLD_OPTIMIZED" : data / "CC_SILVER_AARDWOLD_OPTIMIZED";
    const std::string x_incomplete = aco_rdna3 ? "dlssnr-amd/aco/rdna3/CC_SMALL_FP8_OPTIMIZED/ is incomplete"
                                               : "dlssnr-amd/CC_SMALL_FP8_OPTIMIZED/ is incomplete";
    const std::string o_incomplete = aco_rdna3 ? "dlssnr-amd/aco/rdna3/CC_SILVER_AARDWOLD_OPTIMIZED/ is incomplete"
                                               : "dlssnr-amd/CC_SILVER_AARDWOLD_OPTIMIZED/ is incomplete";
    {
        std::string env;
#ifdef _WIN32
        { char b[64] = {}; const unsigned long n = GetEnvironmentVariableA("DLSSNR_MODEL", b, sizeof b); if (n && n < sizeof b) env = b; }
#endif
        if (env.empty()) if (const char* e = std::getenv("DLSSNR_MODEL")) env = e;
        const int ev = env.empty() ? -1 : nr::network_value(env);
        if (!env.empty() && ev < 0) nr::logf("[nr] DLSSNR_MODEL=%s is not a network's codename: ignored", env.c_str());
        const int iv = config.network >= 0 || ev >= 0 ? -1 : nr::ini_network(ini_of(data.parent_path()));
        const char* from = config.network >= 0 ? "caller" : ev >= 0 ? "DLSSNR_MODEL" : iv >= 0 ? "dlssnr-amd.ini" : "default";
        const int v = config.network >= 0 ? config.network : ev >= 0 ? ev : iv;
        if (v == 0) network = NetworkModel::SilverAardwold;
        std::error_code ec;
        // CC_SMALL_FP8_OPTIMIZED: CC_SMALL_FP8 with its own weights (CC_SMALL_FP8_OPTIMIZED.bin, made by install.ps1
        // from CC_SMALL_FP8.bin) and shaders (CC_SMALL_FP8_OPTIMIZED/shaders: Quality; Performance below - the Linux
        // network's, run as ACO's machine code, ACO Mode only; RDNA3: the bundle's own
        // aco/rdna3/CC_SMALL_FP8_OPTIMIZED/shaders); anything missing: CC_SMALL_FP8.
        if (v == 2) {
            const char* missing = !installed ? "not an installed tree"
                : aco.empty() ? "it needs ACO Mode (a driver with pipeline binaries)"
                : !std::filesystem::is_regular_file(xroot / "shaders" / "fixed-attention.txt", ec) ||
                          !std::filesystem::is_directory(xroot / "shaders" / "temporal", ec) ? x_incomplete.c_str()
                : !std::filesystem::is_regular_file(data / "CC_SMALL_FP8_OPTIMIZED.bin", ec)
                          ? "dlssnr-amd/CC_SMALL_FP8_OPTIMIZED.bin is missing (run install.ps1 with the 310.9.16 nvngx_dlssnr.dll)"
                : nullptr;
            if (missing) {
                nr::logf("[nr] CC_SMALL_FP8_OPTIMIZED (%s) but %s: CC_SMALL_FP8", from, missing);
                impl_->network_note = missing;
            } else {
                small_fp8_optimized = true;
            }
        }
        // CC_SILVER_AARDWOLD_OPTIMIZED: CC_SILVER_AARDWOLD with its own weights (CC_SILVER_AARDWOLD_OPTIMIZED.bin, made by
        // install.ps1 from CC_SILVER_AARDWOLD.bin) and shaders (CC_SILVER_AARDWOLD_OPTIMIZED/shaders: the Linux network's,
        // run as ACO's machine code - ACO Mode only; with its int4 layers its level's folder, below; RDNA3: the bundle's
        // own aco/rdna3/CC_SILVER_AARDWOLD_OPTIMIZED/shaders); anything missing: CC_SILVER_AARDWOLD as it is.
        if (v == 3) {
            network = NetworkModel::SilverAardwold;
            const char* missing = !installed ? "not an installed tree"
                : aco.empty() ? "it needs ACO Mode (a driver with pipeline binaries)"
                : !std::filesystem::is_regular_file(oroot / "shaders" / "fixed-attention.txt", ec) ||
                          !std::filesystem::is_directory(oroot / "shaders" / "temporal", ec) ? o_incomplete.c_str()
                : !std::filesystem::is_regular_file(data / "CC_SILVER_AARDWOLD_OPTIMIZED.bin", ec)
                          ? "dlssnr-amd/CC_SILVER_AARDWOLD_OPTIMIZED.bin is missing (run install.ps1 again)"
                : nullptr;
            if (missing) {
                nr::logf("[nr] CC_SILVER_AARDWOLD_OPTIMIZED (%s) but %s: CC_SILVER_AARDWOLD", from, missing);
                impl_->network_note = missing;
            } else {
                silver_aardwold_optimized = true;
            }
        }
        const char* missing = network != NetworkModel::SmallFp8 || small_fp8_optimized ? nullptr
            : !installed ? "not an installed tree"
            : !std::filesystem::is_regular_file(data / "CC_SMALL_FP8.bin", ec) ? "dlssnr-amd/CC_SMALL_FP8.bin is missing (run install.ps1 with the 310.9.16 nvngx_dlssnr.dll)"
            : nullptr;
        if (missing) {
            nr::logf("[nr] CC_SMALL_FP8 (%s) but %s: CC_SILVER_AARDWOLD", from, missing);
            impl_->network_note = missing;
            network = NetworkModel::SilverAardwold;
        } else {
            nr::logf("[nr] network %s (%s)", network == NetworkModel::SmallFp8 ? small_fp8_optimized ? "CC_SMALL_FP8_OPTIMIZED" : "CC_SMALL_FP8"
                                       : silver_aardwold_optimized ? "CC_SILVER_AARDWOLD_OPTIMIZED" : "CC_SILVER_AARDWOLD", from);
        }
        if (network != NetworkModel::SmallFp8) small_fp8_optimized = false;
    }
    impl_->network = network;
    impl_->small_fp8_optimized = small_fp8_optimized;
    impl_->silver_aardwold_optimized = silver_aardwold_optimized;
    impl_->post_blend_scale = network == NetworkModel::SmallFp8 ? kPostBlendScaleSmallFp8 : kPostBlendScale;
    // [Network] Motion Without Depth = 1, the default: the pre block reads each pixel's own motion vector, as NVIDIA's
    // DLLs (310.8, 310.9) do - their host never binds the depth, so the kernel's nearest-of-five depth pick never runs
    // there (measured on an RTX 5090); it is also the closer and steadier one at moving edges (edge band vs NVIDIA,
    // panning disc with jittered vectors: 43.6 dB, against 33.6 with the pick). 0: the depth picks where the vector
    // is read when there is one.
    {
        std::string v = nr::ini_network_key(ini_of(data.parent_path()), "motion without depth");
        for (auto& ch : v) ch = char(std::tolower(static_cast<unsigned char>(ch)));
        impl_->motion_without_depth = !(v == "0" || v == "false" || v == "off" || v == "no");
        if (!impl_->motion_without_depth)
            nr::logf("[nr] motion vectors read where the depth picks (dlssnr-amd.ini [Network] Motion Without Depth = 0)");
    }
    // [Network] History Precision: 16 (the default) the history images RGBA16F, 32 RGBA32F (live afterwards:
    // Runtime::set_history_f16). NR_HIST16 in the environment wins.
    {
        std::string v = nr::ini_network_key(ini_of(data.parent_path()), "history precision");
        for (auto& ch : v) ch = char(std::tolower(static_cast<unsigned char>(ch)));
        impl_->temporal.h16_want = !(v == "32" || v == "fp32" || v == "full" || v == "rgba32f");
        if (const char* e = std::getenv("NR_HIST16")) impl_->temporal.h16_want = std::atoi(e) != 0;
    }
    const auto native = make_native_plan(mw, mh, network);
    std::string plan_name = "compiled native descriptor";
    if (!config.plan.empty()) {
        const auto path = std::filesystem::canonical(config.plan);
        const auto rel = path.lexically_relative(root);
        if (rel.empty() || *rel.begin() == "..") throw std::invalid_argument("plan must be inside NR root");
        auto tokens = [](std::istream& input) {
            std::vector<std::string> result; std::string line, word;
            while (std::getline(input, line)) {
                if (line.empty() || line[0] == '#') continue;
                std::istringstream words(line); while (words >> word) result.push_back(word);
            }
            return result;
        };
        std::ifstream provided(nr::u8::path(path)); std::istringstream expected(native.text);
        if (!provided || tokens(provided) != tokens(expected))
            throw std::invalid_argument("explicit plan does not match native source-sized descriptor plan");
        plan_name = path.string();
    }
    std::istringstream plan_stream(native.text);
    const auto prepared_plan = parse_plan(plan_stream);
    nr::PhaseTimer timer;
    // One build at a time (the graph's layout globals); a runtime built inside a recording from a lowered network
    // (RuntimeConfig::deferred) touches none of them and must not wait for a background build.
    std::unique_lock<std::mutex> lock(build_mutex, std::defer_lock);
    if (!config.deferred) lock.lock();
    auto& s = impl_->session;
    uint32_t count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(host.physical, &count, nullptr);
    std::vector<VkQueueFamilyProperties> props(count);
    vkGetPhysicalDeviceQueueFamilyProperties(host.physical, &count, props.data());
    if (host.queue_family >= count || !(props[host.queue_family].queueFlags & VK_QUEUE_COMPUTE_BIT))
        throw std::invalid_argument("NR host queue must support compute");
    if (transfer != Transfer::Identical && !(props[host.queue_family].queueFlags & VK_QUEUE_GRAPHICS_BIT))
        throw std::invalid_argument("NR colour format conversion requires a graphics-capable queue");
    std::string why;
    if (!s.ctx.adopt(host.instance, host.physical, host.device, host.queue, host.queue_family, host.pipeline_robustness, &why))
        throw std::runtime_error("NR device unsupported: " + why);
    s.ctx.queue_lock = host.queue_lock; s.ctx.queue_unlock = host.queue_unlock;
    s.ctx.buffer_device_address = host.buffer_device_address;
    s.ctx.defer_transitions = config.deferred;
    s.ctx.registry_only = config.deferred;
    // Built inside a recording in another runtime's network memory: the images from that memory's heap, in the region
    // the runtime built there before this one did not use (nrvk::ImageHeap). Made, or made again bigger, here.
    if (config.deferred && config.share && config.share->slot) {
        // Never allocated here (a big allocation is a long stall on this thread): the heap is made in the background
        // (Runtime::image_heap_wanted, allocate_image_heap); until it is there, or when it is too small for this size,
        // the images take memory of their own.
        GraphArenas& sl = *config.share->slot;
        const VkDeviceSize want = VkDeviceSize(sl.bytes_per_px * double(config.width) * double(config.height));
        if (sl.images && sl.images->region_cap < want)
            sl.px_unfit = std::max(sl.px_unfit, double(config.width) * double(config.height));
        if (sl.images && sl.bytes_per_px > 0 && sl.images->region_cap >= want) {
            uint32_t r = sl.next_region;
            if (!sl.images->uses[r].ready()) r ^= 1u;
            if (sl.images->uses[r].ready()) {
                sl.next_region = r ^ 1u;
                sl.images->gen[r] += 1; sl.images->cursor[r] = 0; sl.images->need[r] = 0;
                impl_->heap = sl.images; impl_->heap_region = r; impl_->heap_gen = sl.images->gen[r];
                s.ctx.heap = sl.images.get(); s.ctx.heap_region = r;
            } // Both regions retained: allocate this runtime's images separately.
        }
    }
    s.ctx.require_matrix_config();
#if NR_INT4
    // CC_SILVER_AARDWOLD_OPTIMIZED's level of optimized layers (the caller's choice - the in-game switch - over
    // DLSSNR_INT4 over dlssnr-amd.ini [CC_SILVER_AARDWOLD_OPTIMIZED] Layers; none of them: Ultra Performance). Balanced, Performance and Ultra
    // Performance run int4 layers; installed, they need their data directory (CC_SILVER_AARDWOLD_OPTIMIZED-balanced/,
    // CC_SILVER_AARDWOLD_OPTIMIZED-performance/, CC_SILVER_AARDWOLD_OPTIMIZED-ultra/:
    // shaders, quantisers, settings.txt), the int4 weights the installer made (CC_SILVER_AARDWOLD_OPTIMIZED_INT4.bin, one file for the three:
    // their int4 layers' FP8 weights are the same; Ultra Performance's tables cover the others'), Performance and Ultra
    // Performance their own FP8 weights for some layers (the "performance/" entries of the optimized pack) and ACO Mode
    // enabled on a device supporting VK_KHR_pipeline_binary; anything missing: Quality, and the log says why. RDNA3
    // runs them as the bundle's gfx11 int4 records (the iu4 WMMA rewrite of NR_I4_MMA2 pairs made with the records).
    bool int4 = false;
    std::string int4_env;
#ifdef _WIN32
    { char b[16] = {}; const unsigned long n = GetEnvironmentVariableA("DLSSNR_INT4", b, sizeof b); if (n && n < sizeof b) int4_env = b; }
#endif
    if (int4_env.empty()) if (const char* e = std::getenv("DLSSNR_INT4")) int4_env = e;
    const char* int4_from = config.layers >= 0 ? "switch" : int4_env.empty() ? "dlssnr-amd.ini" : "DLSSNR_INT4";
    int level = config.layers >= 0 ? config.layers : nr::layers_value(int4_env);
    if (config.layers < 0 && int4_env.empty()) {
        // no Layers: Ultra Performance (nr_ini_int4.hpp) - but only an installed tree has int4 data; a development
        // tree stays at Quality
        const int iv = nr::ini_layers(ini_of(data.parent_path()), "cc_silver_aardwold_optimized");
        level = iv >= 0 ? iv : installed ? nr::kLayersDefault : nr::kLayersQuality;
    }
    if (level < 0) level = nr::kLayersQuality;   // DLSSNR_INT4 neither a level nor a level's word
    // What the build reads for int4 (nr_build_cfg.hpp): installed, only this map - empty without int4 layers, so
    // nothing in the environment reaches it; a development tree keeps reading the environment.
    std::map<std::string, std::string> int4_cfg;
    std::filesystem::path i4root = data / (level == nr::kLayersPerformance ? "CC_SILVER_AARDWOLD_OPTIMIZED-performance"
                                           : level == nr::kLayersUltra ? "CC_SILVER_AARDWOLD_OPTIMIZED-ultra"
                                           : "CC_SILVER_AARDWOLD_OPTIMIZED-balanced");
    // The int4 levels' SPIR-V: the Linux network's in i4root/shaders on RDNA4; on RDNA3 the bundle's own gfx11 builds
    // (aco/rdna3/<the level's folder>/shaders, stand-ins naming their records in aco/rdna3/int4/records). The tables (vit/, swin/, settings.txt) are i4root's on both: the same int4 network.
    std::filesystem::path i4spv = (aco_rdna3 ? std::filesystem::path(aco) / i4root.filename() : i4root) / "shaders";
    std::filesystem::path i4weights = data / "CC_SILVER_AARDWOLD_OPTIMIZED_INT4.bin";
    if (level >= nr::kLayersBalanced && (silver_aardwold_optimized || !installed)) {
        std::error_code ec;
        const std::string incomplete = "dlssnr-amd/" + i4root.filename().string() + "/ is incomplete";
        const std::string no_weights = "dlssnr-amd/" + i4weights.filename().string() + " is missing (run install.ps1 again)";
        const char* missing = network == NetworkModel::SmallFp8 ? "CC_SMALL_FP8 has no int4 layers"
            : !installed ? "not an installed tree"
            : !std::filesystem::is_directory(i4spv / "temporal", ec) || !std::filesystem::is_directory(i4root / "vit", ec) ||
                      !std::filesystem::is_regular_file(i4root / "settings.txt", ec) ? incomplete.c_str()
            : !std::filesystem::is_regular_file(i4weights, ec) ? no_weights.c_str()
            : nr::binary::directory().empty() || !nr::binary::enabled(host.device) ? "ACO Mode is off or pipeline binaries are unavailable"
            : nullptr;
        if (missing) {
            nr::logf("[nr] optimized layers %s requested (%s) but %s: CC_SILVER_AARDWOLD_OPTIMIZED at quality",
                     nr::layers_word(level), int4_from, missing);
            impl_->network_note = missing;
        } else {
            if (!std::filesystem::is_directory(std::filesystem::path(aco) / "int4/records", ec))
                throw std::runtime_error("the ACO INT4 records are missing");
            int4 = true;
            int4_cfg["NR_I4_DIR"] = (i4root / "vit").string();
            if (std::filesystem::is_directory(i4root / "swin", ec)) int4_cfg["NR_SWI4_DIR"] = (i4root / "swin").string();
            int4_cfg["NR_I4_WEIGHTS"] = i4weights.string();
            // the rewritten pipeline binaries (nrvk.hpp create_iu4), keyed by driver like pipeline.cache
            std::filesystem::create_directories(writable_under(data, i4root / "pipeline-binaries"), ec);
            if (!ec) int4_cfg["NR_I4_CACHE"] = writable_under(data, i4root / "pipeline-binaries").string();
            const auto t = slurp((i4root / "settings.txt").string());
            nr::int4_settings(std::string(t.begin(), t.end()), int4_cfg);
            nr::logf("[nr] CC_SILVER_AARDWOLD_OPTIMIZED (layers: %s) (%s)", nr::layers_word(level), int4_from);
        }
    }
    impl_->int4 = int4;
    impl_->layers = int4 ? level : nr::kLayersQuality;
#endif
    // CC_SMALL_FP8_OPTIMIZED's level (the caller's choice - the in-game switch - over dlssnr-amd.ini
    // [CC_SMALL_FP8_OPTIMIZED] Layers; none of them: Quality): Performance runs its own shaders
    // (CC_SMALL_FP8_OPTIMIZED-performance/: the
    // fixed-attention pre block, the ViT's pooled keys on 4K-class frames but 5120x1440) and the "performance/" entries of
    // CC_SMALL_FP8_OPTIMIZED.bin; its shaders missing: Quality, and the log says why. Ultra Performance: Performance's
    // weights with the ViT's int4 layers - their data directory CC_SMALL_FP8_OPTIMIZED-ultra/ (shaders, tables,
    // settings.txt; vit-sink/
    // for the 1440p-class frames), the int4 weights the installer made (CC_SMALL_FP8_OPTIMIZED_INT4.bin, _SINK.bin) and VK_KHR_pipeline_binary,
    // as CC_SILVER_AARDWOLD_OPTIMIZED's int4 levels; anything missing: Performance, and the log says why.
    // (RDNA3: the bundle's own gfx11 builds, aco/rdna3/CC_SMALL_FP8_OPTIMIZED-performance/shaders - stand-ins naming their
    // records)
    const std::filesystem::path sroot = aco_rdna3 ? std::filesystem::path(aco) / "CC_SMALL_FP8_OPTIMIZED-performance" : data / "CC_SMALL_FP8_OPTIMIZED-performance";
    if (small_fp8_optimized) {
        int lv = config.layers;
        if (lv < 0) {
            const int iv = nr::ini_layers(ini_of(data.parent_path()), "cc_small_fp8_optimized");
            lv = iv >= 0 ? iv : nr::kSmallFp8LayersDefault;
        }
        const int want = nr::network_with_layers(nr::kSmallFp8Optimized, lv);
        bool perf = want != nr::kSmallFp8Optimized, ultra = want == nr::kSmallFp8OptimizedUltra;
        std::error_code ec;
        if (perf && (!std::filesystem::is_regular_file(sroot / "shaders" / "vit-kv-pool.txt", ec) ||
                     !std::filesystem::is_directory(sroot / "shaders" / "temporal", ec))) {
            nr::logf("[nr] CC_SMALL_FP8_OPTIMIZED (layers: performance) requested but dlssnr-amd/CC_SMALL_FP8_OPTIMIZED-performance/ is "
                     "incomplete: quality");
            impl_->network_note = "dlssnr-amd/CC_SMALL_FP8_OPTIMIZED-performance/ is incomplete";
            perf = ultra = false;
        }
#if NR_INT4
        if (ultra) {
            const std::filesystem::path uroot = data / "CC_SMALL_FP8_OPTIMIZED-ultra", uweights = data / "CC_SMALL_FP8_OPTIMIZED_INT4.bin";
            const char* missing = !installed ? "not an installed tree"
                : !std::filesystem::is_directory(uroot / "shaders" / "temporal", ec) || !std::filesystem::is_directory(uroot / "vit", ec) ||
                          !std::filesystem::is_regular_file(uroot / "settings.txt", ec) ? "dlssnr-amd/CC_SMALL_FP8_OPTIMIZED-ultra/ is incomplete"
                : !std::filesystem::is_regular_file(uweights, ec) ? "dlssnr-amd/CC_SMALL_FP8_OPTIMIZED_INT4.bin is missing (run install.ps1 again)"
                : aco_rdna3 ? "its int4 layers do not run on RDNA3 / RDNA3.5 yet"
                : nr::binary::directory().empty() || !nr::binary::enabled(host.device) ? "ACO Mode is off or pipeline binaries are unavailable"
                : !std::filesystem::is_directory(std::filesystem::path(aco) / "int4/records", ec) ? "the ACO INT4 records are missing"
                : nullptr;
            if (missing) {
                nr::logf("[nr] CC_SMALL_FP8_OPTIMIZED (layers: ultra performance) requested but %s: performance", missing);
                impl_->network_note = missing;
                ultra = false;
            } else {
                int4 = true; i4root = uroot; i4spv = uroot / "shaders"; i4weights = uweights;
                int4_cfg.clear();
                int4_cfg["NR_I4_DIR"] = (i4root / "vit").string();
                int4_cfg["NR_I4_WEIGHTS"] = i4weights.string();
                // at rasters padded only from the image's edge (1440p class) the later ViT blocks' own tables and weights
                // (nr_graph.cpp g_vit_sink); without them the int4 layers stay off there and Performance runs
                const std::filesystem::path sweights = data / "CC_SMALL_FP8_OPTIMIZED_INT4_SINK.bin";
                if (std::filesystem::is_directory(i4root / "vit-sink", ec) && std::filesystem::is_regular_file(sweights, ec)) {
                    int4_cfg["NR_I4_DIR_SINK"] = (i4root / "vit-sink").string();
                    int4_cfg["NR_I4_WEIGHTS_SINK"] = sweights.string();
                } else {
                    nr::logf("[nr] CC_SMALL_FP8_OPTIMIZED ultra performance: no int4 weights for 1440p-class frames "
                             "(CC_SMALL_FP8_OPTIMIZED_INT4_SINK.bin; run install.ps1 again): Performance there");
                }
                std::filesystem::create_directories(writable_under(data, i4root / "pipeline-binaries"), ec);
                if (!ec) int4_cfg["NR_I4_CACHE"] = writable_under(data, i4root / "pipeline-binaries").string();
                const auto t = slurp((i4root / "settings.txt").string());
                nr::int4_settings(std::string(t.begin(), t.end()), int4_cfg);
            }
        }
        impl_->int4 = int4;
#else
        ultra = false;
#endif
        nr::logf("[nr] CC_SMALL_FP8_OPTIMIZED (layers: %s)", ultra ? "ultra performance" : perf ? "performance" : "quality");
        impl_->small_fp8_performance = perf;
        impl_->small_fp8_ultra = ultra;
        impl_->layers = ultra ? nr::kLayersUltra : perf ? nr::kLayersPerformance : nr::kLayersQuality;
    }
    // Where the pass's own cost is measured. Two queries per ring slot. A queue
    // family is allowed to report no timestamp bits - then there is no pool, and
    // every accessor answers zero rather than a number made up from a clock.
    if (props[host.queue_family].timestampValidBits && s.ctx.timestamp_period > 0.0f) {
        VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
        impl_->split_timing = true;
        impl_->timing_stride = 4;   // the whole recording's pair, the network's pair
        qi.queryCount = Impl::kTimingSlots * impl_->timing_stride;
        if (vkCreateQueryPool(s.ctx.device, &qi, nullptr, &impl_->timing) == VK_SUCCESS) {
            impl_->timing_ok = true;
            impl_->timestamp_ns = s.ctx.timestamp_period;
        }
    }
    // Values share arena memory by lifetime (nr_graph.cpp, `reuse`): same
    // arithmetic, same bytes out, a fraction of the memory. NR_ARENA_REUSE=0
    // gives every value its own bytes again, for an A/B.
    auto arena_reuse = [] {
        const char* e = std::getenv("NR_ARENA_REUSE");
        return e && *e ? std::atoi(e) != 0 : kArenaReuseDefault;
    };
    std::vector<std::string> arguments = {"nr_runtime", "--plan", plan_name,
        "--unpacked", (installed ? data / "model" : root / "artifacts").string(),
        "--spv-dir", network_shaders.string(),
        "--host-boundary", arena_reuse() ? "--reuse" : "--no-reuse", "--source-width", std::to_string(mw),
        "--source-height", std::to_string(mh), "--accumulation", config.accumulation,
        "--pipeline-cache", (installed ? writable_under(data, data / "pipeline.cache") : root / "dlssnr-amd.pipelinecache").string()};
    // The input copy and the answer image made when a frame first needs them - not with reuse, whose kernels bind
    // tex_in / surf0 when the runtime is built
    if (!config.reuse) arguments.push_back("--lazy-images");
    if (small_fp8_optimized || silver_aardwold_optimized) {   // CC_SMALL_FP8_OPTIMIZED, CC_SILVER_AARDWOLD_OPTIMIZED: their own shaders (ACO SPIR-V: kept with ACO Mode on) and pipeline caches
        const std::filesystem::path own = small_fp8_optimized ? impl_->small_fp8_performance ? sroot : xroot : oroot;
        for (size_t i = 0; i + 1 < arguments.size(); ++i) {
            if (arguments[i] == "--spv-dir") arguments[i + 1] = (own / "shaders").string();
            if (arguments[i] == "--pipeline-cache") arguments[i + 1] = writable_under(data, own / "pipeline.cache").string();
        }
        arguments.push_back("--spv-dir-aco");
    }
#if NR_INT4
    if (int4)   // with the int4 layers: their own shaders and pipeline cache
        for (size_t i = 0; i + 1 < arguments.size(); ++i) {
            if (arguments[i] == "--spv-dir") arguments[i + 1] = i4spv.string();
            if (arguments[i] == "--pipeline-cache") arguments[i + 1] = writable_under(data, i4root / "pipeline.cache").string();
        }
#endif
    // The weights as one file (windows/build/pack_model.py); the names inside are
    // the relative paths the graph asks for under --unpacked.
#if NR_INT4
    const bool perf_pack = int4 && impl_->layers >= nr::kLayersPerformance;   // Performance / Ultra Performance: the
                                                                              // pack's "performance/" entries
#else
    const bool perf_pack = false;
#endif
    if (installed) {
        const auto pack = data / (small_fp8_optimized ? "CC_SMALL_FP8_OPTIMIZED.bin"
                                  : silver_aardwold_optimized ? "CC_SILVER_AARDWOLD_OPTIMIZED.bin"
                                  : network == NetworkModel::SmallFp8 ? "CC_SMALL_FP8.bin" : "CC_SILVER_AARDWOLD.bin");
        if (!std::filesystem::is_regular_file(pack))
            throw std::runtime_error("missing " + pack.string() + " (run install.ps1 again)");
        arguments.push_back("--model-pack"); arguments.push_back(pack.string());
        if ((silver_aardwold_optimized && perf_pack) || (small_fp8_optimized && impl_->small_fp8_performance)) {
            arguments.push_back("--model-pack-variant"); arguments.push_back("performance");
        }
    }
    // One pass at the frame's own extent, not linear: every kernel only samples
    // the input image, so it can be the frame's own format filled by a copy.
    // Sampling matched the RGBA32F blit in the tested input formats on RDNA4
    // (the blit is a sampling shader too), with a quarter of the bytes and
    // no conversion pass. Anything else keeps RGBA32F: later passes copy their
    // answer into it, and the linear path writes it as storage.
    {
        const VkFormat in_format = transfer == Transfer::Encoded ? unorm : config.colour_format;
        VkFormatProperties fp{};
        vkGetPhysicalDeviceFormatProperties(host.physical, in_format, &fp);
        const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        impl_->direct_in = NR_DIRECT_IN && transfer != Transfer::Identical && mask_config.width == 0 &&
                           (fp.optimalTilingFeatures & need) == need;
        if (impl_->direct_in) {
            arguments.push_back("--tex-in-format");
            arguments.push_back(std::to_string(unsigned(in_format)));
        }
        // The post block's own store: native compose folds the alpha pass into
        // it, so nothing reads the answer image but the write-back, and the
        // store's conversion is the blit's for these formats (byte-compared at
        // 1080p, 6 temporal frames: 8-bit UNORM/SRGB - the post block rounds
        // those to k/255 itself - FP16, 16-bit UNORM, 11/11/10 float, E5B9G9R9). Not the
        // 10-bit UNORM ones: there the blit comes out one step lower on ~18%
        // of channels. Formatless storage writes: the post SPIR-V declares no
        // format (NR_OUT0_NOFORMAT), which Vulkan 1.3 allows for a format with
        // STORAGE_WRITE_WITHOUT_FORMAT.
        const bool store_matches_blit = impl_->round_u8 || config.colour_format == VK_FORMAT_R16G16B16A16_SFLOAT ||
            config.colour_format == VK_FORMAT_R16G16B16A16_UNORM || config.colour_format == VK_FORMAT_B10G11R11_UFLOAT_PACK32 ||
            config.colour_format == VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;
        VkFormatProperties3 f3{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3};
        VkFormatProperties2 f2{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, &f3};
        vkGetPhysicalDeviceFormatProperties2(host.physical, unorm, &f2);
        impl_->direct_out = NR_DIRECT_OUT && NR_POST_ALPHA && impl_->direct_in && store_matches_blit &&
                            mask_config.width == 0 && !config.reuse &&
                            (f3.optimalTilingFeatures & VK_FORMAT_FEATURE_2_STORAGE_WRITE_WITHOUT_FORMAT_BIT) &&
                            (f3.optimalTilingFeatures & VK_FORMAT_FEATURE_2_TRANSFER_SRC_BIT);
        nr::logf("[nr] input %s, write-back %s", impl_->direct_in ? "copied in the frame's format"
                 : transfer == Transfer::Identical ? "copied (RGBA32F)" : "converted",
                 impl_->direct_out ? "copied from the post block's own store" : "converted");
        if (impl_->direct_out) {
            arguments.push_back("--out0-format");
            arguments.push_back(std::to_string(unsigned(unorm)));
        }
    }
    // The resize path (RuntimeConfig::share): the network of another source extent with this one's working extent,
    // built with these same arguments but for the source extent, and this model.
    {
        // The colour format only sizes the input and answer images (the kernels sample one and store into the other
        // without a format; the 8-bit rounding is a push constant), so a network serves frames of another format too:
        // a game that switches its colour buffer between R11G11B10 and RGBA16F at camera cuts (FF7 Rebirth) gets a
        // runtime from the same network, and so does a layer whose network input turns RGBA32F ([Preprocess] on a
        // wilsjo2 layer: no --tex-in-format / --out0-format at all then). The source extent's values are left out,
        // the two format arguments whole.
        std::vector<std::string> same;
        for (size_t i = 0; i < arguments.size(); ++i) {
            const bool sized = i + 1 < arguments.size() &&
                               (arguments[i] == "--source-width" || arguments[i] == "--source-height");
            const bool format = i + 1 < arguments.size() &&
                                (arguments[i] == "--tex-in-format" || arguments[i] == "--out0-format");
            if (format) { ++i; continue; }
            same.push_back(arguments[i]);
            if (sized) { same.push_back(""); ++i; }
        }
        if (config.share) {
            const RuntimeCore& c = *config.share;
            if (c.arguments == same && c.network == network && c.work_w == native.width && c.work_h == native.height &&
                mh <= c.source_h) {
                s.share = c.graph;
                s.share_slot = c.slot;
            }
            else if (config.deferred)   // inside a recording: no whole build here (the caller builds in the background)
                throw std::runtime_error("the network cannot be shared at this extent or format");
            else
                nr::logf("[nr] the %ux%u network cannot be shared at %ux%u; building one", c.source_w, c.source_h, mw, mh);
        }
        impl_->share_arguments = std::move(same);
    }
    impl_->work_w = native.width; impl_->work_h = native.height;
    std::vector<char*> argv;
    for (auto& a : arguments) argv.push_back(a.data());
    timer.mark("device");
#if NR_INT4
    const nr::BuildCfgScope cfg_scope(installed ? &int4_cfg : nullptr);   // what this build reads (nr_build_cfg.hpp)
#endif
    s.plan_only = config.plan_only;
    s.capacity = config.capacity;
    s.given_act = config.act_arena ? config.act_arena->act : nullptr;
    s.act_slack = config.act_slack;
    const int built = s.build(int(argv.size()), argv.data(), &prepared_plan);
    if (built != (config.plan_only ? 4 : 0) || !s.missing.empty())
        throw std::runtime_error("NR graph initialization failed");
    timer.mark("graph");
    if (config.plan_only) {   // the lowering only (Runtime::plan); nothing else is made
        impl_->width = config.width; impl_->height = config.height;
        nr::logf("[nr] plan for %ux%u (working extent %ux%u) in %.2fs", mw, mh, native.width, native.height, timer.total());
        return;
    }
    impl_->width = config.width; impl_->height = config.height;
    // The runtime passes are the driver's compile in either case (the ACO bundle's are the same SPIR-V).
    const auto adapters = std::filesystem::canonical(config.adapter_shaders.empty()
        ? native_shaders / "runtime" : std::filesystem::path(config.adapter_shaders));
    nrvk::set_compute_blit_spirv((adapters / "runtime_blit.spv").string());   // (nrvk::blit on compute-only lists)
    if (!inside(adapters))
        throw std::invalid_argument("adapter shaders must be inside NR root");
    // The alpha pass restores the frame's own alpha onto the answer (where the post block's own store does not:
    // the control mask, or a graph without the fused post block).
    impl_->alpha.create(s.ctx, (adapters / "runtime_alpha.spv").string(), {}, 12, {&s.surf0, &s.tex_in});
    auto require_variant_profile = [&](const std::filesystem::path& directory) {
        std::ifstream manifest(nr::u8::path(directory / "shader-constants.txt"));
        uint32_t profile = 0;
        if (manifest) {
            const auto values = nr::detail::read_shader_manifest(manifest);
            if (values.count("math_profile")) profile = values.at("math_profile");
        } else if (s.math_profile != 0) {
            throw std::runtime_error("fast graph requires a versioned image-variant manifest");
        }
        if (profile != s.math_profile)
            throw std::runtime_error("image variant and graph math profiles differ");
    };
    if (bool(mask_config.width) != bool(mask_config.height))
        throw std::invalid_argument("both control mask dimensions are required");
    if (mask_config.width) {
        if (config.accumulation == "fp32") require_variant_profile(adapters);
        impl_->mask_image=s.ctx.image(mask_config.width,mask_config.height,VK_FORMAT_R32G32B32A32_SFLOAT,true);
        impl_->mask_rect=s.ctx.buffer(24);
        auto& k=impl_->mask_pre;
        // "fswinimagepreds32nh" is the same kernel without the (never reached) upper
        // exponent clamp; the mask variant keeps the clamp, which is the same function.
        const std::string pre_name = s.kern.count("fswinimagepreds32nh") ? "fswinimagepreds32nh" : "fswinimagepreds32";
        if (s.kern.count(pre_name)) {
            impl_->original_pre=&s.kern.at(pre_name);
            k.create(s.ctx,(adapters/"mask_pre_fp32.spv").string(),
                {s.act.handle,s.act.handle,s.wgt.handle,s.wgt.handle,s.wgt.handle,s.noise_buf.handle,impl_->mask_rect.handle},
                sizeof(PushFSwin)+sizeof(PushPreImage),{&s.tex_in,&impl_->mask_image});
        } else if (s.kern.count("imgin16fast")) {
            impl_->original_pre=&s.kern.at("imgin16fast");
            k.create(s.ctx,(adapters/"mask_pre_round.spv").string(),
                {s.act.handle,s.wgt.handle,impl_->mask_rect.handle},sizeof(PushImgIn),{&s.tex_in,&impl_->mask_image});
        } else throw std::runtime_error("control mask pre-input variant unavailable");
        impl_->mask_resolve.create(s.ctx,(adapters/"runtime_control_mask.spv").string(),
            {impl_->mask_rect.handle},12,{&s.surf0,&s.tex_in,&impl_->mask_image});
    }
    {
        const std::string pn = s.kern.count("fswinimagepreds32nh") ? "fswinimagepreds32nh" : "fswinimagepreds32";
        if (s.kern.count(pn) && s.kern.count("fswinimagepost32")) {
            impl_->plain_pre = &s.kern.at(pn); impl_->plain_post = &s.kern.at("fswinimagepost32");
        }
    }
    // The post block with the Style grade, built over the same bindings as the graph's; it is always bound with
    // the set the plain pipeline would use (identically defined layouts), so only the pipeline differs.
    std::filesystem::path grade_spv;
    for (size_t i = 0; i + 1 < arguments.size(); ++i)
        if (arguments[i] == "--spv-dir") grade_spv = std::filesystem::path(arguments[i + 1]) / "g_fswinimagepost32_grade.spv";
    if (s.kern.count("fswinimagepost32") && std::filesystem::exists(grade_spv)) {
        impl_->graph_post = &s.kern.at("fswinimagepost32");
        impl_->post_grade.create(s.ctx, grade_spv.string(),
                                 {s.act.handle, s.act.handle, s.wgt.handle, s.wgt.handle, s.wgt.handle},
                                 impl_->graph_post->push_range, {&s.surf0, &s.surf1, &s.tex_in});
        impl_->style_grade = true;
        const std::filesystem::path accel_spv = grade_spv.parent_path() / "g_fswinimagepost32_grade_accel.spv";
        impl_->style_grade_accel = std::filesystem::exists(accel_spv);
        if (impl_->style_grade_accel)
            impl_->post_grade_accel.create(s.ctx, accel_spv.string(),
                                           {s.act.handle, s.act.handle, s.wgt.handle, s.wgt.handle, s.wgt.handle},
                                           impl_->graph_post->push_range, {&s.surf0, &s.surf1, &s.tex_in});
    }
    if (temporal_config.enable) {
        auto& t = impl_->temporal;
        // The temporal pre/post blocks are network kernels: the ACO bundle's own SPIR-V when it is in use.
        auto shaders = std::filesystem::canonical(temporal_config.shaders.empty()
            ? (!aco.empty() ? std::filesystem::path(aco) / "shaders/temporal"
               : installed ? data / "shaders/temporal" : root / "build/windows/rdna4/network/temporal")
            : std::filesystem::path(temporal_config.shaders));
        if (small_fp8_optimized) shaders = std::filesystem::canonical((impl_->small_fp8_performance ? sroot : xroot) / "shaders" / "temporal");
        if (silver_aardwold_optimized) shaders = std::filesystem::canonical(oroot / "shaders" / "temporal");
#if NR_INT4
        // with the int4 layers, the temporal pre/post variants built with their network's defines: <level>/shaders/temporal
        if (int4) shaders = std::filesystem::canonical(i4spv / "temporal");
#endif
        require_variant_profile(shaders);
        if (!inside(shaders))
            throw std::invalid_argument("temporal shaders must be inside NR root");
        const bool pre_nh = s.kern.count("fswinimagepreds32nh") != 0;
        const std::string pre_name = pre_nh ? "fswinimagepreds32nh" : "fswinimagepreds32";
        if (!s.kern.count(pre_name) || !s.kern.count("fswinimagepost32"))
            throw std::runtime_error("the temporal path requires the fused FP32 image kernels");
        t.original_pre = &s.kern.at(pre_name);
        t.original_post = &s.kern.at("fswinimagepost32");
        t.lw[0] = (mw + kTemporalBase - 1) / kTemporalBase;
        t.lh[0] = (mh + kTemporalBase - 1) / kTemporalBase;
        for (unsigned k = 1; k < kTemporalLevels; ++k) {
            t.lw[k] = (t.lw[k - 1] + 1) / 2;
            t.lh[k] = (t.lh[k - 1] + 1) / 2;
        }
        for (unsigned p = 0; p < 2; ++p)
            for (unsigned k = 0; k < kTemporalLevels; ++k)
                t.luma[p][k] = s.ctx.image(t.lw[k], t.lh[k], VK_FORMAT_R32_SFLOAT, false);
        // level 0 with the sampled usage too: flow0_sampled reads it through a sampler (the temporal pre and post
        // kernels). The image itself stays a storage image to the kernels that write it (no sampler of its own).
        for (unsigned k = 0; k < kTemporalLevels; ++k) {
            t.flow[k] = s.ctx.image(t.lw[k], t.lh[k], VK_FORMAT_R32G32_SFLOAT, k == 0, k != 0);
            if (k == 0) {   // in GENERAL like the others (a sampled image settles in SHADER_READ_ONLY_OPTIMAL)
                vkDestroySampler(s.ctx.device, t.flow[k].sampler, nullptr);
                t.flow[k].sampler = VK_NULL_HANDLE;
                s.ctx.transition(t.flow[k], VK_IMAGE_LAYOUT_GENERAL);
            }
        }
        // The five-tap reconstruction's merged centre tap is only valid under
        // linear filtering, and the motion field wants the same. nrvk creates
        // NEAREST + MIRRORED_REPEAT because that is the shipping colour
        // kernel's addressing; replace the sampler here rather than change a
        // production header.
        auto linear_sampler = [&] {
            VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
            si.magFilter = si.minFilter = VK_FILTER_LINEAR;
            si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
            si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            VkSampler sampler{};
            NRVK_CHECK(vkCreateSampler(s.ctx.device, &si, nullptr, &sampler));
            return sampler;
        };
        // (and its Style-grade twin where the RGBA32F one has it, or the grade would go)
        t.h16_ok = std::filesystem::exists(shaders / "temporal_post_fp32h16.spv") &&
                   (!std::filesystem::exists(shaders / "temporal_post_fp32_grade.spv") ||
                    std::filesystem::exists(shaders / "temporal_post_fp32h16_grade.spv"));
        t.h16 = t.h16_ok && t.h16_want;
        const VkFormat hist_format = t.h16 ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R32G32B32A32_SFLOAT;
        t.history = s.ctx.image(mw, mh, hist_format, true);
        vkDestroySampler(s.ctx.device, t.history.sampler, nullptr);
        t.history.sampler = linear_sampler();
        // Kept in GENERAL for its whole life: it is a transfer destination once
        // a frame and a sampled source once a frame, and GENERAL is valid for
        // both. The alternative is two layout transitions per frame to save
        // nothing measurable on an image this size.
        s.ctx.transition(t.history, VK_IMAGE_LAYOUT_GENERAL);
        // The finest flow level is written as a storage image and read as a
        // sampled one. Same VkImage and view, two descriptors; the alias does
        // not own the image, so it must never be handed to ctx.destroy.
        t.motion_sampler = linear_sampler();
        if (config.motion_point) {
            VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
            si.magFilter = si.minFilter = VK_FILTER_NEAREST;
            si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
            si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            NRVK_CHECK(vkCreateSampler(s.ctx.device, &si, nullptr, &t.motion_point_sampler));
        }
        t.flow0_sampled = t.flow[0];
        t.flow0_sampled.sampler = t.motion_sampler;
        // Single channel and float: a depth buffer's value is all this reads, and
        // the blit converts whatever the game hands over. With Motion Without Depth (the default, as NVIDIA's DLLs,
        // which never bind a depth) nothing copies into it or samples it (game_depth is false, the pre block's depth
        // branch is off): a 1x1 image fills the descriptor (4K: 33 MB).
        // ([Reuse] Disocclusion reads the game's depth here even with Motion Without Depth: full size with reuse.)
        t.depth = impl_->motion_without_depth && !config.reuse ? s.ctx.image(1, 1, VK_FORMAT_R32_SFLOAT, true)
                                              : s.ctx.image(mw, mh, VK_FORMAT_R32_SFLOAT, true);
        vkDestroySampler(s.ctx.device, t.depth.sampler, nullptr);
        t.depth.sampler = linear_sampler();
        s.ctx.transition(t.depth, VK_IMAGE_LAYOUT_GENERAL);
        {
            // runtime_depth.comp's layout: a sampled source, then t.depth as storage.
            nrvk::Context::Image depth_store = t.depth;
            depth_store.sampler = VK_NULL_HANDLE;
            impl_->depth_copy.create(s.ctx, (adapters / "runtime_depth.spv").string(), {}, 24,
                                     {&t.depth, &depth_store});
        }
        t.params = s.ctx.buffer(48);
        t.pre_params = s.ctx.buffer(48);

        for (unsigned p = 0; p < 2; ++p) {
            for (unsigned k = 0; k < kTemporalLevels; ++k) {
                // Binding 1 is the finer level this one halves; in mode 0 it is
                // not read, and the coarsest level is bound there as a valid
                // descriptor that nothing touches.
                auto* src = k ? &t.luma[p][k - 1] : &t.luma[p][kTemporalLevels - 1];
                t.luma_kernel[p][k].create(s.ctx, (shaders / "motion_luma.spv").string(), {},
                                           sizeof(Temporal::LumaPush),
                                           {&s.tex_in, src, &t.luma[p][k]});
                // Likewise, the coarsest flow pass runs with first=1 and never
                // reads flow_in, so it may point at its own output.
                const bool first = k == kTemporalLevels - 1;
                t.flow_kernel[p][k].create(s.ctx, (shaders / "motion_estimate.spv").string(), {},
                                           sizeof(Temporal::FlowPush),
                                           {&t.luma[p][k], &t.luma[1 - p][k],
                                            first ? &t.flow[k] : &t.flow[k + 1], &t.flow[k]});
            }
        }
        t.pingpong = true;   // one pass: the post block writes the next frame's history itself
        if (t.pingpong) {
            t.history_b = s.ctx.image(mw, mh, t.history.format, true);
            vkDestroySampler(s.ctx.device, t.history_b.sampler, nullptr);
            t.history_b.sampler = linear_sampler();
            s.ctx.transition(t.history_b, VK_IMAGE_LAYOUT_GENERAL);
        }
        // The storage view of a history image the post variant writes: the same
        // image and view, no sampler (an alias; it owns nothing).
        auto storage_of = [](const nrvk::Context::Image& im) {
            nrvk::Context::Image a = im; a.sampler = VK_NULL_HANDLE; return a;
        };
        {
            const bool tp_nh0 = pre_nh && std::filesystem::exists(shaders / "temporal_pre_fp32nh.spv");
            t.hp = std::getenv("NR_HPASS") && std::atoi(std::getenv("NR_HPASS")) &&
                   std::filesystem::exists(shaders / (tp_nh0 ? "temporal_pre_fp32nhhp.spv" : "temporal_pre_fp32hp.spv")) &&
                   std::filesystem::exists(shaders / "temporal_post_fp32hp.spv");
            if (t.hp) {
                t.hpass = s.ctx.image(mw, mh, VK_FORMAT_R32G32B32A32_SFLOAT, false);
                s.ctx.transition(t.hpass, VK_IMAGE_LAYOUT_GENERAL);
            }
        }
        nrvk::Context::Image (&hist_store)[2] = t.hist_store;
        hist_store[0] = storage_of(t.hist(0)); hist_store[1] = storage_of(t.hist(1));
        t.pre_buffers = {s.act.handle, s.act.handle, s.wgt.handle, s.wgt.handle, s.wgt.handle,
                         s.noise_buf.handle, t.pre_params.handle};   // binding 5: the noise table (image_input.glsl)
        t.post_buffers = {s.act.handle, s.act.handle, s.wgt.handle, s.wgt.handle, s.wgt.handle,
                          t.params.handle};
        for (unsigned c = 0; c < (t.pingpong ? 2u : 1u); ++c) {
            nrvk::Kernel& pre = t.pingpong ? t.pre_pp[c] : t.pre;
            nrvk::Kernel& post = t.pingpong ? t.post_pp[c] : t.post;
            // the no-upper-clamp temporal pre when the graph's pre qualified and the
            // package has it (the clamped one is the same function there).
            const bool tp_nh = pre_nh && std::filesystem::exists(shaders / "temporal_pre_fp32nh.spv");
            // (research NR_HPASS=1): the pre block hands the post its history.
            const std::string pre_spv = std::string(tp_nh ? "temporal_pre_fp32nh" : "temporal_pre_fp32") + (t.hp ? "hp.spv" : ".spv");
            pre.create(s.ctx, (shaders / pre_spv).string(), t.pre_buffers,
                       sizeof(PushFSwin) + sizeof(PushPreImage),
                       t.hp ? std::vector<nrvk::Context::Image*>{&s.tex_in, &t.flow0_sampled, &t.hist(c), &t.depth, &t.hpass}
                            : std::vector<nrvk::Context::Image*>{&s.tex_in, &t.flow0_sampled, &t.hist(c), &t.depth});
            // The post variant reads the same parameter buffer, the motion field and
            // the history the pre variant does: its blend is gated by the same term.
            const std::string post_name = t.hp ? "temporal_post_fp32hp" : "temporal_post_fp32";
            const std::vector<nrvk::Context::Image*> post_images = t.hp
                ? std::vector<nrvk::Context::Image*>{&s.surf0, t.pingpong ? &hist_store[c ^ 1u] : &s.surf1, &s.tex_in,
                                                     &t.flow0_sampled, &t.hist(c), &t.hpass}
                : std::vector<nrvk::Context::Image*>{&s.surf0, t.pingpong ? &hist_store[c ^ 1u] : &s.surf1, &s.tex_in,
                                                     &t.flow0_sampled, &t.hist(c)};
            post.create(s.ctx, (shaders / (post_name + ".spv")).string(),
                        {s.act.handle, s.act.handle, s.wgt.handle, s.wgt.handle, s.wgt.handle,
                         t.params.handle},
                        sizeof(PushFSwin) + sizeof(PushUps) + sizeof(PushImageTail), post_images);
            // Its Style-grade twin (bound with post's sets at dispatch); without it no pass is graded.
            if (impl_->style_grade && std::filesystem::exists(shaders / (post_name + "_grade.spv")))
                (t.pingpong ? t.post_grade_pp[c] : t.post_grade).create(s.ctx, (shaders / (post_name + "_grade.spv")).string(),
                        {s.act.handle, s.act.handle, s.wgt.handle, s.wgt.handle, s.wgt.handle,
                         t.params.handle},
                        sizeof(PushFSwin) + sizeof(PushUps) + sizeof(PushImageTail), post_images);
            else impl_->style_grade = false;
            // and its closed-form twin (Style Grade Acceleration); a folder without them grades in the table form
            if (impl_->style_grade && impl_->style_grade_accel && std::filesystem::exists(shaders / (post_name + "_grade_accel.spv")))
                (t.pingpong ? t.post_grade_accel_pp[c] : t.post_grade_accel).create(s.ctx,
                        (shaders / (post_name + "_grade_accel.spv")).string(),
                        {s.act.handle, s.act.handle, s.wgt.handle, s.wgt.handle, s.wgt.handle,
                         t.params.handle},
                        sizeof(PushFSwin) + sizeof(PushUps) + sizeof(PushImageTail), post_images);
            else impl_->style_grade_accel = false;
            // The RGBA16F history's post (History Precision 16), over the same images: the sets are the same,
            // only the history store's format differs (Impl::switch_history).
            if (t.h16_ok && !t.hp && t.pingpong) {
                t.post16_pp[c].create(s.ctx, (shaders / "temporal_post_fp32h16.spv").string(),
                        {s.act.handle, s.act.handle, s.wgt.handle, s.wgt.handle, s.wgt.handle, t.params.handle},
                        sizeof(PushFSwin) + sizeof(PushUps) + sizeof(PushImageTail), post_images);
                if (impl_->style_grade)
                    t.post16_grade_pp[c].create(s.ctx, (shaders / "temporal_post_fp32h16_grade.spv").string(),
                        {s.act.handle, s.act.handle, s.wgt.handle, s.wgt.handle, s.wgt.handle, t.params.handle},
                        sizeof(PushFSwin) + sizeof(PushUps) + sizeof(PushImageTail), post_images);
                if (impl_->style_grade && impl_->style_grade_accel) {
                    if (std::filesystem::exists(shaders / "temporal_post_fp32h16_grade_accel.spv"))
                        t.post16_grade_accel_pp[c].create(s.ctx, (shaders / "temporal_post_fp32h16_grade_accel.spv").string(),
                            {s.act.handle, s.act.handle, s.wgt.handle, s.wgt.handle, s.wgt.handle, t.params.handle},
                            sizeof(PushFSwin) + sizeof(PushUps) + sizeof(PushImageTail), post_images);
                    else impl_->style_grade_accel = false;
                }
            }
        }
        if (!t.post16_pp[0].device) t.h16_ok = t.h16 = false;
        t.history_strength = temporal_config.history_strength;
        t.enabled = true;
        // Later-pass histories are allocated when a caller actually runs those passes.
    }
    // Style Grade Acceleration needs every grade twin in closed form; a shader folder without them grades step by step
    if (impl_->style_grade && !impl_->style_grade_accel)
        nr::logf("[nr] Style grade acceleration: the shader folder has no *_grade_accel pipelines; Natural and "
                 "Cinematic are graded step by step");
    if(transfer != Transfer::Identical) {
        for(VkFormat format : {transfer == Transfer::Encoded ? unorm : config.colour_format,
                               VK_FORMAT_R32G32B32A32_SFLOAT}) {
            VkFormatProperties properties{};vkGetPhysicalDeviceFormatProperties(host.physical,format,&properties);
            const VkFormatFeatureFlags need=VK_FORMAT_FEATURE_BLIT_SRC_BIT|VK_FORMAT_FEATURE_BLIT_DST_BIT;
            if((properties.optimalTilingFeatures&need)!=need)
                throw std::runtime_error("NR format conversion requires source/destination blit support");
        }
    }
    // Only the 8-bit path needs the private transfer image: it exists to keep an
    // *_SRGB view from applying its transfer function to the bits, not to
    // convert anything. The wide Wayland formats blit straight through.
    if(transfer == Transfer::Encoded) {
        auto& im=impl_->encoded;im.w=config.width;im.h=config.height;im.format=unorm;
        VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        info.imageType=VK_IMAGE_TYPE_2D;info.format=unorm;info.extent={im.w,im.h,1};
        info.mipLevels=info.arrayLayers=1;info.samples=VK_SAMPLE_COUNT_1_BIT;
        info.tiling=VK_IMAGE_TILING_OPTIMAL;
        info.usage=VK_IMAGE_USAGE_TRANSFER_SRC_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        NRVK_CHECK(vkCreateImage(host.device,&info,nullptr,&im.handle));
        VkMemoryRequirements req{};vkGetImageMemoryRequirements(host.device,im.handle,&req);
        uint32_t type=s.ctx.mem.memoryTypeCount;
        for(uint32_t i=0;i<s.ctx.mem.memoryTypeCount;++i)
            if((req.memoryTypeBits&(1u<<i))&&(s.ctx.mem.memoryTypes[i].propertyFlags&VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {type=i;break;}
        if(type==s.ctx.mem.memoryTypeCount)throw std::runtime_error("no device-local transfer image memory");
        VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocation.allocationSize=req.size;allocation.memoryTypeIndex=type;
        NRVK_CHECK(vkAllocateMemory(host.device,&allocation,nullptr,&im.memory));
        NRVK_CHECK(vkBindImageMemory(host.device,im.handle,im.memory,0));
        s.ctx.transition(im,VK_IMAGE_LAYOUT_GENERAL);
    }
    if (config.reuse) {
        auto& t = impl_->temporal;
        const char* files[] = {"runtime_reuse_store.spv", "runtime_reuse_motion.spv", "runtime_reuse_stat_max.spv",
                               "runtime_reuse_stat.spv", "runtime_reuse_warp.spv"};
        const char* missing = nullptr;
        for (const char* f : files) if (!missing && !std::filesystem::exists(adapters / f)) missing = f;
        if (!t.enabled || mask_config.width)
            nr::logf("[nr] [Reuse] needs the temporal path and no control mask: the network runs on every frame");
        else if (missing)
            nr::logf("[nr] [Reuse] %s is missing from %s: the network runs on every frame", missing, adapters.string().c_str());
        else {
            impl_->reuse = true;
            impl_->reuse_edit = s.ctx.image(mw, mh, VK_FORMAT_R16G16B16A16_SFLOAT, false);
            s.ctx.transition(impl_->reuse_edit, VK_IMAGE_LAYOUT_GENERAL);
            for (auto& a : impl_->reuse_acc) {
                a = s.ctx.image(t.lw[0], t.lh[0], VK_FORMAT_R32G32_SFLOAT, false);
                s.ctx.transition(a, VK_IMAGE_LAYOUT_GENERAL);
            }
            impl_->reuse_stat_buffer = s.ctx.buffer(32, true);   // zeroed: no largest length yet (words 2-4: the cut detector's)
            std::memset(impl_->reuse_stat_buffer.mapped, 0, 32);
            impl_->reuse_store.create(s.ctx, (adapters / "runtime_reuse_store.spv").string(), {}, 8,
                                      {&s.tex_in, &s.surf0, &impl_->reuse_edit});
            for (unsigned k = 0; k < 2; ++k) {
                // writes acc[k], composed onto acc[k ^ 1]
                impl_->reuse_motion[k].create(s.ctx, (adapters / "runtime_reuse_motion.spv").string(), {}, 20,
                                              {&t.flow[0], &impl_->reuse_acc[k ^ 1], &impl_->reuse_acc[k]});
                impl_->reuse_stat_max[k].create(s.ctx, (adapters / "runtime_reuse_stat_max.spv").string(),
                                                {impl_->reuse_stat_buffer.handle}, 32, {&impl_->reuse_acc[k]});
                impl_->reuse_stat[k].create(s.ctx, (adapters / "runtime_reuse_stat.spv").string(),
                                            {impl_->reuse_stat_buffer.handle}, 32, {&impl_->reuse_acc[k]});
                impl_->reuse_warp[k].create(s.ctx, (adapters / "runtime_reuse_warp.spv").string(),
                                            {impl_->reuse_stat_buffer.handle}, 24,
                                            {&s.tex_in, &s.surf0, &impl_->reuse_edit, &impl_->reuse_acc[k]});
            }
            if (std::filesystem::exists(adapters / "runtime_reuse_warp_fix.spv")) {
                auto& r = *impl_;
                r.reuse_dep = s.ctx.image(t.depth.w, t.depth.h, VK_FORMAT_R32_SFLOAT, false);
                s.ctx.transition(r.reuse_dep, VK_IMAGE_LAYOUT_GENERAL);
                r.reuse_src = s.ctx.image(s.tex_in.w, s.tex_in.h, s.tex_in.format, true, false, false);
                s.ctx.transition(r.reuse_src, VK_IMAGE_LAYOUT_GENERAL);
                if (std::filesystem::exists(adapters / "runtime_reuse_cut_terms.spv") &&
                    std::filesystem::exists(adapters / "runtime_reuse_cut_sum.spv")) {
                    const uint32_t gw = (t.lw[0] + 1) / 2, gh = (t.lh[0] + 1) / 2;
                    for (auto& l : r.reuse_cut_luma) { l = s.ctx.image(gw, gh, VK_FORMAT_R32_SFLOAT, false); s.ctx.transition(l, VK_IMAGE_LAYOUT_GENERAL); }
                    r.reuse_cut_tbuf = s.ctx.buffer(VkDeviceSize(gw) * gh * 8);
                    for (unsigned k = 0; k < 2; ++k)   // reads luma[k ^ 1] (the previous frame's grid), writes luma[k]
                        r.reuse_cut_terms[k].create(s.ctx, (adapters / "runtime_reuse_cut_terms.spv").string(),
                                                    {r.reuse_stat_buffer.handle, r.reuse_cut_tbuf.handle}, 40,
                                                    {&s.tex_in, &t.flow[0], &r.reuse_cut_luma[k ^ 1], &r.reuse_cut_luma[k]});
                    r.reuse_cut_sum.create(s.ctx, (adapters / "runtime_reuse_cut_sum.spv").string(),
                                           {r.reuse_stat_buffer.handle, r.reuse_cut_tbuf.handle}, 40);
                }
                // Blend (Disocclusion's depth and the edit frame's input are kept above); missing its pass: the fresh edit alone
                // the carried edit's other image: Blend's copy of the previous edit, Snap's carried edit
                r.reuse_carry = s.ctx.image(mw, mh, VK_FORMAT_R16G16B16A16_SFLOAT, false);
                s.ctx.transition(r.reuse_carry, VK_IMAGE_LAYOUT_GENERAL);
                if (std::filesystem::exists(adapters / "runtime_reuse_snap_prep.spv") && std::filesystem::exists(adapters / "runtime_reuse_snap_box.spv") &&
                    std::filesystem::exists(adapters / "runtime_reuse_snap_apply.spv")) {
                    r.reuse_snap_cw = (mw + 3) / 4; r.reuse_snap_ch = (mh + 3) / 4;
                    for (auto& im : r.reuse_snap_img) {
                        im = s.ctx.image(r.reuse_snap_cw, r.reuse_snap_ch, VK_FORMAT_R32G32B32A32_SFLOAT, false);
                        s.ctx.transition(im, VK_IMAGE_LAYOUT_GENERAL);
                    }
                    r.reuse_snap_prep.create(s.ctx, (adapters / "runtime_reuse_snap_prep.spv").string(), {}, 16,
                                             {&s.tex_in, &r.reuse_carry, &r.reuse_snap_img[0], &r.reuse_snap_img[1]});
                    r.reuse_snap_coef.create(s.ctx, (adapters / "runtime_reuse_snap_box.spv").string(), {}, 20,
                                             {&r.reuse_snap_img[0], &r.reuse_snap_img[1], &r.reuse_snap_img[2], &r.reuse_snap_img[3]});
                    r.reuse_snap_mean.create(s.ctx, (adapters / "runtime_reuse_snap_box.spv").string(), {}, 20,
                                             {&r.reuse_snap_img[2], &r.reuse_snap_img[3], &r.reuse_snap_img[4], &r.reuse_snap_img[5]});
                    r.reuse_snap_apply.create(s.ctx, (adapters / "runtime_reuse_snap_apply.spv").string(), {}, 24,
                                              {&s.tex_in, &r.reuse_carry, &r.reuse_snap_img[4], &r.reuse_snap_img[5], &s.surf0});
                }
                if (std::filesystem::exists(adapters / "runtime_reuse_store_blend.spv")) {
                    r.reuse_store_blend.create(s.ctx, (adapters / "runtime_reuse_store_blend.spv").string(), {}, 44,
                                               {&s.tex_in, &s.surf0, &r.reuse_edit, &r.reuse_carry, &t.flow[0], &t.depth, &r.reuse_dep,
                                                &r.reuse_src});
                }
                for (unsigned k = 0; k < 2; ++k)
                    r.reuse_warp_fix[k].create(s.ctx, (adapters / "runtime_reuse_warp_fix.spv").string(), {r.reuse_stat_buffer.handle}, 64,
                                               {&s.tex_in, &s.surf0, &r.reuse_edit, &r.reuse_acc[k], &t.depth, &r.reuse_dep, &r.reuse_src,
                                                &r.reuse_carry});
            }
        }
    }
    impl_->post_alpha = NR_POST_ALPHA && s.kern.count("fswinimagepost32");
    timer.mark("adapters");
    // Built: from here on the caller serialises this runtime's submits itself.
    s.ctx.queue_lock = nullptr; s.ctx.queue_unlock = nullptr;
    s.ctx.defer_transitions = false;   // its pending transitions stay for the first recording
    s.ctx.registry_only = false;
    // A whole network (its own memory): the image bytes a runtime of it takes per frame pixel, with the feature's
    // history made at its first recording, and the biggest frame its memory runs - what an image heap for the
    // runtimes built inside frames in this memory has to hold (Runtime::image_heap_wanted).
    if (!config.share && s.arenas && !config.plan_only) {
        const double px = double(config.width) * double(config.height);
        const double hist = double(impl_->temporal.history.w) * impl_->temporal.history.h * (impl_->temporal.h16 ? 8 : 16);
        s.arenas->bytes_per_px = (double(s.ctx.image_bytes) + hist) / px * 1.05;
        s.arenas->max_px = px * std::max(1.0, config.capacity);   // the frames its arena has room for; px_unfit beyond
    }
    nr::logf("[nr] runtime %ux%u built in %.2fs: %s", config.width, config.height, timer.total(),
             timer.text().c_str());
}

Runtime::~Runtime() = default;

std::shared_ptr<const RuntimeCore> Runtime::share_for(uint32_t width, uint32_t height) const {
    const auto& s = impl_->session;
    if (!s.core || !width || !height) return nullptr;
    const auto native = make_native_plan(width, height, impl_->network);
    if (native.width != impl_->work_w || native.height != impl_->work_h || height > s.core->source_h) return nullptr;
    auto c = std::make_shared<RuntimeCore>();
    c->graph = s.core; c->slot = s.arenas; c->arguments = impl_->share_arguments; c->network = impl_->network;
    c->work_w = impl_->work_w; c->work_h = impl_->work_h;
    c->source_w = s.core->source_w; c->source_h = s.core->source_h;
    return c;
}

void plan_extent(const RuntimeCore& plan, uint32_t* work_w, uint32_t* work_h, uint32_t* source_h) {
    *work_w = plan.work_w; *work_h = plan.work_h; *source_h = plan.source_h;
}

void working_extent(NetworkModel model, float scale, uint32_t width, uint32_t height, uint32_t* work_w,
                    uint32_t* work_h) {
    const auto native = make_native_plan(model_extent(width, scale), model_extent(height, scale), model);
    *work_w = native.width; *work_h = native.height;
}

uint32_t plan_height(NetworkModel model, float scale, uint32_t width, uint32_t height) {
    uint32_t ww = 0, wh = 0, tw = 0, th = 0;
    working_extent(model, scale, width, height, &ww, &wh);
    uint32_t best = height;
    // A working extent is at most a reduction step (128 rows) taller than the frame; frames up to it are tried.
    for (uint32_t h = height + 1; h <= wh && h <= height + 256; ++h) {
        working_extent(model, scale, width, h, &tw, &th);
        if (tw == ww && th == wh) best = h;
    }
    return best;
}

std::shared_ptr<const RuntimeCore> Runtime::plan() const {
    const auto& s = impl_->session;
    if (!s.core) return nullptr;
    auto c = std::make_shared<RuntimeCore>();
    c->graph = s.core; c->arguments = impl_->share_arguments; c->network = impl_->network;
    c->work_w = impl_->work_w; c->work_h = impl_->work_h;
    c->source_w = s.core->source_w; c->source_h = s.core->source_h;
    return c;
}

std::shared_ptr<const RuntimeCore> Runtime::with_slot_of(const std::shared_ptr<const RuntimeCore>& plan) const {
    const auto& s = impl_->session;
    if (!plan || !plan->graph || !s.arenas || plan->arguments != impl_->share_arguments || plan->network != impl_->network)
        return nullptr;
    const GraphCore& g = *plan->graph;
    const GraphArenas& a = *s.arenas;
    if (a.weights_hash != g.weights_hash || a.weights_end != g.weights_end || a.act->cap < g.act_total ||
        a.wgt_cap < g.weights_end + g.tail.size())
        return nullptr;
    auto c = std::make_shared<RuntimeCore>(*plan);
    c->slot = s.arenas;
    return c;
}

const void* Runtime::network_id() const { return impl_->session.arenas.get(); }

std::shared_ptr<ActArenaRef> Runtime::act_arena() const {
    const auto& s = impl_->session;
    if (!s.arenas || !s.arenas->act) return nullptr;
    return std::make_shared<ActArenaRef>(ActArenaRef{s.arenas->act});
}
const void* Runtime::act_id() const {
    const auto& s = impl_->session;
    return s.arenas ? static_cast<const void*>(s.arenas->act.get()) : nullptr;
}
uint64_t act_arena_bytes(const ActArenaRef& a) { return a.act ? a.act->cap : 0; }
const void* act_arena_id(const ActArenaRef& a) { return a.act.get(); }

const std::string& Runtime::network_note() const { return impl_->network_note; }
bool Runtime::motion_without_depth() const { return impl_->motion_without_depth; }

// What Runtime::image_heap_wanted / allocate_image_heap / adopt_image_heap pass around.
struct ImageHeapRef { std::shared_ptr<nrvk::ImageHeap> heap; };

uint64_t Runtime::image_heap_wanted() const {
    const auto& a = impl_->session.arenas;
    if (!a || a->bytes_per_px <= 0 || a->max_px <= 0) return 0;
    const VkDeviceSize region =
        (VkDeviceSize(a->bytes_per_px * std::max(a->max_px, a->px_unfit * 1.1)) + 65535) / 65536 * 65536;
    return a->images && a->images->region_cap >= region ? 0 : region;
}

std::shared_ptr<ImageHeapRef> allocate_image_heap(const HostDevice& host, uint64_t region) {
    runtime_dispatch::Scope physical_scope(host.instance, host.physical_dispatch);
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};   // the memory type our images take
    ii.imageType = VK_IMAGE_TYPE_2D; ii.format = VK_FORMAT_R32G32B32A32_SFLOAT; ii.extent = {8, 8, 1};
    ii.mipLevels = ii.arrayLayers = 1; ii.samples = VK_SAMPLE_COUNT_1_BIT; ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
               VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkImage probe{};
    if (vkCreateImage(host.device, &ii, nullptr, &probe) != VK_SUCCESS) return nullptr;
    VkMemoryRequirements req{}; vkGetImageMemoryRequirements(host.device, probe, &req);
    vkDestroyImage(host.device, probe, nullptr);
    VkPhysicalDeviceMemoryProperties mem{}; vkGetPhysicalDeviceMemoryProperties(host.physical, &mem);
    uint32_t type = mem.memoryTypeCount;
    for (uint32_t i = 0; i < mem.memoryTypeCount; ++i)
        if ((req.memoryTypeBits & (1u << i)) && (mem.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            type = i; break;
        }
    if (type == mem.memoryTypeCount) return nullptr;
    auto heap = std::make_shared<nrvk::ImageHeap>();
    heap->device = host.device; heap->type = type; heap->region_cap = region;
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    alloc.allocationSize = region * 2; alloc.memoryTypeIndex = type;
    if (vkAllocateMemory(host.device, &alloc, nullptr, &heap->memory) != VK_SUCCESS) return nullptr;
    auto ref = std::make_shared<ImageHeapRef>();
    ref->heap = std::move(heap);
    return ref;
}

void Runtime::adopt_image_heap(const std::shared_ptr<ImageHeapRef>& ref) {
    auto& a = impl_->session.arenas;
    if (!a || !ref || !ref->heap) return;
    if (a->images && a->images->region_cap >= ref->heap->region_cap) return;
    a->images = ref->heap;   // the old one stays with the runtimes in it
    nr::logf("[nr] image heap for the network's frame sizes: 2 x %.0f MiB", double(a->images->region_cap) / (1 << 20));
}

const void* core_network(const RuntimeCore& core) {
    return core.slot ? static_cast<const void*>(core.slot.get())
                     : core.graph ? static_cast<const void*>(core.graph->arenas.get()) : nullptr;
}
std::shared_ptr<ActArenaRef> core_act_arena(const RuntimeCore& core) {
    GraphArenas* a = core.slot ? core.slot.get() : core.graph ? core.graph->arenas.get() : nullptr;
    return a && a->act ? std::make_shared<ActArenaRef>(ActArenaRef{a->act}) : nullptr;
}
bool network_offloaded(const RuntimeCore& core) {
    const GraphArenas* a = core.slot ? core.slot.get() : core.graph ? core.graph->arenas.get() : nullptr;
    return a && !a->wgt.handle && !a->host_weights.empty();
}
uint64_t network_ram_bytes(const RuntimeCore& core) {
    const GraphArenas* a = core.slot ? core.slot.get() : core.graph ? core.graph->arenas.get() : nullptr;
    return a ? a->host_weights.size() : 0;
}

static bool adopt_for(nrvk::Context& ctx, const HostDevice& host) {
    std::string why;
    if (!ctx.set_arch(host.arch, &why)) {
        nr::logf("[nr] the network's memory cannot be moved: %s", why.c_str());
        return false;
    }
    if (!ctx.adopt(host.instance, host.physical, host.device, host.queue, host.queue_family, host.pipeline_robustness, &why)) {
        nr::logf("[nr] the network's memory cannot be moved: %s", why.c_str());
        return false;
    }
    ctx.queue_lock = host.queue_lock; ctx.queue_unlock = host.queue_unlock;
    ctx.buffer_device_address = host.buffer_device_address;
    return true;
}

// Offload in two halves: the read-back on a worker thread (nothing of the network changes), the release on the thread
// that records (the render thread reads these arenas while it picks an activation arena for a build).
bool download_network_weights(const HostDevice& host, const RuntimeCore& core, std::vector<uint8_t>& out) {
    const GraphArenas* a = core.slot ? core.slot.get() : core.graph ? core.graph->arenas.get() : nullptr;
    if (!a || !a->wgt.handle || !a->weights_end) return false;
    nrvk::Context ctx;
    if (!adopt_for(ctx, host)) return false;
    try {
        std::vector<uint8_t> w(a->weights_end);
        ctx.download(const_cast<nrvk::Buffer&>(a->wgt), 0, w.data(), w.size());
        out = std::move(w);
    } catch (const std::exception& e) {
        nr::logf("[nr] the network's weights could not be read back: %s", e.what());
        return false;
    }
    return true;
}

void release_network(const RuntimeCore& core, std::vector<uint8_t>&& weights) {
    GraphArenas* a = core.slot ? core.slot.get() : core.graph ? core.graph->arenas.get() : nullptr;
    if (!a || !a->wgt.handle || weights.size() != a->weights_end) return;
    a->host_weights = std::move(weights);
    if (a->noise.device) a->noise.destroy();
    a->noise = nrvk::Kernel{};
    if (a->wgt.mapped) vkUnmapMemory(a->device, a->wgt.memory);
    vkDestroyBuffer(a->device, a->wgt.handle, nullptr);
    vkFreeMemory(a->device, a->wgt.memory, nullptr);
    a->wgt = nrvk::Buffer{};
    if (a->wgt_e.mapped) vkUnmapMemory(a->device, a->wgt_e.memory);
    if (a->wgt_e.handle) vkDestroyBuffer(a->device, a->wgt_e.handle, nullptr);
    if (a->wgt_e.memory) vkFreeMemory(a->device, a->wgt_e.memory, nullptr);
    a->wgt_e = nrvk::Buffer{};
    a->act_want = a->act_need ? a->act_need : a->act ? a->act->cap : a->act_want;
    a->act.reset();
    a->loaded = 0;
}

bool offload_network(const HostDevice& host, const RuntimeCore& core) {
    std::vector<uint8_t> w;
    if (!download_network_weights(host, core, w)) return false;
    release_network(core, std::move(w));
    return network_offloaded(core);
}

bool reload_network(const HostDevice& host, const RuntimeCore& core, const std::shared_ptr<ActArenaRef>& act, double slack) {
    GraphArenas* a = core.slot ? core.slot.get() : core.graph ? core.graph->arenas.get() : nullptr;
    if (!a || a->wgt.handle || a->host_weights.empty()) return false;
    nrvk::Context ctx;
    if (!adopt_for(ctx, host)) return false;
    // everything made first, committed together: a failure leaves the network as it was (offloaded)
    std::shared_ptr<GraphAct> arena = a->act;
    if (!arena) {
        if (act && act->act && act->act->device == a->device && act->act->cap >= a->act_want) {
            arena = act->act;
            if (ctx.rdna3 && arena && !arena->twin.handle && arena->cap) {
                arena->twin = ctx.buffer(VkDeviceSize(arena->cap) * 2);
            }
        } else {
            auto g = std::make_shared<GraphAct>();
            g->device = a->device; g->cap = size_t(double(a->act_want) * std::max(1.0, slack) + 255) / 256 * 256;
            nr::vram::Scope kind(nr::vram::kActivations);
            g->buf = ctx.buffer(g->cap, false, /*device_address=*/true);   // freed by ~GraphAct if what follows throws
            if (ctx.rdna3) {
                g->twin = ctx.buffer(VkDeviceSize(g->cap) * 2);
            }
            arena = std::move(g);
        }
    } else if (ctx.rdna3 && !arena->twin.handle && arena->cap) {
        arena->twin = ctx.buffer(VkDeviceSize(arena->cap) * 2);
    }
    nrvk::Buffer w{}, w_e{};
    nr::vram::Scope kind(nr::vram::kWeights);
    try {
        w = ctx.buffer(a->wgt_cap);
        if (ctx.rdna3) {
            w_e = ctx.buffer(VkDeviceSize(a->wgt_cap) * 2);
        }
        ctx.upload(w, 0, a->host_weights.data(), a->host_weights.size());
        if (ctx.rdna3) {
            std::array<uint16_t, 256> to_f16{};
            for (int i = 0; i < 256; ++i) to_f16[size_t(i)] = tin::f_to_f16(tin::e4m3_to_f(uint8_t(i)));
            std::vector<uint8_t> f16_buf(a->host_weights.size() * 2);
            uint16_t* out = reinterpret_cast<uint16_t*>(f16_buf.data());
            for (size_t i = 0; i < a->host_weights.size(); ++i) out[i] = to_f16[a->host_weights[i]];
            ctx.upload(w_e, 0, f16_buf.data(), f16_buf.size());
        }
    } catch (...) {
        if (w.handle) ctx.destroy(w);
        if (w_e.handle) ctx.destroy(w_e);
        throw;
    }
    a->wgt = w;
    if (ctx.rdna3) a->wgt_e = w_e;
    a->act = std::move(arena);
    a->loaded = 0;   // the tail and the noise fields: the first recording (retarget)
    std::vector<uint8_t>().swap(a->host_weights);
    return true;
}

bool core_runs(const RuntimeCore& c, uint32_t width, uint32_t height) {
    const auto native = make_native_plan(width, height, c.network);
    return native.width == c.work_w && native.height == c.work_h && height <= c.source_h;
}

void release_image_heap(const RuntimeCore& core) {
    GraphArenas* a = core.slot ? core.slot.get() : core.graph ? core.graph->arenas.get() : nullptr;
    if (a) a->images.reset();
}

bool image_heap_fits(const RuntimeCore& core, uint32_t width, uint32_t height) {
    const GraphArenas* a = core.slot ? core.slot.get() : core.graph ? core.graph->arenas.get() : nullptr;
    return a && a->images && a->bytes_per_px > 0 &&
           a->images->region_cap >= VkDeviceSize(a->bytes_per_px * double(width) * double(height));
}

bool Runtime::owns_image_memory() const {
    return impl_->session.share && !impl_->heap;
}

bool Runtime::history_slots(uint64_t feature, ColourFrame* read, ColourFrame* write) const {
    const auto it = impl_->slot_pairs.find(feature);
    if (it == impl_->slot_pairs.end()) return false;
    auto& t = impl_->temporal;
    const auto& r = t.hist(it->second.first);
    const auto& w = t.hist(it->second.second);
    *read = {}; read->image = r.handle; read->format = r.format; read->width = r.w; read->height = r.h;
    *write = {}; write->image = w.handle; write->format = w.format; write->width = w.w; write->height = w.h;
    return true;
}
void Runtime::set_history_weight_hook(HistoryWeightHook hook) { impl_->weight_hook = std::move(hook); }
bool Runtime::carry_history(VkCommandBuffer cmd, const Runtime& from, uint64_t feature) {
    auto& t = impl_->temporal;
    auto& ft = from.impl_->temporal;
    if (!cmd || !feature || !t.enabled || !ft.enabled || from.stale() || stale())
        return false;
    impl_->gpu_uses.touch(); from.impl_->gpu_uses.touch();
    if (impl_->heap) impl_->heap->uses[impl_->heap_region].touch();
    if (from.impl_->heap) from.impl_->heap->uses[from.impl_->heap_region].touch();
    const auto fit = from.impl_->features.find(feature);
    if (fit == from.impl_->features.end() || !fit->second.latch) return false;
    // What the feature's next frame would have read there: the bound history, or its own image (rotation: the
    // image its slot names).
    if (from.impl_->rotation() && fit->second.slot < 0) return false;
    const nrvk::Context::Image& src = from.impl_->rotation() ? ft.hist(uint32_t(fit->second.slot))
                                      : from.impl_->bound_feature == feature ? ft.hist(ft.hcur) : fit->second.history;
    if (!src.handle) return false;
    auto& s = impl_->session;
    auto it = impl_->features.find(feature);
    if (impl_->rotation()) {   // into the image this runtime's next recording of the feature reads
        if (it == impl_->features.end()) it = impl_->features.emplace(feature, impl_->make_feature()).first;
        Impl::FeatureState& fs = it->second;
        if (fs.slot < 0) fs.slot = int(impl_->free_slot(cmd, &fs, t.hcur, ~0u));
        nrvk::Context::Image& dst = t.hist(uint32_t(fs.slot));
        barrier(cmd, src.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        barrier(cmd, dst.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_TRANSFER_WRITE_BIT);
        VkImageBlit b{};
        b.srcSubresource = b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        b.srcOffsets[1] = {int32_t(src.w), int32_t(src.h), 1};
        b.dstOffsets[1] = {int32_t(dst.w), int32_t(dst.h), 1};
        const VkFilter filter = impl_->filters_linearly(src.format) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        nrvk::blit(s.ctx.physical, s.ctx.device, cmd, src.handle, src.format, VK_IMAGE_LAYOUT_GENERAL, dst.handle,
                   dst.format, VK_IMAGE_LAYOUT_GENERAL, 1, &b, filter);
        barrier(cmd, dst.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
        barrier(cmd, src.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0);
        fs.cleared = true;
        fs.latch = true;
        fs.seed = fit->second.seed;
        fs.parity = fit->second.parity;
        fs.input = fit->second.input;
        return true;
    }
    if (it == impl_->features.end()) {
        Impl::FeatureState made{};
        // sampled as well, as temporal.history is: the temporal kernels read a feature's history through a sampler
        made.history = s.ctx.image(t.history.w, t.history.h, t.history.format, true, false);
        it = impl_->features.emplace(feature, made).first;
    }
    Impl::FeatureState& fs = it->second;
    // Into what this runtime's next recording of the feature reads: the bound history when it is bound, else its
    // own image (record_all copies that in when it binds it).
    const bool bound = impl_->bound_feature == feature;
    nrvk::Context::Image& dst = bound ? t.hist(t.hcur) : fs.history;
    const VkImageLayout dst_from = bound || fs.cleared ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
    barrier(cmd, src.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    barrier(cmd, dst.handle, dst_from, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_ACCESS_TRANSFER_WRITE_BIT);
    VkImageBlit b{};
    b.srcSubresource = b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    b.srcOffsets[1] = {int32_t(src.w), int32_t(src.h), 1};
    b.dstOffsets[1] = {int32_t(dst.w), int32_t(dst.h), 1};
    const VkFilter filter = impl_->filters_linearly(src.format) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    nrvk::blit(s.ctx.physical, s.ctx.device, cmd, src.handle, src.format, VK_IMAGE_LAYOUT_GENERAL, dst.handle, dst.format,
               VK_IMAGE_LAYOUT_GENERAL, 1, &b, filter);
    barrier(cmd, dst.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    barrier(cmd, src.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0);
    dst.layout = VK_IMAGE_LAYOUT_GENERAL;
    if (!bound) fs.cleared = true;
    // The feature goes on as it was: history consumed, the noise counter where it was.
    fs.latch = true;
    fs.seed = fit->second.seed;
    fs.parity = fit->second.parity;
    fs.input = fit->second.input;
    return true;
}

bool Runtime::stale() const {
    const auto& h = impl_->heap;
    return h && h->gen[impl_->heap_region] != impl_->heap_gen;
}

uint32_t Runtime::model_width() const { return impl_->mw; }
uint32_t Runtime::model_height() const { return impl_->mh; }
NetworkModel Runtime::network() const { return impl_->network; }
bool Runtime::small_fp8_optimized() const { return impl_->small_fp8_optimized; }
bool Runtime::silver_aardwold_optimized() const { return impl_->silver_aardwold_optimized; }
#if NR_INT4
bool Runtime::int4() const { return impl_->int4; }
#endif
int Runtime::layers() const { return impl_->layers; }

void Runtime::set_style_grade(bool on) { impl_->style_grade_on = on; }
bool Runtime::style_grade_active() const { return impl_->style_grade && impl_->style_grade_on; }
void Runtime::set_style_grade_acceleration(bool on) { impl_->style_grade_accel_on = on; }
bool Runtime::style_grade_accelerated() const {
    return impl_->style_grade && impl_->style_grade_on && impl_->style_grade_accel && impl_->style_grade_accel_on;
}
void Runtime::set_history_f16(bool on) { if (!std::getenv("NR_HIST16")) impl_->temporal.h16_want = on; }

void Runtime::set_history_strength(float v) {
    if (impl_->temporal.enabled) impl_->temporal.history_strength = v < 0.f ? 0.f : (v > 1.f ? 1.f : v);
}

void Runtime::release_feature(uint64_t feature) {
    if (!feature) return;
    impl_->plain_seeds.erase(feature);
    // The stored edit belongs to the feature that first used it; a host that rebuilds its feature (OptiScaler does
    // when a setting changes) would otherwise find it owned by a feature that is gone, and the network would run on
    // every frame from then on. A cycle in flight is dropped at the next frame (its feature is another one then).
    if (impl_->reuse_owned && impl_->reuse_feature == feature) {
        impl_->reuse_owned = false;
        impl_->reuse_feature = 0;
        impl_->reuse_have = false;
        impl_->reuse_since = 0;
    }
    auto it = impl_->features.find(feature);
    if (it == impl_->features.end()) return;
    if (it->second.history.handle)
        impl_->retiring.emplace_back(it->second.history,
                                     impl_->recordings + Impl::kRetireAfter, impl_->gpu_uses);
    for (auto& p : it->second.estimator_luma)
        if (p.handle) impl_->retiring.emplace_back(p, impl_->recordings + Impl::kRetireAfter, impl_->gpu_uses);
    impl_->features.erase(it);
    // Rotation: the images beyond what the features left need (theirs and one to write) go, from the last
    if (impl_->rotation()) {
        auto& t = impl_->temporal;
        uint32_t owned = 0;
        for (const auto& f : impl_->features) if (f.second.slot >= 0) ++owned;
        while (!t.extra.empty() && t.hist_count() > std::max(owned + 1u, 2u) &&
               !impl_->slot_taken(t.hist_count() - 1u, nullptr)) {
            const uint32_t last = t.hist_count() - 1u;
            for (auto v = t.vars.begin(); v != t.vars.end();) {
                if (v->first.first != last && v->first.second != last) { ++v; continue; }
                for (nrvk::Kernel* k : {&v->second.pre, &v->second.post, &v->second.post_grade, &v->second.post16,
                                        &v->second.post16_grade, &v->second.post_grade_accel,
                                        &v->second.post16_grade_accel})
                    if (k->pool) { impl_->retired_pools.push_back(k->pool); k->pool = VK_NULL_HANDLE; k->shared.reset(); }
                v = t.vars.erase(v);
            }
            nrvk::Context::Image e = t.extra.back();
            e.sampler = VK_NULL_HANDLE;
            impl_->retiring.emplace_back(e, impl_->recordings + Impl::kRetireAfter, impl_->gpu_uses);
            t.extra.pop_back();
            if (t.hcur >= t.hist_count()) t.hcur = 0;
        }
    }
    // The bound history keeps whatever this feature left in it; the next
    // feature to record copies its own state over the top, and a feature that
    // is gone has no state to write back.
    if (impl_->bound_feature == feature) impl_->bound_feature = 0;
}

void Runtime::drop_history() {
    // A recording that advanced the temporal state (latch, parity, seed, the bound feature's copies)
    // never ran. Every feature starts again as on its first frame: the gate stays closed until a
    // recording that does run has written its history, and a fresh image is cleared before use.
    impl_->temporal.latch = false;
    for (auto& f : impl_->features) { f.second.latch = false; f.second.cleared = false; }
    impl_->bound_feature = 0;
    // Nor did what it made ready (the bridge: a job runs only when the game runs its command list): a runtime built
    // inside a recording records its images' first transitions again (from UNDEFINED: their content is not wanted,
    // the history starts again anyway), and the network memory is zeroed and loaded for this plan again (retarget).
    auto& s = impl_->session;
    if (!impl_->first_transitions.empty()) s.ctx.pending = impl_->first_transitions;
    if (s.arenas) {
        s.arenas->loaded = 0;
        if (s.arenas->act) s.arenas->act->loaded = 0;
    }
}

void Runtime::forget_history() {
    impl_->temporal.latch = false;
    for (auto& f : impl_->features) f.second.latch = false;
}

uint32_t Runtime::live_features() const { return uint32_t(impl_->features.size()); }

Runtime::TemporalHistoryView Runtime::temporal_history() const {
    TemporalHistoryView v{};
    const auto& t = impl_->temporal;
    if (!t.enabled) return v;
    const auto& h = const_cast<Temporal&>(t).hist(t.hcur);
    v.image = h.handle; v.view = h.view;
    v.width = h.w; v.height = h.h;
    v.format = h.format; v.layout = h.layout;
    return v;
}

RecordResult Runtime::record(VkCommandBuffer cmd, const ColourFrame& frame, const Controls& c) {
    return record(cmd,frame,c,nullptr).frame;
}

RecordResult Runtime::record(VkCommandBuffer cmd, const ColourFrame& frame, const Controls& c, bool reset) {
    if (reset) {
        if (c.feature) impl_->plain_seeds[c.feature] = 0;
        else impl_->plain_seed = 0;
    }
    return record(cmd,frame,c,nullptr).frame;
}

ControlMaskResult Runtime::record(VkCommandBuffer cmd, const ColourFrame& frame, const Controls& c,
                             const ControlMaskFrame* mask) {
    return record_all(cmd,frame,c,mask,nullptr,nullptr,nullptr);
}

TemporalResult Runtime::record_temporal(VkCommandBuffer cmd, const ColourFrame& frame,
                                        const Controls& c, const TemporalFrame& temporal) {
    if (!impl_->temporal.enabled)
        throw std::invalid_argument("this NR runtime was not built with the temporal path");
    TemporalResult result{};
    bool consumed = false;
    result.frame = record_all(cmd,frame,c,nullptr,&temporal,&consumed,nullptr).frame;
    result.history_consumed = consumed;
    // The only provider that exists today. When the upscaler interception lands
    // it fills the same texture and this becomes "engine" - an estimate must
    // never be reported as engine data.
    result.motion_provider = "estimated";
    return result;
}

bool Runtime::takes_target(const Controls& c) const {
    return c.enabled && c.apply_model && impl_->temporal.enabled;
}

// ---- [Reuse]: the host's frame hint, the network memory's last user, Split's cut picker ---------------------------
namespace {
std::mutex g_hint_mutex;
FrameHint g_hint;
std::mutex g_arena_mutex;
std::map<VkBuffer, const void*> g_arena_user;   // the runtime that recorded network work in an activation arena last
// Per-step GPU ms of CC_SMALL_FP8 (71 steps) at 2258x1270 on an RX 7800 XT (RDNA3), measured (each step's timestamps;
// a tile-counter chain's time shared out by an unchained run). Only the relative costs matter: the cuts balance them.
constexpr double kSmallFp8StepMs[71] = {3.4706933333333336,0.7928266666666667,0.8541263196344426,1.6060931195677708,1.1213346271193467,1.0038081997298567,0.08042499923136977,0.037127877224709484,0.10857341834901683,0.03662534495951305,0.0794067101676823,0.036321180693736264,0.14040486998922191,0.03743333333333333,0.02477333333333333,0.1311907249731901,0.13649154952593318,0.09911105883420994,0.08346086547338188,0.036529946148322896,0.12923749281977637,0.1341818130064622,0.09800988255205663,0.08247601981875592,0.03616585705850639,0.12810092188021457,0.13292833876723228,0.09698886247529073,0.08295319632654281,0.036375001175198596,0.1288737157215933,0.13377247813062226,0.09745894197937632,0.08264676822940026,0.036282152036593344,0.12844715893414652,0.1338992943568192,0.09737795977637409,0.08242916852055472,0.036177992345786336,0.12779512551035194,0.1342663830004858,0.0968246639561545,0.0825130860332328,0.036272448921109465,0.12827613181925104,0.13309490584033698,0.09703676071940291,0.08417307218242047,0.036997365208980636,0.13122991714385981,0.13591558277482477,0.09893072935658095,0.08741618574137665,0.03931714759195666,0.022619999999999994,0.009266666666666668,0.07739196674845474,0.03581702785889546,0.12005693333869645,0.03538742870627354,0.07715472542536501,0.03527842593620531,0.12773842266468227,0.03530407364680959,1.0130781569419305,1.064912180073207,1.3630539919928133,0.8754000000000001,0.8012533333333335,3.411613333333334};
constexpr double kRefPixels = 2258.0 * 1270.0;
// What a split frame costs beyond its part's steps at 2258x1270 (ms, the same card): the first part's frame (the warp,
// the capture copies), a middle part's (the warp, its motion field kept), the last part's (the store, the replay, the
// inputs put back, the warp).
constexpr double kSplitCostFirst = 0.77, kSplitCostMiddle = 0.62, kSplitCostLast = 1.13;
// The N-part partition at step boundaries that minimizes the ratio of the largest to the smallest part (with the
// frames' own costs above); a cut inside a tile-counter chain is never allowed (`allowed[i]`: a cut before step i).
std::vector<uint32_t> pick_cuts(const std::vector<double>& est, const std::vector<bool>& allowed, int N, double of,
                                double om, double ol) {
    const int n = int(est.size());
    if (N < 2 || N > n) return {};
    std::vector<double> cum(size_t(n) + 1, 0.0);
    for (int i = 0; i < n; ++i) cum[size_t(i) + 1] = cum[size_t(i)] + est[size_t(i)];
    const int K = n + 1;
    auto ok = [&](int b) { return b == 0 || b == n || allowed[size_t(b)]; };
    auto D = [&](int a, int b) { return cum[size_t(b)] - cum[size_t(a)] + (a == 0 ? of : b == n ? ol : om); };
    const double mean = (cum[size_t(n)] + of + (N - 2) * om + ol) / N;
    std::vector<double> sums;
    for (int a = 0; a < K; ++a)
        for (int b = a + 1; b < K; ++b) {
            if (!ok(a) || !ok(b)) continue;
            const double d = D(a, b);
            if (d > 0 && d <= mean + 1e-9) sums.push_back(d);
        }
    std::sort(sums.begin(), sums.end());
    sums.erase(std::unique(sums.begin(), sums.end()), sums.end());
    const double kInf = 1e18;
    double best = kInf; std::vector<uint32_t> cuts;
    std::vector<double> dp(static_cast<size_t>(K)), nd(static_cast<size_t>(K));
    std::vector<std::vector<int>> arg(static_cast<size_t>(N), std::vector<int>(static_cast<size_t>(K), 0));
    // for each candidate smallest part m (largest first): the partition whose parts are all >= m with the smallest
    // largest part; the best ratio over all m
    for (size_t q = sums.size(); q-- > 0;) {
        const double m = sums[q];
        if (best < kInf && best <= mean / m) break;
        std::fill(dp.begin(), dp.end(), kInf); dp[0] = 0;
        for (int j = 0; j < N; ++j) {
            std::fill(nd.begin(), nd.end(), kInf);
            for (int b = 0; b < K; ++b) {
                if (!ok(b)) continue;
                int am = 0;
                for (int a = 0; a < b; ++a) {
                    if (dp[size_t(a)] >= kInf || !ok(a)) continue;
                    const double d = D(a, b);
                    if (d < m - 1e-12) continue;
                    const double v = std::max(dp[size_t(a)], d);
                    if (v < nd[size_t(b)]) { nd[size_t(b)] = v; am = a; }
                }
                arg[size_t(j)][size_t(b)] = am;
            }
            dp.swap(nd);
        }
        if (dp[size_t(n)] >= kInf) continue;
        const double r = dp[size_t(n)] / m;
        if (r < best - 1e-12) {
            best = r; cuts.clear();
            int b = n;
            for (int j = N - 1; j > 0; --j) { b = arg[size_t(j)][size_t(b)]; cuts.push_back(uint32_t(b)); }
            std::sort(cuts.begin(), cuts.end());
        }
    }
    return cuts;
}
FrameHint frame_hint() { std::lock_guard<std::mutex> l(g_hint_mutex); return g_hint; }
}  // namespace
void set_frame_hint(const FrameHint& h) { std::lock_guard<std::mutex> l(g_hint_mutex); g_hint = h; }

std::vector<uint32_t> Runtime::split_cuts(int parts, std::string* source) {
    auto& sp = impl_->split;
    auto it = sp.cuts.find(parts);
    const auto& st = impl_->session.steps;
    const bool table = impl_->network == NetworkModel::SmallFp8 && !impl_->small_fp8_optimized && st.size() == 71;
    const std::string src = table ? "measured per-step costs of CC_SMALL_FP8 (RDNA3, 2258x1270), scaled by pixels"
                                  : "per-step costs modelled from each step's workgroups";
    if (source) *source = src;
    if (it != sp.cuts.end()) return it->second;
    const double scale = double(impl_->mw) * double(impl_->mh) / kRefPixels;
    std::vector<double> est(st.size());
    if (table) {
        for (size_t i = 0; i < st.size(); ++i) est[i] = kSmallFp8StepMs[i] * scale;
    } else {
        double sum = 0;
        for (size_t i = 0; i < st.size(); ++i) { est[i] = double(st[i].gx) * st[i].gy * st[i].gz; sum += est[i]; }
        for (auto& e : est) e = sum > 0 ? e / sum * 22.387 * scale : 0.0;   // (the table's total)
    }
    // a cut before step i is allowed unless step i - 1 ends inside a chain of tile counters (nr_graph.cpp NR_TCHAIN)
    std::vector<bool> allowed(st.size() + 1, true);
    for (size_t i = 1; i < st.size(); ++i)
        if (i - 1 < impl_->session.runner.no_barrier_after.size() && impl_->session.runner.no_barrier_after[i - 1]) allowed[i] = false;
    std::vector<uint32_t> cuts = pick_cuts(est, allowed, parts, kSplitCostFirst * scale, kSplitCostMiddle * scale,
                                           kSplitCostLast * scale);
    // NR_SPLIT_CUTS=c1,c2,.. (tests): fixed cuts, used when there are parts - 1 of them, ascending, inside the network
    if (const char* e = std::getenv("NR_SPLIT_CUTS")) {
        std::vector<uint32_t> v; std::string t(e); size_t a = 0;
        while (a < t.size()) {
            size_t b = t.find(',', a); if (b == std::string::npos) b = t.size();
            v.push_back(uint32_t(std::atoi(t.substr(a, b - a).c_str()))); a = b + 1;
        }
        bool ok = int(v.size()) == parts - 1;
        for (size_t k = 0; ok && k < v.size(); ++k) ok = v[k] >= 1 && v[k] < st.size() && (k == 0 || v[k] > v[k - 1]);
        if (ok) cuts = v;
    }
    std::string list;
    for (uint32_t c : cuts) list += (list.empty() ? "" : ",") + std::to_string(c);
    nr::logf("[nr] [Reuse] Split over %d frames: cuts before steps %s of %zu (%s)", parts, list.empty() ? "none" : list.c_str(),
             st.size(), src.c_str());
    sp.cuts[parts] = cuts;
    return cuts;
}

bool Runtime::reuse_allowed() const { return impl_->reuse; }

Runtime::ReuseCounts Runtime::reuse_counts() {
    auto& sp = impl_->split;
    ReuseCounts n;
    n.ran = impl_->reuse_ran; n.carried = impl_->reuse_carried;
    n.cycles = sp.cycles; n.dropped = sp.dropped; n.whole = sp.whole; n.waits = sp.waits; n.aligned = sp.aligned;
    impl_->reuse_ran = impl_->reuse_carried = 0;
    sp.cycles = sp.dropped = sp.whole = sp.waits = sp.aligned = 0;
    n.parts = sp.last_parts;
    const auto it = sp.cuts.find(sp.last_parts);
    if (it != sp.cuts.end()) for (uint32_t c : it->second) n.cuts += (n.cuts.empty() ? "" : ",") + std::to_string(c);
    return n;
}

EngineResult Runtime::record_engine(VkCommandBuffer cmd, const EngineFrame& frame,
                                    const Controls& c) {
    auto& t = impl_->temporal;
    if (!t.enabled)
        throw std::invalid_argument("this NR runtime was not built with the temporal path");
    if (!frame.motion.image)
        throw std::invalid_argument("the engine provider requires a motion-vector image");
    EngineResult result{};
    bool consumed = false;
    // The engine's motion texture is blitted into the same image the fallback
    // estimator writes, so exactly one pipeline and one descriptor set serve
    // both providers. It costs one blit and it means the consumer cannot drift
    // between the two paths - which was the point of splitting them.
    TemporalFrame temporal{frame.reset, frame.feature};
    result.frame = record_all(cmd, frame.colour, c, nullptr, &temporal, &consumed, &frame).frame;
    result.history_consumed = consumed;
    result.motion_provider = "engine";
    return result;
}

uint32_t Runtime::network_steps() const { return uint32_t(impl_->session.steps.size()); }

void Runtime::touch_submission() {
    impl_->gpu_uses.touch();
    if (impl_->heap) impl_->heap->uses[impl_->heap_region].touch();
}

EngineResult Runtime::record_engine_split(VkCommandBuffer cmd, const EngineFrame& frame,
                                         const Controls& c, NetworkSplit& split) {
    if (!impl_->temporal.enabled || !frame.motion.image)
        throw std::invalid_argument("split NR requires the engine temporal path");
    if (!split.second || split.second == cmd || !c.enabled || !c.apply_model)
        throw std::invalid_argument("invalid split NR command buffers or controls");
    const auto& s = impl_->session;
    const size_t wanted = std::min<size_t>(split.before_step, s.steps.size());
    // Tile-counter chains are indivisible. A persistent run is already one step.
    size_t best = 0, distance = s.steps.size() + 1;
    for (size_t i = 0; i <= s.steps.size(); ++i) {
        if (i && i < s.steps.size() && i - 1 < s.runner.no_barrier_after.size() && s.runner.no_barrier_after[i - 1])
            continue;
        const size_t d = i > wanted ? i - wanted : wanted - i;
        if (d < distance) { best = i; distance = d; }
    }
    split.actual_before_step = uint32_t(best);
    EngineResult result{};
    TemporalFrame temporal{frame.reset, frame.feature};
    result.frame = record_all(cmd, frame.colour, c, nullptr, &temporal, &result.history_consumed, &frame, &split).frame;
    return result;
}

ControlMaskResult Runtime::record_all(VkCommandBuffer cmd, const ColourFrame& frame, const Controls& c,
                             const ControlMaskFrame* mask, const TemporalFrame* temporal,
                             bool* history_consumed, const EngineFrame* engine, NetworkSplit* split) {
    impl_->gpu_uses.touch();
    if (impl_->heap) impl_->heap->uses[impl_->heap_region].touch();
    if (stale()) throw std::logic_error("a runtime whose images another one has taken over (Runtime::stale)");
    // images made while recording (a feature's history) are this network's (NR Control's VRAM breakdown)
#if NR_INT4
    const bool int4 = impl_->int4;
    const int layers = impl_->layers;
#else
    const bool int4 = false;
    const int layers = 0;
#endif
    nr::vram::Scope owner(nr::vram::kUnset, impl_->small_fp8_optimized ? impl_->small_fp8_ultra ? nr::kSmallFp8OptimizedUltra
                                                                  : impl_->small_fp8_performance ? nr::kSmallFp8OptimizedPerformance
                                                                  : nr::kSmallFp8Optimized
                                            : impl_->network == NetworkModel::SmallFp8 ? 0
                                            : impl_->silver_aardwold_optimized ? nr::network_with_layers(2, int4 ? layers : 0) : 1);
    validate(c);
    if (!cmd || !frame.image || frame.format != impl_->colour_format ||
        frame.width != impl_->width || frame.height != impl_->height ||
        !frame.before_stage || !frame.after_stage || frame.before == VK_IMAGE_LAYOUT_UNDEFINED ||
        frame.before == VK_IMAGE_LAYOUT_PREINITIALIZED || frame.after == VK_IMAGE_LAYOUT_UNDEFINED ||
        frame.after == VK_IMAGE_LAYOUT_PREINITIALIZED)
        throw std::invalid_argument("invalid NR colour frame");
    uint32_t mw=0,mh=0;
    if (mask) {
        const auto& t=mask->texture;
        mw=mask->width?mask->width:t.width;mh=mask->height?mask->height:t.height;
        if (!impl_->original_pre || !t.image || t.image==frame.image ||
            t.format!=VK_FORMAT_R32G32B32A32_SFLOAT ||
            t.width!=impl_->mask_image.w || t.height!=impl_->mask_image.h ||
            mask->x>=t.width || mask->y>=t.height || mw>t.width-mask->x || mh>t.height-mask->y ||
            !t.before_stage || !t.after_stage || t.before==VK_IMAGE_LAYOUT_UNDEFINED ||
            t.before==VK_IMAGE_LAYOUT_PREINITIALIZED || t.after==VK_IMAGE_LAYOUT_UNDEFINED ||
            t.after==VK_IMAGE_LAYOUT_PREINITIALIZED)
            throw std::invalid_argument("invalid/unconfigured external control mask");
    }
    // the one fallible allocation of a recording - a new feature's
    // history image - before anything is recorded, so a failure leaves the caller's
    // images in the layouts it gave and its fallback (seed copy, in place) sound.
    if (c.enabled && temporal && impl_->temporal.enabled) {
        // Every caller of a shared runtime should name its layer's feature; a caller without one still runs (its history
        // may restart while named callers share the runtime) rather than failing the frame.
        if ((!temporal->feature && !impl_->features.empty()) || (temporal->feature && impl_->unnamed_temporal_used)) {
            static bool said = false;
            if (!said) { said = true; nr::logf("[nr] a shared runtime has a caller without a layer feature: its history may restart"); }
        }
        if (temporal->feature) {
            auto it = impl_->features.find(temporal->feature);
            if (it == impl_->features.end())
                it = impl_->features.emplace(temporal->feature, impl_->make_feature()).first;
            // This recording binds this feature over another: the other one's state leaves the bound history
            // into its own image, made now if it never left before.
            if (!impl_->rotation() && impl_->bound_feature && impl_->bound_feature != temporal->feature) {
                auto bound = impl_->features.find(impl_->bound_feature);
                if (bound != impl_->features.end()) impl_->ensure_history(bound->second);
            }
            auto& f = it->second;
            impl_->select_history(cmd, &f);   // this recording's history pair
            if (!engine && f.estimator_luma.empty()) {
                std::vector<nrvk::Context::Image> made(kTemporalLevels);
                try {
                    for (unsigned k = 0; k < kTemporalLevels; ++k) {
                        const auto& l = impl_->temporal.luma[0][k];
                        made[k] = impl_->session.ctx.image(l.w, l.h, l.format, false, false);
                    }
                } catch (...) {
                    for (auto& l : made) if (l.handle) impl_->session.ctx.destroy(l);
                    throw;
                }
                f.estimator_luma = std::move(made);
            }
        } else {
            impl_->unnamed_temporal_used = true;
            impl_->select_history(cmd, nullptr);
        }
    }
    ControlMaskResult result{};
    auto& info=result.frame;
    info.effective_skin = c.automatic_mask ? (c.skin_structure < 0 ? c.local_structure : c.skin_structure) : -1;
    info.effective_background = c.automatic_mask ? c.local_structure : -1;
    if (!c.enabled) {
        if (mask && mask->texture.before!=mask->texture.after) {
            const auto& t=mask->texture;
            barrier(cmd,t.image,t.before,t.after,t.before_stage,t.before_access,t.after_stage,t.after_access);
        }
        if (frame.before != frame.after)
            barrier(cmd, frame.image, frame.before, frame.after, frame.before_stage,
                    frame.before_access, frame.after_stage, frame.after_access);
        return result;
    }
    // Timed from here: a disabled pass records nothing and is not a cost.
    const uint32_t timing_slot = impl_->timing_slot;
    if (impl_->timing_ok && !split) {
        vkCmdResetQueryPool(cmd, impl_->timing, timing_slot * impl_->timing_stride, impl_->timing_stride);
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, impl_->timing, timing_slot * impl_->timing_stride);
    }
    auto& s = impl_->session;
    Controls effective=c;
    if (mask) {
        effective.automatic_mask=false;effective.intensity=1;
        info.effective_skin=info.effective_background=-1;
        result.consumed=true;
        const auto& t=mask->texture;
        auto& im=impl_->mask_image;
        const float rect[]={float(mask->x),float(mask->y),float(mw),float(mh),1.f/t.width,1.f/t.height};
        VkBufferMemoryBarrier b{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        b.srcAccessMask=VK_ACCESS_SHADER_READ_BIT;b.dstAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;
        b.srcQueueFamilyIndex=b.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
        b.buffer=impl_->mask_rect.handle;b.size=VK_WHOLE_SIZE;
        vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,1,&b,0,nullptr);
        vkCmdUpdateBuffer(cmd,impl_->mask_rect.handle,0,sizeof rect,rect);
        b.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;b.dstAccessMask=VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,0,0,nullptr,1,&b,0,nullptr);
        barrier(cmd,t.image,t.before,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,t.before_stage,t.before_access,
                VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_READ_BIT);
        barrier(cmd,im.handle,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_READ_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_WRITE_BIT);
        VkImageCopy copy{};copy.srcSubresource=copy.dstSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
        copy.extent={t.width,t.height,1};
        vkCmdCopyImage(cmd,t.image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,im.handle,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&copy);
        barrier(cmd,im.handle,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_WRITE_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_READ_BIT);
        barrier(cmd,t.image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,t.after,VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_TRANSFER_READ_BIT,t.after_stage,t.after_access);
    }
    // A runtime built inside a recording (RuntimeConfig::deferred): its images' first layout transitions, here.
    if (!s.ctx.pending.empty()) {
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
                             0, nullptr, uint32_t(s.ctx.pending.size()), s.ctx.pending.data());
        if (impl_->first_transitions.empty()) impl_->first_transitions = s.ctx.pending;
        s.ctx.pending.clear();
    }
    // The resize path: the network memory made ready for this runtime's plan when another one used it last.
    s.retarget(cmd);
    impl_->controls(effective);
    impl_->check_read();
    if (engine && temporal)
        impl_->incheck.begin(s.ctx, cmd, frame, *engine, temporal->feature, impl_->recordings,
                             impl_->temporal.lw[0], impl_->temporal.lh[0], impl_->mw, impl_->mh);
    // The network extent: the frame's.
    const uint32_t nw = impl_->mw, nh = impl_->mh;
    const uint32_t passes = 1;
    // a separate answer image (EngineFrame::target).
    const ColourFrame* tgt = engine && engine->target.image && engine->target.image != frame.image ? &engine->target : nullptr;
    if (tgt && (!c.apply_model || mask || tgt->format != frame.format ||
                tgt->width != frame.width || tgt->height != frame.height || !tgt->before_stage || !tgt->after_stage ||
                tgt->before == VK_IMAGE_LAYOUT_PREINITIALIZED || tgt->after == VK_IMAGE_LAYOUT_UNDEFINED ||
                tgt->after == VK_IMAGE_LAYOUT_PREINITIALIZED))
        throw std::invalid_argument("invalid NR target frame");
    const VkImage wb = tgt ? tgt->image : frame.image;
    // [Reuse] Every N + Split: does this frame take part, and does it run the whole network, a part of it or none?
    // Decided once, here, from the controls and the stored state; everything below reads `reuse_frame`, `reuse_skip`
    // and the Split kind. Not with a NetworkSplit (NRFrameReuse records its own network in two parts).
    bool reuse_frame = impl_->reuse && temporal && c.reuse_every >= 2 && c.apply_model && passes == 1 && !mask && !split;
    if (reuse_frame) {
        if (!impl_->reuse_owned) { impl_->reuse_owned = true; impl_->reuse_feature = temporal->feature; }
        else if (impl_->reuse_feature != temporal->feature) reuse_frame = false;
    }
    bool reuse_skip = false;
    // Whole: the whole network (a cycle could not run); Wait: no part this frame; Part / Last: a part of a cycle
    enum class SplitKind { Off, Whole, Wait, Part, Last };
    SplitKind sk = SplitKind::Off;
    size_t sk_lo = 0, sk_hi = 0;
    bool sk_capture = false, sk_slot_in = false, sk_ring_add = false, sk_zero = false;
    int sk_slot = -1, sk_cap = -1;
    auto& cy = impl_->split;
    const bool split_on = reuse_frame && engine && c.reuse_split && c.reuse_every <= 8 && !cy.off;
    // A cycle dropped after some of its parts ran leaves the arena's tile counters and sync words behind (sk_zero: zeroed
    // below, before this frame's network). Here: Split or reuse switched off, or Every 1, with a cycle in flight.
    auto drop_cycle = [&] {
        if (cy.active && cy.j > 0) sk_zero = true;
        if (cy.active || cy.pending >= 0) ++cy.dropped;
        cy.active = false; cy.pending = -1; cy.ring_n = 0;
    };
    if (!split_on && (cy.active || cy.pending >= 0)) { drop_cycle(); cy.n = 0; }
    if (reuse_frame) {
        float jx = 0.0f; bool jit = false; uint64_t serial = 0;
        if (engine && engine->jitter_known) { jit = true; jx = engine->jitter_x; serial = engine->serial; }
        else if (engine) {
            const FrameHint h = frame_hint();
            if (h.jitter_known) { jit = true; jx = h.jitter_x; }
            serial = engine->serial ? engine->serial : h.serial;
        }
        int phase = jit ? std::clamp(c.reuse_phase, 0, 2) : 0;
        const bool aligned = !temporal->reset && (phase == 1 ? jx < 0.0f : phase == 2 ? jx >= 0.0f : false);
        const int64_t f = ++cy.frame;
        const int N = c.reuse_every;
        if (aligned) cy.last_aligned = f;
        // Alternating jitter gives an aligned frame at f or f - 1. None in the last 2 frames (static jitter, a menu, another
        // pattern): scheduled as Phase 0 until aligned frames come back, rather than waiting for a frame that does not come.
        if (phase != 0 && f - cy.last_aligned > 2) phase = 0;
        reuse_skip = impl_->reuse_have && !temporal->reset && impl_->reuse_since + 1 < uint32_t(N);
        if (!split_on && phase != 0) {
            // the network on aligned frames, every N frames on average (odd N: gaps N - 1 and N + 1)
            const bool run_now = cy.ideal < 0 || (aligned && f >= cy.ideal - 1) || f >= cy.ideal + 1;
            reuse_skip = impl_->reuse_have && !temporal->reset && !run_now;
        }
        if (split_on) {
            // Every changed (NR Control, live): a cycle in flight is dropped, and this frame runs the whole network
            bool n_changed = false;
            if (cy.n != N) {
                n_changed = cy.n != 0;
                if (n_changed) drop_cycle();
                cy.n = N; cy.active = false; cy.pending = -1; cy.ring_n = 0;
            }
            const std::vector<uint32_t> cuts = split_cuts(N);
            cy.last_parts = N;
            bool drop = !impl_->reuse_have || temporal->reset || cuts.size() != size_t(N - 1) || n_changed;
            if (serial && cy.last_serial && serial != cy.last_serial + 1) drop = true;   // a frame this runtime did not see
            if (serial) cy.last_serial = serial;
            {
                std::lock_guard<std::mutex> l(g_arena_mutex);
                const auto a = g_arena_user.find(impl_->session.act.handle);
                if (a != g_arena_user.end() && a->second != impl_.get() && cy.frame > 0) {
                    // another runtime ran in this network memory (between two parts, it would have overwritten the cycle)
                    drop = true;
                    if (!cy.off) nr::logf("[nr] [Reuse] Split: another network used this network's memory; Split is off for this "
                                          "runtime from now on (the whole network every %d frames)", N);
                    cy.off = true; sk_zero = true;
                }
            }
            if (!cy.made) {
                auto& ss = impl_->session;
                nrvk::ImageHeap* saved = ss.ctx.heap; ss.ctx.heap = nullptr;
                const auto& t0 = impl_->temporal;
                for (int k = 0; k < 2; ++k) {
                    cy.col[k] = ss.ctx.image(ss.tex_in.w, ss.tex_in.h, ss.tex_in.format, true, false, false);
                    cy.flow[k] = ss.ctx.image(t0.lw[0], t0.lh[0], VK_FORMAT_R32G32_SFLOAT, false, false);
                    if (t0.depth.handle) cy.dep[k] = ss.ctx.image(t0.depth.w, t0.depth.h, t0.depth.format, false, false);
                }
                cy.live_col = ss.ctx.image(ss.tex_in.w, ss.tex_in.h, ss.tex_in.format, true, false, false);
                cy.live_flow = ss.ctx.image(t0.lw[0], t0.lh[0], VK_FORMAT_R32G32_SFLOAT, false, false);
                for (auto& r : cy.ring) r = ss.ctx.image(t0.lw[0], t0.lh[0], VK_FORMAT_R32G32_SFLOAT, false, false);
                ss.ctx.heap = saved;
                cy.made = true;
            }
            if (!drop) {
                // a capture: the next cycle's input frame (with Phase on an aligned frame, else when the schedule says)
                const int64_t ns = cy.active ? f + (N - cy.j) : std::max(cy.next_slot, f);
                const bool want = cy.pending < 0 &&
                    (phase == 0 ? (!cy.active && cy.next_slot <= f)
                                : ((aligned && ns <= f + 1) || (!cy.active && cy.next_slot + 1 <= f)));
                if (want) {
                    const int k = cy.active ? (cy.cs ^ 1) : (cy.cs < 0 ? 0 : (cy.cs ^ 1));
                    cy.pending = k; cy.slot[k].frame = f; cy.slot[k].aligned = aligned;
                    sk_capture = true; sk_cap = k;
                }
                if (!cy.active && cy.pending >= 0 && cy.next_slot <= f) {
                    cy.active = true; cy.cs = cy.pending; cy.pending = -1; cy.j = 0;
                    if (cy.slot[cy.cs].aligned) ++cy.aligned;
                }
                if (cy.active) {
                    const int j = cy.j;
                    sk_lo = j == 0 ? 0 : cuts[size_t(j) - 1];
                    sk_hi = j == N - 1 ? impl_->session.steps.size() : cuts[size_t(j)];
                    sk = j == N - 1 ? SplitKind::Last : SplitKind::Part;
                    sk_slot = cy.cs;
                    sk_slot_in = sk == SplitKind::Last || (j == 0 && cy.slot[cy.cs].frame != f);
                    sk_ring_add = sk != SplitKind::Last && cy.slot[cy.cs].frame < f;
                } else {
                    sk = SplitKind::Wait; ++cy.waits;
                    sk_ring_add = cy.pending >= 0 && cy.slot[cy.pending].frame < f;
                }
                if (sk_ring_add && cy.ring_n >= Impl::kSplitRing) drop = true;
            }
            if (drop) {
                drop_cycle();
                sk = SplitKind::Whole; sk_capture = false; sk_ring_add = false; sk_slot_in = false;
            }
            reuse_skip = sk != SplitKind::Whole;
        }
        if (!impl_->reuse_have || temporal->reset) impl_->reuse_since = 0;
        if (split_on && sk == SplitKind::Whole) { cy.next_slot = f + N; ++cy.whole; }
        if (!split_on && !reuse_skip) {
            const bool on_time = cy.ideal >= 0 && f >= cy.ideal - 1 && f <= cy.ideal + 1 && !temporal->reset;
            cy.ideal = on_time ? cy.ideal + N : f + N;
        }
    } else if (impl_->reuse && (!temporal || !impl_->reuse_owned || impl_->reuse_feature == temporal->feature)) {
        // Reuse is not in use by the feature that owns the stored edit: the edit goes stale as soon as a frame is
        // answered another way.
        impl_->reuse_have = false;
        impl_->reuse_since = 0;
    }
    // The network frame after carried ones has no usable history: its predecessor in the history image is the last
    // network frame, several frames of motion back.
    const bool reuse_after_skip = reuse_frame && !reuse_skip && impl_->reuse_since > 0;
    // (a frame that takes part reads its input, motion and depth through the runtime's own images, which the reuse passes
    // and Split's captures read and replace: the in-place paths below are off for it)
    // The caller's colour (and depth) sampled in place, when this frame allows
    // it: see Impl::DirectSrc. Null means the copies below, as always.
    const Impl::DirectSrc* ds = nullptr;
    // post_alpha: no alpha pass - after the network only the write-back touches the frame.
    const bool colour_direct =
        NR_DIRECT_SAMPLE && !reuse_frame && !impl_->direct_src_failed && impl_->post_alpha && engine &&
        temporal && !mask && passes == 1 &&
        impl_->temporal.pingpong && impl_->transfer != Transfer::Encoded &&
        (frame.usage & VK_IMAGE_USAGE_SAMPLED_BIT) && frame.width == nw && frame.height == nh;
    // the depth in place is a separate question. A depth that still needs its blit or
    // conversion (render-resolution guides after SR, a subrect, depth/stencil) goes through
    // t.depth as before, and the colour is sampled in place (and the answer stored) anyway.
    // The game's depth, when the network reads it: with Motion Without Depth (the default, as NVIDIA's DLL) it is
    // neither bound nor copied.
    const bool game_depth_net = engine && engine->depth.image && !impl_->motion_without_depth;
    // [Reuse] the carried-frame fixes this frame (their pass missing: none, said once)
    const bool fixes = reuse_frame && impl_->reuse_warp_fix[0].device;
    if (reuse_frame && !fixes && !impl_->reuse_fix_said) {
        impl_->reuse_fix_said = true;
        nr::logf("[nr] [Reuse] runtime_reuse_warp_fix.spv is missing: the carried edit has none of its fixes");
    }
    // Disocclusion reads the game's depth into t.depth on every reuse frame, also with Motion Without Depth (the network's
    // parameters keep their depth flag: it is shown what it was)
    const bool fx_disocc = fixes && c.reuse_disocclusion && engine && engine->depth.image;
    const bool game_depth = game_depth_net || fx_disocc;
    const bool depth_in_place = colour_direct && game_depth &&
        engine->depth.format == VK_FORMAT_R32_SFLOAT && (engine->depth.usage & VK_IMAGE_USAGE_SAMPLED_BIT) &&
        engine->depth_x == 0 && engine->depth_y == 0 &&
        engine->depth.width == impl_->temporal.depth.w && engine->depth.height == impl_->temporal.depth.h;
    // The motion vectors in place: any engine frame with a sampled image in a
    // linearly filterable format, whatever the pass count (every pass reads the
    // frame's vectors), as NVIDIA's DLL reads them.
    const bool motion_direct =
        NR_DIRECT_MOTION && !reuse_frame && !impl_->motion_src_failed && engine && temporal && !mask && engine->motion.image &&
        (engine->motion.usage & VK_IMAGE_USAGE_SAMPLED_BIT) && impl_->filters_linearly(engine->motion.format);
    // (research NR_DIRECT_STORE=1): the post block stores into the frame itself.
    // With a separate target (storage-capable) the post block stores into it and the
    // write-back copy goes (4K RGBA16F -0.15 ms). In place (the post samples only its own
    // pixel, NEAREST, before it stores it) for 64-bit frames: 4K RGBA16F -0.05 ms; bgra8
    // ties (its copy stays in the cache). NR_DIRECT_STORE=0: never; =1: in place for any format.
    static const int direct_store_env = std::getenv("NR_DIRECT_STORE") ? std::atoi(std::getenv("NR_DIRECT_STORE")) : -1;
    const bool wide = frame.format == VK_FORMAT_R16G16B16A16_SFLOAT || frame.format == VK_FORMAT_R16G16B16A16_UNORM;
    const bool store_direct = colour_direct && impl_->direct_out && c.apply_model && frame.format == s.surf0.format &&
        direct_store_env != 0 &&
        (tgt ? (tgt->usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0
             : (direct_store_env == 1 || wide) && (frame.usage & VK_IMAGE_USAGE_STORAGE_BIT));
    // the plain path (no temporal, no engine frame) samples the caller's colour in place
    // too - the input copy goes. Research switch NR_PLAIN_DIRECT=0 turns it off.
    static const bool plain_env = !(std::getenv("NR_PLAIN_DIRECT") && !std::atoi(std::getenv("NR_PLAIN_DIRECT")));
    const bool plain_direct = plain_env && !reuse_frame && !temporal && !engine && !mask && passes == 1 && impl_->plain_pre &&
        impl_->plain_post && !impl_->direct_src_failed && impl_->post_alpha &&
        impl_->transfer != Transfer::Encoded && (frame.usage & VK_IMAGE_USAGE_SAMPLED_BIT) &&
        frame.width == nw && frame.height == nh;
    const bool plain_store = plain_direct && impl_->direct_out && c.apply_model && frame.format == s.surf0.format &&
        direct_store_env != 0 && (direct_store_env == 1 || wide) &&
        (frame.usage & VK_IMAGE_USAGE_STORAGE_BIT);
    // What this frame copies through our own images: made now, before the in-place sets below bind them.
    impl_->materialize(cmd, !colour_direct && !plain_direct, !store_direct && !plain_store);
    if (impl_->want_noise) impl_->make_noise(cmd);
    // [Network] History Precision changed: before anything binds the history (the pair chosen again)
    if (impl_->switch_history(cmd) && temporal && impl_->temporal.enabled) {
        auto it = temporal->feature ? impl_->features.find(temporal->feature) : impl_->features.end();
        impl_->select_history(cmd, it != impl_->features.end() ? &it->second : nullptr);
    }
    const Impl::DirectSrc* sets = nullptr;
    if (plain_direct)
        sets = impl_->direct_source(frame.image, frame.format, VK_NULL_HANDLE, VK_NULL_HANDLE,
                                    VK_FORMAT_UNDEFINED, 0, 1, plain_store, VK_NULL_HANDLE, true);
    else if (colour_direct || motion_direct)
        sets = impl_->direct_source(colour_direct ? frame.image : VK_NULL_HANDLE, frame.format,
                                    depth_in_place ? engine->depth.image : VK_NULL_HANDLE,
                                    motion_direct ? engine->motion.image : VK_NULL_HANDLE,
                                    engine->motion.format, impl_->temporal.hread, impl_->temporal.hwrite, store_direct,
                                    tgt ? tgt->image : VK_NULL_HANDLE);
    if (sets && sets->cview) ds = sets;
    if (!ds) impl_->materialize(cmd, true, true);   // the frame could not be sampled in place: the copies
    const bool stored = ds && ds->store;
    const bool depth_direct = ds && ds->dview != VK_NULL_HANDLE;   // the caller's depth bound in place
    const bool mv_direct = sets && sets->mview;
    barrier(cmd, frame.image, frame.before, ds ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            frame.before_stage, frame.before_access,
            ds ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT,
            stored && !tgt ? VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT
                   : ds ? VK_ACCESS_SHADER_READ_BIT : VK_ACCESS_TRANSFER_READ_BIT);
    if (stored && tgt)
        barrier(cmd, tgt->image, tgt->before, VK_IMAGE_LAYOUT_GENERAL, tgt->before_stage, tgt->before_access,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT);
    if (!ds)
    barrier(cmd, s.tex_in.handle, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_ACCESS_TRANSFER_WRITE_BIT);
    VkImageCopy region{};
    region.srcSubresource = region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.extent = {frame.width, frame.height, 1};
    VkImageBlit blit{};
    blit.srcSubresource=blit.dstSubresource=region.srcSubresource;
    blit.srcOffsets[1]=blit.dstOffsets[1]={int32_t(frame.width),int32_t(frame.height),1};
    auto& encoded=impl_->encoded;
    const VkImage colour_dst = s.tex_in.handle;
    if (ds) {
        // Nothing to copy: the pre and post blocks sample the frame itself.
    } else if (impl_->direct_in) {
        // The bits as they are (an *_SRGB frame into its UNORM twin: the same
        // bits the private transfer image held); the kernels' sampling does
        // the conversion the blit used to.
        vkCmdCopyImage(cmd, frame.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       colour_dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    } else if(encoded.handle) {
        barrier(cmd,encoded.handle,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_READ_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_WRITE_BIT);
        vkCmdCopyImage(cmd,frame.image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       encoded.handle,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&region);
        barrier(cmd,encoded.handle,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_READ_BIT);
        nrvk::blit(s.ctx.physical, s.ctx.device, cmd, encoded.handle, encoded.format, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   colour_dst, s.tex_in.format, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
        barrier(cmd,encoded.handle,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_READ_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_READ_BIT|VK_ACCESS_TRANSFER_WRITE_BIT);
    } else if (impl_->transfer == Transfer::DirectBlit) {
        // FP16 / 16-bit UNORM / 10-bit packed: no sRGB transfer function to route
        // around, so the blit's own format conversion is the whole of it.
        nrvk::blit(s.ctx.physical, s.ctx.device, cmd, frame.image, frame.format, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   colour_dst, s.tex_in.format, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
    } else {
        vkCmdCopyImage(cmd, frame.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       colour_dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    }
    if (!ds)
        barrier(cmd, s.tex_in.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    // The input domain the history was made under (a change restarts it).
    const Impl::InputDomain input{true, reversible_of(c)};
    // A GENERAL -> GENERAL copy between two of our own images, fenced for the
    // compute work on either side. Model-sized, used by the multi-pass loop.
    auto copy_general = [&](const nrvk::Context::Image& src, const nrvk::Context::Image& dst) {
        barrier(cmd, src.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        barrier(cmd, dst.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        VkImageCopy c{};
        c.srcSubresource = c.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        c.extent = {src.w, src.h, 1};
        vkCmdCopyImage(cmd, src.handle, VK_IMAGE_LAYOUT_GENERAL, dst.handle, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
        barrier(cmd, dst.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
        barrier(cmd, src.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    };
    compute_barrier(cmd);
    auto& t = impl_->temporal;
    // This frame's feature, if the caller named one. Its state is host-side
    // bookkeeping and its history images; nothing is recorded yet.
    Impl::FeatureState* fs = nullptr;
    if (temporal && t.enabled && temporal->feature) {
        auto it = impl_->features.find(temporal->feature);
        if (it == impl_->features.end()) {
            it = impl_->features.emplace(temporal->feature, impl_->make_feature()).first;
        }
        fs = &it->second;
    }
    bool gate = false;
    uint32_t pre_seed = 0;
    float frame_params[12] = {};
    bool frame_depth = false, net_stamped = false, ran_steps = false;
    bool disocc_now = false;   // [Reuse] Disocclusion: this frame's depth is in t.depth
    if (temporal) {
        // The original's gate, all three terms, resolved here and nowhere else:
        // the first-frame latch, DLSSNR.Reset, and a motion source existing at
        // all.
        Impl::InputDomain& previous = fs ? fs->input : impl_->input_single;
        const bool domain_changed = !(input == previous);
        gate = (fs ? fs->latch : t.latch) && !temporal->reset && !domain_changed;
        previous = input;
        // The pre block's noise seed, the DLL's rule: a counter in the pre node
        // (+0xc8) handed to the kernel and then incremented (0x180060f44), zeroed
        // by Reset (0x1800616e0). The first frame and a reset use seed 0, so
        // their noise is the precomputed field's; it moves every frame after.
        uint32_t& counter = fs ? fs->seed : t.seed;
        if (!(fs ? fs->latch : t.latch) || temporal->reset || domain_changed) counter = 0;
        pre_seed = counter++;
        if (c.seed_fixed) pre_seed = 0;
        // diagnostics (wrong picture): price the per-frame noise and the history.
        static const bool diag_seed0 = [] {
            const char* e = std::getenv("NR_DIAG_SEED0");
            return e && e[0] && e[0] != '0';
        }();
        static const bool diag_tgate0 = [] {
            const char* e = std::getenv("NR_DIAG_TGATE0");
            return e && e[0] && e[0] != '0';
        }();
        if (diag_seed0) pre_seed = 0;
        if (diag_tgate0) gate = false;
        const uint32_t p = fs ? fs->parity : t.parity;
        if (engine) {
            // Engine motion: sampled in place (mv_direct, put back after the
            // passes), else one blit into the estimator's quarter-resolution
            // field, converting whatever format the game handed us.
            if (mv_direct) {
                barrier(cmd, engine->motion.image, engine->motion.before, VK_IMAGE_LAYOUT_GENERAL,
                        engine->motion.before_stage, engine->motion.before_access,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
            } else {
            barrier(cmd, engine->motion.image, engine->motion.before,
                    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, engine->motion.before_stage,
                    engine->motion.before_access, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_ACCESS_TRANSFER_READ_BIT);
            barrier(cmd, t.flow[0].handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
            VkImageBlit mv{};
            mv.srcSubresource = mv.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            mv.srcOffsets[0] = {int32_t(engine->motion_x), int32_t(engine->motion_y), 0};
            mv.srcOffsets[1] = {int32_t(engine->motion_x + engine->motion.width),
                                int32_t(engine->motion_y + engine->motion.height), 1};
            mv.dstOffsets[1] = {int32_t(t.lw[0]), int32_t(t.lh[0]), 1};
            nrvk::blit(s.ctx.physical, s.ctx.device, cmd, engine->motion.image, engine->motion.format,
                       VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t.flow[0].handle, t.flow[0].format, VK_IMAGE_LAYOUT_GENERAL,
                       1, &mv, VK_FILTER_LINEAR);
            barrier(cmd, t.flow[0].handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
            barrier(cmd, engine->motion.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    engine->motion.after, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_ACCESS_TRANSFER_READ_BIT, engine->motion.after_stage,
                    engine->motion.after_access);
            }
            // Depth, the same way and for the same reason: one blit into one
            // image, so the consumer has a single descriptor whether or not the
            // game supplies depth this frame.
            impl_->depth_unread = false;
            if (game_depth && depth_direct) {
                // Sampled in place (Impl::DirectSrc); put back after the passes.
                barrier(cmd, engine->depth.image, engine->depth.before, VK_IMAGE_LAYOUT_GENERAL,
                        engine->depth.before_stage, engine->depth.before_access,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
            } else if (game_depth && depth_stencil_aspects(engine->depth.format)) {
                // A depth/stencil buffer: sampled through a depth-aspect view
                // (runtime_depth.comp), because a blit may not convert it.
                const VkImageAspectFlags aspects = depth_stencil_aspects(engine->depth.format);
                const bool sampled = !engine->depth.usage || (engine->depth.usage & VK_IMAGE_USAGE_SAMPLED_BIT);
                const VkDescriptorSet set =
                    sampled ? impl_->depth_source(engine->depth.image, engine->depth.format) : VK_NULL_HANDLE;
                if (set) {
                    barrier(cmd, engine->depth.image, engine->depth.before, VK_IMAGE_LAYOUT_GENERAL,
                            engine->depth.before_stage, engine->depth.before_access,
                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT, aspects);
                    barrier(cmd, t.depth.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT);
                    const uint32_t push[6] = {t.depth.w, t.depth.h, engine->depth.width, engine->depth.height,
                                              engine->depth_x, engine->depth_y};
                    dispatch(cmd, impl_->depth_copy, (t.depth.w + 7) / 8, (t.depth.h + 7) / 8, 1, push,
                             sizeof push, set);
                    barrier(cmd, t.depth.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
                    barrier(cmd, engine->depth.image, VK_IMAGE_LAYOUT_GENERAL, engine->depth.after,
                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
                            engine->depth.after_stage, engine->depth.after_access, aspects);
                } else {
                    impl_->depth_unread = true;
                }
            } else if (game_depth) {
                barrier(cmd, engine->depth.image, engine->depth.before,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, engine->depth.before_stage,
                        engine->depth.before_access, VK_PIPELINE_STAGE_TRANSFER_BIT,
                        VK_ACCESS_TRANSFER_READ_BIT);
                barrier(cmd, t.depth.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
                VkImageBlit d{};
                // A colour-format depth (R32_FLOAT and the like) only: depth/stencil
                // formats took the branch above, since a blit may not convert them.
                d.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                d.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                d.srcOffsets[0] = {int32_t(engine->depth_x), int32_t(engine->depth_y), 0};
                d.srcOffsets[1] = {int32_t(engine->depth_x + engine->depth.width),
                                   int32_t(engine->depth_y + engine->depth.height), 1};
                d.dstOffsets[1] = {int32_t(t.depth.w), int32_t(t.depth.h), 1};
                // NEAREST, not LINEAR: interpolating across a silhouette invents
                // a depth that is on neither surface, which is precisely the
                // edge this tap exists to get right. Vulkan also forbids linear
                // filtering on a depth aspect.
                nrvk::blit(s.ctx.physical, s.ctx.device, cmd, engine->depth.image, engine->depth.format,
                           VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t.depth.handle, t.depth.format, VK_IMAGE_LAYOUT_GENERAL,
                           1, &d, VK_FILTER_NEAREST);
                barrier(cmd, t.depth.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
                barrier(cmd, engine->depth.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        engine->depth.after, VK_PIPELINE_STAGE_TRANSFER_BIT,
                        VK_ACCESS_TRANSFER_READ_BIT, engine->depth.after_stage,
                        engine->depth.after_access);
            }
        }
        if (fs && !engine) {
            gate = gate && fs->estimated_previous;
            for (unsigned k = 0; k < kTemporalLevels; ++k) {
                auto& l = fs->estimator_luma[k];
                if (l.layout == VK_IMAGE_LAYOUT_UNDEFINED) {
                    barrier(cmd, l.handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_ACCESS_TRANSFER_WRITE_BIT);
                    l.layout = VK_IMAGE_LAYOUT_GENERAL;
                    gate = false;
                } else if (gate) copy_general(l, t.luma[p ^ 1u][k]);
            }
        }
        for (unsigned k = 0; !engine && k < kTemporalLevels; ++k) {
            Temporal::LumaPush lp{t.lw[k], t.lh[k],
                                  k ? t.lw[k-1] : nw, k ? t.lh[k-1] : nh,
                                  k ? 1u : 0u};
            dispatch(cmd, t.luma_kernel[p][k], (t.lw[k]+7)/8, (t.lh[k]+7)/8, 1, &lp, sizeof lp);
            compute_barrier(cmd);
        }
        if (gate && !engine) {
            for (int k = int(kTemporalLevels) - 1; k >= 0; --k) {
                const bool first = unsigned(k) == kTemporalLevels - 1, last = k == 0;
                Temporal::FlowPush fp{t.lw[k], t.lh[k],
                                      first ? 1u : t.lw[k+1], first ? 1u : t.lh[k+1],
                                      kTemporalRadius[k], first ? 1u : 0u, last ? 1u : 0u,
                                      kTemporalReject};
                dispatch(cmd, t.flow_kernel[p][k], (t.lw[k]+7)/8, (t.lh[k]+7)/8, 1, &fp, sizeof fp);
                compute_barrier(cmd);
            }
        }
        if (fs && !engine)
            for (unsigned k = 0; k < kTemporalLevels; ++k) copy_general(t.luma[p][k], fs->estimator_luma[k]);
        if (fs) fs->estimated_previous = !engine;
        // [Reuse]: the history gate closed on the network frame after carried ones (its history is several frames of
        // motion old) and on a Split part (its cycle's input frame's parameters, gate closed, are put in place: slot_in);
        // the estimator's flow above still ran, the reuse passes read it.
        if (reuse_after_skip || sk == SplitKind::Part || sk == SplitKind::Last) gate = false;
        // The estimator writes normalized backward motion, so the consumer's
        // MVecScale pair is 1.0.
        const bool have_depth = engine && engine->depth.image && !impl_->depth_unread && !impl_->motion_without_depth;
        // [8..11]: where the frame's uv lands in the motion texture, uv * [8..9]
        // + [10..11] - the region's share of the allocation and its base, when
        // it is sampled in place; else 1 and 0 (the field covers the frame).
        const uint32_t mtw = engine && engine->motion_texture_width ? engine->motion_texture_width
                             : engine ? engine->motion_x + engine->motion.width : 1;
        const uint32_t mth = engine && engine->motion_texture_height ? engine->motion_texture_height
                             : engine ? engine->motion_y + engine->motion.height : 1;
        // [0]: the gate - the post's closed at history strength 0 (a layer's Post history), the pre's (pre_params) with
        // Controls::pre_history. A closed gate is what the original does without a history: the pre's history features
        // hold this frame's colour, the post blends nothing in (its arithmetic then the production one).
        const float post_strength = c.history_strength >= 0.f ? std::clamp(c.history_strength, 0.f, 1.f) : t.history_strength;
        float params[12] = {gate && post_strength > 0.f ? 1.0f : 0.0f,
                                  engine ? engine->motion_scale_x : 1.0f,
                                  engine ? engine->motion_scale_y : 1.0f,
                                  post_strength * impl_->post_blend_scale,
                                  float(t.history.w), float(t.history.h),
                                  have_depth ? 1.0f : 0.0f,
                                  have_depth && engine->depth_inverted ? 1.0f : 0.0f,
                                  mv_direct ? float(engine->motion.width) / float(mtw) : 1.0f,
                                  mv_direct ? float(engine->motion.height) / float(mth) : 1.0f,
                                  mv_direct ? float(engine->motion_x) / float(mtw) : 0.0f,
                                  mv_direct ? float(engine->motion_y) / float(mth) : 0.0f};
        VkBufferMemoryBarrier b[2]{{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER}, {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER}};
        for (int i = 0; i < 2; ++i) {
            b[i].srcAccessMask=VK_ACCESS_SHADER_READ_BIT;b[i].dstAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;
            b[i].srcQueueFamilyIndex=b[i].dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
            b[i].buffer=i ? t.pre_params.handle : t.params.handle;b[i].size=VK_WHOLE_SIZE;
        }
        vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,2,b,0,nullptr);
        vkCmdUpdateBuffer(cmd,t.params.handle,0,sizeof params,params);
        const float post_gate = params[0];
        params[0] = gate && c.pre_history ? 1.0f : 0.0f;
        vkCmdUpdateBuffer(cmd,t.pre_params.handle,0,sizeof params,params);
        params[0] = post_gate;
        for (int i = 0; i < 2; ++i) { b[i].srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;b[i].dstAccessMask=VK_ACCESS_SHADER_READ_BIT; }
        vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,0,0,nullptr,2,b,0,nullptr);
        if (impl_->weight_hook) impl_->weight_hook(cmd, t.params.handle, 3u * 4u, params[3]);
        std::memcpy(frame_params, params, sizeof params);
        frame_depth = have_depth;
        disocc_now = fx_disocc && !impl_->depth_unread;
    }
    // [Reuse] Split's copies. Our images rest in GENERAL, tex_in in SHADER_READ_ONLY_OPTIMAL.
    auto xcopy = [&](const nrvk::Context::Image& src, VkImageLayout sl, const nrvk::Context::Image& dst, VkImageLayout dl) {
        barrier(cmd, src.handle, sl, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        barrier(cmd, dst.handle, dl, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        VkImageCopy r{};
        r.srcSubresource = r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        r.extent = {src.w, src.h, 1};
        vkCmdCopyImage(cmd, src.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
        barrier(cmd, src.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sl, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
        barrier(cmd, dst.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, dl, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    };
    const VkImageLayout kG = VK_IMAGE_LAYOUT_GENERAL, kIn = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    // a cycle's input frame put in place of this frame's: tex_in, the motion field, depth, the pre and post blocks'
    // parameters (the capture's, its gate closed)
    auto slot_in = [&](int k) {
        auto& tt = impl_->temporal;
        xcopy(cy.col[k], kG, s.tex_in, kIn);
        xcopy(cy.flow[k], kG, tt.flow[0], kG);
        if (frame_depth && cy.dep[k].handle) xcopy(cy.dep[k], kG, tt.depth, kG);
        VkBufferMemoryBarrier b[2]{{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER}, {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER}};
        for (int i = 0; i < 2; ++i) {
            b[i].srcAccessMask = VK_ACCESS_SHADER_READ_BIT; b[i].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b[i].srcQueueFamilyIndex = b[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b[i].buffer = i ? tt.pre_params.handle : tt.params.handle; b[i].size = VK_WHOLE_SIZE;
        }
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 2, b, 0, nullptr);
        vkCmdUpdateBuffer(cmd, tt.params.handle, 0, sizeof cy.slot[k].params, cy.slot[k].params);
        float pre[12];
        std::memcpy(pre, cy.slot[k].params, sizeof pre);
        pre[0] = pre[0] > 0.0f && c.pre_history ? 1.0f : 0.0f;
        vkCmdUpdateBuffer(cmd, tt.pre_params.handle, 0, sizeof pre, pre);
        for (int i = 0; i < 2; ++i) { b[i].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; b[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT; }
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 2, b, 0, nullptr);
    };
    if (sk_zero) {
        // The graph's tile counters and sync words count whole graph executions (nr_graph.cpp NR_TCHAIN): a cycle stopped
        // after a part leaves them behind, and every later wait would time out. The arena as a build leaves it (zero), as
        // NrSession::retarget makes it for a new plan: the next network starts like a first frame.
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT; mb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
        vkCmdFillBuffer(cmd, s.act.handle, 0, (VkDeviceSize(s.arena_total) + 3) / 4 * 4, 0);
        mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    }
    if (sk != SplitKind::Off && !cy.laid) {
        for (auto* im : {&cy.col[0], &cy.col[1], &cy.flow[0], &cy.flow[1], &cy.dep[0], &cy.dep[1], &cy.live_col, &cy.live_flow})
            if (im->handle) barrier(cmd, im->handle, VK_IMAGE_LAYOUT_UNDEFINED, kG, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
        for (auto& im : cy.ring)
            barrier(cmd, im.handle, VK_IMAGE_LAYOUT_UNDEFINED, kG, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
        cy.laid = true;
    }
    if (sk_capture) {
        auto& tt = impl_->temporal;
        xcopy(s.tex_in, kIn, cy.col[sk_cap], kG);
        xcopy(tt.flow[0], kG, cy.flow[sk_cap], kG);
        if ((frame_depth || disocc_now) && cy.dep[sk_cap].handle) xcopy(tt.depth, kG, cy.dep[sk_cap], kG);
        cy.slot[sk_cap].dep_ok = disocc_now && cy.dep[sk_cap].handle;
        std::memcpy(cy.slot[sk_cap].params, frame_params, sizeof frame_params);
        cy.slot[sk_cap].params[0] = 0.0f;   // the history gate closed, as on the network frame after carried ones
        cy.slot[sk_cap].hg = false;
        cy.slot[sk_cap].seed = pre_seed;
    }
    // HistoryGate: a capture on a frame that carries the edit takes, after this frame's motion step (carry, below), the
    // motion accumulated back to the stored edit's input frame - the previous run's, whose history the network reads -
    // and an open gate. hg_now: part 0 of that cycle runs on this very frame.
    const bool hg_capture = sk_capture && c.reuse_history_gate && !temporal->reset && impl_->reuse_have;
    bool hg_now = false;
    if (sk_ring_add) xcopy(impl_->temporal.flow[0], kG, cy.ring[cy.ring_n++], kG);
    if (!temporal && !mask) {
        // No motion source: the seed is 0 unless Controls::noise_every_frame, then the DLL's counter.
        static const bool diag_seed0 = [] {
            const char* e = std::getenv("NR_DIAG_SEED0");
            return e && e[0] && e[0] != '0';
        }();
        uint32_t& seed = c.feature ? impl_->plain_seeds[c.feature] : impl_->plain_seed;
        if (c.noise_every_frame && !c.seed_fixed && !diag_seed0) pre_seed = seed++;
        else seed = 0;
    }
    // Bind this feature's history: copy the previously bound feature's state out
    // and this one's in. Only on a change, so the single-feature case records
    // nothing at all here.
    if (fs && impl_->rotation()) {
        // no copies - the feature's own image is read where it is; one without history yet reads a cleared one
        if (t.hfresh) {
            const nrvk::Context::Image& h = t.hist(t.hread);
            barrier(cmd, h.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
            VkClearColorValue zero{};
            VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdClearColorImage(cmd, h.handle, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
            barrier(cmd, h.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
            fs->cleared = true;
        }
        impl_->bound_feature = temporal->feature;
    } else if (fs && impl_->bound_feature != temporal->feature) {
        if (impl_->bound_feature) {
            auto prev = impl_->features.find(impl_->bound_feature);
            if (prev != impl_->features.end() && prev->second.history.handle) {
                if (!prev->second.cleared) {   // made at the start of this recording: still UNDEFINED
                    barrier(cmd, prev->second.history.handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
                    prev->second.history.layout = VK_IMAGE_LAYOUT_GENERAL;
                    prev->second.cleared = true;
                }
                copy_general(t.hist(t.hcur), prev->second.history);
            }
        }
        if (!fs->history.handle) {
            // Never swapped out: it starts from zeros - what copying its cleared image in gave.
            const nrvk::Context::Image& h = t.hist(t.hcur);
            barrier(cmd, h.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
            VkClearColorValue zero{};
            VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdClearColorImage(cmd, h.handle, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
            barrier(cmd, h.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
            fs->cleared = true;
            impl_->bound_feature = temporal->feature;
        } else {
        if (!fs->cleared) {
            // A fresh feature's image is whatever the allocator left there. The
            // gate is closed on its first frame so nothing reads it, but an
            // unwritten float image can hold NaN and a NaN multiplied by a zero
            // gate is still NaN. This is also where it reaches GENERAL, which
            // it will stay in for the rest of its life.
            barrier(cmd, fs->history.handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
            VkClearColorValue zero{};
            VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdClearColorImage(cmd, fs->history.handle, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
            barrier(cmd, fs->history.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
            fs->history.layout = VK_IMAGE_LAYOUT_GENERAL;
            fs->cleared = true;
        }
        copy_general(fs->history, t.hist(t.hcur));
        impl_->bound_feature = temporal->feature;
        }
    }
    // EngineFrame::history: the caller's history for this run, into the image this recording reads.
    if (engine && engine->history.image && fs && gate) {
        nrvk::Context::Image& dst = t.hist(impl_->rotation() ? t.hread : t.hcur);
        auto& s = impl_->session;
        barrier(cmd, engine->history.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        barrier(cmd, dst.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_TRANSFER_WRITE_BIT);
        VkImageBlit b{};
        b.srcSubresource = b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        b.srcOffsets[1] = {int32_t(engine->history.width), int32_t(engine->history.height), 1};
        b.dstOffsets[1] = {int32_t(dst.w), int32_t(dst.h), 1};
        nrvk::blit(s.ctx.physical, s.ctx.device, cmd, engine->history.image, engine->history.format, VK_IMAGE_LAYOUT_GENERAL,
                   dst.handle, dst.format, VK_IMAGE_LAYOUT_GENERAL, 1, &b, VK_FILTER_NEAREST);
        barrier(cmd, dst.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    }
    // [Reuse] cut drop: the detector on every reuse frame (its grid follows every frame), before any warp of this frame; a cut
    // it saw (read a frame late) is said in the log
    const bool fx_cut = fixes && c.reuse_cut_drop && impl_->reuse_cut_sum.device;
    if (fx_cut) {
        const uint32_t seen = static_cast<const volatile uint32_t*>(impl_->reuse_stat_buffer.mapped)[3];
        if (seen != impl_->reuse_cut_seen) {
            impl_->reuse_cut_seen = seen; ++impl_->reuse_cuts;
            nr::logf("[nr] [Reuse] a camera cut at reuse frame %u: carried edits from before it are dropped until a fresh one lands "
                     "(%llu cuts so far)", seen ? seen - 1u : 0u, (unsigned long long)impl_->reuse_cuts);
        }
        const uint32_t k = impl_->reuse_cut_k ^= 1u;
        struct { uint32_t w, h, mw, mh; float sx, sy; uint32_t frame; float threshold; uint32_t have; float ratio; } cp{
            impl_->reuse_cut_luma[0].w, impl_->reuse_cut_luma[0].h, t.lw[0], t.lh[0], engine ? engine->motion_scale_x : 1.0f,
            engine ? engine->motion_scale_y : 1.0f, uint32_t(cy.frame), c.reuse_cut_change, impl_->reuse_cut_have ? 1u : 0u, 4.0f};
        static_assert(sizeof cp == 40, "cut push");
        dispatch(cmd, impl_->reuse_cut_terms[k], (cp.w * cp.h + 63u) / 64u, 1, 1, &cp, sizeof cp);
        compute_barrier(cmd);
        dispatch(cmd, impl_->reuse_cut_sum, 1, 1, 1, &cp, sizeof cp);
        compute_barrier(cmd);
        impl_->reuse_cut_have = true;
    } else impl_->reuse_cut_have = false;
    if (reuse_frame) reuse_skip && sk != SplitKind::Last ? ++impl_->reuse_carried : ++impl_->reuse_ran;
    // [Reuse] the motion step: the accumulated motion since the stored edit's frame extended by the field in t.flow[0]
    auto accumulate = [&](uint32_t next, bool first, float sx, float sy) {
        auto& tt = impl_->temporal;
        struct { uint32_t w, h; float sx, sy; uint32_t first; } mp{tt.lw[0], tt.lh[0], sx, sy, first ? 1u : 0u};
        dispatch(cmd, impl_->reuse_motion[next], (tt.lw[0] + 7) / 8, (tt.lh[0] + 7) / 8, 1, &mp, sizeof mp);
    };
    // [Reuse] a frame that carries the edit: its answer is its own input plus the stored edit carried by the motion
    // since. Before the network (a Split part puts its cycle's input in place of this frame's), or after a cycle's last
    // part (which stores the edit it carries).
    auto carry = [&] {
        const bool first = impl_->reuse_since == 0;
        const uint32_t next = first ? 0u : impl_->reuse_acc_cur ^ 1u;
        accumulate(next, first, engine ? engine->motion_scale_x : 1.0f, engine ? engine->motion_scale_y : 1.0f);
        compute_barrier(cmd);
        if (hg_capture && cy.slot[sk_cap].frame == cy.frame) {
            // HistoryGate: the field (uv, scale 1, covering the frame) and the gate open (the post's only with a history strength)
            xcopy(impl_->reuse_acc[next], kG, cy.flow[sk_cap], kG);
            float* pp = cy.slot[sk_cap].params;
            pp[0] = pp[3] > 0.0f ? 1.0f : 0.0f; pp[1] = 1.0f; pp[2] = 1.0f; pp[8] = 1.0f; pp[9] = 1.0f; pp[10] = 0.0f; pp[11] = 0.0f;
            cy.slot[sk_cap].hg = true;
            hg_now = sk == SplitKind::Part && cy.j == 0 && !sk_slot_in && sk_slot == sk_cap;
        }
        // the accumulated motion's mean length, for the fade: the largest length first, the sum only where the fade
        // could act (runtime_reuse_stat.comp)
        const float limit = std::max(c.reuse_fade, 0.0f) * float(nw) / 1920.0f;
        struct { uint32_t w, h; float sx, sy, px, py, limit; uint32_t exact; } sp{t.lw[0], t.lh[0], 1.0f, 1.0f, float(nw),
            float(nh), limit, uint64_t(t.lw[0]) * t.lh[0] <= (1ull << 24) ? 1u : 0u};
        static_assert(sizeof sp == 32, "reuse stat push");
        dispatch(cmd, impl_->reuse_stat_max[next], (sp.w * sp.h + 4095u) / 4096u, 1, 1, &sp, sizeof sp);
        compute_barrier(cmd);
        dispatch(cmd, impl_->reuse_stat[next], 1, 1, 1, &sp, sizeof sp);
        compute_barrier(cmd);
        // the fixes this frame (runtime_reuse_warp_fix.comp's flags); none: the plain warp
        const uint32_t fix_flags = (disocc_now && impl_->reuse_dep_ok ? 2u : 0u) | (fixes && c.reuse_edge_fill ? 4u : 0u) |
                                   (fixes && c.reuse_relit ? 16u : 0u) | (fx_cut ? 8u : 0u) |
                                   (fixes && c.reuse_snap && impl_->reuse_snap_apply.device ? 32u : 0u);
        if (fix_flags) {
            struct { uint32_t w, h, mw, mh, round_u8; float limit; uint32_t flags; float disocc; uint32_t inverted, dw, dh, from1;
                     float fill_r, fill_sigma, rl0, rl1; } fp{nw, nh, t.lw[0], t.lh[0], uint32_t(impl_->round_u8), limit, fix_flags,
                std::max(c.reuse_disocc_threshold, 1.0e-4f), engine && engine->depth_inverted ? 1u : 0u, t.depth.w, t.depth.h,
                uint32_t(impl_->reuse_edit_from + 1), std::max(c.reuse_fill_radius, 1.0f), std::max(c.reuse_fill_sigma, 1.0e-3f), c.reuse_relit_k0,
                std::max(c.reuse_relit_k1, c.reuse_relit_k0 + 1.0e-4f)};
            static_assert(sizeof fp == 64, "warp_fix push");
            dispatch(cmd, impl_->reuse_warp_fix[next], (nw + 7) / 8, (nh + 7) / 8, 1, &fp, sizeof fp);
            if (fix_flags & 32u) {
                // Snap: the carried edit (in `carry`) re-fitted to this frame's luma by the guided filter, then the answer
                auto& r = *impl_;
                const uint32_t cw = r.reuse_snap_cw, ch = r.reuse_snap_ch;
                compute_barrier(cmd);
                struct { uint32_t w, h, cw, ch; } pp{nw, nh, cw, ch};
                dispatch(cmd, r.reuse_snap_prep, (cw + 7) / 8, (ch + 7) / 8, 1, &pp, sizeof pp);
                compute_barrier(cmd);
                struct { uint32_t cw, ch, radius, coef; float eps; } bp{cw, ch, std::min(c.reuse_snap_radius, 8u), 1u, std::max(c.reuse_snap_eps, 1.0e-7f)};
                dispatch(cmd, r.reuse_snap_coef, (cw + 7) / 8, (ch + 7) / 8, 1, &bp, sizeof bp);
                compute_barrier(cmd);
                bp.coef = 0u;
                dispatch(cmd, r.reuse_snap_mean, (cw + 7) / 8, (ch + 7) / 8, 1, &bp, sizeof bp);
                compute_barrier(cmd);
                struct { uint32_t w, h, cw, ch, round_u8; float amount; } ap{nw, nh, cw, ch, uint32_t(impl_->round_u8),
                                                                           std::clamp(c.reuse_snap_mix, 0.0f, 1.0f)};
                dispatch(cmd, r.reuse_snap_apply, (nw + 7) / 8, (nh + 7) / 8, 1, &ap, sizeof ap);
            }
        } else {
            struct { uint32_t w, h, mw, mh, round_u8; float limit; } wp{nw, nh, t.lw[0], t.lh[0], uint32_t(impl_->round_u8), limit};
            dispatch(cmd, impl_->reuse_warp[next], (nw + 7) / 8, (nh + 7) / 8, 1, &wp, sizeof wp);
        }
        compute_barrier(cmd);
        impl_->reuse_acc_cur = next;
        ++impl_->reuse_since;
        info.reused = true;
    };
    if (reuse_skip && sk != SplitKind::Last) carry();
    if (sk == SplitKind::Part && cy.j == 0) pre_seed = cy.slot[sk_slot].seed;
    // the steps this frame runs: all of them, or a Split part's
    const size_t steps_lo = sk == SplitKind::Part || sk == SplitKind::Last ? sk_lo : 0;
    const size_t steps_hi = sk == SplitKind::Part || sk == SplitKind::Last ? sk_hi : s.steps.size();
    // The pass (one: a caller stacks passes as runs of its own). None on a frame that only carries the edit.
    for (uint32_t pass = 0; pass < (reuse_skip && sk != SplitKind::Part && sk != SplitKind::Last ? 0u : passes); ++pass) {
        ColourFrame shot_in{}, shot_out{};
        const bool snapshot = c.model_capture && pass + 1 == passes && (sk == SplitKind::Off || sk == SplitKind::Whole);
        if (snapshot) {
            shot_in.image = ds ? frame.image : s.tex_in.handle;
            shot_in.format = ds ? frame.format : s.tex_in.format;
            shot_in.width = shot_out.width = nw; shot_in.height = shot_out.height = nh;
            shot_in.before = shot_in.after = ds ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            shot_out.image = ds && ds->store ? wb : s.surf0.handle;
            shot_out.format = ds && ds->store ? frame.format : s.surf0.format;
            shot_out.before = shot_out.after = VK_IMAGE_LAYOUT_GENERAL;
            c.model_capture(cmd, shot_in, shot_out, false);
        }
        const bool time_net = impl_->timing_ok && impl_->split_timing && !split;
        const uint32_t net_query = timing_slot * impl_->timing_stride + 2 + 2 * pass;
        if (sk == SplitKind::Last) {   // this frame's own input kept, for the carry after the cycle's last part
            xcopy(s.tex_in, kIn, cy.live_col, kG);
            xcopy(impl_->temporal.flow[0], kG, cy.live_flow, kG);
        }
        if (hg_now) xcopy(impl_->temporal.flow[0], kG, cy.live_flow, kG);   // HistoryGate: this frame's own field kept
        if (sk_slot_in || hg_now) slot_in(sk_slot);
        if (c.network_timestamp) c.network_timestamp(cmd, true);
        if (time_net) vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, impl_->timing, net_query);
        if (steps_lo < steps_hi) ran_steps = true;
        for (size_t i = steps_lo; i < steps_hi; ++i) {
            if (split && i == split->actual_before_step) {   // (a network timestamp: the first part ends, the second begins)
                compute_barrier(cmd);
                if (c.network_timestamp) c.network_timestamp(cmd, false);
                cmd = split->second;
                compute_barrier(cmd);
                if (c.network_timestamp) c.network_timestamp(cmd, true);
            }
            const auto& step = s.steps[i];
            const nrvk::Kernel* use = step.k;
            if (mask && step.k==impl_->original_pre) use = &impl_->mask_pre;
            VkDescriptorSet set = VK_NULL_HANDLE;
            if (mask && step.k==impl_->original_pre) {}
            else if (!temporal && ds && step.k==impl_->plain_pre) set = ds->pre[0];
            else if (!temporal && ds && step.k==impl_->plain_post) set = ds->post[0];
            else if (temporal && step.k==t.original_pre) {
                use = t.pingpong ? &impl_->pre_for(t.hread, t.hwrite) : &t.pre;
                if (sets) set = sets->pre[0];
            } else if (temporal && step.k==t.original_post) {
                use = !t.pingpong ? &t.post : &impl_->post_for(t.hread, t.hwrite, t.h16);
                if (sets) set = sets->post[0];
            }
            const void* push = step.push;
            // A Style in the post block's push (bits 28-29, set only when the grade pipelines exist): its grade
            // twin, over the set the plain one would bind.
            if (impl_->style_grade && step.k == impl_->graph_post) {
                uint32_t w_off = 0;
                std::memcpy(&w_off, static_cast<const uint8_t*>(push) + sizeof(PushFSwin) + sizeof(PushUps), 4);
                if (w_off & 0x30000000u) {
                    if (!set) set = use->set;
                    if (use == impl_->graph_post) use = &impl_->post_grade;
                    else if (use == &t.post) use = &t.post_grade;
                    else if (nrvk::Kernel* g = impl_->grade_of(use)) use = g;
                    else throw std::runtime_error("Style grade: no grade pipeline for this post block");
                    // Style Grade Acceleration: the same grade in closed form (its twin, the same set)
                    const nrvk::Kernel* table = use;
                    if (impl_->style_grade_accel && impl_->style_grade_accel_on) use = impl_->accel_of(use);
                    const int form = use != table ? 2 : 1;   // (said in the log when it changes)
                    if (form != impl_->grade_form_said) {
                        impl_->grade_form_said = form;
                        nr::logf("[nr] Style grade: %s", form == 2 ? "in closed form (Style Grade Acceleration)" : "step by step");
                    }
                }
            }
            // This frame's noise seed, computed in the shader: the precomputed
            // field is seed 0's.
            uint8_t pre_push[kPrePushBytes];
            const bool pre_step = temporal ? step.k == t.original_pre
                                           : mask ? step.k == impl_->original_pre : step.k == impl_->plain_pre;
            if (pre_step && (pre_seed || (s.noise_real && !s.noise_jobs.empty()))) {
                if (step.push_bytes != kPrePushBytes)
                    throw std::runtime_error("temporal pre block: unexpected push size");
                // seed 0 reads the table when there is one (NrSession::noise_buf); any other seed computes
                const uint32_t field = pre_seed ? 0u : s.noise_jobs.front().off;
                std::memcpy(pre_push, push, kPrePushBytes);
                if (pre_seed) std::memcpy(pre_push + kPreSeedAt, &pre_seed, 4);
                std::memcpy(pre_push + kPreNoiseFieldAt, &field, 4);
                push = pre_push;
            }
            if (pre_step && !s.noise_real && !s.noise_jobs.empty()) {
                impl_->seed0_run = pre_seed ? 0u : impl_->seed0_run + 1u;
                if (impl_->seed0_run >= 2u) impl_->want_noise = true;
            }
            dispatch(cmd, *use, step.gx, step.gy, step.gz, push, step.push_bytes, set);
            // Execution-only between network steps when the arena is coherent,
            // invalidate-only when it is not; the barrier after the last step
            // stays full, because the passes that follow it are not part of
            // either contract - they were not built with device-scoped loads
            // and the arena is not the only thing they read.
            const bool last = i + 1 >= steps_hi || (split && i + 1 == split->actual_before_step);   // (a Split part ends with the full barrier)
            // C=512 dispatches joined by tile counters (nr_graph.cpp NR_TCHAIN) have no barrier.
            if (!last && i < s.runner.no_barrier_after.size() && s.runner.no_barrier_after[i]) continue;
            compute_barrier(cmd, s.runner.exec_barrier && !last,
                            s.runner.inv_barrier && !last);
        }
        if (split && split->actual_before_step == s.steps.size()) {
            compute_barrier(cmd);
            if (c.network_timestamp) c.network_timestamp(cmd, false);
            cmd = split->second;
            compute_barrier(cmd);
            if (c.network_timestamp) c.network_timestamp(cmd, true);
        }
        if (time_net) { vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, impl_->timing, net_query + 1); net_stamped = true; }
        if (c.network_timestamp) c.network_timestamp(cmd, false);
        if (snapshot) c.model_capture(cmd, shot_in, shot_out, true);
    }
    if (hg_now) {   // HistoryGate: this frame's own field and parameters back
        xcopy(cy.live_flow, kG, impl_->temporal.flow[0], kG);
        float pre[12];
        std::memcpy(pre, frame_params, sizeof pre);
        pre[0] = 0.0f;   // (a Split part's gate is closed: frame_params[0] is 0 as well)
        VkBufferMemoryBarrier b[2]{{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER}, {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER}};
        for (int i = 0; i < 2; ++i) {
            b[i].srcAccessMask = VK_ACCESS_SHADER_READ_BIT; b[i].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b[i].srcQueueFamilyIndex = b[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b[i].buffer = i ? t.pre_params.handle : t.params.handle; b[i].size = VK_WHOLE_SIZE;
        }
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 2, b, 0, nullptr);
        vkCmdUpdateBuffer(cmd, t.params.handle, 0, sizeof frame_params, frame_params);
        vkCmdUpdateBuffer(cmd, t.pre_params.handle, 0, sizeof pre, pre);
        for (int i = 0; i < 2; ++i) { b[i].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; b[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT; }
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 2, b, 0, nullptr);
    }
    // where an edit is stored: the frame its input belongs to, and for the fixes its input colour and depth
    auto keep_edit_frame = [&](int64_t from, const nrvk::Context::Image& dep, bool dep_ok) {
        impl_->reuse_edit_from = from;
        if (!fixes) return;
        if (c.reuse_disocclusion || c.reuse_relit) xcopy(s.tex_in, kIn, impl_->reuse_src, kG);
        impl_->reuse_dep_ok = fx_disocc && dep_ok && dep.handle;
        if (impl_->reuse_dep_ok) xcopy(dep, kG, impl_->reuse_dep, kG);
    };
    if (sk == SplitKind::Last) {
        // The cycle's last part ran on its input frame: its edit stored, the motion since that frame replayed into the
        // accumulator, this frame's own input put back, and this frame's answer carried from the new edit.
        auto& tt = impl_->temporal;
        const bool blend_on = c.reuse_history_gate && c.reuse_blend > 0.0f && c.reuse_blend < 1.0f;
        if (blend_on && cy.slot[sk_slot].hg && cy.slot[sk_slot].dep_ok && impl_->reuse_store_blend.device && impl_->reuse_have &&
            impl_->reuse_dep_ok) {
            // Blend: the previous stored edit (copied: the store overwrites it) mixed in at its source
            xcopy(impl_->reuse_edit, kG, impl_->reuse_carry, kG);
            compute_barrier(cmd);
            struct { uint32_t w, h, mw, mh, dw, dh, inv; float alpha, depth, k0, k1; } bp{nw, nh, tt.lw[0], tt.lh[0], tt.depth.w,
                tt.depth.h, uint32_t(engine && engine->depth_inverted ? 1u : 0u), c.reuse_blend,
                c.reuse_disocc_threshold > 0.0f ? c.reuse_disocc_threshold : 0.1f, c.reuse_blend_k0,
                c.reuse_disocclusion || c.reuse_relit ? c.reuse_blend_k1 : 0.0f};
            static_assert(sizeof bp == 44, "store_blend push");
            dispatch(cmd, impl_->reuse_store_blend, (nw + 7) / 8, (nh + 7) / 8, 1, &bp, sizeof bp);
        } else {
            struct { uint32_t w, h; } stp{nw, nh};
            dispatch(cmd, impl_->reuse_store, (nw + 7) / 8, (nh + 7) / 8, 1, &stp, sizeof stp);
        }
        compute_barrier(cmd);
        impl_->reuse_have = true;
        impl_->reuse_since = 0;
        keep_edit_frame(cy.slot[sk_slot].frame, cy.dep[sk_slot], cy.slot[sk_slot].dep_ok);
        // the parts' post wrote hwrite (the pair is the same on every part: it moves only here)
        if (tt.pingpong) {
            tt.hcur = tt.hwrite;
            if (fs && impl_->rotation()) { impl_->slot_pairs[temporal->feature] = {tt.hread, tt.hwrite}; fs->slot = int(tt.hwrite); }
        }
        for (int r = 0; r < cy.ring_n; ++r) {
            xcopy(cy.ring[r], kG, tt.flow[0], kG);
            const bool first = impl_->reuse_since == 0;
            const uint32_t next = first ? 0u : impl_->reuse_acc_cur ^ 1u;
            accumulate(next, first, engine->motion_scale_x, engine->motion_scale_y);
            compute_barrier(cmd);
            impl_->reuse_acc_cur = next;
            ++impl_->reuse_since;
        }
        xcopy(cy.live_col, kG, s.tex_in, kIn);
        xcopy(cy.live_flow, kG, tt.flow[0], kG);
        cy.ring_n = 0; cy.active = false; cy.next_slot = cy.frame + 1; ++cy.cycles;
        carry();
    }
    if (sk == SplitKind::Part) ++cy.j;
    if (ran_steps) { std::lock_guard<std::mutex> l(g_arena_mutex); g_arena_user[s.act.handle] = impl_.get(); }
    if (reuse_frame && !reuse_skip) {
        // this network frame's edit, for the frames that carry it
        struct { uint32_t w, h; } stp{nw, nh};
        dispatch(cmd, impl_->reuse_store, (nw + 7) / 8, (nh + 7) / 8, 1, &stp, sizeof stp);
        compute_barrier(cmd);
        impl_->reuse_have = true;
        impl_->reuse_since = 0;
        keep_edit_frame(cy.frame, t.depth, disocc_now);
    }
    if (temporal) {
        // The latch is set after every recorded frame and `reset` never clears
        // it: reset suppresses consumption, it does not un-write the buffer.
        if (fs) { fs->latch = true; fs->parity ^= 1u; }
        else { t.latch = true; t.parity ^= 1u; }
        // The post variant wrote this frame's history into the other image (hwrite, now the feature's) - not on a frame
        // that carried the edit or ran a Split part (nothing was written; the cycle's last part moves it).
        if (t.pingpong && !reuse_skip) {
            t.hcur = t.hwrite;
            if (fs && impl_->rotation()) { impl_->slot_pairs[temporal->feature] = {t.hread, t.hwrite}; fs->slot = int(t.hwrite); }
        }
        if (history_consumed) *history_consumed = gate;
    }
    impl_->check_record(cmd);
    // Retired features, destroyed once enough recordings have gone by that the
    // submission holding their last use cannot still be executing.
    ++impl_->recordings;
    for (size_t i = impl_->retiring.size(); i-- > 0;) {
        if (impl_->recordings < impl_->retiring[i].second || !impl_->retiring[i].uses.ready()) continue;
        s.ctx.destroy(impl_->retiring[i].first);
        impl_->retiring.erase(impl_->retiring.begin() + long(i));
    }
    info.network_dispatches = reuse_skip ? 0u : uint32_t(s.steps.size()) * passes;
    if (c.apply_model) {
        if (mask) {
            struct { uint32_t w,h;float intensity; } push{frame.width,frame.height,c.intensity};
            dispatch(cmd,impl_->mask_resolve,(frame.width+7)/8,(frame.height+7)/8,1,&push,sizeof push);
            compute_barrier(cmd);
        }
        const VkImage out = s.surf0.handle;
        const uint32_t extent[] = {frame.width, frame.height, uint32_t(impl_->round_u8)};
        if (!impl_->post_alpha || mask)
            dispatch(cmd, impl_->alpha, (frame.width + 7) / 8, (frame.height + 7) / 8, 1, extent, sizeof extent);
        if (stored) {
            // The post block's store was the write-back.
        } else {
        barrier(cmd, out, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        if (tgt)
            barrier(cmd, tgt->image, tgt->before, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    tgt->before_stage, tgt->before_access, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        else
        barrier(cmd, frame.image, ds ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                ds ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT,
                ds ? VK_ACCESS_SHADER_READ_BIT : VK_ACCESS_TRANSFER_READ_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        if (impl_->direct_out) {
            // Already the frame's bits (an *_SRGB frame takes its UNORM twin's).
            vkCmdCopyImage(cmd, out, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           wb, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        } else if(encoded.handle) {
            barrier(cmd,encoded.handle,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_READ_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_WRITE_BIT);
            nrvk::blit(s.ctx.physical, s.ctx.device, cmd, out, s.surf0.format, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       encoded.handle, encoded.format, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
            barrier(cmd,encoded.handle,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_READ_BIT);
            vkCmdCopyImage(cmd,encoded.handle,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           wb,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&region);
            barrier(cmd,encoded.handle,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,VK_IMAGE_LAYOUT_GENERAL,
                    VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_READ_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_READ_BIT|VK_ACCESS_TRANSFER_WRITE_BIT);
        } else if (impl_->transfer == Transfer::DirectBlit) {
            nrvk::blit(s.ctx.physical, s.ctx.device, cmd, out, s.surf0.format, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, wb,
                       tgt ? tgt->format : frame.format, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
        } else {
            vkCmdCopyImage(cmd, out, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           wb, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        }
        barrier(cmd, out, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        }
        info.applied = true;
    }
    if (tgt) {
        barrier(cmd, frame.image, ds ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, frame.after,
                ds ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT,
                ds ? VK_ACCESS_SHADER_READ_BIT : VK_ACCESS_TRANSFER_READ_BIT, frame.after_stage, frame.after_access);
        if (stored)
            barrier(cmd, tgt->image, VK_IMAGE_LAYOUT_GENERAL, tgt->after, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                    VK_ACCESS_SHADER_WRITE_BIT, tgt->after_stage, tgt->after_access);
        else
        barrier(cmd, tgt->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, tgt->after, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_TRANSFER_WRITE_BIT, tgt->after_stage, tgt->after_access);
    } else if (stored)
        barrier(cmd, frame.image, VK_IMAGE_LAYOUT_GENERAL, frame.after, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_WRITE_BIT, frame.after_stage, frame.after_access);
    else
    barrier(cmd, frame.image, c.apply_model ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL
                              : ds ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            frame.after, c.apply_model || !ds ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            c.apply_model ? VK_ACCESS_TRANSFER_WRITE_BIT : ds ? VK_ACCESS_SHADER_READ_BIT : VK_ACCESS_TRANSFER_READ_BIT,
            frame.after_stage, frame.after_access);
    if (depth_direct)
        barrier(cmd, engine->depth.image, VK_IMAGE_LAYOUT_GENERAL, engine->depth.after,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
                engine->depth.after_stage, engine->depth.after_access);
    if (mv_direct)
        barrier(cmd, engine->motion.image, VK_IMAGE_LAYOUT_GENERAL, engine->motion.after,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
                engine->motion.after_stage, engine->motion.after_access);
    if (engine && temporal)
        impl_->incheck.end(s.ctx, cmd, tgt && (tgt->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) ? *tgt : frame, *engine, impl_->temporal.flow[0], impl_->temporal.depth,
                           depth_direct, game_depth_net && !impl_->depth_unread,
                           history_consumed && *history_consumed, impl_->mw, impl_->mh, mv_direct);
    if (impl_->timing_ok && !split) {
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, impl_->timing,
                            timing_slot * impl_->timing_stride + 1);
        impl_->slot_passes[timing_slot] = impl_->split_timing ? (sk == SplitKind::Off ? passes : (net_stamped ? 1u : 0u)) : 0;
        ++impl_->timings_recorded;
        impl_->timing_slot = (timing_slot + 1) % Impl::kTimingSlots;
        // Collect whatever has finished. Never waits; the caller is a render
        // thread and this is a diagnostic.
        impl_->read_timing();
    }
    return result;
}

void set_input_check(bool on, const std::string& folder, int pictures) {
    incheck::g_folder = folder;
    incheck::g_dumps_left = pictures;
    incheck::g_on = on;
    if (on) nr::logf("[nr] input check on: every ~600 recordings the engine inputs and the output are read back "
                     "and scored; pictures of the first %d in which the picture moves in %s", pictures,
                     folder.empty() ? "(none)" : folder.c_str());
}

float Runtime::last_gpu_ms() const { return impl_->gpu_ms; }
float Runtime::average_gpu_ms() const { return impl_->gpu_ms_avg; }
float Runtime::average_network_ms() const { return impl_->split_timing ? impl_->net_ms_avg : 0.0f; }
void Runtime::discard_timing() { impl_->timings_recorded = 0; }

// ---- the D3D12 passthrough's network (nr_d3d12_net_plan.hpp) ---------------------------------------------------
//
// Runtime::Runtime's model choice and build arguments, and NrSession::build with plan_only (the lowering; no device, no
// pipelines), for a caller that runs the dispatches itself. Divergences from the constructor, all of them about the
// Vulkan host this has not got: no device checks or adopt, no pipeline binaries check (ACO Mode is the configured
// directory alone), no --tex-in-format / --out0-format (the D3D12 side hands the network RGBA32F), no int4 network.
bool plan_d3d12_network(const std::string& root_in, uint32_t mw, uint32_t mh, bool allow_small_fp8_optimized, D3d12NetPlan* out,
                        std::string* why, int model_choice, nr::arch::GpuArch arch) {
    try {
        *out = D3d12NetPlan{};
        const auto root = std::filesystem::canonical(nr::u8::path(root_in));
        const auto data = std::filesystem::is_directory(root / "dlssnr-amd") ? root / "dlssnr-amd" : root;
        if (data == root) { *why = "no dlssnr-amd folder in " + root.string(); return false; }
        const std::string ini = ini_of(data.parent_path());
        std::string aco = nr::binary::directory();
        if (aco.empty()) {
            *why = "ACO Mode is off" + (nr::binary::disabled_why().empty() ? std::string()
                                                                           : " (" + nr::binary::disabled_why() + ")");
            return false;
        }
        // The architecture's network: RDNA3 the bundle's own rdna3 folder (its stand-ins name their records; the Vulkan
        // runtime's aco_rdna3 layout), whether or not a Vulkan device of NR's switched the process's ACO folder to it
        // already (use_rdna3); RDNA4 the bundle itself; anything else none.
        bool rdna3 = false;
        switch (arch) {
        case nr::arch::GpuArch::rdna3: rdna3 = true; break;
        case nr::arch::GpuArch::rdna4:
            if (aco.size() > 6 && aco.compare(aco.size() - 6, 6, "/rdna3") == 0) aco.resize(aco.size() - 6);
            break;
        case nr::arch::GpuArch::unknown: case nr::arch::GpuArch::rdna1: case nr::arch::GpuArch::rdna2:
            *why = std::string("NR has no network for this GPU's architecture (") + nr::arch::name(arch) + ")";
            return false;
        }
        if (rdna3) {
            if (aco.size() > 6 && aco.compare(aco.size() - 6, 6, "/rdna3") == 0) aco.resize(aco.size() - 6);
            aco += "/rdna3";
            std::error_code ec;
            if (!std::filesystem::is_directory(nr::u8::path(aco + "/records"), ec)) { *why = "the RDNA3 records are missing (" + aco + ")"; return false; }
        }
        const auto network_shaders = std::filesystem::path(aco) / "shaders";
        // The model, as the constructor picks it: DLSSNR_MODEL over dlssnr-amd.ini [Network] Model; none: CC_SMALL_FP8.
        NetworkModel network = NetworkModel::SmallFp8;
        bool small_fp8_optimized = false, silver_aardwold_optimized = false, int4 = false;
        bool small_fp8_performance = false;   // CC_SMALL_FP8_OPTIMIZED at Performance or Ultra Performance
                                              // (CC_SMALL_FP8_OPTIMIZED-performance/)
        int level = nr::kLayersQuality;
        const std::filesystem::path xroot = rdna3 ? std::filesystem::path(aco) / "CC_SMALL_FP8_OPTIMIZED" : data / "CC_SMALL_FP8_OPTIMIZED";
        const std::filesystem::path sroot = rdna3 ? std::filesystem::path(aco) / "CC_SMALL_FP8_OPTIMIZED-performance" : data / "CC_SMALL_FP8_OPTIMIZED-performance";
        const std::filesystem::path oroot = rdna3 ? std::filesystem::path(aco) / "CC_SILVER_AARDWOLD_OPTIMIZED" : data / "CC_SILVER_AARDWOLD_OPTIMIZED";
        std::filesystem::path i4root = data / "CC_SILVER_AARDWOLD_OPTIMIZED-balanced";
        // the int4 levels' SPIR-V: i4root's on RDNA4; RDNA3's own stand-ins in aco/rdna3/<level>/shaders (the tables -
        // vit/, swin/, settings.txt - are i4root's on both, as the Vulkan runtime's i4spv)
        const auto i4spv = [&] { return rdna3 ? std::filesystem::path(aco) / i4root.filename() / "shaders" : i4root / "shaders"; };
        std::map<std::string, std::string> int4_cfg;
        std::string from;
        {
            std::string env;
#ifdef _WIN32
            { char b[64] = {}; const unsigned long n = GetEnvironmentVariableA("DLSSNR_MODEL", b, sizeof b); if (n && n < sizeof b) env = b; }
#endif
            if (env.empty()) if (const char* e = std::getenv("DLSSNR_MODEL")) env = e;
            const int ev = env.empty() ? -1 : nr::network_value(env);
            const int iv = model_choice >= 0 || ev >= 0 ? -1 : nr::ini_network(ini);
            from = model_choice >= 0 ? "caller" : ev >= 0 ? "DLSSNR_MODEL" : iv >= 0 ? "dlssnr-amd.ini" : "default";
            int v = model_choice >= 0 ? (model_choice == nr::kSmallFp8 ? 1 : nr::network_small_fp8_optimized(model_choice) ? 2 : nr::network_silver_aardwold_optimized(model_choice) ? 3 : 0)
                                      : (ev >= 0 ? ev : iv);
            if (v == 0 || v == 3) network = NetworkModel::SilverAardwold;
            std::error_code ec;
            if (v == 3) {
                const char* missing = !std::filesystem::is_regular_file(oroot / "shaders" / "fixed-attention.txt", ec) ||
                                      !std::filesystem::is_directory(oroot / "shaders" / "temporal", ec) ? "dlssnr-amd/CC_SILVER_AARDWOLD_OPTIMIZED/ is incomplete"
                    : !std::filesystem::is_regular_file(data / "CC_SILVER_AARDWOLD_OPTIMIZED.bin", ec)
                              ? "dlssnr-amd/CC_SILVER_AARDWOLD_OPTIMIZED.bin is missing"
                    : nullptr;
                if (missing) {
                    out->note = std::string("CC_SILVER_AARDWOLD_OPTIMIZED, but ") + missing + ": CC_SILVER_AARDWOLD";
                    v = 0;
                } else {
                    silver_aardwold_optimized = true;
                }
            }
#if NR_INT4
            if (silver_aardwold_optimized) {
                std::string int4_env;
#ifdef _WIN32
                { char b[16] = {}; const unsigned long n = GetEnvironmentVariableA("DLSSNR_INT4", b, sizeof b); if (n && n < sizeof b) int4_env = b; }
#endif
                if (int4_env.empty()) if (const char* e = std::getenv("DLSSNR_INT4")) int4_env = e;
                level = nr::network_silver_aardwold_optimized(model_choice) ? nr::network_layers(model_choice) : nr::layers_value(int4_env);
                if (!nr::network_silver_aardwold_optimized(model_choice) && int4_env.empty()) {
                    const int il = nr::ini_layers(ini, "cc_silver_aardwold_optimized");
                    level = il >= 0 ? il : nr::kLayersDefault;
                }
                if (level < 0) level = nr::kLayersQuality;
                i4root = data / (level == nr::kLayersPerformance ? "CC_SILVER_AARDWOLD_OPTIMIZED-performance"
                                 : level == nr::kLayersUltra ? "CC_SILVER_AARDWOLD_OPTIMIZED-ultra"
                                 : "CC_SILVER_AARDWOLD_OPTIMIZED-balanced");
                const auto i4weights = data / "CC_SILVER_AARDWOLD_OPTIMIZED_INT4.bin";
                if (level >= nr::kLayersBalanced) {
                    const std::string incomplete = "dlssnr-amd/" + i4root.filename().string() + "/ is incomplete";
                    const char* missing = !std::filesystem::is_directory(i4spv() / "temporal", ec) || !std::filesystem::is_directory(i4root / "vit", ec) ||
                                          !std::filesystem::is_regular_file(i4root / "settings.txt", ec) ? incomplete.c_str()
                        : !std::filesystem::is_regular_file(i4weights, ec) ? "dlssnr-amd/CC_SILVER_AARDWOLD_OPTIMIZED_INT4.bin is missing"
                        : !std::filesystem::is_directory(std::filesystem::path(aco) / "int4/records", ec) ? "the ACO INT4 records are missing"
                        : nullptr;
                    if (missing) {
                        out->note = std::string("optimized layers ") + nr::layers_word(level) + " requested, but " + missing + ": CC_SILVER_AARDWOLD_OPTIMIZED at quality";
                        level = nr::kLayersQuality;
                    } else {
                        int4 = true;
                        int4_cfg["NR_I4_DIR"] = (i4root / "vit").string();
                        if (std::filesystem::is_directory(i4root / "swin", ec)) int4_cfg["NR_SWI4_DIR"] = (i4root / "swin").string();
                        int4_cfg["NR_I4_WEIGHTS"] = i4weights.string();
                        const auto t = slurp((i4root / "settings.txt").string());
                        nr::int4_settings(std::string(t.begin(), t.end()), int4_cfg);
                    }
                }
            }
#endif
            if (v == 2) {
                const char* missing = !allow_small_fp8_optimized ? "its kernels have no ACO records"
                    : !std::filesystem::is_regular_file(xroot / "shaders" / "fixed-attention.txt", ec) ||
                              !std::filesystem::is_directory(xroot / "shaders" / "temporal", ec) ? "dlssnr-amd/CC_SMALL_FP8_OPTIMIZED/ is incomplete"
                    : !std::filesystem::is_regular_file(data / "CC_SMALL_FP8_OPTIMIZED.bin", ec)
                              ? "dlssnr-amd/CC_SMALL_FP8_OPTIMIZED.bin is missing"
                    : nullptr;
                if (missing) {
                    out->note = std::string("CC_SMALL_FP8_OPTIMIZED, but ") + missing + ": CC_SMALL_FP8";
                    v = 1;
                } else {
                    small_fp8_optimized = true;
                }
            }
            // CC_SMALL_FP8_OPTIMIZED's level, as the constructor picks it: the caller's choice over
            // [CC_SMALL_FP8_OPTIMIZED] Layers; Performance its own shaders (CC_SMALL_FP8_OPTIMIZED-performance/), Ultra
            // Performance Performance's with the ViT's int4 layers (CC_SMALL_FP8_OPTIMIZED-ultra/, RDNA4); anything
            // missing: the level below.
            if (small_fp8_optimized) {
                int lv = nr::network_small_fp8_optimized(model_choice) ? nr::network_layers(model_choice) : -1;
                if (lv < 0) {
                    const int il = nr::ini_layers(ini, "cc_small_fp8_optimized");
                    lv = il >= 0 ? il : nr::kSmallFp8LayersDefault;
                }
                const int want = nr::network_with_layers(nr::kSmallFp8Optimized, lv);
                bool perf = want != nr::kSmallFp8Optimized, ultra = want == nr::kSmallFp8OptimizedUltra;
                if (perf && (!std::filesystem::is_regular_file(sroot / "shaders" / "vit-kv-pool.txt", ec) ||
                             !std::filesystem::is_directory(sroot / "shaders" / "temporal", ec))) {
                    out->note = "CC_SMALL_FP8_OPTIMIZED performance, but dlssnr-amd/CC_SMALL_FP8_OPTIMIZED-performance/ is incomplete: quality";
                    perf = ultra = false;
                }
#if NR_INT4
                if (ultra) {
                    const auto uroot = data / "CC_SMALL_FP8_OPTIMIZED-ultra", uweights = data / "CC_SMALL_FP8_OPTIMIZED_INT4.bin";
                    const char* missing = rdna3 ? "its int4 layers do not run on RDNA3 / RDNA3.5 yet"
                        : !std::filesystem::is_directory(uroot / "shaders" / "temporal", ec) || !std::filesystem::is_directory(uroot / "vit", ec) ||
                                  !std::filesystem::is_regular_file(uroot / "settings.txt", ec) ? "dlssnr-amd/CC_SMALL_FP8_OPTIMIZED-ultra/ is incomplete"
                        : !std::filesystem::is_regular_file(uweights, ec) ? "dlssnr-amd/CC_SMALL_FP8_OPTIMIZED_INT4.bin is missing"
                        : !std::filesystem::is_directory(std::filesystem::path(aco) / "int4/records", ec) ? "the ACO INT4 records are missing"
                        : nullptr;
                    if (missing) {
                        out->note = std::string("CC_SMALL_FP8_OPTIMIZED ultra performance, but ") + missing + ": performance";
                        ultra = false;
                    } else {
                        int4 = true;
                        i4root = uroot;
                        int4_cfg["NR_I4_DIR"] = (i4root / "vit").string();
                        int4_cfg["NR_I4_WEIGHTS"] = uweights.string();
                        const auto sweights = data / "CC_SMALL_FP8_OPTIMIZED_INT4_SINK.bin";
                        if (std::filesystem::is_directory(i4root / "vit-sink", ec) && std::filesystem::is_regular_file(sweights, ec)) {
                            int4_cfg["NR_I4_DIR_SINK"] = (i4root / "vit-sink").string();
                            int4_cfg["NR_I4_WEIGHTS_SINK"] = sweights.string();
                        }
                        const auto t = slurp((i4root / "settings.txt").string());
                        nr::int4_settings(std::string(t.begin(), t.end()), int4_cfg);
                    }
                }
#else
                ultra = false;
#endif
                small_fp8_performance = perf;
                level = ultra ? nr::kLayersUltra : perf ? nr::kLayersPerformance : nr::kLayersQuality;
            }
            if (network == NetworkModel::SmallFp8 && !small_fp8_optimized &&
                !std::filesystem::is_regular_file(data / "CC_SMALL_FP8.bin", ec)) {
                out->note = "dlssnr-amd/CC_SMALL_FP8.bin is missing: CC_SILVER_AARDWOLD";
                network = NetworkModel::SilverAardwold;
            }
        }
        out->model = silver_aardwold_optimized ? nr::network_label(nr::network_with_layers(nr::kSilverAardwoldOptimized, level))
                   : small_fp8_optimized ? nr::network_label(nr::network_with_layers(nr::kSmallFp8Optimized, level))
                   : network == NetworkModel::SmallFp8 ? "CC_SMALL_FP8" : "CC_SILVER_AARDWOLD";
        out->model += " (" + from + ")";
        auto ini_on = [&](const char* key) {
            std::string v = nr::ini_network_key(ini, key);
            for (auto& ch : v) ch = char(std::tolower(static_cast<unsigned char>(ch)));
            return !(v == "0" || v == "false" || v == "off" || v == "no");
        };
        out->style_grade = ini_on("style grade");
        const auto native = make_native_plan(mw, mh, network);
        std::istringstream plan_stream(native.text);
        const auto prepared_plan = parse_plan(plan_stream);
        auto arena_reuse = [] {
            const char* e = std::getenv("NR_ARENA_REUSE");
            return e && *e ? std::atoi(e) != 0 : kArenaReuseDefault;
        };
        // --lazy-images as the runtime builds: the pre push says "no noise table" until frames keep seed 0 and the table
        // is made (Runtime::Impl::make_noise; the D3D12 side does the same).
        std::vector<std::string> arguments = {"nr_runtime", "--plan", "compiled native descriptor",
            "--unpacked", (data / "model").string(),
            "--spv-dir", network_shaders.string(),
            "--host-boundary", arena_reuse() ? "--reuse" : "--no-reuse", "--source-width", std::to_string(mw),
            "--source-height", std::to_string(mh), "--accumulation", "fp32",
            "--pipeline-cache", writable_under(data, data / "pipeline.cache").string(), "--lazy-images"};
        // This planner has already selected the architecture's ACO folder. Do not let
        // network_spv_dir replace RDNA3's base shaders with a process-global directory.
        if (rdna3) arguments.push_back("--spv-dir-aco");
        if (small_fp8_optimized || silver_aardwold_optimized) {
            for (size_t i = 0; i + 1 < arguments.size(); ++i) {
                const auto& own = small_fp8_optimized ? small_fp8_performance ? sroot : xroot : oroot;
                if (arguments[i] == "--spv-dir") arguments[i + 1] = (own / "shaders").string();
                if (arguments[i] == "--pipeline-cache") arguments[i + 1] = writable_under(data, own / "pipeline.cache").string();
            }
            arguments.push_back("--spv-dir-aco");
        }
        if (int4) {
            for (size_t i = 0; i + 1 < arguments.size(); ++i) {
                if (arguments[i] == "--spv-dir") arguments[i + 1] = i4spv().string();
                if (arguments[i] == "--pipeline-cache") arguments[i + 1] = writable_under(data, i4root / "pipeline.cache").string();
            }
        }
        {
            const auto pack = data / (small_fp8_optimized ? "CC_SMALL_FP8_OPTIMIZED.bin"
                                      : silver_aardwold_optimized ? "CC_SILVER_AARDWOLD_OPTIMIZED.bin"
                                      : network == NetworkModel::SmallFp8 ? "CC_SMALL_FP8.bin" : "CC_SILVER_AARDWOLD.bin");
            if (!std::filesystem::is_regular_file(pack)) { *why = "missing " + pack.string(); return false; }
            arguments.push_back("--model-pack"); arguments.push_back(pack.string());
            if ((silver_aardwold_optimized && int4 && level >= nr::kLayersPerformance) || (small_fp8_optimized && small_fp8_performance)) {
                arguments.push_back("--model-pack-variant"); arguments.push_back("performance");
            }
        }
        std::vector<char*> argv;
        for (auto& a : arguments) argv.push_back(a.data());
        std::lock_guard<std::mutex> lock(build_mutex);
#if NR_INT4
        const nr::BuildCfgScope cfg_scope(&int4_cfg);
#endif
        NrSession s;
        s.ctx.set_arch(arch);   // the architecture's lowering (its FP16 matrices, its packing): the stand-ins' interfaces are its
        s.plan_only = true;
        s.weights_out = &out->weights;
        const int built = s.build(int(argv.size()), argv.data(), &prepared_plan);
        if (built != 4 || !s.missing.empty() || !s.core) {
            *why = "the graph's lowering failed (" + std::to_string(built) + (s.missing.empty() ? "" : ", missing files") + ")";
            return false;
        }
        const GraphCore& c = *s.core;
        out->disp.reserve(c.disp.size());
        for (size_t i = 0; i < c.disp.size(); ++i) {
            const Disp& d = c.disp[i];
            D3d12NetPlan::Dispatch x;
            x.kern = d.kern; x.gx = d.gx; x.gy = d.gy; x.gz = d.gz; x.push = d.push;
            x.no_barrier_after = i + 1 < c.disp.size() && i < c.no_barrier_after.size() && c.no_barrier_after[i] != 0;
            // put_act_address: the arena's address at act_lo (PushVAttn for vitattn, PushGemm for the GEMMs)
            const size_t gap = int4 ? (d.kern == "vitattn" ? offsetof(PushVAttn, act_lo) : gemm_push_kern(d.kern) ? offsetof(PushGemm, act_lo) : 0) : 0;
            if (gap && x.push.size() >= gap + 8) { std::memmove(x.push.data() + gap, x.push.data() + gap + 8, x.push.size() - gap - 8); std::memset(x.push.data() + x.push.size() - 8, 0, 8); }
            else if (d.kern == "vitattn" && d.push.size() >= sizeof(PushVAttn)) x.act_at = int(offsetof(PushVAttn, act_lo));
            else if (gemm_push_kern(d.kern) && d.push.size() >= sizeof(PushGemm)) x.act_at = int(offsetof(PushGemm, act_lo));
            out->disp.push_back(std::move(x));
        }
        // The temporal path, as Runtime::Runtime sets it up (temporal_config.enable): the ACO bundle's shaders/temporal
        // (CC_SMALL_FP8_OPTIMIZED: its own), the no-upper-clamp pre when the graph's pre is fswinimagepreds32nh and the package has
        // it, the post's Style-grade twin when it exists (else no grading), the RGBA16F history's posts when the folder
        // has them (and the grade twin where the RGBA32F post has one: the runtime's h16_ok).
        {
            auto& t = out->temporal;
            const bool pre_nh = std::any_of(c.disp.begin(), c.disp.end(), [](const Disp& d) { return d.kern == "fswinimagepreds32nh"; });
            const std::string pre_name = pre_nh ? "fswinimagepreds32nh" : "fswinimagepreds32";
            for (size_t i = 0; i < c.disp.size(); ++i) {
                if (c.disp[i].kern == pre_name && t.pre < 0) t.pre = int(i);
                if (c.disp[i].kern == "fswinimagepost32") t.post = int(i);
            }
            if (t.pre < 0 || t.post < 0) { *why = "the temporal path requires the fused FP32 image kernels"; return false; }
            if (c.disp[size_t(t.pre)].push.size() != kPrePushBytes) { *why = "temporal pre block: unexpected push size"; return false; }
            const auto shaders = int4 ? i4spv() / "temporal"
                               : silver_aardwold_optimized ? oroot / "shaders" / "temporal"
                               : small_fp8_optimized ? (small_fp8_performance ? sroot : xroot) / "shaders" / "temporal"
                               : network_shaders / "temporal";
            std::error_code ec;
            auto have = [&](const char* name) { return std::filesystem::is_regular_file(shaders / name, ec); };
            const bool tp_nh = pre_nh && have("temporal_pre_fp32nh.spv");
            t.pre_spv = (shaders / (tp_nh ? "temporal_pre_fp32nh.spv" : "temporal_pre_fp32.spv")).string();
            t.post_spv = (shaders / "temporal_post_fp32.spv").string();
            if (!std::filesystem::is_regular_file(t.pre_spv, ec) || !std::filesystem::is_regular_file(t.post_spv, ec)) {
                *why = "the temporal shaders are missing in " + shaders.string(); return false;
            }
            const bool grade32 = have("temporal_post_fp32_grade.spv");
            if (grade32) t.post_grade_spv = (shaders / "temporal_post_fp32_grade.spv").string();
            if (have("temporal_post_fp32h16.spv") && (!grade32 || have("temporal_post_fp32h16_grade.spv"))) {
                t.post16_spv = (shaders / "temporal_post_fp32h16.spv").string();
                if (grade32) t.post16_grade_spv = (shaders / "temporal_post_fp32h16_grade.spv").string();
            }
            if (!grade32) out->style_grade = false;
            // and their closed-form twins (Style Grade Acceleration; as the runtime: every grade twin or none)
            if (grade32 && have("temporal_post_fp32_grade_accel.spv") &&
                (t.post16_grade_spv.empty() || have("temporal_post_fp32h16_grade_accel.spv"))) {
                t.post_grade_accel_spv = (shaders / "temporal_post_fp32_grade_accel.spv").string();
                if (!t.post16_grade_spv.empty())
                    t.post16_grade_accel_spv = (shaders / "temporal_post_fp32h16_grade_accel.spv").string();
            }
            out->style_grade_accel = ini_on("style grade acceleration");
            // [Network] History Precision: 16 (the default) or 32; NR_HIST16 in the environment wins (Runtime::Runtime)
            {
                std::string v = nr::ini_network_key(ini, "history precision");
                for (auto& ch : v) ch = char(std::tolower(static_cast<unsigned char>(ch)));
                t.history_f16 = !(v == "32" || v == "fp32" || v == "full" || v == "rgba32f");
                if (const char* e = std::getenv("NR_HIST16")) t.history_f16 = std::atoi(e) != 0;
            }
            t.pre_push_bytes = kPrePushBytes;
            t.seed_at = kPreSeedAt;
            t.noise_field_at = kPreNoiseFieldAt;
            t.blend_scale = network == NetworkModel::SmallFp8 ? kPostBlendScaleSmallFp8 : kPostBlendScale;
            t.motion_without_depth = ini_on("motion without depth");
        }
        for (const NoiseJob& j : c.noise) out->noise.push_back({j.off, j.width, j.height, j.seed, j.noise});
        out->noise_in_buffer = c.noise_in_buffer;
        if (c.noise_in_buffer) {   // NrSession::noise_bytes: 16 bytes, then every job's table
            out->noise_bytes = 16;
            for (const NoiseJob& j : c.noise) out->noise_bytes += uint64_t(j.width) * j.height * 8u;
        }
        out->weights_end = c.weights_end;
        out->act_total = c.act_total;
        out->spv_dir = c.spv_dir;
        out->width = mw; out->height = mh;
        out->work_w = native.width; out->work_h = native.height;
        // The tail (the records, and the noise table when it is not in a buffer of its own) at weights_end, as retarget
        // puts it into the network memory.
        if (out->weights.size() < c.weights_end + c.tail.size()) out->weights.resize(c.weights_end + c.tail.size(), 0);
        if (!c.tail.empty()) std::memcpy(out->weights.data() + c.weights_end, c.tail.data(), c.tail.size());
        return true;
    } catch (const std::exception& e) {
        *why = e.what();
        return false;
    }
}

void d3d12_net_controls(D3d12NetPlan::Dispatch& d, const D3d12NetControls& c, bool grade) {
    // As Runtime::record_all: the post block itself restores the alpha (and the 8-bit rounding) - the automatic
    // character mask only steers the pre block (its skin / background push); no separate alpha pass (that one is the
    // Vulkan runtime's for an external control mask, which the D3D12 passthrough has none of).
    patch_push_controls(d.push, d.kern, c.style, c.intensity, c.local_tone, c.local_structure, c.skin_structure,
                        c.automatic_mask, true, c.round_u8, grade);
}
}  // namespace nr

namespace nr { bool Runtime::recordings_done() const { return impl_->gpu_uses.ready(); } }

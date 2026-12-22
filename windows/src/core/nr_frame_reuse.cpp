// Split two-sided reconstruction of alternate rendered frames.
#include "nr_frame_reuse.hpp"
#include "nr_frame_reuse_policy.hpp"
#include "nr_frame_pair.hpp"
#include "nr_log.hpp"
#include "nr_gpu_completion.hpp"
#include "nr_runtime_dispatch.hpp"
#include "nrvk.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <mutex>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <optional>
#include <map>
#include <iterator>
#include <stdexcept>
#include <vector>

namespace nr::frame_reuse {
namespace {
using Image=nrvk::Context::Image;
void check(VkResult r) { if(r!=VK_SUCCESS) throw std::runtime_error("frame reuse Vulkan error "+std::to_string(r)); }
VkImageAspectFlags aspects(VkFormat f) {
    switch(f) {
    case VK_FORMAT_D16_UNORM:case VK_FORMAT_X8_D24_UNORM_PACK32:case VK_FORMAT_D32_SFLOAT:return VK_IMAGE_ASPECT_DEPTH_BIT;
    case VK_FORMAT_D16_UNORM_S8_UINT:case VK_FORMAT_D24_UNORM_S8_UINT:case VK_FORMAT_D32_SFLOAT_S8_UINT:
        return VK_IMAGE_ASPECT_DEPTH_BIT|VK_IMAGE_ASPECT_STENCIL_BIT;
    default:return VK_IMAGE_ASPECT_COLOR_BIT;
    }
}
void barrier(VkCommandBuffer cmd,VkImage im,VkImageLayout from,VkImageLayout to,VkImageAspectFlags aspect=VK_IMAGE_ASPECT_COLOR_BIT) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.oldLayout=from;b.newLayout=to;b.image=im;b.subresourceRange={aspect,0,1,0,1};
    b.srcQueueFamilyIndex=b.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
    b.srcAccessMask=from==VK_IMAGE_LAYOUT_UNDEFINED?0:VK_ACCESS_MEMORY_READ_BIT|VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask=VK_ACCESS_MEMORY_READ_BIT|VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,0,0,nullptr,0,nullptr,1,&b);
}
void memory(VkCommandBuffer cmd) {
    VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};b.srcAccessMask=VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask=VK_ACCESS_MEMORY_READ_BIT|VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,0,1,&b,0,nullptr,0,nullptr);
}
ColourFrame frame(const Image& im) {
    ColourFrame f;f.image=im.handle;f.format=im.format;f.width=im.w;f.height=im.h;
    f.before=f.after=VK_IMAGE_LAYOUT_GENERAL;
    f.usage=VK_IMAGE_USAGE_SAMPLED_BIT|VK_IMAGE_USAGE_STORAGE_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    return f;
}
// (`sx`, `sy`: where in `src` the copied region begins - a guide's subrect base)
// (`w`, `h`: the extent copied, 0 = dst's - a frame inside an image made at a dynamic resolution's capacity)
void copy(VkCommandBuffer cmd,const ColourFrame& src,const Image& dst,uint32_t sx=0,uint32_t sy=0,uint32_t w=0,uint32_t h=0) {
    barrier(cmd,src.image,src.before,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    barrier(cmd,dst.handle,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy c{};c.srcSubresource=c.dstSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};c.extent={w?w:dst.w,h?h:dst.h,1};
    c.srcOffset={int32_t(sx),int32_t(sy),0};
    vkCmdCopyImage(cmd,src.image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,dst.handle,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&c);
    barrier(cmd,dst.handle,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,VK_IMAGE_LAYOUT_GENERAL);
    barrier(cmd,src.image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,src.after);
}
struct GuidePush {
    uint32_t mgrid[2],dgrid[2],mbase[2],msize[2],dbase[2],dsize[2];float scale[2];uint32_t flags;
};
struct ComposePush {
    uint32_t size[2],grid[2],mode,current_motion,bank,age,valid,previous;float blend,stay_margin;uint32_t protection,inverted;
    uint32_t side;float merge_k;float stay_fixed;uint32_t rebuild_flags;
};
struct ContextPush {uint32_t size[2],mode,which,inverted;};
struct DisplayPush {uint32_t size[2],mbase[2],mgrid[2];float mscale[2];uint32_t dbase[2],dgrid[2],flags,pad[3];};
static_assert(sizeof(GuidePush)==60 && sizeof(ComposePush)==72 && sizeof(DisplayPush)==64 && sizeof(ContextPush)==20);
void dispatch(VkCommandBuffer cmd,const nrvk::Kernel& k,const void* push,uint32_t bytes,uint32_t w,uint32_t h,VkDescriptorSet set={},
              bool groups=false) {
    vkCmdBindPipeline(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,k.pipeline);
    const auto s=set?set:k.set;
    vkCmdBindDescriptorSets(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,k.layout,0,1,&s,0,nullptr);
    if(bytes)vkCmdPushConstants(cmd,k.layout,VK_SHADER_STAGE_COMPUTE_BIT,0,bytes,push);
    if(groups)vkCmdDispatch(cmd,w,h,1);else vkCmdDispatch(cmd,(w+15)/16,(h+15)/16,1);memory(cmd);
}

}

namespace {
// A raw image copy preserves stored display codes, including from a non-mutable sRGB image.
VkFormat code_format(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8G8B8A8_SRGB:
    case VK_FORMAT_A8B8G8R8_SRGB_PACK32:
    case VK_FORMAT_A8B8G8R8_UNORM_PACK32: return VK_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
    default: return f;
    }
}
const char* kernel_suffix(VkFormat f) {
    switch (f) {
    case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return "10.spv";
    case VK_FORMAT_R16G16B16A16_UNORM: return "16u.spv";
    case VK_FORMAT_R16G16B16A16_SFLOAT: return "16f.spv";
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32: return "11f.spv";
    default: return ".spv";
    }
}
}
namespace {
// The formats the stage's programs work in directly (bidirectional: the only ones - a Present's swap chain formats).
bool code_set(VkFormat f) {
    return f == VK_FORMAT_R8G8B8A8_UNORM || f == VK_FORMAT_B8G8R8A8_UNORM || f == VK_FORMAT_A2B10G10R10_UNORM_PACK32 ||
           f == VK_FORMAT_A2R10G10B10_UNORM_PACK32 || f == VK_FORMAT_R16G16B16A16_UNORM ||
           f == VK_FORMAT_R16G16B16A16_SFLOAT || f == VK_FORMAT_B10G11R11_UFLOAT_PACK32;
}
// Signed formats: their codes kept with their sign (RGBA16F working copy).
bool snorm(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R16G16B16A16_SNORM: case VK_FORMAT_R16G16B16_SNORM: case VK_FORMAT_R8G8B8A8_SNORM: case VK_FORMAT_B8G8R8A8_SNORM:
    case VK_FORMAT_A8B8G8R8_SNORM_PACK32: case VK_FORMAT_R8G8B8_SNORM: case VK_FORMAT_B8G8R8_SNORM:
    case VK_FORMAT_A2R10G10B10_SNORM_PACK32: case VK_FORMAT_A2B10G10R10_SNORM_PACK32: return true;
    default: return false;
    }
}
// Unidirectional also takes the colour formats the NR runtime converts by blits (nr_runtime.cpp's list): their values on a
// working copy the programs take, converted in and out by the formats' own definitions.
bool converted(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R32G32B32A32_SFLOAT: case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32:
    case VK_FORMAT_R32G32B32_SFLOAT: case VK_FORMAT_R16G16B16_SFLOAT: case VK_FORMAT_R16G16B16_UNORM:
    case VK_FORMAT_R8G8B8_UNORM: case VK_FORMAT_B8G8R8_UNORM:
    case VK_FORMAT_R5G6B5_UNORM_PACK16: case VK_FORMAT_B5G6R5_UNORM_PACK16: case VK_FORMAT_R5G5B5A1_UNORM_PACK16:
    case VK_FORMAT_B5G5R5A1_UNORM_PACK16: case VK_FORMAT_A1R5G5B5_UNORM_PACK16:
    case VK_FORMAT_R4G4B4A4_UNORM_PACK16: case VK_FORMAT_B4G4R4A4_UNORM_PACK16: return true;
    default: return snorm(f);
    }
}
// The working copy's format: linear HDR (scrgb) PQ codes in RGBA16F; the programs' own formats as they are; another: its
// codes in RGBA16F (float, signed) or RGBA16 UNORM (unsigned normalized).
VkFormat working_format(VkFormat f, bool scrgb) {
    if (scrgb) return VK_FORMAT_R16G16B16A16_SFLOAT;
    if (code_set(f)) return f;
    return Stage::float_colour(f) || snorm(f) ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R16G16B16A16_UNORM;
}
}
bool Stage::float_colour(VkFormat f) {
    return f == VK_FORMAT_R16G16B16A16_SFLOAT || f == VK_FORMAT_R32G32B32A32_SFLOAT || f == VK_FORMAT_B10G11R11_UFLOAT_PACK32 ||
           f == VK_FORMAT_E5B9G9R9_UFLOAT_PACK32 || f == VK_FORMAT_R16G16B16_SFLOAT || f == VK_FORMAT_R32G32B32_SFLOAT;
}
bool Stage::supports(VkFormat colour, VkFormat output) {
    const VkFormat f = code_format(colour);
    return f == code_format(output) && (code_set(f) || converted(f));
}

struct Stage::Impl {
    nrvk::Context ctx;
    Config cfg;
    nr::frame_pair::Sources pair_sources;
    uint64_t serial=0;
    renodx::StageFrame pending_input{};
    Image native_input, native_answer;
    // native_on: the network on images of the frame's own format, the rules on a working copy (scrgb, or a format the
    // programs do not take: unidirectional); wide_in: a float copy for the encode where the frame's format cannot be sampled
    bool native_on=false;Image wide_in;
    nrvk::Kernel encode, decode;
    Image current,anchor[2],edit[2],rendered,shown,motion[3],composed,depth,anchor_depth[2],exposure,anchor_exposure[2];
    // display.comp: the filtered edit's history (two banks, RGBA16F), the filtered frame
    Image display_history[2],display_out,output_copy;
    nrvk::Kernel guides,compose;
    // the two-sided rebuild: the rebuilt frame's depth kept for the next recording, the side (edit, trust: side 1's, then
    // both merged by side 2's mode 2) and side 1's match term, the rebuilt answer in the frame's format, the picture output
    // one recording later; compose_b = compose with the kept depth bound as this frame's
    Image pend_depth,side,side_match,rebuilt8,bidi_held;nrvk::Kernel compose_b;
    // ... and the outline context classes (context.comp) of the kept depth and of the anchors' depths (Config::context);
    // context_tile: the nearest depth per 16 x 16 texels of the depth being classified
    Image context[3],context_tile;nrvk::Kernel context_kernel;
    // ... and the kept frame's depth at every pixel (compose's mode 7) and the nearer surface near each of its pixels (mode
    // 6), read by both sides' mode 2 and the fill
    Image depth_full,pick;
    bool bidi_pending=false,bidi_held_valid=false;uint32_t pend_slot=0,pend_age=1;
    VkSampler linear{};   // compose.comp's filtered reads (anchors, edits, the anchors' depths): linear, clamp to the edge
    // display kernel (its images bound per frame: filter); speed kernels: [motion bank]
    nrvk::Kernel display;
    bool display_valid=false;uint32_t display_bank=0,display_prev=0;   // display_prev: the frame before's input (filter)
    nr::gpu::Uses uses;
    struct Borrow {
        VkDescriptorPool pool{};std::vector<VkImageView> views;nr::gpu::Uses uses;
        std::vector<Image> images;   // (retired images: game_motion of an earlier rect)
    };
    std::vector<Borrow> borrowed;
    // Config::delay: the second parts (secondary recordings of the stage's own, run inside the next frame's recording),
    // the one waiting for it, the shown picture it leaves (frame format) for that recording's output
    VkCommandPool tail_pool{};
    VkCommandPool compute_tail_pool{};
    uint32_t compute_family=UINT32_MAX;   // the device's compute-only family (vkd3d-proton's COMPUTE queues), else the host's
    bool family_said=false;
    // The family the recording in progress belongs to: 1 on a compute-only command list (the session's flag), else 0
    uint8_t recording_pool() {
        if(!nrvk::compute_only_recording())return 0;
        if(compute_family==UINT32_MAX) {
            uint32_t n=0;vkGetPhysicalDeviceQueueFamilyProperties(ctx.physical,&n,nullptr);
            std::vector<VkQueueFamilyProperties> f(n);vkGetPhysicalDeviceQueueFamilyProperties(ctx.physical,&n,f.data());
            compute_family=ctx.family;
            for(uint32_t i=0;i<n;++i) if((f[i].queueFlags&VK_QUEUE_COMPUTE_BIT) && !(f[i].queueFlags&VK_QUEUE_GRAPHICS_BIT)) {compute_family=i;break;}
        }
        return compute_family==ctx.family?0:1;
    }
    // A second part's recording has a ticket of its own: everything touched while the frame was recorded (this stage's
    // borrowed sets, the network's runtime and stage) is touched with it, and it is attached to both recordings - the
    // frame's and the next one that runs it - so nothing it uses is reused or freed before it has run.
    // picture: it leaves one in `held`; pool: the queue family it is recorded for (0 the host's, 1 the compute family - a
    // secondary runs only in a primary of its own family: on a COMPUTE list, as DLSS-G's evaluate through Streamline has it,
    // a graphics-family secondary is invalid - RADV's graphics-ring packets on the compute ring hung the GPU)
    // from_bidi: its picture is `bidi_held` itself (nothing after it in the part writes that image), not `held`
    struct Tail {VkCommandBuffer cb{};nr::gpu::Ticket recording;bool ran=true;bool picture=true;uint8_t pool=0;bool from_bidi=false;};
    std::vector<Tail> tails;
    int waiting=-1;
    Image held;bool held_valid=false, advanced=false, held_bidi=false;   // held_bidi: the picture to show is in bidi_held
    VkCommandBuffer own_list{};   // (Config::submit_now) advance_now's list while it records
    // ... and the game's motion vectors of the frame, copied whole (its format, made at the first frame): the network
    // and the stage after it read them in the second part, after the game has rendered the next frame into its own
    // texture
    Image game_motion;
    // ... and the split balanced on the GPU's own times (timing only: the pictures do not depend on where the network
    // is split): every recording timed (start / after the frame before's second part / end) and the frame's GPU decision
    // word kept; in a clean alternation (a frame rebuilt, a computed one, a rebuilt one) the slot with the computed
    // frame's first part is compared with the next slot (its second part), and the share moves toward even.
    static constexpr uint32_t kTimed=16;
    VkQueryPool balance_pool{};double tick_ns=1;
    struct Timed {uint64_t serial=~0ull;char kind=0;};   // 'C' computed, 'D' GPU-decided, 'R' rebuilt (no decision)
    std::array<Timed,kTimed> timed{};
    float share=0.5f;std::vector<float> balance_errors;uint32_t balance_moves=0;
    uint64_t cpu_frames=0,cpu_computed=0;   // fast_speed 0 (no GPU decision): the frames and those with NR, counted here
    VkCommandBuffer splitting{};   // inside Complete: where the network's second part goes
    // Config::pieces: this run's parts 2.. (the host's recordings, in order), where they begin (fractions of the steps), and
    // the last one once the network went in parts (the stage goes on in it)
    std::vector<VkCommandBuffer> pieces_cb;std::vector<float> pieces_cut;bool pieces_now=false;VkCommandBuffer pieces_last{};
    // the parts of a network run whole now (none: false - whole in the recording handed)
    bool begin_pieces() {
        pieces_cb.clear();pieces_cut.clear();pieces_now=false;
        if(!cfg.pieces || !cfg.next_piece)return false;
        const uint32_t n=std::min(cfg.pieces(),Stage::kMaxPieces);
        for(uint32_t k=1;k<n;++k){const VkCommandBuffer c=cfg.next_piece();if(!c)break;pieces_cb.push_back(c);}
        if(pieces_cb.empty())return false;
        const uint32_t m=uint32_t(pieces_cb.size())+1u;
        for(uint32_t k=1;k<m;++k)pieces_cut.push_back(float(k)/float(m));
        pieces_now=true;return true;
    }
    uint32_t phase=0;
    bool initialized=false,valid=false,previous=false,reset_requested=false,abandoned=false;
    uint32_t latest=0,age=0,guide_count=0,protection=0,inverted=0,current_gap=1;
    Result result{};
    // ---- unidirectional (Config::bidi false): no picture delay ----------------------------------------------------
    // Frame d shows its own colour plus the edit of the newest finished answer (uni.comp); the network of every N-th
    // frame is split into N parts - the first in that frame's recording, the others in second parts run at the start of
    // the N - 1 recordings after it (`uwait`, in order); the last part stores the answer's edit in its bank (3 banks:
    // the newest finished answer, the one before it, the one being computed).
    struct UniPush {
        uint32_t size[2],mgrid[2],dgrid[2],mode,inverted,a,b,c,d,flags,age_new,age_old,levels,g0[2],g1[2],s0,s1;
    };
    struct UniWait {size_t tail;int completes;};
    // uni.comp's groups: field, context, edit, carry, fill, shown, quantiles, screen layer, joint fill
    bool uni=false;uint32_t uN=2;nrvk::Kernel ukern[10];
    // (unsplit's display, Config::uni_filter) the shown edit's history (ping-pong: uhist_cur this frame's), the final picture
    Image uhist[2],ushown2;bool uhist_valid=false;uint32_t uhist_cur=0,uhist_w=0,uhist_h=0,ulast_age=0;
    // (a dynamic resolution) the images' capacity, this frame's / the frame before's / each bank's (its answer's frame) size,
    // this frame's top push-pull level (ulevels: the most made)
    uint32_t ucapw=0,ucaph=0,ucw=0,uch=0,upw=0,uph=0,ubw[3]{},ubh[3]{},ulv=7;
    // a frame-sized image as a frame of this frame's size (its own extent named: never sampled in place as a whole)
    ColourFrame lframe(const Image& im) const {ColourFrame f=frame(im);f.width=ucw;f.height=uch;f.image_width=im.w;f.image_height=im.h;return f;}
    Image uanchor[3],uedit[3],uadepth[3],uctx[3],uexpo[3],uctxnow,ufield[6],unetuv,ucarry,uaux,uthr,ulev[7],unative[3],unout;
    // the fields' chained validity (a slot each), the frame before's depth, this frame's splat (uni.comp modes 8 / 9) and
    // vectors; the screen layer (modes 10 / 11 / 12: the frame before's colour, the running value, the gradient, the rows'
    // maxima, this frame's 5 x 5 / 13 x 13) and each anchor's; the joint fill (mode 14)
    Image ufieldv[6],udprev,usplat,umv,uprev,uraw,ugrad,utmp,uscreen,uscr[3],ujfill;
    Image ulow;   // the structural low-pass (mode 10): rows [0, H) the frame's, [(1 + b) H, (2 + b) H) answer b's - the carry reads it
    bool uscreen_fresh=true;   // no frame before to compare with (the first frame, a restart)
    uint32_t ulevels=7;
    uint64_t uframe=0;int64_t ubank_frame[3]{-1,-1,-1},ulast_net=-1;bool ubank_ready[3]{};uint32_t uslot[3]{};
    std::vector<UniWait> uwait;
    std::vector<VkCommandBuffer> urest;   // inside Complete: the recordings of parts 3 .. N (Stage::Split::rest)
    // The parts balanced on the GPU's times: where parts 2 .. N begin (fractions of the network's steps, Split::cuts); each
    // frame's stage work timed (its slot of balance_pool: start at the first command of advance / record, end at record's
    // last), per cycle (the network frame and the N - 1 after it) and position; a stream's restart drops what was open.
    std::vector<float> ucuts;std::vector<std::vector<float>> uerr;
    struct UTimed {uint64_t serial=~0ull,frame=0;uint32_t gen=0;};
    std::array<UTimed,kTimed> utimed{};uint32_t ugen=0;bool ustamped=false;
    std::map<uint64_t,std::vector<double>> ucycle;std::vector<double> ulast;
    void ustart(VkCommandBuffer cmd) {
        if(ustamped)return;
        const uint32_t q=uint32_t(serial%kTimed)*4;
        vkCmdResetQueryPool(cmd,balance_pool,q,2);stamp(cmd,q);
        utimed[serial%kTimed]={serial,uframe,ugen};ustamped=true;
    }
    void uni_balance() {
        for(auto& t:utimed) {
            if(t.serial==~0ull||t.serial+2>serial)continue;
            uint64_t q[4]{};
            if(vkGetQueryPoolResults(ctx.device,balance_pool,uint32_t(t.serial%kTimed)*4,2,sizeof q,q,16,
                                     VK_QUERY_RESULT_64_BIT|VK_QUERY_RESULT_WITH_AVAILABILITY_BIT)!=VK_SUCCESS||!q[1]||!q[3]) {
                if(t.serial+kTimed/2<serial)t.serial=~0ull;   // (never read back: let go)
                continue;
            }
            if(t.gen==ugen&&q[2]>q[0]&&t.frame>=uN) {   // (the first cycle after a restart: its network ran whole)
                auto& c=ucycle[t.frame/uN];if(c.empty())c.assign(uN,-1.0);
                c[t.frame%uN]=double(q[2]-q[0])*tick_ns/1e6;
            }
            t.serial=~0ull;
        }
        for(auto it=ucycle.begin();it!=ucycle.end();) {
            const auto& c=it->second;
            if(std::any_of(c.begin(),c.end(),[](double v){return v<0;})) {
                if(it->first+4<uframe/uN)it=ucycle.erase(it);else ++it;
                continue;
            }
            for(uint32_t k=0;k+1<uN;++k)uerr[k].push_back(float((c[k]-c[k+1])/std::max(c[k]+c[k+1],1e-9)));
            ulast=c;it=ucycle.erase(it);
        }
        if(uerr.empty()||uerr[0].size()<5)return;
        std::vector<float> nc=ucuts;
        for(uint32_t k=0;k+1<uN;++k) {   // a heavier frame before the cut: the cut earlier (its part shorter)
            auto& e=uerr[k];std::sort(e.begin(),e.end());const float m=e[e.size()/2];e.clear();
            const float lo=k?ucuts[k-1]:0.f,hi=k+2<uN?ucuts[k+1]:1.f;
            nc[k]=ucuts[k]-0.5f*m*(hi-lo);
        }
        for(uint32_t k=0;k+1<uN;++k) {   // ordered, each part at least 2 % of the steps
            const float lo=(k?nc[k-1]:0.f)+0.02f,hi=1.f-0.02f*float(uN-1-k);
            nc[k]=std::clamp(nc[k],lo,hi);
        }
        ucuts=nc;++balance_moves;
        static const bool trace=std::getenv("NR_DEBUG_REUSE_TIMING")!=nullptr;
        if(trace){std::string s,t;for(float x:ucuts)s+=" "+std::to_string(x);for(double x:ulast)t+=" "+std::to_string(x);
                  nr::logf("[nr] frame reuse (unidirectional) cuts:%s; a cycle's frames (ms):%s",s.c_str(),t.c_str());}
    }
    static void level_size(uint32_t w,uint32_t h,uint32_t l,uint32_t* o) {for(uint32_t k=0;k<l;++k){w=(w+1)/2;h=(h+1)/2;}o[0]=w;o[1]=h;}
    void construct_uni(const HostDevice& host,const Config& c,const std::string& shaders) {
        if(c.period<2||c.period>8||c.compute!=1||!c.delay||c.fast_speed!=0||c.pair_kernel||c.batch_only)
            throw std::invalid_argument("unidirectional frame reuse: one network frame in 2..8, split over its period");
        if(!supports(c.frame_format,c.frame_format)) throw std::invalid_argument("frame reuse unsupported frame (format "+std::to_string(int(c.frame_format))+")");
        if(!c.guides.motion_width || !c.guides.motion_height || !c.guides.depth_width || !c.guides.depth_height)
            throw std::invalid_argument("frame reuse needs the game's motion vectors and depth");
        uni=true;uN=c.period;
        ucuts.resize(uN-1);uerr.assign(uN-1,{});for(uint32_t k=0;k+1<uN;++k)ucuts[k]=float(k+1)/float(uN);
        runtime_dispatch::Scope physical_scope(host.instance,host.physical_dispatch);
        std::string why;
        // (Windows: the context is told the GPU's architecture first, as the network's runtime does)
        if(!ctx.set_arch(host.arch,&why))throw std::runtime_error("frame reuse: "+why);
        if(!ctx.adopt(host.instance,host.physical,host.device,host.queue,host.queue_family,host.pipeline_robustness,&why))
            throw std::runtime_error("frame reuse could not adopt the host device ("+why+")");
        auto make=[&](Image& im,VkFormat fmt,uint32_t w,uint32_t h) {
            im=ctx.image(std::max(w,1u),std::max(h,1u),fmt,true,false);im.layout=VK_IMAGE_LAYOUT_GENERAL;
        };
        auto storage=[](Image& x){Image r=x;r.sampler={};return r;};
        try {
            // nat: the frame's own format (the network's); fmt: the working copy's (the rules')
            const VkFormat nat=code_format(c.frame_format),fmt=working_format(nat,c.scrgb);
            native_on=c.scrgb||fmt!=nat;
            // (made at the capacity: a dynamic resolution's frames recorded inside it)
            const uint32_t W=std::max(c.cap_width,c.width),H=std::max(c.cap_height,c.height),mw=c.guides.motion_width,mh=c.guides.motion_height,
                           dw=c.guides.depth_width,dh=c.guides.depth_height;
            ucapw=W;ucaph=H;ucw=upw=c.width;uch=uph=c.height;for(uint32_t b=0;b<3;++b){ubw[b]=c.width;ubh[b]=c.height;}
            make(current,fmt,W,H);make(rendered,fmt,W,H);
            make(shown,fmt==VK_FORMAT_R16G16B16A16_UNORM?fmt:VK_FORMAT_R16G16B16A16_SFLOAT,W,H);
            for(auto& m:motion)make(m,VK_FORMAT_R32G32_SFLOAT,mw,mh);
            make(depth,VK_FORMAT_R32_SFLOAT,dw,dh);make(exposure,VK_FORMAT_R32_SFLOAT,1,1);
            for(uint32_t b=0;b<3;++b) {
                make(uanchor[b],fmt,W,H);make(uedit[b],VK_FORMAT_R16G16B16A16_SFLOAT,W,H);
                make(uadepth[b],VK_FORMAT_R32_SFLOAT,dw,dh);make(uctx[b],VK_FORMAT_R8_UNORM,dw,dh);
                make(uexpo[b],VK_FORMAT_R32_SFLOAT,1,1);
            }
            make(uctxnow,VK_FORMAT_R8_UNORM,dw,dh);
            for(auto& f:ufield)make(f,VK_FORMAT_R32G32_SFLOAT,mw,mh);
            make(unetuv,VK_FORMAT_R32G32_SFLOAT,mw,mh);
            make(ucarry,VK_FORMAT_R16G16B16A16_SFLOAT,W,H);make(uaux,VK_FORMAT_R16G16_SFLOAT,W,H);
            make(uthr,VK_FORMAT_R32_SFLOAT,16,1);   // (0..11 the fill's limits)
            for(auto& v:ufieldv)make(v,VK_FORMAT_R8_UNORM,mw,mh);
            make(udprev,VK_FORMAT_R32_SFLOAT,dw,dh);make(usplat,VK_FORMAT_R32_UINT,mw,mh);make(umv,VK_FORMAT_R32G32_SFLOAT,mw,mh);
            make(uprev,fmt,W,H);make(uraw,VK_FORMAT_R16G16_SFLOAT,W,H);make(ugrad,VK_FORMAT_R16_SFLOAT,W,H);
            make(utmp,VK_FORMAT_R16G16_SFLOAT,W,H);make(uscreen,VK_FORMAT_R8G8_UNORM,W,H);
            for(auto& x:uscr)make(x,VK_FORMAT_R8G8_UNORM,W,H);
            make(ulow,VK_FORMAT_R8G8B8A8_UNORM,W,4u*H);
            make(ujfill,VK_FORMAT_R16G16B16A16_SFLOAT,W,H);
            if(c.uni_filter) {   // (unsplit's display)
                for(auto& x:uhist)make(x,VK_FORMAT_R16G16B16A16_SFLOAT,W,H);
                make(ushown2,fmt==VK_FORMAT_R16G16B16A16_UNORM?fmt:VK_FORMAT_R16G16B16A16_SFLOAT,W,H);
            }
            ulevels=W>2000?8u:7u;ulv=c.width>2000?8u:7u;
            for(uint32_t l=2;l<=8;++l) {
                uint32_t s[2];level_size(W,H,l,s);
                if(l<=ulevels)make(ulev[l-2],VK_FORMAT_R16G16B16A16_SFLOAT,s[0],s[1]*12u);
                else make(ulev[l-2],VK_FORMAT_R16G16B16A16_SFLOAT,1,1);
            }
            if(native_on) {   // the frame's own format, usable as that format allows (sampled / storage), always copied / blitted
                VkFormatProperties fp{};vkGetPhysicalDeviceFormatProperties(ctx.physical,nat,&fp);
                const VkFormatFeatureFlags ff=fp.optimalTilingFeatures;
                const bool sa=(ff&VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)!=0,st=(ff&VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)!=0;
                if(fmt!=nat && (!(ff&VK_FORMAT_FEATURE_BLIT_SRC_BIT)||!(ff&VK_FORMAT_FEATURE_BLIT_DST_BIT)))
                    throw std::invalid_argument("frame reuse: this GPU cannot convert the frame's format "+std::to_string(int(nat))+" (no blit)");
                auto native=[&](Image& im){im=ctx.image(W,H,nat,sa,false,st);im.layout=VK_IMAGE_LAYOUT_GENERAL;};
                native(native_input);native(native_answer);
                for(auto& x:unative)native(x);   // (a bank's native input lives until its network's last part)
                if(c.scrgb)make(unout,fmt,W,H);
                if(c.scrgb && !sa)make(wide_in,VK_FORMAT_R32G32B32A32_SFLOAT,W,H);   // (the encode samples its source)
            }
            if(c.scrgb) {
                Image dst=storage(current);
                encode.create(ctx,shaders+"/scrgb_encode.spv",{},8,{wide_in.handle?&wide_in:&native_input,&dst});
                decode.create(ctx,shaders+"/scrgb_decode.spv",{},8,{&current,&dst});
            }
            {
                Image gm=storage(motion[0]),gd=storage(depth),ge=storage(exposure);
                guides.create(ctx,shaders+"/guides.spv",{},sizeof(GuidePush),{&motion[0],&depth,&exposure,&gm,&gd,&ge});
            }
            {
                VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};si.magFilter=si.minFilter=VK_FILTER_LINEAR;
                si.mipmapMode=VK_SAMPLER_MIPMAP_MODE_NEAREST;
                si.addressModeU=si.addressModeV=si.addressModeW=VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                check(vkCreateSampler(ctx.device,&si,nullptr,&linear));
            }
            auto filtered=[&](Image& x){Image r=x;r.sampler=linear;return r;};
            Image a0=filtered(uanchor[0]),a1=filtered(uanchor[1]),a2=filtered(uanchor[2]),
                  e0=filtered(uedit[0]),e1=filtered(uedit[1]),e2=filtered(uedit[2]),
                  ew0=storage(uedit[0]),ew1=storage(uedit[1]),ew2=storage(uedit[2]),
                  cn=storage(uctxnow),c0=storage(uctx[0]),c1=storage(uctx[1]),c2=storage(uctx[2]),
                  f0=storage(ufield[0]),f1=storage(ufield[1]),f2=storage(ufield[2]),f3=storage(ufield[3]),f4=storage(ufield[4]),
                  f5=storage(ufield[5]),nuv=storage(unetuv),car=storage(ucarry),aux=storage(uaux),th=storage(uthr),
                  l2=storage(ulev[0]),l3=storage(ulev[1]),l4=storage(ulev[2]),l5=storage(ulev[3]),l6=storage(ulev[4]),
                  l7=storage(ulev[5]),l8=storage(ulev[6]),out=storage(shown),cur=filtered(current),
                  v0=storage(ufieldv[0]),v1=storage(ufieldv[1]),v2=storage(ufieldv[2]),v3=storage(ufieldv[3]),v4=storage(ufieldv[4]),
                  v5=storage(ufieldv[5]),spl=storage(usplat),mvs=storage(umv),raw=storage(uraw),grw=storage(ugrad),tmp=storage(utmp),
                  scw=storage(uscreen),sa0=filtered(uscr[0]),sa1=filtered(uscr[1]),sa2=filtered(uscr[2]),grs=filtered(ugrad),
                  jf=storage(ujfill),low=storage(ulow),uh0=storage(uhist[0]),uh1=storage(uhist[1]),fin=storage(ushown2);
            static const char* const group[10]={"/uni_field.spv","/uni_context.spv","/uni_edit.spv","/uni_carry.spv","/uni_fill.spv","/uni_shown.spv",
                                               "/uni_quant.spv","/uni_screen.spv","/uni_join.spv","/uni_display.spv"};
            const bool u16=fmt==VK_FORMAT_R16G16B16A16_UNORM;
            for(uint32_t g=0;g<(c.uni_filter?10u:9u);++g)ukern[g].create(ctx,shaders+(g==5&&u16?"/uni_shown16u.spv":g==9&&u16?"/uni_display16u.spv":group[g]),{},sizeof(UniPush),
                {&cur,&a0,&a1,&a2,&e0,&e1,&e2,&ew0,&ew1,&ew2,&rendered,&motion[0],&depth,&uadepth[0],&uadepth[1],&uadepth[2],
                 &cn,&c0,&c1,&c2,&f0,&f1,&f2,&f3,&f4,&f5,&nuv,&car,&aux,&th,&l2,&l3,&l4,&l5,&l6,&l7,&l8,&out,
                 &udprev,&spl,&mvs,&v0,&v1,&v2,&v3,&v4,&v5,&uprev,&raw,&grw,&tmp,&scw,&uscreen,&sa0,&sa1,&sa2,&grs,&ucarry,&uaux,&jf,
                 &low,&uh0,&uh1,&fin});
            VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};qi.queryType=VK_QUERY_TYPE_TIMESTAMP;qi.queryCount=kTimed*4;
            check(vkCreateQueryPool(ctx.device,&qi,nullptr,&balance_pool));
            VkPhysicalDeviceProperties pp{};vkGetPhysicalDeviceProperties(ctx.physical,&pp);tick_ns=pp.limits.timestampPeriod;
            VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
            pi.flags=VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;pi.queueFamilyIndex=host.queue_family;
            check(vkCreateCommandPool(ctx.device,&pi,nullptr,&tail_pool));
        } catch(...) {destroy();throw;}
    }
    UniPush upush(uint32_t mode) const {
        UniPush p{};p.size[0]=ucw;p.size[1]=uch;p.mgrid[0]=motion[0].w;p.mgrid[1]=motion[0].h;
        p.dgrid[0]=depth.w;p.dgrid[1]=depth.h;p.mode=mode;p.inverted=inverted;p.levels=ulv;
        const auto pk=[&](uint32_t w,uint32_t h){return w==ucw&&h==uch?0u:w|(h<<16);};   // (0: this frame's size)
        p.g0[0]=pk(upw,uph);p.g0[1]=pk(ucapw,ucaph);p.g1[0]=pk(ubw[0],ubh[0]);p.g1[1]=pk(ubw[1],ubh[1]);p.s0=pk(ubw[2],ubh[2]);
        return p;
    }
    // (`after`: the barrier after it; without, the next dispatch may run beside it - the one-workgroup quantiles beside the
    // field and context steps)
    void udispatch(VkCommandBuffer cmd,const UniPush& p,uint32_t w,uint32_t h,bool groups=false,bool after=true) {
        const uint32_t g=p.mode<=3u?p.mode:p.mode==13u?5u:p.mode==15u?9u:p.mode==4u?6u:p.mode==8u||p.mode==9u?0u:
                         p.mode>=10u&&p.mode<=12u?7u:p.mode==14u?8u:4u;
        if(after){dispatch(cmd,ukern[g],&p,sizeof p,w,h,{},groups);return;}
        vkCmdBindPipeline(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,ukern[g].pipeline);
        vkCmdBindDescriptorSets(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,ukern[g].layout,0,1,&ukern[g].set,0,nullptr);
        vkCmdPushConstants(cmd,ukern[g].layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof p,&p);
        if(groups)vkCmdDispatch(cmd,w,h,1);else vkCmdDispatch(cmd,(w+15)/16,(h+15)/16,1);
    }
    void uni_restart() {
        ++ugen;ucycle.clear();uscreen_fresh=true;uhist_valid=false;
        for(auto& f:ubank_frame)f=-1;for(auto& r:ubank_ready)r=false;for(auto& s:uslot)s=0;uframe=0;ulast_net=-1;
    }
    // A part recorded on an earlier frame, run in `cmd` - with Config::submit_now only in advance_now's own list (false: it
    // cannot run here; the caller lets it go)
    bool execute(VkCommandBuffer cmd,VkCommandBuffer tail) {
        if(cfg.submit_now && cmd!=own_list)return false;
        memory(cmd);vkCmdExecuteCommands(cmd,1,&tail);memory(cmd);
        return true;
    }
    void say_unrun() {
        nr::logf("[nr] frame reuse: a part of a network run waiting from the frame before could not run in this command list "
                 "(the ReShade route's Vulkan path runs it only first, in a list of its own): started afresh");
    }
    // the first waiting part, run in `cmd` (keep: its answer counts)
    void uni_run(VkCommandBuffer cmd,bool keep) {
        if(uwait.empty())return;
        const UniWait w=uwait.front();uwait.erase(uwait.begin());
        Tail& t=tails[w.tail];
        if(t.pool!=recording_pool()) {   // recorded for another queue family: nothing of the stream runs here - afresh
            t.recording->seal();t.ran=true;
            for(auto& x:uwait){tails[x.tail].recording->seal();tails[x.tail].ran=true;}
            nr::gpu::split_runs_abandoned.fetch_add(1,std::memory_order_acq_rel);   // (the run those parts began)
            uwait.clear();uni_restart();reset_requested=true;
            nr::logf("[nr] frame reuse: its parts were recorded for another queue family than this command list's "
                     "(NR moved between a graphics and a compute list): started afresh");
            return;
        }
        attach(nr::gpu::current(),t.recording);t.recording->seal();
        if(!execute(cmd,t.cb)) {   // (it did not run: the parts after it cannot either - afresh)
            t.ran=true;
            for(auto& x:uwait){tails[x.tail].recording->seal();tails[x.tail].ran=true;}
            nr::gpu::split_runs_abandoned.fetch_add(1,std::memory_order_acq_rel);
            uwait.clear();uni_restart();reset_requested=true;say_unrun();
            return;
        }
        t.ran=true;uses.touch();
        if(keep && w.completes>=0)ubank_ready[w.completes]=true;
    }
    void uni_flush(VkCommandBuffer cmd) {while(!uwait.empty())uni_run(cmd,false);uni_restart();}
    // the newest finished answer's bank (none: -1)
    int uni_newest() const {
        int bn=-1;
        for(int b=0;b<3;++b) if(ubank_ready[b] && ubank_frame[b]>=0 && (bn<0||ubank_frame[b]>ubank_frame[bn]))bn=b;
        return bn;
    }
    // the frame's picture from the newest finished answer (none: false); the fields, this frame's context and the
    // quantiles are made before
    bool uni_rebuild(VkCommandBuffer cmd,bool context_on) {
        const int bn=uni_newest();int bo=-1;
        if(bn<0)return false;
        for(int b=0;b<3;++b) if(ubank_ready[b] && ubank_frame[b]==ubank_frame[bn]-int64_t(uN))bo=b;
        const uint32_t W=ucw,H=uch;
        auto p=upush(3);p.a=uint32_t(bn);p.b=uint32_t(bn)*2u+uslot[bn];
        p.age_new=uint32_t(int64_t(uframe)-ubank_frame[bn]);
        ulast_age=p.age_new;   // (unsplit's display: the newest answer's age this frame)
        if(bo>=0){p.c=uint32_t(bo);p.d=uint32_t(bo)*2u+uslot[bo];p.age_old=uint32_t(int64_t(uframe)-ubank_frame[bo]);p.flags|=1u;}
        if(context_on)p.flags|=2u;
        udispatch(cmd,p,W,H);   // the carry; in the same pass level 2 of the fill's push-pull
        for(uint32_t l=2;l<ulv;++l){uint32_t s[2];level_size(W,H,l+1,s);auto q=upush(6);q.a=l;udispatch(cmd,q,s[0],s[1]);}
        for(uint32_t l=ulv;l>=2;--l){uint32_t s[2];level_size(W,H,l,s);auto q=upush(7);q.a=l;udispatch(cmd,q,s[0],s[1]);}
        {auto q=upush(14);udispatch(cmd,q,W,H);}   // the joint fill
        // (an extended-range copy - scrgb - or any float frame: not clamped, the values outside [0, 1] it came with kept)
        {auto q=upush(13);if(cfg.scrgb||Stage::float_colour(cfg.frame_format))q.flags|=1u;udispatch(cmd,q,W,H);}
        return true;
    }
    // the network of frame f (input bank nb): split into the N parts (the first in `head`, the others waiting for the
    // next N - 1 recordings; the last stores the answer's edit) or, `split` false, whole in `head` (its answer ready now)
    void uni_network(VkCommandBuffer head,const renodx::StageFrame& fr,const Complete& complete,uint64_t f,uint32_t nb,bool context_on,
                     bool split,Result& result) {
        renodx::StageFrame g=fr;g.motion.before=fr.motion.after;g.depth.before=fr.depth.after;g.exposure.before=fr.exposure.after;
        const bool gapped=ulast_net>=0 && ulast_net+int64_t(uN)==int64_t(f);
        if(!gapped) {   // the network reads the game's own vectors in its later parts: the stage's copy of them
            fit_game_motion(head,fr);
            copy(head,g.motion,game_motion,fr.motion_x,fr.motion_y);
            g.motion=frame(game_motion);g.motion_x=g.motion_y=0;
            g.motion.usage=VK_IMAGE_USAGE_SAMPLED_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        }
        copy(head,frame(depth),uadepth[nb]);
        if(context_on){auto p=upush(1);p.a=1u+nb;p.b=1u+nb;udispatch(head,p,depth.w,depth.h);}
        if(fr.exposure.image)copy(head,frame(exposure),uexpo[nb]);
        ubank_frame[nb]=int64_t(f);ubank_ready[nb]=false;uslot[nb]=0;
        std::vector<size_t> parts;
        if(split)for(uint32_t k=1;k<uN;++k)parts.push_back(begin_tail());
        auto discard_parts=[&]() {
            splitting={};urest.clear();pieces_now=false;
            for(size_t p:parts) {
                Tail& t=tails[p];
                vkEndCommandBuffer(t.cb);
                t.recording->seal();
                t.ran=true;
                t.picture=false;
            }
            if(!parts.empty())nr::gpu::split_runs_abandoned.fetch_add(1,std::memory_order_acq_rel);
        };
        try {
            std::optional<nr::gpu::Scope> tail_scope;   // what the network touches lives to its last part
            if(split)tail_scope.emplace(tails[parts.back()].recording);
            uses.touch();
            auto sf=g;sf.colour=lframe(native_on?unative[nb]:uanchor[nb]);sf.output=lframe(native_on?native_answer:rendered);
            sf.reset=fr.reset;
            if(gapped){sf.motion=frame(unetuv);sf.motion_x=sf.motion_y=0;sf.motion_scale_x=sf.motion_scale_y=1;current_gap=uN;}
            else current_gap=1;
            if(fr.depth.image){sf.depth=frame(uadepth[nb]);sf.depth_x=sf.depth_y=0;}
            if(fr.exposure.image)sf.exposure=frame(uexpo[nb]);
            const bool pieced=!split && begin_pieces();   // (whole: Config::pieces - in parts submitted one after another)
            splitting=split?tails[parts[0]].cb:pieced?pieces_cb[0]:VkCommandBuffer{};urest.clear();
            for(size_t k=1;k<parts.size();++k)urest.push_back(tails[parts[k]].cb);
            result.network_calls=complete(head,sf);
            splitting={};urest.clear();pieces_now=false;
            if(pieced){memory(head);pieces_last=pieces_cb.back();}
            VkCommandBuffer last=split?tails[parts.back()].cb:pieced?pieces_last:head;
            if(result.network_calls!=frame_pair::failed_calls) {
                memory(last);
                if(native_on)to_working(last,native_answer,rendered);
                auto p=upush(2);p.a=nb;udispatch(last,p,ucw,uch);
                result.completed=true;
                if(!split)ubank_ready[nb]=true;   // (whole: shown this frame)
            }
        } catch(...) {
            discard_parts();
            reset_requested=true;
            throw;
        }
        if(result.network_calls==frame_pair::failed_calls) {
            discard_parts();
            ulast_net=int64_t(f);
            result.ok=false;result.completed=false;result.network_calls=0;reset_requested=true;
            return;
        }
        for(size_t k=0;k<parts.size();++k) {
            Tail& t=tails[parts[k]];memory(t.cb);check(vkEndCommandBuffer(t.cb));
            uwait.push_back({parts[k],k+1==parts.size()?int(nb):-1});
        }
        ulast_net=int64_t(f);
    }
    Result record_uni(VkCommandBuffer head,const renodx::StageFrame& fr,const Complete& complete) {
        if(abandoned)throw std::logic_error("retired frame reuse instance");
        if(!head || !complete || !fr.colour.width || !fr.colour.height || fr.colour.width>ucapw || fr.colour.height>ucaph ||
           fr.colour.format!=cfg.frame_format || fr.output.width!=fr.colour.width || fr.output.height!=fr.colour.height ||
           !supports(cfg.frame_format,fr.output.format))
            throw std::invalid_argument("frame reuse extent/format/callback mismatch");
        if(!fr.motion.image || !fr.fast_motion_available || fr.motion.width>cfg.guides.motion_width || fr.motion.height>cfg.guides.motion_height)
            throw std::invalid_argument("frame reuse requires the game's motion vectors within the grid it was made for");
        // (a dynamic resolution) this frame's size; the frame before's is the one `current` still holds
        upw=ucw;uph=uch;ucw=fr.colour.width;uch=fr.colour.height;ulv=std::min(ulevels,ucw>2000?8u:7u);
        if(fr.depth.image && (fr.depth.width>cfg.guides.depth_width || fr.depth.height>cfg.guides.depth_height))
            throw std::invalid_argument("frame reuse requires the game's depth within the grid it was made for");
        result={};collect();uses.touch();pieces_last={};
        const auto mark=[&](VkCommandBuffer c,uint32_t step){if(cfg.mark)cfg.mark(c,step);};
        mark(head,0);
        const bool reset=fr.reset||reset_requested;
        init(head);
        uni_balance();ustart(head);
        if(reset){uni_flush(head);reset_requested=false;}
        else if(!advanced)uni_run(head,true);
        advanced=false;
        protection=cfg.protection;inverted=fr.depth_inverted?1u:0u;
        copy(head,frame(depth),udprev);   // (the frame before's, for the fields' validity; uni.comp mode 0)
        record_guides(head,fr);
        mark(head,1);
        copy(head,frame(current),uprev,0,0,upw,uph);   // (the frame before's colour, for the screen layer; mode 10)
        const uint64_t f=uframe;const bool net=f%uN==0;const uint32_t nb=uint32_t((f/uN)%3u);
        // scrgb: the game's colour encoded where it is (no copy of it) when it can be sampled in the stage's own format; a
        // network frame copies it into its bank's native input straight
        const bool read_in_place=cfg.scrgb && !wide_in.handle && (fr.colour.usage&VK_IMAGE_USAGE_SAMPLED_BIT) &&
                                 fr.colour.format==native_input.format;
        if(read_in_place) {
            barrier(head,fr.colour.image,fr.colour.before,VK_IMAGE_LAYOUT_GENERAL);
            ColourFrame g=fr.colour;g.before=g.after=VK_IMAGE_LAYOUT_GENERAL;
            transform_frames(head,encode,g,lframe(current));
            if(net)copy(head,g,unative[nb],0,0,ucw,uch);
            barrier(head,fr.colour.image,VK_IMAGE_LAYOUT_GENERAL,fr.colour.after);
        } else copy_input(head,fr.colour,current);
        // a network frame's input into its bank now, from the stage's copy (the picture this frame shows may be stored
        // in place into the game's image below)
        if(net){copy(head,frame(current),uanchor[nb],0,0,ucw,uch);if(native_on && !read_in_place)copy(head,frame(native_input),unative[nb],0,0,ucw,uch);
                ubw[nb]=ucw;ubh[nb]=uch;}
        const bool context_on=cfg.context && fr.depth.image;
        // A network frame with no finished answer to show (the first frame, after the game's reset or a restart): its
        // network runs whole now, before the picture, and the picture shows its answer - NR never drops out (the scene
        // before is gone: nothing of it is carried). The cost of the whole network falls on that frame.
        const bool whole=net && uni_newest()<0;
        if(whole)uni_network(head,fr,complete,f,nb,context_on,false,result);
        if(pieces_last){head=pieces_last;result.last=head;pieces_last={};}   // (in parts: the rest in the last)
        const bool rebuilding=uni_newest()>=0;
        // the frame's log-nearness quantiles (one workgroup) beside the fields and this frame's context (the rebuild's)
        if(rebuilding){auto p=upush(4);udispatch(head,p,1,1,true,false);}
        {   // this frame's vectors and splat (modes 8 / 9), then the running screen layer (10 / 11 / 12; an anchor keeps its
            // frame's) - every frame
            {auto q=upush(8);udispatch(head,q,motion[0].w,motion[0].h);}
            {auto q=upush(9);udispatch(head,q,motion[0].w,motion[0].h);}
            // (the frame before at another size: its running value read through a copy - mode 10 writes in place)
            const bool resized=!uscreen_fresh && (upw!=ucw || uph!=uch);
            if(resized)copy(head,frame(uraw),utmp,0,0,upw,uph);
            {auto q=upush(10);q.flags=uscreen_fresh?0u:resized?3u:1u;q.c=net?1u+nb:0u;udispatch(head,q,ucw,uch);}
            {auto q=upush(11);udispatch(head,q,ucw,uch);}
            {auto q=upush(12);udispatch(head,q,ucw,uch);}
            uscreen_fresh=false;
            if(net)copy(head,frame(uscreen),uscr[nb],0,0,ucw,uch);
        }
        {   // the running fields: every anchor of the last three network frames, one step on to this frame (one dispatch),
            // with their chained validity
            auto p=upush(0);
            for(uint32_t b=0;b<3;++b) if(ubank_frame[b]>=0 && int64_t(f)>ubank_frame[b] && !(net && b==nb)) {
                p.c|=1u<<b;p.a|=(b*2u+uslot[b])<<(8u*b);p.b|=(b*2u+(uslot[b]^1u))<<(8u*b);
                if(int64_t(f)==ubank_frame[b]+1)p.d|=1u<<b;
                if(net && int64_t(f)==ubank_frame[b]+int64_t(uN))p.flags=b+1u;
                uslot[b]^=1u;
            }
            const bool ctx_after=rebuilding && context_on;
            if(p.c)udispatch(head,p,motion[0].w,motion[0].h,false,!ctx_after);
            if(ctx_after){auto q=upush(1);q.a=0;q.b=0;udispatch(head,q,depth.w,depth.h);}
            else if(rebuilding && !p.c)memory(head);
        }
        // single-frame (Config::uni_whole): the network of a network frame whole now - after this frame's vectors composed
        // from the answer before (its history's motion: mode 0 above) - and the picture below shows its answer
        const bool single=net && !whole && cfg.uni_whole;
        if(single){memory(head);uni_network(head,fr,complete,f,nb,context_on,false,result);}
        if(pieces_last){head=pieces_last;result.last=head;pieces_last={};}   // (in parts: the rest in the last)
        mark(head,2);
        // this frame's picture
        const bool rebuilt=uni_rebuild(head,context_on);
        // (unsplit's display, Config::uni_filter) the shown edit's temporal filter and the handover split -> ushown2
        Image* fin=&shown;
        if(rebuilt && cfg.uni_filter) {
            const bool hv=uhist_valid && uhist_w==ucw && uhist_h==uch;
            auto q=upush(15);
            q.flags=((cfg.scrgb||Stage::float_colour(cfg.frame_format))?1u:0u)|(hv?2u:0u)|((cfg.uni_filter&1u)?4u:0u)|(cfg.uni_handover_full?8u:0u)|(uhist_cur?16u:0u);
            const float hw=(cfg.uni_filter&2u)&&ulast_age<2u?cfg.uni_handover[ulast_age]:0.f;
            q.a=uint32_t(std::clamp(hw,0.f,1.f)*1000.f+.5f);
            memory(head);udispatch(head,q,ucw,uch);
            uhist_cur^=1u;uhist_valid=true;uhist_w=ucw;uhist_h=uch;fin=&ushown2;
        } else uhist_valid=false;
        const bool in_place=fr.output.image==fr.colour.image;
        const auto from=in_place?fr.colour.after:fr.output.before;
        // scrgb: the decoded picture written straight into the game's output when it is storage of the decode's format
        const bool store_in_place=cfg.scrgb && (fr.output.usage&VK_IMAGE_USAGE_STORAGE_BIT) && fr.output.format==unout.format;
        if(rebuilt && store_in_place) {
            barrier(head,fr.output.image,from,VK_IMAGE_LAYOUT_GENERAL);
            ColourFrame o=fr.output;o.before=o.after=VK_IMAGE_LAYOUT_GENERAL;
            transform_frames(head,decode,lframe(*fin),o);
            barrier(head,fr.output.image,VK_IMAGE_LAYOUT_GENERAL,fr.output.after);
        } else if(rebuilt) {
            if(cfg.scrgb)transform(head,decode,*fin,unout);
            store(head,cfg.scrgb?unout:*fin,fr.output.image,fr.output.format,from,fr.output.after);
        } else if(in_place) {if(from!=fr.output.after)barrier(head,fr.output.image,from,fr.output.after);}
        else {
            barrier(head,fr.colour.image,fr.colour.after,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            barrier(head,fr.output.image,from,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkImageCopy c{};c.srcSubresource=c.dstSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};c.extent={ucw,uch,1};
            vkCmdCopyImage(head,fr.colour.image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,fr.output.image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&c);
            barrier(head,fr.colour.image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,fr.colour.after);
            barrier(head,fr.output.image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,fr.output.after);
        }
        mark(head,4);
        // the network of this frame, in N parts (split)
        if(net && !whole && !single)uni_network(head,fr,complete,f,nb,context_on,true,result);
        mark(head,6);
        stamp(head,uint32_t(serial%kTimed)*4+1);ustamped=false;
        result.shown_late=0;result.next_late=0;
        ++cpu_frames;if(net)++cpu_computed;
        ++uframe;++serial;return result;
    }

    Impl(const HostDevice& host,const Config& c,const std::string& shaders):cfg(c) {
        if(!c.bidi){construct_uni(host,c,shaders);return;}
        if(c.compute<1 || c.compute>=c.period || c.period-c.compute>1)
            throw std::invalid_argument("frame reuse cadence: one rebuilt frame after 1..period-1 computed ones");
        if(c.delay==c.bidi_whole || !c.bidi || c.compute!=1 || c.period!=2 || c.fast_speed!=0)
            throw std::invalid_argument("frame reuse requires two-sided reconstruction (split, or whole without a delay)");
        if(!supports(c.frame_format,c.frame_format)) throw std::invalid_argument("frame reuse unsupported frame (format "+std::to_string(int(c.frame_format))+")");
        if(!c.guides.motion_width || !c.guides.motion_height || !c.guides.depth_width || !c.guides.depth_height)
            throw std::invalid_argument("frame reuse needs the game's motion vectors and depth");
        const auto grid=c.guides;
        runtime_dispatch::Scope physical_scope(host.instance,host.physical_dispatch);
        std::string why;
        // (Windows: the context is told the GPU's architecture first, as the network's runtime does)
        if(!ctx.set_arch(host.arch,&why))throw std::runtime_error("frame reuse: "+why);
        if(!ctx.adopt(host.instance,host.physical,host.device,host.queue,host.queue_family,host.pipeline_robustness,&why))
            throw std::runtime_error("frame reuse could not adopt the host device ("+why+")");
        auto make=[&](Image& im,VkFormat fmt,uint32_t w=0,uint32_t h=0) {
            im=ctx.image(w?w:c.width,h?h:c.height,fmt,true,false);im.layout=VK_IMAGE_LAYOUT_GENERAL;
        };
        try {
            const VkFormat fmt = code_format(c.frame_format);
            if (!code_set(fmt))   // (a Present's swap chain formats; the before / after placements are unidirectional's)
                throw std::invalid_argument("bidirectional frame reuse: the Present's format "+std::to_string(int(fmt))+" is not an 8 / 10 / 16-bit or FP16 one");
            native_on = c.scrgb;
            // display.comp's output format (no BGRA / A2R10G10B10 storage): a stage of its own (not a chain's pair kernel)
            // keeps its shown pictures (held, bidi_held) in it - the filter writes them directly
            const VkFormat shown_fmt = fmt == VK_FORMAT_B8G8R8A8_UNORM ? VK_FORMAT_R8G8B8A8_UNORM :
                                       fmt == VK_FORMAT_A2R10G10B10_UNORM_PACK32 ? VK_FORMAT_A2B10G10R10_UNORM_PACK32 : fmt;
            const bool direct_shown = c.display_filter && !c.pair_kernel && !c.batch_only;
            // A missing sampler denotes a storage-image descriptor in nrvk.
            auto storage=[](Image& x){Image r=x;r.sampler={};return r;};
            const auto make_guides=[&] {
                Image gm=storage(motion[0]),gd=storage(depth),ge=storage(exposure);
                guides.create(ctx,shaders+"/guides.spv",{},sizeof(GuidePush),{&motion[0],&depth,&exposure,&gm,&gd,&ge});
            };
            const auto make_scheduler=[&] {
                if(!(c.split>=0.f && c.split<=1.f))throw std::invalid_argument("frame reuse: split share 0..1");
                make(held,direct_shown?shown_fmt:fmt);share=c.split;
                VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};qi.queryType=VK_QUERY_TYPE_TIMESTAMP;qi.queryCount=kTimed*4;
                check(vkCreateQueryPool(ctx.device,&qi,nullptr,&balance_pool));
                VkPhysicalDeviceProperties pp{};vkGetPhysicalDeviceProperties(ctx.physical,&pp);tick_ns=pp.limits.timestampPeriod;
                VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
                pi.flags=VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;pi.queueFamilyIndex=host.queue_family;
                check(vkCreateCommandPool(ctx.device,&pi,nullptr,&tail_pool));
            };
            if(c.batch_only) {
                make(current,fmt);make(anchor[0],fmt);make(bidi_held,fmt);
                for(auto& m:motion)make(m,VK_FORMAT_R32G32_SFLOAT,grid.motion_width,grid.motion_height);
                make(depth,VK_FORMAT_R32_SFLOAT,grid.depth_width,grid.depth_height);
                make(pend_depth,VK_FORMAT_R32_SFLOAT,grid.depth_width,grid.depth_height);
                make(exposure,VK_FORMAT_R32_SFLOAT,1,1);make(anchor_exposure[1],VK_FORMAT_R32_SFLOAT,1,1);
                make_guides();make_scheduler();return;
            }
            make(current,fmt);make(rendered,fmt);make(shown,fmt==VK_FORMAT_R16G16B16A16_UNORM?fmt:VK_FORMAT_R16G16B16A16_SFLOAT);
            for(auto& x:anchor) make(x,fmt);
            for(auto& x:edit) make(x,VK_FORMAT_R16G16B16A16_SFLOAT);
            const uint32_t mw=grid.motion_width,mh=grid.motion_height,dw=grid.depth_width,dh=grid.depth_height;
            for(auto& x:motion) make(x,VK_FORMAT_R32G32_SFLOAT,mw,mh);
            make(composed,VK_FORMAT_R32G32_SFLOAT,mw,mh);make(depth,VK_FORMAT_R32_SFLOAT,dw,dh);
            for(auto& x:anchor_depth) make(x,VK_FORMAT_R32_SFLOAT,dw,dh);
            make(exposure,VK_FORMAT_R32_SFLOAT,1,1);
            for(auto& x:anchor_exposure) make(x,VK_FORMAT_R32_SFLOAT,1,1);
            if(c.scrgb) {
                if(fmt!=VK_FORMAT_R16G16B16A16_SFLOAT || !c.bidi || (!c.delay && !c.bidi_whole))
                    throw std::invalid_argument("scRGB frame reuse requires a two-sided FP16 stage");
                make(native_input,fmt);make(native_answer,fmt);
                Image dst=storage(current);
                encode.create(ctx,shaders+"/scrgb_encode.spv",{},8,{&native_input,&dst});
                decode.create(ctx,shaders+"/scrgb_decode.spv",{},8,{&current,&dst});
            }
            make_guides();
            Image out=storage(shown),e0=storage(edit[0]),e1=storage(edit[1]),mv=storage(composed);
            {
                VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};si.magFilter=si.minFilter=VK_FILTER_LINEAR;
                si.mipmapMode=VK_SAMPLER_MIPMAP_MODE_NEAREST;
                si.addressModeU=si.addressModeV=si.addressModeW=VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                check(vkCreateSampler(ctx.device,&si,nullptr,&linear));
            }
            auto filtered=[&](Image& x){Image r=x;r.sampler=linear;return r;};
            Image a0=filtered(anchor[0]),a1=filtered(anchor[1]),ed0=filtered(edit[0]),ed1=filtered(edit[1]),
                  ad0=filtered(anchor_depth[0]),ad1=filtered(anchor_depth[1]);
            {   // the sides (full size only for the two-sided rebuild)
                const uint32_t sw=c.bidi?c.width:1,sh=c.bidi?c.height:1;
                make(side,VK_FORMAT_R16G16B16A16_SFLOAT,sw,sh);make(side_match,VK_FORMAT_R16_SFLOAT,sw,sh);
                make(depth_full,VK_FORMAT_R32_SFLOAT,sw,sh);make(pick,VK_FORMAT_R8_UNORM,sw,sh);
                if(c.bidi){make(pend_depth,VK_FORMAT_R32_SFLOAT,dw,dh);make(rebuilt8,fmt);make(bidi_held,direct_shown?shown_fmt:fmt);}
                const bool cx=c.bidi&&c.context;
                for(auto& x:context) make(x,VK_FORMAT_R8_UNORM,cx?dw:1,cx?dh:1);
                make(context_tile,VK_FORMAT_R32_SFLOAT,cx?(dw+15)/16:1,cx?(dh+15)/16:1);
            }
            // (bindings 17, 19, 21, 23 - the second side's own images once - are read no more: the side's bound there)
            Image ss=storage(side),ms=storage(side_match),pks=storage(pick),dfs=storage(depth_full);
            const auto composition=shaders+(fmt==VK_FORMAT_R16G16B16A16_UNORM?"/compose16u.spv":"/compose.spv");
            compose.create(ctx,composition,{},sizeof(ComposePush),
                {&current,&a0,&a1,&ed0,&ed1,&motion[0],&motion[1],&motion[2],&rendered,&out,&e0,&e1,&mv,&depth,&ad0,&ad1,
                 &ss,&ss,&side,&side,&ms,&ms,&side_match,&side_match,
                 &context[0],&context[1],&context[2],&pks,&pick,&dfs,&depth_full});
            if(c.bidi) {
                if(c.compute!=1||c.period!=2||c.fast_speed>0)throw std::invalid_argument("frame reuse two-sided rebuild: 1 of 2, CPU cadence");
                if(c.context&&c.merge_k>0)throw std::invalid_argument("frame reuse two-sided rebuild: the outline context and merge_k share the merge's match terms");
                compose_b.create(ctx,composition,{},sizeof(ComposePush),
                    {&current,&a0,&a1,&ed0,&ed1,&motion[0],&motion[1],&motion[2],&rendered,&out,&e0,&e1,&mv,&pend_depth,&ad0,&ad1,
                     &ss,&ss,&side,&side,&ms,&ms,&side_match,&side_match,
                     &context[0],&context[1],&context[2],&pks,&pick,&dfs,&depth_full});
                if(c.context) {
                    Image cns=storage(context[0]),c0s=storage(context[1]),c1s=storage(context[2]),cts=storage(context_tile);
                    context_kernel.create(ctx,shaders+"/context.spv",{},sizeof(ContextPush),
                        {&pend_depth,&anchor_depth[0],&anchor_depth[1],&cns,&c0s,&c1s,&cts,&context_tile});
                }
            }
            if(c.display_filter) {
                for(auto& x:display_history) make(x,VK_FORMAT_R16G16B16A16_SFLOAT);
                if(!direct_shown)make(display_out,shown_fmt);   // (a stage of its own writes held / bidi_held instead)
                // the images are bound per frame (filter); these give the set's layout
                Image hc=storage(display_history[0]),o=storage(direct_shown?bidi_held:display_out);
                display.create(ctx,shaders+"/display"+kernel_suffix(fmt),{},sizeof(DisplayPush),
                    {&anchor[0],&rendered,&motion[0],&depth,&display_history[1],&current,&hc,&o});
            }
            if(!c.pair_kernel) make_scheduler();
        } catch(...) {destroy();throw;}
    }
    std::vector<Image*> images() {
        return {&native_input,&native_answer,&current,&anchor[0],&anchor[1],&edit[0],&edit[1],&rendered,&shown,&motion[0],&motion[1],&motion[2],
                &composed,&depth,&anchor_depth[0],&anchor_depth[1],&exposure,&anchor_exposure[0],&anchor_exposure[1],
                &display_history[0],&display_history[1],&display_out,&output_copy,&held,&game_motion,
                &pend_depth,&side,&side_match,&rebuilt8,&bidi_held,&context[0],&context[1],&context[2],&context_tile,&depth_full,&pick,
                &uanchor[0],&uanchor[1],&uanchor[2],&uedit[0],&uedit[1],&uedit[2],&uadepth[0],&uadepth[1],&uadepth[2],
                &uctx[0],&uctx[1],&uctx[2],&uexpo[0],&uexpo[1],&uexpo[2],&uctxnow,&ufield[0],&ufield[1],&ufield[2],&ufield[3],
                &ufield[4],&ufield[5],&unetuv,&ucarry,&uaux,&uthr,&ulev[0],&ulev[1],&ulev[2],&ulev[3],&ulev[4],&ulev[5],&ulev[6],
                &unative[0],&unative[1],&unative[2],&unout,&ufieldv[0],&ufieldv[1],&ufieldv[2],&ufieldv[3],&ufieldv[4],&ufieldv[5],
                &udprev,&usplat,&umv,&uprev,&uraw,&ugrad,&utmp,&uscreen,&uscr[0],&uscr[1],&uscr[2],&ujfill,
                &ulow,&wide_in,&uhist[0],&uhist[1],&ushown2};
    }
    void destroy(Borrow& b) {
        if(b.pool) vkDestroyDescriptorPool(ctx.device,b.pool,nullptr);
        for(auto v:b.views) vkDestroyImageView(ctx.device,v,nullptr);
        for(auto& im:b.images) if(im.handle) ctx.destroy(im);
    }
    // the stage's copy of the game's vectors at the game's CURRENT rect (a dynamic resolution moves it every frame): an
    // earlier one retired until the recordings that read it have run, a new one made
    void fit_game_motion(VkCommandBuffer cmd,const renodx::StageFrame& fr) {
        if(game_motion.handle && (game_motion.format!=fr.motion.format || game_motion.w!=fr.motion.width || game_motion.h!=fr.motion.height)) {
            Borrow b;b.images.push_back(game_motion);b.uses.touch();borrowed.push_back(std::move(b));game_motion=Image{};
        }
        if(!game_motion.handle) {
            // sampled and copied only (a vector format need not take storage)
            game_motion=ctx.image(fr.motion.width,fr.motion.height,fr.motion.format,true,false,false);game_motion.layout=VK_IMAGE_LAYOUT_GENERAL;
            barrier(cmd,game_motion.handle,VK_IMAGE_LAYOUT_UNDEFINED,VK_IMAGE_LAYOUT_GENERAL);
        }
    }
    void destroy() {
        if(encode.device)encode.destroy();
        if(decode.device)decode.destroy();
        if(guides.device)guides.destroy();
        if(compose.device)compose.destroy();
        if(compose_b.device)compose_b.destroy();
        if(context_kernel.device)context_kernel.destroy();
        for(auto& k:ukern)if(k.device)k.destroy();
        if(linear)vkDestroySampler(ctx.device,linear,nullptr);
        if(display.device)display.destroy();
        for(auto& b:borrowed) destroy(b);
        if(tail_pool)vkDestroyCommandPool(ctx.device,tail_pool,nullptr);   // (its recordings with it)
        if(compute_tail_pool)vkDestroyCommandPool(ctx.device,compute_tail_pool,nullptr);
        if(balance_pool)vkDestroyQueryPool(ctx.device,balance_pool,nullptr);
        for(auto im:images()) if(im->handle) ctx.destroy(*im);
    }
    ~Impl(){cancel();destroy();}
    void collect() {
        for(size_t i=borrowed.size();i-->0;) if(borrowed[i].uses.ready()) {
            destroy(borrowed[i]);borrowed.erase(borrowed.begin()+i);
        }
    }
    // ---- Config::delay ----------------------------------------------------------------------------------------------
    // A second part's recording: one whose last run finished, else a new one.
    static void attach(const nr::gpu::Ticket& parent,const nr::gpu::Ticket& child) {
        if(!parent||parent==child)return;
        std::scoped_lock lock(parent->mutex,child->mutex);
        // (re-armed: an old fallback time must not retire it while the new parent records)
        child->touched=std::chrono::steady_clock::now();child->touched_at=nr::gpu::submissions.load();
        if(std::find(parent->children.begin(),parent->children.end(),child)==parent->children.end()) {
            parent->children.push_back(child);child->parents.push_back(parent);
        }
    }
    size_t begin_tail() {
        const uint8_t pool=recording_pool();
        if(pool==1 && !compute_tail_pool) {
            VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
            pi.flags=VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;pi.queueFamilyIndex=compute_family;
            check(vkCreateCommandPool(ctx.device,&pi,nullptr,&compute_tail_pool));
        }
        if(pool==1 && !family_said) {
            family_said=true;
            nr::logf("[nr] frame reuse: a compute-only command list - its second parts recorded for the compute family %u",compute_family);
        }
        size_t i=0;
        for(;i<tails.size();++i) if(int(i)!=waiting && tails[i].ran && tails[i].pool==pool && nr::gpu::ready(tails[i].recording)) break;
        if(i==tails.size()) {
            VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};ai.commandPool=pool?compute_tail_pool:tail_pool;
            ai.level=VK_COMMAND_BUFFER_LEVEL_SECONDARY;ai.commandBufferCount=1;
            Tail t;t.pool=pool;check(vkAllocateCommandBuffers(ctx.device,&ai,&t.cb));tails.push_back(std::move(t));
        } else check(vkResetCommandBuffer(tails[i].cb,0));
        VkCommandBufferInheritanceInfo inh{VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO};
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};bi.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        bi.pInheritanceInfo=&inh;
        check(vkBeginCommandBuffer(tails[i].cb,&bi));
        tails[i].ran=false;tails[i].picture=true;tails[i].from_bidi=false;tails[i].recording=std::make_shared<nr::gpu::Recording>();
        attach(nr::gpu::current(),tails[i].recording);
        memory(tails[i].cb);if(cfg.mark)cfg.mark(tails[i].cb,100);   // (measurement: the second part's start / end)
        return i;
    }
    // The waiting second part, run in `cmd` (attached to the recording made now: what it uses lives until that one is
    // done); keep: its answer is this recording's output, else it goes nowhere (flush).
    void run_waiting(VkCommandBuffer cmd,bool keep) {
        if(waiting<0)return;
        Tail& t=tails[size_t(waiting)];
        if(t.pool!=recording_pool()) {   // recorded for another queue family than this list's: it cannot run here - the
            // stream starts afresh (its recording sealed unrun, so what it used is let go; nothing of it is shown)
            t.recording->seal();t.ran=true;t.picture=false;waiting=-1;held_valid=false;
            nr::gpu::split_runs_abandoned.fetch_add(1,std::memory_order_acq_rel);   // (the run it would have finished)
            valid=previous=false;display_valid=false;bidi_pending=bidi_held_valid=false;reset_requested=true;
            nr::logf("[nr] frame reuse: its second part was recorded for another queue family than this command list's "
                     "(NR moved between a graphics and a compute list): started afresh");
            return;
        }
        attach(nr::gpu::current(),t.recording);t.recording->seal();
        if(!execute(cmd,t.cb)) {   // (it did not run: nothing of the stream is shown - afresh)
            t.ran=true;t.picture=false;waiting=-1;held_valid=false;
            nr::gpu::split_runs_abandoned.fetch_add(1,std::memory_order_acq_rel);
            valid=previous=false;display_valid=false;bidi_pending=bidi_held_valid=false;reset_requested=true;say_unrun();
            return;
        }
        t.ran=true;waiting=-1;held_valid=keep&&t.picture;held_bidi=t.from_bidi;uses.touch();
    }
    // (parts of a network run that began and will not run now: every arena made afresh before its next run)
    void cancel() {
        if(!abandoned && (uni?!uwait.empty():waiting>=0)) {
            nr::gpu::split_runs_abandoned.fetch_add(1,std::memory_order_acq_rel);
            nr::logf("[nr] frame reuse: a network run in parts was left unfinished (the stage went with parts "
                     "waiting): the networks' working memory is made afresh before their next run");
        }
        abandoned=true;valid=previous=false;age=guide_count=phase=0;}
    void advance(VkCommandBuffer cmd) {
        if (uni) { if (advanced || uwait.empty()) return; ustart(cmd); uni_run(cmd,true); advanced=true; return; }
        if (advanced || waiting<0) return;
        const uint32_t q=uint32_t(serial%kTimed)*4;
        vkCmdResetQueryPool(cmd,balance_pool,q,4);
        stamp(cmd,q);
        run_waiting(cmd,true);
        stamp(cmd,q+1);
        advanced=true;
    }
    bool advance_now() {
        if(!cfg.submit_now || abandoned || advanced || (uni?uwait.empty():waiting<0))return true;
        bool ok=false;
        try { ok=cfg.submit_now([&](VkCommandBuffer list){own_list=list;advance(list);own_list=VK_NULL_HANDLE;}); }
        catch(...) { own_list=VK_NULL_HANDLE;ok=false; }
        if(ok)return true;
        // recorded into a list that did not go (or none was made): what waited did not run - afresh
        nr::gpu::split_runs_abandoned.fetch_add(1,std::memory_order_acq_rel);
        if(uni){for(auto& x:uwait){tails[x.tail].recording->seal();tails[x.tail].ran=true;}uwait.clear();uni_restart();}
        else {
            if(waiting>=0){Tail& t=tails[size_t(waiting)];t.recording->seal();t.ran=true;t.picture=false;waiting=-1;}
            held_valid=false;valid=previous=false;display_valid=false;bidi_pending=bidi_held_valid=false;
        }
        reset_requested=true;advanced=false;
        nr::logf("[nr] frame reuse: the part waiting from the frame before could not be submitted: started afresh");
        return false;
    }
    void reset() {reset_requested=true;}
    // `src` (GENERAL) into `dst`, which goes from `from` to `to`: a copy in the same format, else a nearest blit
    void store(VkCommandBuffer cmd,const Image& src,VkImage dst,VkFormat dst_format,VkImageLayout from,VkImageLayout to) {
        // A blit to an sRGB destination would encode the values a second time. Convert
        // channel order/precision in a private UNORM target first, then copy its bytes.
        const VkFormat fmt = code_format(dst_format);
        if (fmt != dst_format && src.format != fmt) {
            if (!output_copy.handle) {
                output_copy=ctx.image(uni?ucapw:cfg.width,uni?ucaph:cfg.height,fmt,true,false);
                output_copy.layout=VK_IMAGE_LAYOUT_GENERAL;
                barrier(cmd,output_copy.handle,VK_IMAGE_LAYOUT_UNDEFINED,VK_IMAGE_LAYOUT_GENERAL);
            }
            store(cmd,src,output_copy.handle,fmt,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_GENERAL);
            store(cmd,output_copy,dst,dst_format,from,to);
            return;
        }
        barrier(cmd,src.handle,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        barrier(cmd,dst,from,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        const uint32_t fw=uni?ucw:cfg.width,fh=uni?uch:cfg.height;
        if(src.format==fmt) {
            VkImageCopy c{};c.srcSubresource=c.dstSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};c.extent={fw,fh,1};
            vkCmdCopyImage(cmd,src.handle,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,dst,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&c);
        } else {
            VkImageBlit blit{};blit.srcSubresource=blit.dstSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
            blit.srcOffsets[1]=blit.dstOffsets[1]={int32_t(fw),int32_t(fh),1};
            nrvk::blit(ctx.physical,ctx.device,cmd,src.handle,src.format,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,dst,dst_format,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&blit,VK_FILTER_NEAREST);
        }
        barrier(cmd,dst,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,to);
        barrier(cmd,src.handle,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,VK_IMAGE_LAYOUT_GENERAL);
    }
    void init(VkCommandBuffer cmd) {
        if(initialized)return;
        for(auto im:images()) {
            if(!im->handle)continue;
            barrier(cmd,im->handle,VK_IMAGE_LAYOUT_UNDEFINED,VK_IMAGE_LAYOUT_GENERAL);
            VkClearColorValue zero{};VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
            vkCmdClearColorImage(cmd,im->handle,VK_IMAGE_LAYOUT_GENERAL,&zero,1,&range);
        }
        memory(cmd);initialized=true;
    }
    // Transient descriptor sets for copies and filters.
    Borrow pool(uint32_t images,uint32_t buffers) {
        Borrow b;b.uses.touch();
        std::vector<VkDescriptorPoolSize> sizes;
        if(images)sizes.push_back({VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,images}),sizes.push_back({VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,images});
        if(buffers)sizes.push_back({VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,buffers*2});
        VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};pi.maxSets=images+buffers;
        pi.poolSizeCount=uint32_t(sizes.size());pi.pPoolSizes=sizes.data();
        check(vkCreateDescriptorPool(ctx.device,&pi,nullptr,&b.pool));return b;
    }
    VkDescriptorSet set_of(Borrow& b,const nrvk::Kernel& k) {
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};ai.descriptorPool=b.pool;
        ai.descriptorSetCount=1;ai.pSetLayouts=&k.dsl;VkDescriptorSet set{};check(vkAllocateDescriptorSets(ctx.device,&ai,&set));return set;
    }
    // src (sampled) -> dst (storage), the frame's extent of dst
    void copy_dispatch(VkCommandBuffer cmd,Borrow& b,const nrvk::Kernel& k,const ColourFrame& src,const ColourFrame& dst) {
        const VkDescriptorSet set=set_of(b,k);
        VkDescriptorImageInfo ii[2]={{motion[0].sampler,view(src,b),VK_IMAGE_LAYOUT_GENERAL},{{},view(dst,b,true),VK_IMAGE_LAYOUT_GENERAL}};
        VkWriteDescriptorSet w[2]{};
        for(uint32_t i=0;i<2;++i){w[i]={VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};w[i].dstSet=set;w[i].dstBinding=i;w[i].descriptorCount=1;
            w[i].descriptorType=i?VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;w[i].pImageInfo=&ii[i];}
        vkUpdateDescriptorSets(ctx.device,2,w,0,nullptr);
        const uint32_t size[2]={dst.width,dst.height};   // (the logical extent: nothing written past it)
        dispatch(cmd,k,size,sizeof size,dst.width,dst.height,set);
    }
    // (storage: the image written - the game's output in place needs STORAGE only)
    VkImageView view(const ColourFrame& f,Borrow& b,bool storage=false) {
        if(f.usage && !(f.usage&(storage?VK_IMAGE_USAGE_STORAGE_BIT:VK_IMAGE_USAGE_SAMPLED_BIT)))
            throw std::invalid_argument(storage?"frame reuse output image cannot be written":"frame reuse guide image cannot be sampled");
        VkImageViewCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};ci.image=f.image;
        ci.viewType=VK_IMAGE_VIEW_TYPE_2D;ci.format=f.format;
        ci.subresourceRange={aspects(f.format)&VK_IMAGE_ASPECT_DEPTH_BIT?VK_IMAGE_ASPECT_DEPTH_BIT:VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
        VkImageView v{};check(vkCreateImageView(ctx.device,&ci,nullptr,&v));b.views.push_back(v);return v;
    }
    void transform(VkCommandBuffer cmd,const nrvk::Kernel& kernel,Image& src,Image& dst) {
        transform_frames(cmd,kernel,uni?lframe(src):frame(src),uni?lframe(dst):frame(dst));
    }
    // (frames: the game's images too - in GENERAL, the caller's barriers)
    void transform_frames(VkCommandBuffer cmd,const nrvk::Kernel& kernel,const ColourFrame& src,const ColourFrame& dst) {
        Borrow b=pool(2,0);
        b.uses.touch();
        try {
            copy_dispatch(cmd,b,kernel,src,dst);
            borrowed.push_back(std::move(b));
        } catch(...) {destroy(b);throw;}
    }
    void copy_input(VkCommandBuffer cmd,const ColourFrame& src,Image& working) {
        if(!native_on){copy(cmd,src,working,0,0,src.width,src.height);return;}
        copy(cmd,src,native_input,0,0,src.width,src.height);
        to_working(cmd,native_input,working);
    }
    // an image of the frame's own format into the working copy: PQ-coded (scrgb) or the same codes (a blit by the formats'
    // definitions)
    void to_working(VkCommandBuffer cmd,Image& src,Image& working) {
        if(cfg.scrgb && !wide_in.handle){transform(cmd,encode,src,working);return;}
        Image& dst=cfg.scrgb?wide_in:working;
        barrier(cmd,src.handle,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        barrier(cmd,dst.handle,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageBlit blit{};blit.srcSubresource=blit.dstSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
        blit.srcOffsets[1]=blit.dstOffsets[1]={int32_t(uni?ucw:cfg.width),int32_t(uni?uch:cfg.height),1};
        nrvk::blit(ctx.physical,ctx.device,cmd,src.handle,src.format,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,dst.handle,dst.format,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&blit,VK_FILTER_NEAREST);
        barrier(cmd,dst.handle,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,VK_IMAGE_LAYOUT_GENERAL);
        barrier(cmd,src.handle,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,VK_IMAGE_LAYOUT_GENERAL);
        if(cfg.scrgb)transform(cmd,encode,wide_in,working);
    }
    void record_guides(VkCommandBuffer cmd,const renodx::StageFrame& fr) {
        Borrow b;b.uses.touch();
        try {
            VkDescriptorPoolSize sizes[]={{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,3},{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,3}};
            VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};pi.maxSets=1;pi.poolSizeCount=2;pi.pPoolSizes=sizes;
            check(vkCreateDescriptorPool(ctx.device,&pi,nullptr,&b.pool));
            VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};ai.descriptorPool=b.pool;
            ai.descriptorSetCount=1;ai.pSetLayouts=&guides.dsl;VkDescriptorSet set{};check(vkAllocateDescriptorSets(ctx.device,&ai,&set));
            std::array<VkDescriptorImageInfo,6> ii{};
            ii[0]={motion[0].sampler,view(fr.motion,b),VK_IMAGE_LAYOUT_GENERAL};
            ii[1]={depth.sampler,fr.depth.image?view(fr.depth,b):depth.view,VK_IMAGE_LAYOUT_GENERAL};
            ii[2]={exposure.sampler,fr.exposure.image?view(fr.exposure,b):exposure.view,VK_IMAGE_LAYOUT_GENERAL};
            ii[3]={{},motion[uni?0u:uint32_t(serial%3)].view,VK_IMAGE_LAYOUT_GENERAL};ii[4]={{},depth.view,VK_IMAGE_LAYOUT_GENERAL};ii[5]={{},exposure.view,VK_IMAGE_LAYOUT_GENERAL};
            std::array<VkWriteDescriptorSet,6> writes{};
            for(uint32_t i=0;i<6;++i) {
                writes[i]={VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};writes[i].dstSet=set;writes[i].dstBinding=i;
                writes[i].descriptorCount=1;writes[i].descriptorType=i<3?VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                writes[i].pImageInfo=&ii[i];
            }
            vkUpdateDescriptorSets(ctx.device,6,writes.data(),0,nullptr);
            GuidePush p{{motion[0].w,motion[0].h},{depth.w,depth.h},{fr.motion_x,fr.motion_y},{fr.motion.width,fr.motion.height},
                        {fr.depth_x,fr.depth_y},{fr.depth.width,fr.depth.height},{fr.motion_scale_x,fr.motion_scale_y},
                        (fr.depth.image?1u:0u)|(fr.exposure.image?2u:0u)};
            barrier(cmd,fr.motion.image,fr.motion.before,VK_IMAGE_LAYOUT_GENERAL);
            if(fr.depth.image)barrier(cmd,fr.depth.image,fr.depth.before,VK_IMAGE_LAYOUT_GENERAL,aspects(fr.depth.format));
            if(fr.exposure.image)barrier(cmd,fr.exposure.image,fr.exposure.before,VK_IMAGE_LAYOUT_GENERAL);
            dispatch(cmd,guides,&p,sizeof p,std::max(motion[0].w,depth.w),std::max(motion[0].h,depth.h),set);
            barrier(cmd,fr.motion.image,VK_IMAGE_LAYOUT_GENERAL,fr.motion.after);
            if(fr.depth.image)barrier(cmd,fr.depth.image,VK_IMAGE_LAYOUT_GENERAL,fr.depth.after,aspects(fr.depth.format));
            if(fr.exposure.image)barrier(cmd,fr.exposure.image,VK_IMAGE_LAYOUT_GENERAL,fr.exposure.after);
            borrowed.push_back(std::move(b));
        } catch(...) {destroy(b);throw;}
    }
    // display.comp into `out` (display_out, or a stage's own shown picture) (with the answer / vectors / depth of a
    // frame recorded earlier)
    void filter_image(VkCommandBuffer cmd,uint32_t input,const Image& nr,const Image& mot,const Image& dep,const Image& out) {
        Image* inputs[3]={&anchor[0],&anchor[1],&current};
        const Image* bind[8]={inputs[input],&nr,&mot,&dep,&display_history[display_bank^1u],inputs[display_prev],
                              &display_history[display_bank],&out};
        Borrow b=pool(8,0);
        try {
            const VkDescriptorSet set=set_of(b,display);
            VkDescriptorImageInfo ii[8];VkWriteDescriptorSet w[8]{};
            for(uint32_t i=0;i<8;++i) {
                const bool written=i>=6;ii[i]={written?VkSampler{}:bind[i]->sampler,bind[i]->view,VK_IMAGE_LAYOUT_GENERAL};
                w[i]={VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};w[i].dstSet=set;w[i].dstBinding=i;w[i].descriptorCount=1;
                w[i].descriptorType=written?VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;w[i].pImageInfo=&ii[i];
            }
            vkUpdateDescriptorSets(ctx.device,8,w,0,nullptr);
            DisplayPush p{{cfg.width,cfg.height},{0,0},{motion[0].w,motion[0].h},{1.f,1.f},{0,0},{depth.w,depth.h},
                          (display_valid?1u:0u)|(inverted?4u:0u),{0,0,0}};
            dispatch(cmd,display,&p,sizeof p,cfg.width,cfg.height,set);
            borrowed.push_back(std::move(b));
        } catch(...) {destroy(b);throw;}
        display_valid=true;display_bank^=1u;display_prev=input;
    }
    // ---- the two-sided rebuild ---------------------------------------------------------------------------------------
    // the kept rebuilt frame (current, pend_depth, vectors in motion[pend_slot]) from the answers in banks `past` and
    // `next` (this recording's): the forward field (mode 4) into the free vector slot, its depth at every pixel (mode 7) and
    // the nearer surfaces of its pixels (mode 6), mode 2 from each side (the second merges), mode 3 -> `shown`
    void compose_two_sided(VkCommandBuffer cmd,uint32_t past,uint32_t next) {
        const uint32_t now=uint32_t(serial%3),free=(now+1u)%3u;
        if(pend_slot!=(now+2u)%3u)throw std::logic_error("frame reuse: the kept frame is not the one before");
        auto f=push(4,next,1);f.current_motion=now;f.previous=pend_slot;
        dispatch(cmd,compose_b,&f,sizeof f,composed.w,composed.h);
        copy(cmd,frame(composed),motion[free]);
        auto z=push(7,next,0);dispatch(cmd,compose_b,&z,sizeof z,cfg.width,cfg.height);
        auto n=push(6,next,0);dispatch(cmd,compose_b,&n,sizeof n,cfg.width,cfg.height);
        auto a=push(2,past,pend_age);a.current_motion=pend_slot;a.previous=0;a.blend=1;a.side=1;
        dispatch(cmd,compose_b,&a,sizeof a,cfg.width,cfg.height);
        auto b=push(2,next,1);b.current_motion=free;b.previous=now;b.blend=1;b.side=2;   // (previous: the next frame's own vectors)
        dispatch(cmd,compose_b,&b,sizeof b,cfg.width,cfg.height);
        auto fl=push(3,next,0);fl.side=3;dispatch(cmd,compose_b,&fl,sizeof fl,cfg.width,cfg.height);
    }
    // context.comp: the outline context classes of the kept depth (which 0) or an anchor's depth (1 + its bank), at the
    // depth's own size, once each - read by compose's mode 2 of both sides (Config::context)
    void context_map(VkCommandBuffer cmd,uint32_t which) {
        if(!cfg.bidi||!cfg.context)return;
        ContextPush c{{cfg.width,cfg.height},0,which,inverted};
        dispatch(cmd,context_kernel,&c,sizeof c,context[which].w,context[which].h);
        c.mode=1;dispatch(cmd,context_kernel,&c,sizeof c,context[which].w,context[which].h);
    }
    void bidi_show(VkCommandBuffer cmd,const Image& src) {
        store(cmd,src,held.handle,held.format,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_GENERAL);
    }
    // ... no new picture: the one held from the computed frame before (none yet: the game's frame / a second part without one);
    // in_place: nothing after this in the part writes bidi_held - the output is stored from it (no copy into `held`)
    void bidi_show_held(VkCommandBuffer cmd,size_t tail_index,bool in_place=false) {
        if(bidi_held_valid && in_place)tails[tail_index].from_bidi=true;
        else if(bidi_held_valid)store(cmd,bidi_held,held.handle,held.format,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_GENERAL);
        else tails[tail_index].picture=false;
    }
    void stamp(VkCommandBuffer cmd,uint32_t q) {memory(cmd);vkCmdWriteTimestamp(cmd,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,balance_pool,q);}
    // The recordings 3 and 4 frames back (done by now, else skipped): a computed frame after a rebuilt one and before a
    // rebuilt one -> its slot (the rebuilt frame's second part + its own first part) against the next one (its second
    // part + the rebuilt frame's first part); the median of 9 such pairs moves the share.
    void balance() {
        if(serial<6||!cfg.balance_split)return;
        const auto slot_ms=[&](uint64_t f,double* out)->bool {
            const Timed& t=timed[f%kTimed];if(t.serial!=f)return false;
            uint64_t q[8]{};
            if(vkGetQueryPoolResults(ctx.device,balance_pool,uint32_t(f%kTimed)*4,4,sizeof q,q,16,
                                     VK_QUERY_RESULT_64_BIT|VK_QUERY_RESULT_WITH_AVAILABILITY_BIT)!=VK_SUCCESS)return false;
            if(!q[1]||!q[3]||!q[5]||!q[7])return false;
            *out=double((q[2]-q[0])+(q[6]-q[4]))*tick_ns/1e6;return true;
        };
        const auto rebuilt=[&](uint64_t f){return timed[f%kTimed].serial==f && timed[f%kTimed].kind=='R';};
        const uint64_t a=serial-4,b=serial-3;
        if(timed[a%kTimed].serial!=a||timed[a%kTimed].kind!='C'||!rebuilt(a-1)||!rebuilt(b))return;
        double sa=0,sb=0;
        if(!slot_ms(a,&sa)||!slot_ms(b,&sb)||sa+sb<=0)return;
        static const bool trace_balance=std::getenv("NR_DEBUG_REUSE_TIMING")!=nullptr;
        if(trace_balance)nr::logf("[nr] frame reuse GPU pair %llu NR %.5f ms rebuilt %.5f ms share %.4f",(unsigned long long)a,sa,sb,share);
        balance_errors.push_back(float((sa-sb)/(sa+sb)));
        if(balance_errors.size()<9)return;
        std::sort(balance_errors.begin(),balance_errors.end());
        const float e=balance_errors[balance_errors.size()/2];balance_errors.clear();
        share=std::clamp(share-0.5f*e,0.05f,0.95f);++balance_moves;
    }
    // A delayed stage at the end of a recording: the second part ends and waits; this frame's output is the frame
    // before's answer (`held`, from the second part run at this recording's start), or - none yet - the game's frame.
    // (Every way through the stage copied the frame's colour first: it is in its `after` layout.)
    void finish(VkCommandBuffer head,VkCommandBuffer tail,const renodx::StageFrame& fr,size_t index,bool native=false) {
        if(!cfg.delay)return;
        pair_sources.show(held_valid,cfg.bidi);
        memory(tail);if(cfg.mark)cfg.mark(tail,101);check(vkEndCommandBuffer(tail));waiting=int(index);
        const bool in_place=fr.output.image==fr.colour.image;
        const auto from=in_place?fr.colour.after:fr.output.before;
        struct End {Impl* s;VkCommandBuffer c;~End(){s->stamp(c,uint32_t(s->serial%kTimed)*4+3);}} end{this,head};
        if(held_valid) {
            Image& picture=held_bidi?bidi_held:held;
            if(cfg.scrgb && !native)transform(head,decode,picture,shown);
            store(head,cfg.scrgb && !native?shown:picture,fr.output.image,fr.output.format,from,fr.output.after);return;}
        if(in_place) {if(from!=fr.output.after)barrier(head,fr.output.image,from,fr.output.after);return;}
        barrier(head,fr.colour.image,fr.colour.after,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        barrier(head,fr.output.image,from,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageCopy c{};c.srcSubresource=c.dstSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};c.extent={cfg.width,cfg.height,1};
        vkCmdCopyImage(head,fr.colour.image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,fr.output.image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&c);
        barrier(head,fr.colour.image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,fr.colour.after);
        barrier(head,fr.output.image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,fr.output.after);
    }
    ComposePush push(uint32_t mode,uint32_t bank,uint32_t a) {
        return {{cfg.width,cfg.height},{motion[0].w,motion[0].h},mode,uint32_t(serial%3),bank,a,valid?1u:0u,previous?1u:0u,.5f,1.f/255.f,protection,inverted,0u,cfg.merge_k,cfg.stay_fixed/255.f,
                (cfg.fwd_check?1u:0u)|(cfg.bidi&&cfg.context?2u:0u)|((cfg.scrgb||cfg.fwd_check)?4u:0u)};
    }
    void write_native(VkCommandBuffer cmd,Image& src,Image& dst) {
        if(cfg.scrgb) transform(cmd,decode,src,dst);
        else store(cmd,src,dst.handle,dst.format,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_GENERAL);
    }
    uint32_t render_pair(VkCommandBuffer& cmd,renodx::StageFrame* odd,renodx::StageFrame& even,const PairNetwork& network) {
        uses.touch();init(cmd);
        if(even.reset || reset_requested || !odd) { valid=false;display_valid=false;reset_requested=false; }
        protection=cfg.protection;inverted=even.depth_inverted?1u:0u;
        if(odd) {
            record_guides(cmd,*odd);
            copy_input(cmd,odd->colour,current);
            copy(cmd,frame(depth),pend_depth);
            context_map(cmd,0);
            pend_slot=uint32_t(serial++%3);pend_age=1;
        }
        const uint32_t past=latest,bank=valid?(past^1u):0u;
        record_guides(cmd,even);
        copy_input(cmd,even.colour,anchor[bank]);copy(cmd,frame(depth),anchor_depth[bank]);context_map(cmd,1u+bank);
        auto f=even;
        f.colour=frame(cfg.scrgb?native_input:anchor[bank]);f.output=frame(cfg.scrgb?native_answer:rendered);
        f.motion=frame(motion[serial%3]);
        if(odd && valid) {auto pc=push(0,bank,2);dispatch(cmd,compose,&pc,sizeof pc,composed.w,composed.h);f.motion=frame(composed);}
        f.motion_x=f.motion_y=0; f.motion_scale_x=f.motion_scale_y=1.f;
        if(even.depth.image){f.depth=frame(anchor_depth[bank]); f.depth_x=f.depth_y=0;}
        const uint32_t calls=network(cmd,f);
        if(calls==frame_pair::failed_calls){reset_requested=true;return calls;}
        memory(cmd);
        if(cfg.scrgb)transform(cmd,encode,native_answer,rendered);
        auto ep=push(1,bank,0);dispatch(cmd,compose,&ep,sizeof ep,cfg.width,cfg.height);
        const bool previous_anchor=valid;
        previous=valid; valid=true; latest=bank;
        if(odd && previous_anchor) {
            compose_two_sided(cmd,past,bank);
            store(cmd,shown,rebuilt8.handle,rebuilt8.format,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_GENERAL);
            filter_image(cmd,2,rebuilt8,motion[pend_slot],pend_depth,display_out);
            write_native(cmd,display_out,rebuilt8);
            odd->colour=odd->output=frame(rebuilt8);
        }
        filter_image(cmd,bank,rendered,motion[serial%3],depth,display_out);
        write_native(cmd,display_out,bidi_held);
        even.colour=even.output=frame(bidi_held);
        ++serial;return calls;
    }

    uint32_t batch_step(VkCommandBuffer head,VkCommandBuffer tail,const renodx::StageFrame& fr,size_t tail_index,
                        const Batch& batch,bool evaluate) {
        auto f=fr;
        f.motion=frame(motion[serial%3]);f.motion_x=f.motion_y=0;f.motion_scale_x=f.motion_scale_y=1.f;
        f.depth_x=f.depth_y=0;
        if(evaluate) {
            copy(head,fr.colour,anchor[0]);
            f.colour=f.output=frame(anchor[0]);
            if(fr.depth.image)f.depth=frame(depth);
            if(fr.exposure.image)f.exposure=frame(exposure);
            f.reset=!valid || fr.reset;
            auto* odd=bidi_pending && valid?&pending_input:nullptr;
            VkCommandBuffer cur=head;
            const uint32_t calls=batch(cur,odd,f,tail,share);
            if(calls==frame_pair::failed_calls)return calls;
            memory(cur);
            if(odd)store(tail,borrow_image(odd->colour),held.handle,held.format,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_GENERAL);
            else tails[tail_index].picture=false;
            store(tail,borrow_image(f.colour),bidi_held.handle,bidi_held.format,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_GENERAL);
            bidi_held_valid=valid=true;bidi_pending=false;
            return calls;
        }
        copy(head,fr.colour,current);f.colour=f.output=frame(current);
        if(fr.depth.image){copy(head,frame(depth),pend_depth);f.depth=frame(pend_depth);}
        if(fr.exposure.image){copy(head,frame(exposure),anchor_exposure[1]);f.exposure=frame(anchor_exposure[1]);}
        pending_input=f;bidi_pending=true;
        bidi_show_held(tail,tail_index,true);return 0;
    }
    static Image borrow_image(const ColourFrame& f) {
        Image im{};im.handle=f.image;im.format=f.format;im.w=f.width;im.h=f.height;
        im.layout=VK_IMAGE_LAYOUT_GENERAL;return im;
    }
    // ---- Config::bidi_whole: Bidirectional (unsplit) ------------------------------------------------------------------
    // A computed frame: its network whole now; the frame before it (kept: bidi_pending) rebuilt from both answers into
    // `held` and shown now; its own picture into `bidi_held`. A frame between: kept (rebuilt at the next recording), the
    // computed frame before's picture shown now. Nothing waits for a later recording.
    Result record_whole(VkCommandBuffer head,const renodx::StageFrame& fr,const Complete& complete,const Batch& batch) {
        if(abandoned)throw std::logic_error("retired frame reuse instance");
        VkCommandBuffer cmd=head;
        if(cfg.pair_kernel || cfg.batch_only!=bool(batch) || !cmd || (!complete && !batch) || fr.colour.width!=cfg.width || fr.colour.height!=cfg.height || fr.colour.format!=cfg.frame_format || fr.output.width!=cfg.width || fr.output.height!=cfg.height || !supports(cfg.frame_format,fr.output.format))
            throw std::invalid_argument("frame reuse extent/format/callback mismatch");
        if(!fr.motion.image || !fr.fast_motion_available || fr.motion.width>cfg.guides.motion_width || fr.motion.height>cfg.guides.motion_height)
            throw std::invalid_argument("frame reuse requires the game's motion vectors within the grid it was made for");
        if(fr.depth.image && (fr.depth.width>cfg.guides.depth_width || fr.depth.height>cfg.guides.depth_height))
            throw std::invalid_argument("frame reuse requires the game's depth within the grid it was made for");
        result={};collect();
        uses.touch();
        const auto mark=[&](uint32_t step){if(cfg.mark)cfg.mark(cmd,step);};
        mark(0);
        const bool reset=fr.reset||reset_requested;
        if(reset){valid=previous=false;phase=age=guide_count=0;reset_requested=false;display_valid=false;
            bidi_pending=bidi_held_valid=false;}   // (nothing of the scene before is shown after a reset)
        init(cmd);
        protection=cfg.protection;inverted=fr.depth_inverted?1u:0u;
        record_guides(cmd,fr);guide_count=std::min(guide_count+1u,3u);
        mark(1);
        // the guides pass left the game's motion / depth / exposure in their `after` layouts (the network reads the game's
        // vectors in this recording: no copy of them is kept)
        renodx::StageFrame g=fr;g.motion.before=fr.motion.after;g.depth.before=fr.depth.after;g.exposure.before=fr.exposure.after;
        const bool evaluate=phase==0 || !valid;
        const Image* out=nullptr;   // this recording's picture (the frame before's); none: the game's frame as it is
        if(batch) {   // a group's scheduler: the members' networks (and their rebuild of the kept frame) all in this recording
            auto f=fr;
            f.motion=frame(motion[serial%3]);f.motion_x=f.motion_y=0;f.motion_scale_x=f.motion_scale_y=1.f;
            f.depth_x=f.depth_y=0;
            if(evaluate) {
                copy(cmd,fr.colour,anchor[0]);
                f.colour=f.output=frame(anchor[0]);
                if(fr.depth.image)f.depth=frame(depth);
                if(fr.exposure.image)f.exposure=frame(exposure);
                f.reset=!valid || fr.reset;
                auto* odd=bidi_pending && valid?&pending_input:nullptr;
                VkCommandBuffer cur=cmd;
                result.network_calls=batch(cur,odd,f,VK_NULL_HANDLE,1.f);
                if(result.network_calls!=frame_pair::failed_calls) {
                    cmd=cur;memory(cmd);
                    if(odd){store(cmd,borrow_image(odd->colour),held.handle,held.format,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_GENERAL);out=&held;}
                    store(cmd,borrow_image(f.colour),bidi_held.handle,bidi_held.format,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_GENERAL);
                    bidi_held_valid=valid=true;bidi_pending=false;result.completed=true;age=0;guide_count=0;
                }
            } else {
                copy(cmd,fr.colour,current);f.colour=f.output=frame(current);
                if(fr.depth.image){copy(cmd,frame(depth),pend_depth);f.depth=frame(pend_depth);}
                if(fr.exposure.image){copy(cmd,frame(exposure),anchor_exposure[1]);f.exposure=frame(anchor_exposure[1]);}
                pending_input=f;bidi_pending=true;age=phase+1u-cfg.compute;
                if(bidi_held_valid)out=&bidi_held;
            }
        } else if(evaluate) {
            const uint32_t bank=valid?(latest^1u):0u,past=latest;const bool had_valid=valid;   // (the past answer's bank)
            copy_input(cmd,fr.colour,anchor[bank]);copy(cmd,frame(depth),anchor_depth[bank]);
            context_map(cmd,1u+bank);
            if(fr.exposure.image)copy(cmd,frame(exposure),anchor_exposure[bank]);
            mark(2);
            // the network's histories go on from the frames before; only the game's own reset restarts them
            auto sf=g;sf.colour=frame(cfg.scrgb?native_input:anchor[bank]);sf.output=frame(cfg.scrgb?native_answer:rendered);sf.reset=fr.reset;
            const uint32_t gap=std::min(guide_count,2u);current_gap=std::max(gap,1u);
            if(gap==1u){sf.motion=g.motion;}
            else {auto cp=push(0,bank,gap);dispatch(cmd,compose,&cp,sizeof cp,composed.w,composed.h);sf.motion=frame(composed);sf.motion_x=sf.motion_y=0;sf.motion_scale_x=sf.motion_scale_y=1;
            }
            if(fr.depth.image){sf.depth=frame(anchor_depth[bank]);sf.depth_x=sf.depth_y=0;}
            if(fr.exposure.image)sf.exposure=frame(anchor_exposure[bank]);
            const bool pieced=begin_pieces();   // (Config::pieces: the network in parts submitted one after another)
            splitting=pieced?pieces_cb[0]:VkCommandBuffer{};result.network_calls=complete(cmd,sf);splitting={};
            if(pieced){memory(cmd);cmd=pieces_cb.back();result.last=cmd;}
            pieces_now=false;
            if(result.network_calls!=frame_pair::failed_calls) {
                memory(cmd);mark(3);mark(7);
                if(cfg.scrgb)transform(cmd,encode,native_answer,rendered);
                {auto ep=push(1,bank,0);dispatch(cmd,compose,&ep,sizeof ep,cfg.width,cfg.height);}
                mark(4);mark(5);
                previous=valid;valid=true;latest=bank;age=0;guide_count=0;result.completed=true;
                if(fr.reset)display_valid=false;
                if(bidi_pending && had_valid) {   // the kept frame before, from both answers: shown now
                    compose_two_sided(cmd,past,bank);
                    if(cfg.display_filter) {
                        store(cmd,shown,rebuilt8.handle,rebuilt8.format,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_GENERAL);
                        filter_image(cmd,2,rebuilt8,motion[pend_slot],pend_depth,held);
                    } else bidi_show(cmd,shown);
                    out=&held;
                }
                // this frame's own picture: the next recording's
                if(cfg.display_filter) {
                    filter_image(cmd,bank,rendered,motion[serial%3],depth,bidi_held);
                } else store(cmd,rendered,bidi_held.handle,bidi_held.format,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_GENERAL);
                bidi_held_valid=true;bidi_pending=false;
                mark(6);
            }
        } else {   // kept for the next recording (rebuilt there from both answers); the computed frame before's picture now
            if(!valid)throw std::logic_error("reuse without a completed frame");
            copy_input(cmd,fr.colour,current);copy(cmd,frame(depth),pend_depth);context_map(cmd,0);age=phase+1u-cfg.compute;
            pend_slot=uint32_t(serial%3);pend_age=age;bidi_pending=true;mark(2);mark(3);mark(7);mark(4);mark(5);
            if(bidi_held_valid)out=&bidi_held;
            mark(6);
        }
        if(result.network_calls==frame_pair::failed_calls) {
            result.ok=false;result.completed=false;result.network_calls=0;out=nullptr;
            valid=false;display_valid=false;reset_requested=true;bidi_pending=bidi_held_valid=false;
        }
        // the picture out (one recording late), or - none yet, after a reset or a failure - the game's frame as it is
        pair_sources.show(out!=nullptr,false);   // (its input: the recording before's)
        const bool in_place=fr.output.image==fr.colour.image;
        const auto from=in_place?fr.colour.after:fr.output.before;
        if(out) {
            Image& picture=const_cast<Image&>(*out);
            if(cfg.scrgb && !batch)transform(cmd,decode,picture,shown);
            store(cmd,cfg.scrgb && !batch?shown:picture,fr.output.image,fr.output.format,from,fr.output.after);
        } else if(in_place) {
            if(from!=fr.output.after)barrier(cmd,fr.output.image,from,fr.output.after);
        } else {
            barrier(cmd,fr.colour.image,fr.colour.after,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            barrier(cmd,fr.output.image,from,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkImageCopy c{};c.srcSubresource=c.dstSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};c.extent={cfg.width,cfg.height,1};
            vkCmdCopyImage(cmd,fr.colour.image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,fr.output.image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&c);
            barrier(cmd,fr.colour.image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,fr.colour.after);
            barrier(cmd,fr.output.image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,fr.output.after);
        }
        result.shown_late=out?1u:0u;
        result.next_late=valid?1u:0u;   // (the next recording shows this frame's picture, or the kept one's rebuilt)
        ++cpu_frames;if(evaluate)++cpu_computed;
        result.correction_age=age;phase=(phase+1)%cfg.period;++serial;return result;
    }
    Result record(VkCommandBuffer head,const renodx::StageFrame& fr,const Complete& complete,const HistoryPairs& pairs,const Batch& batch={}) {
        if(cfg.bidi && cfg.bidi_whole)return record_whole(head,fr,complete,batch);
        if(abandoned)throw std::logic_error("retired frame reuse instance");
        VkCommandBuffer cmd=head;   // a delayed stage goes on in its second part's recording (`tail`) after the split
        if(cfg.pair_kernel || cfg.batch_only!=bool(batch) || !cmd || (!complete && !batch) || fr.colour.width!=cfg.width || fr.colour.height!=cfg.height || fr.colour.format!=cfg.frame_format || fr.output.width!=cfg.width || fr.output.height!=cfg.height || !supports(cfg.frame_format,fr.output.format))
            throw std::invalid_argument("frame reuse extent/format/callback mismatch");
        if(!fr.motion.image || !fr.fast_motion_available || fr.motion.width>cfg.guides.motion_width || fr.motion.height>cfg.guides.motion_height)
            throw std::invalid_argument("frame reuse requires the game's motion vectors within the grid it was made for");
        if(fr.depth.image && (fr.depth.width>cfg.guides.depth_width || fr.depth.height>cfg.guides.depth_height))
            throw std::invalid_argument("frame reuse requires the game's depth within the grid it was made for");
        result={};collect();
        uses.touch();
        const auto mark=[&](uint32_t step){if(cfg.mark)cfg.mark(cmd,step);};
        mark(0);
        const bool reset=fr.reset||reset_requested;
        if(reset){valid=previous=false;phase=age=guide_count=0;reset_requested=false;display_valid=false;
            bidi_pending=bidi_held_valid=false;}   // (nothing of the scene before is shown after a reset)
        init(cmd);
        if (!advanced || reset) held_valid=false;
        VkCommandBuffer tail{};size_t tail_index=0;
        if(cfg.delay) {
            balance();
            const uint32_t q=uint32_t(serial%kTimed)*4;timed[serial%kTimed]={serial,0};
            if (!advanced) {
                vkCmdResetQueryPool(head,balance_pool,q,4);stamp(head,q);
                run_waiting(head,!reset);
                stamp(head,q+1);
            }
            advanced=false;
            result.shown_late=held_valid?2u:0u;   // the frame before's second part: its answer is this frame's output
            stamp(head,q+2);
            tail_index=begin_tail();tail=tails[tail_index].cb;
        }
        // (a delayed stage: what this recording touches from here on is kept until its second part has run)
        nr::gpu::Scope tail_scope(cfg.delay?tails[tail_index].recording:nr::gpu::current());
        if(cfg.delay)uses.touch();
        protection=cfg.protection;inverted=fr.depth_inverted?1u:0u;
        record_guides(cmd,fr);guide_count=std::min(guide_count+1u,3u);
        mark(1);
        // the guides pass left the game's motion / depth / exposure in their `after` layouts
        renodx::StageFrame g=fr;g.motion.before=fr.motion.after;g.depth.before=fr.depth.after;g.exposure.before=fr.exposure.after;
        if(cfg.delay && !batch) {   // the callback reads the stage's own copy of the game's vectors (same texels)
            fit_game_motion(cmd,fr);
            // (the region the game rendered into, from its base: the copy's own base is 0)
            copy(cmd,g.motion,game_motion,fr.motion_x,fr.motion_y);
            g.motion=frame(game_motion);g.motion_x=g.motion_y=0;
            g.motion.usage=VK_IMAGE_USAGE_SAMPLED_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        }
        const bool evaluate=phase==0 || !valid;
        timed[serial%kTimed].kind=evaluate?'C':'R';
        if(batch) {
            result.network_calls=batch_step(head,tail,fr,tail_index,batch,evaluate);
            result.completed=evaluate;
        } else if(evaluate){
            const uint32_t bank=valid?(latest^1u):0u,past=latest;const bool had_valid=valid;   // (the past answer's bank)
            copy_input(cmd,fr.colour,anchor[bank]);copy(cmd,frame(depth),anchor_depth[bank]);
            context_map(cmd,1u+bank);
            if(fr.exposure.image)copy(cmd,frame(exposure),anchor_exposure[bank]);
            mark(2);
            // the network's histories go on from the frames before (NR ran on them whether or not this stage did: switched
            // on, back from a pause); only the game's own reset restarts them
            auto sf=g;sf.colour=frame(cfg.scrgb?native_input:anchor[bank]);sf.output=frame(cfg.scrgb?native_answer:rendered);sf.reset=fr.reset;
            const uint32_t gap=std::min(guide_count,2u);current_gap=std::max(gap,1u);
            if(gap==1u){sf.motion=g.motion;}
            else {auto cp=push(0,bank,gap);dispatch(cmd,compose,&cp,sizeof cp,composed.w,composed.h);sf.motion=frame(composed);sf.motion_x=sf.motion_y=0;sf.motion_scale_x=sf.motion_scale_y=1;
            }
            if(fr.depth.image){sf.depth=frame(anchor_depth[bank]);sf.depth_x=sf.depth_y=0;}
            if(fr.exposure.image)sf.exposure=frame(anchor_exposure[bank]);
            splitting=tail;result.network_calls=complete(cmd,sf);splitting={};
            if(tail){memory(cmd);cmd=tail;}
            if(result.network_calls!=frame_pair::failed_calls) {
            memory(cmd);mark(3);mark(7);
            if(cfg.scrgb)transform(cmd,encode,native_answer,rendered);
            if(phase+1u==cfg.compute){auto ep=push(1,bank,0);dispatch(cmd,compose,&ep,sizeof ep,cfg.width,cfg.height);}
            mark(4);mark(5);
            previous=valid;valid=true;latest=bank;age=0;guide_count=0;result.completed=true;
            if(fr.reset)display_valid=false;
            if(bidi_pending && had_valid) {
                compose_two_sided(cmd,past,bank);
                if(cfg.display_filter) {
                    store(cmd,shown,rebuilt8.handle,rebuilt8.format,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_GENERAL);
                    filter_image(cmd,2,rebuilt8,motion[pend_slot],pend_depth,held);   // (the next recording's output)
                } else bidi_show(cmd,shown);
            } else bidi_show_held(cmd,tail_index);
            if(cfg.display_filter) {
                filter_image(cmd,bank,rendered,motion[serial%3],depth,bidi_held);
            } else store(cmd,rendered,bidi_held.handle,bidi_held.format,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_GENERAL);
            bidi_held_valid=true;bidi_pending=false;
            mark(6);
            }
        } else {   // kept for the next recording (composed there from both answers); the held picture out
            if(!valid)throw std::logic_error("reuse without a completed frame");
            copy_input(cmd,fr.colour,current);copy(cmd,frame(depth),pend_depth);context_map(cmd,0);age=phase+1u-cfg.compute;
            pend_slot=uint32_t(serial%3);pend_age=age;bidi_pending=true;mark(2);mark(3);mark(7);mark(4);mark(5);
            if(tail)cmd=tail;   // (delayed: the computed frame before's picture into `held` when this second part runs)
            bidi_show_held(cmd,tail_index,true);mark(6);
        }
        if(result.network_calls==frame_pair::failed_calls) {
            result.ok=false;result.completed=false;result.network_calls=0;result.shown_late=0;
            tails[tail_index].picture=false;held_valid=false;valid=false;display_valid=false;reset_requested=true;
        }
        result.next_late=tails[tail_index].picture?2u:0u;
        finish(head,tail,fr,tail_index,bool(batch));
        ++cpu_frames;if(evaluate)++cpu_computed;
        result.correction_age=age;phase=(phase+1)%cfg.period;++serial;return result;
    }
};
Stage::Stage(const HostDevice& h,const Config& c,const std::string& s):impl_(std::make_unique<Impl>(h,c,s)){}
Stage::~Stage()=default;
Stage::Result Stage::record(VkCommandBuffer cmd,const renodx::StageFrame& fr,const Complete& complete,const HistoryPairs& pairs){
    const Result r=impl_->uni?impl_->record_uni(cmd,fr,complete):impl_->record(cmd,fr,complete,pairs);
    if(r.ok)note_ran();   // (nr_frame_reuse_policy.hpp: FidelityFX frame generation's pacing follows it)
    return r;}
void Stage::pass_input(VkCommandBuffer cmd,const renodx::StageFrame& fr) {
        if(fr.colour.image==fr.output.image) {
            if(fr.colour.before!=fr.output.after)barrier(cmd,fr.colour.image,fr.colour.before,fr.output.after);
            return;
        }
        barrier(cmd,fr.colour.image,fr.colour.before,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        barrier(cmd,fr.output.image,fr.output.before,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageCopy c{};c.srcSubresource=c.dstSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};c.extent={fr.colour.width,fr.colour.height,1};
        vkCmdCopyImage(cmd,fr.colour.image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,fr.output.image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&c);
        barrier(cmd,fr.colour.image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,fr.colour.after);
        barrier(cmd,fr.output.image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,fr.output.after);
    }
uint32_t Stage::render_pair(VkCommandBuffer& c,renodx::StageFrame* odd,renodx::StageFrame& even,const PairNetwork& net) {
    return impl_->render_pair(c,odd,even,net);
}
Stage::Result Stage::record_batch(VkCommandBuffer c,const renodx::StageFrame& fr,const Batch& batch) {
    const Result r=impl_->record(c,fr,{},{},batch);
    if(r.ok)note_ran();
    return r;
}
void Stage::reset(){impl_->reset();}
void Stage::cancel(){impl_->cancel();}
bool Stage::recordings_done()const{
    for(const auto& t:impl_->tails) if(t.ran && !nr::gpu::ready(t.recording)) return false;
    return impl_->uses.ready();}
uint64_t Stage::image_bytes()const{return impl_->ctx.image_bytes;}
const Stage::Config& Stage::config()const{return impl_->cfg;}
uint32_t Stage::gap()const{return impl_->current_gap;}
Stage::Split Stage::split()const{
    if(impl_->pieces_now) {   // (Config::pieces) the parts of a network run whole now, submitted in order at this Present
        const auto& p=impl_->pieces_cb;
        return {p[0],1.f/float(p.size()+1),p.data()+1,uint32_t(p.size()-1),impl_->pieces_cut.data(),true};
    }
    if(impl_->uni)return {impl_->splitting,impl_->splitting?1.f/float(impl_->uN):0.f,impl_->urest.data(),uint32_t(impl_->urest.size()),
                          impl_->ucuts.data()};
    return {impl_->splitting,impl_->splitting?impl_->share:0.f};}
float Stage::balance(uint32_t* moves)const{if(moves)*moves=impl_->balance_moves;return impl_->share;}
bool Stage::pending()const{return impl_->uni?!impl_->uwait.empty():impl_->waiting>=0;}
bool Stage::can_flush_on(VkDevice device, uint32_t family) const {
    return impl_->ctx.device == device && impl_->ctx.family == family;
}
void Stage::advance(VkCommandBuffer cmd){impl_->advance(cmd);}
bool Stage::advance_now(){return impl_->advance_now();}
void Stage::flush(VkCommandBuffer cmd){impl_->advanced=false;impl_->uses.touch();
    if(impl_->uni){impl_->uni_flush(cmd);return;}
    impl_->run_waiting(cmd,false);
    impl_->bidi_pending=impl_->bidi_held_valid=false;}   // (nothing from before the gap is shown after it)
// Kept for the older offline reader. The product cadence has no motion-speed decision.
float Stage::speed()const{return -1.f;}
Stage::Stats Stage::stats()const{return {impl_->cpu_frames,impl_->cpu_computed,impl_->cpu_frames-impl_->cpu_computed,0.f};}
void Stage::history_weight(VkCommandBuffer,VkBuffer,uint32_t,float){}
}

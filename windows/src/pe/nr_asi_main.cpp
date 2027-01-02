#include "nr_frame_reuse_policy.hpp"
#include "nr_frame_pair.hpp"
// dlssnr-amd.asi: our NR as a plugin of upstream OptiScaler, which loads every *.asi in <game>\OptiScaler\plugins
// ([Plugins] LoadAsiPlugins=true) from its own DllMain and calls their InitializeASI there. OptiScaler stays as it
// is and does the upscaling and frame generation; NR lives in its calls:
//   - OptiScaler's exported NVSDK_NGX_D3D12_EvaluateFeature is the one function every input of it reaches: the
//     game's own DLSS calls, and OptiScaler's FSR2 / FSR3 / FidelityFX API / XeSS inputs, which call the export
//     (checked in the binary: every call site is a direct call, none inlined). Detoured, it gives the game's
//     command list and parameter block before and after OptiScaler's upscaler: NR runs on the colour before it
//     ([RenoDX] NRHookPoint = 1) or on the output after it (0, the default), on the same command list, or at the
//     game's Present (2). The NGX Vulkan and D3D11 exports the same way for Vulkan and D3D11 games (their sections).
//   - CreateFeature / ReleaseFeature tell the features apart: the export also serves frame generation (DLSSG
//     replacement handles), and NR runs on SuperSampling and Ray Reconstruction only. OptiScaler's FSR / FidelityFX
//     inputs make their features through an inlined copy of CreateFeature, so a handle first seen in an evaluate
//     that OptiScaler itself makes is one of those (they make nothing but SuperSampling).
//   - NR runs in one of two styles, chosen per frame by [RenoDX] Enabled in dlssnr-amd.ini (no key: 1):
//       1: the RenoDX style, the RenoDX-style processing of the OptiScaler route as it is (nr_dlssnr_model.cpp
//          evaluate_d3d12 with the RenoDX-style option on): what that route's OptiScaler hook told it about the frame
//          (nr_pe_renodx_route.hpp) is worked out here from the game's own block, as the forked OptiScaler worked it
//          out; placement by [RenoDX] NRHookPoint.
//       0: the wilsjo2 style, our re-implementation of the forked OptiScaler's own NR processing around the model
//          (nr_asi_wilsjo2.hpp); its settings in [wilsjo2], placement by
//          [wilsjo2] RunBeforeSR.
//     Each style keeps its own model features (a switch starts the history again).
//   - The network's Vulkan commands keep the command list's D3D12 state: this
//     module records outside OptiScaler's own state restore.
//   - NR Control (End) is drawn by this module over the game's swap chain (nr_pe_menu.cpp), the Vulkan layer's menu
//     stepping aside while it does.
//   - With the int4 network allowed (DLSSNR_INT4 not 0), VK_KHR_pipeline_binary and VK_KHR_maintenance5 are added to
//     the game's Vulkan device as the int4 Vulkan layer adds them (nr_int4_layer.cpp): this module is loaded before
//     the game makes its D3D12 device, so vkd3d-proton's vkCreateDevice can be wrapped where it gets it.
// Every file stays where the OptiScaler route keeps it: the module folder is OptiScaler's (dlssnr-amd.ini,
// dlssnr-amd\, dlssnr-amd.log, control.bin for NR Control).
#include "nr_path_win.hpp"
#include "MinHook.h"
#include "nr_asi_wilsjo2.hpp"
#include "nr_d3d12_direct_state.hpp"
#include "nr_d3d12_passthrough.hpp"
#include "nr_d3d12_passthrough_backend.hpp"
#include "nr_d3d12_shot.hpp"
#include "nr_d3d12_passthrough_net.hpp"
#include "nr_d3d12_net_plan.hpp"
#include "nr_device_features.hpp"
#include "nr_dlssnr_model.hpp"
#include "nr_pe_session.hpp"
#include "nr_pe_stats.hpp"
#include "nr_ini_network.hpp"
#include "nr_ngx_abi.hpp"
#include "nr_pe_config.hpp"
#include "nr_pe_crash.hpp"
#include "nr_pe_control.hpp"
#include "nr_control_shared.hpp"
#include "nr_pe_crash.hpp"
#include "nr_asi_hudcap.hpp"
#include "nr_pe_interop.hpp"
#include "nr_pe_vkdevice.hpp"
#include "nr_pe_bridge.hpp"
#include "nr_pe_d3d12split.hpp"
#include "nr_pe_log.hpp"
#include "nr_log.hpp"
#include "nr_pe_menu.hpp"
#include "nr_pe_events.hpp"
#include "nr_pe_watchdog.hpp"
#include "nr_pe_renodx_route.hpp"
#include "nr_present_cadence.hpp"
#include "nr_screenshot.hpp"
#include "nr_test_fault.hpp"
#include "nr_vram_ledger.hpp"
#include "nr_vk_receipts.hpp"

#include <vulkan/vk_layer.h>
#include <windows.h>
#include <vulkan/vulkan_win32.h>
#include <d3d12.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include "nr_frame_latency.hpp"
#include "nr_ffx_pacing.hpp"
#include <tlhelp32.h>
#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <array>
#include <set>
#include <unordered_set>
#include <string>
#include <unordered_map>
#include <vector>
#include <deque>
#include <condition_variable>

#ifndef NR_BUILD_STAMP
#define NR_BUILD_STAMP "unknown"
#endif

namespace {

using nr::pe::log;
using nr::pe::test_fault;
using nr::dlssnr::Feature;
using nr::dlssnr::Rect;

HMODULE g_self = nullptr;
HMODULE g_opti = nullptr;   // OptiScaler: the module that called InitializeASI (or standalone dxgi.dll)
std::atomic<bool> g_standalone{false};  // true when loaded by our standalone dxgi.dll (NR_Standalone_DXGI) or Vulkan layer, no OptiScaler/upscaler host
std::atomic<bool> g_vk_standalone{false};
std::atomic<bool> g_vk_swap_active{false};
std::mutex g_layer_instances_lock;
std::unordered_map<VkInstance, PFN_vkGetInstanceProcAddr> g_layer_instances;
VkInstance g_layer_last_instance = VK_NULL_HANDLE;

// The DLSS flags (NVSDK_NGX_DLSS_Feature_Flags) this module reads.
constexpr uint32_t kFlagIsHdr = 1u << 0, kFlagMvLowRes = 1u << 1, kFlagDepthInverted = 1u << 3,
                   kFlagAutoExposure = 1u << 6;
constexpr int kFeatureSuperSampling = 1, kFeatureFrameGeneration = 11, kFeatureRayReconstruction = 13;
constexpr int kEngineUnreal = 1;   // NVSDK_NGX_EngineType

// ---- the states OptiScaler holds the game's resources in during its evaluate --------------------------------------
// As its upscalers assume them (upscalers/*Feature_Dx12.cpp, OptiScaler c4668477; to check with every OptiScaler
// update): [Hotfix] <Name>ResourceBarrier in OptiScaler.ini when it is set; its per-game defaults
// (misc/GameConfigs.cpp); for an Unreal Engine game the colour in RENDER_TARGET and the motion vectors in
// UNORDERED_ACCESS; otherwise NON_PIXEL_SHADER_RESOURCE, and the output in UNORDERED_ACCESS. OptiScaler's FSR3 input
// takes the colour's state from the game's FSR3 call, which this module does not see: NON_PIXEL_SHADER_RESOURCE is
// assumed there. vkd3d-proton keeps every image in one layout on a device with VK_KHR_unified_image_layouts (RADV),
// so a wrong guess costs synchronisation at most, and the network's recording is fenced by full barriers.
struct States {
    D3D12_RESOURCE_STATES color = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    D3D12_RESOURCE_STATES depth = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    D3D12_RESOURCE_STATES motion = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    D3D12_RESOURCE_STATES exposure = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    D3D12_RESOURCE_STATES output = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
};
struct IniBarriers { int color = -1, depth = -1, motion = -1, exposure = -1, output = -1; };   // -1: not set
IniBarriers g_ini;
bool g_unreal_by_exe = false;            // OptiScaler's own judgement of the executable, mirrored
bool g_game_colour_readable = false;     // its per-game defaults: colour stays NON_PIXEL_SHADER_RESOURCE
bool g_game_motion_readable = false;     // ... motion vectors too
std::atomic<int> g_ngx_engine{-1};       // the engine the game told NGX (Init with a project id)

std::wstring lower(std::wstring s) {
    for (wchar_t& c : s) c = wchar_t(std::towlower(c));
    return s;
}
bool contains_any(const std::wstring& s, std::initializer_list<const wchar_t*> words) {
    for (const wchar_t* w : words)
        if (s.find(w) != std::wstring::npos) return true;
    return false;
}

// OptiScaler's Util.cpp game-engine check, for the one thing it decides here (Unity first, then Unreal).
void judge_executable() {
    wchar_t path[MAX_PATH * 2] = {};
    GetModuleFileNameW(nullptr, path, MAX_PATH * 2);
    const std::wstring full = path;
    const size_t slash = full.find_last_of(L"\\/");
    const std::wstring exe = lower(slash == std::wstring::npos ? full : full.substr(slash + 1));
    const std::wstring dir = slash == std::wstring::npos ? std::wstring() : full.substr(0, slash);
    auto version_string = [&](const wchar_t* name) -> std::wstring {
        DWORD handle = 0;
        const DWORD size = GetFileVersionInfoSizeW(path, &handle);
        if (!size) return {};
        std::vector<uint8_t> data(size);
        if (!GetFileVersionInfoW(path, 0, size, data.data())) return {};
        struct Translation { WORD language, codepage; }* tr = nullptr;
        UINT n = 0;
        if (!VerQueryValueW(data.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<LPVOID*>(&tr), &n) || !tr ||
            n < sizeof(Translation))
            return {};
        wchar_t query[128];
        std::swprintf(query, 128, L"\\StringFileInfo\\%04x%04x\\%ls", tr->language, tr->codepage, name);
        LPWSTR value = nullptr;
        UINT len = 0;
        if (VerQueryValueW(data.data(), query, reinterpret_cast<LPVOID*>(&value), &len) && value && len) return value;
        return {};
    };
    const std::wstring product = lower(version_string(L"ProductName")), copyright = lower(version_string(L"LegalCopyright")),
                       company = lower(version_string(L"CompanyName")), description = lower(version_string(L"FileDescription"));
    const bool unity = GetFileAttributesW((dir + L"\\UnityPlayer.dll").c_str()) != INVALID_FILE_ATTRIBUTES ||
                       GetFileAttributesW((dir + L"\\GameAssembly.dll").c_str()) != INVALID_FILE_ATTRIBUTES ||
                       contains_any(product, {L"unity"}) || contains_any(company, {L"unity"}) ||
                       contains_any(copyright, {L"unity"}) || contains_any(description, {L"unity"});
    if (unity) return;
    auto ends = [&](const wchar_t* tail) {
        const size_t t = std::wcslen(tail);
        return exe.size() >= t && exe.compare(exe.size() - t, t, tail) == 0;
    };
    const bool shipping = ends(L"-win64-shipping.exe") || ends(L"-wingdk-shipping.exe") || ends(L"-windows-shipping.exe") ||
                          ends(L"-win64-test.exe") || ends(L"-win64-debug.exe") || ends(L"-windows-test.exe") ||
                          ends(L"-windows-debug.exe");
    bool binaries = false;
    {
        const size_t a = dir.find_last_of(L"\\/");
        if (a != std::wstring::npos) {
            const std::wstring platform = lower(dir.substr(a + 1)), parent = dir.substr(0, a);
            const size_t b = parent.find_last_of(L"\\/");
            const std::wstring bins = lower(b == std::wstring::npos ? parent : parent.substr(b + 1));
            binaries = bins == L"binaries" && platform.rfind(L"win", 0) == 0;
        }
    }
    g_unreal_by_exe = contains_any(product, {L"unreal"}) || contains_any(company, {L"epic games"}) ||
                      contains_any(copyright, {L"epic games", L"unreal"}) || contains_any(description, {L"unreal"}) ||
                      shipping || binaries;
    // misc/GameConfigs.cpp: the Unreal games whose colour (and motion vectors) OptiScaler keeps in
    // NON_PIXEL_SHADER_RESOURCE, and the games it takes for Unreal whatever their executable says.
    const std::string name(exe.begin(), exe.end());
    auto ue = [&](const char* project) {
        return name == std::string(project) + "-win64-shipping.exe" || name == std::string(project) + "-wingdk-shipping.exe";
    };
    for (const char* p : {"returnal", "hellbladegame", "outriders", "medium", "sackboy", "pumpkinjack", "dungeonhaven", "pal7"})
        if (ue(p)) g_game_colour_readable = g_game_motion_readable = true;
    if (ue("avowed")) g_game_colour_readable = true;
    if (name == "observersystemredux.exe") g_game_colour_readable = g_game_motion_readable = true;
    if (name == "gwt.exe" || name == "ff7rebirth_.exe" || name == "soulstice.exe") g_unreal_by_exe = true;
}

// [Hotfix] *ResourceBarrier in OptiScaler.ini beside OptiScaler (auto / absent: not set).
void read_ini_barriers() {
    char ini[MAX_PATH * 4 + 32];
    std::snprintf(ini, sizeof ini, "%s\\OptiScaler.ini", nr::pe::module_folder());
    auto get = [&](const char* key) {   // as OptiScaler's Config::readInt: "0x" hexadecimal, else decimal, the whole value
        char v[64] = {};
        if (nr::u8::profile("Hotfix", key, "", v, sizeof v, ini) >= sizeof v - 1) return -1;   // (cut off: not a value)
        const char* s = v[0] == '+' ? v + 1 : v;
        const bool hex = s == v && s[0] == '0' && (s[1] == 'x' || s[1] == 'X') && s[2];   // ("+0x..": no value, as there)
        const char* digits = hex ? s + 2 : s;
        if (!(*digits >= '0' && *digits <= '9') && !(hex && std::isxdigit(static_cast<unsigned char>(*digits)))) return -1;
        char* end = nullptr;
        const unsigned long n = std::strtoul(digits, &end, hex ? 16 : 10);
        return end && *end == 0 && n <= 0x7fffffffUL ? int(n) : -1;
    };
    g_ini.color = get("ColorResourceBarrier");
    g_ini.depth = get("DepthResourceBarrier");
    g_ini.motion = get("MotionVectorResourceBarrier");   // (OptiScaler's name: its Config.cpp; "MVResourceBarrier" was never one)
    g_ini.exposure = get("ExposureResourceBarrier");
    g_ini.output = get("OutputResourceBarrier");
}

States expected_states() {
    States s;
    const bool unreal = g_ngx_engine.load() == kEngineUnreal || g_unreal_by_exe;
    auto pick = [](int ini, bool game_readable, bool unreal_case, D3D12_RESOURCE_STATES unreal_state,
                   D3D12_RESOURCE_STATES plain) {
        if (ini >= 0) return D3D12_RESOURCE_STATES(ini);
        if (game_readable) return D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        return unreal_case ? unreal_state : plain;
    };
    s.color = pick(g_ini.color, g_game_colour_readable, unreal, D3D12_RESOURCE_STATE_RENDER_TARGET, s.color);
    s.motion = pick(g_ini.motion, g_game_motion_readable, unreal, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, s.motion);
    s.depth = pick(g_ini.depth, false, false, s.depth, s.depth);
    s.exposure = pick(g_ini.exposure, false, false, s.exposure, s.exposure);
    s.output = pick(g_ini.output, false, false, s.output, s.output);
    return s;
}

void transition(ID3D12GraphicsCommandList* cmd, ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    if (!r || from == to) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    cmd->ResourceBarrier(1, &b);
}

// A feature whose create was not seen (made before this module was loaded, or through an entry the hooks do not see):
// taken by what its evaluate carries, as the 0.0.7 route ran NR on every upscaling evaluate of OptiScaler's -
// DLSS-G's back buffer: frame generation; Ray Reconstruction's own inputs: Ray Reconstruction; else SuperSampling (a
// call without a colour and an output is not run on: the frame readers decline it). `has(name)`: the call carries it.
template <class Has> int unseen_feature(Has has) {
    if (has("DLSSG.Backbuffer")) return kFeatureFrameGeneration;
    for (const char* k : {"DLSSD.Color", "DLSSD.DiffuseAlbedo", "DLSSD.SpecularAlbedo", "GBuffer.DiffuseAlbedo",
                          "GBuffer.SpecularAlbedo"})
        if (has(k)) return kFeatureRayReconstruction;
    return kFeatureSuperSampling;
}
const char* feature_name(int f) {
    return f == kFeatureSuperSampling ? "SuperSampling" : f == kFeatureRayReconstruction ? "Ray Reconstruction"
           : f == kFeatureFrameGeneration ? "frame generation" : "another feature";
}

// ---- the game's parameter block --------------------------------------------------------------------------------
// A resource as OptiScaler reads it: Get(ID3D12Resource**), else Get(void**); `as_resource` says which answered.
ID3D12Resource* get_resource(const NVSDK_NGX_Parameter* p, const char* name, bool* as_resource = nullptr) {
    ID3D12Resource* r = nullptr;
    if (p->Get(name, &r) == NVSDK_NGX_Result_Success && r) {
        if (as_resource) *as_resource = true;
        return r;
    }
    void* v = nullptr;
    if (p->Get(name, &v) == NVSDK_NGX_Result_Success && v) {
        if (as_resource) *as_resource = false;
        return static_cast<ID3D12Resource*>(v);
    }
    return nullptr;
}
bool read_uint(const NVSDK_NGX_Parameter* p, const char* name, unsigned& u) {
    if (p->Get(name, &u) == NVSDK_NGX_Result_Success) return true;
    int i = 0;
    if (p->Get(name, &i) != NVSDK_NGX_Result_Success) return false;
    u = unsigned(i);
    return true;
}
unsigned get_uint(const NVSDK_NGX_Parameter* p, const char* name, unsigned fallback = 0) {
    unsigned u = 0;
    return read_uint(p, name, u) ? u : fallback;
}
unsigned motion_base(const NVSDK_NGX_Parameter* p, bool x) {
    unsigned value = 0;
    if (read_uint(p, x ? "DLSS.Input.MV.Subrect.Base.X" : "DLSS.Input.MV.Subrect.Base.Y", value)) return value;
    return get_uint(p, x ? "DLSS.Input.MV.SubrectBase.X" : "DLSS.Input.MV.SubrectBase.Y");
}
bool get_float(const NVSDK_NGX_Parameter* p, const char* name, float* out) {
    float f = 0.f;
    if (p->Get(name, &f) != NVSDK_NGX_Result_Success) return false;
    *out = f;
    return true;
}

// The colour formats the forked OptiScaler took as able to hold linear HDR (DlssNr_Pipeline_Dx12.h), with fix 7 of the
// 0.0.7 OptiScaler route (nr_pe_optifix.cpp): R9G9B9E5 - what RE Engine games such as Resident Evil Requiem hand their
// upscaler - and R32G32B32 typeless are float too. Both styles use this list.
bool float_colour(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        case DXGI_FORMAT_R32G32B32_FLOAT: case DXGI_FORMAT_R11G11B10_FLOAT:
        case DXGI_FORMAT_R9G9B9E5_SHAREDEXP: case DXGI_FORMAT_R32G32B32_TYPELESS:
            return true;
        default:
            return false;
    }
}

// ---- OptiScaler's features --------------------------------------------------------------------------------------
// One layer of the NR chain on one OptiScaler feature: its own model features and surfaces, nothing shared with any
// other layer.
struct LayerState {
    nr::pe::Processing processing = nr::pe::Processing::kRenoDX;
    Feature* nr[2] = {};                    // RenoDX: the model's feature for each placement: 0 after, 1 before
    nr::asi::Wilsjo2Owner* w2[2] = {};      // wilsjo2: its state for each placement
};
void release_layer(LayerState& l) {
    for (Feature*& f : l.nr)
        if (f) { nr::dlssnr::release_d3d12(f); f = nullptr; }
    for (nr::asi::Wilsjo2Owner*& o : l.w2)
        if (o) { nr::asi::wilsjo2_release(o); o = nullptr; }
}

// What the game's DLSS evaluate carries, for NR.
struct Frame {
    ID3D12Resource *color = nullptr, *output = nullptr, *depth = nullptr, *motion = nullptr, *exposure = nullptr;
    bool color_as_resource = true;
    const char* color_key = "Color";
    uint32_t color_x = 0, color_y = 0, render_w = 0, render_h = 0;
    uint32_t subrect_w = 0, subrect_h = 0;   // DLSS.Render.Subrect.Dimensions as given (0: not given)
    uint32_t out_x = 0, out_y = 0, out_w = 0, out_h = 0;
    Rect depth_rect, motion_rect;
    uint32_t flags = 0;
    bool flags_known = false;
    bool reset = false;
    float pre_exposure = 1.0f, exposure_scale = 1.0f, mv_x = 1.0f, mv_y = 1.0f;
};


// [Inspect] HoldFrame: one input of the chosen layer, kept (UNORDERED_ACCESS between uses) and given to it every frame.
struct HoldCopy {
    ID3D12Resource* guides[3] = {};
    Frame input;
    States input_states;
    nr::asi::Wilsjo2Frame w2;
    bool inputs_ready = false;
    uint32_t encoding = 0; float white = 0.f;
    ID3D12Resource* tex = nullptr;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    bool held = false;
    int layer = -1;          // the layer's row the frame was held for (another layer takes a frame of its own)
    ULONGLONG used_ms = 0;   // its last use; a pause alone does not replace the held input
};
// [Inspect] HoldFrame let go: the layer's history starts again at its next run (the fork returns to the live frame
// with a reset), so the held frame does not linger in it. g_lock.
std::set<int> g_hold_released;
bool hold_released(int row) { return g_hold_released.erase(row) != 0; }
// The sizes of a feature's create block (upstream RenoDX dlssnr.hpp, KCD2: an evaluate may carry the render size as
// OutWidth while the create block and the output resource say the display size; the SDK's evaluate helper never
// writes OutWidth): Width / Height and OutWidth / OutHeight, 0 not given.
// extended: OptiScaler.ini [Menu] ExtendedLimits at the create (as_optiscaler_reads; the evaluates read with it).
// out_subrects: DLSS.Enable.Output.Subrects at the create - OptiScaler places the output at DLSS.Output.Subrect.Base only
// when it is on (upscalers/IFeature.cpp); -1 the create not seen (the base taken as given).
struct CreateSizes { uint32_t in_w = 0, in_h = 0, out_w = 0, out_h = 0; bool extended = false; int out_subrects = -1; };
CreateSizes create_sizes(const NVSDK_NGX_Parameter* p) {
    CreateSizes c;
    if (!p) return c;
    unsigned int v = 0;
    if (p->Get("Width", &v) == NVSDK_NGX_Result_Success) c.in_w = v;
    if (p->Get("Height", &v) == NVSDK_NGX_Result_Success) c.in_h = v;
    if (p->Get("OutWidth", &v) == NVSDK_NGX_Result_Success) c.out_w = v;
    if (p->Get("OutHeight", &v) == NVSDK_NGX_Result_Success) c.out_h = v;
    int e = 0;
    c.out_subrects = p->Get("DLSS.Enable.Output.Subrects", &e) == NVSDK_NGX_Result_Success && e != 0 ? 1 : 0;
    return c;
}
// OtterRR (OtterRR.asi) / legacy OpenRR (openrr-amd.asi): DLSS Ray Reconstruction on AMD, an OptiScaler plugin as this
// one, often installed beside it. What NR does for it below changes nothing while it is not loaded.
bool openrr_loaded() {
    return GetModuleHandleW(L"OtterRR.asi") != nullptr || GetModuleHandleW(L"OtterRR-loadlate.asi") != nullptr ||
           GetModuleHandleW(L"openrr-amd.asi") != nullptr || GetModuleHandleW(L"openrr-amd-loadlate.asi") != nullptr;
}
// A feature's create block: its sizes and DLSS.Feature.Create.Flags. With OpenRR loaded it is read before the create
// call (a create OpenRR answers may rewrite the block) and what it lacks then is taken from after the call; without
// OpenRR it is read after the call, as always.
struct CreateBlock { CreateSizes sizes; bool flags_known = false; uint32_t flags = 0; };
CreateBlock read_create_block(const NVSDK_NGX_Parameter* p) {
    CreateBlock b;
    if (!p) return b;
    b.sizes = create_sizes(p);
    int flags = 0;
    if (p->Get("DLSS.Feature.Create.Flags", &flags) == NVSDK_NGX_Result_Success) {
        b.flags = uint32_t(flags);
        b.flags_known = true;
    }
    return b;
}
CreateBlock create_block_before(const NVSDK_NGX_Parameter* p) { return openrr_loaded() ? read_create_block(p) : CreateBlock{}; }
// OptiScaler.ini [Menu] ExtendedLimits = true: OptiScaler takes a create block's sizes as given (read every 5 s)
bool optiscaler_extended_limits() {   // (at a feature's create only: a lock, the file read again after 5 s)
    static std::mutex lock;
    static bool on = false;
    static ULONGLONG read = 0;
    std::lock_guard<std::mutex> guard(lock);
    const ULONGLONG now = GetTickCount64();
    if (!read || now - read >= 5000) {
        char path[MAX_PATH * 4 + 32];
        std::snprintf(path, sizeof path, "%s\\OptiScaler.ini", nr::pe::module_folder());
        char v[16] = {};
        nr::u8::profile("Menu", "ExtendedLimits", "", v, sizeof v, path);
        on = _stricmp(v, "true") == 0;
        read = now;
    }
    return on;
}
// A feature's create sizes as OptiScaler reads them (upscalers/IFeature.cpp SetInitParameters, nightly-20261127), so
// that NR's sizes are those of the feature OptiScaler made: with an output size given, a value outside 20..16384 is not
// given, and - unless OptiScaler.ini [Menu] ExtendedLimits = true - each axis's larger value is the output's and the
// smaller one the render size. (A game that hands CreateFeature the block GetOptimalSettings filled gives Width / Height
// the display's and OutWidth / OutHeight the render's.) Said in the log when they came the other way round.
void as_optiscaler_reads(CreateSizes& c) {
    c.extended = optiscaler_extended_limits();
    if (!c.out_w || !c.out_h) return;
    const auto range = [](uint32_t& v) { if (v > 16384 || v < 20) v = 0; };
    range(c.in_w); range(c.in_h); range(c.out_w); range(c.out_h);
    if (c.extended) return;
    const CreateSizes given = c;
    c.in_w = std::min(given.in_w, given.out_w); c.out_w = std::max(given.in_w, given.out_w);
    c.in_h = std::min(given.in_h, given.out_h); c.out_h = std::max(given.in_h, given.out_h);
    static std::atomic<int> said{0};
    if ((given.in_w > given.out_w || given.in_h > given.out_h) && said.fetch_add(1, std::memory_order_relaxed) < 8)
        log("[nr] a feature's create block gives Width x Height %ux%u and OutWidth x OutHeight %ux%u: read as OptiScaler "
            "reads it, render %ux%u, output %ux%u", given.in_w, given.in_h, given.out_w, given.out_h, c.in_w, c.in_h,
            c.out_w, c.out_h);
}
void create_block_after(CreateBlock& b, const NVSDK_NGX_Parameter* p) {
    const CreateBlock a = read_create_block(p);
    if (!b.sizes.in_w) b.sizes.in_w = a.sizes.in_w;
    if (!b.sizes.in_h) b.sizes.in_h = a.sizes.in_h;
    if (!b.sizes.out_w) b.sizes.out_w = a.sizes.out_w;
    if (!b.sizes.out_h) b.sizes.out_h = a.sizes.out_h;
    if (!b.flags_known) { b.flags = a.flags; b.flags_known = a.flags_known; }
    if (b.sizes.out_subrects <= 0) b.sizes.out_subrects = a.sizes.out_subrects;
    as_optiscaler_reads(b.sizes);
}
// An evaluate's render size without DLSS.Render.Subrect.Dimensions, as OptiScaler takes it (upscalers/IFeature.cpp
// GetRenderResolution): its Width x Height when its Width is below its OutWidth (no OutWidth given: below the create's
// render width), else the create's render size; the create's not known: its Width x Height, else the colour's.
void evaluate_render_size(const NVSDK_NGX_Parameter* p, const CreateSizes& c, uint32_t colour_w, uint32_t colour_h,
                          uint32_t* w, uint32_t* h) {
    unsigned int ew = 0, eh = 0, ow = 0, oh = 0;
    const bool in = p->Get("Width", &ew) == NVSDK_NGX_Result_Success && p->Get("Height", &eh) == NVSDK_NGX_Result_Success &&
                    ew && eh;
    const bool out = p->Get("OutWidth", &ow) == NVSDK_NGX_Result_Success && p->Get("OutHeight", &oh) == NVSDK_NGX_Result_Success &&
                     ow && oh;
    if (c.in_w && c.in_h) {
        const bool own = in && (out ? ew < ow : ew < c.in_w);
        *w = own ? ew : c.in_w;
        *h = own ? eh : c.in_h;
        return;
    }
    // (the create not seen: its pair read as a create's, the smaller one the render size)
    if (in && out && !c.extended && (ew > ow || eh > oh)) { *w = std::min(ew, ow); *h = std::min(eh, oh); return; }
    *w = in ? ew : colour_w;
    *h = in ? eh : colour_h;
}
// NROutputRect: Auto uses create, then evaluate, then resource size. Declared uses evaluate then resource;
// Resource uses the allocation. Auto logs a disagreement between the create and evaluate sizes.
uint32_t output_rect_mode();
void output_size(const NVSDK_NGX_Parameter* p, const CreateSizes& c, uint32_t res_w, uint32_t res_h, uint32_t* w,
                 uint32_t* h) {
    unsigned int ew = 0, eh = 0;
    p->Get("OutWidth", &ew);
    p->Get("OutHeight", &eh);
    const uint32_t mode = output_rect_mode();
    if (mode == 2) { *w = res_w; *h = res_h; return; }
    if (mode == 1) {
        // Declared: the evaluate's OutWidth x OutHeight - an output size where OptiScaler takes one (above the evaluate's
        // Width: upscalers/IFeature.cpp GetRenderResolution). Not above it, the block carries the render size there (a
        // game reusing the block GetOptimalSettings filled) and the output is the feature's as OptiScaler made it - the
        // create's (as_optiscaler_reads) - else the resource's. [Menu] ExtendedLimits = true: as given.
        unsigned int iw = 0, ih = 0;   // (each axis the evaluate gives: one below Width / Height rules the pair out)
        const bool gw = p->Get("Width", &iw) == NVSDK_NGX_Result_Success && iw, gh = p->Get("Height", &ih) == NVSDK_NGX_Result_Success && ih;
        if ((ew || eh) && ((gw && ew && iw > ew) || (gh && eh && ih > eh)) && !c.extended) {
            static std::atomic<int> said{0};
            if (said.fetch_add(1, std::memory_order_relaxed) < 4)
                log("[nr] the game's evaluate gives Width x Height %ux%u above OutWidth x OutHeight %ux%u: read as OptiScaler "
                    "reads it, the output is %ux%u", iw, ih, ew, eh, c.out_w ? c.out_w : res_w, c.out_h ? c.out_h : res_h);
            // (the create not seen: the larger of the evaluate's pair, as a create's is read)
            const uint32_t pw = std::max<uint32_t>(iw, ew), ph = std::max<uint32_t>(ih, eh);
            ew = c.out_w ? c.out_w : pw;
            eh = c.out_h ? c.out_h : ph;
        }
        *w = ew ? ew : res_w;
        *h = eh ? eh : res_h;
        return;
    }
    if (c.out_w && c.out_h) {
        *w = c.out_w; *h = c.out_h;
        static int said = 0;
        if ((ew || eh) && (ew != c.out_w || eh != c.out_h) && said < 4) {
            ++said;
            log("[nr] the game's evaluate says its output is %ux%u, its create said %ux%u: the create's is taken (the "
                "output resource is %ux%u)", ew, eh, c.out_w, c.out_h, res_w, res_h);
        }
    } else {
        *w = ew ? ew : res_w;
        *h = eh ? eh : res_h;
    }
}

struct Tracked {
    int feature = -1;              // NVSDK_NGX_Feature; -1 not seen at create
    bool flags_known = false;
    uint32_t flags = 0;            // DLSS.Feature.Create.Flags
    CreateSizes create;            // its create block's sizes
    std::map<int, LayerState> layers;   // by layer number ([LayerN]; 0 the one layer of a file without any)
    uint64_t chain_version = 0;         // the chain the layers were last matched against
    ID3D12Resource* copy = nullptr;            // before the upscaler: the colour's region NR runs on
    D3D12_RESOURCE_STATES copy_state = D3D12_RESOURCE_STATE_COMMON;
    // (a dynamic resolution) the region's size the copy was last used at, and whether it has moved: then the copy is made
    // at the colour's allocation (every region fits) instead of at each region's size
    uint32_t copy_w = 0, copy_h = 0;
    bool copy_drs = false;
    ID3D12Resource* mirror = nullptr;          // before the upscaler: the colour as the game made it, NR's answer in its
    D3D12_RESOURCE_STATES mirror_state = D3D12_RESOURCE_STATE_COMMON;   // region - handed to the upscaler
    ID3D12Resource* out_copy = nullptr;        // after the upscaler, for an output subrect: its region
    D3D12_RESOURCE_STATES out_copy_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;   // UNORDERED_ACCESS between uses
    // [Inspect]: the output before and after the compared layers (NON_PIXEL_SHADER_RESOURCE between uses)
    ID3D12Resource* inspect_off = nullptr;
    ID3D12Resource* inspect_on = nullptr;
    D3D12_RESOURCE_STATES inspect_off_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                          inspect_on_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    HoldCopy hold;                             // [Inspect] HoldFrame: the chosen layer's input, held
    uint64_t evaluates = 0;
    bool said = false;
};
std::mutex g_lock;
std::unordered_map<uint32_t, Tracked> g_features;

using PFN_Create = NVSDK_NGX_Result(NR_NGX_MSABI*)(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature,
                                                  NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
using PFN_Evaluate = NVSDK_NGX_Result(NR_NGX_MSABI*)(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*,
                                                    NVSDK_NGX_Parameter*, void*);
using PFN_Release = NVSDK_NGX_Result(NR_NGX_MSABI*)(NVSDK_NGX_Handle*);
using PFN_InitProjectId = NVSDK_NGX_Result(NR_NGX_MSABI*)(const char*, int, const char*, const wchar_t*,
                                                         ID3D12Device*, uintptr_t, uintptr_t);
PFN_Create real_create = nullptr;
PFN_Evaluate real_evaluate = nullptr;
PFN_Release real_release = nullptr;
PFN_InitProjectId real_init_project_id = nullptr, real_init_with_project_id = nullptr;

// Our textures are retired, not released: the GPU may still read one for a frame in flight, in a command list the game
// has not even submitted yet. Released once 64 more evaluates went by AND 2 s passed (under g_lock; the evaluates are
// the clock, not the releases: OptiScaler releasing many features at once would otherwise run the count out at once).
nr::gpu::Uses g_d12_uses, g_native_uses;
struct RetiredResource {
    uint64_t at;
    ULONGLONG ms;
    ID3D12Resource* r;
    nr::gpu::Uses uses;
};
std::vector<RetiredResource> g_retired_resources;
uint64_t g_evaluate_clock = 0;

void free_retired_resources() {
    const ULONGLONG now = GetTickCount64();
    g_retired_resources.erase(std::remove_if(g_retired_resources.begin(), g_retired_resources.end(),
                                             [now](const RetiredResource& e) {
                                                 if (e.at > g_evaluate_clock || e.ms > now || !e.uses.ready()) return false;
                                                 e.r->Release();
                                                 return true;
                                             }),
                              g_retired_resources.end());
}

// The clock of both retired lists (ours and the wilsjo2 style's): every evaluate and every Present of the Present path.
void tick_retired() {
    g_d12_uses.touch();
    ++g_evaluate_clock;
    if (!g_retired_resources.empty()) free_retired_resources();
    nr::asi::wilsjo2_tick();
}

void release_resource(ID3D12Resource*& r) {
    if (r) g_retired_resources.push_back({g_evaluate_clock + 64, GetTickCount64() + 2000, r, g_d12_uses});
    r = nullptr;
}

void forget(Tracked& t) {
    for (auto& [n, l] : t.layers) release_layer(l);
    t.layers.clear();
    release_resource(t.copy);
    release_resource(t.mirror);
    release_resource(t.out_copy);
    release_resource(t.inspect_off);
    release_resource(t.inspect_on);
    release_resource(t.hold.tex);
    for (auto& r : t.hold.guides) release_resource(r);
    t.hold.inputs_ready = false;
    if (t.hold.held) g_hold_released.insert(t.hold.layer);
    t.hold.held = false;
}

NVSDK_NGX_Result NR_NGX_MSABI hk_create(ID3D12GraphicsCommandList* cmd, NVSDK_NGX_Feature feature,
                                        NVSDK_NGX_Parameter* p, NVSDK_NGX_Handle** out) {
    CreateBlock block = create_block_before(p);
    // OpenRR's record flag, when it is there (Direct): before the create, which OpenRR may answer by recording already
    nr::pe::d3d12_direct::refresh_peer();
    const NVSDK_NGX_Result r = real_create(cmd, feature, p, out);
    if (r == NVSDK_NGX_Result_Success && out && *out) {
        create_block_after(block, p);
        std::lock_guard<std::mutex> guard(g_lock);
        Tracked& t = g_features[(*out)->Id];
        forget(t);
        t = Tracked{};
        t.feature = int(feature);
        t.create = block.sizes;
        t.flags = block.flags;
        t.flags_known = block.flags_known;
        log("[nr] OptiScaler feature %u made: NGX feature %d, flags 0x%x%s", (*out)->Id, int(feature), t.flags,
            t.flags_known ? "" : " (not given)");
    }
    return r;
}

NVSDK_NGX_Result NR_NGX_MSABI hk_release(NVSDK_NGX_Handle* h) {
    if (h) {
        std::lock_guard<std::mutex> guard(g_lock);
        auto it = g_features.find(h->Id);
        if (it != g_features.end()) {
            forget(it->second);
            g_features.erase(it);
        }
    }
    return real_release(h);
}

NVSDK_NGX_Result NR_NGX_MSABI hk_init_project_id(const char* project, int engine, const char* version,
                                                 const wchar_t* path, ID3D12Device* device, uintptr_t a, uintptr_t b) {
    g_ngx_engine.store(engine);
    return real_init_project_id(project, engine, version, path, device, a, b);
}
NVSDK_NGX_Result NR_NGX_MSABI hk_init_with_project_id(const char* project, int engine, const char* version,
                                                      const wchar_t* path, ID3D12Device* device, uintptr_t a,
                                                      uintptr_t b) {
    g_ngx_engine.store(engine);
    return real_init_with_project_id(project, engine, version, path, device, a, b);
}

// [RenoDX] for the placement (NRHookPoint), re-read when the file changes.
// ---- the NR chain ([LayerN] in dlssnr-amd.ini, nr_pe_config.hpp) ----------------------------------------------------
// The enabled layers as this frame runs them, re-read when the file changes (at once after NR Control saved it).
struct Layer {
    nr::pe::LayerConfig cfg;
    nr::wilsjo2::Settings w2;          // a wilsjo2 layer's settings, parsed from its keys
    int network = -1;                  // its Network (nr::NetworkChoice); -1: [Network] Model
};
// A layer's row in NR Control's status. The one layer of a file without [LayerN] is its Layer 1, as NR Control shows it.
int row_number(const Layer& l) { return std::max(l.cfg.number, 1); }
struct Chain {
    uint32_t output_rect = 1;
    uint64_t version = 0;
    std::vector<Layer> layers;         // enabled, by number
    nr::pe::InspectConfig inspect;     // [Inspect]: NR Control's comparison
    nr::pe::HudFixConfig hud;          // [HudFix]
};
namespace pace { void configure(bool anti_latency, bool pacing); }
// Under g_lock. A snapshot: an evaluate keeps the chain it started with while it lets go of the lock.
std::shared_ptr<const Chain> chain_now() {
    static nr::pe::ChainFile file;
    static nr::pe::ChainConfig config = [] {   // no file: one RenoDX layer at its defaults
        nr::pe::ChainConfig c;
        c.layers.emplace_back();
        return c;
    }();
    static std::shared_ptr<const Chain> current;
    static bool last_vk_standalone = false;
    const bool vk_standalone = g_vk_standalone.load(std::memory_order_acquire);
    const bool standalone = g_standalone.load(std::memory_order_acquire);
    if (!file.poll(nr::u8::ini_file(nr::pe::module_folder()), config) && current && vk_standalone == last_vk_standalone)
        return current;
    last_vk_standalone = vk_standalone;
    if (standalone) {
        for (nr::pe::LayerConfig& lc : config.layers) {
            lc.placement = nr::pe::Placement::kPresent;
            if (lc.processing == nr::pe::Processing::kRenoDX) {
                lc.renodx.values.present_guides = 2u;
                lc.renodx.values.frame_reuse = false;
            }
        }
    }
    auto next = std::make_shared<Chain>();
    Chain& chain = *next;
    chain.version = current ? current->version : 0;
    std::string said;
    for (const nr::pe::LayerConfig& l : config.layers) {
        if (!l.enabled) continue;
        Layer x{l, {}, -1};
        if (l.processing == nr::pe::Processing::kWilsjo2) {
            x.w2 = nr::asi::wilsjo2_settings(l);
            if (standalone) x.w2.frame_reuse = false;
            if (config.inspect.layer == std::max(l.number, 1)) {   // [Inspect]'s debug views, of the layer it chose
                x.w2.debug_view = config.inspect.debug_view;
                x.w2.show_skin_mask = config.inspect.skin_mask;
            }
        } else if (config.inspect.layer == std::max(l.number, 1)) {
            x.cfg.renodx.values.debug_view = config.inspect.debug_view;
        }
        if (!l.network.empty()) {
            x.network = nr::network_choice(l.network);
            if (x.network < 0) log("[nr] dlssnr-amd.ini [Layer%d] Network = %s not known; [Network] Model", l.number,
                                   l.network.c_str());
        }
        char one[96];
        std::snprintf(one, sizeof one, "%s%d %s %s%s%s", said.empty() ? "" : ", ", l.number,
                      nr::pe::processing_name(l.processing), nr::pe::placement_name(l.placement),
                      x.network >= 0 ? " " : "", x.network >= 0 ? nr::network_codename(x.network) : "");
        said += one;
        chain.layers.push_back(std::move(x));
    }
    chain.inspect = config.inspect;
    chain.hud = config.hud;
    {   // Anti-Latency ([AntiLatency]) and even frame pacing (a layer with unidirectional, unsplit frame reuse and its pacing on)
        bool pacing = false;
        for (const Layer& l : chain.layers) {
            if (l.cfg.processing == nr::pe::Processing::kWilsjo2)
                pacing |= l.w2.frame_reuse && nr::frame_reuse::mode_whole(l.w2.frame_reuse_mode) && l.w2.frame_reuse_pacing;
            else {
                const auto& v = l.cfg.renodx.values;
                pacing |= v.frame_reuse && nr::frame_reuse::mode_whole(v.frame_reuse_mode) && v.frame_reuse_pacing;
            }
        }
        // DXGI standalone skips kDetourPresent/kDetourPresent1 (Present runs through NR Control's DXGI hook), so
        // Anti-Latency cannot observe game-level Present/signal/limiter there; keep pace disabled on DXGI standalone
        // and allow it on Vulkan standalone (where hk_queue_present drives pace::frame_end(2)/take/limiter(2)).
        const bool allow_al = !standalone || vk_standalone;
        pace::configure(allow_al && config.anti_latency.enabled, allow_al && pacing);
    }
    chain.output_rect = config.output_rect;
    ++chain.version;
    std::vector<int> numbers;
    for (const Layer& l : chain.layers) numbers.push_back(row_number(l));
    // [Inspect]'s debug view (or skin mask) of a layer shows that layer's own picture: the layers that run after it
    // (later placements, then higher numbers at its own) are left out meanwhile - they would work on the debug picture
    struct Back { int row; uint32_t processing, placement; };
    std::vector<Back> held_back;
    if (config.inspect.layer > 0 && (config.inspect.debug_view || config.inspect.skin_mask)) {
        const auto order = [](const Layer& l) {
            const int p = l.cfg.placement == nr::pe::Placement::kBefore ? 0 : l.cfg.placement == nr::pe::Placement::kAfter ? 1 : 2;
            return p * 1000 + row_number(l);
        };
        const auto chosen = std::find_if(chain.layers.begin(), chain.layers.end(),
                                         [&](const Layer& l) { return row_number(l) == config.inspect.layer; });
        if (chosen != chain.layers.end()) {
            const int at = order(*chosen);
            std::vector<Layer> kept;
            for (Layer& l : chain.layers) {
                if (order(l) > at)
                    held_back.push_back({row_number(l), l.cfg.processing == nr::pe::Processing::kWilsjo2 ? 1u : 0u,
                                         l.cfg.placement == nr::pe::Placement::kBefore ? 1u
                                         : l.cfg.placement == nr::pe::Placement::kPresent ? 2u : 0u});
                else kept.push_back(std::move(l));
            }
            chain.layers = std::move(kept);
        }
    }
    nr::pe::control::chain_layers(numbers);
    for (const Back& b : held_back) {
        char note[96];
        std::snprintf(note, sizeof note, "not run while Layer %d's debug view is shown", config.inspect.layer);
        nr::pe::control::layer_ran(b.row, b.processing, b.placement, 3, note);
    }
    // A layer that went, or runs another processing, placement or network now: its costs are measured anew
    if (current)
        for (const Layer& was : current->layers) {
            const auto now = std::find_if(chain.layers.begin(), chain.layers.end(),
                                          [&](const Layer& l) { return row_number(l) == row_number(was); });
            if (now != chain.layers.end() && now->cfg.processing == was.cfg.processing &&
                now->cfg.placement == was.cfg.placement && now->network == was.network)
                continue;
            nr::dlssnr::layer_changed(row_number(was));
            nr::pe::control::layer_changed(row_number(was));
        }
    nr::pe::events::note(nr::pe::events::kSettings, "NR%s: %s",
                         config.layered ? "" : " (one layer, from [RenoDX] / [wilsjo2])", said.empty() ? "no layer enabled" : said.c_str());
    current = next;
    return current;
}
uint32_t output_rect_mode() { return chain_now()->output_rect; }


// The feature's layer states against the chain: a layer gone, disabled or of another processing now lets go of its own.
void match_layers(Tracked& t, const Chain& chain) {
    if (t.chain_version == chain.version) return;
    t.chain_version = chain.version;
    for (auto it = t.layers.begin(); it != t.layers.end();) {
        const auto keep = std::find_if(chain.layers.begin(), chain.layers.end(), [&](const Layer& l) {
            return l.cfg.number == it->first && l.cfg.processing == it->second.processing;
        });
        if (keep != chain.layers.end()) { ++it; continue; }
        release_layer(it->second);
        it = t.layers.erase(it);
    }
}

// NR Control's row of a layer: where it runs this frame, or why it does not (nr::control::LayerStatus).
void layer_note(const Layer& l, uint32_t placement, uint32_t state, const char* note) {
    nr::pe::control::layer_ran(row_number(l), l.cfg.processing == nr::pe::Processing::kWilsjo2 ? 1u : 0u, placement, state,
                               note);
}
uint64_t layer_begin(const Layer& l, uint32_t placement) {
    return nr::pe::control::layer_begin(row_number(l), l.cfg.processing == nr::pe::Processing::kWilsjo2 ? 1u : 0u, placement);
}
void layer_end_unrecorded(const Layer& l, uint32_t placement, uint64_t seq, const char* note) {
    nr::pe::control::layer_end_unrecorded(row_number(l), l.cfg.processing == nr::pe::Processing::kWilsjo2 ? 1u : 0u, placement,
                                          seq, note);
}

// A layer after the upscaler on an output it cannot write in place, when no copy of ours could be made (its format
// has no writable twin, or no video memory): it does not run that frame and NR Control says why - nothing in its place.
void copy_refused(const Layer& l, DXGI_FORMAT format, uint32_t w, uint32_t h) {
    static DXGI_FORMAT said = DXGI_FORMAT_UNKNOWN;
    if (said != format) {
        said = format;
        log("[nr] after the upscaler: a writable copy of the output (DXGI format %d, %ux%u) could not be made; the layer "
            "does not run on these frames", int(format), w, h);
    }
    layer_note(l, 0, 3, "a writable copy of the output could not be made");
}

void skip_before_layers(const std::vector<const Layer*>& before, bool nr_on, const char* note) {
    for (const Layer* l : before) {
        if (l->cfg.processing == nr::pe::Processing::kWilsjo2 && !nr_on) continue;
        layer_note(*l, 1u, 3u, note);
    }
}

LayerState& layer_state(Tracked& t, const Layer& l) {
    LayerState& s = t.layers[l.cfg.number];
    s.processing = l.cfg.processing;
    return s;
}

// A same-format texture NR runs on (UNORDERED_ACCESS), made again when the format or size changes.
bool ensure_texture(ID3D12Device* device, ID3D12Resource*& tex, D3D12_RESOURCE_STATES& state, DXGI_FORMAT format,
                    uint32_t w, uint32_t h) {
    if (tex) {
        const D3D12_RESOURCE_DESC d = tex->GetDesc();
        if (d.Format == format && d.Width == w && d.Height == h) return true;
        release_resource(tex);
    }
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w; d.Height = h; d.DepthOrArraySize = 1; d.MipLevels = 1;
    d.Format = format; d.SampleDesc.Count = 1;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (test_fault("d12_resource") ||
        FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                               nullptr, IID_PPV_ARGS(&tex)))) {
        tex = nullptr;
        return false;
    }
    nr::vram::track_d3d12(device, tex, nr::vram::kCopies);
    state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    return true;
}

// A typed format the resource can be written in (an sRGB format cannot be a UAV).
DXGI_FORMAT writable(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8X8_UNORM;
        default: return f;
    }
}

// A texture of `source`'s own description - size, format and flags (with unordered access added when `want_uav`, the
// source's own flags otherwise; without deny-shader-resource), one mip - in COPY_DEST: what the upscaler is handed before
// it, as the forked OptiScaler of 0.0.7 hands it (DlssNr_Dx12::CreateBufferResource). A texture of another size and
// flags handed in the colour's place (the region at base 0) ended a game with FSR 4 on Windows at the first frame. False
// when `source` is not a plain 2D texture, `want_uav` is requested on an sRGB format (no UAV), or it cannot be made.
bool ensure_mirror(ID3D12Device* device, ID3D12Resource*& tex, D3D12_RESOURCE_STATES& state, ID3D12Resource* source,
                   bool want_uav = true) {
    D3D12_RESOURCE_DESC d = source->GetDesc();
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.SampleDesc.Count != 1 || d.DepthOrArraySize != 1)
        return false;
    if (want_uav && d.Format != writable(d.Format)) return false;
    d.MipLevels = 1;
    d.Alignment = 0;
    d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    d.Flags = (want_uav ? (d.Flags | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) : d.Flags) &
              ~D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
    if (tex) {
        const D3D12_RESOURCE_DESC h = tex->GetDesc();
        if (h.Width == d.Width && h.Height == d.Height && h.Format == d.Format && h.Flags == d.Flags) return true;
        release_resource(tex);
    }
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    if (test_fault("d12_resource") ||
        FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                               IID_PPV_ARGS(&tex)))) {
        tex = nullptr;
        return false;
    }
    nr::vram::track_d3d12(device, tex, nr::vram::kCopies);
    state = D3D12_RESOURCE_STATE_COPY_DEST;
    return true;
}

bool rect_fits(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint64_t tw, uint32_t th) {
    return w && h && x < tw && y < th && w <= tw - x && h <= th - y;
}

void copy_region(ID3D12GraphicsCommandList* cmd, ID3D12Resource* dst, uint32_t dx, uint32_t dy, ID3D12Resource* src,
                 uint32_t sx, uint32_t sy, uint32_t w, uint32_t h) {
    D3D12_TEXTURE_COPY_LOCATION d{}, s{};
    d.pResource = dst; d.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    s.pResource = src; s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    const D3D12_BOX box{sx, sy, 0, sx + w, sy + h, 1};
    cmd->CopyTextureRegion(&d, dx, dy, 0, &s, &box);
}


bool reuse_needs_vectors_only();
bool fit_guide(Rect& r, uint32_t w, uint32_t h) {
    if (r.x >= w || r.y >= h || !r.width || !r.height) return false;
    r.width = std::min(r.width, w - r.x);
    r.height = std::min(r.height, h - r.y);
    return true;
}

bool read_frame(const NVSDK_NGX_Parameter* p, const Tracked& t, Frame& f) {
    // DLSS-D (Ray Reconstruction) blocks may name them DLSSD.*, as the forked OptiScaler reads them.
    f.color = get_resource(p, "Color", &f.color_as_resource);
    if (!f.color && (f.color = get_resource(p, "DLSSD.Color", &f.color_as_resource))) f.color_key = "DLSSD.Color";
    f.output = get_resource(p, "Output");
    if (!f.output) f.output = get_resource(p, "DLSSD.Output");
    f.depth = get_resource(p, "Depth");
    if (!f.depth) f.depth = get_resource(p, "DLSSD.Depth");
    f.motion = get_resource(p, "MotionVectors");
    if (!f.motion) f.motion = get_resource(p, "DLSSD.MotionVectors");
    f.exposure = get_resource(p, "ExposureTexture");
    if (!f.color || !f.output || !f.motion || (!f.depth && !reuse_needs_vectors_only())) return false;
    f.flags_known = t.flags_known;
    f.flags = t.flags;
    if (!f.flags_known) {
        int flags = 0;
        if (p->Get("DLSS.Feature.Create.Flags", &flags) == NVSDK_NGX_Result_Success) {
            f.flags = uint32_t(flags);
            f.flags_known = true;
        }
    }
    const D3D12_RESOURCE_DESC cd = f.color->GetDesc(), od = f.output->GetDesc();
    f.render_w = f.subrect_w = get_uint(p, "DLSS.Render.Subrect.Dimensions.Width");
    f.render_h = f.subrect_h = get_uint(p, "DLSS.Render.Subrect.Dimensions.Height");
    if (!f.render_w || !f.render_h)   // as OptiScaler takes it: the evaluate's Width / Height or the create's render size
        evaluate_render_size(p, t.create, uint32_t(cd.Width), cd.Height, &f.render_w, &f.render_h);
    f.color_x = get_uint(p, "DLSS.Input.Color.Subrect.Base.X");
    f.color_y = get_uint(p, "DLSS.Input.Color.Subrect.Base.Y");
    const uint32_t cw = uint32_t(cd.Width), ch = cd.Height;
    if (!cw || !ch) return false;
    // (the output's base only where the create turned output subrects on, as OptiScaler places it; create not seen: given)
    f.out_x = t.create.out_subrects != 0 ? get_uint(p, "DLSS.Output.Subrect.Base.X") : 0;
    f.out_y = t.create.out_subrects != 0 ? get_uint(p, "DLSS.Output.Subrect.Base.Y") : 0;
    output_size(p, t.create, uint32_t(od.Width), od.Height, &f.out_w, &f.out_h);
    if (!f.out_w || !f.out_h) { f.out_w = uint32_t(od.Width); f.out_h = od.Height; }
    // a region that does not fit the resource: clamped to it
    if (f.out_x >= od.Width || f.out_y >= od.Height) { f.out_x = f.out_y = 0; }
    f.out_w = std::min<uint32_t>(f.out_w, uint32_t(od.Width) - f.out_x);
    f.out_h = std::min<uint32_t>(f.out_h, od.Height - f.out_y);
    // The guides as the forked OptiScaler gave them to NR: depth at the render extent from its own base, the motion
    // vectors from theirs at the render extent, or at the output's when the game says they are at display size.
    f.depth_rect = {get_uint(p, "DLSS.Input.Depth.Subrect.Base.X"), get_uint(p, "DLSS.Input.Depth.Subrect.Base.Y"),
                    f.render_w, f.render_h};
    const bool low_res_mv = !f.flags_known || (f.flags & kFlagMvLowRes) != 0;
    f.motion_rect = {motion_base(p, true), motion_base(p, false),
                     low_res_mv ? f.render_w : f.out_w, low_res_mv ? f.render_h : f.out_h};
    if (f.depth) {
        const auto d = f.depth->GetDesc();
        if (!fit_guide(f.depth_rect, uint32_t(d.Width), d.Height)) return false;
    }
    if (f.motion) {
        const auto d = f.motion->GetDesc();
        if (!fit_guide(f.motion_rect, uint32_t(d.Width), d.Height)) return false;
    }
    f.reset = get_uint(p, "Reset") != 0;
    if (!get_float(p, "DLSS.Pre.Exposure", &f.pre_exposure) || !(f.pre_exposure > 1e-6f) || !std::isfinite(f.pre_exposure)) f.pre_exposure = 1.0f;
    if (!get_float(p, "DLSS.Exposure.Scale", &f.exposure_scale) || !(f.exposure_scale > 0.0f) || !std::isfinite(f.exposure_scale)) f.exposure_scale = 1.0f;
    if (!get_float(p, "MV.Scale.X", &f.mv_x) || !std::isfinite(f.mv_x) || f.mv_x == 0.0f) f.mv_x = 1.0f;
    if (!get_float(p, "MV.Scale.Y", &f.mv_y) || !std::isfinite(f.mv_y) || f.mv_y == 0.0f) f.mv_y = 1.0f;
    return true;
}

// A RenoDX layer on `target` (UNORDERED_ACCESS, in place), as the OptiScaler route's RenoDX-style option runs it, with
// the layer's own settings.
// ---- [Inspect] on the D3D12 route ------------------------------------------------------------------------------------
// The layers of one placement compared: [*a, *b] of `runs`. Layer 0: all of them, when this placement is the last
// that runs (`final_here`) - with ApplyModel off at every placement (no layer's answer anywhere); Layer N: layer N
// alone, wherever it runs.
bool inspect_span(const nr::pe::InspectConfig& ic, const std::vector<const Layer*>& runs, bool final_here, size_t* a,
                  size_t* b) {
    if (!(ic.compare || !ic.apply_model) || runs.empty()) return false;
    if (ic.layer == 0) {
        if (!final_here && ic.apply_model) return false;
        *a = 0; *b = runs.size() - 1;
        return true;
    }
    for (size_t i = 0; i < runs.size(); ++i)
        if (row_number(*runs[i]) == ic.layer) { *a = *b = i; return true; }
    return false;
}
// The comparison's frame formats: what its shader can store (no sRGB, no shared exponent); said once otherwise.
bool inspect_format(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        case DXGI_FORMAT_R11G11B10_FLOAT:
        case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            return true;
        default: {
            static DXGI_FORMAT said = DXGI_FORMAT_UNKNOWN;
            if (said != f) { said = f; log("[nr] NR comparison: frames in DXGI format %d cannot be shown in it", int(f)); }
            return false;
        }
    }
}
// `frame` (UNORDERED_ACCESS, whole) copied into `tex` (made in its format and size; NON_PIXEL_SHADER_RESOURCE after).
bool inspect_copy(ID3D12GraphicsCommandList* cmd, ID3D12Device* device, ID3D12Resource*& tex, D3D12_RESOURCE_STATES& st,
                  ID3D12Resource* frame) {
    const D3D12_RESOURCE_DESC d = frame->GetDesc();
    if (!ensure_texture(device, tex, st, d.Format, uint32_t(d.Width), d.Height)) return false;
    transition(cmd, frame, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    transition(cmd, tex, st, D3D12_RESOURCE_STATE_COPY_DEST);
    cmd->CopyResource(tex, frame);
    transition(cmd, frame, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    transition(cmd, tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    st = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    return true;
}
// After the compared layers: `frame` (UNORDERED_ACCESS) shown as [Inspect] asks - the frame before them (ApplyModel
// off), or the comparison of before (`off`, taken by inspect_copy) and now.
void inspect_show(ID3D12GraphicsCommandList* cmd, ID3D12Device* device, const nr::pe::InspectConfig& ic, ID3D12Resource* off,
                  D3D12_RESOURCE_STATES& off_state, ID3D12Resource*& on, D3D12_RESOURCE_STATES& on_state,
                  ID3D12Resource* frame, uint32_t pw = 0, uint32_t ph = 0) {
    if (!off) return;
    D3D12_RESOURCE_DESC d = frame->GetDesc();
    if (pw && ph) { d.Width = pw; d.Height = ph; }   // (a dynamic resolution: the region in our larger copy)
    if (!ic.apply_model) {
        transition(cmd, off, off_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        transition(cmd, frame, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
        cmd->CopyResource(frame, off);
        transition(cmd, frame, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        transition(cmd, off, D3D12_RESOURCE_STATE_COPY_SOURCE, off_state);
        return;
    }
    if (!inspect_copy(cmd, device, on, on_state, frame)) return;
    nr::asi::wilsjo2_inspect(cmd, device, off, on, frame, uint32_t(d.Width), d.Height, ic.compare, ic.split, ic.zoom,
                             ic.swap, true);
}

// [Inspect] HoldFrame, before the chosen layer runs on `frame` (UNORDERED_ACCESS, whole): the first time (or after a
// change of size or format) its input is kept, after that the kept one is put in its place. Off: let go.
void hold_frame(ID3D12GraphicsCommandList* cmd, ID3D12Device* device, const nr::pe::InspectConfig& ic, HoldCopy& h,
                ID3D12Resource* frame, int row) {
    if (!ic.hold) {
        if (h.held) g_hold_released.insert(h.layer);
        h.held = false;
        return;
    }
    const ULONGLONG now = GetTickCount64();
    if (h.held && (h.layer != row)) {   // another layer, or a pause: the old one back to live
        g_hold_released.insert(h.layer);
        h.held = false;
    }
    h.layer = row;
    h.used_ms = now;
    const D3D12_RESOURCE_DESC d = frame->GetDesc();
    if (h.held && h.tex) {
        const D3D12_RESOURCE_DESC k = h.tex->GetDesc();
        if (k.Format != d.Format || k.Width != d.Width || k.Height != d.Height) { g_hold_released.insert(h.layer); h.held = false; }
    }
    if (!h.held) {
        h.inputs_ready = false;
        if (!ensure_texture(device, h.tex, h.state, d.Format, uint32_t(d.Width), d.Height)) return;
        transition(cmd, frame, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        transition(cmd, h.tex, h.state, D3D12_RESOURCE_STATE_COPY_DEST);
        cmd->CopyResource(h.tex, frame);
        transition(cmd, frame, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        transition(cmd, h.tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        h.state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        h.held = true;
        return;
    }
    transition(cmd, h.tex, h.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    transition(cmd, frame, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
    cmd->CopyResource(frame, h.tex);
    transition(cmd, frame, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    transition(cmd, h.tex, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    h.state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
}
// The run index of the layer [Inspect] chose (its Layer), or -1.
long chosen_index(const nr::pe::InspectConfig& ic, const std::vector<const Layer*>& runs) {
    if (ic.layer <= 0) return -1;
    for (size_t i = 0; i < runs.size(); ++i)
        if (row_number(*runs[i]) == ic.layer) return long(i);
    return -1;
}

// Whether a RenoDX layer may read the game's resource where it is (the back buffer at Present, the colour before the
// upscaler) on this device: under vkd3d-proton (the game's own Vulkan images) or on the D3D12 passthrough (its stage
// reads a colour other than the output where it is). The Vulkan bridge copies every resource into a twin of its own -
// there a direct read would only add a twin a back buffer, so the copies stay.
bool d12_reads_in_place(ID3D12Device* device) {
    if (!device) return false;
    namespace pt = nr::pe::d3d12_passthrough;
    if (pt::enabled() && pt::canary() == pt::Canary::kHit) return true;
    static std::atomic<ID3D12Device*> asked{nullptr};
    static std::atomic<bool> vkd3d{false};
    if (asked.load() != device) {
        vkd3d = nr::pe::device_handles(device).valid();
        asked = device;
    }
    return vkd3d.load();
}

// `colour`: when given, the picture read from another resource, in NON_PIXEL_SHADER_RESOURCE (the game's colour before the
// upscaler), its answer stored into `target` (UNORDERED_ACCESS); null: `target` in place. True when it evaluated (then
// `target` holds the answer, or the colour where the network did not run).
bool run_renodx(ID3D12GraphicsCommandList* cmd, LayerState& ls, const Layer& layer, int placement, const Frame& f,
                ID3D12Resource* target, uint32_t w, uint32_t h, const States& st, ID3D12Resource* colour = nullptr) {
    ID3D12Device* device = nullptr;
    if (FAILED(cmd->GetDevice(IID_PPV_ARGS(&device))) || !device) return false;
    Feature*& feature = ls.nr[placement];
    if (!feature) {
        int rc = 0;
        feature = nr::dlssnr::create_d3d12(device, cmd, nullptr, w, h, 0, 1, nr::dlssnr::Controls6{}, &rc);
        if (!feature) {
            log("[nr] NR feature could not be made (0x%08X): %s", unsigned(rc), nr::dlssnr::last_error());
            device->Release();
            return false;
        }
    }
    // What the forked OptiScaler's hooks told the model (nr_pe_renodx_route.hpp), from the game's own block: the
    // colour is linear HDR when the game says IsHDR (or asks for AutoExposure, fix 5 of the OptiScaler route) and the
    // output (else the colour) is a float format.
    const DXGI_FORMAT authority = f.output->GetDesc().Format;
    const bool hdr = f.flags_known && (f.flags & (kFlagIsHdr | kFlagAutoExposure)) != 0 && float_colour(authority);
    namespace route = nr::pe::renodx_route;
    route::note_pass(f.flags_known ? f.flags : 0u, f.exposure_scale, f.render_w, f.render_h, f.out_w, f.out_h);
    route::Frame rf;
    rf.before_upscale = placement == 1;
    rf.pre_exposure = f.pre_exposure;
    rf.exposure = f.exposure;
    rf.exposure_state = uint32_t(st.exposure);
    {   // (a dynamic resolution) our copy made for a range of sizes: the picture's extent in it
        const D3D12_RESOURCE_DESC td = target->GetDesc();
        if (!colour && (uint64_t(w) < td.Width || h < td.Height)) { rf.picture_width = w; rf.picture_height = h; }
    }
    route::begin_run(rf);
    route::note_encode(hdr, w, h);
    route::set_direct(colour ? nullptr : target);
    // The guides in the state the model reads them in, as the forked OptiScaler held them for it.
    transition(cmd, f.depth, st.depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (f.motion != f.depth) transition(cmd, f.motion, st.motion, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    {
        route::CallStyle style(true);
        route::CallSettings settings(&layer.cfg.renodx.values);
        route::CallNetwork network(layer.network);
        route::CallLayer number(row_number(layer));
        nr::dlssnr::evaluate_d3d12(cmd, feature, nullptr, colour ? colour : target, f.depth, f.motion, target, w, h, f.depth_rect,
                                   f.motion_rect, (f.flags & kFlagDepthInverted) ? 1 : 0, f.reset || hold_released(row_number(layer)) ? 1 : 0,
                                   nr::dlssnr::Controls6{}, f.mv_x, f.mv_y);
    }
    if (f.motion != f.depth) transition(cmd, f.motion, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, st.motion);
    transition(cmd, f.depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, st.depth);
    route::end_run();
    device->Release();
    return true;
}

// ---- RenoDX's NR screenshot of the final picture -----------------------------------------------------------------
// As the OptiScaler route moves NR to OptiScaler's finished picture while one is armed (nr_pe_optifix.cpp lock_all,
// the fork's FinishedPicture): no NR in the evaluate then, which instead keeps copies of the game's depth and motion
// vectors and what the frame says of them; at the Present (NR Control's D3D12 Present hook, nr_pe_menu.hpp) NR runs on
// the back buffer with them, on a command list of ours on the queue it presents on, until the session has taken the
// pair (nr_pe_session.cpp: a clean finished picture, the third in a row).
struct Late {
    bool armed = false;                          // guides and frame taken at an evaluate since the last Present
    ID3D12Resource *depth = nullptr, *motion = nullptr;
    Frame f;                                     // the evaluate's frame (its resources are not used at the Present)
    Feature* nr = nullptr;
    ID3D12Resource* target = nullptr;            // the back buffer copied here, NR in place, copied back
    D3D12_RESOURCE_STATES target_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    ID3D12Device* device = nullptr;
    ID3D12CommandAllocator* allocators[3] = {};
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    uint64_t fence_value = 0, done_at[3] = {};
    uint32_t slot = 0;
    HANDLE event = nullptr;
};
Late g_late;

bool clone_of(ID3D12Device* device, ID3D12Resource*& clone, ID3D12Resource* source) {
    D3D12_RESOURCE_DESC d = source->GetDesc();
    if (clone) {
        const D3D12_RESOURCE_DESC c = clone->GetDesc();
        if (c.Format == d.Format && c.Width == d.Width && c.Height == d.Height && c.Flags == d.Flags) return true;
        release_resource(clone);
    }
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    d.Alignment = 0;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                               IID_PPV_ARGS(&clone)))) {
        clone = nullptr;
        return false;
    }
    nr::vram::track_d3d12(device, clone, nr::vram::kCopies);
    return true;
}

// The game's depth for the Present layers, read by a shader into a plain R32_FLOAT texture of ours (the bridge's depth
// pass, nr_pe_bridge.hpp DepthCopyD3D12) - not CopyResource of the depth-stencil resource into a depth-stencil twin. That
// copy took the depth's compressed tiles as the declared (guessed) state let the driver treat them: on the AMD Windows
// driver Interleaved, the one Present method that reads the depth, showed ground patches on the fill pyramid's 64-px
// grid that changed from frame to frame (native D3D12 and the bridge alike; Linux / vkd3d-proton fine). A shader read
// goes through the texture unit, which reads compressed depth as it is, as the upscalers read it.
// One pass per device it was built for (a second device: built again).
struct GuideDepth {
    ID3D12Device* device = nullptr;
    std::unique_ptr<nr::pe::bridge::DepthCopyD3D12> pass;
    bool said = false;
};
GuideDepth g_guide_depth;
bool depth_read_only(D3D12_RESOURCE_STATES s) {
    const auto kReads = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_INDEX_BUFFER |
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                        D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT | D3D12_RESOURCE_STATE_COPY_SOURCE |
                        D3D12_RESOURCE_STATE_DEPTH_READ;
    return s != D3D12_RESOURCE_STATE_COMMON && (s & ~kReads) == 0;
}
// Our R32_FLOAT twin of the game's depth `source` (unordered access; it rests in NON_PIXEL_SHADER_RESOURCE).
bool depth_twin_of(ID3D12Device* device, ID3D12Resource*& twin, ID3D12Resource* source) {
    const D3D12_RESOURCE_DESC s = source->GetDesc();
    if (twin) {
        const D3D12_RESOURCE_DESC c = twin->GetDesc();
        if (c.Format == DXGI_FORMAT_R32_FLOAT && c.Width == s.Width && c.Height == s.Height) return true;
        release_resource(twin);
    }
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = s.Width; d.Height = s.Height; d.DepthOrArraySize = 1; d.MipLevels = 1;
    d.Format = DXGI_FORMAT_R32_FLOAT; d.SampleDesc.Count = 1; d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                               nullptr, IID_PPV_ARGS(&twin)))) {
        twin = nullptr;
        return false;
    }
    nr::vram::track_d3d12(device, twin, nr::vram::kCopies);
    return true;
}
// The game's depth (`from`: its state as assumed) read into `twin` on `cmd`. False when the pass cannot run here.
bool depth_read_into(ID3D12GraphicsCommandList* cmd, ID3D12Device* device, ID3D12Resource* depth, D3D12_RESOURCE_STATES from,
                     ID3D12Resource* twin) {
    GuideDepth& g = g_guide_depth;
    const auto kRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const D3D12_RESOURCE_STATES read = (from & kRead) ? from : depth_read_only(from) ? (from | kRead) : kRead;
    std::string why;
    const bool direct_depth = nr::pe::d3d12_passthrough::enabled() &&
                              nr::pe::d3d12_passthrough::canary() == nr::pe::d3d12_passthrough::Canary::kHit &&
                              nr::pe::d3d12_direct::ready(device, cmd, &why);
    if (direct_depth) {
        transition(cmd, depth, from, read);
        transition(cmd, twin, kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        const bool ok = nr::pe::d3d12_passthrough::copy_depth_r32(device, cmd, depth, twin, &why);
        transition(cmd, twin, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRead);
        transition(cmd, depth, read, from);
        if (!ok && !g.said) { g.said = true; log("[nr] Present layers: the game's depth was not read (%s)", why.c_str()); }
        return ok;
    }
    if (g.device != device) { g.pass.reset(new nr::pe::bridge::DepthCopyD3D12()); g.device = device; g.said = false; }
    if (!g.pass->ready(device, &why)) {
        if (!g.said) { g.said = true; log("[nr] Present layers: the game's depth cannot be read by our pass (%s): it is copied as it is", why.c_str()); }
        return false;
    }
    // a read state gains the compute-read bit; a write state (or none) becomes the compute read alone (as the bridge)
    transition(cmd, depth, from, read);
    transition(cmd, twin, kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    const bool ok = g.pass->record(device, cmd, depth, twin, &why);
    transition(cmd, twin, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRead);
    transition(cmd, depth, read, from);
    if (!ok && !g.said) { g.said = true; log("[nr] Present layers: the game's depth was not read (%s)", why.c_str()); }
    return ok;
}

// Before copying a game's guides at its evaluate: a full barrier (aliasing, no resources). The states we assume for
// them are a guess (OptiScaler's DepthResourceBarrier; a game may leave them as it wrote them), and with only the
// transitions the depth copy took some tiles before the game's last write to it had landed - runs of one game differed,
// those tiles holding last frame's depth (a test game under vkd3d-proton; with the full barrier: identical).
// It waits for ALL of the queue's earlier GPU work: only where a depth copy is made (capture_guides: depth_wanted).
void guide_copy_barrier(ID3D12GraphicsCommandList* cmd) {
    D3D12_RESOURCE_BARRIER ab{};
    ab.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
    cmd->ResourceBarrier(1, &ab);
}

// The source metadata and guide textures belong to the held input, not the live game's next frame.
bool hold_inputs(ID3D12GraphicsCommandList* cmd, ID3D12Device* device, HoldCopy& h,
                 Frame& f, States& st, nr::asi::Wilsjo2Frame& wf) {
    if (!h.held) return false;
    if (!h.inputs_ready) {
        for (auto& r : h.guides) release_resource(r);
        ID3D12Resource* src[] = {f.depth, f.motion, f.exposure};
        const D3D12_RESOURCE_STATES from[] = {st.depth, st.motion, st.exposure};
        // Allocate the complete set before recording any copy.
        for (int i = 0; i < 3; ++i)
            if (src[i] && !clone_of(device, h.guides[i], src[i])) { h.held = false; return false; }
        guide_copy_barrier(cmd);
        for (int i = 0; i < 3; ++i) if (src[i]) {
            transition(cmd, src[i], from[i], D3D12_RESOURCE_STATE_COPY_SOURCE);
            cmd->CopyResource(h.guides[i], src[i]);
            transition(cmd, src[i], D3D12_RESOURCE_STATE_COPY_SOURCE, from[i]);
            transition(cmd, h.guides[i], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        h.input = f; h.input_states = st; h.w2 = wf;
        h.input.depth = h.w2.depth = h.guides[0];
        h.input.motion = h.w2.motion = h.guides[1];
        h.input.exposure = h.w2.exposure = h.guides[2];
        h.input_states.depth = h.input_states.motion = h.input_states.exposure = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        h.w2.depth_state = h.w2.motion_state = h.w2.exposure_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        h.inputs_ready = true;
    }
    auto* color = f.color; auto* output = f.output;
    f = h.input; st = h.input_states; wf = h.w2;
    f.color = color; f.output = output;
    // Reset is an event: consume it once, then let temporal state evolve on the stored input.
    h.input.reset = h.w2.reset = false;
    return true;
}


// At an evaluate while a final-picture screenshot is armed: the guides copied where their states are known.
void late_capture(ID3D12GraphicsCommandList* cmd, ID3D12Device* device, const Frame& f, const States& st) {
    if (!clone_of(device, g_late.depth, f.depth) || !clone_of(device, g_late.motion, f.motion)) {
        nr::pe::screenshot::fail("unsupported_present", "the game's depth or motion vectors could not be copied");
        return;
    }
    const std::pair<ID3D12Resource*, std::pair<ID3D12Resource*, D3D12_RESOURCE_STATES>> pairs[2] = {
        {g_late.depth, {f.depth, st.depth}}, {g_late.motion, {f.motion, st.motion}}};
    guide_copy_barrier(cmd);
    for (const auto& pr : pairs) {
        transition(cmd, pr.second.first, pr.second.second, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cmd->CopyResource(pr.first, pr.second.first);
        transition(cmd, pr.second.first, D3D12_RESOURCE_STATE_COPY_SOURCE, pr.second.second);
    }
    g_late.f = f;
    g_late.armed = true;
}

void late_present(IDXGISwapChain* sc, ID3D12CommandQueue* queue, int encoding) {
    if (!nr::pe::screenshot::wants_final()) return;
    std::lock_guard<std::mutex> guard(g_lock);
    if (!g_late.armed) return;
    g_late.armed = false;
    ID3D12Device* device = nullptr;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device))) || !device) return;
    struct Dev { ID3D12Device* d; ~Dev() { d->Release(); } } hold{device};
    if (g_late.device != device) {   // the queue's device: our list, allocators and fence on it
        if (g_late.list) { g_late.list->Release(); g_late.list = nullptr; }
        for (auto*& a : g_late.allocators) if (a) { a->Release(); a = nullptr; }
        if (g_late.fence) { g_late.fence->Release(); g_late.fence = nullptr; }
        for (auto*& a : g_late.allocators)
            if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)))) return;
        if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_late.allocators[0], nullptr,
                                             IID_PPV_ARGS(&g_late.list))) ||
            FAILED(g_late.list->Close()) || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_late.fence))))
            return;
        if (!g_late.event) g_late.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        g_late.device = device;
        g_late.fence_value = 0;
        for (auto& v : g_late.done_at) v = 0;
    }
    IDXGISwapChain3* sc3 = nullptr;
    if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&sc3))) || !sc3) return;
    const UINT index = sc3->GetCurrentBackBufferIndex();
    sc3->Release();
    ID3D12Resource* back = nullptr;
    if (FAILED(sc->GetBuffer(index, IID_PPV_ARGS(&back))) || !back) return;
    struct Back { ID3D12Resource* r; ~Back() { r->Release(); } } back_hold{back};
    const D3D12_RESOURCE_DESC bd = back->GetDesc();
    const uint32_t w = uint32_t(bd.Width), h = bd.Height;
    if (!ensure_texture(device, g_late.target, g_late.target_state, writable(bd.Format), w, h)) return;
    if (!g_late.nr) {
        int rc = 0;
        g_late.nr = nr::dlssnr::create_d3d12(device, g_late.list, nullptr, w, h, 0, 1, nr::dlssnr::Controls6{}, &rc);
        if (!g_late.nr) return;
    }
    const uint32_t slot = g_late.slot;
    if (g_late.fence->GetCompletedValue() < g_late.done_at[slot]) {
        ResetEvent(g_late.event);
        if (SUCCEEDED(g_late.fence->SetEventOnCompletion(g_late.done_at[slot], g_late.event)))
            WaitForSingleObject(g_late.event, 5000);
        if (g_late.fence->GetCompletedValue() < g_late.done_at[slot]) return;   // its slot still on the GPU
    }
    if (FAILED(g_late.allocators[slot]->Reset()) || FAILED(g_late.list->Reset(g_late.allocators[slot], nullptr))) return;
    ID3D12GraphicsCommandList* l = g_late.list;
    nr::gpu::reset(l);
    nr::gpu::Scope recording(nr::asi::hudcap::d3d12_recording(l));
    g_d12_uses.touch();
    const Frame& f = g_late.f;
    transition(l, back, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
    transition(l, g_late.target, g_late.target_state, D3D12_RESOURCE_STATE_COPY_DEST);
    l->CopyResource(g_late.target, back);
    transition(l, g_late.target, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    transition(l, g_late.depth, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    transition(l, g_late.motion, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    // The forked OptiScaler's finished picture: linear HDR for scRGB and HDR10 swap chains, no exposure texture, no
    // create flags (its MakeDlssNrPass does not run for it).
    namespace route = nr::pe::renodx_route;
    route::Frame rf;
    rf.finished_picture = true;
    route::begin_run(rf);
    route::note_encode(encoding == 2 || encoding == 3, w, h);
    route::set_direct(g_late.target);
    {
        route::CallStyle style(true);
        nr::dlssnr::evaluate_d3d12(l, g_late.nr, nullptr, g_late.target, g_late.depth, g_late.motion, g_late.target, w,
                                   h, f.depth_rect, f.motion_rect, (f.flags & kFlagDepthInverted) ? 1 : 0,
                                   f.reset ? 1 : 0, nr::dlssnr::Controls6{}, f.mv_x, f.mv_y);
    }
    route::end_run();
    transition(l, g_late.depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    transition(l, g_late.motion, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    transition(l, g_late.target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    transition(l, back, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    l->CopyResource(back, g_late.target);
    transition(l, back, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
    transition(l, g_late.target, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    g_late.target_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    if (FAILED(l->Close())) return;
    ID3D12CommandList* lists[] = {l};
    queue->ExecuteCommandLists(1, lists);
    queue->Signal(g_late.fence, ++g_late.fence_value);
    g_late.done_at[slot] = g_late.fence_value;
    g_late.slot = (slot + 1) % 3;
}

// ---- the Present placement: RenoDX's Present hook point -------------------------------------------------------------
// RenoDX layers placed at Present run as RenoDX's Present hook point runs them (RenoDX's
// present_path.hpp, v8.5.0-rc10): on the back buffer at the swap chain's Present - after the game drew everything,
// UI included - on a command list of ours from a ring of eight on the queue it presents on, the processing the ReShade
// routes run (Session::RenoDXFrame::present). Their guides are the game's motion vectors and depth, copied at its
// evaluate (the game may reuse them by the Present); the Present takes the newest copy that is submitted and ordered
// before it - on the presenting queue, or already complete on another - of the back buffer's aspect and at most 8
// presents or 250 ms old. Without one (or NRPresentGuides = 2) neutral guides: no motion, no depth (RenoDX's).
// The encoding comes from the colour space the game set (SetColorSpace1; never set: scRGB for an FP16 back buffer,
// else sRGB - ReShade 6.8.0's d3d12::swapchain_impl::get_color_space, which RenoDX reads), NRPresentEncoding forcing one
// the back buffer can carry; a swap chain
// that cannot be served (HLG, an unknown space, a format that cannot carry it) leaves those layers off, their rows
// saying why, until it can - never in another place (RenoDX falls back to its Upscaled hook point; Present
// never does). Frame generation's cadence below; not yet: the composition around the game's HUD (HUD FIX).
constexpr uint32_t kPresentRing = 8;                 // present_path.hpp kPresentRing
constexpr DWORD kPresentSlotWaitMs = 100;            // kPresentSlotWaitMs
// The log's pacing line (pacing_watch below): the game's Presents the layers ran in, the time they took on the CPU,
// and their waits for a ring slot (a Present of eight ago still on the GPU), in microseconds
struct PacingStats {
    std::atomic<uint64_t> top_calls{0}, top_us{0}, top_max_us{0}, waits{0}, wait_us{0};
    // DLSS-G through NGX: evaluates that ran the layers; the game's presents left to them (counted down / held by the
    // last evaluate's time); presents that ran the layers themselves while DLSS-G evaluated (none expected)
    std::atomic<uint64_t> dlssg_evals{0}, dlssg_taken{0}, dlssg_held{0}, dlssg_at_present{0};
    // at those evaluates, frame generation's HUD-less frame given NR's change: DLSS-G's own (its evaluate's), another
    // hand-over's, none
    std::atomic<uint64_t> dlssg_hud_own{0}, dlssg_hud_other{0}, dlssg_hud_none{0};
};
PacingStats g_pacing;
uint64_t pacing_us() {
    static const double per_us = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return double(f.QuadPart) / 1e6; }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return uint64_t(double(c.QuadPart) / per_us);
}
constexpr uint32_t kPresentGuideSets = 4;            // kPresentGuideSets (the Vulkan and D3D11 paths: the oldest is reused)
// D3D12: four sets, more (up to eight, each made when first needed) while every one is still read by a Present on the
// GPU - a GPU-bound game whose Presents run frames behind found all four in use, its capture skipped: wilsjo2 at
// Present then left those frames alone and the cadence lost them (NR Control flicking between running and not run)
constexpr uint32_t kD12GuideSets = 8, kD12GuideSetsBase = 4;
constexpr uint64_t kPresentGuideMaxAge = 8;          // kPresentGuideMaxAge (presents)
constexpr ULONGLONG kPresentGuideMaxAgeMs = 250;     // kPresentGuideMaxAgeNs

struct GuideSet {
    bool pending_evaluate = false;
    uint32_t feature=0;
    ID3D12Resource *depth = nullptr, *motion = nullptr;   // motion in COPY_DEST; depth in depth_state
    D3D12_RESOURCE_STATES depth_state = D3D12_RESOURCE_STATE_COPY_DEST;   // NON_PIXEL_SHADER_RESOURCE for R32_FLOAT twin
    Frame f;                                   // the evaluate's contract (its resources are not used at the Present)
    nr::asi::Wilsjo2Frame w2;                  // the same for the wilsjo2 processing (its own guide regions)
    uint64_t serial = 0;                       // 0: empty
    uint64_t captured_at = 0;                  // presents seen at the capture
    ULONGLONG captured_ms = 0;
    uint32_t out_w = 0, out_h = 0;             // the upscaler's output (the aspect a back buffer must have)
    uint64_t read_value = 0;                   // the ring's fence value of the last Present that read it
    uint64_t read_order = 0;                   // when it was last read (PresentPath::reads then): the newest is kept
    // read on another's command list (DLSS-G's evaluate, present_layers' DlssgAt): that recording; the set is reused
    // only once it is done (nr_gpu_completion.hpp)
    nr::gpu::Ticket read_ticket;
    // submission (g_capture_lock): the game's list it was recorded on until that list is executed; then the queue it
    // ran on and our tracker's signal after it
    ID3D12CommandList* list = nullptr;
    nr::gpu::Ticket list_ticket;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12Fence* fence = nullptr;
    uint64_t value = 0;
};
struct PresentLayer {
    uint8_t input_age=0;                          // a Present layer's own
    Feature* nr = nullptr;                     // RenoDX: its model feature at the back buffer's extent
    nr::asi::Wilsjo2Owner* w2 = nullptr;       // wilsjo2: its state (the common pipeline's)
    ID3D12Resource* pq[3]{};
    D3D12_RESOURCE_STATES pq_state[3]{};
    uint32_t pq_index = 0;
    void clear_pq() { for (auto*& p : pq) if (p) release_resource(p); pq_index = 0; }
    bool w2_reset = true;                      // wilsjo2: the last finished picture did not run
    uint32_t w = 0, h = 0;
    bool real_guides = false;                  // its last run had the game's guides (a change restarts its history)
    uint64_t consumed = 0;                     // the guide set it last ran on (a new one carries the game's Reset)
    uint64_t consumed_present = 0;             // wilsjo2: the Present that took it (g_present.presents then)
    nr::pe::Processing processing = nr::pe::Processing::kRenoDX;   // what it was made for
};
struct PresentPath {
    struct ToolInput {
        ID3D12Resource* image = nullptr;
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    };
    ToolInput tool_input[3];
    nr::frame_pair::History tool_history;
    void clear_tool_inputs() {
        if (!tool_history.width) return;
        for (auto& input : tool_input) release_resource(input.image);
        tool_history = {};
    }

    GuideSet sets[kD12GuideSets];
    // [Inspect]: the back buffer's copy before and after the compared Present layers (NON_PIXEL_SHADER_RESOURCE)
    ID3D12Resource* inspect_off = nullptr;
    ID3D12Resource* inspect_on = nullptr;
    D3D12_RESOURCE_STATES inspect_off_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                          inspect_on_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    HoldCopy hold;                             // [Inspect] HoldFrame of a Present layer
    uint64_t serial = 0, presents = 0, reads = 0;
    ID3D12Device* device = nullptr;            // the ring's
    ID3D12CommandAllocator* allocators[kPresentRing] = {};
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    uint64_t submitted = 0, slot_value[kPresentRing] = {};
    // An unsplit frame reuse network run's further parts (nr::pe::PresentPieces): lists of their own a ring slot has,
    // executed one by one after the slot's list - each its own GPU job (made when first wanted; the slot's fence covers them)
    std::vector<nr::pe::D3d12PieceList> pieces[kPresentRing];
    // The staged submission's fence (execute_d3d12_parts_staged): signalled after each part, its own event to wait on
    ID3D12Fence* piece_fence = nullptr;
    HANDLE piece_event = nullptr;
    uint64_t piece_value = 0;
    void release_pieces() { for (auto& ring : pieces) nr::pe::d3d12_release_pieces(ring); }
    // HUD FIX's chain capture: its HUD count copied out by the slot's list (READBACK, 512 bytes a slot) and the image
    // whose copy it was checking (0: none in that slot)
    ID3D12Resource* hud_rb = nullptr;
    uint64_t hud_rb_image[kPresentRing] = {};
    uint32_t hud_rb_total[kPresentRing] = {};
    HANDLE event = nullptr;
    bool slot_wait_off = false;
    ID3D12Resource* target = nullptr;          // the back buffer's copy NR runs on, in place
    D3D12_RESOURCE_STATES target_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    // wilsjo2's HDR10 finished picture: the linear BT.709 copy it runs on and the re-encoded one (UNORDERED_ACCESS)
    ID3D12Resource *linear = nullptr, *encoded = nullptr;
    // HUD FIX (hudfix.comp): the frame before the layers and the counts (R32_UINT, kHudStatsW x kHudStatsH);
    // UNORDERED_ACCESS between uses
    struct HudInput {
        ToolInput back, clean, alpha, stats, fg;
        uint64_t tick = 0, version = 0, chain_image = 0;
        uint32_t source = 0, width = 0, height = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        bool has_fg = false, from_fg = false;
    };
    HudInput hud_inputs[3];
    uint64_t guide_history[3]{};
    uint64_t hud_tick = 0;
    void clear_hud_inputs() {
        for (HudInput& slot : hud_inputs) {
            for (auto* t : {&slot.back,&slot.clean,&slot.alpha,&slot.stats,&slot.fg}) release_resource(t->image);
            slot = {};
        }
        std::fill_n(guide_history,3,0); hud_tick = 0;
    }
    ID3D12Resource *hud_back = nullptr, *hud_stats = nullptr;
    ID3D12Resource* hud_ui = nullptr; // typed copy of the game's authored UI; UNORDERED_ACCESS between uses
    D3D12_RESOURCE_STATES hud_ui_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    int hud_ui_report = -1;
    D3D12_RESOURCE_STATES hud_back_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                          hud_stats_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    bool hud_said = false;
    ID3D12Device* hudfix_warmed_device = nullptr;   // cleared in ensure_ring when device changes
    bool hudfix_flushing = false;   // true while hudfix_flush_cb unlocks g_lock for the cold-start split
    // frame generation's HUD-less frame with the layers' change (present_layers' fg_delta): the frame before the layers
    // (when HUD FIX keeps none), the result, an alpha of 0 (R16G16B16A16_FLOAT, zero at creation); UNORDERED_ACCESS
    ID3D12Resource *fg_pre = nullptr, *fg_out = nullptr, *fg_zero = nullptr;
    D3D12_RESOURCE_STATES fg_pre_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                          fg_out_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                          fg_zero_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    bool fg_said = false;
    D3D12_RESOURCE_STATES linear_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS, encoded_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    std::map<int, PresentLayer> layers;        // by layer number
    std::atomic<bool> unusable{false};         // this swap chain cannot be served: the layers run after the upscaler
    std::atomic<bool> unusable_w2{false};      // the same for wilsjo2 layers (its finished picture's formats)
    std::atomic<uint64_t> served_ms{0};        // the last Present that ran its layers (GetTickCount64)
    std::atomic<uint64_t> top_seen{0};         // the game's own Presents seen (game_present_before)
    std::atomic<uint64_t> sys_calls{0};        // the system's Presents seen (on_present)
    std::atomic<uint32_t> skip_mask{0};        // why Presents since the last served one did not run the layers (bits)
    uint64_t wanted_since_ms = 0;              // since when evaluates have Present layers (0: none), under g_lock
    std::atomic<bool> wanted{false};           // the chain has RenoDX layers at Present (evaluates copy guides)
    std::atomic<uint64_t> wanted_checked_ms{0};   // when a Present last let present_layers look at the chain (below)
    std::atomic<uint64_t> evaluate_ms{0};         // the last game evaluate (its frame_keys); 0: none yet
    std::atomic<bool> held{false};             // `layers` is not empty
    // Frame generation (present_path.hpp PresentStream): presents a game frame has, from the cadence of fresh captures
    // against presents, or declared by the game's DLSS-G evaluates
    nr::pe::present::Cadence cadence;
    uint32_t multiplier = 1;
    uint32_t back_w = 0, back_h = 0;           // the stream's back buffer (the captures its cadence counts)
    uint64_t cadence_captures = 0;
    uint32_t cadence_source = 0;               // the feature the last counted capture came from
    ULONGLONG cadence_source_ms = 0, cadence_ambiguous_until_ms = 0;
    struct Declaration { uint32_t w = 0, h = 0, multiplier = 0; ULONGLONG ms = 0; uint64_t presents = 0; } declaration;
    std::atomic<ULONGLONG> top_ms{0};          // the game's own swap chain served the layers then (game_present)
    uint64_t chain_version = 0;
    // The game's swap chain as its last Present saw it (screen_of): colour space and HDR white for the layers at DLSS-G's
    // evaluate, which has no swap chain in hand
    struct Screen { int space = 0; bool space_set = false; float white = 0.f; bool known = false; IDXGISwapChain* sc = nullptr; } screen;
    // DLSS-G through NGX (Streamline's sl.dlss_g with OptiScaler's DLSSG replacement): the layers ran at its evaluate
    // (dlssg_layers); the presents of that game frame - its generated ones and the real one, made by Streamline on the
    // swap chain under its proxy - are left alone. dlssg_left: those still to come; dlssg_ms: the last such evaluate.
    std::atomic<uint32_t> dlssg_left{0};
    std::atomic<ULONGLONG> dlssg_ms{0};
    std::atomic<IDXGISwapChain*> dlssg_sc{nullptr};   // the game's swap chain its last Present came on (a key only)
    ID3D12Resource* dlssg_back = nullptr;      // the last evaluate's DLSSG.Backbuffer (a key only, for one log line)
    bool dlssg_said = false, dlssg_back_said = false;
    bool dlssg_menu_frame = false;             // the next taken present is the first of a game frame (for NR Control)
    std::atomic<uint64_t> stale_guides{0};     // presents / DLSS-G evaluates where a newer capture was not yet ordered
};
PresentPath g_present;                         // under g_lock, except `sets` submission fields (g_capture_lock) and screen/dlssg_* (g_dlssg_lock)
std::mutex g_dlssg_lock;                       // leaf lock for g_present.screen, g_present.dlssg_* and g_dlssg_queue; never takes g_lock
std::mutex g_capture_lock;                     // GuideSet's submission fields; never held across ExecuteCommandLists
std::map<ID3D12CommandQueue*, std::pair<ID3D12Fence*, uint64_t>> g_trackers;   // our fence on each queue (g_capture_lock)

bool order_guide(const GuideSet& guide, ID3D12CommandQueue* queue, bool can_wait,
                 ID3D12CommandList* same_list = nullptr, const nr::gpu::Ticket& same_ticket = {}) {
    if (!guide.serial || guide.pending_evaluate) return false;
    ID3D12CommandList* g_list = nullptr;
    nr::gpu::Ticket g_ticket;
    ID3D12CommandQueue* g_queue = nullptr;
    ID3D12Fence* g_fence = nullptr;
    uint64_t g_value = 0;
    {
        std::lock_guard<std::mutex> cg(g_capture_lock);
        g_list = guide.list;
        g_ticket = guide.list_ticket;
        g_queue = guide.queue;
        g_fence = guide.fence;
        g_value = guide.value;
    }
    if (same_list && g_list && same_ticket && g_ticket &&
        nr::pe::split::unwrap_d3d12_object(same_list) == g_list && same_ticket == g_ticket)
        return true;
    if ((!queue && can_wait) || !g_queue || g_list) return false;
    ID3D12CommandQueue* const real_queue = queue ? nr::pe::split::unwrap_d3d12_object(queue) : nullptr;
    if (can_wait && g_queue == real_queue) return true;
    if (!g_fence || !g_value) return false;
    const uint64_t done = g_fence->GetCompletedValue();
    if (done == UINT64_MAX) return false;
    if (done >= g_value) return true;
    if (!can_wait) return false;
    const HRESULT hr = real_queue->Wait(g_fence, g_value);
    if (FAILED(hr)) {
        static std::atomic<bool> said{false};
        if (!said.exchange(true)) log("[nr] Present guide queue wait failed (0x%08lX)", (unsigned long)hr);
        return false;
    }
    return true;
}

bool aspect_matches(uint32_t sw, uint32_t sh, uint32_t tw, uint32_t th) {   // present_path.hpp PresentAspectMatches
    return sw && sh && tw && th && std::abs(double(sw) * th - double(tw) * sh) <= 0.01 * double(tw) * sh;
}

bool present_layer(const Layer& l) { return l.cfg.placement == nr::pe::Placement::kPresent; }
// HUD FIX's counts (hudfix.comp u1): four counters in one row
constexpr uint32_t kHudStatsW = 4, kHudStatsH = 1;

// HUD FIX's line for NR Control (nr_pe_control.hpp hud_facts), from a Present that reached its layers (`layers`: some
// run there). `follows`: the capture follows this API (D3D12, D3D11, Vulkan); `captured` this frame, else `why` not.
void hud_report(bool layers, bool follows = false, bool captured = false, const std::string& why = std::string(),
                bool fg_api = false, bool fg = false, const std::string& fg_why = std::string(), const char* fg_source = "",
                bool broken = false, bool fg_offered = false, int capture_ok = -1, const char* how = nullptr) {
    const bool d3d12 = follows;
    // greyed while it cannot run: frame generation's HUD-less frame not handed over for 2 s; the capture's hooks failed.
    // Hand-overs are followed in every mode (fg_offered while not armed), so the menu shows what can run before a
    // method is picked - it used to be watched only once Auto / Game armed it, and greyed only after it was chosen.
    static ULONGLONG fg_seen = 0, fg_watched = 0;   // a hand-over last seen; watched since
    const ULONGLONG now_ms = GetTickCount64();
    if (!fg_watched) fg_watched = now_ms;
    if (fg || fg_offered) fg_seen = now_ms;
    // greyed once it was watched for 2 s and nothing came
    const bool fg_absent = fg_api && fg_watched && now_ms - fg_watched > 2000 && (!fg_seen || now_ms - fg_seen > 2000);
    const std::shared_ptr<const Chain> c = chain_now();
    const uint32_t mode = c ? c->hud.mode : 0;
    // the capture before the HUD the same way: armed (Auto, Captured) for 2 s with layers running and nothing captured
    // greys it, until a capture succeeds; the verdict stays while another method is chosen (unarmed, it is not tried)
    static ULONGLONG cap_seen = 0, cap_watched = 0;
    static bool cap_absent = false;
    static std::string cap_why;
    const bool cap_armed = d3d12 && layers && (mode == 1 || mode == 3);
    const bool cap_now = capture_ok < 0 ? captured : capture_ok != 0;
    if (!cap_armed) cap_watched = 0;
    else {
        if (!cap_watched) cap_watched = now_ms;
        if (cap_now) { cap_seen = now_ms; cap_absent = false; }
        else if (now_ms - cap_watched > 2000 && (!cap_seen || now_ms - cap_seen > 2000)) {
            cap_absent = true;
            if (!why.empty()) cap_why = why;
        }
    }
    const char* const no_game = NR_N("frame generation's HUD-less frame is read for D3D12 games only");
    const char* const no_capture = NR_N("the capture before the HUD does not follow this game's API");
    const bool estimated_off = c && c->hud.estimated_asked;
    std::string now = estimated_off ? NR_N("off: Estimated is switched off in this version")
                      : mode == 0 ? NR_N("off")
                      : !layers ? NR_N("nothing: no layer runs at Present")
                      : fg && (mode == 1 || mode == 2) ? std::string(NR_N("frame generation's HUD-less frame (")) + fg_source + ")"
                      : mode == 2 ? (fg_api ? NR_N("nothing this frame: ") + fg_why : std::string(NR_N("nothing: ")) + no_game)
                      : captured  ? std::string(how ? how : NR_N("captured before the HUD"))
                      : mode == 1 ? (d3d12 ? NR_N("nothing this frame: ") + why : std::string(NR_N("nothing: ")) + no_capture)
                      : d3d12     ? NR_N("nothing this frame: ") + why : std::string(NR_N("nothing: ")) + no_capture;
    static std::string said;
    static int changes = 0;
    static uint32_t logged_mode=~0u;
    if (logged_mode!=mode) {
        static const char* modes[]={"off","auto","game","captured","estimated"};
        log("[nr] HUD FIX mode: %s",mode<5 ? modes[mode] : "unknown");
        logged_mode=mode;
        said.clear(); changes=0; // Each selected mode needs its own actual-source status, even after startup chatter.
    }
    if (now != said && changes < 40) {
        ++changes;
        log("[nr] HUD FIX now: %s%s", now.c_str(), changes == 40 ? " (further changes not logged)" : "");
        said = now;
    }
    const std::string why_game = !fg_api ? std::string(no_game)
                                 : fg_absent ? (fg_why.empty() ? std::string(NR_N("the game hands its frame generation no HUD-less frame")) : fg_why)
                                             : std::string();
    const std::string why_capture = !d3d12 ? std::string(no_capture) : broken ? why
                                    : cap_absent ? (cap_why.empty() ? std::string(NR_N("no frame before the HUD was found in this game")) : cap_why)
                                                 : std::string();
    nr::pe::control::hud_facts(now.c_str(), why_game.c_str(), why_capture.c_str(), "");
}
bool renodx_layer(const Layer& l) { return l.cfg.processing == nr::pe::Processing::kRenoDX; }
// A layer with frame reuse switched on (RenoDX's NRFrameReuse, a wilsjo2 layer's FrameReuse): at the Present the frame it
// shows can be an earlier frame's (even frames), so the screenshot / Compare pair takes the input that frame came from.
bool reuse_layer(const Layer& l) { return renodx_layer(l) ? l.cfg.renodx.values.frame_reuse : l.w2.frame_reuse; }
bool reuse_needs_vectors_only() {
    const auto chain=chain_now();
    return std::any_of(chain->layers.begin(),chain->layers.end(),[](const Layer& l){return present_layer(l) && reuse_layer(l);});
}
// A layer whose picture is shown later: frame reuse - the pair tools, DLSS-G's hand-over, the per-Present age and the
// guide cuts follow it
// (unidirectional frame reuse: nothing shown late - not delayed, not grouped; it runs alone at its Present)
bool uni_reuse_layer(const Layer& l) {
    return reuse_layer(l) && nr::frame_reuse::mode_uni(renodx_layer(l) ? l.cfg.renodx.values.frame_reuse_mode : l.w2.frame_reuse_mode);
}
bool delayed_layer(const Layer& l) { return reuse_layer(l) && !uni_reuse_layer(l); }
// The delayed Present stages that run in a chain: frame reuse layers only where no Interleaved layer is (beside one each
// is left out), several of them one group
unsigned delayed_present_runs(const std::vector<Layer>& layers, bool interleaved_conflict) {
    if (interleaved_conflict) return 0u;
    return unsigned(std::count_if(layers.begin(), layers.end(), [](const Layer& l) { return present_layer(l) && delayed_layer(l); }));
}
// Two-sided reuse needs the following rendered frame. An upscaler consumes
// its input and returns its output in the same evaluation.
bool refuse_reuse_placement(const Layer& layer) {
    if (present_layer(layer) || !reuse_layer(layer)) return false;
    // (unidirectional: nothing shown late - every placement: after the upscaler, and before it on its jittered input)
    if (uni_reuse_layer(layer)) return false;
    const int row=row_number(layer);
    const unsigned place=layer.cfg.placement==nr::pe::Placement::kBefore?1u:0u;
    layer_note(layer,place,3,nr::frame_reuse::placement);
    nr::pe::control::layer_reuse_failed(row,nr::frame_reuse::placement);
    return true;
}
// Contiguous opted-in layers can share their anchors and one budget for
// network work. Layers outside that interval still evaluate every picture.
void group_reuse(nr::frame_pair::PresentAge& age,const std::vector<const Layer*>& runs) {
    if (age.interleaved_conflict) return;
    unsigned first=unsigned(runs.size()),last=0,count=0;
    for (unsigned i=0;i<runs.size();++i) if (delayed_layer(*runs[i])) {
        first=std::min(first,i);last=i;++count;
    }
    if (count<2) return;
    age.group_first=first;age.group_size=last-first+1;
    age.paired=count!=age.group_size;
    // (its kind: the last delayed layer's - the one whose stage schedules the group; a member of the other kind is left out)
    const Layer& tail=*runs[last];
    age.group_whole=(renodx_layer(tail) ? tail.cfg.renodx.values.frame_reuse_mode : tail.w2.frame_reuse_mode)==3u;
    age.group_followed=last+1<runs.size();
    age.isolate_chain=true;

}
// A delayed member of the group's own Bidirectional kind (the other kind is refused inside it and keeps its reason)
bool group_kind(const Layer& l,const nr::frame_pair::PresentAge& age) {
    return ((renodx_layer(l) ? l.cfg.renodx.values.frame_reuse_mode : l.w2.frame_reuse_mode)==3u)==age.group_whole;
}

// A real evaluate that omits its guides cuts that feature's stream. Do not
// extend the previous vector field across loading screens or missing frames.
uint64_t guide_age(uint64_t now, uint64_t captured) {
    return now >= captured ? now - captured : 0;
}
template<class Sets> void cut_reuse_guides(Sets& sets,uint32_t feature, uint64_t through = UINT64_MAX) {
    const auto chain=chain_now();
    for(const auto& layer:chain->layers) {
        if (refuse_reuse_placement(layer)) continue;
        if (!present_layer(layer) || !reuse_layer(layer))continue;   // (frame reuse, every mode: no vectors carried past it)
        for (auto& guide : sets)
            if (guide.feature == feature && guide.serial <= through) {
                guide.serial = 0;
                guide.pending_evaluate = false;
            }
    }
}
// Copy while the input states are known, but only publish successful
// evaluations. Another feature or a later evaluation can run while unlocked.
template<class Path> void finish_guides(Path& path, uint32_t feature, uint64_t serial, bool success) {
    for (auto& guide : path.sets) {
        if (!serial || guide.feature != feature || guide.serial != serial || !guide.pending_evaluate) continue;
        guide.pending_evaluate = false;
        if (!success) guide.serial = 0;
        break;
    }
    if (!success) cut_reuse_guides(path.sets, feature, serial);
}
void no_reuse_motion(const Layer& layer) {
    layer_note(layer,2,3,nr::frame_reuse::motion_missing);
    nr::pe::control::layer_reuse_failed(row_number(layer),nr::frame_reuse::motion_missing);
}
// With a single delayed layer at the end, its second half can run at the
// start of the next Present, before any preceding layer touches network scratch.
bool terminal_chain(const Chain& chain,const std::vector<const Layer*>& runs) {
    return runs.size()>1 && delayed_layer(*runs.back()) &&
           std::all_of(chain.layers.begin(),chain.layers.end(),present_layer) &&
           std::none_of(runs.begin(),runs.end()-1,[](const Layer* l){return delayed_layer(*l);});
}



// At a game evaluate, while the chain has Present layers: its motion vectors and depth copied into the oldest set no
// Present on the GPU still reads (none free: no copy this frame).
void capture_guides(ID3D12GraphicsCommandList* cmd, ID3D12Device* device, const Frame& f, const States& st,
                    const nr::asi::Wilsjo2Frame& wf, uint32_t feature, bool depth_wanted) {
    if (g_present.hudfix_flushing) return;
    GuideSet* target = nullptr;
    const uint64_t done = g_present.fence ? g_present.fence->GetCompletedValue() : 0;
    if (done == UINT64_MAX) return;
    // the set a Present read last is kept (present_path.hpp: a capture in flight must not leave every candidate
    // unusable - neutral guides and a history reset at the next Present)
    const GuideSet* last_read = nullptr;
    for (const GuideSet& s : g_present.sets)
        if (s.serial && s.read_order && (!last_read || s.read_order > last_read->read_order)) last_read = &s;
    GuideSet* spare = nullptr;   // a set not made yet beyond the first four: taken only when no other is free
    for (uint32_t k = 0; k < kD12GuideSets; ++k) {
        GuideSet& s = g_present.sets[k];
        if (s.pending_evaluate || s.read_value > done) continue;   // a Present on the GPU still reads it
        if (s.read_ticket && !s.read_ticket->ready()) continue;   // DLSS-G's evaluate list still reads it (or may)
        if (&s == last_read) continue;
        if (s.serial && std::find(std::begin(g_present.guide_history),std::end(g_present.guide_history),s.serial)!=std::end(g_present.guide_history)) continue;
        if (k >= kD12GuideSetsBase && !s.motion) {   // (the motion copy marks a set made; depth may be none)
            if (!spare) spare = &s;
            continue;
        }
        if (!target || s.serial < target->serial) target = &s;
    }
    if (!target && spare) {
        target = spare;
        log("[nr] Present layers: guide set %u taken into use (every other one still read by a Present on the GPU)",
            unsigned(spare - g_present.sets) + 1);
    }
    // The stream's cadence counts captures of its shape - this game frame, copied or not; two features feeding it at
    // once are ambiguous for a second (StampPresentCapture: two renders must not read as half the frame generation)
    const ULONGLONG now_ms = GetTickCount64();
    if (aspect_matches(f.out_w, f.out_h, g_present.back_w, g_present.back_h)) {
        if (g_present.cadence_source && g_present.cadence_source != feature &&
            now_ms - g_present.cadence_source_ms <= kPresentGuideMaxAgeMs)
            g_present.cadence_ambiguous_until_ms = now_ms + 1000;
        g_present.cadence_source = feature;
        g_present.cadence_source_ms = now_ms;
        ++g_present.cadence_captures;
    }
    if (!target) {
        static int told = 0;
        if (told++ < 8) log("[nr] Present layers: no free guide set for this game frame (all %u still read on the GPU)",
                            unsigned(kD12GuideSets));
        return;
    }
    depth_wanted = depth_wanted && f.depth;
    for (ID3D12Resource* r : {f.depth, f.motion}) {
        if (!r) continue;
        const D3D12_RESOURCE_DESC d = r->GetDesc();
        if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.DepthOrArraySize != 1 || d.SampleDesc.Count != 1) return;
    }
    // The depth copied only when a Present reads it (Motion Without Depth off, a wilsjo2 Present layer, a held
    // frame): a RenoDX layer's network with Motion Without Depth (the default, as NVIDIA's DLL) never binds it - four
    // render-size depth copies less (4K render, 32-bit depth: 4 x 33 MB) and one copy a frame
    if (!depth_wanted && target->depth) {
        release_resource(target->depth);
        target->depth_state = D3D12_RESOURCE_STATE_COPY_DEST;
    }
    // the depth through our shader pass (depth_read_into) into an R32_FLOAT twin; where that pass cannot run here, the
    // copy of the resource as it is (said in the log once)
    std::string depth_why;
    bool depth_by_pass = false;
    if (depth_wanted) {
        const bool direct_depth = nr::pe::d3d12_passthrough::enabled() &&
                                  nr::pe::d3d12_passthrough::canary() == nr::pe::d3d12_passthrough::Canary::kHit &&
                                  nr::pe::d3d12_direct::ready(device, cmd, &depth_why);
        const bool fmt_ok = nr::pe::bridge::depth_view_format(f.depth->GetDesc().Format) != DXGI_FORMAT_UNKNOWN &&
                            !(f.depth->GetDesc().Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
        if (direct_depth) {
            depth_by_pass = fmt_ok;
        } else {
            if (g_guide_depth.device != device) { g_guide_depth.pass.reset(new nr::pe::bridge::DepthCopyD3D12()); g_guide_depth.device = device; g_guide_depth.said = false; }
            depth_by_pass = g_guide_depth.pass->ready(device, &depth_why) && fmt_ok;
        }
        if (!depth_by_pass && !g_guide_depth.said) {
            g_guide_depth.said = true;
            log("[nr] Present layers: the game's depth (DXGI format %u) cannot be read by our pass%s%s: it is copied as it is",
                unsigned(f.depth->GetDesc().Format), depth_why.empty() ? "" : ": ", depth_why.c_str());
        }
    }
    if (depth_wanted && target->depth) {
        const D3D12_RESOURCE_STATES want_depth_state =
            depth_by_pass ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_COPY_DEST;
        if (target->depth_state != want_depth_state) {
            release_resource(target->depth);
            target->depth_state = D3D12_RESOURCE_STATE_COPY_DEST;
        }
    }
    if ((depth_wanted && !(depth_by_pass ? depth_twin_of(device, target->depth, f.depth) : clone_of(device, target->depth, f.depth))) ||
        !clone_of(device, target->motion, f.motion)) {
        if (target->depth) target->depth_state = depth_by_pass ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
                                                               : D3D12_RESOURCE_STATE_COPY_DEST;
        target->serial = 0;
        return;
    }
    const std::pair<ID3D12Resource*, std::pair<ID3D12Resource*, D3D12_RESOURCE_STATES>> pairs[2] = {
        {depth_by_pass ? nullptr : target->depth, {f.depth, st.depth}}, {target->motion, {f.motion, st.motion}}};
    // (the full barrier only where the depth is copied - the race it closes was the depth's; a motion-only copy, the
    // usual Present layer (Motion Without Depth), takes the transitions alone, as 0.0.8.3: no GPU-wide wait a frame)
    if (depth_wanted) guide_copy_barrier(cmd);
    bool depth_copied = depth_wanted;
    if (depth_by_pass && !depth_read_into(cmd, device, f.depth, st.depth, target->depth)) {
        static bool depth_fail_said = false;
        if (!depth_fail_said) {
            depth_fail_said = true;
            log("[nr] Present layers: Direct depth readback failed; continuing with motion only");
        }
        release_resource(target->depth);
        target->depth_state = D3D12_RESOURCE_STATE_COPY_DEST;
        depth_copied = false;
    }
    for (const auto& pr : pairs) {
        if (!pr.first) continue;
        transition(cmd, pr.second.first, pr.second.second, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cmd->CopyResource(pr.first, pr.second.first);
        transition(cmd, pr.second.first, D3D12_RESOURCE_STATE_COPY_SOURCE, pr.second.second);
    }
    target->depth_state = (depth_copied && depth_by_pass)
        ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
        : D3D12_RESOURCE_STATE_COPY_DEST;
    target->feature=feature;
    target->f = f;
    if (!depth_copied) target->f.depth = nullptr;
    target->w2 = wf;
    target->pending_evaluate = true;
    target->serial = ++g_present.serial;
    target->captured_at = g_present.presents;
    target->captured_ms = now_ms;
    target->out_w = f.out_w;
    target->out_h = f.out_h;
    ID3D12CommandList* const real_cmd = nr::pe::split::unwrap_d3d12_object(static_cast<ID3D12CommandList*>(cmd));
    const nr::gpu::Ticket list_ticket = nr::gpu::find(real_cmd);
    std::lock_guard<std::mutex> guard(g_capture_lock);
    target->list = real_cmd;
    target->list_ticket = list_ticket;
    target->queue = nullptr;
    target->fence = nullptr;
    target->value = 0;
}

// After every ExecuteCommandLists (nr_pe_menu.hpp on_execute): a guide set recorded on one of these lists is submitted
// on this queue; our fence on it is signalled after them, so a Present on another queue can tell when they ran.
namespace pace {
void executed(ID3D12CommandQueue*);
bool holding();
bool parts_possible();   // (below: whether a run asks for parts)
nr::pe::PartsGate parts_gate();   // (below, after the worker's job queue: piece_gate_* as nr::pe::vk_submit_parts_staged asks)
// The staged submission's gate on the even frame pacing worker (below, after its job queue): open while a present the
// worker holds is due; seq0 = presents made when the frame began, deadline = when its parts must be in at the latest
struct PieceGate { bool active = false; uint64_t seq0 = 0; double deadline = 0.0; };
PieceGate piece_gate_begin();
int piece_gate_check(const PieceGate& pg, double grace_ms, double horizon_ms, bool& imminent, bool& presented, double& wait_cap_ms);
void piece_gate_wait(const PieceGate& pg, double max_ms);
double now_ms();
void sleep_until(double t);
}

// Unsplit frame reuse at the Present with even frame pacing: the screen waits for all GPU work queued before a
// present goes in, so the held light frame's present, made while this heavy frame's network is being submitted, would
// wait for the whole network. Its parts go in one by one (about two on the GPU at a time) and stop while the held
// present is due (within 2.5 ms), until it has gone in + 1.5 ms; then the rest at once. The frame's deadline (or the
// worker holding nothing) sends the rest at once too. The game thread waits here meanwhile.
void execute_d3d12_parts_staged(ID3D12CommandQueue* queue, ID3D12GraphicsCommandList* first,
                                const std::vector<ID3D12GraphicsCommandList*>& parts,
                                ID3D12Fence* fence, HANDLE event, uint64_t& val) {
    const nr::pe::PartsGate gate = pace::parts_gate();
    const auto head = [&] {
        ID3D12CommandList* one[] = {first};
        queue->ExecuteCommandLists(1, one);
    };
    if (!gate.active) {
        head();
        nr::pe::d3d12_execute_parts(queue, parts);
        nr::pe::staged_count(nr::pe::StagedOutcome::closed, pace::now_ms());
        return;
    }
    nr::pe::d3d12_execute_parts_staged(queue, head, parts, fence, event, val, gate, "the Present layers (D3D12)");
}
void on_execute(ID3D12CommandQueue* queue, unsigned count, ID3D12CommandList* const* lists) {
    pace::executed(queue);   // (Anti-Latency: the game thread's first lists of a frame)
    nr::asi::hudcap::d3d12_executed(count, lists, queue);   // HUD FIX's capture: the writes in the GPU's order
    ID3D12CommandQueue* const real_queue = nr::pe::split::unwrap_d3d12_object(queue);
    std::lock_guard<std::mutex> guard(g_capture_lock);
    bool any = false;
    for (GuideSet& s : g_present.sets) {
        if (!s.list) continue;
        for (unsigned i = 0; i < count; ++i) {
            ID3D12CommandList* const rl = nr::pe::split::unwrap_d3d12_object(lists[i]);
            if (rl != s.list) continue;
            const auto cur = nr::gpu::find(rl);
            if (s.list_ticket && cur != s.list_ticket) {
                // The list was Reset or released before submission; discard the unsubmitted capture.
                s.list = nullptr;
                s.list_ticket.reset();
            } else {
                s.list = nullptr;
                s.list_ticket.reset();
                s.queue = real_queue;
                any = true;
            }
            break;
        }
    }
    std::vector<nr::gpu::Ticket> tickets;
    for (unsigned i = 0; i < count; ++i) {
        if (auto t = nr::gpu::find(lists[i])) tickets.push_back(std::move(t));
        else if (ID3D12CommandList* const rl = nr::pe::split::unwrap_d3d12_object(lists[i]); rl != lists[i])
            if (auto t2 = nr::gpu::find(rl)) tickets.push_back(std::move(t2));
    }
    if (!any && tickets.empty()) return;
    auto& tracker = g_trackers[real_queue];
    if (!tracker.first) {
        ID3D12Device* device = nullptr;
        if (FAILED(real_queue->GetDevice(IID_PPV_ARGS(&device))) || !device) {
            for (const auto& t : tickets) t->submitted({});
            { static std::atomic<bool> said{false}; if (!said.exchange(true)) log("[nr] a game queue's device could not be read: NR's recordings it runs are taken as finished by the time rule (64 later submissions and 2 s; no completion proof)"); }
            return;
        }
        if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&tracker.first)))) tracker.first = nullptr;
        device->Release();
        if (!tracker.first) {
            for (const auto& t : tickets) t->submitted({});
            { static std::atomic<bool> said{false}; if (!said.exchange(true)) log("[nr] a completion fence for a game queue could not be made: NR's recordings it runs are taken as finished by the time rule (64 later submissions and 2 s; no completion proof)"); }
            return;
        }
    }
    const uint64_t value = ++tracker.second;
    if (FAILED(real_queue->Signal(tracker.first, value))) {
        for (const auto& t : tickets) t->submitted({});
        static std::atomic<bool> said{false};
        if (!said.exchange(true)) log("[nr] a game queue's completion fence could not be signalled: NR's recordings it ran then are taken as finished by the time rule (64 later submissions and 2 s; no completion proof)");
        return;   // A later successful signal on this queue can cover these guides.
    }
    if (!tickets.empty()) {
        tracker.first->AddRef();
        const auto fence = std::shared_ptr<ID3D12Fence>(tracker.first, [](ID3D12Fence* f) { f->Release(); });
        for (const auto& t : tickets) t->submitted([fence, value] {
            const auto done = fence->GetCompletedValue();
            return done != UINT64_MAX && done >= value;
        });
    }
    for (GuideSet& s : g_present.sets)
        if (s.queue == real_queue && !s.fence) { s.fence = tracker.first; s.value = value; }
}

// The Windows SDR content level of the display the swap chain is on, in nits, only while it runs HDR (1000 = 80 nits;
// 200 reads as 203); 0 when it cannot be read (RenoDX's QueryPresentSdrWhite, as the ReShade route reads it).
float sdr_white(IDXGISwapChain* sc) {
    IDXGIOutput* output = nullptr;
    if (FAILED(sc->GetContainingOutput(&output)) || !output) return 0.f;
    DXGI_OUTPUT_DESC1 desc{};
    IDXGIOutput6* output6 = nullptr;
    const bool described = SUCCEEDED(output->QueryInterface(IID_PPV_ARGS(&output6))) && SUCCEEDED(output6->GetDesc1(&desc));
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

bool ensure_ring(ID3D12Device* device) {
    if (g_present.device == device && g_present.list) return true;
    if (g_present.list) { g_present.list->Release(); g_present.list = nullptr; }
    for (auto*& a : g_present.allocators) if (a) { a->Release(); a = nullptr; }
    g_present.release_pieces();
    if (g_present.fence) { g_present.fence->Release(); g_present.fence = nullptr; }
    if (g_present.piece_fence) { g_present.piece_fence->Release(); g_present.piece_fence = nullptr; }
    if (g_present.hud_rb) { g_present.hud_rb->Release(); g_present.hud_rb = nullptr; }
    for (auto& v : g_present.hud_rb_image) v = 0;
    g_present.clear_hud_inputs();
    g_present.hudfix_warmed_device = nullptr;
    g_present.device = nullptr;
    for (auto*& a : g_present.allocators)
        if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)))) return false;
    if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_present.allocators[0], nullptr,
                                         IID_PPV_ARGS(&g_present.list))) ||
        FAILED(g_present.list->Close()) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_present.fence))))
        return false;
    if (!g_present.event) g_present.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_present.piece_fence))))
        g_present.piece_fence = nullptr;
    if (!g_present.piece_event) g_present.piece_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_present.piece_value = 0;
    g_present.device = device;
    g_present.submitted = 0;
    for (auto& v : g_present.slot_value) v = 0;
    return true;
}

// A RenoDX mod's Game Brightness (present_path.hpp present_mod_white), as the ReShade route reads it: a renodx-*.addon
// loaded in the process and its [renodx-preset1] ToneMapGameNits (48..10000) with its tone mapper on, read from the
// ReShade.ini beside the ReShade module (else the game's folder). 0: none. Polled at most once a second.
// Every DLL loaded or unloaded in the process (the loader notification, fg_library_loaded): the module list changed.
// renodx_mod_white walks the modules again only then - a module snapshot under Wine costs ~2 ms on the game's Present
// thread, and it used to run once a second whatever happened (a 2 ms hitch every second at Present).
std::atomic<uint64_t> g_module_changes{0};
std::atomic<bool> g_module_notified{false};   // the loader notification is registered (else: a walk once a second)
float renodx_mod_white() {
    static ULONGLONG polled = 0;
    static float white = 0.f;
    static uint64_t walked = ~0ull;   // g_module_changes at the last walk
    static bool mod = false;
    static std::wstring reshade_dir;
    const ULONGLONG now = GetTickCount64();
    if (polled && now - polled < 1000) return white;
    polled = now;
    white = 0.f;
    const uint64_t changes = g_module_changes.load();
    if (!g_module_notified.load() || changes != walked) {
        walked = changes;
        mod = false;
        reshade_dir.clear();
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, 0);
        if (snap == INVALID_HANDLE_VALUE) { walked = ~0ull; return white; }
        MODULEENTRY32W me{};
        me.dwSize = sizeof me;
        for (BOOL ok = Module32FirstW(snap, &me); ok; ok = Module32NextW(snap, &me)) {
            std::wstring n = me.szModule;
            for (wchar_t& c : n) c = wchar_t(std::towlower(c));
            mod |= n.rfind(L"renodx-", 0) == 0 && n.find(L".addon") != std::wstring::npos;
            if (n == L"reshade64.dll" || n == L"reshade32.dll" || GetProcAddress(me.hModule, "ReShadeRegisterAddon")) {
                std::wstring path = me.szExePath;
                reshade_dir = path.substr(0, path.find_last_of(L"\\/"));
            }
        }
        CloseHandle(snap);
    }
    if (!mod) return white;
    std::wstring dir = reshade_dir;
    if (dir.empty()) {
        wchar_t exe[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        dir = exe;
        dir = dir.substr(0, dir.find_last_of(L"\\/"));
    }
    const std::wstring ini = dir + L"\\ReShade.ini";
    wchar_t type[32] = {}, nits[32] = {};
    GetPrivateProfileStringW(L"renodx-preset1", L"ToneMapType", L"0", type, 32, ini.c_str());
    GetPrivateProfileStringW(L"renodx-preset1", L"ToneMapGameNits", L"0", nits, 32, ini.c_str());
    const float t = std::wcstof(type, nullptr), g = std::wcstof(nits, nullptr);
    if (t != 0.f && g >= 48.f && g <= 10000.f) white = g;
    return white;
}
// The HDR diffuse white of a RenoDX Present layer, as RenoDX takes it: NRPresentWhiteNits; else the RenoDX mod's Game
// Brightness (NRPresentWhiteSource 0 only); else the Windows SDR content level (`windows`, 0 unknown); else
// NRDiffuseWhiteNits.
float present_white_of(const nr::renodx::Settings& rs, float windows) {
    const float mod = rs.present_white_source == 0 ? renodx_mod_white() : 0.f;
    return rs.present_white_nits > 0.f ? rs.present_white_nits : mod > 0.f ? mod : windows > 0.f ? windows
                                                                                        : rs.diffuse_white_nits;
}

enum class PresentEncodingSource : uint8_t { kAuto, kOverride, kFallbackAuto };

// The back buffer's encoding for a layer (present_path.hpp RunPresentPath): 1 SDR, 2 HDR10, 3 scRGB, 0 not served.
uint32_t present_encoding(const nr::renodx::Settings& s, int space, bool space_set, DXGI_FORMAT format,
                          PresentEncodingSource* source = nullptr) {
    const bool float_format = format == DXGI_FORMAT_R16G16B16A16_FLOAT;
    if (!space_set) space = float_format ? int(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709) : int(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
    const uint32_t automatic = space == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 ? 1u
                               : space == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ? 2u
                               : space == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 ? 3u : 0u;
    uint32_t e = s.present_encoding;
    PresentEncodingSource src = e == 0 ? PresentEncodingSource::kAuto : PresentEncodingSource::kOverride;
    if (e != 0 && automatic != 0 &&
        ((e == 2 && format != DXGI_FORMAT_R10G10B10A2_UNORM && !float_format) || (e == 3 && !float_format))) {
        if (s.frame_reuse) {
            if (source) *source = src;
            return 0;
        }
        e = automatic;
        src = PresentEncodingSource::kFallbackAuto;
    }
    if (e == 0) {
        e = automatic;
        src = PresentEncodingSource::kAuto;
    }
    if (source) *source = src;
    if (e == 2) return format == DXGI_FORMAT_R10G10B10A2_UNORM || float_format ? 2u : 0u;
    if (e == 3) return float_format ? 3u : 0u;
    return e == 1 ? 1u : 0u;
}

void log_renodx_present_encoding(int api_id, uint8_t place_id, const char* place, int layer_number, DXGI_FORMAT format,
                                 bool space_set, int space, uint32_t encoding, uint32_t setting,
                                 PresentEncodingSource source, bool screen_known, IDXGISwapChain* sc) {
    struct State {
        DXGI_FORMAT format;
        bool space_set;
        int space;
        uint32_t encoding;
        uint32_t setting;
        PresentEncodingSource source;
        bool screen_known;
    };
    static std::mutex lock;
    static std::map<std::pair<int, int>, State> last;
    const State cur{format, space_set, space, encoding, setting, source, screen_known};
    {
        std::lock_guard<std::mutex> guard(lock);
        const auto key = std::make_pair((api_id << 8) | int(place_id), layer_number);
        const auto it = last.find(key);
        if (it != last.end() && it->second.format == cur.format && it->second.space_set == cur.space_set &&
            it->second.space == cur.space && it->second.encoding == cur.encoding &&
            it->second.setting == cur.setting && it->second.source == cur.source &&
            it->second.screen_known == cur.screen_known)
            return;
        last[key] = cur;
    }
    const char* enc_name = encoding == 1u ? "SDR"
                         : encoding == 2u ? "HDR10 PQ"
                         : encoding == 3u ? "scRGB" : "unsupported";
    char src_buf[32]{};
    if (source == PresentEncodingSource::kAuto)
        std::snprintf(src_buf, sizeof src_buf, "auto");
    else if (source == PresentEncodingSource::kOverride)
        std::snprintf(src_buf, sizeof src_buf, "override(%u)", unsigned(setting));
    else
        std::snprintf(src_buf, sizeof src_buf, "auto(override=%u)", unsigned(setting));
    log("[nr] RenoDX Present encoding (layer %d, %s): %s (encoding=%u, source=%s, format=%u, space_set=%d, space=%d, screen_known=%d, sc=%p)",
        layer_number, place, enc_name, unsigned(encoding), src_buf, unsigned(format),
        space_set ? 1 : 0, space, screen_known ? 1 : 0, static_cast<void*>(sc));
}

uint32_t w2_present_encoding(int space, bool space_set, DXGI_FORMAT format,bool extended_sdr=false);

// At the swap chain's Present (NR Control's D3D12 Present hook): the RenoDX layers placed there, in layer order, on the
// back buffer.
// `top`: at the Present of the game's own swap chain (game_present_before), before OptiScaler's or the game's frame
// generation - every present there is a game frame, whatever DLSS-G declares; else at the system's Present, which
// generated frames reach too.

// F5 (the NR screenshot) at Present on D3D12: the chain's own pair - the frame as the game presents it (before HUD FIX
// and the layers) and the final one (after the last layer and HUD FIX's composition), every processing's - read back
// once our list is done. The request is taken here (screenshot::recorded), so no stage takes a pair of its own run.
struct PresentShot {
    nr::pe::d3d12shot::Readback pair;   // the copies and the hand-over (nr_d3d12_shot.hpp, shared with the passthrough)
    bool ok = false, done = false;
    bool submitted = false;   // our list with the copies was executed: the buffers are freed only once it is done
    bool prepare(ID3D12Device* device, ID3D12Resource* target) {
        if (!pair.prepare(device, target->GetDesc())) return false;
        nr::pe::screenshot::recorded();
        return ok = true;
    }
    void copy(ID3D12GraphicsCommandList* l, ID3D12Resource* target, int i,
              D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
        if (!ok) return;
        pair.copy(l, target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, i);
    }
    // `hdr`: 0 SDR, 1 scRGB (1.0 = 80 nits), 2 PQ; `layers` the chain's
    void deliver(ID3D12Fence* fence, uint64_t value, uint8_t hdr, size_t layers) {
        if (!ok) return;
        if (fence->GetCompletedValue() < value) {
            HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (e && SUCCEEDED(fence->SetEventOnCompletion(value, e))) WaitForSingleObject(e, 5000);
            if (e) CloseHandle(e);
        }
        if (fence->GetCompletedValue() < value) {   // not done in time: the buffers are kept (the GPU may still write them)
            pair.forget();
            return;   // ~PresentShot abandons the request
        }
        const std::string meta = "path=present\ncomparison=final-picture-before-after-nr\nlayers=" + std::to_string(layers) +
                                 "\nwidth=" + std::to_string(pair.w) + "\nheight=" + std::to_string(pair.h) +
                                 "\nsource_format=" + std::to_string(int(nr::pe::vulkan_colour_format_of(pair.format))) +
                                 "\nhdr_mode=" + std::to_string(hdr) + "\n";
        done = pair.deliver(hdr, meta);
    }
    ~PresentShot() {
        // executed without a proof it finished (a failed Signal): kept; never executed: freed
        if (!submitted) pair.release();
        if (ok && !done) nr::pe::screenshot::abandon("capture_failed", "the Present's pair did not complete");
    }
};

// The swap chain's colour space and the display's HDR white (polled at most once a second: DisplayConfig can block),
// kept for the layers at DLSS-G's evaluate. Synchronized by leaf lock g_dlssg_lock.
PresentPath::Screen screen_of(IDXGISwapChain* sc, DXGI_FORMAT format) {
    int space = 0;
    const bool space_set = nr::pe::menu::colour_space_of(sc, format, &space);
    bool poll_white = false;
    {
        static ULONGLONG polled = 0;
        std::lock_guard<std::mutex> guard(g_dlssg_lock);
        const ULONGLONG now = GetTickCount64();
        if (!polled || now - polled >= 1000) {
            polled = now;
            poll_white = true;
        }
    }
    const float white = poll_white ? sdr_white(sc) : 0.f;
    std::lock_guard<std::mutex> guard(g_dlssg_lock);
    PresentPath::Screen& s = g_present.screen;
    s.space = space;
    s.space_set = space_set;
    s.sc = sc;
    if (poll_white) s.white = white;
    s.known = true;
    return s;
}
PresentPath::Screen screen_snapshot() {
    std::lock_guard<std::mutex> guard(g_dlssg_lock);
    return g_present.screen;
}

// The Present layers at DLSS-G's evaluate (dlssg_layers): recorded on its command list, in place on its back buffer
// (in `back_state` there), before frame generation reads it.
struct DlssgAt {
    ID3D12GraphicsCommandList* list;
    ID3D12Resource* back;
    D3D12_RESOURCE_STATES back_state;
    bool can_wait = false;   // true when `queue` submits `list` (our PreBatch direct queue, or explicit DLSSG.CmdQueue)
};

// `sc` / `queue`: the game's swap chain and the queue it presents on; `at`: at DLSS-G's evaluate instead (sc null,
// `queue` the queue executing `at->list`, for the guides' order).
void present_layers(IDXGISwapChain* sc, ID3D12CommandQueue* queue, bool top, const DlssgAt* at = nullptr) {
    nr::pe::watchdog::Phase phase(at ? "Present layers (at DLSS-G's evaluate)" : "Present layers");
    const nr::asi::hudcap::Own own;   // its commands pass HUD FIX's capture hooks unseen
    // frame reuse's even frames on the D3D12 passthrough: the frame before's second part runs first (after the game's
    // frame, before this Present's list - where the Vulkan stage runs its secondary buffer); outside g_lock, as every
    // ExecuteCommandLists of ours (on_execute)
    nr::pe::d3d12_passthrough::submit_pending(queue);
    std::unique_lock<std::mutex> guard(g_lock);
    if (g_present.hudfix_flushing) return;
    tick_retired();
    ++g_present.presents;
    const std::shared_ptr<const Chain> chain = chain_now();
    std::vector<const Layer*> layers;
    for (const Layer& l : chain->layers)
        if (present_layer(l)) layers.push_back(&l);
    g_present.wanted = !layers.empty();
    if (g_present.hud_tick && std::none_of(layers.begin(), layers.end(), [](const Layer* l){return delayed_layer(*l);}))
        g_present.clear_hud_inputs();
    if (g_present.tool_history.width &&
        (layers.empty() || (!chain->inspect.compare && chain->inspect.apply_model && !nr::pe::screenshot::wants_final())))
        g_present.clear_tool_inputs();
    // no game evaluate for a second (the game in its menus, Present layers alone): the frame's keys here (NR on / off,
    // the screenshot keys), as an evaluate takes them
    if (!layers.empty() && GetTickCount64() - g_present.evaluate_ms.load() > 1000) nr::dlssnr::frame_keys();
    if (g_present.chain_version != chain->version) {   // layers gone or changed processing let go of their features
        g_present.chain_version = chain->version;
        for (auto it = g_present.layers.begin(); it != g_present.layers.end();) {
            // kept: the same layer at Present with the same processing (a layer switched RenoDX <-> wilsjo2 starts
            // afresh: the other style's feature and state go, its guide bookkeeping with them)
            const bool keep = std::any_of(layers.begin(), layers.end(), [&](const Layer* l) {
                return l->cfg.number == it->first && l->cfg.processing == it->second.processing;
            });
            if (keep) { ++it; continue; }
            if (it->second.nr) nr::dlssnr::release_d3d12(it->second.nr);
            it->second.clear_pq();
            if (it->second.w2) nr::asi::wilsjo2_release(it->second.w2);
            it = g_present.layers.erase(it);
        }
    }
    g_present.held = !g_present.layers.empty();
    if (layers.empty()) {
        nr::asi::hudcap::d3d12_present(nullptr, nullptr, nullptr, nullptr, DXGI_FORMAT_UNKNOWN, 0, 0, false);
        hud_report(false, true);
        return;
    }
    ID3D12Device* device = nullptr;
    if (FAILED(at ? at->list->GetDevice(IID_PPV_ARGS(&device)) : queue->GetDevice(IID_PPV_ARGS(&device))) || !device) {
        g_present.skip_mask.fetch_or(0x40u, std::memory_order_relaxed);
        return;
    }
    struct Dev { ID3D12Device* d; ~Dev() { d->Release(); } } hold{device};
    ID3D12Resource* back = nullptr;
    if (at) {
        back = at->back;
        back->AddRef();
    } else {
        IDXGISwapChain3* sc3 = nullptr;
        if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&sc3))) || !sc3) {
            g_present.skip_mask.fetch_or(0x80u, std::memory_order_relaxed);
            return;
        }
        const UINT index = sc3->GetCurrentBackBufferIndex();
        sc3->Release();
        if (FAILED(sc->GetBuffer(index, IID_PPV_ARGS(&back))) || !back) {
            g_present.skip_mask.fetch_or(0x100u, std::memory_order_relaxed);
            return;
        }
    }
    struct Back { ID3D12Resource* r; ~Back() { r->Release(); } } back_hold{back};
    // the back buffer's state where the layers find it and leave it
    const D3D12_RESOURCE_STATES back_state = at ? at->back_state : D3D12_RESOURCE_STATE_PRESENT;
    const D3D12_RESOURCE_DESC bd = back->GetDesc();
    const uint32_t w = uint32_t(bd.Width), h = bd.Height;
    const DXGI_FORMAT format = writable(bd.Format);
    const PresentPath::Screen screen = at ? screen_snapshot() : screen_of(sc, bd.Format);
    const int space = screen.space;
    const bool space_set = screen.space_set;
    const float windows_white = screen.white;   // the white for HDR
    struct Run { const Layer* layer; uint32_t encoding; float white; };
    std::vector<Run> runs;
    bool unusable = false;
    const bool plain = bd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && bd.DepthOrArraySize == 1 && bd.SampleDesc.Count == 1;
    // wilsjo2's finished picture (the fork's colour space defaults to ours): scRGB needs RGBA16F, HDR10 (PQ)
    // and SDR R8G8B8A8_UNORM or R10G10B10A2_UNORM; anything else is refused. 1 SDR, 2 PQ, 3 scRGB, 0 refused.
    const int w2_space = space_set ? space
                         : int(bd.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709
                                                                          : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
    // (an 8-bit BGRA back buffer too, as on D3D11 / Vulkan - one rule, w2_present_encoding)
    const uint32_t w2_default = plain ? w2_present_encoding(space, space_set, format) : 0u;
    bool w2_served=false;
    static uint32_t w2_said = ~0u;
    bool w2_any = false;
    for (const Layer* l : layers) {
        if (!renodx_layer(*l)) {
            const uint32_t w2_encoding=w2_default?w2_default:plain && l->w2.frame_reuse?w2_present_encoding(space,space_set,format,true):0;
            w2_served|=w2_encoding!=0;
            w2_any = true;
            if (w2_encoding != w2_said) {
                w2_said = w2_encoding;
                if (w2_encoding)
                    log("[nr] wilsjo2 Present encoding: %s (DXGI %u, colour space %d)", w2_encoding == 2 ? "HDR10 PQ" :
                        w2_encoding == 3 ? "scRGB" : "SDR", unsigned(bd.Format), w2_space);
                if (!w2_encoding)
                    log("[nr] wilsjo2 finished picture: this screen colour format is not supported (colour space %d, "
                        "format %u)", w2_space, unsigned(bd.Format));
            }
            if (w2_encoding) runs.push_back({l, w2_encoding, 203.0f});
            else {
                g_present.layers[l->cfg.number].w2_reset = true;
                layer_note(*l, 2, 3, "Present cannot serve this swap chain's colour format (wilsjo2)");
            }
            continue;
        }
        const nr::renodx::Settings& rs = l->cfg.renodx.values;
        PresentEncodingSource enc_src = rs.present_encoding == 0
            ? PresentEncodingSource::kAuto : PresentEncodingSource::kOverride;
        const uint32_t e = plain ? present_encoding(rs, space, space_set, format, &enc_src) : 0u;
        const uint8_t place_id = at ? 2u : top ? 1u : 0u;
        const char* place = at ? "DLSS-G evaluate" : top ? "game Present" : "system Present";
        log_renodx_present_encoding(0, place_id, place, row_number(*l), bd.Format, space_set, space, e,
                                    rs.present_encoding, enc_src, screen.known, at ? screen.sc : sc);
        if (!e) {
            unusable = true;
            layer_note(*l, 2, 3, "Present cannot serve this swap chain's colour format");
            if(reuse_layer(*l))nr::pe::control::layer_reuse_failed(row_number(*l),nr::frame_reuse::unsupported_format);
            continue;
        }
        runs.push_back({l, e, e == 1u ? 0.f : present_white_of(rs, windows_white)});
    }
    g_present.unusable_w2 = w2_any && !w2_served;
    if (unusable != g_present.unusable.exchange(unusable)) {
        if (unusable)
            log("[nr] Present layers: this swap chain cannot be served (colour space %d%s, format %u); the RenoDX ones do "
                "not run until it can (never in another place)", space, space_set ? "" : " (not set)", unsigned(bd.Format));
        else
            log("[nr] Present layers: the swap chain can be served again");
    }
    g_present.served_ms = GetTickCount64();   // a Present of the game's reached its layers (evaluates: Present is alive)
    g_present.skip_mask.store(0u, std::memory_order_relaxed);
    // HUD FIX's capture (nr_asi_hudcap.hpp): armed for Auto and Captured, its verdict on this frame
    const uint32_t hud_mode = chain->hud.mode;
    nr::asi::hudcap::set_capture_wanted(hud_mode == 1 || hud_mode == 3);   // (its view bookkeeping: only then)
    // and frame generation's HUD-less frame (Auto's first choice, Game): what the game handed it this frame
    const nr::asi::hudcap::Frame hud_cap = nr::asi::hudcap::d3d12_present(
        device, sc, queue, back, format, w, h, !runs.empty() && (hud_mode == 1 || hud_mode == 3),
        !runs.empty(),   // (every mode: fg_delta below)
        hud_mode == 1 || hud_mode == 2);   // copies on the hand-over's own command list only for HUD FIX (as 0.0.8.1)
    const bool hud_fg = hud_cap.fg.seen && hud_cap.fg.copy && hud_cap.fg.hudless && (hud_mode == 1 || hud_mode == 2);
    const bool hud_captured = hud_fg || (hud_cap.result == nr::asi::hudcap::Result::kCaptured && hud_cap.hudless);
    ID3D12Resource* const hud_hudless = hud_fg ? hud_cap.fg.copy : hud_cap.hudless;
    // (the chain capture: the copy of the final pass's input; until it is trusted the layers run on the frame itself and
    // the copy only says where the HUD is - source 5)
    const bool hud_chain_check = hud_captured && !hud_fg && hud_cap.chain;   // (checked on the GPU every frame: source 5 / 6)
    hud_report(!runs.empty(), true, hud_captured && !hud_fg, hud_cap.why, true, hud_fg, hud_cap.fg.why, hud_cap.fg.source,
               hud_cap.broken, hud_cap.fg.offered || (hud_cap.fg.seen && hud_cap.fg.hudless),
               hud_cap.result == nr::asi::hudcap::Result::kCaptured && hud_cap.hudless,
               !hud_cap.chain || hud_fg ? nullptr : NR_N("captured: the final pass's input"));
    if (runs.empty()) return;
    // Frame generation (present_path.hpp RunPresentPath): a matching DLSS-G declaration is authoritative; without one
    // the cadence of presents against fresh captures, over windows (nr_present_cadence.hpp)
    ULONGLONG now_ms = GetTickCount64();
    g_present.back_w = w;
    g_present.back_h = h;
    const auto fresh = [&](const GuideSet& gs) {
        return gs.serial && !gs.pending_evaluate && aspect_matches(gs.out_w, gs.out_h, w, h) &&
               (guide_age(g_present.presents, gs.captured_at) <= kPresentGuideMaxAge * g_present.multiplier ||
                guide_age(now_ms, gs.captured_ms) <= kPresentGuideMaxAgeMs);
    };   // (the age in presents: generated ones included, where they reach this hook)
    const auto& decl = g_present.declaration;
    const uint32_t declared = decl.multiplier && decl.w == w && decl.h == h &&
                                      (now_ms - decl.ms <= 1000 || g_present.presents - decl.presents <= 8 * decl.multiplier)
                                  ? decl.multiplier : 0u;
    const Run* first_renodx = nullptr;
    for (const Run& run : runs)
        if (renodx_layer(*run.layer)) { first_renodx = &run; break; }
    const auto mode = static_cast<nr::pe::present::FgSource>(
        first_renodx ? first_renodx->layer->cfg.renodx.values.present_fg_source : 0u);
    const bool any_fresh = std::any_of(std::begin(g_present.sets), std::end(g_present.sets), fresh);
    if (g_present.cadence.observe(int64_t(now_ms) * 1'000'000, g_present.cadence_captures,
                                  now_ms >= g_present.cadence_ambiguous_until_ms && any_fresh, declared, mode)) {
        const uint32_t m = g_present.cadence.multiplier;
        const bool flipped = (m == 1) != (g_present.multiplier == 1);
        g_present.multiplier = m;
        const std::string what = !flipped ? "now " + std::to_string(m) + "x"
                                 : m > 1    ? "detected (" + std::to_string(m) + "x)" : std::string("no longer detected");
        log("[nr] Present layers: %.3f presents per game frame: frame generation %s; source=%s; RenoDX layers run %s",
            double(g_present.cadence.cadence), what.c_str(),
            g_present.cadence.declared ? "DLSSG.MultiFrameCount"
            : g_present.cadence.source == nr::pe::present::FgSource::kLegacyTiming ? "legacy timing" : "stable timing",
            at  ? "at DLSS-G's evaluate: once a game frame, frame generation made from their picture"
            : top ? "at the game's own Present: once a game frame, frame generation made from their picture"
            : first_renodx && first_renodx->layer->cfg.renodx.values.present_frames == 1
                ? "on the first present after each game frame (NRPresentFrames=1)"
                : m > 1 ? "on every present, motion scaled by 1/multiplier (NRPresentFrames=0)"
                        : "on every present (NRPresentFrames=0)");
    }
    // The presents a game frame has HERE: one at the game's own Present (generated frames never pass it)
    const uint32_t multiplier = top ? 1u : std::max(g_present.multiplier, 1u);
    {   // Frame generation's presents as they come (PBZ: flicker at Present with DLSS-G): 32 lines after the first
        // detection and after each change of the multiplier, four times at most
        static uint32_t trace_left = 0, traces = 0, traced_multiplier = 1;
        if (multiplier != traced_multiplier && traces < 4) { trace_left = 32; ++traces; }
        traced_multiplier = multiplier;
        if (trace_left) {
            --trace_left;
            uint64_t newest = 0, newest_at = 0;
            {
                std::lock_guard<std::mutex> cg(g_capture_lock);
                for (const GuideSet& gs : g_present.sets)
                    if (gs.serial > newest) { newest = gs.serial; newest_at = gs.captured_at; }
            }
            log("[nr] Present trace: present %llu, %ux, guides #%llu from %lld presents ago, HUD FIX %s%s%s",
                static_cast<unsigned long long>(g_present.presents), multiplier, static_cast<unsigned long long>(newest),
                newest ? static_cast<long long>(g_present.presents - newest_at) : -1ll,
                hud_fg ? "frame generation's HUD-less frame" : hud_captured ? "captured" : "none",
                hud_fg && hud_cap.fg.substitute ? " (NR's answer handed to frame generation)" : "",
                hud_fg && hud_cap.fg.copied ? " (copied on the game's list)" : "");
        }
    }
    if (!ensure_ring(device) || !ensure_texture(device, g_present.target, g_present.target_state, format, w, h)) return;
    // The ring's next slot, waited for (bounded) while a Present of eight ago still runs
    const uint32_t slot = uint32_t((g_present.submitted + 1) % kPresentRing);
    uint64_t done = g_present.fence->GetCompletedValue();
    if (done == UINT64_MAX) return;
    if (!at && done < g_present.slot_value[slot]) {   // (at DLSS-G's evaluate the ring is not used)
        if (g_present.slot_wait_off) return;
        // the event may still hold an older wait's signal (one that timed out and completed later): the fence's own
        // value, read after the wake, is what says the slot is free
        ResetEvent(g_present.event);
        if (FAILED(g_present.fence->SetEventOnCompletion(g_present.slot_value[slot], g_present.event))) return;
        ID3D12Fence* const fence_was = g_present.fence;
        ID3D12Resource* const target_was = g_present.target;
        const uint64_t waited_for = g_present.slot_value[slot], submitted_was = g_present.submitted;
        guard.unlock();
        const uint64_t wait_from = pacing_us();
        const bool completed = WaitForSingleObject(g_present.event, kPresentSlotWaitMs) == WAIT_OBJECT_0;
        ++g_pacing.waits;
        g_pacing.wait_us += pacing_us() - wait_from;
        guard.lock();
        // the lock was let go: the ring and the copy may have been made anew meanwhile (another device, a resize), or
        // another Present took the slot: this one leaves the frame alone
        if (g_present.device != device || !g_present.list || !g_present.target || g_present.fence != fence_was ||
            g_present.target != target_was || g_present.slot_value[slot] != waited_for || g_present.submitted != submitted_was)
            return;
        done = g_present.fence->GetCompletedValue();
        if (done == UINT64_MAX) return;
        if (!completed || done < waited_for) {
            g_present.slot_wait_off = true;
            log("[nr] Present layers: a command list slot was still on the GPU after %u ms; that Present keeps the game's "
                "image, and Presents stop waiting until a slot frees on its own", unsigned(kPresentSlotWaitMs));
            return;
        }
    }
    if (!at) {
        g_present.slot_wait_off = false;
        now_ms = GetTickCount64();
    }
    // HUD FIX's chain capture: the count this slot's last list read back (the slot is free: its list is done)
    if (!at && g_present.hud_rb && g_present.hud_rb_image[slot] && done >= g_present.slot_value[slot]) {
        const D3D12_RANGE range{size_t(slot) * 512, size_t(slot) * 512 + 16};
        void* mapped = nullptr;
        if (SUCCEEDED(g_present.hud_rb->Map(0, &range, &mapped)) && mapped) {
            uint32_t counts[4];
            std::memcpy(counts, static_cast<const uint8_t*>(mapped) + size_t(slot) * 512, sizeof counts);
            const D3D12_RANGE none{0, 0};
            g_present.hud_rb->Unmap(0, &none);
            nr::asi::hudcap::chain_checked(g_present.hud_rb_image[slot], counts[0], g_present.hud_rb_total[slot]);
        }
        g_present.hud_rb_image[slot] = 0;
    }
    // Our own list and DLSS-G calls with a known submission queue (PreBatch direct queue or explicit DLSSG.CmdQueue)
    // can order their queue behind a submitted producer signal via GPU-side Wait; otherwise prior completion is needed.
    const bool can_wait = !at || at->can_wait;
    ID3D12CommandQueue* const real_queue = queue ? nr::pe::split::unwrap_d3d12_object(queue) : nullptr;
    ID3D12CommandList* const real_at_list = at ? nr::pe::split::unwrap_d3d12_object(static_cast<ID3D12CommandList*>(at->list)) : nullptr;
    const nr::gpu::Ticket at_ticket = real_at_list ? nr::gpu::find(real_at_list) : nr::gpu::Ticket{};
    bool ordered[kD12GuideSets] = {};
    ID3D12CommandQueue* capture_queue[kD12GuideSets] = {};
    bool capture_unsubmitted[kD12GuideSets] = {};
    {
        std::lock_guard<std::mutex> cg(g_capture_lock);
        for (uint32_t k = 0; k < kD12GuideSets; ++k) {
            const GuideSet& gs = g_present.sets[k];
            capture_queue[k] = gs.queue;
            capture_unsubmitted[k] = gs.list != nullptr;
            if (!gs.serial || gs.pending_evaluate) continue;
            if (real_at_list && gs.list == real_at_list && at_ticket && gs.list_ticket == at_ticket) {
                ordered[k] = true;
            } else if (!gs.list && gs.queue) {
                if (can_wait && gs.queue == real_queue) ordered[k] = true;
                else if (gs.fence && gs.value) {
                    const auto done = gs.fence->GetCompletedValue();
                    ordered[k] = done != UINT64_MAX && (done >= gs.value || can_wait);
                }
            }
        }
    }
    // RenoDX's guides: the newest fresh one of the back buffer's aspect
    GuideSet* guides = nullptr;
    uint64_t newest_any = 0;   // (the newest captured at all: one not yet ordered before this list is said below)
    int newest_idx = -1;
    for (uint32_t k = 0; k < kD12GuideSets; ++k) {
        GuideSet& gs = g_present.sets[k];
        if (gs.serial && fresh(gs) && gs.serial > newest_any) {
            newest_any = gs.serial;
            newest_idx = int(k);
        }
        if (!ordered[k] || !fresh(gs) || (guides && gs.serial < guides->serial)) continue;
        guides = &gs;
    }
    {   // (diagnostic, at most every 5 s: a newer capture exists than the one this Present may read - the game's frame on
        // another queue not known done or still unsubmitted; at DLSS-G's evaluate a picture of this frame then gets older vectors)
        static ULONGLONG said_ms = 0;
        const ULONGLONG now_ms = GetTickCount64();
        if (newest_any && (!guides || guides->serial < newest_any)) {
            const uint64_t stale_count = g_present.stale_guides.fetch_add(1u, std::memory_order_relaxed) + 1u;
            if (now_ms - said_ms >= 5000) {
                said_ms = now_ms;
                log("[nr] Present layers%s: the newest guides (capture %llu, producer queue %p%s) are not yet ordered before "
                    "this list (queue %p, can_wait=%d, stale=%llu): %s",
                    at ? " at DLSS-G's evaluate" : "", (unsigned long long)newest_any,
                    newest_idx >= 0 ? static_cast<void*>(capture_queue[newest_idx]) : nullptr,
                    newest_idx >= 0 && capture_unsubmitted[newest_idx] ? ", unsubmitted" : "",
                    static_cast<void*>(real_queue), can_wait ? 1 : 0, (unsigned long long)stale_count,
                    guides ? ("capture " + std::to_string(guides->serial) + " read instead").c_str() : "none read");
            }
        }
    }
    ID3D12GraphicsCommandList* l = at ? at->list : g_present.list;
    if (!at) {
        if (FAILED(g_present.allocators[slot]->Reset()) || FAILED(l->Reset(g_present.allocators[slot], nullptr))) return;
        nr::gpu::reset(l);
    }
    nr::pe::control::PresentEvaluation present_eval;
    nr::gpu::Scope recording(nr::asi::hudcap::d3d12_recording(nr::pe::split::unwrap_d3d12_object(l)));
    nr::asi::hudcap::d3d12_use_chain(hud_cap);
    g_d12_uses.touch();
    // An unsplit frame reuse network run's parts (nr::pe::PresentPieces): further lists of this slot, executed in the order
    // handed out after `l` - each its own GPU job (a compositor's work waits for one part, not the whole network). Not at
    // DLSS-G's evaluate: its list is the game's, submitted by it. `parts`: the lists handed out this Present.
    std::vector<ID3D12GraphicsCommandList*> parts;
    nr::pe::PresentPieces pieces;
    if (!at) pieces.next_d3d12 = [&parts, device, slot] {
        ID3D12GraphicsCommandList* const next = nr::pe::d3d12_piece_begin(device, g_present.pieces[slot], parts, "Present layers");
        // (reset inside a D3D12 Direct record - the passthrough's stage asking for its next part - the hooks do not see it)
        if (next && nr::pe::d3d12_direct::in_record())
            nr::pe::d3d12_direct::own_list_opened(next, g_present.pieces[slot][parts.size() - 1].allocator);
        return next;
    };
    pieces.staged = !at && pace::parts_possible();   // (execute_d3d12_parts_staged: the held present between the parts)
    const nr::pe::PiecesOn pieces_on(at ? nullptr : &pieces);
    // NRFrameReuse's even frames with frame generation: this frame's inputs it was handed valid until the present,
    // copied for the next Present (nr_asi_hudcap.hpp fg_delay)
    if (!at) nr::asi::hudcap::fg_delay_present(l);
    // The first layer, a RenoDX one, reads the back buffer itself (a shader resource view) and stores its answer
    // into our copy, which then goes back as before - the copy of the back buffer into ours goes (4K RGBA16F 0.11 ms,
    // 8-bit 0.03). Only where nothing else reads our copy before that layer: no HUD FIX, comparison, hold, F5 pair or
    // frame generation hand-over, the back buffer in our copy's format, a device that takes it in place
    // (d12_reads_in_place). Whatever reads our copy before the layer has written it fills it first (fill_target).
    // NR_PRESENT_READ_BACK=0: the copy as before.
    static const bool read_back_off = [] { const char* e = std::getenv("NR_PRESENT_READ_BACK"); return e && e[0] == '0'; }();
    bool read_back = false;
    const bool srgb_back = bd.Format != format;
    const bool pt_direct = nr::pe::d3d12_passthrough::enabled() &&
                           nr::pe::d3d12_passthrough::canary() == nr::pe::d3d12_passthrough::Canary::kHit;
    if (!read_back_off && !at && (bd.Format == format || (srgb_back && pt_direct)) && renodx_layer(*runs.front().layer) && !reuse_layer(*runs.front().layer) &&
        d12_reads_in_place(device) && !nr::pe::screenshot::wants_final()) {
        std::vector<const Layer*> rl;
        for (const Run& run : runs) rl.push_back(run.layer);
        size_t a0 = 0, b0 = 0;
        // a captured HUD-less frame the layers run on (HUD FIX, frame generation's) needs our copy first
        const bool hud_any = hud_fg || (hud_cap.result == nr::asi::hudcap::Result::kCaptured && hud_cap.hudless);
        const bool fg_any = hud_cap.fg.seen && hud_cap.fg.substitute && hud_cap.fg.copy && hud_cap.fg.game && !hud_fg;
        read_back = !hud_any && !fg_any && !inspect_span(chain->inspect, rl, true, &a0, &b0) &&
                    chosen_index(chain->inspect, rl) < 0 && !g_present.hold.held;
    }
    D3D12_RESOURCE_STATES back_now = D3D12_RESOURCE_STATE_COPY_SOURCE;   // where the back buffer is until the end
    bool filled = !read_back;
    if (read_back) {
        back_now = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        transition(l, back, back_state, back_now);
        transition(l, g_present.target, g_present.target_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    } else {
    transition(l, back, back_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    transition(l, g_present.target, g_present.target_state, D3D12_RESOURCE_STATE_COPY_DEST);
    l->CopyResource(g_present.target, back);
    transition(l, g_present.target, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    struct HudFixFlushCtx {
        std::unique_lock<std::mutex>* guard;
        ID3D12Device* device;
        ID3D12CommandQueue* queue;
        ID3D12GraphicsCommandList* list;
        ID3D12CommandAllocator* alloc;
        ID3D12Fence* fence;
        HANDLE event;
        uint32_t slot;
        const nr::asi::hudcap::Frame* hud_cap;
        std::vector<GuideSet*>* readable;
        ID3D12Resource* back;
        D3D12_RESOURCE_STATES* back_now;
        D3D12_RESOURCE_STATES back_state;
        bool split_done;
        bool list_closed;
        bool state_lost;
    };
    auto hudfix_flush_cb = [](void* p) -> bool {
        auto* c = static_cast<HudFixFlushCtx*>(p);
        // Restore the swap-chain back buffer to back_state BEFORE closing the first-half list so
        // even if the split fails after ExecuteCommandLists and present_layers returns early, the
        // GPU leaves the back buffer in PRESENT state.
        if (c->back && c->back_now && *c->back_now != c->back_state) {
            transition(c->list, c->back, *c->back_now, c->back_state);
            *c->back_now = c->back_state;
        }
        if (FAILED(c->list->Close())) { c->list_closed = true; return false; }
        c->list_closed = true;
        const uint64_t val = ++g_present.submitted;
        ID3D12CommandList* one[] = {c->list};
        ID3D12CommandQueue* const q = c->queue;
        ID3D12Fence* const f = c->fence;
        HANDLE const ev = c->event;
        ID3D12Device* const dev = c->device;
        ID3D12GraphicsCommandList* const lst = c->list;
        ID3D12CommandAllocator* const alc = c->alloc;
        const uint32_t sl = c->slot;
        const uint64_t prev_slot_val = g_present.slot_value[sl];
        // Reserve the ring slot and mark in-flight readable guides BEFORE unlocking g_lock so
        // neither a concurrent present_layers() nor capture_guides() can touch them during the wait.
        g_present.target_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        g_present.hudfix_flushing = true;
        g_present.slot_value[sl] = val;
        if (c->readable)
            for (GuideSet* gs : *c->readable) { gs->read_value = val; gs->read_order = ++g_present.reads; }
        f->AddRef();
        lst->AddRef();
        alc->AddRef();
        c->guard->unlock();
        q->ExecuteCommandLists(1, one);
        const HRESULT sig = q->Signal(f, val);
        DWORD wr = WAIT_FAILED;
        if (SUCCEEDED(sig)) {
            ResetEvent(ev);
            if (SUCCEEDED(f->SetEventOnCompletion(val, ev)))
                wr = WaitForSingleObject(ev, 2500);
        }
        const uint64_t done_v = f->GetCompletedValue();
        const HRESULT rem = dev->GetDeviceRemovedReason();
        c->guard->lock();
        g_present.hudfix_flushing = false;
        const bool valid = g_present.device == dev && g_present.list == lst && g_present.fence == f && g_present.allocators[sl] == alc;
        f->Release();
        lst->Release();
        alc->Release();
        if (!valid) {
            c->state_lost = true;
            return false;
        }
        if (FAILED(sig)) g_present.slot_value[sl] = prev_slot_val;
        auto retire_readable_on_fail = [&] {
            // ExecuteCommandLists already transitioned readable guides to NON_PIXEL_SHADER_RESOURCE;
            // retiring them avoids leaving mismatched resource states when present_layers returns early.
            if (!c->readable) return;
            for (GuideSet* gs : *c->readable) {
                release_resource(gs->motion);
                if (gs->depth && gs->depth_state != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) {
                    release_resource(gs->depth);
                    gs->depth_state = D3D12_RESOURCE_STATE_COPY_DEST;
                }
                gs->serial = 0;
                if (FAILED(sig)) gs->read_value = 0;
            }
            c->readable->clear();
        };
        if (FAILED(sig) || wr != WAIT_OBJECT_0 || done_v < val || FAILED(rem)) {
            retire_readable_on_fail();
            return false;
        }
        if (FAILED(alc->Reset()) || FAILED(lst->Reset(alc, nullptr))) {
            retire_readable_on_fail();
            return false;
        }
        c->list_closed = false;
        ID3D12GraphicsCommandList* const real_lst = nr::pe::split::unwrap_d3d12_object(lst);
        nr::gpu::reset(real_lst);
        nr::gpu::current() = nr::asi::hudcap::d3d12_recording(real_lst);
        if (c->hud_cap) nr::asi::hudcap::d3d12_use_chain(*c->hud_cap);
        g_d12_uses.touch();
        c->split_done = true;
        return true;
    };
    const auto can_hudfix_split = [&] {
        return !at && parts.empty() && l == g_present.list && g_present.event &&
               g_present.hudfix_warmed_device != device &&
               nr::pe::d3d12_passthrough::enabled() &&
               nr::pe::d3d12_passthrough::canary() == nr::pe::d3d12_passthrough::Canary::kHit;
    };
    bool hudfix_list_broken = false;
    const auto fill_target = [&] {   // our copy made now, for whatever reads it before the first layer wrote it
        if (filled) return;
        filled = true;
        transition(l, back, back_now, D3D12_RESOURCE_STATE_COPY_SOURCE);
        transition(l, g_present.target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
        l->CopyResource(g_present.target, back);
        transition(l, g_present.target, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        transition(l, back, D3D12_RESOURCE_STATE_COPY_SOURCE, back_now);
    };
    // (a wilsjo2 layer's frame reuse on the D3D12 passthrough evens frames only as this Present's one layer)
    nr::asi::wilsjo2_note_present_runs(uint32_t(runs.size()));
    std::vector<const Layer*> run_layers;
    for (const Run& run : runs) run_layers.push_back(run.layer);
    size_t ia = 0, ib = 0;
    const bool inspect = inspect_span(chain->inspect, run_layers, true, &ia, &ib) && inspect_format(format);
    const long held = chosen_index(chain->inspect, run_layers);
    const bool want_shot = nr::pe::screenshot::wants_final();
    // F5 / Compare where a delayed layer (frame reuse) is in the compared span: the picture shown
    // is paired with the frame it came from (frame_pair tags through the layers), saved where the span starts - a shot's
    // the chain's input, Compare's its first layer's (both at once when that is the chain's start). HUD FIX: the shown
    // frame's own inputs (defer_shot, and Compare's off side at its end).
    const size_t pair_from = inspect ? ia : 0;
    const bool delayed_span = !runs.empty() && std::any_of(run_layers.begin() + pair_from,
        run_layers.begin() + (want_shot ? runs.size() : ib + 1), [](const Layer* layer) { return delayed_layer(*layer); });
    const bool pair_tools = !at && (want_shot || inspect) && !chain->hud.mode && (!inspect || !want_shot || ia == 0) &&
                            delayed_span;
    const bool defer_shot = want_shot && !at && chain->hud.mode && !runs.empty() &&
                            std::any_of(run_layers.begin(), run_layers.end(), [](const Layer* layer) { return delayed_layer(*layer); });
    // (defer_shot too: a stage's own screenshot - the session's, Direct's - is not taken mid-chain while this one waits)
    nr::frame_pair::Observation pair(pair_tools || defer_shot);
    bool pair_copy_failed = false;
    if (!pair_tools) g_present.clear_tool_inputs();
    // The final comparison's off side includes the game's HUD, even if HUD FIX runs NR on a HUD-less copy.
    const bool compare_before_hud = inspect && chain->inspect.layer == 0 && chain->hud.mode != 0;
    if (compare_before_hud) {
        fill_target();
        inspect_copy(l, device, g_present.inspect_off, g_present.inspect_off_state, g_present.target);
    }
    PresentShot shot;   // F5: the frame as the game presents it
    if (want_shot && !pair_tools && !defer_shot) {
        if (at)   // its pair needs our own submission's fence to read back
            nr::pe::screenshot::fail("unsupported_present", "the Present layers run at DLSS-G's evaluate (DLSS-G through "
                                     "NGX): the final picture's pair is not taken there");
        else if (shot.prepare(device, g_present.target))
            shot.copy(l, g_present.target, 0);
    }
    // The guide sets read by this Present, shader-readable for it and back to COPY_DEST after
    std::vector<GuideSet*> readable;
    auto read = [&](GuideSet* gs, const Layer& layer) {
        if (std::find(readable.begin(), readable.end(), gs) != readable.end()) return true;
        // gs belongs to g_present.sets. Once published under g_capture_lock
        // its successful signal is immutable until recapture under g_lock.
        const size_t index = size_t(gs - g_present.sets);
        if (!ordered[index] || !order_guide(*gs, queue, can_wait, at ? at->list : nullptr, at_ticket)) {
            ordered[index] = false;
            layer_note(layer, 2, 3, "the guide queue could not be synchronized");
            return false;
        }
        if (gs->depth && gs->depth_state != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
            transition(l, gs->depth, gs->depth_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        transition(l, gs->motion, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        readable.push_back(gs);
        return true;
    };
    bool ran = false;
    namespace route = nr::pe::renodx_route;
    // [Inspect]: the Present layers compared (the final picture is theirs: Present is the last placement), the frame
    // taken before the first of them and shown after the last
    if (held < 0 && g_present.hold.held) {   // the hold moved off these layers: the held one back to live
        g_hold_released.insert(g_present.hold.layer);
        g_present.hold.held = false;
    }
    // HUD FIX: the frame before the layers kept; composed after the last of them (before a final-picture comparison
    // shows it). Captured (Auto's first choice) or frame generation's HUD-less frame: the layers run on that copy
    // without the HUD, the difference of the two is the HUD (source 2); without one HUD FIX does nothing.
    uint32_t hud_source = hud_captured ? (hud_chain_check ? 5u : 2u) : 0u;   // hud_captured: FG's too
    bool hud = false;
    if (hud_source && !runs.empty()) {
        PresentPath& P = g_present;
        hud = ensure_texture(device, P.hud_back, P.hud_back_state, format, w, h) &&
              ensure_texture(device, P.hud_stats, P.hud_stats_state, DXGI_FORMAT_R32_UINT, kHudStatsW, kHudStatsH);
        if (!hud && !P.hud_said) { P.hud_said = true; log("[nr] HUD FIX: its textures could not be made; it does not run"); }
        const auto copy = [&](ID3D12Resource* from, ID3D12Resource* to) {
            transition(l, from, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            transition(l, to, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
            l->CopyResource(to, from);
            transition(l, to, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            transition(l, from, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        };
        if (hud) {
            copy(P.target, P.hud_back);   // (HUD FIX runs only with a HUD-less frame: our copy is made, not read back)
            if (hud_fg && !hud_cap.fg.copied) {   // frame generation's HUD-less frame, valid until the present: copied now
                transition(l, hud_cap.fg.game, hud_cap.fg.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
                transition(l, hud_cap.fg.copy, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
                l->CopyResource(hud_cap.fg.copy, hud_cap.fg.game);
                transition(l, hud_cap.fg.copy, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                transition(l, hud_cap.fg.game, D3D12_RESOURCE_STATE_COPY_SOURCE, hud_cap.fg.state);
            }
            // Read alpha from a separately tagged UI only after the pairing/lifetime gate in hudcap.
            // Copied to a typed texture in the UI's own format group (hudcap::ui_alpha_format: a TYPELESS source, DXGI 27
            // in a game seen, or a BGRA8 / 10-bit one beside any SDR swap chain); an HDR back buffer keeps the RGB
            // difference (the UI was blended before the PQ / scRGB encoding, its alpha does not hold there)
            const DXGI_FORMAT ui_format = hud_fg && hud_cap.fg.ui ? nr::asi::hudcap::ui_alpha_format(hud_cap.fg.ui->GetDesc().Format)
                                                                  : DXGI_FORMAT_UNKNOWN;
            const bool sdr_back = w2_present_encoding(space, space_set, bd.Format) == 1u;
            if (ui_format != DXGI_FORMAT_UNKNOWN && sdr_back &&
                ensure_texture(device, P.hud_ui, P.hud_ui_state, ui_format, w, h)) {
                transition(l, hud_cap.fg.ui, hud_cap.fg.ui_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
                transition(l, P.hud_ui, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
                l->CopyResource(P.hud_ui, hud_cap.fg.ui);
                transition(l, P.hud_ui, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                transition(l, hud_cap.fg.ui, D3D12_RESOURCE_STATE_COPY_SOURCE, hud_cap.fg.ui_state);
                hud_source = 1; // existing HUD_COMPOSE UI.a path; no alpha estimation or dilation
            }
            if (hud_fg && P.hud_ui_report != int(hud_source == 1)) {
                P.hud_ui_report = int(hud_source == 1);
                log("[nr] HUD FIX alpha: %s (XeSS presentId %u)", hud_source == 1 ?
                    "authored UI.a, paired full-frame SDR texture"
                    : hud_cap.fg.ui && !sdr_back ? "the back buffer is HDR; RGB-difference fallback"
                                                 : "no paired UI; RGB-difference fallback", hud_cap.fg.ui_frame);
            }
            if (hud_captured && !hud_chain_check) copy(hud_hudless, P.target);   // the layers run on the frame without its HUD
            // the chain capture's copy where it fits the frame (else the frame: the composition then takes NR's answer
            // whole), decided on the GPU before the layers; not recorded: the layers run on the frame
            if (hud_chain_check) {
                const bool need_split = can_hudfix_split();
                HudFixFlushCtx fctx{&guard, device, queue, l, P.allocators[slot], P.fence, P.event, slot, &hud_cap, &readable, back, &back_now, back_state, false, false, false};
                const bool sel_ok = nr::asi::hudfix_select_d3d12(l, device, P.hud_back, hud_hudless, P.hud_stats, P.target, w, h,
                                                                 need_split ? +hudfix_flush_cb : nullptr,
                                                                 need_split ? &fctx : nullptr);
                if (need_split && sel_ok && fctx.split_done && !fctx.state_lost) P.hudfix_warmed_device = device;
                if (fctx.list_closed || fctx.state_lost) {
                    if (fctx.list_closed && !fctx.state_lost)
                        nr::pe::control::hud_facts("nothing this frame: its composition could not be recorded", nullptr, nullptr, nullptr);
                    return;
                }
            }
        }
    }
    // Frame generation reads the game's HUD-less frame at the present: FSR and XeSS frame generation interpolate the
    // HUD-less frames and take, as HUD, the pixels where the presented frame differs from it (FSR: by 10 % in a channel,
    // ffx_frameinterpolation_inpainting.h). The layers change the presented frame only, so the generated frames were made
    // from frames without NR and NR's change partly pasted on as HUD - each generated frame weaker than the real ones
    // (FSR frame generation with the game's HUD-less frame: NR's strength alternating 9-7-9-7). Unless HUD FIX runs the
    // layers on that frame itself (hud_fg, which hands NR's answer over), the HUD-less frame gets the layers' change:
    //     HUD-less' = HUD-less + (presented - frame before the layers),
    // so frame generation interpolates frames with NR and finds the same HUD as before (presented - HUD-less' = frame
    // before the layers - HUD-less). The game's resource is written as hud_fg writes it (the substitute rule: only a
    // hand-over frame generation reads at this present). The frame before: HUD FIX's copy of the back buffer, else ours.
    bool fg_delta = hud_cap.fg.seen && hud_cap.fg.substitute && hud_cap.fg.copy && hud_cap.fg.game && !hud_fg;
    if (fg_delta) {
        const D3D12_RESOURCE_DESC gd = hud_cap.fg.game->GetDesc(), cd = hud_cap.fg.copy->GetDesc();
        // the game's frame is only copied (CopyResource: one typeless group is enough; a game's RGBA8 HUD-less frame can
        // be TYPELESS, DXGI 27, beside an R8G8B8A8_UNORM swap chain); the shader reads our copy, made in the swap chain's
        // format. The same group rule as the capture's (hudcap fg_note), so the two can never disagree again.
        using nr::asi::hudcap::copy_group;
        if (copy_group(gd.Format) != copy_group(format) || gd.Width != w || gd.Height != h || cd.Format != format ||
            cd.Width != w || cd.Height != h) {
            fg_delta = false;
            static uint32_t said = ~0u;
            if (said != uint32_t(gd.Format))
                log("[nr] Present layers: %s's HUD-less frame (DXGI format %u, %llux%u) is not the swap chain's (%u, %ux%u): "
                    "it keeps the frame without NR", hud_cap.fg.source, unsigned(gd.Format),
                    static_cast<unsigned long long>(gd.Width), gd.Height, unsigned(format), w, h);
            said = uint32_t(gd.Format);
        }
    }
    ID3D12Resource* fg_before = nullptr;
    // NRFrameReuse's even frames: the back buffer gets the answer of the frame before (the frame frame generation is then
    // handed too): the HUD-less frame gets that frame's change - its frame before the layers, kept from that Present
    if (fg_delta) {
        PresentPath& P = g_present;
        const bool ready = (hud || ensure_texture(device, P.fg_pre, P.fg_pre_state, format, w, h)) &&
                           ensure_texture(device, P.fg_out, P.fg_out_state, format, w, h) &&
                           ensure_texture(device, P.fg_zero, P.fg_zero_state, DXGI_FORMAT_R16G16B16A16_FLOAT, w, h) &&
                           ensure_texture(device, P.hud_stats, P.hud_stats_state, DXGI_FORMAT_R32_UINT, kHudStatsW,
                                          kHudStatsH);
        if (!ready) {
            if (!P.fg_said) {
                P.fg_said = true;
                log("[nr] Present layers: frame generation's HUD-less frame: textures could not be made; it keeps the "
                    "frame without NR");
            }
        } else {
            if (hud) {
                fg_before = P.hud_back;
            } else {
                transition(l, P.target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                transition(l, P.fg_pre, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
                l->CopyResource(P.fg_pre, P.target);
                transition(l, P.fg_pre, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                transition(l, P.target, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                fg_before = P.fg_pre;
            }
            if (!hud_cap.fg.copied) {   // the game's frame, valid until the present: copied now
                transition(l, hud_cap.fg.game, hud_cap.fg.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
                transition(l, hud_cap.fg.copy, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
                l->CopyResource(hud_cap.fg.copy, hud_cap.fg.game);
                transition(l, hud_cap.fg.copy, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                transition(l, hud_cap.fg.game, D3D12_RESOURCE_STATE_COPY_SOURCE, hud_cap.fg.state);
            }
        }
    }
    const bool watch_age = std::any_of(run_layers.begin(),run_layers.end(),[](const Layer* layer){return delayed_layer(*layer);});
    nr::frame_pair::PresentAge age; age.publish=&nr::pe::Session::publish_delay;
    age.terminal_chain=terminal_chain(*chain,run_layers);
    age.version=chain->version;
    age.multiple=chain->layers.size()>1;
    age.interleaved_conflict=std::any_of(chain->layers.begin(),chain->layers.end(),[](const Layer& l){
        return renodx_layer(l)?l.cfg.renodx.values.passes_mode==1 && l.cfg.renodx.values.fast_method==0
                              :l.w2.passes_mode==1 && l.w2.fast_method==0;
    });
    age.isolate_chain=age.multiple && !age.terminal_chain && delayed_present_runs(chain->layers,age.interleaved_conflict)==1;
    group_reuse(age,run_layers);
    auto& history = g_present;
    const uint64_t tick = watch_age ? ++history.hud_tick : 0;
    history.guide_history[tick%3]=age.isolate_chain && guides?guides->serial:0;
    auto& now = history.hud_inputs[tick % 3];
    now.tick = 0;
    // The frame used by NR and the provider's current HUD-less input can be different.
    // Keep both. The provider destination may already name its delayed ring slot.
    if (watch_age && (hud || fg_before)) {
        auto save = [&](PresentPath::ToolInput& out, ID3D12Resource* src) {
            if (!src) return false;
            const auto desc=src->GetDesc();
            if (!ensure_texture(device,out.image,out.state,desc.Format,uint32_t(desc.Width),desc.Height)) return false;
            transition(l,src,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_SOURCE);
            transition(l,out.image,out.state,D3D12_RESOURCE_STATE_COPY_DEST);
            l->CopyResource(out.image,src);
            transition(l,out.image,D3D12_RESOURCE_STATE_COPY_DEST,out.state);
            transition(l,src,D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            return true;
        };
        now.width=w; now.height=h; now.format=format; now.version=chain->version;
        now.source=hud?hud_source:0; now.chain_image=hud_chain_check?hud_cap.chain_image:0;
        now.from_fg=hud && hud_fg; now.has_fg=fg_before!=nullptr;
        const bool saved = save(now.back,hud?history.hud_back:fg_before) &&
            (!hud || (save(now.clean,hud_hudless) && save(now.stats,history.hud_stats) &&
                      (hud_source!=1 || save(now.alpha,history.hud_ui)))) &&
            (!fg_before || save(now.fg,hud_cap.fg.copy));
        if (saved) now.tick=tick;
        nr::pe::Session::note_hud_fix(!saved);
    } else nr::pe::Session::note_hud_fix(false);
    const auto shown_inputs = [&]() -> PresentPath::HudInput* {
        if (!watch_age || !age.frames || age.frames>2 || tick<=age.frames) return nullptr;
        auto& old=history.hud_inputs[(tick-age.frames)%3];
        return old.tick==tick-age.frames && old.version==chain->version && old.width==w && old.height==h && old.format==format ? &old : nullptr;
    };
    const auto hud_end = [&] {
        PresentPath& P = g_present;
        auto* old=shown_inputs();
        if (age.frames && (!old || !old->source)) return;
        if (!age.frames && !hud) return;
        const unsigned source=old?old->source:hud_source;
        const bool from_fg=old?old->from_fg:hud_fg;
        nr::asi::HudFixD3D12 r;
        r.back=old?old->back.image:P.hud_back; r.frame=P.target;
        r.alpha=source==1?(old?old->alpha.image:P.hud_ui):nullptr;
        r.stats=old?old->stats.image:P.hud_stats;
        r.hudless=old?old->clean.image:hud_hudless;
        if (from_fg && hud_cap.fg.substitute) {   // NR's answer on it handed to frame generation in its place
            transition(l, P.target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            transition(l, hud_cap.fg.destination, hud_cap.fg.destination_state, D3D12_RESOURCE_STATE_COPY_DEST);
            l->CopyResource(hud_cap.fg.destination, P.target);
            transition(l, hud_cap.fg.destination, D3D12_RESOURCE_STATE_COPY_DEST, hud_cap.fg.destination_state);
            transition(l, P.target, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        const bool need_split = (source == 2 || source == 5) && can_hudfix_split();
        HudFixFlushCtx fctx{&guard, device, queue, l, P.allocators[slot], P.fence, P.event, slot, &hud_cap, &readable, back, &back_now, back_state, false, false, false};
        const bool hf_ok = nr::asi::hudfix_d3d12(l, device, r, w, h, source, chain->hud.show_mask,
                                                 need_split ? +hudfix_flush_cb : nullptr, need_split ? &fctx : nullptr);
        if (need_split && hf_ok && fctx.split_done && !fctx.state_lost) P.hudfix_warmed_device = device;
        if (fctx.list_closed || fctx.state_lost) {
            hudfix_list_broken = true;
            if (fctx.list_closed && !fctx.state_lost)
                nr::pe::control::hud_facts("nothing this frame: its composition could not be recorded", nullptr, nullptr, nullptr);
            return;
        }
        if (!hf_ok) {
            if (r.hudless) {   // the layers ran on the copy without the HUD: the frame as the game drew it goes back
                transition(l, r.back, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                transition(l, P.target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
                l->CopyResource(P.target, r.back);
                transition(l, P.target, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                transition(l, r.back, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }
            if (from_fg && hud_cap.fg.substitute && r.hudless) {   // and frame generation gets its own frame back
                transition(l, r.hudless, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                transition(l, hud_cap.fg.destination, hud_cap.fg.destination_state, D3D12_RESOURCE_STATE_COPY_DEST);
                l->CopyResource(hud_cap.fg.destination, r.hudless);
                transition(l, hud_cap.fg.destination, D3D12_RESOURCE_STATE_COPY_DEST, hud_cap.fg.destination_state);
                transition(l, r.hudless, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }
            nr::pe::control::hud_facts("nothing this frame: its composition could not be recorded", nullptr, nullptr, nullptr);
            return;
        }
        // the chain capture's check: this frame's HUD count (hudfix.comp's u1.x) read back by this slot's list
        if ((old ? old->chain_image != 0 : hud_cap.chain && !hud_fg) && !at) {
            if (!P.hud_rb) {
                D3D12_HEAP_PROPERTIES hp{};
                hp.Type = D3D12_HEAP_TYPE_READBACK;
                D3D12_RESOURCE_DESC bd{};
                bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                bd.Width = 512 * kPresentRing; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
                bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                           nullptr, IID_PPV_ARGS(&P.hud_rb))))
                    P.hud_rb = nullptr;
            }
            if (P.hud_rb) {
                transition(l, r.stats, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                D3D12_TEXTURE_COPY_LOCATION to{}, from{};
                to.pResource = P.hud_rb;
                to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                to.PlacedFootprint.Offset = uint64_t(slot) * 512;
                to.PlacedFootprint.Footprint = {DXGI_FORMAT_R32_UINT, 4, 1, 1, 256};
                from.pResource = r.stats;
                from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                from.SubresourceIndex = 0;
                const D3D12_BOX box{0, 0, 0, 4, 1, 1};
                l->CopyTextureRegion(&to, 0, 0, 0, &from, &box);
                transition(l, r.stats, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                P.hud_rb_image[slot] = old ? old->chain_image : hud_cap.chain_image;
                P.hud_rb_total[slot] = w * h;
            }
        }
        ran = true;
    };
    for (size_t k = 0; k < runs.size(); ++k) {
        age.in_group=k>=age.group_first && k<age.group_first+age.group_size;
        age.group_index=age.in_group?unsigned(k-age.group_first):0;
        age.before_terminal=k+1<runs.size();
        age.isolated_layer=age.isolate_chain && (age.in_group || delayed_layer(*runs[k].layer));
        auto* shown_guides=guides;
        if (age.frames) {
            shown_guides=nullptr;
            const uint64_t wanted=history.guide_history[(tick+3-age.frames)%3];
            if (wanted) for (auto& gs : history.sets) if (gs.serial==wanted) { shown_guides=&gs; break; }
        }
        Run run = runs[k];
        const bool holding = long(k) == held && chain->inspect.hold;
        if (long(k) == held) hold_frame(l, device, chain->inspect, g_present.hold, g_present.target, row_number(*run.layer));
        auto& hi = g_present.hold;
        if (holding && hi.held) {
            if (!hi.inputs_ready) { hi.encoding = run.encoding; hi.white = run.white; }
            else { run.encoding = hi.encoding; run.white = hi.white; }
        }
        GuideSet held_set;
        const auto frozen = [&](GuideSet* live, nr::asi::Wilsjo2Frame wf) -> GuideSet* {
            if (!holding || !hi.held) return live;
            Frame f = live ? live->f : Frame{};
            f.color = f.output = g_present.target;
            f.depth = wf.depth; f.motion = wf.motion; f.exposure = wf.exposure;
            States st; st.depth = wf.depth_state; st.motion = wf.motion_state; st.exposure = wf.exposure_state;
            if (!hold_inputs(l, device, hi, f, st, wf)) return live;
            held_set.f = f; held_set.w2 = wf;
            held_set.depth = f.depth; held_set.motion = f.motion;
            held_set.serial = live ? live->serial : 0;
            return &held_set;
        };

        if (!(k == 0 && renodx_layer(*run.layer))) fill_target();
        if (pair_tools && k == pair_from) {
            fill_target();
            auto& history = g_present.tool_history;
            const int slot = history.begin(w, h, uint32_t(format), inspect);
            if (slot >= 0) {
                auto& input = g_present.tool_input[slot];
                pair_copy_failed = !inspect_copy(l, device, input.image, input.state, g_present.target);
                history.tags[slot] = pair_copy_failed ? 0 : pair.output;   // (the picture coming into the span)
            }
        } else if (inspect && k == ia && !compare_before_hud)
            inspect_copy(l, device, g_present.inspect_off, g_present.inspect_off_state, g_present.target);
        [&] {
        const Layer& layer = *run.layer;
        PresentLayer& pl = g_present.layers[layer.cfg.number];
        const bool age_changed=pl.input_age!=age.frames; pl.input_age=uint8_t(age.frames);
        pl.processing = layer.cfg.processing;
        g_present.held = true;
        if (!renodx_layer(layer)) {
            // wilsjo2's finished picture: the newest capture fresh as RenoDX's guides are (the back buffer's aspect, at
            // most 8 presents or 250 ms old), each capture once. Its guide regions are scaled to the frame as after the
            // upscaler (nr_wilsjo2_flow.hpp), so an output of another size than the back buffer (a game that scales its
            // output into the window) serves as RenoDX's does. It used to take only a capture of this or the previous
            // frame: one whose list ran on another queue is ordered before a Present only once that list finished, by
            // then two presents old, so in such a game (3 runs in 11 s) the layer waited and the network was freed as
            // idle again and again.
            GuideSet* g = nullptr;
            for (uint32_t k = 0; k < kD12GuideSets; ++k) {
                GuideSet& gs = g_present.sets[k];
                if (!ordered[k] || gs.serial <= pl.consumed || !fresh(gs) || (g && gs.serial < g->serial) ||
                    (!gs.depth && !layer.w2.frame_reuse && !age.gathering()))   // (a group's member joins it: below)
                    continue;
                g = &gs;
            }
            if (!nr::dlssnr::nr_on_now()) {   // NRToggleKey, as the layers at the upscaler take it
                pl.w2_reset = true;
                layer_note(layer, 2, 3, "NR is off (toggle key)");
                return;
            }
            if (age.frames) g=shown_guides;
            if (!g && holding && hi.inputs_ready) {
                held_set.f = hi.input; held_set.w2 = hi.w2;
                held_set.depth = hi.guides[0]; held_set.motion = hi.guides[1];
                g = &held_set;
            }
            // A Present of frame generation between two game frames (no new capture since the last run): the last
            // capture again, its motion 1/multiplier of a game frame, as RenoDX's layers run on every present
            // (NRPresentFrames = 0). Frame generation interpolates from the game's frame without NR (a HUD-less one the
            // game hands it, e.g. DLSS-G -> OptiScaler's XeFG): run once a game frame, every generated frame was shown
            // without NR, so the alternating frames can show different NR strength.
            bool generated = false;
            if (!g && multiplier > 1u && pl.consumed && g_present.presents - pl.consumed_present <= multiplier + 1u)
                for (uint32_t k = 0; k < kD12GuideSets; ++k) {
                    GuideSet& gs = g_present.sets[k];
                    if (gs.serial == pl.consumed && ordered[k] && fresh(gs) && (gs.depth || layer.w2.frame_reuse || age.gathering())) { g = &gs; generated = true; }
                }
            if (!g) {
                if (layer.w2.frame_reuse) {pl.w2_reset=true;no_reuse_motion(layer);return;}
                // A Present of frame generation between two game frames whose capture can no longer be read: the last
                // one was taken a moment ago (one capture, one run): nothing to say, the row stays as it is
                if (pl.consumed && g_present.presents - pl.consumed_present <= multiplier + 1u) {
                    nr::pe::control::layer_keep(row_number(layer), 2u);
                    return;
                }
                pl.w2_reset = true;
                layer_note(layer, 2, 3, "waits for a recent game frame of the back buffer's aspect ratio");
                return;
            }
            if (g != &held_set && !read(g, layer)) return;
            if (!generated) {
                pl.consumed = g->serial;
                pl.consumed_present = g_present.presents;
            }
            nr::asi::Wilsjo2Frame wf = g->w2;
            if (generated) {   // (the game's reset rode the first present of its frame)
                const auto scale = [](float v) { return std::isfinite(v) && v != 0.0f ? v : 1.0f; };   // (as read)
                wf.mv_x = scale(wf.mv_x) / float(multiplier);
                wf.mv_y = scale(wf.mv_y) / float(multiplier);
                wf.reset = false;
            }
            wf.depth = g->depth; wf.motion = g->motion; wf.exposure = nullptr;
            wf.depth_state = wf.motion_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            wf.hdr = run.encoding != 1;
            wf.pre_exposure = 1.0f;
            if (auto* h = frozen(g, wf); h == &held_set) wf = h->w2;
            wf.reset = wf.reset || age_changed || pl.w2_reset || hold_released(row_number(layer));
            // HDR: the absolute display encodings' 203-nit white in 80-nit scRGB units, no exposure measurement
            nr::wilsjo2::Settings ws = layer.w2;
            if (wf.hdr) { ws.white_point_scale = 203.0f / 80.0f; ws.white_point_source = 0; }
            if (!pl.w2) { pl.w2 = nr::asi::wilsjo2_owner(); nr::asi::wilsjo2_owner_at_present(*pl.w2); }
            route::CallNetwork network(layer.network);
            route::CallLayer number(row_number(layer));
            // Prepare row identity/placement without clobbering the previous completed state during async recording.
            (void)layer_begin(layer, 2);
            bool done_run = false;
            // HDR10 with the picture shown late (frame reuse alone - a group converts its own anchors): the frames' PQ
            // pictures kept, the shown one's alpha and fallback colour with its picture
            const bool park_pq = run.encoding == 2 && ws.frame_reuse && !age.gathering();
            const unsigned frames_before = age.frames;
            if (!park_pq && pl.pq[0]) pl.clear_pq();
            if (park_pq && !inspect_copy(l, device, pl.pq[pl.pq_index], pl.pq_state[pl.pq_index], g_present.target)) {
                pl.w2_reset = true;
                layer_note(layer, 2, 3, "Frame reuse could not save the HDR10 picture");
                return;
            }
            if (run.encoding == 2 && !age.gathering()) {   // grouped wilsjo2 converts its own computed anchor
                if (ensure_texture(device, g_present.linear, g_present.linear_state, DXGI_FORMAT_R16G16B16A16_FLOAT, w, h) &&
                    ensure_texture(device, g_present.encoded, g_present.encoded_state, format, w, h)) {
                    transition(l, g_present.target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    if (nr::asi::wilsjo2_convert(l, device, g_present.target, nullptr, g_present.linear, w, h, true)) {
                        done_run = nr::asi::wilsjo2_run(l, device, *pl.w2, wf, ws, g_present.linear, w, h, false);
                        l = nr::pe::present_tail(l);   // (its network in parts: what follows goes into the last list)
                        if (done_run) {
                            transition(l, g_present.linear, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                            // this layer's own delay this Present (the published one is the previous Present's)
                            const uint32_t lag = park_pq ? std::min<uint32_t>(age.frames - frames_before, 2u) : 0u;
                            auto* source = park_pq ? pl.pq[(pl.pq_index + 3 - lag) % 3] : g_present.target;
                            done_run = false;
                            if (nr::asi::wilsjo2_convert(l, device, g_present.linear, source, g_present.encoded, w, h, false)) {
                                transition(l, g_present.encoded, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                                transition(l, g_present.target, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
                                l->CopyResource(g_present.target, g_present.encoded);
                                done_run = true;
                                transition(l, g_present.target, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                                transition(l, g_present.encoded, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                            }
                            transition(l, g_present.linear, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                        }
                    }
                    transition(l, g_present.target, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                }
            } else {
                done_run = nr::asi::wilsjo2_run(l, device, *pl.w2, wf, ws, g_present.target, w, h, false);
                l = nr::pe::present_tail(l);
            }
            if (park_pq && done_run) pl.pq_index = (pl.pq_index + 1) % 3;
            pl.w2_reset = !done_run;
            // a frame reuse group's member without the game's depth (wilsjo2 needs it): its group runs, it passes the anchor
            if (done_run && age.gathering() && !layer.w2.frame_reuse && !g->depth) layer_note(layer, 2, 3, "waits for the game's depth");
            else if (done_run) nr::pe::control::layer_keep(row_number(layer), 2u);
            if (!done_run) layer_note(layer, 2, 3, "its run could not be recorded (see the log)");
            ran |= done_run;
            return;
        }
        const nr::renodx::Settings& rs = layer.cfg.renodx.values;
        // NRPresentGuides: 2 never the game's; 1 required (none: this layer leaves the frame alone); 0 optional
        GuideSet* g = rs.present_guides == 2u ? nullptr : shown_guides;
        if (g && !read(g, layer)) return;
        nr::asi::Wilsjo2Frame hw;
        if (g) { hw = g->w2; hw.depth = g->depth; hw.motion = g->motion; }
        hw.exposure = nullptr;
        hw.depth_state = hw.motion_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        g = frozen(g, hw);
        if (!g && rs.present_guides == 1u) {
            if (rs.frame_reuse) {pl.real_guides=false;no_reuse_motion(layer);return;}
            layer_note(layer, 2, 3, "waits for the game's depth and motion (NRPresentGuides)");
            return;
        }
        const bool new_frame = g && g->serial != pl.consumed;
        if (!holding && rs.present_frames == 1u && g && !new_frame) {   // NRPresentFrames = 1: once per game frame (as it ran)
            nr::pe::control::layer_keep(row_number(layer), 2u);
            return;
        }
        // Every present of a generated run moves 1/multiplier of a game frame (NRPresentFrames = 0)
        const float share = g && rs.present_frames == 0u ? 1.0f / float(multiplier) : 1.0f;
        if (pl.nr && (pl.w != w || pl.h != h)) { nr::dlssnr::release_d3d12(pl.nr); pl.nr = nullptr; }
        if (!pl.nr) {
            int rc = 0;
            pl.nr = nr::dlssnr::create_d3d12(device, l, nullptr, w, h, 0, 1, nr::dlssnr::Controls6{}, &rc);
            if (!pl.nr) { layer_note(layer, 2, 3, "its NR could not be made (see the log)"); return; }
            pl.w = w; pl.h = h;
        }
        const uint64_t report_seq = layer_begin(layer, 2);   // keep last completed status while recording
        bool reset = age_changed || (new_frame && g->f.reset) || hold_released(row_number(layer));   // the game's Reset rides the first Present of its frame only
        if ((g != nullptr) != pl.real_guides) { pl.real_guides = g != nullptr; reset = true; }
        route::Frame rf;
        rf.present = run.encoding;
        rf.present_white_nits = run.white;
        route::begin_run(rf);
        route::note_encode(run.encoding == 3, w, h);
        // the first layer reading the back buffer: colour = the back buffer (its state back_now), output = our
        // copy, written by the stage's store (or the seed copy when the network does not run)
        const bool from_back = !filled;
        route::set_direct(from_back ? nullptr : g_present.target);
        filled = true;
        {
            route::CallStyle style(true);
            route::CallSettings settings(&rs);
            route::CallNetwork network(layer.network);
            route::CallLayer number(row_number(layer));
            const Rect whole{0, 0, w, h};
            nr::dlssnr::evaluate_d3d12(l, pl.nr, nullptr, from_back ? back : g_present.target, g ? g->depth : nullptr,
                                       g ? g->motion : nullptr, g_present.target, w, h, g ? g->f.depth_rect : whole,
                                       g ? g->f.motion_rect : whole, g ? ((g->f.flags & kFlagDepthInverted) ? 1 : 0) : 1,
                                       reset ? 1 : 0, nr::dlssnr::Controls6{}, g ? g->f.mv_x * share : 1.f,
                                       g ? g->f.mv_y * share : 1.f);
        }
        l = nr::pe::present_tail(l);   // (its network in parts: what follows goes into the last list)
        route::end_run();
        layer_end_unrecorded(layer, 2, report_seq, "not recorded yet");
        if (g) pl.consumed = g->serial;
        ran = true;
            }();
        l = nr::pe::present_tail(l);
        if (age.gathering() && age.group_index+1==age.group_size)
            for(unsigned i=0;i<age.group_size;++i) if(delayed_layer(*run_layers[age.group_first+i]) && group_kind(*run_layers[age.group_first+i],age))
                nr::pe::control::layer_reuse_group(row_number(*run_layers[age.group_first+i]),age.group_written,age.group_share,age.group_reason.c_str());
        if (k + 1 == runs.size() && (hud || (age.frames && shown_inputs() && shown_inputs()->source))) { fill_target(); hud_end(); }
        if (hudfix_list_broken) return;
        if (inspect && k == ib) {
            const int slot = g_present.tool_history.find(pair.output);
            if (pair_tools && slot >= 0) {
                auto& input = g_present.tool_input[slot];
                inspect_show(l, device, chain->inspect, input.image, input.state, g_present.inspect_on,
                             g_present.inspect_on_state, g_present.target);
            } else if (!pair_tools && compare_before_hud && age.frames) {   // HUD FIX, the picture late: its own frame
                if (auto* old = shown_inputs(); old && old->back.image)
                    inspect_show(l, device, chain->inspect, old->back.image, old->back.state, g_present.inspect_on,
                                 g_present.inspect_on_state, g_present.target);
            } else if (!pair_tools) {
                inspect_show(l, device, chain->inspect, g_present.inspect_off, g_present.inspect_off_state, g_present.inspect_on,
                             g_present.inspect_on_state, g_present.target);
            }
        }
    }
    for (GuideSet* gs : readable) {
        if (gs->depth && gs->depth_state != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
            transition(l, gs->depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, gs->depth_state);
        transition(l, gs->motion, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    }
    int hud_given = 0;   // (counted at DLSS-G's evaluate) 1: DLSS-G's own HUD-less frame got NR's change, 2: another
    auto* fg_clean = hud_cap.fg.copy;
    if (fg_before && age.frames) {
        auto* old=shown_inputs();
        fg_before=old && old->has_fg?old->back.image:nullptr;
        fg_clean=old && old->has_fg?old->fg.image:nullptr;
    }
    if (fg_before && ran) {   // the HUD-less frame + the layers' change, handed to frame generation in its place
        PresentPath& P = g_present;
        if (nr::asi::wilsjo2_fg_delta(l, device, fg_clean, fg_before, P.target, P.fg_zero, P.hud_stats, P.fg_out, w,
                                      h)) {
            transition(l, P.fg_out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            transition(l, hud_cap.fg.destination, hud_cap.fg.destination_state, D3D12_RESOURCE_STATE_COPY_DEST);
            l->CopyResource(hud_cap.fg.destination, P.fg_out);
            hud_given = std::strcmp(hud_cap.fg.source, "DLSS frame generation (NGX)") == 0 ? 1 : 2;
            transition(l, hud_cap.fg.destination, D3D12_RESOURCE_STATE_COPY_DEST, hud_cap.fg.destination_state);
            transition(l, P.fg_out, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            static bool said = false;
            if (!said) {
                said = true;
                log("[nr] Present layers: %s's %s gets NR's change (frame generation interpolates frames with NR)",
                    hud_cap.fg.source, hud_cap.fg.hudless ? "HUD-less frame" : "frame it is dispatched from");
            }
        } else if (!P.fg_said) {
            P.fg_said = true;
            log("[nr] Present layers: frame generation's HUD-less frame: the change could not be recorded; it keeps the "
                "frame without NR");
        }
    }
    if (at) ++(hud_given == 1 ? g_pacing.dlssg_hud_own : hud_given == 2 ? g_pacing.dlssg_hud_other : g_pacing.dlssg_hud_none);
    if (ran) fill_target();   // (every run fills it; for certainty)
    if (pair_tools && want_shot && ran) {
        const int slot = g_present.tool_history.find(pair.output);
        if (slot >= 0 && shot.prepare(device, g_present.target)) {
            auto& input = g_present.tool_input[slot];
            shot.copy(l, input.image, 0, input.state);
        } else if (slot < 0 && pair_copy_failed) {
            nr::pe::screenshot::fail("allocation_failed", "the readback buffers could not be allocated");
        }
    }
    if (defer_shot && ran) {   // HUD FIX with a delayed layer: the shown frame as the game drew it, saved at its Present
        auto* old = age.frames ? shown_inputs() : (history.hud_inputs[tick % 3].tick == tick ? &history.hud_inputs[tick % 3] : nullptr);
        if (old && old->back.image && shot.prepare(device, g_present.target)) shot.copy(l, old->back.image, 0);
    }   // (none saved: the request waits for a frame that has it)
    shot.copy(l, g_present.target, 1);   // F5: the final picture
    transition(l, g_present.target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    transition(l, back, back_now, ran ? D3D12_RESOURCE_STATE_COPY_DEST : back_state);
    if (ran) {
        l->CopyResource(back, g_present.target);
        transition(l, back, D3D12_RESOURCE_STATE_COPY_DEST, back_state);
    }
    transition(l, g_present.target, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    g_present.target_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    if (at) {   // the evaluate's list: its owner closes and submits it; the guide sets wait for that recording
        for (GuideSet* gs : readable) { gs->read_order = ++g_present.reads; gs->read_ticket = nr::gpu::current(); }
        return;
    }
    // the slot's list, then the parts' lists in the order they were handed out (each its own ExecuteCommandLists: its
    // own GPU job - vkd3d-proton submits every call apart)
    ID3D12GraphicsCommandList* const first = g_present.list;
    if (FAILED(first->Close())) return;
    if (!nr::pe::d3d12_close_parts(parts)) {   // (as the slot's own list's: the Present keeps the game's image)
        static bool said = false;
        if (!said) { said = true; log("[nr] Present layers: a list of a network run in parts could not be closed; that Present keeps the game's image"); }
        return;
    }
    const uint64_t value = ++g_present.submitted;
    for (GuideSet* gs : readable) { gs->read_value = value; gs->read_order = ++g_present.reads; }
    ID3D12Fence* const pfence = g_present.piece_fence;
    if (pfence) pfence->AddRef();   // (kept while g_lock is open: the parts may take until the frame's deadline)
    HANDLE const pevent = g_present.piece_event;
    uint64_t pval = g_present.piece_value;
    guard.unlock();   // our own ExecuteCommandLists comes through on_execute
    if (parts.empty() || !pfence || !pevent) {
        if (!parts.empty()) {
            static bool said = false;
            if (!said) {
                said = true;
                log("[nr] frame reuse (unsplit): the parts' fence could not be made: the network's parts go to the GPU at "
                    "once (the held present waits for all of them)");
            }
        }
        ID3D12CommandList* lists[] = {first};
        queue->ExecuteCommandLists(1, lists);
        nr::pe::d3d12_execute_parts(queue, parts);
    } else {
        execute_d3d12_parts_staged(queue, first, parts, pfence, pevent, pval);
    }
    if (pfence) pfence->Release();
    shot.submitted = true;
    const HRESULT signalled = queue->Signal(g_present.fence, value);
    std::lock_guard<std::mutex> relock(g_lock);
    static bool said_signal = false;
    if (FAILED(signalled) && !said_signal) {   // (a lost device): the slot waits time out, and Presents stop waiting
        said_signal = true;
        log("[nr] Present layers: the queue's Signal failed (0x%08lX)", (unsigned long)signalled);
    }
    g_present.slot_value[slot] = value;
    if (pval > g_present.piece_value) g_present.piece_value = pval;
    if (SUCCEEDED(signalled)) {   // F5's pair, once our list is done
        const uint8_t hdr = w2_space == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 ? 1 : w2_space == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ? 2 : 0;
        shot.deliver(g_present.fence, value, hdr, runs.size());
    }
}

// NR_DEBUG_PRESENT_PROBE=<n> ([Debug] in dlssnr-amd.ini; diagnosis only): for the first n Presents a probe at each
// step of the Present layers - the back buffer as the game hands it, the back buffer once our work has run, and the
// picture at the system's Present - logs the mean of a 256x256 block in the middle of the picture (the queue waits for
// each probe). A black screen shows which step lost the picture.
uint32_t present_probe_budget() {
    static const uint32_t n = [] { char b[16] = {}; return GetEnvironmentVariableA("NR_DEBUG_PRESENT_PROBE", b, 16) ? uint32_t(std::strtoul(b, nullptr, 10)) : 0u; }();
    return n;
}
void probe_present(ID3D12CommandQueue* queue, ID3D12Resource* res, D3D12_RESOURCE_STATES state, const char* step,
                   uint64_t present) {
    static std::mutex lock;
    std::lock_guard<std::mutex> hold(lock);
    static ID3D12Device* device = nullptr;
    static ID3D12CommandAllocator* allocator = nullptr;
    static ID3D12GraphicsCommandList* list = nullptr;
    static ID3D12Fence* fence = nullptr;
    static ID3D12Resource* readback = nullptr;
    static uint64_t value = 0;
    const D3D12_COMMAND_QUEUE_DESC qd = queue->GetDesc();
    if (!device) {
        if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device))) ||
            FAILED(device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&allocator))) ||
            FAILED(device->CreateCommandList(0, qd.Type, allocator, nullptr, IID_PPV_ARGS(&list))) ||
            FAILED(list->Close()) || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
            log("[nr] debug present probe: no command list of its own on queue type %d", int(qd.Type));
            return;
        }
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = 256 * 256 * 8; rd.Height = 1; rd.DepthOrArraySize = 1;
        rd.MipLevels = 1; rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                   IID_PPV_ARGS(&readback)))) { readback = nullptr; return; }
    }
    if (!readback || !res) return;
    const D3D12_RESOURCE_DESC d = res->GetDesc();
    const uint32_t bpp = d.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8u : 4u;
    const uint32_t bw = std::min<uint32_t>(256, uint32_t(d.Width)), bh = std::min<uint32_t>(256, d.Height);
    D3D12_BOX box{};
    box.left = (uint32_t(d.Width) - bw) / 2; box.top = (d.Height - bh) / 2; box.right = box.left + bw; box.bottom = box.top + bh;
    box.front = 0; box.back = 1;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    fp.Footprint.Format = d.Format; fp.Footprint.Width = bw; fp.Footprint.Height = bh; fp.Footprint.Depth = 1;
    fp.Footprint.RowPitch = (bw * bpp + 255) / 256 * 256;
    allocator->Reset();
    list->Reset(allocator, nullptr);
    if (state != D3D12_RESOURCE_STATE_COPY_SOURCE) transition(list, res, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
    dst.pResource = readback; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint = fp;
    src.pResource = res; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
    if (state != D3D12_RESOURCE_STATE_COPY_SOURCE) transition(list, res, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
    if (FAILED(list->Close())) { log("[nr] debug present probe %llu %s: its list would not close", (unsigned long long)present, step); return; }
    ID3D12CommandList* lists[] = {list};
    queue->ExecuteCommandLists(1, lists);
    queue->Signal(fence, ++value);
    if (fence->GetCompletedValue() < value) {
        HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (e && SUCCEEDED(fence->SetEventOnCompletion(value, e))) WaitForSingleObject(e, 3000);
        if (e) CloseHandle(e);
    }
    if (fence->GetCompletedValue() < value) {
        log("[nr] debug present probe %llu %s: the queue did not finish in 3 s", (unsigned long long)present, step);
        return;
    }
    uint8_t* m = nullptr;
    if (FAILED(readback->Map(0, nullptr, reinterpret_cast<void**>(&m))) || !m) return;
    const auto half_f = [](uint16_t h) {
        const uint32_t sign = uint32_t(h & 0x8000) << 16, exp = (h >> 10) & 31, man = h & 1023;
        uint32_t bits;
        if (exp == 0) {
            if (!man) bits = sign;
            else { float f = float(man) / 1024.f / 16384.f; std::memcpy(&bits, &f, 4); bits |= sign; }
        } else if (exp == 31) bits = sign | 0x7f800000u | (man << 13);
        else bits = sign | ((exp + 112) << 23) | (man << 13);
        float f; std::memcpy(&f, &bits, 4); return f;
    };
    double sum[3] = {}, zero = 0;
    for (uint32_t y = 0; y < bh; ++y)
        for (uint32_t x = 0; x < bw; ++x) {
            const uint8_t* p = m + size_t(y) * fp.Footprint.RowPitch + size_t(x) * bpp;
            float c[3];
            if (bpp == 8) {
                for (int k = 0; k < 3; ++k) { uint16_t h; std::memcpy(&h, p + 2 * k, 2); c[k] = half_f(h); }
            } else if (d.Format == DXGI_FORMAT_R10G10B10A2_UNORM) {
                uint32_t v; std::memcpy(&v, p, 4);
                c[0] = float(v & 1023) / 1023.f; c[1] = float((v >> 10) & 1023) / 1023.f; c[2] = float((v >> 20) & 1023) / 1023.f;
            } else {
                const bool bgr = d.Format == DXGI_FORMAT_B8G8R8A8_UNORM || d.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
                c[0] = p[bgr ? 2 : 0] / 255.f; c[1] = p[1] / 255.f; c[2] = p[bgr ? 0 : 2] / 255.f;
            }
            for (int k = 0; k < 3; ++k) sum[k] += c[k];
            if (c[0] == 0.f && c[1] == 0.f && c[2] == 0.f) ++zero;
        }
    D3D12_RANGE none{0, 0};
    readback->Unmap(0, &none);
    const double n = double(bw) * bh;
    log("[nr] debug present probe %llu %s: %ux%u format %u, queue type %d; middle block mean %.4f %.4f %.4f, %.1f%% black",
        (unsigned long long)present, step, unsigned(d.Width), d.Height, unsigned(d.Format), int(qd.Type), sum[0] / n,
        sum[1] / n, sum[2] / n, 100.0 * zero / n);
}

// A probe of the swap chain's current back buffer (NR_DEBUG_PRESENT_PROBE), in the state it has between Presents; never
// with g_lock held (its list goes through on_execute). `n`: this Present's number among the probed ones.
std::atomic<uint64_t> g_probe_presents{0};
void probe_back(IDXGISwapChain* sc, ID3D12CommandQueue* queue, const char* step, uint64_t n) {
    IDXGISwapChain3* sc3 = nullptr;
    if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&sc3))) || !sc3) return;
    const UINT index = sc3->GetCurrentBackBufferIndex();
    sc3->Release();
    ID3D12Resource* back = nullptr;
    if (FAILED(sc->GetBuffer(index, IID_PPV_ARGS(&back))) || !back) return;
    probe_present(queue, back, D3D12_RESOURCE_STATE_PRESENT, step, n);
    back->Release();
}

// NR Control's D3D12 Present hook (the system's DXGI, under OptiScaler): the Present layers when the game's own swap
// chain did not serve them (game_present), else the final-picture screenshot's late NR.
// NR_DEBUG_PRESENT_DUMP=<folder> (measurement only): every picture the swap chain shows, as it reaches the system's
// Present - generated frames included - copied to the CPU (the Present waits for it) and written raw, rows packed, as
// p_NNNNN.raw; a line per Present in dlssnr-amd.log. For comparing what frame generation shows between builds.
void debug_present_dump(IDXGISwapChain* sc, ID3D12CommandQueue* queue) {
    static const std::string folder = [] {
        char b[MAX_PATH * 4] = {};
        return GetEnvironmentVariableA("NR_DEBUG_PRESENT_DUMP", b, MAX_PATH) ? std::string(b) : std::string();
    }();
    if (folder.empty()) return;
    static uint64_t n = 0, seen = 0;
    static const uint64_t from = [] { char b[32] = {}; return GetEnvironmentVariableA("NR_DEBUG_PRESENT_FROM", b, 32) ? std::strtoull(b, nullptr, 10) : 0ull; }();
    if (seen++ < from || n >= 60) return;   // 60 presents from NR_DEBUG_PRESENT_FROM on
    static ID3D12Device* device = nullptr;
    static ID3D12CommandAllocator* allocator = nullptr;
    static ID3D12GraphicsCommandList* list = nullptr;
    static ID3D12Fence* fence = nullptr;
    static uint64_t value = 0;
    static ID3D12Resource* readback = nullptr;
    static uint64_t readback_size = 0;
    if (!device) {
        if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device))) ||
            FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
            FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, nullptr, IID_PPV_ARGS(&list))) ||
            FAILED(list->Close()) || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
            return;
        nr::u8::make_dir(folder.c_str(), nullptr);
    }
    IDXGISwapChain3* sc3 = nullptr;
    if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&sc3))) || !sc3) return;
    const UINT index = sc3->GetCurrentBackBufferIndex();
    sc3->Release();
    ID3D12Resource* back = nullptr;
    if (FAILED(sc->GetBuffer(index, IID_PPV_ARGS(&back))) || !back) return;
    const D3D12_RESOURCE_DESC bd = back->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT rows = 0;
    UINT64 row_bytes = 0, total = 0;
    device->GetCopyableFootprints(&bd, 0, 1, 0, &fp, &rows, &row_bytes, &total);
    if (total > readback_size) {
        if (readback) readback->Release();
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = total; rd.Height = 1; rd.DepthOrArraySize = 1;
        rd.MipLevels = 1; rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        readback = nullptr;
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                   IID_PPV_ARGS(&readback)))) { back->Release(); readback_size = 0; return; }
        readback_size = total;
    }
    allocator->Reset();
    list->Reset(allocator, nullptr);
    transition(list, back, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
    dst.pResource = readback; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint = fp;
    src.pResource = back; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    transition(list, back, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
    list->Close();
    back->Release();
    ID3D12CommandList* lists[] = {list};
    queue->ExecuteCommandLists(1, lists);
    queue->Signal(fence, ++value);
    if (fence->GetCompletedValue() < value) {
        HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (e && SUCCEEDED(fence->SetEventOnCompletion(value, e))) WaitForSingleObject(e, 5000);
        if (e) CloseHandle(e);
    }
    if (fence->GetCompletedValue() < value) return;   // not done: nothing read (the copy may still be written)
    uint8_t* m = nullptr;
    if (FAILED(readback->Map(0, nullptr, reinterpret_cast<void**>(&m))) || !m) return;
    char path[MAX_PATH * 4 + 32];
    std::snprintf(path, sizeof path, "%s\\p_%05llu.raw", folder.c_str(), static_cast<unsigned long long>(n));
    if (FILE* f = nr::u8::fopen(path, "wb")) {
        for (UINT y = 0; y < rows; ++y) std::fwrite(m + fp.Offset + size_t(y) * fp.Footprint.RowPitch, 1, size_t(row_bytes), f);
        std::fclose(f);
    }
    D3D12_RANGE none{0, 0};
    readback->Unmap(0, &none);
    log("[nr] debug present dump %llu: %ux%u format %u", static_cast<unsigned long long>(n), unsigned(bd.Width), bd.Height,
        unsigned(bd.Format));
    ++n;
}

// Frame generation as NR Control shows it: every present the system's DXGI sees (generated ones included) against the
// game's frames (its upscaler's evaluates), over a second; and the game's own DLSS-G when it declares one. A
// measurement, said as one: a game that presents twice a frame for other reasons reads the same.
std::atomic<uint64_t> g_fg_frames{0};
std::atomic<ULONGLONG> g_fg_on_ms{0};   // frame generation last seen on (frame_generation_line), GetTickCount64
std::atomic<ULONGLONG> g_fg_declared_ms{0};   // ... by DLSS-G's own word through NGX (not only measured)

// Every 10 s while Present layers run, one line in the log (user 10-30: with frame generation on, the frame rate stayed
// low after heavy NR changes until frame generation was switched off and on): the game's frames, the presents, the
// layers' CPU time in the game's Present and their ring waits, the GPU's shader clock (amdgpu's pp_dpm_sclk) and this
// process's GPU memory in VRAM and in GTT (its DRM clients' fdinfo) - a GPU idling at a low clock, NR's memory moved
// out of VRAM, or a Present held up by the layers, told apart. Wine only (the Linux files through Z:); on its own
// thread: the fdinfo scan reads a file per open descriptor.
std::atomic<uint64_t> g_pacing_presents{0};
bool read_small(const std::string& path, std::string* out) {
    FILE* f = nr::u8::fopen(path.c_str(), "rb");
    if (!f) return false;
    char buf[4096];
    out->clear();
    for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0 && out->size() < 65536;) out->append(buf, n);
    std::fclose(f);
    return true;
}
std::string take_game_sources();   // below, beside the swap chains' detours
void pacing_watch() {
    // the GPU: the card with the most VRAM (a processor's integrated GPU has its own card and a few hundred MB)
    std::string card;
    {
        uint64_t most = 0;
        for (int c = 0; c < 8; ++c) {
            const std::string d = "Z:\\sys\\class\\drm\\card" + std::to_string(c) + "\\device\\";
            std::string t;
            if (!read_small(d + "mem_info_vram_total", &t)) continue;
            const uint64_t v = std::strtoull(t.c_str(), nullptr, 10);
            if (v > most) { most = v; card = d; }
        }
    }
    // its shader clock (pp_dpm_sclk's starred line, MHz) and busy percent, sampled twice a second
    const auto sample = [&](unsigned* mhz, unsigned* busy) {
        std::string t;
        *mhz = *busy = ~0u;
        if (card.empty()) return;
        if (read_small(card + "pp_dpm_sclk", &t))
            for (size_t a = 0; a < t.size();) {
                size_t e = t.find('\n', a);
                if (e == std::string::npos) e = t.size();
                const std::string line = t.substr(a, e - a);
                if (line.find('*') != std::string::npos && line.find(':') != std::string::npos)
                    *mhz = unsigned(std::strtoul(line.c_str() + line.find(':') + 1, nullptr, 10));
                a = e + 1;
            }
        if (read_small(card + "gpu_busy_percent", &t)) *busy = unsigned(std::strtoul(t.c_str(), nullptr, 10));
    };
    uint64_t frames_at = g_fg_frames.load(), presents_at = g_pacing_presents.load();
    uint64_t calls_at = 0, us_at = 0, waits_at = 0, wait_us_at = 0;
    std::string unix_pid;
    int pid_tries = 0;
    for (;;) {
        uint64_t mhz_sum = 0, busy_sum = 0;
        unsigned mhz_n = 0, busy_n = 0, mhz_min = ~0u, mhz_max = 0;
        for (int k = 0; k < 20; ++k) {
            Sleep(500);
            unsigned mhz = 0, busy = 0;
            sample(&mhz, &busy);
            if (mhz != ~0u) { mhz_sum += mhz; ++mhz_n; mhz_min = std::min(mhz_min, mhz); mhz_max = std::max(mhz_max, mhz); }
            if (busy != ~0u) { busy_sum += busy; ++busy_n; }
        }
        const uint64_t frames = g_fg_frames.load(), presents = g_pacing_presents.load();
        const uint64_t calls = g_pacing.top_calls.load(), us = g_pacing.top_us.load();
        const uint64_t waits = g_pacing.waits.load(), wait_us = g_pacing.wait_us.load();
        const uint64_t max_us = g_pacing.top_max_us.exchange(0);
        const bool active = g_present.wanted.load() || calls != calls_at;
        if (active) {
            char clock[96] = "not known";
            if (mhz_n)
                std::snprintf(clock, sizeof clock, "%llu MHz (%u..%u), busy %s%%", static_cast<unsigned long long>(mhz_sum / mhz_n),
                              mhz_min, mhz_max, busy_n ? std::to_string(busy_sum / busy_n).c_str() : "?");
            std::string t;
            // this process's GPU memory by placement: every amdgpu DRM client's fdinfo once (by its client id). Under
            // Wine /proc/self is wineserver's (the server opens the files): this process's Unix pid is found once among
            // the processes whose command line holds this executable's name, as the one with amdgpu clients
            uint64_t vram = 0, gtt = 0;
            const auto memory_of = [&](const std::string& pid, uint64_t* v_kib, uint64_t* g_kib) {
                std::vector<std::string> clients;
                bool any = false;
                const std::string dir = "Z:\\proc\\" + pid + "\\fdinfo\\";
                nr::u8::list(dir + "*", [&](const std::string& file, DWORD) {
                    if (file.empty() || file[0] == '.' || !read_small(dir + file, &t)) return;
                    if (t.find("drm-driver:\tamdgpu") == std::string::npos) return;
                    const auto value = [&](const char* key) -> std::string {
                        const size_t k = t.find(key);
                        if (k == std::string::npos) return {};
                        const size_t e = t.find('\n', k);
                        return t.substr(k + std::strlen(key), e == std::string::npos ? std::string::npos : e - k - std::strlen(key));
                    };
                    const std::string id = value("drm-client-id:");
                    if (std::find(clients.begin(), clients.end(), id) != clients.end()) return;
                    clients.push_back(id);
                    any = true;
                    std::string v = value("drm-resident-vram:"), g = value("drm-resident-gtt:");
                    if (v.empty()) v = value("drm-memory-vram:");
                    if (g.empty()) g = value("drm-memory-gtt:");
                    // the kernel prints a size in the largest unit it divides into: bytes, KiB or MiB (drm_file.c print_size)
                    const auto kib = [](const std::string& s) -> uint64_t {
                        char* end = nullptr;
                        const uint64_t n = std::strtoull(s.c_str(), &end, 10);
                        while (end && *end == ' ') ++end;
                        if (end && std::strncmp(end, "GiB", 3) == 0) return n << 20;
                        if (end && std::strncmp(end, "MiB", 3) == 0) return n << 10;
                        if (end && std::strncmp(end, "KiB", 3) == 0) return n;
                        return n >> 10;
                    };
                    *v_kib += kib(v);
                    *g_kib += kib(g);
                });
                return any;
            };
            if (unix_pid.empty() && pid_tries < 3) {   // (a few tries: the device may come later)
                ++pid_tries;
                std::string name = nr::u8::module_file(nullptr);
                if (const size_t cut = name.find_last_of("\\/"); cut != std::string::npos) name = name.substr(cut + 1);
                for (char& c : name) c = char(std::tolower(static_cast<unsigned char>(c)));
                uint64_t best = 0;
                nr::u8::list("Z:\\proc\\*", [&](const std::string& pid, DWORD) {
                    if (pid.empty() || pid.find_first_not_of("0123456789") != std::string::npos) return;
                    if (!read_small("Z:\\proc\\" + pid + "\\cmdline", &t)) return;
                    for (char& c : t) c = c ? char(std::tolower(static_cast<unsigned char>(c))) : ' ';
                    if (t.find(name) == std::string::npos) return;
                    uint64_t v = 0, g = 0;
                    if (memory_of(pid, &v, &g) && v + g >= best) { best = v + g; unix_pid = pid; }
                });
            }
            if (!unix_pid.empty() && !memory_of(unix_pid, &vram, &gtt)) unix_pid.clear();
            char memory_text[96] = "not known";
            if (!unix_pid.empty())
                std::snprintf(memory_text, sizeof memory_text, "VRAM %llu MiB, GTT %llu MiB",
                              static_cast<unsigned long long>(vram / 1024), static_cast<unsigned long long>(gtt / 1024));
            const std::string memory = memory_text;
            const double sec = 10.0;
            log("[nr] pacing (10 s): %.1f game frames/s, %.1f presents/s; layers in the game's Present %.2f ms a call "
                "(max %.2f), ring waits %llu (%.0f ms); GPU %s; this process's GPU memory: %s",
                double(frames - frames_at) / sec, double(presents - presents_at) / sec,
                calls > calls_at ? double(us - us_at) / 1000.0 / double(calls - calls_at) : 0.0, double(max_us) / 1000.0,
                static_cast<unsigned long long>(waits - waits_at), double(wait_us - wait_us_at) / 1000.0, clock,
                memory.c_str());
        }
        if (active) {
            const std::string sources = take_game_sources();
            if (!sources.empty()) log("[nr] pacing (10 s): the Presents taken as the game's: %s", sources.c_str());
            const uint64_t ev = g_pacing.dlssg_evals.exchange(0), tk = g_pacing.dlssg_taken.exchange(0),
                           hd = g_pacing.dlssg_held.exchange(0), ap = g_pacing.dlssg_at_present.exchange(0),
                           ho = g_pacing.dlssg_hud_own.exchange(0),
                           hx = g_pacing.dlssg_hud_other.exchange(0), hn = g_pacing.dlssg_hud_none.exchange(0);
            if (ev || tk || hd || ap)
                log("[nr] pacing (10 s): DLSS-G: %llu evaluates ran the layers; the game's presents left to them: %llu "
                    "counted, %llu held by the last evaluate; %llu presents ran the layers themselves while DLSS-G was "
                    "active",
                    static_cast<unsigned long long>(ev), static_cast<unsigned long long>(tk), static_cast<unsigned long long>(hd),
                    static_cast<unsigned long long>(ap));
            if (ho || hx || hn)
                log("[nr] pacing (10 s): DLSS-G: its HUD-less frame given NR's change at %llu evaluates, another "
                    "hand-over's at %llu, none at %llu", static_cast<unsigned long long>(ho),
                    static_cast<unsigned long long>(hx), static_cast<unsigned long long>(hn));
        }
        frames_at = frames; presents_at = presents; calls_at = calls; us_at = us; waits_at = waits; wait_us_at = wait_us;
    }
}

void frame_generation_line() {
    ++g_pacing_presents;
    static const bool pacing = [] {
        if (GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version")) std::thread(pacing_watch).detach();
        return true;
    }();
    (void)pacing;
    static uint64_t presents = 0, frames_at = 0;
    static ULONGLONG since = 0;
    ++presents;
    const ULONGLONG now = GetTickCount64();
    if (!since) { since = now; frames_at = g_fg_frames.load(); return; }
    if (now - since < 1000) return;
    const uint64_t frames = g_fg_frames.load() - frames_at;
    char line[160];
    const auto& decl = g_present.declaration;
    // Frame generation seen on: the game's DLSS-G declaration, or more presents than game frames (capped by the display:
    // under 2x) in two seconds in a row of real play - at least 10 game frames a second. A loading screen or a menu
    // presents without upscaling (a few evaluates, many presents) and read as frame generation: one 120 ms pacing pause
    // after an NR change, and "frame generation is likely on" in NR Control.
    static int ratio_seconds = 0;
    const bool playing = frames >= 10;
    ratio_seconds = playing && presents >= frames * 13 / 10 ? ratio_seconds + 1 : 0;
    if ((decl.multiplier > 1 && now - decl.ms < 2000) || ratio_seconds >= 2) g_fg_on_ms = now;
    if (decl.multiplier > 1 && now - decl.ms < 2000) g_fg_declared_ms = now;
    if (decl.multiplier > 1 && now - decl.ms < 2000)
        std::snprintf(line, sizeof line, NR_N("Frame generation: the game's DLSS-G, %ux (its own word)"), decl.multiplier);
    else if (!playing)
        std::snprintf(line, sizeof line, NR_N("Frame generation: not known (no game frame in the last second)"));
    else {
        const double r = double(presents) / double(frames);
        std::snprintf(line, sizeof line,
                      r >= 1.8   ? NR_N("Frame generation: %.2f presents per game frame - frame generation is likely on")
                      : r <= 1.2 ? NR_N("Frame generation: %.2f presents per game frame - none seen")
                                 : NR_N("Frame generation: %.2f presents per game frame"), r);
    }
    nr::pe::control::asi_facts(nullptr, line);
    presents = 0;
    since = now;
    frames_at = g_fg_frames.load();
}

// ---- DLSS-G through NGX: the Present layers at its evaluate ----------------------------------------------------------
// With OptiScaler's "DLSSG via Nvngx" (and any DLSSG replacement behind NGX) Streamline's sl.dlss_g runs frame
// generation inside the game's Present to Streamline's proxy: it evaluates the DLSSG feature on the finished frame
// (DLSSG.Backbuffer, the swap chain's buffer), which makes the generated frame from it and copies it into the real one
// (OptiScaler's Nvngx_FFX: OutputReal), and then presents both on the swap chain under the proxy - the one adopted here.
// The layers at those presents ran after frame generation, on every present: the generated frames made without NR and
// NR paid twice (0.0.8.2's known limitation). So they run at the first evaluate of a game frame instead, on its
// command list, in place on its back buffer, before frame generation reads it - once a game frame, as at the game's own
// Present of a frame generator's proxy; the presents of that frame are left alone (dlssg_present_taken).
// A key of the swap chain the game's last Present came on (never called) and its queue (AddRef), for the layers at the
// evaluate: the guides' order is told by it. g_dlssg_lock.
ID3D12CommandQueue* g_dlssg_queue = nullptr;
void dlssg_note_present(IDXGISwapChain* sc, ID3D12CommandQueue* queue) {
    ID3D12CommandQueue* old = nullptr;
    {
        std::lock_guard<std::mutex> guard(g_dlssg_lock);
        if (g_present.dlssg_sc.load() == sc && g_dlssg_queue == queue) return;
        g_present.dlssg_sc = sc;
        if (queue) queue->AddRef();
        old = g_dlssg_queue;
        g_dlssg_queue = queue;
    }
    if (old) old->Release();
}
// Whether this DLSS-G evaluate runs the Present layers: a frame-generation feature's (or one not known yet: it is taken
// as frame generation by its back buffer), the chain has layers at Present, the evaluate is a game frame's first
// (DLSSG.MultiFrameIndex 1: multi-frame generation evaluates once per generated frame), a Present of the game's was seen
// (its queue, its screen). The queue (AddRef) or null.
ID3D12CommandQueue* dlssg_layers_here(unsigned int id, NVSDK_NGX_Parameter* p) {
    uint32_t index = 1;
    if (p->Get("DLSSG.MultiFrameIndex", &index) != NVSDK_NGX_Result_Success) index = 1;
    if (index > 1) return nullptr;
    const std::shared_ptr<const Chain> chain = chain_now();
    if (!chain || std::none_of(chain->layers.begin(), chain->layers.end(), [](const Layer& l) { return present_layer(l); }))
        return nullptr;
    {
        std::lock_guard<std::mutex> guard(g_lock);
        if (const auto it = g_features.find(id); it != g_features.end() && it->second.feature >= 0 &&
                                                 it->second.feature != kFeatureFrameGeneration)
            return nullptr;
    }
    std::lock_guard<std::mutex> guard(g_dlssg_lock);
    if (!g_dlssg_queue || !g_present.screen.known) return nullptr;
    g_dlssg_queue->AddRef();
    return g_dlssg_queue;
}
void dlssg_layers(ID3D12GraphicsCommandList* cmd, ID3D12Resource* back, ID3D12CommandQueue* queue, uint32_t generated,
                  bool can_wait = false) {
    nr::pe::stats::dlssg_frame();
    ++g_pacing.dlssg_evals;
    const ULONGLONG now = GetTickCount64();
    bool say_once = false;
    {
        std::lock_guard<std::mutex> guard(g_dlssg_lock);
        // this frame's presents (the generated ones and the real one) are added to those still to come - a frame's
        // presents may come after the next frame's evaluate (a presenting thread a frame behind) - up to two frames' worth
        // (a frame whose presents never all came does not keep the next ones from the layers)
        g_present.dlssg_ms = now;
        g_present.dlssg_left = std::min(g_present.dlssg_left.load() + generated + 1, 2 * (generated + 1));
        g_present.dlssg_back = back;
        g_present.dlssg_menu_frame = true;
        if (!g_present.dlssg_said) {
            g_present.dlssg_said = true;
            say_once = true;
        }
    }
    if (say_once)
        log("[nr] Present layers: DLSS-G through NGX (Streamline's frame generation): they run at its evaluate, on its "
            "back buffer before frame generation reads it - once a game frame; its presents are left alone");
    // OptiScaler's own DLSSG replacements read the back buffer as a compute input (NON_PIXEL_SHADER_RESOURCE there,
    // Nvngx_FFX / HudCopy_Dx12)
    const DlssgAt at{cmd, back, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, can_wait};
    const uint64_t from = pacing_us();
    present_layers(nullptr, queue, true, &at);
    const uint64_t took = pacing_us() - from;
    ++g_pacing.top_calls;
    g_pacing.top_us += took;
    for (uint64_t m = g_pacing.top_max_us.load(); took > m && !g_pacing.top_max_us.compare_exchange_weak(m, took);) {}
}
// A Present of the game's swap chain while the layers run at DLSS-G's evaluate: true when it belongs to a game frame
// they already ran on (left alone): the presents its evaluates declared (DLSSG.MultiFrameCount + 1 each) are counted
// down; once none is left (frame generation switched off: no evaluate) the presents take the layers again, from the
// next one on (a time window as well cost the first frame after frame generation went off its NR).
// A second without such an evaluate ends it whatever is left. Keeps the screen and the capture's back buffers current.
// With none left but an evaluate within kDlssgHoldMs the Present is still its frame's: the declared presents can run
// short of those that come (RE Requiem demo under GE-Proton 11-12: the layers then ran at the Present as well -
// after frame generation, on some frames only - and the picture flickered between NR and none; NR off was steady).
// Synchronized by g_dlssg_lock (never takes g_lock so async presenting threads do not wait on NR recording).
constexpr ULONGLONG kDlssgHoldMs = 200;
bool dlssg_present_taken(IDXGISwapChain* sc) {
    ID3D12Resource* log_back = nullptr;
    {
        std::lock_guard<std::mutex> guard(g_dlssg_lock);
        const ULONGLONG last = g_present.dlssg_ms.load();
        if (!last) return false;
        const ULONGLONG since = GetTickCount64() - last;
        const uint32_t left = g_present.dlssg_left.load();
        if (!left) {
            if (since > kDlssgHoldMs) return false;
            ++g_pacing.dlssg_held;
        } else {
            g_present.dlssg_left = left - 1;
            if (since > 1000) { g_present.dlssg_left = 0; return false; }
            ++g_pacing.dlssg_taken;
        }
        if (!g_present.dlssg_back_said && g_present.dlssg_back) {   // what the evaluate's back buffer is (once, for the log)
            g_present.dlssg_back_said = true;
            log_back = g_present.dlssg_back;
        }
    }
    DXGI_SWAP_CHAIN_DESC screen_desc{};
    if (SUCCEEDED(sc->GetDesc(&screen_desc))) screen_of(sc, screen_desc.BufferDesc.Format);
    else {
        std::lock_guard<std::mutex> guard(g_dlssg_lock);
        g_present.screen = {};
    }
    nr::asi::hudcap::d3d12_backs(sc);
    if (log_back) {
        int which = -1;
        DXGI_SWAP_CHAIN_DESC d{};
        if (SUCCEEDED(sc->GetDesc(&d)))
            for (UINT i = 0; i < d.BufferCount && i < 8; ++i) {
                ID3D12Resource* b = nullptr;
                if (SUCCEEDED(sc->GetBuffer(i, IID_PPV_ARGS(&b))) && b) {
                    if (b == log_back) which = int(i);
                    b->Release();
                }
            }
        if (which >= 0)
            log("[nr] Present layers: DLSS-G's back buffer is buffer %d of the game's swap chain %p", which,
                static_cast<void*>(sc));
        else
            log("[nr] Present layers: DLSS-G's back buffer is not one of the buffers of the game's swap chain %p "
                "(a copy): the real frame shown is its OutputReal", static_cast<void*>(sc));
    }
    return true;
}

// Whether this Present goes into present_layers: while the chain has Present layers, every one; else twice a second,
// so a Present layer turned on in NR Control runs without waiting for a game evaluate (the game in its menus, an
// upscaler not called yet: Present layers need none).
bool present_due() {
    if (g_present.wanted.load()) return true;
    const uint64_t now = GetTickCount64();
    if (now - g_present.wanted_checked_ms.load() < 500) return false;
    g_present.wanted_checked_ms = now;
    return true;
}

// A game frame generation's proxy followed (adopt_fg_proxy): the layers run at its Present only. NR Control's Present
// hook below sees frame generation's own presents of the swap chain under the proxy, on its own thread and queue;
// running the layers there too (the second-long fallback: a slow first proxy frame, a loading pause) put two queues on
// the same command list, images and fence ring without any order between them.
std::atomic<bool> g_fg_proxy_active{false};
bool fg_inner(IDXGISwapChain* sc);
// The game's newest swap chain is a frame generator's own (adopt_swapchain: OptiScaler's XeFG or FSR FG output made it
// inside the game's creation call, so no followed frame-generation call adopted it). Its Present is hooked and runs the
// layers once a game frame; every other swap chain NR Control's hook sees then is presented by frame generation's own
// threads. While the game is slow to present (loading at under one frame a second) the second-long fallback below would
// run the layers there as well, on the presenting thread and its queue, at the same time as the game thread on its own:
// two queues on one command list, images and fence ring without any order between them (as g_fg_proxy_active above).
std::atomic<bool> g_fg_proxy_held{false};
bool game_swapchain(IDXGISwapChain* sc);
thread_local uint64_t g_probe_shown = 0;   // on_present -> on_shown: the probe's number + 1
// Frame generation with the game now, for NRFrameReuse's even frames (Session::note_frame_generation): a frame
// generator's swap chain followed or adopted, or frame generation measured on (frame_generation_line) in the last 2 s.
// 1: its inputs come through calls followed (nr_asi_hudcap.hpp fg_delay: XeSS frame generation's, FSR frame
// generation's through the FidelityFX API - the game's own, or OptiScaler's own frame generation's), handed over as
// many frames later as the frames are shown; 2: another (FSR 3.0 linked into the game, DLSS-G through a library of its
// own, a game dispatching FSR frame generation itself, measured only). The even frames' state goes to the calls too.
std::atomic<int> g_fg_kinds{0};   // the adopted proxies' libraries: 1 XeSS frame generation, 2 another, 4 FSR 3.0's swap
                                  // chain linked into the game (adopt_fg_proxy; its inputs pass through no call of ours)
namespace dlssg_delay { void collect_unused(); }
void note_frame_generation() {
    const ULONGLONG on = g_fg_on_ms.load();
    const bool fg = g_fg_proxy_active.load() || g_fg_proxy_held.load() || (on && GetTickCount64() - on < 2000);
    // (the game's own XeSS frame generation's swap chain followed: its calls are, whether it makes any now or not)
    const char* reason=nullptr;
    // (FSR 3.0's swap chain linked into the game: its camera, depth and vectors reach it inside the game - never followed)
    const bool linked = (g_fg_kinds.load() & 4) != 0;
    const bool followed = !linked && nr::asi::hudcap::fg_followed(g_fg_kinds.load() == 1 && !g_fg_proxy_held.load(),&reason);
    // (frame generation through a library hooked here - its swap chain adopted or held, or DLSS-G's own word through NGX -
    // that has made no call yet: none so far, not "another". Frame generation only measured (more presents than game
    // frames) or FSR 3.0's linked swap chain is frame generation whose inputs pass no call of ours: never "not started")
    const ULONGLONG declared = g_fg_declared_ms.load();
    const bool through_hooks = !linked && (g_fg_proxy_active.load() || g_fg_proxy_held.load() ||
                                           (declared && GetTickCount64() - declared < 2000));
    nr::pe::Session::note_frame_generation(!fg || (!followed && through_hooks && nr::asi::hudcap::fg_not_started()) ? 0 : followed ? 1 : 2,reason);
    const auto chain=chain_now();
    const bool capture=fg && followed && chain && std::any_of(chain->layers.begin(),chain->layers.end(),
        [](const Layer& l){return present_layer(l) && delayed_layer(l);});
    if(!capture)dlssg_delay::collect_unused();
    nr::asi::hudcap::fg_delay(capture ? nr::pe::Session::frames_delay() : 0,capture);
}
void on_present(IDXGISwapChain* sc, ID3D12CommandQueue* queue, int encoding) {
    if (g_vk_swap_active.load(std::memory_order_acquire)) return;
    g_present.sys_calls.fetch_add(1u, std::memory_order_relaxed);
    nr::pe::watchdog::beat();
    nr::pe::stats::shown_present();
    nr::pe::watchdog::Phase phase("the system's Present (NR Control's hook)");
    frame_generation_line();
    note_frame_generation();
    const bool served_above = GetTickCount64() - g_present.top_ms.load() < 1000;
    const bool fg_active = g_fg_proxy_active.load();
    const bool fg_in = fg_inner(sc);
    const bool fg_held_other = g_fg_proxy_held.load() && !game_swapchain(sc);
    const bool fg_owned = fg_active || fg_in || fg_held_other;
    const uint64_t probe = present_probe_budget() ? g_probe_presents.fetch_add(1) : ~0ull;
    const bool probing = probe < present_probe_budget();
    if (!served_above && !fg_owned) {
        dlssg_note_present(sc, queue);
        const bool taken = dlssg_present_taken(sc);
        if (!taken && (present_due() || g_present.held.load())) {   // held: features to let go of
            if (probing) probe_back(sc, queue, "system Present, before the layers", probe);
            present_layers(sc, queue, false);
        } else if (g_present.wanted.load(std::memory_order_relaxed)) {
            g_present.skip_mask.fetch_or(taken ? 0x10u : 0x20u, std::memory_order_relaxed);
        }
    } else if (g_present.wanted.load(std::memory_order_relaxed)) {
        const uint32_t bits = (served_above ? 0x01u : 0u) | (fg_active ? 0x02u : 0u) |
                              (fg_in ? 0x04u : 0u) | (fg_held_other ? 0x08u : 0u);
        g_present.skip_mask.fetch_or(bits, std::memory_order_relaxed);
    }
    if (!g_present.wanted.load()) late_present(sc, queue, encoding);
    if (probing) g_probe_shown = probe + 1;   // on_shown: after NR Control
}
// After NR Control at the system's Present (drawn there on every frame shown): what is shown.
void on_shown(IDXGISwapChain* sc, ID3D12CommandQueue* queue) {
    if (const uint64_t probe = std::exchange(g_probe_shown, 0)) probe_back(sc, queue, "at the system's Present (what is shown)", probe - 1);
    debug_present_dump(sc, queue);   // what is shown, after whatever ran here and NR Control
}

// ---- the Present layers before frame generation: the swap chain the game itself holds ------------------------------
// NR Control's Present hook sits in the system's DXGI, under OptiScaler's swap chain: with OptiScaler's frame generation
// on, the frames it generates were made from the picture without the Present layers by then, and those frames would be
// shown without them. So the layers run at the Present of the swap chain the game holds (OptiScaler's frame-generation
// proxy while FG is on), before OptiScaler's own Present work: once a game frame, and the generated frames are made
// from that picture - as the forked OptiScaler ran its finished picture inside its FG present hook before generating,
// and as RenoDX's pre-FG composition runs NR once a game frame before DLSS-G. Found through the game's dxgi.dll
// (OptiScaler as dxgi.dll): CreateDXGIFactory*, its factories' CreateSwapChain*, and the swap chains returned to the
// game (only the outermost creation: the ones frame generation makes inside it are under OptiScaler); every function
// hooked once. Each hooked function gets a detour of its own (an instance of the templates below) holding its own
// original, written before the hook goes live - so a call that arrives the moment it does finds it. The system's DXGI
// functions are patched in place by MinHook (hook_slot); any other module's only through the vtable slot.
std::mutex g_sc_lock;
std::unordered_map<IDXGISwapChain*, ID3D12CommandQueue*> g_game_swapchains;   // the game's; nullptr when GetDevice() returns the queue (no COM ref held), else AddRef'd queue
std::unordered_map<IDXGISwapChain*, ID3D11Device*> g_game_swapchains11;       // a D3D11 game's; nullptr when GetDevice() returns that device (no COM ref held), else AddRef'd device
// a D3D11 swap chain forgotten (under g_sc_lock): the device held for it let go
void forget11(IDXGISwapChain* sc) {
    if (const auto it = g_game_swapchains11.find(sc); it != g_game_swapchains11.end()) {
        if (it->second) it->second->Release();
        g_game_swapchains11.erase(it);
    }
}
// An adopted D3D12 swap chain's other names: the swap chain under Streamline's proxy and its COM identity (no reference
// held; compared only). A Present on a pointer the table does not know finds the adopted one through them.
struct GameSwapMeta {
    IDXGISwapChain* sc = nullptr;
    IDXGISwapChain* base = nullptr;
    IUnknown* identity = nullptr;
};
std::vector<GameSwapMeta> g_game_swap_meta;   // newest last, under g_sc_lock
void erase_game_swap_meta_locked(IDXGISwapChain* sc) {
    g_game_swap_meta.erase(std::remove_if(g_game_swap_meta.begin(), g_game_swap_meta.end(),
                                          [sc](const GameSwapMeta& m) { return m.sc == sc; }),
                           g_game_swap_meta.end());
}
void* slot_function(void* object, int slot);
bool system_function(void* fn, HMODULE* owner, std::wstring* name);
void remember_d3d12_swapchain(IDXGISwapChain* chain, ID3D12CommandQueue* queue, bool allow_self_queue);
void watch_colour(IDXGISwapChain* sc);
bool game_swapchain(IDXGISwapChain* sc) {
    std::lock_guard<std::mutex> guard(g_sc_lock);
    return g_game_swapchains.count(sc) != 0;
}
void d11_present_layers(IDXGISwapChain* sc, ID3D11Device* device);   // the D3D11 section
bool d11_present_due();
std::atomic<ULONGLONG> g_d11_top_ms{0};   // the game's own D3D11 swap chain served the layers then
thread_local int t_creating = 0;

enum DetourKind { kDetourPresent, kDetourPresent1, kDetourColour, kDetourCreate, kDetourCreateHwnd, kDetourCreateCore, kDetourCreateComp,
                  kDetourKinds };
constexpr int kDetoursPerKind = 8;   // functions of one kind: one per class of swap chain / factory the game makes
void* g_detour_original[kDetourKinds][kDetoursPerKind] = {};   // never cleared: a hook is never removed
int g_detours_used[kDetourKinds] = {};                         // g_sc_lock
std::unordered_map<void*, int> g_hooked_functions[kDetourKinds];   // per kind: hooked (or not hookable) function ->
                                                                   // instance, -1 not hookable, -2 hooked by NR
                                                                   // Control (g_sc_lock)

// FSR frame generation paces its presents by a moving average of the last frames' times (FidelityFX SDK,
// FrameInterpolationSwapchainDX12.cpp interpolationThread: half the average less its variance), and starts that average
// afresh only when frame generation is switched on or after a gap of more than 0.1 s between frames. When NR got
// heavier and then lighter again (Passes 3 back to 1, a layer removed) it went on presenting at the heavy frame time,
// the GPU idled between frames and lowered its clock, and the frame rate stayed down until frame generation was
// toggled (user 10-30, DL:TB, every placement). So once the NR settings, the network or NR's switch have stayed put for
// half a second after a change, with frame generation seen on, the game's Present waits 120 ms once: the gap restarts
// the average, as toggling frame generation does.
void fg_pacing_restart() {
    static uint64_t seen_version = 0;
    static uint32_t seen_net = 0;
    static int seen_on = -1;
    static ULONGLONG changed_ms = 0;
    static int told = 0;
    const std::shared_ptr<const Chain> chain = chain_now();
    const uint64_t version = chain ? chain->version : 0;
    const nr::control::Shared* s = nr::pe::control::page();
    const uint32_t net = s ? s->net_running : nr::control::kNoNet;
    const int on = nr::dlssnr::nr_on_now() ? 1 : 0;
    const ULONGLONG now = GetTickCount64();
    if (seen_on < 0 || version != seen_version || net != seen_net || on != seen_on) {
        if (seen_on >= 0) changed_ms = now;
        seen_version = version; seen_net = net; seen_on = on;
        return;
    }
    if (!changed_ms || now - changed_ms < 500) return;
    changed_ms = 0;
    if (now - g_fg_on_ms.load() > 3000) return;   // frame generation not seen on
    if (told++ < 20)
        log("[nr] frame generation: its frame pacing restarted after an NR change (one 120 ms pause; FSR frame generation "
            "keeps the old frame time otherwise)");
    Sleep(120);
}

// The swap chain's device as interface T, checked: what GetDevice hands back answers QueryInterface for T itself (a
// wrapper that ignores the asked IID and hands out another interface is not taken for it). AddRef'd; null otherwise.
template <class T>
T* swapchain_get_device_checked(IDXGISwapChain* sc) {
    if (!sc) return nullptr;
    T* raw = nullptr;
    if (FAILED(sc->GetDevice(IID_PPV_ARGS(&raw))) || !raw) return nullptr;
    IUnknown* const unk = static_cast<IUnknown*>(raw);
    T* verified = nullptr;
    if (FAILED(unk->QueryInterface(IID_PPV_ARGS(&verified))) || !verified) {
        if (verified) verified->Release();
        verified = nullptr;
    }
    unk->Release();
    return verified;
}
// Whether a and b are one COM object (the same IUnknown).
bool same_com_object(IUnknown* a, IUnknown* b) {
    if (a == b) return a != nullptr;
    if (!a || !b) return false;
    IUnknown* ua = nullptr;
    IUnknown* ub = nullptr;
    const bool ok = SUCCEEDED(a->QueryInterface(IID_PPV_ARGS(&ua))) &&
                    SUCCEEDED(b->QueryInterface(IID_PPV_ARGS(&ub))) &&
                    ua && ua == ub;
    if (ua) ua->Release();
    if (ub) ub->Release();
    return ok;
}

// AddRef'd; null: none found (said once per swap chain). A D3D11 swap chain, or one inside frame generation, is not one.
ID3D12CommandQueue* resolve_unknown_swapchain_queue(IDXGISwapChain* sc, bool known_entry, bool d3d12_self) {
    if (!sc || fg_inner(sc)) return nullptr;
    if (ID3D11Device* probe11 = swapchain_get_device_checked<ID3D11Device>(sc)) {
        probe11->Release();
        return nullptr;
    }
    IUnknown* ident = nullptr;
    if (SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&ident))) && ident) ident->Release();
    IDXGISwapChain* const base = nr::pe::split::unwrap_d3d12_object(sc);
    ID3D12CommandQueue* queue = nullptr;
    const char* via = nullptr;
    auto lookup_stored_locked = [&](IDXGISwapChain* key) -> ID3D12CommandQueue* {
        const auto it = g_game_swapchains.find(key);
        if (it != g_game_swapchains.end() && it->second) {
            it->second->AddRef();
            return it->second;
        }
        return nullptr;
    };
    {
        std::lock_guard<std::mutex> guard(g_sc_lock);
        if (base && base != sc) {
            queue = lookup_stored_locked(base);
            if (queue) via = "unwrapped-map";
        }
        if (!queue) {
            for (auto it = g_game_swap_meta.rbegin(); it != g_game_swap_meta.rend(); ++it) {
                if (ident && it->identity == ident) {
                    queue = lookup_stored_locked(it->sc);
                    if (queue) { via = "com-identity"; break; }
                }
                if (base && it->base == base) {
                    queue = lookup_stored_locked(it->sc);
                    if (queue) { via = "unwrapped-base"; break; }
                }
            }
        }
    }
    if (!queue && !d3d12_self) {
        queue = swapchain_get_device_checked<ID3D12CommandQueue>(sc);
        if (queue) via = "GetDevice";
    }
    if (!queue && base && base != sc) {
        queue = swapchain_get_device_checked<ID3D12CommandQueue>(base);
        if (queue) via = "unwrapped-GetDevice";
    }
    DXGI_SWAP_CHAIN_DESC sd{};
    const bool have_desc = SUCCEEDED(sc->GetDesc(&sd));
    if (queue) {
        HMODULE owner = nullptr;
        std::wstring name;
        const bool allow_self = !d3d12_self && system_function(slot_function(sc, 8), &owner, &name);
        remember_d3d12_swapchain(sc, queue, allow_self);
        watch_colour(sc);
        static std::atomic<int> logged{0};
        if (logged.fetch_add(1, std::memory_order_relaxed) < 4) {
            log("[nr] Present layers: resolved swap chain %p (hwnd %p, %ux%u) -> queue %p via %s",
                static_cast<void*>(sc), static_cast<void*>(have_desc ? sd.OutputWindow : nullptr),
                have_desc ? sd.BufferDesc.Width : 0u, have_desc ? sd.BufferDesc.Height : 0u,
                static_cast<void*>(queue), via ? via : "?");
        }
        return queue;
    }
    static std::atomic<void*> last_failed{nullptr};
    if (last_failed.exchange(sc, std::memory_order_relaxed) != sc) {
        log("[nr] Present layers: could not resolve D3D12 queue for swap chain %p (known=%d, self=%d, hwnd=%p, %ux%u)",
            static_cast<void*>(sc), known_entry ? 1 : 0, d3d12_self ? 1 : 0,
            static_cast<void*>(have_desc ? sd.OutputWindow : nullptr),
            have_desc ? sd.BufferDesc.Width : 0u, have_desc ? sd.BufferDesc.Height : 0u);
    }
    return nullptr;
}

void game_present_before(IDXGISwapChain* sc) {
    if (g_vk_swap_active.load(std::memory_order_acquire)) return;
    g_present.top_seen.fetch_add(1u, std::memory_order_relaxed);
    nr::pe::watchdog::game_beat();
    nr::pe::stats::game_present();
    fg_pacing_restart();
    ID3D12CommandQueue* queue = nullptr;
    ID3D11Device* d11 = nullptr;
    bool known_entry = false, d3d12_self = false, d3d11_seen = false;
    {
        std::lock_guard<std::mutex> guard(g_sc_lock);
        const auto it = g_game_swapchains.find(sc);
        if (it != g_game_swapchains.end()) {
            known_entry = true;
            if (it->second) { queue = it->second; queue->AddRef(); }   // (fg_forget may let it go)
            else d3d12_self = true;
        }
        if (const auto it11 = g_game_swapchains11.find(sc); it11 != g_game_swapchains11.end()) {
            if (it11->second) { d11 = it11->second; d11->AddRef(); }
            else d3d11_seen = true;
        }
    }
    if (!queue && d3d12_self) queue = swapchain_get_device_checked<ID3D12CommandQueue>(sc);
    if (!queue && d3d11_seen) d11 = swapchain_get_device_checked<ID3D11Device>(sc);
    if (!queue && !d11 && !d3d11_seen) queue = resolve_unknown_swapchain_queue(sc, known_entry, d3d12_self);
    struct Pin { ID3D12CommandQueue* q; ~Pin() { if (q) q->Release(); } } pin{queue};
    // NR_PRESENT_UNDER=1 (measurement only): leave the layers to NR Control's Present hook, under OptiScaler (and after
    // its frame generation), for comparing the two places
    static const bool under = [] { char b[8] = {}; return GetEnvironmentVariableA("NR_PRESENT_UNDER", b, 8) && b[0] == '1'; }();
    // NR Control (nr_pe_menu.hpp draw_game): a game frame for its bookkeeping - the menu itself is drawn at the system's
    // Present, on every frame shown (frame generation's too), as OptiScaler draws its own; here only while that has not
    // drawn it for a second
    if (d11) {
        if (!under && d11_present_due()) {
            d11_present_layers(sc, d11);
            g_d11_top_ms = GetTickCount64();
        }
        if (!under) nr::pe::menu::draw_game(sc, d11);
        d11->Release();
        return;
    }
    if (!queue || under) return;
    const uint64_t from = pacing_us();
    dlssg_note_present(sc, queue);
    const bool taken = dlssg_present_taken(sc);
    bool new_frame = true;   // for NR Control: the first present of that game frame
    if (taken) {
        std::lock_guard<std::mutex> guard(g_dlssg_lock);
        new_frame = std::exchange(g_present.dlssg_menu_frame, false);
    }
    if (taken) {
        g_present.top_ms = GetTickCount64();
    } else if (present_due()) {
        if (g_present.dlssg_ms.load() && GetTickCount64() - g_present.dlssg_ms.load() <= 1000) ++g_pacing.dlssg_at_present;
        const uint64_t probe = present_probe_budget() ? g_probe_presents.load() : ~0ull;   // (the system's Present counts it)
        const bool probing = probe < present_probe_budget();
        if (probing) probe_back(sc, queue, "the game's swap chain, as the game hands it", probe);
        present_layers(sc, queue, true);
        if (probing) probe_back(sc, queue, "the game's swap chain, after the layers", probe);
        g_present.top_ms = GetTickCount64();
    }
    nr::pe::menu::draw_game(sc, queue, new_frame);
    const uint64_t took = pacing_us() - from;
    ++g_pacing.top_calls;
    g_pacing.top_us += took;
    for (uint64_t m = g_pacing.top_max_us.load(); took > m && !g_pacing.top_max_us.compare_exchange_weak(m, took);) {}
}

void adopt_swapchain(IUnknown* device, IDXGISwapChain* sc);
void watch_colour(IDXGISwapChain* sc);

// A frame-generation library: its own thread presents the game's frames and the generated ones to the swap chain under
// its proxy. Present calls made from inside one are frame generation's, not the game's.
bool fg_library_name(std::wstring name) {
    for (wchar_t& c : name) c = wchar_t(std::towlower(c));
    return name.rfind(L"libxess_fg", 0) == 0 || name.find(L"framegeneration") != std::wstring::npos ||
           name.rfind(L"amd_fidelityfx", 0) == 0 || name == L"sl.dlss_g.dll" || name == L"nvngx_dlssg.dll" ||
           name.rfind(L"dlssg_to_fsr3", 0) == 0 || name.rfind(L"dlss-enabler", 0) == 0 ||
           // FSR 3.0 / 3.1.0 as DLLs: the frame-generation swap chain lives in the DX12 backend
           name.rfind(L"ffx_backend_dx12", 0) == 0 || name.rfind(L"ffx_frameinterpolation", 0) == 0 ||
           name.rfind(L"ffx_fsr3", 0) == 0;
}
// The swap chains a frame-generation swap chain made under its proxy while the game's call creating it was followed
// (FSR 3.0 below): their Presents are frame generation's, whichever module makes them - with FSR 3.0 linked into the
// game's executable its presenting thread runs in the executable. g_sc_lock.
std::unordered_set<IDXGISwapChain*> g_fg_inner;
std::atomic<bool> g_fg_inner_any{false};
thread_local std::vector<IDXGISwapChain*>* t_fg_inners = nullptr;   // set while a followed creation call runs
bool fg_inner(IDXGISwapChain* sc) {
    if (!g_fg_inner_any.load(std::memory_order_relaxed)) return false;
    std::lock_guard<std::mutex> guard(g_sc_lock);
    return g_fg_inner.count(sc) != 0;
}
// Every D3D12 swap chain a hooked factory made, the game's or one frame generation made under its proxy: the queue it was
// made with, for NR Control at the system's Present (nr_pe_menu.hpp note_swapchain_queue).
void note_queue(IUnknown* device, IDXGISwapChain* sc) {
    if (!device || !sc) return;
    ID3D12CommandQueue* queue = nullptr;
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&queue))) && queue) {
        nr::pe::menu::note_swapchain_queue(sc, queue);
        queue->Release();
    }
}
// A swap chain the factory made: under a followed frame-generation call one of its inner ones; otherwise a new one of the
// game's, never an inner one (an address freed and taken again).
void note_created(IDXGISwapChain* sc) {
    if (t_fg_inners) { t_fg_inners->push_back(sc); return; }
    if (!g_fg_inner_any.load()) return;
    std::lock_guard<std::mutex> guard(g_sc_lock);
    g_fg_inner.erase(sc);
}
// Which module a caller is in, by address ranges kept from when the modules were loaded: never through the loader
// (GetModuleHandleExW / GetModuleFileNameW take the loader lock). These questions are asked on every Present and in
// frame generation's calls, also on its own threads: a thread loading a DLL that waits for one of them would wait for
// ever.
size_t image_size(HMODULE m) {
    if (!m) return 0;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(m);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(reinterpret_cast<const uint8_t*>(m) + dos->e_lfanew);
    return nt->Signature == IMAGE_NT_SIGNATURE ? nt->OptionalHeader.SizeOfImage : 0;
}
struct ModuleRange { uintptr_t lo = 0, hi = 0; };
ModuleRange range_of(HMODULE m) {
    ModuleRange r;
    if (const size_t n = image_size(m)) { r.lo = reinterpret_cast<uintptr_t>(m); r.hi = r.lo + n; }
    return r;
}
bool in_range(const ModuleRange& r, const void* a) {
    const auto v = reinterpret_cast<uintptr_t>(a);
    return v >= r.lo && v < r.hi;
}
ModuleRange g_opti_range, g_self_range;   // InitializeASI
// The frame-generation libraries' ranges (fg_library_name): added at their load, cleared at their unload.
constexpr int kFgRanges = 64;
std::atomic<uintptr_t> g_fg_lo[kFgRanges], g_fg_hi[kFgRanges];
std::atomic<int> g_fg_ranges{0};
std::mutex g_fg_range_lock;
void fg_range_set(uintptr_t lo, uintptr_t hi) {   // hi 0: the module at lo went
    if (!lo) return;
    std::lock_guard<std::mutex> guard(g_fg_range_lock);
    const int n = g_fg_ranges.load();
    for (int i = 0; i < n; ++i)
        if (g_fg_lo[i].load() == lo) { g_fg_hi[i].store(hi); return; }
    if (!hi || n >= kFgRanges) return;
    g_fg_lo[n].store(lo);
    g_fg_hi[n].store(hi);
    g_fg_ranges.store(n + 1, std::memory_order_release);
}
bool in_fg_library(const void* a) {
    const auto v = reinterpret_cast<uintptr_t>(a);
    const int n = g_fg_ranges.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i)
        if (v >= g_fg_lo[i].load(std::memory_order_relaxed) && v < g_fg_hi[i].load(std::memory_order_relaxed)) return true;
    return false;
}

// The layers run at the game's own Present call only: the outermost hooked Present on its thread (a proxy whose Present
// calls its own Present1 or the swap chain under it - XeSS frame generation's - runs them once), and not one a
// frame-generation library makes from its own thread (the game's frames and the generated ones under its proxy: there
// the layers ran on every present, generated ones too, at twice the cost - with NR's 12 ms at 4K frame generation then
// gave no frame more). The proxy itself is adopted where the game gets it (adopt_fg_proxy below); a frame generator not
// followed there leaves the layers to NR Control's Present hook, after frame generation, as before.
thread_local int t_present_depth = 0;
struct PresentDepth {
    bool game;
    PresentDepth(void* caller, IDXGISwapChain* sc)
        : game(t_present_depth++ == 0 && !in_fg_library(caller) && !fg_inner(sc)) {}
    ~PresentDepth() { --t_present_depth; }
};

// Which swap chain and which call site the Presents taken as the game's came from, for the pacing line: under a frame
// generator they must be one a game frame; more means a generator's own presents are taken as the game's. Call sites
// are kept as return addresses (no loader call on a Present) and named on the pacing thread.
struct GamePresentSource { IDXGISwapChain* sc; void* caller; uint64_t n; };
std::mutex g_game_sources_lock;
GamePresentSource g_game_sources[16];
int g_game_sources_n = 0;
void note_game_present(IDXGISwapChain* sc, void* caller) {
    std::lock_guard<std::mutex> guard(g_game_sources_lock);
    for (int i = 0; i < g_game_sources_n; ++i)
        if (g_game_sources[i].sc == sc && g_game_sources[i].caller == caller) { ++g_game_sources[i].n; return; }
    if (g_game_sources_n < 16) g_game_sources[g_game_sources_n++] = {sc, caller, 1};
}
std::string take_game_sources() {   // the pacing thread: the last ten seconds' sources, named, and a fresh count
    GamePresentSource copy[16];
    int n = 0;
    {
        std::lock_guard<std::mutex> guard(g_game_sources_lock);
        n = g_game_sources_n;
        std::copy(g_game_sources, g_game_sources + n, copy);
        g_game_sources_n = 0;
    }
    std::string text;
    for (int i = 0; i < n; ++i) {
        HMODULE m = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCWSTR>(copy[i].caller), &m);
        std::string name = m ? nr::u8::module_file(m) : std::string("?");
        if (const size_t cut = name.find_last_of("\\/"); cut != std::string::npos) name = name.substr(cut + 1);
        char one[160];
        std::snprintf(one, sizeof one, "%s%p from %s+0x%llx: %llu", text.empty() ? "" : "; ", static_cast<void*>(copy[i].sc),
                      name.c_str(), static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(copy[i].caller) -
                                                                    reinterpret_cast<uintptr_t>(m)),
                      static_cast<unsigned long long>(copy[i].n));
        text += one;
    }
    return text;
}

// ---- Anti-Latency and even frame pacing (Linux) --------------------------------------------------------------------------
// Anti-Latency ([AntiLatency] Enabled): the game's next frame starts no sooner than T after this one's (a wait after its DXGI
// Present returns / at a Vulkan game's own present), T = the GPU's time a game frame x 1.015 + 0.03 ms: the GPU just short of
// saturation, so no finished frame waits in a queue (AMD Anti-Lag's principle). The GPU's time a frame: a fence of ours
// signalled on a D3D12 game's queue after its Present (the whole frame, frame generation's in-Present work too) against the
// game thread's first ExecuteCommandLists of the frame; Vulkan / D3D11 games: the presents' completions.
// Even frame pacing (a unidirectional unsplit layer's NRFrameReusePacing / FrameReusePacing): every present of the game's swap
// chain (the newest made) is taken at winevulkan's vkQueuePresentKHR - vkd3d-proton's (on its "vkd3d_queue" thread, which
// also submits the next frame: never held there), DXVK's and the game's own - and presented by a thread of ours at its time:
// the game frame's start + D (the largest start -> done of the recent frames), k presents a game frame (frame generation) on an
// even grid of the game frame's period / k, a present held at most one game frame. The device's queue calls then take our
// queue lock (the D3D12 route does not hook them otherwise). Either switch: the presents go through the pacer (with pacing off
// each is shown when done - the latency measured).
namespace pace {
std::atomic<bool> al{false}, hold{false};   // the switches as the chain has them (configure)
bool on() { return al.load(std::memory_order_relaxed) || hold.load(std::memory_order_relaxed); }
bool hold_on() { return hold.load(std::memory_order_relaxed); }
bool limit_on() { return al.load(std::memory_order_relaxed); }
std::mutex m;
std::deque<double> starts;   // the game frames' starts whose present has not reached vkQueuePresentKHR yet
std::deque<double> taken;    // the starts taken lately, newest last (under m): put back when k was counted wrong
std::atomic<uint64_t> switch_epoch{0};   // bumped when a switch changes
void configure(bool anti_latency, bool pacing) {
    const bool a0 = al.exchange(anti_latency), h0 = hold.exchange(pacing);
    if (a0 != anti_latency || h0 != pacing) {
        // (the starts recorded before: their presents went straight while both were off - a later present must not take one:
        // a present shown 3 s late was such a start)
        { std::lock_guard<std::mutex> g(m); starts.clear(); taken.clear(); }
        ++switch_epoch;   // (the presents-a-game-frame window starts again: frames passed straight are not in it)
        log("[nr] Anti-Latency %s, even frame pacing %s", anti_latency ? "on" : "off", pacing ? "on (a layer with unsplit frame reuse)" : "off");
    }
}
double now_ms() {
    static const double inv = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return 1000.0 / double(f.QuadPart); }();
    LARGE_INTEGER c; QueryPerformanceCounter(&c); return double(c.QuadPart) * inv;
}
// Even frame pacing holding the game's presents now - its switch on and a present taken by the hold (take) in the last second:
// FidelityFX frame generation's own pacing is set aside only then (nr_ffx_pacing.hpp; without the hold nothing evens its presents)
std::atomic<double> held_at{0.0};
bool holding() {
    const double at = held_at.load(std::memory_order_relaxed);
    return hold_on() && at > 0.0 && now_ms() - at < 1000.0;
}
void sleep_until(double t) {
    for (;;) {
        const double left = t - now_ms();
        if (left <= 0.0) return;
        if (left > 2.0) Sleep(DWORD(left - 1.5)); else if (left > 0.15) Sleep(0); else YieldProcessor();
    }
}
double s_cur = 0.0;          // the current game frame's start (the limiter let the game's thread go)
double T = 0.0;              // the limiter's period, ms (0: none yet)
// a queue standing on the GPU: each of the last 16 frames' first GPU work waited behind the frame before (the least wait over
// 1 ms) - the next frame starts later by an eighth of the least wait until it is gone (the period alone drains it by its 1.5 %
// margin a frame: seconds after a switch that raised the cost). q_drain_at: when it was measured (older than 0.5 s: none)
double q_drain = 0.0, q_drain_at = 0.0;
double lim_ms = 0.0; uint64_t lim_n = 0;   // the limiter's waits (the status's window)
std::atomic<int> api{0};     // 1: the game's frames end at a DXGI Present (D3D games), 2: at its own vkQueuePresentKHR
std::atomic<uint64_t> frames_total{0};   // the game's frames ended, counted always (presents a game frame = takes / frames)
std::atomic<DWORD> game_tid{0};   // the thread of the game's DXGI Present
double first_ecl = 0.0;      // the game thread's first ExecuteCommandLists on its swap chain's queue since the frame began (under m)
// the game's frame ends (its Present is called): its start goes to the queue the present takes it from
void frame_end(int from) {
    const bool vk_owned = g_vk_standalone.load(std::memory_order_acquire) || g_vk_swap_active.load(std::memory_order_acquire);
    if (from == 1 && vk_owned) return;
    if (from == 2 && api.load() == 1 && !vk_owned) return;
    ++frames_total;   // (always: presents still held are taken after both switches went off - a trace read them as 4 a frame)
    if (!on()) return;
    api = from;
    if (from == 1) game_tid = GetCurrentThreadId();
    std::lock_guard<std::mutex> g(m);
    // (the limiter sets s_cur; with both switches off it returns at once - a start older than a second is from before: now)
    if (const double t = now_ms(); s_cur == 0.0 || t - s_cur > 1000.0) s_cur = t;
    starts.push_back(s_cur);
    while (starts.size() > 8) starts.pop_front();
}
// the frame's first GPU work, Vulkan / D3D11 games: the first submit on the paced queue at or after the frame's start
std::atomic<VkQueue> paced_q{VK_NULL_HANDLE};
std::mutex sub_m;
std::deque<double> sub_times;   // the paced queue's submits
void submitted(VkQueue q) {
    if (!q || q != paced_q.load(std::memory_order_relaxed)) return;
    const double t = now_ms();
    std::lock_guard<std::mutex> g(sub_m);
    sub_times.push_back(t);
    while (sub_times.size() > 1024) sub_times.pop_front();
}
double take_start() {   // (under m)
    if (starts.empty()) return now_ms();
    const double v = starts.front(); starts.pop_front();
    taken.push_back(v);
    while (taken.size() > 8) taken.pop_front();
    return v;
}
// A D3D12 game's frame done on the GPU: our fence on its swap chain's queue after its Present
// q / d: identities only (no reference); f is ours and holds its device, so d's address is not reused while f lives
struct GameFence { ID3D12CommandQueue* q{}; ID3D12Device* d{}; ID3D12Fence* f{}; uint64_t v = 0; };
GameFence gfence;   // (under m)
struct GfWait { ID3D12Fence* f; uint64_t v; double s, a; ID3D11Fence* f11 = nullptr; double q = 0.0; };   // f / f11: a reference of the wait's own
// (q: the frame's first GPU work where seen - a D3D12 game's first ExecuteCommandLists - else its present returned: the
// queue drain's wait behind the frame before, never read over)
std::deque<GfWait> gf_waits;   // (under m)
std::condition_variable gf_cv;
std::atomic<double> gf_seen{0.0};   // the last game fence completion (ms)
std::atomic<double> late_gf{0.0}, late_pacer{0.0};   // the longest start -> done of the recent frames: game fence / pacer (ms)
std::atomic<int> t_calm{0};   // the limiter's period settled: updates in a row with its target within 3 %
void game_fence_thread() {
    std::deque<double> h, hq; nr::pe::frame_latency::Lateness hl; double prev = 0.0;
    const HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    for (;;) {
        GfWait w;
        { std::unique_lock<std::mutex> g(m); gf_cv.wait(g, [] { return !gf_waits.empty(); }); w = gf_waits.front(); gf_waits.pop_front(); }
        // (a D3D12 game's fence, or a native D3D11 game's - Windows: its presents never reach Vulkan)
        const auto done = [&] { return w.f ? w.f->GetCompletedValue() : w.f11->GetCompletedValue(); };
        if (ev && done() < w.v &&
            SUCCEEDED(w.f ? w.f->SetEventOnCompletion(w.v, ev) : w.f11->SetEventOnCompletion(w.v, ev))) WaitForSingleObject(ev, 2000);
        const bool reached = done() >= w.v;
        if (w.f) w.f->Release(); else w.f11->Release();
        if (!reached) continue;   // (not reached in 2 s: not a frame's cost)
        const double c = now_ms();
        const double b = c - std::max(prev, w.a);
        hq.push_back(prev > 0.0 && w.q > 0.0 ? prev - w.q : -1.0); while (hq.size() > 16) hq.pop_front();   // (its wait behind the frame before)
        prev = c;
        // a stall (a network build, a hitch: > 100 ms and > 4 x the window's median) is not the GPU's frame cost; the heavy
        // frames of the reuse cycle are
        double med = 0.0;
        if (h.size() >= 8) { std::vector<double> x(h.begin(), h.end()); std::nth_element(x.begin(), x.begin() + long(x.size() / 2), x.end()); med = x[x.size() / 2]; }
        if (b > 0.0 && !(b > 100.0 && (med <= 0.0 || b > 4.0 * med))) {
            h.push_back(b); while (h.size() > 16) h.pop_front();
            late_gf = hl.add(c - w.s);
        }
        gf_seen = c;
        if (h.size() >= 16) {
            double A = 0.0; for (double v : h) A += v; A /= double(h.size());
            const double Tt = A * 1.015 + 0.03;
            std::lock_guard<std::mutex> g(m);
            T = T <= 0.0 || Tt > T ? Tt : T + std::max(-0.01 * T, Tt - T);   // (a rise at once: the frames never start faster than the GPU ends them)
            t_calm = std::abs(Tt - T) <= 0.03 * T ? std::min(t_calm.load() + 1, 1 << 20) : 0;
            double wmin = 1e300; for (double v : hq) wmin = std::min(wmin, v);
            q_drain = hq.size() >= 16 && wmin > 1.0 ? wmin / 8.0 : 0.0; q_drain_at = now_ms();
        }
    }
}
// A native D3D11 game (Windows): our fence signalled on its immediate context after its Present - the frame done on the GPU
void game_fence_thread();
void start_fence_thread() { static std::once_flag once; std::call_once(once, [] { std::thread(game_fence_thread).detach(); }); }
std::atomic<int> untimed{0};   // 1: the game's frames cannot be timed (a D3D11 device without D3D11.4 fences)
struct GameFence11 { ID3D11Device* d{}; ID3D11Fence* f{}; uint64_t v = 0; };
GameFence11 gfence11;   // (under m)
void game_fence_thread();
void game_signal11(IDXGISwapChain* sc) {
    ID3D11Device* d = nullptr;
    if (FAILED(sc->GetDevice(IID_PPV_ARGS(&d)))) return;
    ID3D11DeviceContext* ctx = nullptr;
    d->GetImmediateContext(&ctx);
    ID3D11DeviceContext4* c4 = nullptr;
    if (ctx) ctx->QueryInterface(IID_PPV_ARGS(&c4));
    start_fence_thread();   // (one thread for every game fence: D3D12 and D3D11 alike)
    {
        std::lock_guard<std::mutex> g(m);
        if (gfence11.d != d) {   // (a new device: a new fence; waits still out hold their own reference)
            if (gfence11.f) gfence11.f->Release();
            gfence11 = GameFence11{};
            ID3D11Device5* d5 = nullptr;
            ID3D11Fence* f = nullptr;
            if (SUCCEEDED(d->QueryInterface(IID_PPV_ARGS(&d5))) && SUCCEEDED(d5->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&f)))) {
                gfence11.d = d; gfence11.f = f;
                log("[nr] Anti-Latency: the game's frames timed on its D3D11 device %p", static_cast<void*>(d));
            } else {
                static bool said = false;
                untimed = 1;
                if (!said) { said = true; log("[nr] Anti-Latency: this D3D11 device has no fences (D3D11.4): the game's frames are not timed"); }
            }
            if (d5) d5->Release();
        }
        if (c4 && gfence11.f && SUCCEEDED(c4->Signal(gfence11.f, ++gfence11.v))) {
            gfence11.f->AddRef();
            GfWait w{nullptr, gfence11.v, s_cur, s_cur};
            w.f11 = gfence11.f;
            w.q = now_ms();   // (D3D11: the immediate context's work has no first submit to see - its present returned)
            gf_waits.push_back(w); gf_cv.notify_all();
        }
    }
    if (c4) c4->Release();
    if (ctx) ctx->Release();
    d->Release();
}
void game_signal(IDXGISwapChain* sc) {   // (after the game's original Present; frame_end gave s_cur)
    if (!limit_on()) return;
    ID3D12CommandQueue* q = nullptr;
    bool d3d11 = false;   // (a native D3D11 game's swap chain: its device's fence, game_signal11)
    {
        std::lock_guard<std::mutex> g(g_sc_lock);
        const auto it = g_game_swapchains.find(sc);
        if (it == g_game_swapchains.end()) {
            if (!g_game_swapchains11.count(sc)) return;
            d3d11 = true;
        } else { q = it->second; if (q) q->AddRef(); }
    }
    if (d3d11) { game_signal11(sc); return; }
    if (!q && FAILED(sc->GetDevice(IID_PPV_ARGS(&q)))) return;   // (a D3D12 swap chain's device: its queue)
    start_fence_thread();   // (one thread for every game fence: D3D12 and D3D11 alike)
    ID3D12Device* d = nullptr;
    if (FAILED(q->GetDevice(IID_PPV_ARGS(&d)))) { q->Release(); return; }
    std::lock_guard<std::mutex> g(m);
    if (gfence.q != q || gfence.d != d) {   // (a new queue or device - a remade device's queue may sit at the old address: a new fence)
        if (gfence.f) gfence.f->Release();   // (waits still out hold their own reference)
        gfence = GameFence{};
        ID3D12Fence* f = nullptr;
        if (SUCCEEDED(d->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f)))) {
            gfence.q = q; gfence.d = d; gfence.f = f;
            log("[nr] Anti-Latency: the game's frames timed on its D3D12 queue %p", static_cast<void*>(q));
        }
    }
    if (gfence.q == q && gfence.f && SUCCEEDED(q->Signal(gfence.f, ++gfence.v))) {
        gfence.f->AddRef();
        GfWait w{gfence.f, gfence.v, s_cur, first_ecl > 0.0 ? first_ecl : s_cur};
        w.q = first_ecl > 0.0 ? first_ecl : now_ms();
        gf_waits.push_back(w); gf_cv.notify_all();
    }
    d->Release();
    q->Release();
}
// after every ExecuteCommandLists (on_execute): the game thread's first on its swap chain's queue since the frame began
void executed(ID3D12CommandQueue* q) {
    if (!limit_on() || GetCurrentThreadId() != game_tid.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> g(m);
    if (first_ecl == 0.0 && q == gfence.q) first_ecl = now_ms();
}
// the game's frame latency object (nr_frame_latency.hpp): after the limiter, at every game Present
nr::pe::frame_latency::State lat_state;
void latency(IDXGISwapChain* sc) {
    double Tv; { std::lock_guard<std::mutex> g(m); Tv = T; }
    // (the lateness only while the period is settled: a transient's - NR starting, a switch - let the raise grow the queue)
    const double late = t_calm.load() >= 16 ? std::max(late_gf.load(), late_pacer.load()) : 0.0;
    nr::pe::frame_latency::at_present(lat_state, sc, limit_on(), hold_on(), late, Tv);
}
void latency_forget(const void* sc) { nr::pe::frame_latency::forget(lat_state, sc); }
// after the game's Present: the next frame starts no sooner than T after this one's start
void limiter(int from) {
    if (!on()) return;
    const bool vk_owned = g_vk_standalone.load(std::memory_order_acquire) || g_vk_swap_active.load(std::memory_order_acquire);
    if (from == 1 && vk_owned) return;
    if (from == 2 && api.load() == 1 && !vk_owned) return;
    double target = 0.0, step = 0.0, at = 0.0;
    { std::lock_guard<std::mutex> g(m); if (limit_on() && T > 0.0) { target = s_cur + T; step = q_drain; at = q_drain_at; } }
    const double t0 = now_ms();
    if (step > 0.0 && t0 - at < 500.0) target = std::max(target, t0) + step;
    if (target > t0) sleep_until(target);
    const double t1 = now_ms();
    std::lock_guard<std::mutex> g(m);
    lim_ms += t1 - t0; ++lim_n;
    s_cur = t1;
    first_ecl = 0.0;
    // (Windows) a Direct3D game's presents never reach vkQueuePresentKHR: nothing is held there (the hold for Direct3D games
    // needs a swap-chain proxy - not built, user 12-04) - its Anti-Latency state said from here, twice a second
    if (from == 1) {
        static double said_at = 0.0;
        if (t1 - said_at >= 500.0) {
            said_at = t1;
            const bool binds = lim_n && lim_ms / double(lim_n) > 0.05;
            nr::pe::control::latency_facts(limit_on() ? (untimed.load() ? 3u : binds ? 1u : 2u) : 0u, float(T), 0.0f, hold_on() ? 3u : 0u, 0.0f, 0.0f, 1u);
            lim_ms = 0.0; lim_n = 0;
        }
    }
}
}  // namespace pace

// The chain's switches (Anti-Latency, even frame pacing) read again twice a second at the game's Present, when nothing else
// holds the chain's lock (chain_now polls the file)
void pace_chain_refresh() {
    static std::atomic<ULONGLONG> last{0};
    const ULONGLONG now = GetTickCount64();
    if (now - last.load(std::memory_order_relaxed) < 500) return;
    last = now;
    std::unique_lock<std::mutex> g(g_lock, std::try_to_lock);
    if (g.owns_lock()) chain_now();
}
void flush_xe_present(IDXGISwapChain*);
std::atomic<bool> xe_proxies_seen{false};
struct CreatedSwapInfo { uintptr_t key; HWND hwnd; };
thread_local std::vector<CreatedSwapInfo>* t_create_inners = nullptr;
struct CreateInnerScope {
    std::vector<CreatedSwapInfo> own;
    std::vector<CreatedSwapInfo>* prev = t_create_inners;
    CreateInnerScope() { if (!prev) t_create_inners = &own; }
    ~CreateInnerScope() { t_create_inners = prev; }
    std::vector<CreatedSwapInfo>& list() { return prev ? *prev : own; }
};
HWND swapchain_hwnd(IDXGISwapChain* sc) {
    DXGI_SWAP_CHAIN_DESC sd{};
    return (sc && SUCCEEDED(sc->GetDesc(&sd))) ? sd.OutputWindow : nullptr;
}
template <int K>
struct ScDetours {
    template <class Fn>
    static Fn original(DetourKind kind) { return reinterpret_cast<Fn>(g_detour_original[kind][K]); }

    static HRESULT STDMETHODCALLTYPE present(IDXGISwapChain* sc, UINT sync, UINT flags) {
        nr::pe::watchdog::beat();
        const PresentDepth depth(__builtin_return_address(0), sc);
        const bool game = !(flags & DXGI_PRESENT_TEST) && depth.game;
        if (nr::asi::hudcap::xefg_any_pending() && xe_proxies_seen.load(std::memory_order_relaxed) && !(flags & DXGI_PRESENT_TEST)) flush_xe_present(sc);
        if (game) {
            note_game_present(sc, __builtin_return_address(0));
            game_present_before(sc);
        }
        using Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
        const nr::asi::hudcap::PresentCall hand;   // frame generation's hand-overs now: OptiScaler's own
        if (game) { pace_chain_refresh(); pace::frame_end(1); nr::pe::ffx_pacing::update(nr::frame_reuse::ran_lately() && pace::holding()); }
        const HRESULT hr = original<Fn>(kDetourPresent)(sc, sync, flags);
        if (game) { pace::game_signal(sc); pace::limiter(1); pace::latency(sc); }
        return hr;
    }
    static HRESULT STDMETHODCALLTYPE present1(IDXGISwapChain1* sc, UINT sync, UINT flags,
                                              const DXGI_PRESENT_PARAMETERS* params) {
        nr::pe::watchdog::beat();
        const PresentDepth depth(__builtin_return_address(0), sc);
        const bool game = !(flags & DXGI_PRESENT_TEST) && depth.game;
        if (nr::asi::hudcap::xefg_any_pending() && xe_proxies_seen.load(std::memory_order_relaxed) && !(flags & DXGI_PRESENT_TEST)) flush_xe_present(sc);
        if (game) {
            note_game_present(sc, __builtin_return_address(0));
            game_present_before(sc);
        }
        using Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
        const nr::asi::hudcap::PresentCall hand;   // frame generation's hand-overs now: OptiScaler's own
        if (game) { pace_chain_refresh(); pace::frame_end(1); nr::pe::ffx_pacing::update(nr::frame_reuse::ran_lately() && pace::holding()); }
        const HRESULT hr = original<Fn>(kDetourPresent1)(sc, sync, flags, params);
        if (game) { pace::game_signal(sc); pace::limiter(1); pace::latency(sc); }
        return hr;
    }
    static HRESULT STDMETHODCALLTYPE colour(IDXGISwapChain3* sc, DXGI_COLOR_SPACE_TYPE space) {
        using Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain3*, DXGI_COLOR_SPACE_TYPE);
        HRESULT hr;
        {
            const nr::pe::menu::ColourScope colour_scope(sc);
            hr = original<Fn>(kDetourColour)(sc, space);
        }
        if (SUCCEEDED(hr)) nr::pe::menu::set_colour_space(sc, int(space), "wrapper");
        return hr;
    }
    static void finish_create(IUnknown* device, IDXGISwapChain* sc, uint64_t before_create,
                              CreateInnerScope& inner_scope, size_t start_idx) {
        nr::pe::menu::new_swapchain(sc, before_create);
        const uintptr_t my_key = nr::pe::menu::colour_key_of(sc);
        const HWND my_hwnd = swapchain_hwnd(sc);
        if (my_hwnd) {
            auto& inners = inner_scope.list();
            for (size_t i = start_idx; i < inners.size(); ++i)
                if (inners[i].key && inners[i].hwnd == my_hwnd)
                    nr::pe::menu::link_swapchain_key(sc, inners[i].key);
        }
        if (t_creating > 0 || inner_scope.prev) inner_scope.list().push_back({my_key, my_hwnd});
        watch_colour(sc);
        note_queue(device, sc);
        pace::latency_forget(sc);
        if (!t_creating) { note_created(sc); adopt_swapchain(device, sc); }
    }
    static HRESULT STDMETHODCALLTYPE create(IDXGIFactory* f, IUnknown* device, DXGI_SWAP_CHAIN_DESC* desc,
                                            IDXGISwapChain** out) {
        using Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
        const auto before_create = nr::pe::menu::colour_serial();
        CreateInnerScope inner_scope;
        const size_t start_idx = inner_scope.list().size();
        ++t_creating;
        const HRESULT hr = original<Fn>(kDetourCreate)(f, device, desc, out);
        --t_creating;
        if (SUCCEEDED(hr) && out && *out) finish_create(device, *out, before_create, inner_scope, start_idx);
        return hr;
    }
    static HRESULT STDMETHODCALLTYPE create_hwnd(IDXGIFactory2* f, IUnknown* device, HWND hwnd,
                                                 const DXGI_SWAP_CHAIN_DESC1* desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs,
                                                 IDXGIOutput* output, IDXGISwapChain1** out) {
        using Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
                                               const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
        const auto before_create = nr::pe::menu::colour_serial();
        CreateInnerScope inner_scope;
        const size_t start_idx = inner_scope.list().size();
        ++t_creating;
        const HRESULT hr = original<Fn>(kDetourCreateHwnd)(f, device, hwnd, desc, fs, output, out);
        --t_creating;
        if (SUCCEEDED(hr) && out && *out) finish_create(device, *out, before_create, inner_scope, start_idx);
        return hr;
    }
    static HRESULT STDMETHODCALLTYPE create_core(IDXGIFactory2* f, IUnknown* device, IUnknown* window,
                                                 const DXGI_SWAP_CHAIN_DESC1* desc, IDXGIOutput* output,
                                                 IDXGISwapChain1** out) {
        using Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*,
                                               IDXGIOutput*, IDXGISwapChain1**);
        const auto before_create = nr::pe::menu::colour_serial();
        CreateInnerScope inner_scope;
        const size_t start_idx = inner_scope.list().size();
        ++t_creating;
        const HRESULT hr = original<Fn>(kDetourCreateCore)(f, device, window, desc, output, out);
        --t_creating;
        if (SUCCEEDED(hr) && out && *out) finish_create(device, *out, before_create, inner_scope, start_idx);
        return hr;
    }
    static HRESULT STDMETHODCALLTYPE create_comp(IDXGIFactory2* f, IUnknown* device, const DXGI_SWAP_CHAIN_DESC1* desc,
                                                 IDXGIOutput* output, IDXGISwapChain1** out) {
        using Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*, IDXGIOutput*,
                                               IDXGISwapChain1**);
        const auto before_create = nr::pe::menu::colour_serial();
        CreateInnerScope inner_scope;
        const size_t start_idx = inner_scope.list().size();
        ++t_creating;
        const HRESULT hr = original<Fn>(kDetourCreateComp)(f, device, desc, output, out);
        --t_creating;
        if (SUCCEEDED(hr) && out && *out) finish_create(device, *out, before_create, inner_scope, start_idx);
        return hr;
    }
    static void* of(DetourKind kind) {
        switch (kind) {
            case kDetourPresent: return reinterpret_cast<void*>(&present);
            case kDetourPresent1: return reinterpret_cast<void*>(&present1);
            case kDetourColour: return reinterpret_cast<void*>(&colour);
            case kDetourCreate: return reinterpret_cast<void*>(&create);
            case kDetourCreateHwnd: return reinterpret_cast<void*>(&create_hwnd);
            case kDetourCreateCore: return reinterpret_cast<void*>(&create_core);
            case kDetourCreateComp: return reinterpret_cast<void*>(&create_comp);
            default: return nullptr;
        }
    }
};

void* detour_of(DetourKind kind, int k) {
    switch (k) {
        case 0: return ScDetours<0>::of(kind);
        case 1: return ScDetours<1>::of(kind);
        case 2: return ScDetours<2>::of(kind);
        case 3: return ScDetours<3>::of(kind);
        case 4: return ScDetours<4>::of(kind);
        case 5: return ScDetours<5>::of(kind);
        case 6: return ScDetours<6>::of(kind);
        case 7: return ScDetours<7>::of(kind);
        default: return nullptr;
    }
}
static_assert(kDetoursPerKind == 8, "detour_of lists eight instances");

// What `object`'s vtable `slot` calls: the slot's function, or - when hook_slot pointed the slot at one of the detours
// above - that detour's original (the class's own function).
void* slot_function(void* object, int slot) {
    void* const fn = (*reinterpret_cast<void***>(object))[slot];
    for (int kind = 0; kind < kDetourKinds; ++kind)
        for (int k = 0; k < kDetoursPerKind; ++k)
            if (fn == detour_of(DetourKind(kind), k) && g_detour_original[kind][k]) return g_detour_original[kind][k];
    return fn;
}

// The module of `fn` (`name`: its file name in lower case): true for the system's DXGI / Direct3D (or DXVK's /
// vkd3d-proton's in their place) and for code in no module; never OptiScaler, also when it is installed as dxgi.dll.
bool system_function(void* fn, HMODULE* owner, std::wstring* name) {
    *owner = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       static_cast<LPCWSTR>(fn), owner);
    wchar_t path[MAX_PATH] = {};
    if (*owner) GetModuleFileNameW(*owner, path, MAX_PATH);
    *name = path;
    if (const size_t cut = name->find_last_of(L"\\/"); cut != std::wstring::npos) *name = name->substr(cut + 1);
    for (wchar_t& c : *name) c = wchar_t(std::towlower(c));
    if (*owner == g_opti) return false;
    return !*owner || *name == L"dxgi.dll" || *name == L"d3d11.dll" || *name == L"d3d12.dll" || *name == L"d3d12core.dll" ||
           *name == L"d3d10core.dll" || *name == L"d3d10_1.dll" || *name == L"d3d10.dll" || name->rfind(L"dxvk", 0) == 0 ||
           name->rfind(L"vkd3d", 0) == 0;
}

// One vtable entry pointed at `value`. A class's table is read-only data: made writable for the store, then put back.
bool write_slot(void** entry, void* value) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(entry, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) return false;
    const DWORD prot = mbi.Protect & 0xff;
    const bool writable = prot == PAGE_READWRITE || prot == PAGE_WRITECOPY || prot == PAGE_EXECUTE_READWRITE ||
                          prot == PAGE_EXECUTE_WRITECOPY;
    const bool exec = prot == PAGE_EXECUTE || prot == PAGE_EXECUTE_READ;
    DWORD was = 0;
    if (!writable && !VirtualProtect(entry, sizeof(void*), exec ? PAGE_EXECUTE_READWRITE : PAGE_READWRITE, &was))
        return false;
    InterlockedExchangePointer(entry, value);
    if (!writable) VirtualProtect(entry, sizeof(void*), was, &was);
    return true;
}

// `object`'s vtable `slot` hooked with the next free detour of `kind` (each function once). False when it runs
// unhooked. The system's functions are patched in place by MinHook, so every call of one reaches its detour. Any other
// module's (the game's executable, a frame generator, OptiScaler, another wrapper) only through the slot: its code may be
// one body shared with unrelated functions (MSVC's /OPT:ICF folds identical ones), and patched in place every caller of
// that body ran the detour with its arguments taken as the method's - in Black Myth Wukong an audio thread's call through
// a body its FSR 3 proxy's Present1 shared, its pointers cut to the UINTs of Present1 (0xC0000005).
bool hook_slot(void* object, int slot, DetourKind kind) {
    void** const entry = *reinterpret_cast<void***>(object) + slot;
    std::lock_guard<std::mutex> guard(g_sc_lock);
    void* const fn = *entry;
    std::unordered_map<void*, int>& hooked = g_hooked_functions[kind];   // (a body folded into two kinds: one detour each)
    for (int k = 0; k < g_detours_used[kind]; ++k)
        if (fn == detour_of(kind, k)) return true;   // the slot leads to our detour already (another object of the class)
    HMODULE owner = nullptr;
    std::wstring name;
    const bool in_place = system_function(fn, &owner, &name);
    if (kind == kDetourColour && in_place) return nr::pe::menu::watch_system_colour(fn, "swapchain");
    if (const auto it = hooked.find(fn); it != hooked.end()) {
        if (in_place || it->second < 0) return it->second != -1;
        // the same function in another table (another class's, or an object's own copy): this slot to its detour too
        if (write_slot(entry, detour_of(kind, it->second))) return true;
        log("[nr] Present layers: a DXGI function could not be hooked (slot %d, its vtable not writable); they run under "
            "OptiScaler's Present", slot);
        return false;
    }
    if (kind == kDetourPresent || kind == kDetourPresent1) {
        // The system's DXGI's Present (no wrapper between the game and it) is NR Control's to hook (nr_pe_menu.cpp, from
        // its own thread: hooking it here too would race it); its hook calls on_present / on_present11, the same place.
        // Any other module's is hooked here: OptiScaler's wrapper, or the swap chain of a frame generator the game was
        // handed - with OptiScaler's FSR frame generation on, amd_fidelityfx_framegeneration_dx12.dll's, whose Present
        // takes the game's frames and presents them and the generated ones from a thread of its own. Left to the
        // system's Present, the layers ran there on every present, generated ones too, at twice the cost.
        if (in_place) {
            hooked[fn] = -2;
            return true;
        }
        if (owner != g_opti)
            log("[nr] Present layers: the game's swap chain is %s's (frame generation's, or another wrapper's): its "
                "Present (slot %d) hooked", nr::u8::narrow(name).c_str(), slot);
    }
    if (g_detours_used[kind] >= kDetoursPerKind) {
        hooked[fn] = -1;
        log("[nr] Present layers: more than %d DXGI functions of one kind (slot %d); this one runs unhooked",
            kDetoursPerKind, slot);
        return false;
    }
    const int k = g_detours_used[kind];
    if (!in_place) {
        g_detour_original[kind][k] = fn;   // before the slot leads to the detour
        if (!write_slot(entry, detour_of(kind, k))) {
            g_detour_original[kind][k] = nullptr;
            hooked[fn] = -1;
            log("[nr] Present layers: a DXGI function could not be hooked (slot %d, its vtable not writable); they run "
                "under OptiScaler's Present", slot);
            return false;
        }
        ++g_detours_used[kind];
        hooked[fn] = k;
        return true;
    }
    const MH_STATUS created = MH_CreateHook(fn, detour_of(kind, k), &g_detour_original[kind][k]);
    hooked[fn] = -1;
    if (created == MH_ERROR_ALREADY_CREATED) {   // the system's Present, hooked by NR Control: the same place
        hooked[fn] = -2;
        return true;
    }
    if (created != MH_OK) {
        log("[nr] Present layers: a DXGI function could not be hooked (slot %d, %s); they run under OptiScaler's Present",
            slot, MH_StatusToString(created));
        return false;
    }
    ++g_detours_used[kind];   // this instance's original is set (MinHook wrote it) and stays this function's
    if (const MH_STATUS e = MH_EnableHook(fn); e != MH_OK) {
        MH_RemoveHook(fn);
        log("[nr] Present layers: a DXGI function could not be hooked (slot %d, %s); they run under OptiScaler's Present",
            slot, MH_StatusToString(e));
        return false;
    }
    hooked[fn] = k;
    return true;
}

// NR Control, drawn by this module over the game's swap chain (nr_pe_menu.hpp), once: from the game's first swap chain
// (adopt_swapchain: End works while the game is still in its menus, before it calls an upscaler) or its first evaluate.
// Not in DllMain.
void menu_once(ID3D12Device* device) {
    static std::once_flag menu;
    std::call_once(menu, [device] {
        nr::pe::menu::watch_queues(device);
        nr::pe::menu::on_d3d12_present(&on_present);
        nr::pe::menu::on_d3d12_shown(&on_shown);
        nr::pe::menu::on_execute(&on_execute);
        nr::pe::menu::install();
    });
}

// The D3D11 menu, and NR Control's DXGI Present hook calling on_present11 (the Present layers when the game's own call
// was not reached: no OptiScaler wrapper between), once.
void on_present11(IDXGISwapChain* sc, ID3D11Device* device);
void menu_once11() {
    static std::once_flag menu;
    std::call_once(menu, [] {
        nr::pe::menu::on_d3d11_present(&on_present11);
        nr::pe::menu::install();
    });
}
void on_present11(IDXGISwapChain* sc, ID3D11Device* device) {
    if (g_vk_swap_active.load(std::memory_order_acquire)) return;
    nr::pe::watchdog::beat();
    nr::pe::stats::shown_present();
    frame_generation_line();
    note_frame_generation();
    if (GetTickCount64() - g_d11_top_ms.load() < 1000) return;   // served at the game's own call
    {   // a swap chain of the game's (adopt_swapchain), not one OptiScaler or an overlay made; while none was seen
        // being made (a creation path not hooked), every one
        std::lock_guard<std::mutex> guard(g_sc_lock);
        if (!g_game_swapchains11.empty() && !g_game_swapchains11.count(sc)) return;
    }
    if (d11_present_due()) d11_present_layers(sc, device);
}

// The game's D3D12 swap chain `chain` presenting on `queue`: in the table (the queue held, or null when
// `allow_self_queue` and the swap chain answers that very queue at the Present - no reference held then) with its
// other names (GameSwapMeta).
void remember_d3d12_swapchain(IDXGISwapChain* chain, ID3D12CommandQueue* queue, bool allow_self_queue) {
    if (!chain || !queue) return;
    bool self_queue = false;
    if (allow_self_queue) {
        ID3D12CommandQueue* own = swapchain_get_device_checked<ID3D12CommandQueue>(chain);
        self_queue = own && same_com_object(own, queue);
        if (own) own->Release();
    }
    IUnknown* ident = nullptr;
    if (SUCCEEDED(chain->QueryInterface(IID_PPV_ARGS(&ident))) && ident) ident->Release();
    IDXGISwapChain* const base = nr::pe::split::unwrap_d3d12_object(chain);
    ID3D12CommandQueue* drop_q = nullptr;
    {
        std::lock_guard<std::mutex> guard(g_sc_lock);
        forget11(chain);
        ID3D12CommandQueue*& slot = g_game_swapchains[chain];
        drop_q = slot;
        if (!self_queue) queue->AddRef();
        slot = self_queue ? nullptr : queue;
        erase_game_swap_meta_locked(chain);
        if (g_game_swap_meta.size() >= 16) g_game_swap_meta.erase(g_game_swap_meta.begin());
        g_game_swap_meta.push_back(GameSwapMeta{chain, base, ident});
    }
    if (drop_q) drop_q->Release();
}

IUnknown* unwrap_swapchain_one(IUnknown* obj) {
    if (!obj) return nullptr;
    static const GUID kStreamlineUnwrapIID = {
        0xadec44e2, 0x61f0, 0x45c3, {0xad, 0x9f, 0x1b, 0x37, 0x37, 0x92, 0x84, 0xff}};
    static const GUID kSpecialKUnwrapIID = {
        0xe8a33b4a, 0x1405, 0x424c, {0xae, 0x88, 0x0d, 0x3e, 0x9d, 0x46, 0xc9, 0x14}};
    IUnknown* raw = nullptr;
    if (SUCCEEDED(obj->QueryInterface(kStreamlineUnwrapIID, reinterpret_cast<void**>(&raw))) && raw && raw != obj)
        return raw;
    if (raw) { raw->Release(); raw = nullptr; }
    if (SUCCEEDED(obj->QueryInterface(kSpecialKUnwrapIID, reinterpret_cast<void**>(&raw))) && raw && raw != obj)
        return raw;
    if (raw) raw->Release();
    return nullptr;
}
void watch_colour(IDXGISwapChain* sc) {
    if (!sc) return;
    sc->AddRef();
    IDXGISwapChain* held[5]{sc};
    size_t held_n = 1;
    IDXGISwapChain* cur = sc;
    for (int depth = 0; depth < 5 && cur; ++depth) {
        IDXGISwapChain3* sc3 = nullptr;
        if (SUCCEEDED(cur->QueryInterface(IID_PPV_ARGS(&sc3))) && sc3) {
            if (!hook_slot(sc3, 38, kDetourColour))
                log("[nr] SetColorSpace1 could not be tracked on swap chain %p", static_cast<void*>(cur));
            sc3->Release();
        }
        if (held_n >= 5) break;
        IUnknown* raw = unwrap_swapchain_one(cur);
        if (!raw) break;
        IDXGISwapChain* next = nullptr;
        const HRESULT hr = raw->QueryInterface(IID_PPV_ARGS(&next));
        raw->Release();
        if (FAILED(hr) || !next) break;
        bool seen = false;
        for (size_t i = 0; i < held_n && !seen; ++i)
            if (same_com_object(held[i], next)) seen = true;
        if (seen) { next->Release(); break; }
        held[held_n++] = next;
        cur = next;
    }
    while (held_n > 0) held[--held_n]->Release();
}
void adopt_swapchain(IUnknown* device, IDXGISwapChain* sc) {
    ID3D12CommandQueue* queue = nullptr;
    if (!device || !sc) return;
    if (g_vk_standalone.load(std::memory_order_acquire) && g_vk_swap_active.load(std::memory_order_acquire)) return;
    const bool standalone = g_standalone.load(std::memory_order_acquire);
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&queue))) || !queue) {   // a D3D11 (D3D10) game's: its menu now
        ID3D11Device* d11 = nullptr;
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(&d11))) || !d11) { nr::pe::menu::install(); return; }
        // not held when the swap chain answers this very device at the Present (a wrapper's swap chain may not: the
        // game's device is held then, as before)
        ID3D11Device* own11 = swapchain_get_device_checked<ID3D11Device>(sc);
        const bool self11 = own11 && same_com_object(own11, d11);
        if (own11) own11->Release();
        menu_once11();
        ID3D12CommandQueue* drop_q = nullptr;
        ID3D11Device* drop11 = nullptr;
        {
            std::lock_guard<std::mutex> guard(g_sc_lock);
            if (const auto it = g_game_swapchains.find(sc); it != g_game_swapchains.end()) {
                drop_q = it->second;
                g_game_swapchains.erase(it);
                erase_game_swap_meta_locked(sc);
            }
            ID3D11Device*& slot = g_game_swapchains11[sc];
            drop11 = slot;
            slot = self11 ? nullptr : d11;
        }
        if (drop_q) drop_q->Release();
        if (drop11) drop11->Release();
        bool hooked = false;
        if (!standalone) hooked = hook_slot(sc, 8, kDetourPresent);
        IDXGISwapChain1* sc1 = nullptr;
        if (SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&sc1))) && sc1) {
            if (static_cast<IDXGISwapChain*>(sc1) != sc) {   // (Present1 is called on that object: the game's too)
                ID3D11Device* drop1 = nullptr;
                {
                    std::lock_guard<std::mutex> guard(g_sc_lock);
                    ID3D11Device*& slot1 = g_game_swapchains11[sc1];
                    drop1 = slot1;
                    slot1 = self11 ? nullptr : d11;
                    if (slot1) slot1->AddRef();
                }
                if (drop1) drop1->Release();
            }
            if (!standalone) hooked = hook_slot(sc1, 22, kDetourPresent1) && hooked;
            sc1->Release();
        }
        if (self11) d11->Release();
        log("[nr] Present layers: the game's D3D11 swap chain %p found%s", static_cast<void*>(sc),
            standalone ? "; they run at DXGI Present"
            : hooked   ? "; they run at its Present, before OptiScaler's"
                       : ", but its Present is not hooked (above)");
        return;
    }
    struct QueuePin { ID3D12CommandQueue* q; ~QueuePin() { if (q) q->Release(); } } qpin{queue};
    {
        ID3D12Device* d = nullptr;
        if (SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&d))) && d) {
            menu_once(d);
            // HUD FIX's capture: the device's render-target views and pipelines followed from now on
            const std::shared_ptr<const Chain> c = chain_now();
            nr::asi::hudcap::d3d12_device(d, c && (c->hud.mode == 1 || c->hud.mode == 3));
            d->Release();
        }
    }
    void* const queue_ptr = static_cast<void*>(queue);
    // not held when the swap chain answers this very queue at the Present (a frame generator's swap chain may answer
    // a queue of its own: the game's is held then, as before)
    remember_d3d12_swapchain(sc, queue, true);
    {   // whose Present this is: a frame generator's (fg_library_name) or not; the game's newest chain decides
        void* fn = slot_function(sc, 8);   // (the class's own: the slot may lead to our detour)
        HMODULE owner = nullptr;
        wchar_t path[MAX_PATH] = {};
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               static_cast<LPCWSTR>(fn), &owner) && owner)
            GetModuleFileNameW(owner, path, MAX_PATH);
        std::wstring name = path;
        if (const size_t cut = name.find_last_of(L"\\/"); cut != std::wstring::npos) name = name.substr(cut + 1);
        const bool fg = owner && owner != g_opti && fg_library_name(name);
        if (fg != g_fg_proxy_held.exchange(fg))
            log("[nr] Present layers: the game's swap chain %p %s", static_cast<void*>(sc),
                fg ? "is frame generation's own: the layers run at its Present only, not at the presents of the swap chain "
                     "under it"
                   : "is not frame generation's: the layers may also run at the system's Present again");
    }
    bool hooked = false;
    if (!standalone) hooked = hook_slot(sc, 8, kDetourPresent);
    IDXGISwapChain1* sc1 = nullptr;
    if (SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&sc1))) && sc1) {
        if (static_cast<IDXGISwapChain*>(sc1) != sc)   // (Present1 is called on that object: the game's too)
            remember_d3d12_swapchain(sc1, queue, true);
        if (!standalone) hooked = hook_slot(sc1, 22, kDetourPresent1) && hooked;
        sc1->Release();
    }
    if (standalone)
        log("[nr] Present layers: the game's swap chain %p (presenting on queue %p) found via standalone DXGI; they run at "
            "DXGI Present", static_cast<void*>(sc), queue_ptr);
    else if (hooked)
        log("[nr] Present layers: Present hooks installed for the game's swap chain %p (queue %p)",
            static_cast<void*>(sc), queue_ptr);
    else
        log("[nr] Present layers: the game's swap chain %p found, but its Present is not hooked (above)",
            static_cast<void*>(sc));
}

void adopt_factory(void* factory) {
    if (!factory) return;
    auto hook_one = [](IUnknown* obj) {
        if (!obj) return;
        IDXGIFactory* f = nullptr;
        if (SUCCEEDED(obj->QueryInterface(IID_PPV_ARGS(&f))) && f) {
            hook_slot(f, 10, kDetourCreate);
            f->Release();
        }
        IDXGIFactory2* f2 = nullptr;
        if (SUCCEEDED(obj->QueryInterface(IID_PPV_ARGS(&f2))) && f2) {
            hook_slot(f2, 15, kDetourCreateHwnd);
            hook_slot(f2, 16, kDetourCreateCore);
            hook_slot(f2, 24, kDetourCreateComp);
            f2->Release();
        }
    };
    IUnknown* const outer = static_cast<IUnknown*>(factory);
    hook_one(outer);
    IUnknown* const inner = nr::pe::split::unwrap_d3d12_object(outer);
    if (inner && inner != outer) hook_one(inner);
}
using CreateFactoryFn = HRESULT(WINAPI*)(REFIID, void**);
using CreateFactory2Fn = HRESULT(WINAPI*)(UINT, REFIID, void**);
CreateFactoryFn real_create_factory = nullptr, real_create_factory1 = nullptr;
CreateFactory2Fn real_create_factory2 = nullptr;
HRESULT WINAPI hk_create_factory(REFIID riid, void** out) {
    const HRESULT hr = real_create_factory(riid, out);
    if (SUCCEEDED(hr) && out && *out) adopt_factory(*out);
    return hr;
}
HRESULT WINAPI hk_create_factory1(REFIID riid, void** out) {
    const HRESULT hr = real_create_factory1(riid, out);
    if (SUCCEEDED(hr) && out && *out) adopt_factory(*out);
    return hr;
}
HRESULT WINAPI hk_create_factory2(UINT flags, REFIID riid, void** out) {
    const HRESULT hr = real_create_factory2(flags, riid, out);
    if (SUCCEEDED(hr) && out && *out) adopt_factory(*out);
    return hr;
}

// From InitializeASI: the factory creation of the dxgi.dll the game loads (OptiScaler itself when it is dxgi.dll).
void hook_game_dxgi(HMODULE preferred = nullptr) {
    static std::mutex lock;
    static bool hooked_once = false;
    std::lock_guard<std::mutex> guard(lock);
    if (hooked_once) return;
    HMODULE dxgi = preferred ? preferred : GetModuleHandleW(L"dxgi.dll");
    if (!dxgi && g_standalone.load(std::memory_order_acquire) && !g_vk_standalone.load(std::memory_order_acquire))
        dxgi = g_opti;
    if (!dxgi) {
        log("[nr] Present layers: no dxgi.dll loaded with OptiScaler; they run under OptiScaler's Present (after its "
            "frame generation)");
        return;
    }
    const std::pair<const char*, std::pair<void*, void**>> entries[] = {
        {"CreateDXGIFactory", {reinterpret_cast<void*>(&hk_create_factory), reinterpret_cast<void**>(&real_create_factory)}},
        {"CreateDXGIFactory1", {reinterpret_cast<void*>(&hk_create_factory1), reinterpret_cast<void**>(&real_create_factory1)}},
        {"CreateDXGIFactory2", {reinterpret_cast<void*>(&hk_create_factory2), reinterpret_cast<void**>(&real_create_factory2)}}};
    int hooked = 0;
    for (const auto& [name, hk] : entries) {
        void* fn = reinterpret_cast<void*>(GetProcAddress(dxgi, name));
        if (fn && MH_CreateHook(fn, hk.first, hk.second) == MH_OK && MH_EnableHook(fn) == MH_OK) ++hooked;
    }
    if (hooked > 0) hooked_once = true;
    log("[nr] Present layers: %d of 3 DXGI factory entry points hooked in the game's dxgi.dll", hooked);
}

// ---- a game's own frame generation: the swap chain the game presents to is the frame-generation library's proxy ----
// XeSS frame generation (libxess_fg, Intel's xefg_swapchain_d3d12.h) hands the proxy out through
// xefgSwapChainD3D12GetSwapChainPtr, FSR frame generation through ffxCreateContext with a frame-generation swap chain
// description (AMD's ffx_api_framegeneration_dx12.h); the proxy presents the game's frame and the generated ones from a
// thread of its own to the swap chain under it, which the factory hooks above adopted. The proxy is adopted with the
// queue the game gave the library, so the layers run at the game's Present to it: once a game frame, before frame
// generation. Only the game's own calls: OptiScaler calls the same libraries for its own frame generation, whose swap
// chain is OptiScaler's (adopted at its creation).
// The proxy is kept by pointer only, never called here (the game holds it; present_layers works on it inside the game's
// own Present call), and let go of when the library's context is destroyed.
std::unordered_map<void*, ID3D12CommandQueue*> g_fg_queue;   // library context -> the game's queue (AddRef; g_sc_lock)
std::unordered_map<void*, IDXGISwapChain*> g_fg_proxy;       // library context -> its proxy, adopted (g_sc_lock)
std::unordered_map<void*, int> g_fg_proxy_kind;              // library context -> 1 XeSS frame generation, 2 another
void fg_kinds_update() {   // (g_sc_lock held)
    int k = 0;
    for (const auto& [ctx, kind] : g_fg_proxy_kind) if (g_fg_proxy.count(ctx)) k |= kind;
    g_fg_kinds = k;
}

bool game_fg_call(void* caller) {
    return caller && !in_range(g_opti_range, caller) && !in_range(g_self_range, caller) && !in_fg_library(caller);
}
void fg_note_queue(void* context, ID3D12CommandQueue* queue) {
    if (!context || !queue) return;
    queue->AddRef();
    std::lock_guard<std::mutex> guard(g_sc_lock);
    ID3D12CommandQueue*& slot = g_fg_queue[context];
    if (slot) slot->Release();
    slot = queue;
}
void fg_forget(void* context) {
    std::lock_guard<std::mutex> guard(g_sc_lock);
    if (const auto it = g_fg_proxy.find(context); it != g_fg_proxy.end()) {
        if (const auto sc = g_game_swapchains.find(it->second); sc != g_game_swapchains.end()) {
            if (sc->second) sc->second->Release();
            g_game_swapchains.erase(sc);
            erase_game_swap_meta_locked(it->second);
        }
        g_fg_proxy.erase(it);
    }
    g_fg_proxy_kind.erase(context);
    fg_kinds_update();
    g_fg_proxy_active = !g_fg_proxy.empty();
    if (const auto it = g_fg_queue.find(context); it != g_fg_queue.end()) {
        if (it->second) it->second->Release();
        g_fg_queue.erase(it);
    }
}
bool adopt_fg_proxy(void* context, IUnknown* proxy, ID3D12CommandQueue* queue, const char* who) {
    if (!context || !proxy) return false;
    IDXGISwapChain* sc = nullptr;
    if (FAILED(proxy->QueryInterface(IID_PPV_ARGS(&sc))) || !sc) return false;
    sc->Release();   // the game holds it
    bool fresh = false, new_proxy = false;
    {
        std::lock_guard<std::mutex> guard(g_sc_lock);
        if (!queue)
            if (const auto it = g_fg_queue.find(context); it != g_fg_queue.end()) queue = it->second;
        if (!queue) {
            static int told = 0;
            if (told++ < 4) log("[nr] Present layers: %s's swap chain %p came without the game's queue: not followed", who,
                                static_cast<void*>(sc));
            return false;
        }
        IDXGISwapChain*& was = g_fg_proxy[context];
        new_proxy = was != sc;
        if (was && was != sc)
            if (const auto it = g_game_swapchains.find(was); it != g_game_swapchains.end()) {
                if (it->second) it->second->Release();
                g_game_swapchains.erase(it);
                erase_game_swap_meta_locked(was);
            }
        was = sc;
        g_fg_proxy_kind[context] = std::strcmp(who, "XeSS frame generation") == 0 ? 1 : std::strcmp(who, "FSR 3 frame generation") == 0 ? 4 : 2;
        fg_kinds_update();
        forget11(sc);
        ID3D12CommandQueue*& slot = g_game_swapchains[sc];
        fresh = slot != queue;
        queue->AddRef();
        if (slot) slot->Release();
        slot = queue;
    }
    if (new_proxy) pace::latency_forget(sc);   // (a new proxy, maybe at an old one's address)
    if (!fresh) return true;
    ID3D12Device* d = nullptr;
    if (SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&d))) && d) {
        menu_once(d);
        d->Release();
    }
    watch_colour(sc);
    bool hooked = hook_slot(sc, 8, kDetourPresent);
    IDXGISwapChain1* sc1 = nullptr;
    if (SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&sc1))) && sc1) {
        hooked = hook_slot(sc1, 22, kDetourPresent1) && hooked;
        sc1->Release();
    }
    log("[nr] Present layers: the game's own frame generation (%s) presents through swap chain %p (queue %p)%s", who,
        static_cast<void*>(sc), static_cast<void*>(queue),
        hooked ? "; the layers run at its Present, once a game frame, before frame generation"
               : ", but its Present is not hooked (above): not followed");
    if (!hooked) {   // left as before: the swap chain under it serves the layers
        ID3D12CommandQueue* drop = nullptr;
        {
            std::lock_guard<std::mutex> guard(g_sc_lock);
            if (const auto it = g_game_swapchains.find(sc); it != g_game_swapchains.end()) {
                drop = it->second;
                g_game_swapchains.erase(it);
                erase_game_swap_meta_locked(sc);
            }
            g_fg_proxy.erase(context);
            g_fg_proxy_kind.erase(context);
            fg_kinds_update();
            g_fg_proxy_active = !g_fg_proxy.empty();
        }
        if (drop) drop->Release();
        return false;
    }
    g_fg_proxy_active = true;
    return true;
}

using PFN_XefgInit = int32_t (*)(void*, ID3D12CommandQueue*, const void*);
using PFN_XefgInitDesc = int32_t (*)(void*, HWND, const void*, const void*, ID3D12CommandQueue*, void*, const void*);
using PFN_XefgGetPtr = int32_t (*)(void*, REFIID, void**);
using PFN_XefgDestroy = int32_t (*)(void*);
using PFN_FfxCreate = uint32_t (*)(void**, struct FfxHeader*, const void*);
using PFN_FfxDestroy = uint32_t (*)(void**, const void*);
// FSR 3.0 / 3.1.0 outside the FidelityFX API (ffx_frameinterpolation_dx12.h, AMD, MIT): FfxSwapchain& = IDXGISwapChain4*&,
// FfxErrorCode 0 = FFX_OK
using PFN_Fsr3Replace = int32_t (*)(ID3D12CommandQueue*, IDXGISwapChain4**);
using PFN_Fsr3Create = int32_t (*)(DXGI_SWAP_CHAIN_DESC*, ID3D12CommandQueue*, IDXGIFactory*, IDXGISwapChain4**);
using PFN_Fsr3CreateHwnd = int32_t (*)(HWND, DXGI_SWAP_CHAIN_DESC1*, DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, ID3D12CommandQueue*,
                                       IDXGIFactory*, IDXGISwapChain4**);
// Every loaded copy of these libraries gets detours of its own (a slot): a game that loads one by name after OptiScaler
// loaded its copy from its own folder is handed OptiScaler's (the loader matches loaded modules by name), so the copy
// does not tell the game's calls from OptiScaler's - the caller does (game_fg_call).
constexpr int kFgSlots = 8;
struct FgSlot {
    PFN_XefgInit xefg_init; PFN_XefgInitDesc xefg_init_desc; PFN_XefgGetPtr xefg_get_ptr; PFN_XefgDestroy xefg_destroy;
    PFN_FfxCreate ffx_create; PFN_FfxDestroy ffx_destroy;
    PFN_FfxCreate ffx_create_own; PFN_FfxDestroy ffx_destroy_own;   // OptiScaler's own calls past its hook of the exports
    void* ffx_configure_own;   // its way past its hook of ffxConfigure (null: not hooked that way)
    HMODULE module;   // the library (its ffxConfigure: nr_ffx_pacing.hpp)
    PFN_Fsr3Replace fsr3_replace; PFN_Fsr3Create fsr3_create; PFN_Fsr3CreateHwnd fsr3_create_hwnd;
};
FgSlot g_fg_slot[kFgSlots];
// The swap chains made through the factory while a followed creation call of the game's runs (t_fg_inners): the real
// ones under frame generation's proxy. A call inside a followed one (FSR 3.0's Replace making its swap chain through
// Create, a loader calling the frame-generation DLL) adds to the outer's list.
struct Fsr3Call {
    std::vector<IDXGISwapChain*> own;
    const bool nested = t_fg_inners != nullptr;
    std::vector<IDXGISwapChain*>& inners = nested ? *t_fg_inners : own;
    Fsr3Call() { t_fg_inners = &inners; }
    ~Fsr3Call() { if (!nested) t_fg_inners = nullptr; }
};
// Frame generation's inner swap chains (not its proxy): their Presents never run the layers, NR Control's fallback
// included.
void fg_inners_add(const std::vector<IDXGISwapChain*>& inners, const void* proxy) {
    std::lock_guard<std::mutex> guard(g_sc_lock);
    for (IDXGISwapChain* sc : inners)
        if (sc && static_cast<const void*>(sc) != proxy) g_fg_inner.insert(sc);
    g_fg_inner_any = !g_fg_inner.empty();
}
// Observe the provider's own proxy separately from the game's top-level
// chain. An until-Present tag received inside the game's Present can still
// be copied on this proxy's queue before the library starts its Present.
struct XeProxy {
    ID3D12CommandQueue* queue = nullptr;
    IDXGISwapChain* sc = nullptr;
    IDXGISwapChain1* sc1 = nullptr;
    uintptr_t app_colour_key = 0;
    uintptr_t proxy_colour_key = 0;
    uint64_t before_create = 0;
    bool proxy_reset_done = false;
};
std::unordered_map<void*,XeProxy> xe_proxies;
void xe_queue(void* context,ID3D12CommandQueue* queue) {
    if(!context || !queue)return;
    std::lock_guard<std::mutex> guard(g_sc_lock);
    auto& p=xe_proxies[context];
    if(p.queue==queue)return;
    queue->AddRef();if(p.queue)p.queue->Release();p.queue=queue;
}
void xe_reset_init(void* context, uintptr_t app_key, uint64_t before_create) {
    if (!context) return;
    uintptr_t forget_key = 0;
    {
        std::lock_guard<std::mutex> guard(g_sc_lock);
        auto& p = xe_proxies[context];
        if (p.proxy_colour_key && p.proxy_colour_key != p.app_colour_key && p.proxy_colour_key != app_key)
            forget_key = p.proxy_colour_key;
        p.app_colour_key = app_key;
        p.before_create = before_create;
        p.proxy_colour_key = 0;
        p.proxy_reset_done = false;
    }
    if (forget_key) nr::pe::menu::forget_swapchain_key(forget_key);
}
void xe_proxy(void* context,IUnknown* object) {
    IDXGISwapChain* sc=nullptr;
    if(!object || FAILED(object->QueryInterface(IID_PPV_ARGS(&sc))))return;
    IDXGISwapChain1* sc1=nullptr;sc->QueryInterface(IID_PPV_ARGS(&sc1));
    uintptr_t app_key = 0, prev_proxy = 0;
    uint64_t before_create = 0;
    bool reset_done = false;
    {
        std::lock_guard<std::mutex> guard(g_sc_lock);
        if (auto it = xe_proxies.find(context); it != xe_proxies.end()) {
            app_key = it->second.app_colour_key;
            prev_proxy = it->second.proxy_colour_key;
            before_create = it->second.before_create;
            reset_done = it->second.proxy_reset_done;
        }
    }
    const uintptr_t proxy_key = nr::pe::menu::colour_key_of(sc);
    if (!reset_done || proxy_key != prev_proxy) {
        if (prev_proxy && prev_proxy != app_key && prev_proxy != proxy_key)
            nr::pe::menu::forget_swapchain_key(prev_proxy);
        if (proxy_key && proxy_key != app_key)
            nr::pe::menu::new_swapchain(sc, before_create);
        if (app_key && proxy_key && proxy_key != app_key)
            nr::pe::menu::link_swapchain_key(sc, app_key);
        std::lock_guard<std::mutex> guard(g_sc_lock);
        if (auto it = xe_proxies.find(context); it != xe_proxies.end()) {
            it->second.proxy_colour_key = proxy_key;
            it->second.proxy_reset_done = true;
        }
    }
    watch_colour(sc);
    bool hooked=hook_slot(sc,8,kDetourPresent);
    if(sc1)hooked=hook_slot(sc1,22,kDetourPresent1) && hooked;
    {
        std::lock_guard<std::mutex> guard(g_sc_lock);
        auto it=xe_proxies.find(context);
        hooked=hooked && it!=xe_proxies.end() && it->second.queue;
        if(hooked){it->second.sc=sc;it->second.sc1=sc1;xe_proxies_seen.store(true,std::memory_order_relaxed);}
    }
    nr::asi::hudcap::xefg_proxy_observed(context,hooked);
    if(sc1)sc1->Release();sc->Release();
}
template <int S>
int32_t hk_xefg_init(void* context, ID3D12CommandQueue* queue, const void* params) {
    xe_queue(context,queue);
    const uint64_t before_create = nr::pe::menu::colour_serial();
    // xefg_swapchain_d3d12_init_params_t starts with pApplicationSwapChain: the game's swap chain goes under the proxy
    IDXGISwapChain* app = params ? *static_cast<IDXGISwapChain* const*>(params) : nullptr;
    const uintptr_t app_key = app ? nr::pe::menu::colour_key_of(app) : 0;
    if (!game_fg_call(__builtin_return_address(0))) {
        const int32_t rc = g_fg_slot[S].xefg_init(context, queue, params);
        if (rc == 0) xe_reset_init(context, app_key, before_create);
        return rc;
    }
    fg_note_queue(context, queue);
    const int32_t rc = g_fg_slot[S].xefg_init(context, queue, params);
    if (rc == 0) {
        xe_reset_init(context, app_key, before_create);
        if (app) fg_inners_add({app}, nullptr);
    }
    return rc;
}
template <int S>
int32_t hk_xefg_init_desc(void* context, HWND hwnd, const void* desc, const void* fs, ID3D12CommandQueue* queue, void* factory,
                          const void* params) {
    xe_queue(context,queue);
    const uint64_t before_create = nr::pe::menu::colour_serial();
    auto find_inner_key = [&](const std::vector<CreatedSwapInfo>& inners, size_t start_idx) -> uintptr_t {
        if (!hwnd) return 0;
        for (size_t i = inners.size(); i > start_idx; --i)
            if (inners[i - 1].key && inners[i - 1].hwnd == hwnd) return inners[i - 1].key;
        return 0;
    };
    if (!game_fg_call(__builtin_return_address(0))) {
        CreateInnerScope inner_scope;
        const size_t start_idx = inner_scope.list().size();
        const int32_t rc = g_fg_slot[S].xefg_init_desc(context, hwnd, desc, fs, queue, factory, params);
        if (rc == 0) xe_reset_init(context, find_inner_key(inner_scope.list(), start_idx), before_create);
        return rc;
    }
    fg_note_queue(context, queue);
    Fsr3Call call;
    CreateInnerScope inner_scope;
    const size_t start_idx = inner_scope.list().size();
    const int32_t rc = g_fg_slot[S].xefg_init_desc(context, hwnd, desc, fs, queue, factory, params);
    if (rc == 0) {
        xe_reset_init(context, find_inner_key(inner_scope.list(), start_idx), before_create);
        if (!call.nested) fg_inners_add(call.inners, nullptr);
    }
    return rc;
}
template <int S>
int32_t hk_xefg_get_ptr(void* context, REFIID riid, void** out) {
    const int32_t rc = g_fg_slot[S].xefg_get_ptr(context, riid, out);
    if(rc==0 && out && *out) {
        xe_proxy(context,static_cast<IUnknown*>(*out));
        if(game_fg_call(__builtin_return_address(0))) adopt_fg_proxy(context,static_cast<IUnknown*>(*out),nullptr,"XeSS frame generation");
    }
    return rc;
}
template <int S>
int32_t hk_xefg_destroy(void* context) {
    if (game_fg_call(__builtin_return_address(0))) fg_forget(context);
    uintptr_t forget_key = 0;
    {
        std::lock_guard<std::mutex> guard(g_sc_lock);
        auto it=xe_proxies.find(context);
        if(it!=xe_proxies.end()){
            if (it->second.proxy_colour_key && it->second.proxy_colour_key != it->second.app_colour_key)
                forget_key = it->second.proxy_colour_key;
            if(it->second.queue)it->second.queue->Release();
            xe_proxies.erase(it);
        }
        xe_proxies_seen.store(!xe_proxies.empty(),std::memory_order_relaxed);
    }
    if (forget_key) nr::pe::menu::forget_swapchain_key(forget_key);
    nr::asi::hudcap::xefg_delay_forget(context);   // (anyone's: OptiScaler's own frame generation's inputs are followed too)
    return g_fg_slot[S].xefg_destroy(context);
}

struct FfxHeader { uint64_t type; FfxHeader* next; };
struct FfxSwapChainWrap { FfxHeader header; IDXGISwapChain4** swapchain; ID3D12CommandQueue* queue; };
struct FfxSwapChainNew { FfxHeader header; IDXGISwapChain4** swapchain; void* desc; void* factory; ID3D12CommandQueue* queue; };
struct FfxSwapChainHwnd { FfxHeader header; IDXGISwapChain4** swapchain; HWND hwnd; void* desc; void* fs; void* factory;
                          ID3D12CommandQueue* queue; };
struct FfxProxyKey { uintptr_t proxy = 0; uintptr_t wrapped = 0; };
std::unordered_map<void*, FfxProxyKey> g_ffx_proxy_keys;   // g_sc_lock
void ffx_forget_proxy(void* context) {
    if (!context) return;
    FfxProxyKey old{};
    {
        std::lock_guard<std::mutex> guard(g_sc_lock);
        if (auto it = g_ffx_proxy_keys.find(context); it != g_ffx_proxy_keys.end()) {
            old = it->second;
            g_ffx_proxy_keys.erase(it);
        }
    }
    if (old.proxy && old.proxy != old.wrapped) nr::pe::menu::forget_swapchain_key(old.proxy);
}
uintptr_t ffx_wrapped_key(FfxHeader* desc) {
    for (FfxHeader* h = desc; h; h = h->next)
        if (h->type == 0x30001u && reinterpret_cast<FfxSwapChainWrap*>(h)->swapchain &&
            *reinterpret_cast<FfxSwapChainWrap*>(h)->swapchain)
            return nr::pe::menu::colour_key_of(*reinterpret_cast<FfxSwapChainWrap*>(h)->swapchain);
    return 0;
}
void ffx_link_and_watch(void** context, FfxHeader* desc, uint64_t before_create, uintptr_t wrapped_key,
                        const std::vector<CreatedSwapInfo>& inners, size_t start_idx) {
    for (FfxHeader* h = desc; h; h = h->next) {
        IDXGISwapChain4** out = nullptr;
        HWND hwnd = nullptr;
        if (h->type == 0x30001u) out = reinterpret_cast<FfxSwapChainWrap*>(h)->swapchain;
        else if (h->type == 0x30005u) out = reinterpret_cast<FfxSwapChainNew*>(h)->swapchain;
        else if (h->type == 0x30006u) {
            out = reinterpret_cast<FfxSwapChainHwnd*>(h)->swapchain;
            hwnd = reinterpret_cast<FfxSwapChainHwnd*>(h)->hwnd;
        } else {
            continue;
        }
        if (!out || !*out) break;
        const uintptr_t proxy_key = nr::pe::menu::colour_key_of(*out);
        uintptr_t peer_key = 0;
        if (h->type == 0x30001u) {
            peer_key = wrapped_key;
        } else {
            const HWND out_hwnd = hwnd ? hwnd : swapchain_hwnd(*out);
            if (out_hwnd)
                for (size_t i = inners.size(); i > start_idx; --i)
                    if (inners[i - 1].key && inners[i - 1].hwnd == out_hwnd) { peer_key = inners[i - 1].key; break; }
        }
        if (context && *context && proxy_key) {
            FfxProxyKey old{};
            {
                std::lock_guard<std::mutex> guard(g_sc_lock);
                FfxProxyKey& slot = g_ffx_proxy_keys[*context];
                old = slot;
                slot = {proxy_key, h->type == 0x30001u ? wrapped_key : 0};
            }
            if (old.proxy && old.proxy != old.wrapped && old.proxy != proxy_key && old.proxy != peer_key)
                nr::pe::menu::forget_swapchain_key(old.proxy);
        }
        if (proxy_key && proxy_key != peer_key) nr::pe::menu::new_swapchain(*out, before_create);
        if (peer_key && proxy_key && proxy_key != peer_key) nr::pe::menu::link_swapchain_key(*out, peer_key);
        watch_colour(*out);
        break;
    }
}
// A frame generation swap chain context made (anyone's: OptiScaler's own FSR frame generation too) - its frame pacing while
// frame reuse runs (nr_ffx_pacing.hpp)
bool ffx_swapchain_desc(const FfxHeader* desc) {
    for (const FfxHeader* h = desc; h; h = h->next) if (nr::pe::ffx_pacing::swapchain_desc(h->type)) return true;
    return false;
}
template <int S>
void ffx_pacing_note(void** context, FfxHeader* desc, bool own = false) {
    if (!context || !*context || !g_fg_slot[S].module) return;
    for (FfxHeader* h = desc; h; h = h->next)
        if (nr::pe::ffx_pacing::swapchain_desc(h->type)) {
            void* const configure = own && g_fg_slot[S].ffx_configure_own ? g_fg_slot[S].ffx_configure_own
                                  : reinterpret_cast<void*>(GetProcAddress(g_fg_slot[S].module, "ffxConfigure"));
            nr::pe::ffx_pacing::note_swapchain(*context, reinterpret_cast<nr::pe::ffx_pacing::Configure>(configure));
            return;
        }
}
template <int S>
uint32_t hk_ffx_create(void** context, FfxHeader* desc, const void* alloc) {
    const bool is_sc = ffx_swapchain_desc(desc);
    if (is_sc) nr::asi::hudcap::fg_hook_libraries_now();
    const uint64_t before_create = is_sc ? nr::pe::menu::colour_serial() : 0;
    const uintptr_t wrapped_key = is_sc ? ffx_wrapped_key(desc) : 0;
    if (!game_fg_call(__builtin_return_address(0))) {
        CreateInnerScope inner_scope;
        const size_t start_idx = inner_scope.list().size();
        const uint32_t rc = g_fg_slot[S].ffx_create(context, desc, alloc);
        if (rc == 0 && is_sc) {
            ffx_pacing_note<S>(context, desc);
            ffx_link_and_watch(context, desc, before_create, wrapped_key, inner_scope.list(), start_idx);
        }
        return rc;
    }
    IDXGISwapChain* wrapped = nullptr;   // WRAP: the game's swap chain goes under the proxy
    if (is_sc)
        for (FfxHeader* h = desc; h; h = h->next)
            if (h->type == 0x30001u && reinterpret_cast<FfxSwapChainWrap*>(h)->swapchain)
                wrapped = *reinterpret_cast<FfxSwapChainWrap*>(h)->swapchain;
    Fsr3Call call;
    CreateInnerScope inner_scope;
    const size_t start_idx = inner_scope.list().size();
    const uint32_t rc = g_fg_slot[S].ffx_create(context, desc, alloc);
    if (rc != 0 || !context || !*context) return rc;
    ffx_pacing_note<S>(context, desc);
    if (is_sc) ffx_link_and_watch(context, desc, before_create, wrapped_key, inner_scope.list(), start_idx);
    for (FfxHeader* h = desc; h; h = h->next) {
        IDXGISwapChain4** out = nullptr;
        ID3D12CommandQueue* queue = nullptr;
        if (h->type == 0x30001u) {   // FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WRAP_DX12
            out = reinterpret_cast<FfxSwapChainWrap*>(h)->swapchain;
            queue = reinterpret_cast<FfxSwapChainWrap*>(h)->queue;
        } else if (h->type == 0x30005u) {   // ..._NEW_DX12
            out = reinterpret_cast<FfxSwapChainNew*>(h)->swapchain;
            queue = reinterpret_cast<FfxSwapChainNew*>(h)->queue;
        } else if (h->type == 0x30006u) {   // ..._FOR_HWND_DX12
            out = reinterpret_cast<FfxSwapChainHwnd*>(h)->swapchain;
            queue = reinterpret_cast<FfxSwapChainHwnd*>(h)->queue;
        } else {
            continue;
        }
        if (out && *out && queue && adopt_fg_proxy(*context, *out, queue, "FSR frame generation") && !call.nested) {
            if (wrapped) call.inners.push_back(wrapped);
            fg_inners_add(call.inners, *out);
        }
        break;
    }
    return rc;
}
template <int S>
uint32_t hk_ffx_destroy(void** context, const void* alloc) {
    if (context && *context) {
        if (game_fg_call(__builtin_return_address(0))) fg_forget(*context);
        ffx_forget_proxy(*context);
        nr::pe::ffx_pacing::forget(*context);   // (anyone's, before the library's: no call of ours on it after)
        nr::asi::hudcap::ffx_delay_forget(*context);   // (anyone's: OptiScaler's own frame generation's inputs are followed too)
    }
    return g_fg_slot[S].ffx_destroy(context, alloc);
}
// OptiScaler's own calls past its hook of the exports (its frame generation's swap chain and contexts)
template <int S>
uint32_t hk_ffx_create_own(void** context, FfxHeader* desc, const void* alloc) {
    const bool is_sc = ffx_swapchain_desc(desc);
    if (is_sc) nr::asi::hudcap::fg_hook_libraries_now();
    const uint64_t before_create = is_sc ? nr::pe::menu::colour_serial() : 0;
    const uintptr_t wrapped_key = is_sc ? ffx_wrapped_key(desc) : 0;
    CreateInnerScope inner_scope;
    const size_t start_idx = inner_scope.list().size();
    const uint32_t rc = g_fg_slot[S].ffx_create_own(context, desc, alloc);
    if (rc == 0 && is_sc) {
        ffx_pacing_note<S>(context, desc, true);
        ffx_link_and_watch(context, desc, before_create, wrapped_key, inner_scope.list(), start_idx);
    }
    return rc;
}
template <int S>
uint32_t hk_ffx_destroy_own(void** context, const void* alloc) {
    if (context && *context) {
        ffx_forget_proxy(*context);
        nr::pe::ffx_pacing::forget(*context);
        nr::asi::hudcap::ffx_delay_forget(*context);
    }
    return g_fg_slot[S].ffx_destroy_own(context, alloc);
}
// FSR 3.0's frame-generation swap chain, made by the game's call: the swap chains its factory calls made are inner ones
// (their Presents frame generation's, also from a presenting thread inside the game's executable), the proxy the game's.
// Only one at a time (the last made; a game has one). OptiScaler's own frame generation answering these calls (its
// fsrfg30 input) hands out its own swap chain, already followed: left alone.
void fsr3_adopt(Fsr3Call& call, int32_t rc, IDXGISwapChain4** out, ID3D12CommandQueue* queue,
                uint64_t before_create, uintptr_t old_key, const std::vector<CreatedSwapInfo>& inners, size_t start_idx) {
    if (call.nested || rc != 0 || !out || !*out || !queue) return;
    const uintptr_t proxy_key = nr::pe::menu::colour_key_of(*out);
    uintptr_t inner_key = 0;
    if (const HWND out_hwnd = swapchain_hwnd(*out)) {
        for (size_t i = inners.size(); i > start_idx; --i)
            if (inners[i - 1].key && inners[i - 1].hwnd == out_hwnd) { inner_key = inners[i - 1].key; break; }
    }
    const uintptr_t peer_key = inner_key ? inner_key : old_key;
    static uintptr_t fsr3_proxy_key = 0, fsr3_wrapped_key = 0;   // g_sc_lock
    uintptr_t forget_key = 0;
    {
        std::lock_guard<std::mutex> guard(g_sc_lock);
        if (fsr3_proxy_key && fsr3_proxy_key != fsr3_wrapped_key &&
            fsr3_proxy_key != proxy_key && fsr3_proxy_key != peer_key)
            forget_key = fsr3_proxy_key;
        fsr3_proxy_key = proxy_key;
        fsr3_wrapped_key = inner_key ? 0 : old_key;
    }
    if (forget_key) nr::pe::menu::forget_swapchain_key(forget_key);
    if (proxy_key && proxy_key != peer_key) nr::pe::menu::new_swapchain(*out, before_create);
    if (peer_key && proxy_key && proxy_key != peer_key) nr::pe::menu::link_swapchain_key(*out, peer_key);
    void* present = slot_function(*out, 8);
    if (in_range(g_opti_range, present)) return;
    static int key;   // one FSR 3.0 swap chain at a time
    if (!adopt_fg_proxy(&key, *out, queue, "FSR 3 frame generation")) return;
    std::lock_guard<std::mutex> guard(g_sc_lock);
    g_fg_inner.clear();
    for (IDXGISwapChain* sc : call.inners)
        if (sc != static_cast<IDXGISwapChain*>(static_cast<void*>(*out))) g_fg_inner.insert(sc);
    g_fg_inner_any = !g_fg_inner.empty();
    static int told = 0;
    if (told++ < 8) log("[nr] Present layers: FSR 3 frame generation presents to %zu swap chain(s) under its proxy; their "
                        "Presents are frame generation's", g_fg_inner.size());
}
template <int S>
int32_t hk_fsr3_replace(ID3D12CommandQueue* queue, IDXGISwapChain4** swapchain) {
    if (!game_fg_call(__builtin_return_address(0))) return g_fg_slot[S].fsr3_replace(queue, swapchain);
    const uint64_t before_create = nr::pe::menu::colour_serial();
    const uintptr_t old_key = (swapchain && *swapchain) ? nr::pe::menu::colour_key_of(*swapchain) : 0;
    Fsr3Call call;
    CreateInnerScope inner_scope;
    const size_t start_idx = inner_scope.list().size();
    const int32_t rc = g_fg_slot[S].fsr3_replace(queue, swapchain);
    fsr3_adopt(call, rc, swapchain, queue, before_create, old_key, inner_scope.list(), start_idx);
    return rc;
}
template <int S>
int32_t hk_fsr3_create(DXGI_SWAP_CHAIN_DESC* desc, ID3D12CommandQueue* queue, IDXGIFactory* factory, IDXGISwapChain4** out) {
    if (!game_fg_call(__builtin_return_address(0))) return g_fg_slot[S].fsr3_create(desc, queue, factory, out);
    const uint64_t before_create = nr::pe::menu::colour_serial();
    Fsr3Call call;
    CreateInnerScope inner_scope;
    const size_t start_idx = inner_scope.list().size();
    const int32_t rc = g_fg_slot[S].fsr3_create(desc, queue, factory, out);
    fsr3_adopt(call, rc, out, queue, before_create, 0, inner_scope.list(), start_idx);
    return rc;
}
template <int S>
int32_t hk_fsr3_create_hwnd(HWND hwnd, DXGI_SWAP_CHAIN_DESC1* desc, DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs, ID3D12CommandQueue* queue,
                            IDXGIFactory* factory, IDXGISwapChain4** out) {
    if (!game_fg_call(__builtin_return_address(0))) return g_fg_slot[S].fsr3_create_hwnd(hwnd, desc, fs, queue, factory, out);
    const uint64_t before_create = nr::pe::menu::colour_serial();
    Fsr3Call call;
    CreateInnerScope inner_scope;
    const size_t start_idx = inner_scope.list().size();
    const int32_t rc = g_fg_slot[S].fsr3_create_hwnd(hwnd, desc, fs, queue, factory, out);
    fsr3_adopt(call, rc, out, queue, before_create, 0, inner_scope.list(), start_idx);
    return rc;
}
template <int S>
void* fg_detour(int which) {
    switch (which) {
        case 0: return reinterpret_cast<void*>(&hk_xefg_init<S>);
        case 1: return reinterpret_cast<void*>(&hk_xefg_init_desc<S>);
        case 2: return reinterpret_cast<void*>(&hk_xefg_get_ptr<S>);
        case 3: return reinterpret_cast<void*>(&hk_xefg_destroy<S>);
        case 4: return reinterpret_cast<void*>(&hk_ffx_create<S>);
        case 5: return reinterpret_cast<void*>(&hk_ffx_destroy<S>);
        case 6: return reinterpret_cast<void*>(&hk_fsr3_replace<S>);
        case 7: return reinterpret_cast<void*>(&hk_fsr3_create<S>);
        case 8: return reinterpret_cast<void*>(&hk_fsr3_create_hwnd<S>);
        case 9: return reinterpret_cast<void*>(&hk_ffx_create_own<S>);
        default: return reinterpret_cast<void*>(&hk_ffx_destroy_own<S>);
    }
}
void* fg_detour_of(int slot, int which) {
    switch (slot) {
        case 0: return fg_detour<0>(which);
        case 1: return fg_detour<1>(which);
        case 2: return fg_detour<2>(which);
        case 3: return fg_detour<3>(which);
        case 4: return fg_detour<4>(which);
        case 5: return fg_detour<5>(which);
        case 6: return fg_detour<6>(which);
        default: return fg_detour<7>(which);
    }
}
static_assert(kFgSlots == 8, "fg_detour_of lists eight slots");

// The frame-generation libraries in the process, each copy hooked once: those loaded now and, through the loader's
// notification, those loaded later - before the game's first call into them.
void hook_fg_library(HMODULE m) {
    if (!m || m == g_self || m == g_opti) return;
    wchar_t path[MAX_PATH] = {};
    if (!GetModuleFileNameW(m, path, MAX_PATH)) return;
    std::wstring name = path;
    if (const size_t cut = name.find_last_of(L"\\/"); cut != std::wstring::npos) name = name.substr(cut + 1);
    for (wchar_t& c : name) c = wchar_t(std::towlower(c));
    const bool xefg = name == L"libxess_fg.dll";
    const bool ffx = name == L"amd_fidelityfx_dx12.dll" || name == L"amd_fidelityfx_loader_dx12.dll" ||
                     name == L"amd_fidelityfx_framegeneration_dx12.dll";
    // FSR 3.0's swap chain functions: in its DX12 backend DLL, or exported by the game's executable
    const bool fsr3 = GetProcAddress(m, "ffxCreateFrameinterpolationSwapchainForHwndDX12") ||
                      GetProcAddress(m, "ffxReplaceSwapchainForFrameinterpolationDX12");
    if (!ffx && !xefg && !fsr3) return;
    static std::mutex lock;
    static std::set<HMODULE> done;
    static int used = 0;
    std::lock_guard<std::mutex> guard(lock);
    if (!done.insert(m).second) return;
    if (used >= kFgSlots) {
        log("[nr] Present layers: more than %d frame-generation libraries; %s is not followed", kFgSlots, nr::u8::narrow(path).c_str());
        return;
    }
    const int slot = used++;
    FgSlot& f = g_fg_slot[slot];
    f.module = m;
    const auto hook_one = [&](const char* fn, int which, void** real) {
        void* target = reinterpret_cast<void*>(GetProcAddress(m, fn));
        if (!target) return false;
        MH_STATUS st = MH_CreateHook(target, fg_detour_of(slot, which), real);
        if (st == MH_OK) st = MH_EnableHook(target);
        if (st != MH_OK) log("[nr] Present layers: %s could not be hooked (%s)", fn, MH_StatusToString(st));
        return st == MH_OK;
    };
    bool ok = false;
    if (xefg) {
        // the proxy is followed only when its context's creation and end are too
        ok = hook_one("xefgSwapChainD3D12InitFromSwapChain", 0, reinterpret_cast<void**>(&f.xefg_init)) &&
             hook_one("xefgSwapChainD3D12InitFromSwapChainDesc", 1, reinterpret_cast<void**>(&f.xefg_init_desc)) &&
             hook_one("xefgSwapChainDestroy", 3, reinterpret_cast<void**>(&f.xefg_destroy)) &&
             hook_one("xefgSwapChainD3D12GetSwapChainPtr", 2, reinterpret_cast<void**>(&f.xefg_get_ptr));
    } else if (ffx) {
        void* const own_create = nr::asi::hudcap::ffx_own_entry(reinterpret_cast<void*>(GetProcAddress(m, "ffxCreateContext")));
        void* const own_destroy = nr::asi::hudcap::ffx_own_entry(reinterpret_cast<void*>(GetProcAddress(m, "ffxDestroyContext")));
        f.ffx_configure_own = nr::asi::hudcap::ffx_own_entry(reinterpret_cast<void*>(GetProcAddress(m, "ffxConfigure")));
        ok = hook_one("ffxDestroyContext", 5, reinterpret_cast<void**>(&f.ffx_destroy)) &&
             hook_one("ffxCreateContext", 4, reinterpret_cast<void**>(&f.ffx_create));
        // OptiScaler's own frame generation: both or neither (a creation seen whose destruction is not would leave a
        // context we configure after it is gone)
        if (ok && own_create && own_destroy) {
            const bool d = nr::asi::hudcap::hook_own_entry(own_destroy, fg_detour_of(slot, 10), reinterpret_cast<void**>(&f.ffx_destroy_own));
            const bool c = d && nr::asi::hudcap::hook_own_entry(own_create, fg_detour_of(slot, 9), reinterpret_cast<void**>(&f.ffx_create_own));
            log("[nr] Present layers: %s's ffxCreateContext and ffxDestroyContext hooked by OptiScaler before: its own calls %s",
                nr::u8::narrow(path).c_str(), c ? "followed past its hook too" : "not followed (its hook's trampoline could not be hooked)");
        }
    } else {   // each that is there
        const bool a = hook_one("ffxReplaceSwapchainForFrameinterpolationDX12", 6, reinterpret_cast<void**>(&f.fsr3_replace));
        const bool b = hook_one("ffxCreateFrameinterpolationSwapchainDX12", 7, reinterpret_cast<void**>(&f.fsr3_create));
        const bool c = hook_one("ffxCreateFrameinterpolationSwapchainForHwndDX12", 8, reinterpret_cast<void**>(&f.fsr3_create_hwnd));
        ok = a || b || c;
    }
    log("[nr] Present layers: %s (%s frame generation) %s", nr::u8::narrow(path).c_str(), xefg ? "XeSS" : fsr3 && !ffx ? "FSR 3" : "FSR",
        ok ? "followed: the game's calls adopt the swap chain it presents to" : "not followed");
}
struct LdrUnicode { USHORT length, maximum; PWSTR buffer; };
struct LdrLoaded { ULONG flags; const LdrUnicode* full_name; const LdrUnicode* base_name; PVOID base; ULONG size; };
void hook_device_creation(HMODULE mod = nullptr);
void hook_present_beat(HMODULE mod = nullptr);
VOID NTAPI fg_library_loaded(ULONG reason, const LdrLoaded* data, PVOID) {
    ++g_module_changes;   // renodx_mod_white's module walk
    if (!data || !data->base_name || !data->base_name->buffer) return;
    const std::wstring loaded_name(data->base_name->buffer,data->base_name->length/sizeof(wchar_t));
    if (reason==1 && _wcsicmp(loaded_name.c_str(),L"d3d12.dll")==0)
        nr::asi::hudcap::d3d12_module(static_cast<HMODULE>(data->base));
    if (reason == 1 && _wcsicmp(loaded_name.c_str(), L"dxgi.dll") == 0) {
        if (!g_vk_standalone.load(std::memory_order_acquire))
            hook_game_dxgi(static_cast<HMODULE>(data->base));
        return;
    }
    // a Vulkan game that loads the Khronos loader itself after this module's start (OptiScaler preloads it only under
    // Wine): its hooks now (not for the loader our own bridge device brings in while it is made)
    if (reason == 1 && _wcsicmp(loaded_name.c_str(), L"vulkan-1.dll") == 0) {
        if (!nr::pe::bridge::creating_device()) {
            log("[nr] vulkan-1.dll loaded after startup: hooking Vulkan device creation and present");
            hook_device_creation(static_cast<HMODULE>(data->base));
            hook_present_beat(static_cast<HMODULE>(data->base));
        }
        return;
    }
    if (!fg_library_name(std::wstring(data->base_name->buffer, data->base_name->length / sizeof(wchar_t)))) return;
    const auto lo = reinterpret_cast<uintptr_t>(data->base);
    if (reason == 2) { fg_range_set(lo, 0); return; }   // LDR_DLL_NOTIFICATION_REASON_UNLOADED
    if (reason != 1) return;                            // ..._LOADED
    fg_range_set(lo, lo + data->size);
    hook_fg_library(static_cast<HMODULE>(data->base));
}
// From InitializeASI.
void hook_fg_libraries() {
    using PFN_LdrRegister = LONG(NTAPI*)(ULONG, VOID(NTAPI*)(ULONG, const LdrLoaded*, PVOID), PVOID, PVOID*);
    const auto reg = reinterpret_cast<PFN_LdrRegister>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "LdrRegisterDllNotification")));
    static PVOID cookie = nullptr;
    if (!reg || reg(0, &fg_library_loaded, nullptr, &cookie) != 0)
        log("[nr] Present layers: no loader notification; frame-generation libraries loaded later are not followed");
    else
        g_module_notified = true;
    if (HMODULE vk = GetModuleHandleW(L"vulkan-1.dll")) {   // (one loaded before the notification was there)
        hook_device_creation(vk);
        hook_present_beat(vk);
    }
    {   // the frame-generation libraries already loaded: their ranges
        HMODULE mods[1024];
        DWORD bytes = 0;
        if (K32EnumProcessModules(GetCurrentProcess(), mods, sizeof mods, &bytes))
            for (DWORD i = 0; i < bytes / sizeof(HMODULE) && i < 1024; ++i) {
                wchar_t path[MAX_PATH] = {};
                if (!GetModuleFileNameW(mods[i], path, MAX_PATH)) continue;
                std::wstring base = path;
                if (const size_t cut = base.find_last_of(L"\\/"); cut != std::wstring::npos) base = base.substr(cut + 1);
                if (!fg_library_name(base)) continue;
                const ModuleRange r = range_of(mods[i]);
                fg_range_set(r.lo, r.hi);
            }
    }
    hook_fg_library(GetModuleHandleW(nullptr));   // FSR 3.0 linked into the game's executable, its functions exported
    for (const wchar_t* name : {L"libxess_fg.dll", L"amd_fidelityfx_dx12.dll", L"amd_fidelityfx_loader_dx12.dll",
                                L"amd_fidelityfx_framegeneration_dx12.dll", L"ffx_backend_dx12_x64.dll",
                                L"ffx_backend_dx12_x86.dll"}) {
        // every loaded module of that name (the game's and OptiScaler's copies share it)
        HMODULE mods[1024];
        DWORD bytes = 0;
        if (!K32EnumProcessModules(GetCurrentProcess(), mods, sizeof mods, &bytes)) break;
        for (DWORD i = 0; i < bytes / sizeof(HMODULE) && i < 1024; ++i) {
            wchar_t path[MAX_PATH] = {};
            if (!GetModuleFileNameW(mods[i], path, MAX_PATH)) continue;
            std::wstring base = path;
            if (const size_t cut = base.find_last_of(L"\\/"); cut != std::wstring::npos) base = base.substr(cut + 1);
            if (_wcsicmp(base.c_str(), name) == 0) hook_fg_library(mods[i]);
        }
    }
}

// ---- the wilsjo2 style (nr_asi_wilsjo2.hpp) ------------------------------------------------------------------------

// Spec 4.5: `wanted` of an allocation from an origin, clipped to what the allocation has (0: all of it).
Rect guide_subrect(ID3D12Resource* r, uint32_t want_w, uint32_t want_h, uint32_t x, uint32_t y) {
    if (!r) return {};
    const D3D12_RESOURCE_DESC d = r->GetDesc();
    const uint32_t aw = uint32_t(d.Width), ah = d.Height;
    Rect out;
    out.x = std::min(x, aw);
    out.y = std::min(y, ah);
    const uint32_t vw = aw - out.x, vh = ah - out.y;
    out.width = std::min(want_w ? want_w : vw, vw);
    out.height = std::min(want_h ? want_h : vh, vh);
    return out;
}

nr::asi::Wilsjo2Frame wilsjo2_frame(const NVSDK_NGX_Parameter* p, const Frame& f, const States& st) {
    nr::asi::Wilsjo2Frame w;
    w.depth = f.depth; w.motion = f.motion; w.exposure = f.exposure;
    w.depth_state = st.depth; w.motion_state = st.motion; w.exposure_state = st.exposure;
    w.flags = f.flags_known ? f.flags : 0u;
    // 4.4: IsHDR (or AutoExposure, OptiScaler fix 5) and the authority - the output, else the colour - a float format
    const DXGI_FORMAT authority = (f.output ? f.output : f.color)->GetDesc().Format;
    w.hdr = f.flags_known && (f.flags & (kFlagIsHdr | kFlagAutoExposure)) != 0 && float_colour(authority);
    // before the upscaler the colour is the image processed (a linear HDR colour with a display-coded output: HDR there)
    w.hdr_before = f.flags_known && (f.flags & (kFlagIsHdr | kFlagAutoExposure)) != 0 &&
                   float_colour((f.color ? f.color : f.output)->GetDesc().Format);
    w.reset = f.reset;
    w.pre_exposure = f.pre_exposure;
    w.mv_x = std::isfinite(f.mv_x) && f.mv_x != 0.0f ? f.mv_x : 1.0f;
    w.mv_y = std::isfinite(f.mv_y) && f.mv_y != 0.0f ? f.mv_y : 1.0f;
    // 4.5, with the render subrect as given; motion vectors at the render extent when the game says so (or, its create
    // not seen, as OptiScaler's own FSR / FidelityFX inputs have them), else at the output's
    // (display-size vectors the resource cannot hold: the part it holds, guide_subrect - 0.0.7's GuideSubrect)
    const bool low_res_mv = !f.flags_known || (f.flags & kFlagMvLowRes) != 0;
    w.depth_rect = guide_subrect(f.depth, f.subrect_w, f.subrect_h, get_uint(p, "DLSS.Input.Depth.Subrect.Base.X"),
                                 get_uint(p, "DLSS.Input.Depth.Subrect.Base.Y"));
    w.motion_rect = guide_subrect(f.motion, low_res_mv ? f.subrect_w : f.out_w, low_res_mv ? f.subrect_h : f.out_h,
                                  motion_base(p, true), motion_base(p, false));
    return w;
}

// The wilsjo2 processing's own conditions for running before the upscaler: the colour at origin 0,
// one mip, a valid active extent (a 2-D, one-sample, one-slice allocation of 1..16384 a side; the render subrect both
// 0 = all of it, one 0 or larger = invalid). Else that layer runs after the upscaler. `aw` x `ah`: its active extent.
bool wilsjo2_before_ok(const Frame& f, uint32_t* aw, uint32_t* ah) {
    const D3D12_RESOURCE_DESC cd = f.color->GetDesc();
    const uint32_t cw = uint32_t(cd.Width), ch = cd.Height;
    *aw = f.subrect_w; *ah = f.subrect_h;
    if (!*aw && !*ah) { *aw = cw; *ah = ch; }
    const bool active_ok = cd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && cd.SampleDesc.Count == 1 &&
                           cd.DepthOrArraySize == 1 && cw >= 1 && ch >= 1 && cw <= 16384 && ch <= 16384 && *aw && *ah &&
                           *aw <= cw && *ah <= ch;
    return !f.color_x && !f.color_y && cd.MipLevels == 1 && active_ok;
}

// NGX providers receive the same shown-frame inputs in every subframe. Combo's FFX
// middle and Artur's outer subframes share this block. A standalone FFX replacement
// can instead be aligned at its public FidelityFX calls. The NGX evaluate is
// handed that frame's inputs for the call - its depth / motion vector / HUD-less copies (dlssg_input) and numbers - and its
// own given back after it (the block is Streamline's, set anew each frame). The numbers: what Nukem's and OptiScaler's
// replacements read of a frame (camera, jitter, vector scale, subrects, flags, reset) and Streamline's other camera numbers.
// Two steps around the Present layers at the evaluate: prepare() before them copies this frame's inputs (the HUD-less one
// before the layers put the shown frame's NR change into a HUD-less frame - fg_note_dlssg is then given the shown frame's
// copy, as FSR frame generation's configure is), apply() after them writes the block. A frame whose frame `lag` before is not
// in the ring (the even frames just began, a frame without inputs) is handed over as given, reset. Multi-frame generation
// evaluates once per generated frame (DLSSG.MultiFrameIndex 1, 2, ...): the game frame's hand-over repeated at the others.
// Nothing at all unless a layer has frame reuse on (delayed_layer).
namespace dlssg_delay {
const char* const kFloats[] = {"DLSSG.JitterOffsetX", "DLSSG.JitterOffsetY", "DLSSG.MvecScaleX", "DLSSG.MvecScaleY",
                               "DLSSG.CameraNear", "DLSSG.CameraFar", "DLSSG.CameraFOV", "DLSSG.CameraAspectRatio",
                               "DLSSG.CameraPinholeOffsetX", "DLSSG.CameraPinholeOffsetY", "DLSSG.CameraPosX",
                               "DLSSG.CameraPosY", "DLSSG.CameraPosZ", "DLSSG.CameraUpX", "DLSSG.CameraUpY", "DLSSG.CameraUpZ",
                               "DLSSG.CameraRightX", "DLSSG.CameraRightY", "DLSSG.CameraRightZ", "DLSSG.CameraFwdX",
                               "DLSSG.CameraFwdY", "DLSSG.CameraFwdZ"};
const char* const kUints[] = {"DLSSG.Reset", "DLSSG.DepthInverted", "DLSSG.ColorBuffersHDR", "DLSSG.MvecDilated",
                              "DLSSG.MvecJittered", "DLSSG.OrthoProjection", "DLSSG.CameraMotionIncluded",
                              "DLSSG.DepthSubrectBaseX", "DLSSG.DepthSubrectBaseY", "DLSSG.DepthSubrectWidth",
                              "DLSSG.DepthSubrectHeight", "DLSSG.MVecsSubrectBaseX", "DLSSG.MVecsSubrectBaseY",
                              "DLSSG.MVecsSubrectWidth", "DLSSG.MVecsSubrectHeight", "DLSSG.HUDLessSubrectBaseX",
                              "DLSSG.HUDLessSubrectBaseY", "DLSSG.HUDLessSubrectWidth", "DLSSG.HUDLessSubrectHeight"};
const char* const kMatrices[] = {"DLSSG.CameraViewToClip", "DLSSG.ClipToCameraView", "DLSSG.ClipToLensClip",
                                 "DLSSG.ClipToPrevClip", "DLSSG.PrevClipToClip"};
const char* const kResources[nr::asi::hudcap::kDlssgInputs] = {"DLSSG.Depth", "DLSSG.MVecs", "DLSSG.HUDLess", "DLSSG.BidirectionalDistortionField"};
constexpr size_t kF = sizeof kFloats / sizeof *kFloats, kU = sizeof kUints / sizeof *kUints,
                 kM = sizeof kMatrices / sizeof *kMatrices, kR = nr::asi::hudcap::kDlssgInputs;
constexpr uint32_t kRing = 4, kReset = 0;   // (kUints[0])
// A value of the block as it was read: absent, or of the type it is written back in (doubles and unsigned first: the
// block converts on reading - a float read of a double would round it)
enum Kind : uint8_t { kNone, kFloat, kDouble, kUint, kInt, kPtr };
struct Num { Kind kind = kNone; double v = 0; };
struct Frame {
    uint64_t id = 0;
    bool valid = false;
    Num f[kF], u[kU];
    bool m[kM] = {};
    float mat[kM][16] = {};
};
std::mutex mu;
Frame ring[kRing];
uint64_t frame = 0;          // the evaluates' game frames (their first evaluate each) while the even frames run
uint32_t feature = 0;        // whose they are (another feature: the ring starts again)
// The game frame's hand-over at its first evaluate, repeated at its others (multi-frame generation)
bool last_valid = false, last_reset = false, last_owned = false;
uint64_t last_from = 0;
ID3D12Resource* last_res[kR] = {};
// A game frame not taken into the ring (the even frames paused, no inputs, not followed here): the frames before it are
// not this run's - the ring starts again at the next one taken (frame ids only advance while frames are taken)
bool gap = true;
void restart() {   // (mu held)
    for (Frame& f : ring) f = Frame{};
    nr::asi::hudcap::dlssg_reset_ring();
    gap = false;
}

Num read_float(const NVSDK_NGX_Parameter* p, const char* n) {
    double d = 0.0;
    if (p->Get(n, &d) == NVSDK_NGX_Result_Success) return {kDouble, d};
    float f = 0.f;
    if (p->Get(n, &f) == NVSDK_NGX_Result_Success) return {kFloat, double(f)};
    return {};
}
Num read_uint(const NVSDK_NGX_Parameter* p, const char* n) {
    unsigned u = 0;
    if (p->Get(n, &u) == NVSDK_NGX_Result_Success) return {kUint, double(u)};
    int i = 0;
    if (p->Get(n, &i) == NVSDK_NGX_Result_Success) return {kInt, double(i)};
    return {};
}
void write(NVSDK_NGX_Parameter* p, const char* n, const Num& v) {
    switch (v.kind) {
        case kFloat: p->Set(n, float(v.v)); break;
        case kDouble: p->Set(n, v.v); break;
        case kUint: p->Set(n, unsigned(v.v)); break;
        case kInt: p->Set(n, int(v.v)); break;
        default: break;
    }
}

// One evaluate's hand-over: what prepare() decided, written by apply() and given back when the call returns
struct Swap {
    NVSDK_NGX_Parameter* p = nullptr;
    struct Entry { const char* name; Num was, now; void* ptr_was; void* ptr_now; bool as_res; bool ptr; };
    std::vector<Entry> entries;
    bool applied = false;
    bool owns_inputs=false;
    bool handed = false;   // the shown frame's inputs (not only a reset)
    void put(const char* n, const Num& was, const Num& now) {
        if (now.kind == kNone) return;
        entries.push_back({n, was, now, nullptr, nullptr, false, false});
    }
    void put_ptr(const char* n, void* was, bool as_res, void* now) {
        entries.push_back({n, {}, {}, was, now, as_res, true});
    }
    static void set_ptr(NVSDK_NGX_Parameter* p, const char* n, void* v, bool as_res) {
        if (as_res) p->Set(n, static_cast<ID3D12Resource*>(v));
        else p->Set(n, v);
    }
    void apply() {
        if (!p || entries.empty()) return;
        for (const Entry& e : entries) {
            if (e.ptr) set_ptr(p, e.name, e.ptr_now, e.as_res);
            else write(p, e.name, e.now);
        }
        applied = true;
    }
    ~Swap() {
        if (!applied) return;
        for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
            if (it->ptr) set_ptr(p, it->name, it->ptr_was, it->as_res);
            else if (it->was.kind != kNone) write(p, it->name, it->was);
            else write(p, it->name, Num{it->now.kind, 0.0});   // (absent before: back to its default, 0)
        }
    }
};

// Whether a layer of the chain has frame reuse on (else nothing here runs)
bool wanted() {
    const std::shared_ptr<const Chain> chain = chain_now();
    if (!chain) return false;
    for (const Layer& l : chain->layers)
        if (present_layer(l) && delayed_layer(l)) return true;
    return false;
}


// IsRecording=0 gives the provider a closed list that it may Reset. Submit
// the input copies and Present layers separately before the provider on its
// declared queue. Cross-queue Wait/Signal orders a compute provider with NR.
struct PreEvaluation {
    ID3D12Device* device{};
    ID3D12CommandQueue *provider{}, *direct{};
    ID3D12CommandAllocator* alloc{};
    ID3D12GraphicsCommandList* list{};
    ID3D12Fence* fence{};
    uint64_t value=0;
    bool booked=false, unusable=false;
    ~PreEvaluation() {
        if (list) list->Release();
        if (alloc) alloc->Release();
        if (fence) fence->Release();
        if (direct) direct->Release();
        if (provider) provider->Release();
        if (device) device->Release();
    }
};
std::mutex pre_mutex;
std::vector<std::unique_ptr<PreEvaluation>> pre_lists;
std::atomic<bool> pre_used{false};
struct PreBatch {
    PreEvaluation* slot=nullptr;
    ~PreBatch() {
        if (!slot) return;
        std::lock_guard<std::mutex> guard(pre_mutex);
        slot->booked=false;
    }
    bool begin(NVSDK_NGX_Parameter* p,ID3D12Resource* back) {
        void* raw=nullptr;
        if (p->Get("DLSSG.CmdQueue",&raw)!=NVSDK_NGX_Result_Success || !raw) return false;
        auto* q=static_cast<ID3D12CommandQueue*>(raw);
        ID3D12Device *device=nullptr,*target=nullptr;
        if (FAILED(q->GetDevice(IID_PPV_ARGS(&device)))) return false;
        const bool same=SUCCEEDED(back->GetDevice(IID_PPV_ARGS(&target))) &&
                        nr::pe::split::unwrap_d3d12_object(target)==nr::pe::split::unwrap_d3d12_object(device);
        if (target) target->Release();
        if (!same) { device->Release(); return false; }
        return begin(q,device);
    }
    // Consumes the caller's device reference.
    bool begin(ID3D12CommandQueue* q,ID3D12Device* device) {
        std::lock_guard<std::mutex> guard(pre_mutex);
        for (auto it=pre_lists.begin();it!=pre_lists.end();) {
            auto& old=**it;
            const uint64_t done=old.fence->GetCompletedValue();
            if (!old.booked && (done==UINT64_MAX || (done>=old.value && (old.provider!=q || old.unusable)))) {
                it=pre_lists.erase(it); continue;
            }
            if (!slot && old.provider==q && !old.booked && !old.unusable && done>=old.value) slot=&old;
            ++it;
        }
        if (!slot) {
            auto fresh=std::make_unique<PreEvaluation>();
            fresh->device=device; fresh->provider=q; q->AddRef();
            if (q->GetDesc().Type==D3D12_COMMAND_LIST_TYPE_DIRECT) { fresh->direct=q; q->AddRef(); }
            else {
                D3D12_COMMAND_QUEUE_DESC desc{}; desc.Type=D3D12_COMMAND_LIST_TYPE_DIRECT;
                if (FAILED(device->CreateCommandQueue(&desc,IID_PPV_ARGS(&fresh->direct)))) return false;
            }
            if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&fresh->alloc))) ||
                FAILED(device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,fresh->alloc,nullptr,IID_PPV_ARGS(&fresh->list))) ||
                FAILED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fresh->fence)))) return false;
            slot=fresh.get(); pre_lists.push_back(std::move(fresh)); pre_used.store(true,std::memory_order_relaxed);
        } else {
            device->Release();
            if (FAILED(slot->alloc->Reset()) || FAILED(slot->list->Reset(slot->alloc,nullptr))) {
                slot->unusable=true; slot=nullptr; return false;
            }
        }
        slot->booked=true;
        nr::gpu::reset(slot->list);
        nr::pe::d3d12_direct::own_list_opened(slot->list,slot->alloc);
        return true;
    }
    bool submit() {
        if (!slot) return true;
        auto& r=*slot;
        if (FAILED(r.list->Close())) { r.unusable=true; return false; }
        if (r.provider!=r.direct) {
            const uint64_t ready=++r.value;
            if (FAILED(r.provider->Signal(r.fence,ready)) || FAILED(r.direct->Wait(r.fence,ready))) {r.unusable=true;return false;}
        }
        ID3D12CommandList* lists[]={r.list};
        r.direct->ExecuteCommandLists(1,lists);
        const uint64_t completed=++r.value;
        if (FAILED(r.direct->Signal(r.fence,completed)) ||
            (r.provider!=r.direct && FAILED(r.provider->Wait(r.fence,completed)))) {r.unusable=true;return false;}
        return true;
    }
};
// The evaluate of a DLSS-G frame (`layers_here`: the Present layers run at it, on `cmd`, after this): this frame's inputs
// copied, the hand-over decided into `swap`; returns the HUD-less frame the layers are to put the shown frame's NR change
// into (the shown frame's copy, or the block's own)
ID3D12Resource* prepare(ID3D12GraphicsCommandList* cmd, NVSDK_NGX_Parameter* p, uint32_t feature_id, bool layers_here,
                        ID3D12Resource* hudless, Swap& swap) {
    namespace hc = nr::asi::hudcap;
    swap.p = p;
    if (!wanted()) return hudless;
    const unsigned index = get_uint(p, "DLSSG.MultiFrameIndex", 1u);
    std::lock_guard<std::mutex> guard(mu);
    if (feature_id != feature) {
        feature = feature_id;
        last_valid = false;
        gap = true;
    }
    if (index > 1) {   // a later generated frame of the same game frame: as its first was
        swap.owns_inputs=last_owned;
        if (last_reset) swap.put(kUints[kReset], read_uint(p, kUints[kReset]), Num{kUint, 1.0});
        if (!last_valid) return hudless;
        const Frame& old = ring[last_from % kRing];
        for (size_t k = 0; k < kF; ++k) swap.put(kFloats[k], read_float(p, kFloats[k]), old.f[k]);
        for (size_t k = 0; k < kU; ++k) swap.put(kUints[k], read_uint(p, kUints[k]), old.u[k]);
        for (size_t k = 0; k < kM; ++k) {
            void* was = nullptr;
            if (old.m[k] && p->Get(kMatrices[k], &was) == NVSDK_NGX_Result_Success && was)
                swap.put_ptr(kMatrices[k], was, false, const_cast<float*>(old.mat[k]));
        }
        for (size_t k = 0; k < kR; ++k) {
            bool as_res = false;
            if (ID3D12Resource* was = get_resource(p, kResources[k], &as_res); was && last_res[k])
                swap.put_ptr(kResources[k], was, as_res, last_res[k]);
        }
        swap.handed = true;
        return last_res[hc::kDlssgHudless] ? last_res[hc::kDlssgHudless] : hudless;
    }
    last_valid = last_reset = last_owned = false;
    const auto skip = [&] { gap = true; return hudless; };   // (this game frame not taken: the ring starts again after it)
    if (!layers_here) return skip();
    // Select the boundary that supplies the provider with its inputs.
    // Combo selects its FFX or DLSS Enabler provider anew on each
    // MultiFrameIndex. Both receive this evaluate's parameter block.
    // DlssgHanded suppresses a second delay in nested provider calls.
    if (get_uint(p,"DLSSG.MultiFrameCount",1u)<=1 && !hc::dlssg_delay_here() &&
        !GetModuleHandleW(L"dlss-enabler-headless.dll")) return skip();
    const uint32_t lag = hc::fg_lag();
    bool as_res[kR] = {};
    ID3D12Resource* game[kR] = {};
    for (size_t k = 0; k < kR; ++k) game[k] = get_resource(p, kResources[k], &as_res[k]);
    if (!game[hc::kDlssgDepth] || !game[hc::kDlssgMotion]) return skip();   // (nothing of a frame to follow)
    swap.owns_inputs=last_owned=true;
    hc::dlssg_seen();
    // this game frame into the ring: its numbers, its inputs copied on the evaluate's list
    if (gap) restart();
    const uint64_t id = ++frame;
    Frame& now = ring[id % kRing];
    now = Frame{};
    now.id = id;
    for (size_t k = 0; k < kF; ++k) now.f[k] = read_float(p, kFloats[k]);
    for (size_t k = 0; k < kU; ++k) now.u[k] = read_uint(p, kUints[k]);
    for (size_t k = 0; k < kM; ++k) {
        void* m = nullptr;
        if (p->Get(kMatrices[k], &m) == NVSDK_NGX_Result_Success && m) {
            std::memcpy(now.mat[k], m, sizeof now.mat[k]);
            now.m[k] = true;
        }
    }
    ID3D12Resource* from[kR] = {};
    bool copied[kR] = {};
    for (size_t k = 0; k < kR; ++k)
        if (game[k]) from[k] = hc::dlssg_input(uint32_t(k), id, lag, game[k], cmd, &copied[k]);
    now.valid = (!game[hc::kDlssgDistortion] || copied[hc::kDlssgDistortion]) && copied[hc::kDlssgDepth] && copied[hc::kDlssgMotion] && (!game[hc::kDlssgHudless] || copied[hc::kDlssgHudless]);
    gap = !now.valid;
    if (!lag) return hudless; // Keep the exact frame numbers/copies ready before any delayed output.

    if (!now.valid) {
        static std::atomic<int> told{0};
        if (!told.fetch_add(1)) log("[nr] even frames with DLSS-G through NGX: its inputs could not be copied this frame");
    }
    const Frame& old = ring[(id + kRing - lag) % kRing];
    const bool ready = old.valid && old.id + lag == id && from[hc::kDlssgDepth] && from[hc::kDlssgMotion] &&
                       (!game[hc::kDlssgHudless] || from[hc::kDlssgHudless]);
    if (!ready) {   // the even frames just began (or a frame's inputs were missing): as given, frame generation reset
        swap.put(kUints[kReset], read_uint(p, kUints[kReset]), Num{kUint, 1.0});
        last_reset = true;
        return hudless;
    }
    for (size_t k = 0; k < kF; ++k) swap.put(kFloats[k], now.f[k], old.f[k]);
    for (size_t k = 0; k < kU; ++k) swap.put(kUints[k], now.u[k], old.u[k]);
    for (size_t k = 0; k < kM; ++k) {
        void* was = nullptr;
        if (old.m[k] && now.m[k] && p->Get(kMatrices[k], &was) == NVSDK_NGX_Result_Success && was)
            swap.put_ptr(kMatrices[k], was, false, const_cast<float*>(old.mat[k]));
    }
    for (size_t k = 0; k < kR; ++k) {
        last_res[k] = from[k];
        if (game[k] && from[k]) swap.put_ptr(kResources[k], game[k], as_res[k], from[k]);
    }
    swap.handed = true;
    last_valid = true;
    last_from = old.id;
    static std::atomic<int> told{0};
    if (!told.fetch_add(1))
        log("[nr] even frames with DLSS-G through NGX: its evaluate is handed frame %llu's inputs and numbers at frame %llu "
            "(%u frame(s) later, supplied at the NGX evaluate)", (unsigned long long)old.id,
            (unsigned long long)id, lag);
    return from[hc::kDlssgHudless] ? from[hc::kDlssgHudless] : hudless;
}
void collect_unused() {
    if(!pre_used.load(std::memory_order_relaxed))return;
    std::lock_guard<std::mutex> guard(pre_mutex);
    for(auto it=pre_lists.begin();it!=pre_lists.end();) {
        auto& slot=**it;
        if(!slot.booked && slot.fence->GetCompletedValue()>=slot.value)it=pre_lists.erase(it);
        else ++it;
    }
    pre_used.store(!pre_lists.empty(),std::memory_order_relaxed);
}
}  // namespace dlssg_delay

void flush_xe_present(IDXGISwapChain* sc) {
    ID3D12CommandQueue* q=nullptr;void* context=nullptr;
    {
        std::lock_guard<std::mutex> guard(g_sc_lock);
        for(const auto& [id,p]:xe_proxies) if(p.sc==sc || p.sc1==sc) {
            q=p.queue;context=id;if(q)q->AddRef();break;
        }
    }
    if(!q)return;
    if(nr::asi::hudcap::xefg_pending(context)) {
        ID3D12Device* device=nullptr;
        dlssg_delay::PreBatch batch;
        bool ok=SUCCEEDED(q->GetDevice(IID_PPV_ARGS(&device))) && batch.begin(q,device);
        if(ok){nr::asi::hudcap::xefg_flush_proxy(context,batch.slot->list);ok=batch.submit();}
        if(!ok)nr::asi::hudcap::dlssg_unfollowed(nr::frame_reuse::xe_list);
    }
    q->Release();
}


thread_local int t_inside = 0;   // OptiScaler's own nested calls of the export pass straight through

// After the first evaluate: a line every 200 ms for 10 s from a thread of our own - the presents so far, the network
// build's stage and every thread in NR's code with its step. A game that freezes keeps it going after the last trace
// line; one that is gone stops it (PBZ: the game ended right after the first frame with a layer before the upscaler).
void start_heartbeat() {
    static std::atomic<bool> started{false};
    if (started.exchange(true)) return;
    HANDLE t = CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
        const ULONGLONG t0 = GetTickCount64();
        for (int i = 0; i < 50; ++i) {
            Sleep(200);
            log("[nr] heartbeat %llu ms: %llu presents, network build stage %d (%u of %u pipelines); in NR's code: %s",
                static_cast<unsigned long long>(GetTickCount64() - t0), nr::pe::watchdog::presents_seen(),
                nr::g_build_stage.load(), nr::g_build_pipes_done.load(), nr::g_build_pipes_total.load(),
                nr::pe::watchdog::phases_now().c_str());
        }
        return 0;
    }, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
}

// The first evaluates of a run, step by step (a game ended right after the first evaluate with a layer before the
// upscaler, with nothing logged): their number, 0 when not traced. Once a run: re-armed on every chain change, the
// traces were most of a long session's log.
int trace_step() {
    static std::atomic<int> left{12}, n{0};
    if (left.load() <= 0) return 0;
    --left;
    return ++n;
}

NVSDK_NGX_Result NR_NGX_MSABI hk_evaluate(ID3D12GraphicsCommandList* cmd, const NVSDK_NGX_Handle* h,
                                          NVSDK_NGX_Parameter* p, void* callback) {
    if (t_inside || !cmd || !h || !p) return real_evaluate(cmd, h, p, callback);
    struct Inside { Inside() { ++t_inside; } ~Inside() { --t_inside; } } inside;
    const int tr = trace_step();
    if (tr) nr::pe::trace_arm();   // and the command lists' executions, hand-overs and Presents that follow
    if (tr) start_heartbeat();
    if (tr) log("[nr] trace %d: OptiScaler's D3D12 evaluate in (feature %u, list %p, thread %lu)", tr, h->Id,
                static_cast<void*>(cmd), GetCurrentThreadId());
    nr::gpu::Scope recording(nr::asi::hudcap::d3d12_recording(nr::pe::split::unwrap_d3d12_object(cmd)));
    nr::pe::watchdog::Phase phase("OptiScaler's D3D12 evaluate (NR)");
    ID3D12Resource* const dlssg_back = get_resource(p, "DLSSG.Backbuffer");
    ID3D12CommandQueue* const dlssg_queue = dlssg_back ? dlssg_layers_here(h->Id, p) : nullptr;   // (AddRef)
    struct Queue { ID3D12CommandQueue* q; ~Queue() { if (q) q->Release(); } } dlssg_pin{dlssg_queue};
    dlssg_delay::PreBatch pre;
    auto* capture_list=cmd;
    // IsRecording=0: the list handed in is CLOSED (the provider Resets it with DLSSG.CmdAlloc) - nothing of ours may be
    // recorded into it, delayed layers or not (0.0.9 to 11-26 recorded the Present layers at this evaluate into it: an access
    // violation in the D3D12 runtime at the second frame). Our own list on the provider's queue, or nothing here.
    if (get_uint(p,"DLSSG.IsRecording",1u)==0) {
        if (dlssg_back && pre.begin(p,dlssg_back)) capture_list=pre.slot->list;
        else {
            capture_list=nullptr;
            if (dlssg_delay::wanted()) nr::asi::hudcap::dlssg_unfollowed(nr::frame_reuse::ngx_queue);
        }
    }
    // NRFrameReuse's even frames: this frame's DLSS-G inputs copied, the shown frame's decided (applied after the layers)
    dlssg_delay::Swap swap;   // (the block given back after the call)
    {   // HUD FIX: DLSS-G's HUD-less frame (its evaluate through NGX), for the frame-generation method - while the even
        // frames run, the shown frame's copy (the layers put that frame's NR change into it)
        ID3D12Resource* hudless = nullptr;
        if (p->Get("DLSSG.HUDLess", &hudless) != NVSDK_NGX_Result_Success) hudless = nullptr;
        auto* destination = hudless;
        if (dlssg_back && capture_list) destination = dlssg_delay::prepare(capture_list, p, h->Id, dlssg_queue != nullptr, hudless, swap);
        if (hudless && capture_list) nr::asi::hudcap::fg_note_dlssg(capture_list, hudless, dlssg_queue != nullptr, destination);
    }

    std::unique_lock<std::mutex> guard(g_lock);
    tick_retired();
    Tracked& t = g_features[h->Id];
    ++t.evaluates;
    if (t.feature < 0) {
        // Not seen at create: one of OptiScaler's own FSR / FidelityFX features (its inlined CreateFeature:
        // SuperSampling), or a feature made before this module was loaded (by what the call carries)
        HMODULE caller = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(__builtin_return_address(0)), &caller);
        t.feature = caller == g_opti ? kFeatureSuperSampling
                                     : unseen_feature([p](const char* n) { return get_resource(p, n) != nullptr; });
        log("[nr] OptiScaler feature %u first seen at an evaluate from %s: taken as %s", h->Id,
            caller == g_opti ? "OptiScaler's own input" : "the game (its create not seen; by what the call carries)",
            feature_name(t.feature));
    }
    if (t.feature == kFeatureFrameGeneration) {
        // DLSS-G's declared rate for the Present layers (present_path.hpp ObservePresentFrameGeneration): NGX counts the
        // generated frames (1 = 2x); an absent key or paused rendering declares nothing
        const uint32_t generated = get_uint(p, "DLSSG.MultiFrameCount");
        if (dlssg_back) {
            if (generated >= 1 && generated < 8 && get_uint(p, "DLSSG.NotRenderingGameFrames") == 0) {
                const D3D12_RESOURCE_DESC d = dlssg_back->GetDesc();
                g_present.declaration = {uint32_t(d.Width), d.Height, generated + 1, GetTickCount64(), g_present.presents};
            }
        }
        guard.unlock();
        if (dlssg_queue && capture_list) {
            ID3D12CommandQueue* exec_queue = pre.slot ? pre.slot->direct : nullptr;
            bool can_wait = pre.slot != nullptr;
            if (!exec_queue) {
                void* raw_q = nullptr;
                if (p->Get("DLSSG.CmdQueue", &raw_q) == NVSDK_NGX_Result_Success && raw_q) {
                    auto* q = static_cast<ID3D12CommandQueue*>(raw_q);
                    if (q->GetDesc().Type == capture_list->GetType()) {
                        ID3D12Device *qdev = nullptr, *bdev = nullptr;
                        if (SUCCEEDED(q->GetDevice(IID_PPV_ARGS(&qdev))) && qdev) {
                            if (SUCCEEDED(dlssg_back->GetDevice(IID_PPV_ARGS(&bdev))) && bdev &&
                                nr::pe::split::unwrap_d3d12_object(qdev) == nr::pe::split::unwrap_d3d12_object(bdev)) {
                                exec_queue = q;
                                can_wait = true;
                            }
                            if (bdev) bdev->Release();
                            qdev->Release();
                        }
                    }
                }
            }
            dlssg_layers(capture_list, dlssg_back, exec_queue ? exec_queue : dlssg_queue,
                         generated >= 1 && generated < 8 ? generated : 1u, can_wait);
        }
        if (!pre.submit()) {
            nr::asi::hudcap::dlssg_unfollowed(nr::frame_reuse::ngx_submit);
            return real_evaluate(cmd,h,p,callback);
        }
        swap.apply();
        const nr::asi::hudcap::DlssgHanded handed(swap.owns_inputs);
        return real_evaluate(cmd, h, p, callback);
    }
    if (t.feature != kFeatureSuperSampling && t.feature != kFeatureRayReconstruction) {
        guard.unlock();
        return real_evaluate(cmd, h, p, callback);
    }
    Frame f;
    const bool inputs_ready = read_frame(p, t, f);
    if (!inputs_ready) {
        cut_reuse_guides(g_present.sets,h->Id);
        if (!t.said) {
            t.said = true;
            log("[nr] OptiScaler feature %u: no colour, output, depth or motion vectors in its evaluate; NR does not run",
                h->Id);
        }
        guard.unlock();
        return real_evaluate(cmd, h, p, callback);
    }
    const std::shared_ptr<const Chain> chain = chain_now();
    match_layers(t, *chain);
    const States st = expected_states();
    ID3D12Device* device = nullptr;
    if (FAILED(cmd->GetDevice(IID_PPV_ARGS(&device))) || !device) {
        guard.unlock();
        return real_evaluate(cmd, h, p, callback);
    }
    struct Dev { ID3D12Device* d; ~Dev() { d->Release(); } } hold{device};
    menu_once(device);   // NR Control (above), if no swap chain of the game's was seen first
    ++g_fg_frames;   // a game frame (NR Control's frame-generation line)
    g_present.evaluate_ms = GetTickCount64();
    const bool renodx_only = std::all_of(chain->layers.begin(), chain->layers.end(), [](const Layer& l) {
        return l.cfg.processing == nr::pe::Processing::kRenoDX;
    });
    if (f.depth && renodx_only && nr::pe::screenshot::wants_final() && !g_present.wanted.load()) {
        // NR moves to the final picture until the screenshot has its pair (late_present); layers at Present take
        // the pair there (PresentShot)
        late_capture(cmd, device, f, st);
        guard.unlock();
        return real_evaluate(cmd, h, p, callback);
    }
    const bool nr_on = nr::dlssnr::frame_keys();

    // The layers by placement, in layer order. Before the upscaler with Ray Reconstruction too (RenoDX does not; players
    // found NR before it fine). A wilsjo2 layer: before only where its own conditions allow, and
    // with an output subrect away from the origin not at all.
    uint32_t w2_aw = 0, w2_ah = 0;
    const bool w2_before_ok = wilsjo2_before_ok(f, &w2_aw, &w2_ah);
    std::vector<const Layer*> before, after;
    bool before_renodx = false;
    // Layers at Present run there (present_layers) and nowhere else (never before / after the upscaler in its
    // place - the picture there differs too much). Here only their state when Present does not serve them: no Present
    // of the game's has reached them for a second since they were wanted (its swap chain not found), or Present cannot
    // serve this swap chain for their processing.
    bool any_present = false;
    for (const Layer& l : chain->layers) any_present |= present_layer(l);
    const uint64_t now_ms = GetTickCount64();
    if (!any_present) g_present.wanted_since_ms = 0;
    else if (!g_present.wanted_since_ms) g_present.wanted_since_ms = now_ms;
    const uint64_t served = g_present.served_ms.load();
    const bool alive = !any_present || now_ms - g_present.wanted_since_ms < 1000 ||
                       (served >= g_present.wanted_since_ms && now_ms - served < 1000);
    static bool said_no_present = false;
    if (!alive && !said_no_present) {
        const nr::control::Shared* ctrl = nr::pe::control::page();
        log("[nr] Present layers: no Present reached the layers for a second "
            "(top_seen=%llu, top_q=%llu, sys=%llu, entered=%llu, skip=0x%x, fg_active=%d, fg_held=%d, menu_seq=%u); "
            "they are skipped without changing placement",
            static_cast<unsigned long long>(g_present.top_seen.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_pacing.top_calls.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_present.sys_calls.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_present.presents),
            g_present.skip_mask.load(std::memory_order_relaxed),
            g_fg_proxy_active.load(std::memory_order_relaxed) ? 1 : 0,
            g_fg_proxy_held.load(std::memory_order_relaxed) ? 1 : 0,
            ctrl ? ctrl->menu_seq : 0u);
    }
    said_no_present = !alive;
    const bool at_present = alive && !g_present.unusable.load(), at_present_w2 = alive && !g_present.unusable_w2.load();
    nr::pe::control::LayerEvaluation layer_frame;
    bool present_wanted = false, present_takes = false;   // Present layers at all; some run at Present now
    for (const Layer& l : chain->layers) {
        if (refuse_reuse_placement(l)) continue;
        const bool wilsjo2 = l.cfg.processing == nr::pe::Processing::kWilsjo2;
        if (present_layer(l)) {
            present_wanted = true;
            if (wilsjo2 ? at_present_w2 : at_present) present_takes = true;
            else if (!alive) layer_note(l, 2, 3, "waits for a Present of the game's (its swap chain was not found)");
            else layer_note(l, 2, 3, "Present cannot serve this swap chain's colour format");
            continue;
        }
        if (!f.depth) { layer_note(l, l.cfg.placement == nr::pe::Placement::kBefore ? 1 : 0, 3, "the game did not supply depth"); continue; }
        if (wilsjo2 && (f.out_x || f.out_y)) {
            layer_note(l, 0, 3, "the output is a region away from the corner");
            continue;
        }
        const bool want_before = l.cfg.placement == nr::pe::Placement::kBefore;
        const bool b = want_before && (!wilsjo2 || w2_before_ok);
        (b ? before : after).push_back(&l);
        before_renodx |= b && !wilsjo2;
        const char* note = want_before && !b ? "after the upscaler: this frame does not allow before" : "";
        layer_note(l, b ? 1u : 0u, wilsjo2 && !nr_on ? 3u : 1u, wilsjo2 && !nr_on ? "NR is off (toggle key)" : note);
    }
    const nr::asi::Wilsjo2Frame wf = wilsjo2_frame(p, f, st);
    const uint32_t evaluated_feature = h->Id;
    const uint64_t previous_guide = g_present.serial;
    g_present.wanted = present_wanted;
    if (present_wanted) {
        bool depth_wanted = nr::pe::g_motion_without_depth_now.load() != 1 || chain->inspect.hold;
        for (const Layer& l : chain->layers)
            // (Passes (fast) Interleaved reads the depth itself - its anti-ghost's disocclusion test and vector
            // dilation - whatever the network does: without the copy those tests never ran at Present)
            // (NRFrameReuse needs it too: its rebuilt frames' surface tests and the uncovered places)
            depth_wanted |= present_layer(l) && (l.cfg.processing == nr::pe::Processing::kWilsjo2 ||
                                                 (renodx_layer(l) && l.cfg.renodx.values.passes_mode == 1u &&
                                                  l.cfg.renodx.values.fast_method == 0u) ||
                                                 (renodx_layer(l) && l.cfg.renodx.values.frame_reuse));
        capture_guides(cmd, device, f, st, wf, h->Id, depth_wanted);
    }

    const uint64_t captured_guide = g_present.serial;
    NVSDK_NGX_Result r;
    if (!before.empty()) {
        // The colour's region copied into a texture of our own, the layers on it in order, and that texture handed to
        // the upscaler in the colour's place (at base 0, in the colour's state); the game's colour is never written.
        // The region: the render region from the colour's base (RenoDX's), or for wilsjo2 layers alone their active
        // extent at origin 0.
        const uint32_t rx = before_renodx ? f.color_x : 0u, ry = before_renodx ? f.color_y : 0u;
        const uint32_t rw = before_renodx ? f.render_w : w2_aw, rh = before_renodx ? f.render_h : w2_ah;
        const D3D12_RESOURCE_DESC cdesc = f.color->GetDesc();
        const DXGI_FORMAT format = cdesc.Format;
        if (!rect_fits(rx, ry, rw, rh, cdesc.Width, cdesc.Height)) {
            skip_before_layers(before, nr_on, "the game's colour region lies outside its texture");
            guard.unlock();
            r = real_evaluate(cmd, h, p, callback);
            goto after_layers;
        }
        // The first layer, a RenoDX one, reads the game's colour where it is and stores its answer into the mirror
        // handed to the upscaler - no copy of the colour's region, no copy of the colour into the mirror, no copy of the
        // region back (three render-size copies; t.copy not needed). Where the region is the whole colour and nothing
        // reads the frame before that layer (no comparison, no held frame), on a device that takes it in place
        // (d12_reads_in_place). NR_BEFORE_DIRECT=0: as before.
        static const bool before_direct_off = [] { const char* e = std::getenv("NR_BEFORE_DIRECT"); return e && e[0] == '0'; }();
        size_t ia0 = 0, ib0 = 0;
        const bool before_direct = !before_direct_off && before.front()->cfg.processing == nr::pe::Processing::kRenoDX &&
            d12_reads_in_place(device) &&
            rx == 0 && ry == 0 && uint64_t(rw) == cdesc.Width && rh == cdesc.Height &&
            !inspect_span(chain->inspect, before, after.empty() && !present_takes, &ia0, &ib0) &&
            chosen_index(chain->inspect, before) < 0 && ensure_mirror(device, t.mirror, t.mirror_state, f.color, true);
        if (before_direct) {
            if (t.copy) release_resource(t.copy);   // (made for frames that went the other way)
            transition(cmd, f.color, st.color, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            transition(cmd, t.mirror, t.mirror_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            bool filled = false;
            const Frame live_frame = f; const States live_states = st; const auto live_wf = wf;
            for (size_t k = 0; k < before.size(); ++k) {
                Frame f = live_frame; States st = live_states; auto wf = live_wf;
                const Layer* l = before[k];
                if (k > 0 && !filled) {   // the first could not run: the colour copied in for the rest
                    transition(cmd, f.color, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    transition(cmd, t.mirror, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
                    cmd->CopyResource(t.mirror, f.color);
                    transition(cmd, t.mirror, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    transition(cmd, f.color, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    filled = true;
                }
                LayerState& ls = layer_state(t, *l);
                if (l->cfg.processing == nr::pe::Processing::kRenoDX) {
                    const bool ran = run_renodx(cmd, ls, *l, 1, f, t.mirror, rw, rh, st, k == 0 ? f.color : nullptr);
                    if (k == 0) filled = ran;
                } else if (nr_on) {
                    if (!ls.w2[1]) ls.w2[1] = nr::asi::wilsjo2_owner();
                    nr::pe::renodx_route::CallNetwork network(l->network);
                    nr::pe::renodx_route::CallLayer number(row_number(*l));
                    nr::asi::Wilsjo2Frame wr = wf;
                    wr.reset = wr.reset || hold_released(row_number(*l));
                    wr.out_w = f.out_w; wr.out_h = f.out_h;
                    nr::asi::wilsjo2_run(cmd, device, *ls.w2[1], wr, l->w2, t.mirror, rw, rh, true);
                }
            }
            transition(cmd, f.color, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, st.color);
            ID3D12Resource* handed = filled ? t.mirror : f.color;   // nothing ran: the game's own colour
            if (filled) {
                transition(cmd, t.mirror, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, st.color);
                t.mirror_state = st.color;
            } else {
                t.mirror_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            }
            guard.unlock();
            if (handed != f.color) { if (f.color_as_resource) p->Set(f.color_key, handed); else p->Set(f.color_key, static_cast<void*>(handed)); }
            if (tr) log("[nr] trace %d: the layers before the upscaler recorded; OptiScaler's evaluate next", tr);
            r = real_evaluate(cmd, h, p, callback);
            if (tr) log("[nr] trace %d: OptiScaler's evaluate returned %d", tr, int(r));
            if (handed != f.color) { if (f.color_as_resource) p->Set(f.color_key, f.color); else p->Set(f.color_key, static_cast<void*>(f.color)); }
            goto after_layers;
        }
        const DXGI_FORMAT copy_fmt = writable(format);
        // (a dynamic resolution) at the region's size until that size moves, then at the colour's allocation: one copy for
        // every region size (each one remade per size was kept 64 evaluates + 2 s); the layers are told the region's extent
        if (t.copy_w && (t.copy_w != rw || t.copy_h != rh) && !t.copy_drs) {
            t.copy_drs = true;
            log("[nr] the render size moves (a dynamic resolution): the colour's copy before the upscaler made for sizes up to "
                "%llux%u", (unsigned long long)std::max<uint64_t>(rw, cdesc.Width), std::max(rh, cdesc.Height));
        }
        t.copy_w = rw; t.copy_h = rh;
        const uint32_t copy_aw = t.copy_drs ? uint32_t(std::max<uint64_t>(rw, cdesc.Width)) : rw;
        const uint32_t copy_ah = t.copy_drs ? std::max(rh, cdesc.Height) : rh;
        if (!ensure_texture(device, t.copy, t.copy_state, copy_fmt, copy_aw, copy_ah)) {
            // the layers before the upscaler cannot run this frame: the upscaler and the layers after it still do
            // (0.0.7 ran its after-SR NR on its own)
            skip_before_layers(before, nr_on, "the colour could not be copied (see the log)");
            static bool said = false;
            if (!said) { said = true; log("[nr] the colour's copy could not be made; the layers before the upscaler skip such frames, the layers after it run"); }
            guard.unlock();
            r = real_evaluate(cmd, h, p, callback);
            goto after_layers;
        }
        transition(cmd, f.color, st.color, D3D12_RESOURCE_STATE_COPY_SOURCE);
        transition(cmd, t.copy, t.copy_state, D3D12_RESOURCE_STATE_COPY_DEST);
        copy_region(cmd, t.copy, 0, 0, f.color, rx, ry, rw, rh);
        transition(cmd, f.color, D3D12_RESOURCE_STATE_COPY_SOURCE, st.color);
        transition(cmd, t.copy, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        // [Inspect]: the final picture's comparison is here when nothing runs after the upscaler or at Present (the
        // comparison then goes through the upscaler); a chosen layer's wherever it runs
        size_t ia = 0, ib = 0;
        const bool inspect = inspect_span(chain->inspect, before, after.empty() && !present_takes, &ia, &ib) &&
                             inspect_format(copy_fmt);
        const long held = chosen_index(chain->inspect, before);
        const Frame live_frame = f; const States live_states = st; const auto live_wf = wf;
        for (size_t k = 0; k < before.size(); ++k) {
            Frame f = live_frame; States st = live_states; auto wf = live_wf;
            const Layer* l = before[k];
            if (long(k) == held) hold_frame(cmd, device, chain->inspect, t.hold, t.copy, row_number(*l));
            if (long(k) == held && chain->inspect.hold) hold_inputs(cmd, device, t.hold, f, st, wf);
            if (inspect && k == ia) inspect_copy(cmd, device, t.inspect_off, t.inspect_off_state, t.copy);
            LayerState& ls = layer_state(t, *l);
            if (l->cfg.processing == nr::pe::Processing::kRenoDX) {
                run_renodx(cmd, ls, *l, 1, f, t.copy, rw, rh, st);
            } else if (nr_on) {
                if (!ls.w2[1]) ls.w2[1] = nr::asi::wilsjo2_owner();
                nr::pe::renodx_route::CallNetwork network(l->network);
                nr::pe::renodx_route::CallLayer number(row_number(*l));
                nr::asi::Wilsjo2Frame wr = wf;
                wr.reset = wr.reset || hold_released(row_number(*l));
                wr.out_w = f.out_w; wr.out_h = f.out_h;
                nr::asi::wilsjo2_run(cmd, device, *ls.w2[1], wr, l->w2, t.copy, rw, rh, true);
            }
            if (inspect && k == ib)
                inspect_show(cmd, device, chain->inspect, t.inspect_off, t.inspect_off_state, t.inspect_on,
                             t.inspect_on_state, t.copy, rw, rh);
        }
        // Handed to the upscaler: the colour's mirror (its own size, format and flags), NR's answer copied into the
        // region at its own place, the subrect as the game gave it; without one, the region itself at base 0
        // (an sRGB colour: our copy is its UNORM twin - the same bytes read as other values - so only the mirror in the
        // colour's own format may go; without one the game's colour goes, this frame's layers before the upscaler lost)
        ID3D12Resource* copy = t.copy;
        bool moved = false;
        const bool srgb_colour = copy_fmt != format;
        if (ensure_mirror(device, t.mirror, t.mirror_state, f.color, !srgb_colour)) {
            const D3D12_RESOURCE_DESC cd = f.color->GetDesc();
            transition(cmd, f.color, st.color, D3D12_RESOURCE_STATE_COPY_SOURCE);
            transition(cmd, t.mirror, t.mirror_state, D3D12_RESOURCE_STATE_COPY_DEST);
            copy_region(cmd, t.mirror, 0, 0, f.color, 0, 0, uint32_t(cd.Width), cd.Height);
            transition(cmd, f.color, D3D12_RESOURCE_STATE_COPY_SOURCE, st.color);
            transition(cmd, t.copy, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            copy_region(cmd, t.mirror, rx, ry, t.copy, 0, 0, rw, rh);
            transition(cmd, t.copy, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            t.copy_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            transition(cmd, t.mirror, D3D12_RESOURCE_STATE_COPY_DEST, st.color);
            t.mirror_state = st.color;
            copy = t.mirror;
        } else if (srgb_colour) {
            copy = f.color;
            static bool said = false;
            if (!said) { said = true; log("[nr] the sRGB colour's mirror could not be made; the layers before the upscaler skip such frames, the layers after it run"); }
        } else {
            transition(cmd, t.copy, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, st.color);
            t.copy_state = st.color;
            moved = rx || ry;
        }
        guard.unlock();
        if (f.color_as_resource) p->Set(f.color_key, copy); else p->Set(f.color_key, static_cast<void*>(copy));
        if (moved) {
            p->Set("DLSS.Input.Color.Subrect.Base.X", 0u);
            p->Set("DLSS.Input.Color.Subrect.Base.Y", 0u);
        }
        if (tr) log("[nr] trace %d: the layers before the upscaler recorded; OptiScaler's evaluate next", tr);
        r = real_evaluate(cmd, h, p, callback);
        if (tr) log("[nr] trace %d: OptiScaler's evaluate returned %d", tr, int(r));
        if (f.color_as_resource) p->Set(f.color_key, f.color); else p->Set(f.color_key, static_cast<void*>(f.color));
        if (moved) {
            p->Set("DLSS.Input.Color.Subrect.Base.X", f.color_x);
            p->Set("DLSS.Input.Color.Subrect.Base.Y", f.color_y);
        }
    } else {
        guard.unlock();
        if (tr) log("[nr] trace %d: no layer before the upscaler; OptiScaler's evaluate next", tr);
        r = real_evaluate(cmd, h, p, callback);
        if (tr) log("[nr] trace %d: OptiScaler's evaluate returned %d", tr, int(r));
    }
after_layers:
    if (present_wanted && (captured_guide != previous_guide || r != NVSDK_NGX_Result_Success)) {
        guard.lock();
        finish_guides(g_present, evaluated_feature, captured_guide, r == NVSDK_NGX_Result_Success);
    }
    if (r != NVSDK_NGX_Result_Success) return r;
    if (after.empty()) { if (tr) log("[nr] trace %d: back to the game", tr); return r; }

    // After the upscaler: the layers on its output, in place, on the same command list.
    if (!guard.owns_lock()) guard.lock();
    const auto it = g_features.find(evaluated_feature);   // released meanwhile on another thread: nothing to run on
    if (it == g_features.end()) return r;
    Tracked& t2 = it->second;
    match_layers(t2, *chain);
    const D3D12_RESOURCE_DESC od = f.output->GetDesc();
    const bool whole = !f.out_x && !f.out_y && od.Width == f.out_w && od.Height == f.out_h;
    // the processing reads and writes the output where it is; an output it cannot (an sRGB format, no unordered access,
    // or denied as a shader resource) goes through a writable copy of our own and back, as 0.0.7's fork did with its
    // own intermediate
    const DXGI_FORMAT out_fmt = writable(od.Format);
    const bool in_place = out_fmt == od.Format &&
                          (od.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) &&
                          !(od.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
    transition(cmd, f.output, st.output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    // [Inspect]: the layers compared here, the output taken before the first of them and shown after the last
    size_t ia = 0, ib = 0;
    const bool inspect = inspect_span(chain->inspect, after, !present_takes, &ia, &ib) &&
                         inspect_format(od.Format);
    const long held = chosen_index(chain->inspect, after);
    const Frame live_frame = f; const States live_states = st; const auto live_wf = wf;
    for (size_t k = 0; k < after.size(); ++k) {
            Frame f = live_frame; States st = live_states; auto wf = live_wf;
        const Layer* l = after[k];
        if (long(k) == held) hold_frame(cmd, device, chain->inspect, t2.hold, f.output, row_number(*l));
            if (long(k) == held && chain->inspect.hold) hold_inputs(cmd, device, t2.hold, f, st, wf);
        if (inspect && k == ia) inspect_copy(cmd, device, t2.inspect_off, t2.inspect_off_state, f.output);
        [&] {
        LayerState& ls = layer_state(t2, *l);
        if (l->cfg.processing == nr::pe::Processing::kWilsjo2) {
            // on the whole output resource (the native extent)
            if (!nr_on) return;
            if (!ls.w2[0]) ls.w2[0] = nr::asi::wilsjo2_owner();
            nr::pe::renodx_route::CallNetwork network(l->network);
            nr::pe::renodx_route::CallLayer number(row_number(*l));
            nr::asi::Wilsjo2Frame wr = wf;
            wr.reset = wr.reset || hold_released(row_number(*l));
            if (in_place) {
                nr::asi::wilsjo2_run(cmd, device, *ls.w2[0], wr, l->w2, f.output, uint32_t(od.Width), od.Height, false);
            } else if (ensure_texture(device, t2.out_copy, t2.out_copy_state, out_fmt, uint32_t(od.Width), od.Height)) {
                static bool said = false;
                if (!said) { said = true; log("[nr] wilsjo2 after the upscaler: the output cannot be read and written in place (flags 0x%X); through a copy", unsigned(od.Flags)); }
                transition(cmd, f.output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                transition(cmd, t2.out_copy, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
                copy_region(cmd, t2.out_copy, 0, 0, f.output, 0, 0, uint32_t(od.Width), od.Height);
                transition(cmd, t2.out_copy, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                nr::asi::wilsjo2_run(cmd, device, *ls.w2[0], wr, l->w2, t2.out_copy, uint32_t(od.Width), od.Height, false);
                transition(cmd, t2.out_copy, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                transition(cmd, f.output, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
                copy_region(cmd, f.output, 0, 0, t2.out_copy, 0, 0, uint32_t(od.Width), od.Height);
                transition(cmd, f.output, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                transition(cmd, t2.out_copy, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            } else {
                copy_refused(*l, od.Format, uint32_t(od.Width), od.Height);
            }
        } else if (whole && in_place) {
            run_renodx(cmd, ls, *l, 0, f, f.output, f.out_w, f.out_h, st);
        } else if (ensure_texture(device, t2.out_copy, t2.out_copy_state, out_fmt, f.out_w, f.out_h)) {
            // An output subrect, or an output it cannot write in place: its region out, NR, and back
            transition(cmd, f.output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            transition(cmd, t2.out_copy, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
            copy_region(cmd, t2.out_copy, 0, 0, f.output, f.out_x, f.out_y, f.out_w, f.out_h);
            transition(cmd, t2.out_copy, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            run_renodx(cmd, ls, *l, 0, f, t2.out_copy, f.out_w, f.out_h, st);
            transition(cmd, t2.out_copy, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            transition(cmd, f.output, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
            copy_region(cmd, f.output, f.out_x, f.out_y, t2.out_copy, 0, 0, f.out_w, f.out_h);
            transition(cmd, f.output, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            transition(cmd, t2.out_copy, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        } else {
            copy_refused(*l, od.Format, f.out_w, f.out_h);
        }
        }();
        if (inspect && k == ib)
            inspect_show(cmd, device, chain->inspect, t2.inspect_off, t2.inspect_off_state, t2.inspect_on,
                         t2.inspect_on_state, f.output);
    }
    transition(cmd, f.output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, st.output);
    if (tr) log("[nr] trace %d: the layers after the upscaler recorded; back to the game", tr);
    return r;
}

// ---- the game's Vulkan devices: the int4 network's extensions, and what a Vulkan game's NR needs to know -----------
// winevulkan's vkGetInstanceProcAddr wrapped: the game's (or vkd3d-proton's / DXVK's) vkCreateDevice goes through
// hk_create_device, which adds VK_KHR_pipeline_binary and VK_KHR_maintenance5 for the int4 network (DLSSNR_INT4 not 0)
// and records every device made (its instance, physical device and queue families) for the Vulkan route below.
struct SeenDevice {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    std::vector<uint32_t> families;
    std::vector<uint32_t> counts;   // queues made of each family (as `families`)
    bool present_fences = false;
    bool translator = false;   // made by vkd3d-proton or DXVK (a D3D device's, e.g. OptiScaler's own D3D12 one)
};
// Module whose NVSDK_NGX_VULKAN_Init* call we saw directly (fallback for older RTX Remix without remixapi exports).
std::atomic<HMODULE> g_ngx_vk_client{nullptr};
// Fast export check so RTX Remix's Vulkan-backed d3d9.dll (which exposes remixapi_*) is recognized at device creation
// and frame 0 without ever relaxing ordinary DXVK d3d9.dll / translator blocking.
bool is_rtx_remix_module(HMODULE m) {
    if (!m) return false;
    return GetProcAddress(m, "remixapi_InitializeLibrary") != nullptr ||
           GetProcAddress(m, "writeRemixCategoriesSchemaUsda") != nullptr ||
           GetProcAddress(m, "remixinternal_GetNrcStatus") != nullptr ||
           GetProcAddress(m, "RtxSentryShutdown") != nullptr;
}
bool is_vulkan_ngx_engine(HMODULE m) {
    if (!m) return false;
    const HMODULE client = g_ngx_vk_client.load(std::memory_order_acquire);
    return (client && m == client) || is_rtx_remix_module(m);
}
bool is_translator_module(HMODULE m) {
    // (never OptiScaler - also when it is installed as dxgi.dll - nor this module: their hooks pass others' calls on)
    if (!m || m == g_opti || m == g_self || is_vulkan_ngx_engine(m)) return false;
    // by its own file name (GetModuleHandleW of a name finds the first module of that name: OptiScaler's, as dxgi.dll)
    wchar_t path[MAX_PATH * 4]{};
    const DWORD len = GetModuleFileNameW(m, path, DWORD(std::size(path)));
    if (len == 0 || len >= std::size(path)) return false;
    const wchar_t* base = path;
    for (const wchar_t* c = path; *c; ++c)
        if (*c == L'\\' || *c == L'/') base = c + 1;
    for (const wchar_t* name : {L"d3d12core.dll", L"d3d12.dll", L"d3d11.dll", L"dxgi.dll", L"d3d10core.dll", L"d3d9.dll"})
        if (_wcsicmp(base, name) == 0) return true;
    return false;
}
// A module whose hooks may sit between a translator and us: this one, OptiScaler, OpenRR.
bool is_peer_or_wrapper_module(HMODULE m) {
    if (!m) return false;
    if (m == g_self || m == g_opti) return true;
    wchar_t path[MAX_PATH * 4]{};
    const DWORD len = GetModuleFileNameW(m, path, DWORD(std::size(path)));
    if (len == 0 || len >= std::size(path)) return false;
    const wchar_t* base = path;
    for (const wchar_t* c = path; *c; ++c)
        if (*c == L'\\' || *c == L'/') base = c + 1;
    return _wcsnicmp(base, L"openrr-amd", 10) == 0 || _wcsnicmp(base, L"otterrr", 7) == 0;
}
// The Vulkan loader's modules a call passes on its way (vulkan-1.dll, winevulkan.dll; by their own file names): skipped
// in in_translator's walk.
bool is_vulkan_loader_module(HMODULE m) {
    wchar_t path[MAX_PATH * 4]{};
    const DWORD len = m ? GetModuleFileNameW(m, path, DWORD(std::size(path))) : 0;
    if (len == 0 || len >= std::size(path)) return false;
    const wchar_t* base = path;
    for (const wchar_t* c = path; *c; ++c)
        if (*c == L'\\' || *c == L'/') base = c + 1;
    return _wcsicmp(base, L"vulkan-1.dll") == 0 || _wcsicmp(base, L"winevulkan.dll") == 0;
}
// Whether `address` (a vkCreateDevice caller) is in vkd3d-proton's or DXVK's modules. A call can come through OptiScaler's
// hook (it hands out its vkCreateDevice through vkGetInstanceProcAddr and passes the game's call on - it makes no device
// of its own), OpenRR's or ours: then the first caller up the stack that is none of those, nor the Vulkan loader, decides.
bool in_translator(void* address) {
    HMODULE m = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(address), &m) || !m)
        return false;
    if (is_translator_module(m)) return true;
    if (!is_peer_or_wrapper_module(m) && !is_vulkan_loader_module(m)) return false;
    void* frames[16]{};
    const USHORT count = RtlCaptureStackBackTrace(1, 16, frames, nullptr);
    for (USHORT i = 0; i < count; ++i) {
        HMODULE fm = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                reinterpret_cast<LPCWSTR>(frames[i]), &fm) || !fm)
            continue;
        if (is_peer_or_wrapper_module(fm) || is_vulkan_loader_module(fm)) continue;
        return is_translator_module(fm);
    }
    return false;
}
std::mutex g_devices_lock;
std::vector<SeenDevice> g_devices;                       // the devices made, oldest first
// OpenRR's own Vulkan instances (application name "openrr...") and what they make: not the game's - no network
// features added, their queues not recorded, nothing of NR's on them (g_devices_lock; g_internal_any: one was ever made).
std::unordered_set<VkInstance> g_internal_instances;
std::unordered_map<VkPhysicalDevice, VkInstance> g_internal_physical_instance;
std::unordered_set<VkDevice> g_internal_devices;
std::atomic<bool> g_internal_any{false};
bool is_internal_vk_app(const VkInstanceCreateInfo* ci) {
    return ci && ci->pApplicationInfo && ci->pApplicationInfo->pApplicationName &&
           (_strnicmp(ci->pApplicationInfo->pApplicationName, "openrr", 6) == 0 ||
            _strnicmp(ci->pApplicationInfo->pApplicationName, "otterrr", 7) == 0 ||
            _strnicmp(ci->pApplicationInfo->pApplicationName, "dlssnr-amd", 10) == 0);
}
// The device NGX's Vulkan init was given (OptiScaler's NVSDK_NGX_VULKAN_Init forms): the device of a game
// whose vkCreateDevice ran before this module was loaded (0.0.7 took its device from there) - g_devices_lock
SeenDevice g_ngx_vk;
// NR_TEST_DEVICE_UNSEEN=1 (tests): the game's vkCreateDevice taken as not seen - the route's device and the present
// queue's family looked up as for a device made before this module was loaded
bool test_device_unseen() {
    static const bool on = [] { const char* e = std::getenv("NR_TEST_DEVICE_UNSEEN"); return e && e[0] == '1'; }();
    return on;
}
// NGX's Vulkan init: the instance, physical device and device the game gives NGX, kept for a device whose creation was
// not seen (the first five / seven parameters are the same in every SDK's form; the rest passed through as they are).
using PFN_VkInit = NVSDK_NGX_Result(NR_NGX_MSABI*)(unsigned long long, const wchar_t*, VkInstance, VkPhysicalDevice, VkDevice,
                                                   uintptr_t, uintptr_t, uintptr_t, uintptr_t);
using PFN_VkInitProject = NVSDK_NGX_Result(NR_NGX_MSABI*)(const char*, int, const char*, const wchar_t*, VkInstance,
                                                          VkPhysicalDevice, VkDevice, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
// [0] NVSDK_NGX_VULKAN_Init, [1] _Init_Ext, [2] _Init_Ext2 (where OptiScaler's other forms end up); project forms:
// [0] _Init_ProjectID, [1] _Init_ProjectID_Ext. (10-27: the hook named "_Init_with_ProjectID", an export no NGX has -
// the chaos / fallback gate NR_TEST_DEVICE_UNSEEN found NR not running.)
PFN_VkInit real_vk_init[3] = {};
PFN_VkInitProject real_vk_init_project[2] = {};
// A module that is not the game when it calls NGX's Vulkan Init: a peer or wrapper, the loader, Streamline / NGX /
// XeSS / FidelityFX middleware, a translation layer or the system's D3D modules (sl.common.dll calls it in BG3).
bool is_ngx_vk_middleware(HMODULE m) {
    if (!m || is_peer_or_wrapper_module(m) || is_vulkan_loader_module(m)) return true;
    wchar_t path[MAX_PATH * 4]{};
    const DWORD len = GetModuleFileNameW(m, path, DWORD(std::size(path)));
    if (len == 0 || len >= std::size(path)) return false;
    std::wstring name(path, len);
    if (const size_t slash = name.find_last_of(L"\\/"); slash != std::wstring::npos) name = name.substr(slash + 1);
    for (wchar_t& c : name) c = wchar_t(std::towlower(c));
    for (const wchar_t* prefix : {L"sl.", L"nvngx", L"_nvngx", L"libxess", L"ffx_", L"amd_fidelityfx", L"dxvk", L"vkd3d"})
        if (name.rfind(prefix, 0) == 0) return true;
    if (name.find(L"fidelityfx") != std::wstring::npos) return true;
    for (const wchar_t* exact : {L"dxgi.dll", L"d3d10.dll", L"d3d10_1.dll", L"d3d10core.dll", L"d3d11.dll", L"d3d12.dll", L"d3d12core.dll"})
        if (name == exact) return true;
    return false;
}
void note_ngx_vk(VkInstance instance, VkPhysicalDevice physical, VkDevice device, void* caller = nullptr) {
    if (!instance || !physical || !device) return;
    if (caller) {
        HMODULE cm = nullptr;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(caller), &cm) &&
            cm && !is_ngx_vk_middleware(cm))
            g_ngx_vk_client.store(cm, std::memory_order_release);
    }
    std::lock_guard<std::mutex> guard(g_devices_lock);
    g_ngx_vk.instance = instance; g_ngx_vk.physical = physical; g_ngx_vk.device = device;
}
template <int K>
NVSDK_NGX_Result NR_NGX_MSABI hk_vk_init(unsigned long long app, const wchar_t* path, VkInstance instance, VkPhysicalDevice physical,
                                        VkDevice device, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d) {
    note_ngx_vk(instance, physical, device, __builtin_return_address(0));
    return real_vk_init[K](app, path, instance, physical, device, a, b, c, d);
}
template <int K>
NVSDK_NGX_Result NR_NGX_MSABI hk_vk_init_project(const char* project, int engine, const char* version, const wchar_t* path,
                                                VkInstance instance, VkPhysicalDevice physical, VkDevice device, uintptr_t a,
                                                uintptr_t b, uintptr_t c, uintptr_t d) {
    g_ngx_engine.store(engine);
    note_ngx_vk(instance, physical, device, __builtin_return_address(0));
    return real_vk_init_project[K](project, engine, version, path, instance, physical, device, a, b, c, d);
}

std::atomic<VkInstance> g_create_instance{VK_NULL_HANDLE};   // the instance vkCreateDevice was last asked of
PFN_vkGetInstanceProcAddr real_gipa = nullptr;
std::atomic<PFN_vkCreateDevice> g_next_create_device{nullptr};
PFN_vkEnumerateDeviceExtensionProperties g_enumerate = nullptr;
PFN_vkGetPhysicalDeviceFeatures2 g_features2 = nullptr;

bool int4_wanted() {
    const char* e = std::getenv("DLSSNR_INT4");
    return !(e && e[0] == '0' && !e[1]);
}

// A native Vulkan game calls winevulkan.dll's exported vkCreateDevice (through vulkan-1.dll) rather than asking
// vkGetInstanceProcAddr: that export is detoured too, its instance found from the physical device
// (vkEnumeratePhysicalDevices' export detoured, which instance listed it). A call that came through the wrapped
// pointer and reaches the export goes straight on (t_in_create / t_in_create_instance / t_in_destroy_instance /
// t_in_enum_phys).
PFN_vkCreateInstance real_export_create_instance = nullptr;
PFN_vkDestroyInstance real_export_destroy_instance = nullptr;
PFN_vkCreateDevice real_export_create = nullptr;
PFN_vkEnumeratePhysicalDevices real_enumerate_physical = nullptr;
PFN_vkCreateWin32SurfaceKHR real_export_create_win32_surface = nullptr;
PFN_vkDestroySurfaceKHR real_export_destroy_surface = nullptr;
std::atomic<PFN_vkCreateInstance> g_next_create_instance{nullptr};
std::atomic<PFN_vkDestroyInstance> g_next_destroy_instance{nullptr};
std::atomic<PFN_vkEnumeratePhysicalDevices> g_next_enum_phys{nullptr};
std::atomic<PFN_vkCreateWin32SurfaceKHR> g_next_create_win32_surface{nullptr};
std::atomic<PFN_vkDestroySurfaceKHR> g_next_destroy_surface{nullptr};
std::unordered_map<VkPhysicalDevice, VkInstance> g_physical_instance;   // g_devices_lock
std::unordered_map<VkInstance, PFN_vkDestroyInstance> g_instance_destroy_procs;   // g_devices_lock
std::unordered_map<VkInstance, PFN_vkEnumeratePhysicalDevices> g_instance_enum_phys_procs;   // g_devices_lock
std::unordered_map<VkInstance, PFN_vkCreateDevice> g_internal_create_device_procs;   // OpenRR's instances' (g_devices_lock)
struct SurfaceRec { VkInstance instance = VK_NULL_HANDLE; HWND hwnd = nullptr; };
std::mutex g_surfaces_lock;
std::unordered_map<VkSurfaceKHR, SurfaceRec> g_surface_windows;   // g_surfaces_lock
std::unordered_map<VkInstance, PFN_vkCreateWin32SurfaceKHR> g_instance_create_win32_surface_procs;   // g_surfaces_lock
std::unordered_map<VkInstance, PFN_vkDestroySurfaceKHR> g_instance_destroy_surface_procs;   // g_surfaces_lock
std::unordered_map<VkInstance, PFN_vkCreateWin32SurfaceKHR> g_layer_create_win32_surface_procs;   // g_surfaces_lock
std::unordered_map<VkInstance, PFN_vkDestroySurfaceKHR> g_layer_destroy_surface_procs;   // g_surfaces_lock
thread_local int t_in_create = 0;
thread_local int t_in_create_instance = 0;
thread_local int t_in_destroy_instance = 0;
thread_local int t_in_enum_phys = 0;
thread_local int t_in_create_win32_surface = 0;
thread_local int t_in_destroy_surface = 0;
std::atomic<PFN_vkCreateDevice> g_layer_next_create_device{nullptr};
std::atomic<VkInstance> g_layer_create_instance{VK_NULL_HANDLE};

void hook_native_vk_device_procs(VkDevice device);
VKAPI_ATTR VkResult VKAPI_CALL nr_layer_create_instance(const VkInstanceCreateInfo* ci,
                                                        const VkAllocationCallbacks* a, VkInstance* out);
VKAPI_ATTR void VKAPI_CALL nr_layer_destroy_instance(VkInstance instance, const VkAllocationCallbacks* a);

bool is_internal_vk_instance(VkInstance instance) {
    if (!instance || !g_internal_any.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> guard(g_devices_lock);
    return g_internal_instances.count(instance) != 0;
}
bool is_internal_vk_device(VkDevice device) {
    if (!device || !g_internal_any.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> guard(g_devices_lock);
    return g_internal_devices.count(device) != 0;
}
// An instance going: true when it was one of OpenRR's (its records dropped)
bool forget_internal_instance(VkInstance instance) {
    if (!instance || !g_internal_any.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> guard(g_devices_lock);
    if (g_internal_instances.erase(instance) == 0) return false;
    g_instance_destroy_procs.erase(instance);
    g_instance_enum_phys_procs.erase(instance);
    g_internal_create_device_procs.erase(instance);
    for (auto it = g_internal_physical_instance.begin(); it != g_internal_physical_instance.end();)
        if (it->second == instance) it = g_internal_physical_instance.erase(it);
        else ++it;
    return true;
}

void forget_asi_instance(VkInstance instance) {
    if (!instance) return;
    nr::pe::vkdevice::forget_instance(instance);
    VkInstance expected = instance;
    g_create_instance.compare_exchange_strong(expected, VK_NULL_HANDLE, std::memory_order_acq_rel);
    VkInstance layer_expected = instance;
    g_layer_create_instance.compare_exchange_strong(layer_expected, VK_NULL_HANDLE, std::memory_order_acq_rel);
    {
        std::lock_guard<std::mutex> guard(g_devices_lock);
        g_instance_destroy_procs.erase(instance);
        g_instance_enum_phys_procs.erase(instance);
        for (auto it = g_physical_instance.begin(); it != g_physical_instance.end();)
            if (it->second == instance) it = g_physical_instance.erase(it);
            else ++it;
    }
    {
        std::lock_guard<std::mutex> guard(g_surfaces_lock);
        g_instance_create_win32_surface_procs.erase(instance);
        g_instance_destroy_surface_procs.erase(instance);
        g_layer_create_win32_surface_procs.erase(instance);
        g_layer_destroy_surface_procs.erase(instance);
        for (auto it = g_surface_windows.begin(); it != g_surface_windows.end();)
            if (it->second.instance == instance) it = g_surface_windows.erase(it);
            else ++it;
    }
}

VkResult create_device(PFN_vkCreateDevice create, VkInstance instance, VkPhysicalDevice phys, const VkDeviceCreateInfo* ci,
                       const VkAllocationCallbacks* a, VkDevice* out, void* caller) {
    nr::pe::watchdog::Phase phase("the game's vkCreateDevice (the network's features)");
    struct Inside { Inside() { ++t_in_create; } ~Inside() { --t_in_create; } } inside;
    // The bridge's own device (nr_pe_bridge.hpp) is not the game's: passed straight through, unrecorded.
    if (nr::pe::bridge::creating_device()) return create(phys, ci, a, out);
    if (g_internal_any.load(std::memory_order_acquire)) {   // OpenRR's own device: passed straight through, kept apart
        bool internal = false;
        {
            std::lock_guard<std::mutex> guard(g_devices_lock);
            internal = (instance && g_internal_instances.count(instance) != 0) ||
                       (phys && g_internal_physical_instance.count(phys) != 0);
        }
        if (internal) {
            const VkResult r = create(phys, ci, a, out);
            if (r == VK_SUCCESS && out && *out) {
                std::lock_guard<std::mutex> guard(g_devices_lock);
                g_internal_devices.insert(*out);
            }
            return r;
        }
    }
    if (instance && phys) {
        bool known = false;
        {
            std::lock_guard<std::mutex> guard(g_devices_lock);
            known = g_physical_instance.find(phys) != g_physical_instance.end();
            if (!known) g_physical_instance[phys] = instance;
        }
        if (!known) nr::pe::vkdevice::note_physical_devices(instance, 1, &phys);
    }
    // The network's extensions and features (cooperative matrices, FP8, the explicit workgroup memory layout) and ACO
    // Mode's pipeline binaries: the AMD Windows driver wants them enabled on the device the network runs on.
    bool added = false;
    const VkResult r = nr::pe::vkdevice::create_with_network(create, phys, ci, a, out, &added);
    const VkDeviceCreateInfo& patched = *ci;
    log("[nr] the game's vkCreateDevice returned %d", int(r));
    if (r == VK_SUCCESS && out && *out) {
        SeenDevice d;
        d.physical = phys;
        d.device = *out;
        d.translator = in_translator(caller);
        log("[nr] the game's vkCreateDevice: %s", d.translator ? "a D3D translator's device (vkd3d-proton / DXVK)"
                                                               : "a device of the game's own");
        bool maintenance = false;
        for (uint32_t i = 0; i < patched.enabledExtensionCount; ++i)
            maintenance |= !std::strcmp(patched.ppEnabledExtensionNames[i], VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME) ||
                           !std::strcmp(patched.ppEnabledExtensionNames[i], VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME);
        for (auto* p = static_cast<const VkBaseInStructure*>(patched.pNext); p; p = p->pNext)
            if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT)
                d.present_fences = maintenance && reinterpret_cast<const VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT*>(p)->swapchainMaintenance1;

        for (uint32_t i = 0; i < ci->queueCreateInfoCount; ++i) {
            d.families.push_back(ci->pQueueCreateInfos[i].queueFamilyIndex);
            d.counts.push_back(ci->pQueueCreateInfos[i].queueCount);
        }
        nr::asi::hudcap::vk_device(*out, d.translator);   // HUD FIX's capture: its creations followed (not a translator's)
        const bool native = !d.translator;
        VkInstance layer_inst = VK_NULL_HANDLE;
        {
            std::lock_guard<std::mutex> lg(g_layer_instances_lock);
            layer_inst = g_layer_last_instance;
        }
        {
            std::lock_guard<std::mutex> guard(g_devices_lock);
            g_internal_devices.erase(*out);   // (a handle one of OpenRR's devices had)
            // the instance that listed this physical device (vkEnumeratePhysicalDevices), else the one the wrapped
            // vkGetInstanceProcAddr was last asked of, else our layer's instance
            const auto it = g_physical_instance.find(phys);
            VkInstance resolved = it != g_physical_instance.end() ? it->second : instance;
            if (!resolved) resolved = g_create_instance.load(std::memory_order_relaxed);
            if (!resolved) resolved = g_layer_create_instance.load(std::memory_order_relaxed);
            if (!resolved) resolved = layer_inst;
            d.instance = resolved;
            g_devices.push_back(std::move(d));
        }
        if (native) hook_native_vk_device_procs(*out);
    }
    return r;
}

VKAPI_ATTR VkResult VKAPI_CALL hk_create_device(VkPhysicalDevice phys, const VkDeviceCreateInfo* ci,
                                                const VkAllocationCallbacks* a, VkDevice* out) {
    PFN_vkCreateDevice next = g_next_create_device.load();
    if (t_in_create) return next ? next(phys, ci, a, out) : VK_ERROR_INITIALIZATION_FAILED;
    return create_device(next, g_create_instance.load(), phys, ci, a, out, __builtin_return_address(0));
}
VKAPI_ATTR VkResult VKAPI_CALL hk_layer_create_device(VkPhysicalDevice phys, const VkDeviceCreateInfo* ci,
                                                      const VkAllocationCallbacks* a, VkDevice* out) {
    PFN_vkCreateDevice next = g_layer_next_create_device.load(std::memory_order_acquire);
    if (!next) return VK_ERROR_INITIALIZATION_FAILED;
    if (t_in_create) return next(phys, ci, a, out);
    return create_device(next, g_layer_create_instance.load(std::memory_order_relaxed), phys, ci, a, out,
                         __builtin_return_address(0));
}
VKAPI_ATTR VkResult VKAPI_CALL hk_export_create_device(VkPhysicalDevice phys, const VkDeviceCreateInfo* ci,
                                                       const VkAllocationCallbacks* a, VkDevice* out) {
    if (t_in_create) return real_export_create(phys, ci, a, out);
    return create_device(real_export_create, VK_NULL_HANDLE, phys, ci, a, out, __builtin_return_address(0));
}
// vkCreateDevice as an OpenRR instance's vkGetInstanceProcAddr hands it out (hk_gipa): straight on, the device kept apart.
VKAPI_ATTR VkResult VKAPI_CALL hk_internal_create_device(VkPhysicalDevice phys, const VkDeviceCreateInfo* ci,
                                                         const VkAllocationCallbacks* a, VkDevice* out) {
    PFN_vkCreateDevice next = nullptr;
    {
        std::lock_guard<std::mutex> guard(g_devices_lock);
        if (phys)
            if (const auto pit = g_internal_physical_instance.find(phys); pit != g_internal_physical_instance.end())
                if (const auto cit = g_internal_create_device_procs.find(pit->second); cit != g_internal_create_device_procs.end())
                    next = cit->second;
        if (!next && g_internal_create_device_procs.size() == 1) next = g_internal_create_device_procs.begin()->second;
    }
    if (!next) next = real_export_create;
    if (!next) return VK_ERROR_INITIALIZATION_FAILED;
    struct Inside { Inside() { ++t_in_create; } ~Inside() { --t_in_create; } } inside;
    const VkResult r = next(phys, ci, a, out);
    if (r == VK_SUCCESS && out && *out) {
        std::lock_guard<std::mutex> guard(g_devices_lock);
        g_internal_devices.insert(*out);
    }
    return r;
}
bool is_own_create_device(PFN_vkVoidFunction f) {   // (a GetInstanceProcAddr answer that is ours: never stored as the next)
    return f == reinterpret_cast<PFN_vkVoidFunction>(&hk_create_device) ||
           f == reinterpret_cast<PFN_vkVoidFunction>(&hk_layer_create_device) ||
           f == reinterpret_cast<PFN_vkVoidFunction>(&hk_export_create_device) ||
           f == reinterpret_cast<PFN_vkVoidFunction>(&hk_internal_create_device);
}
// The game's vkDestroyDevice (winevulkan's export, detoured beside vkCreateDevice): the device leaves the record, and
// when NR's Vulkan route runs on it everything of ours on it goes first, while it is still there (vk_route_teardown).
void vk_route_teardown(VkDevice device);
void end_receipts(VkDevice device);
PFN_vkDestroyDevice real_destroy_device = nullptr;
std::atomic<bool> g_destroy_hooked{false};
void forget_queues(VkDevice device);   // the game's queue records (below, with their hooks)
namespace pace { void forget_device(VkDevice device); }
VKAPI_ATTR void VKAPI_CALL hk_destroy_device(VkDevice device, const VkAllocationCallbacks* a) {
    if (device && g_internal_any.load(std::memory_order_acquire)) {   // OpenRR's own device: nothing of NR's was on it
        bool internal = false;
        {
            std::lock_guard<std::mutex> guard(g_devices_lock);
            internal = g_internal_devices.erase(device) != 0;
        }
        if (internal) {
            nr::pe::vkdevice::forget_device(device);
            real_destroy_device(device, a);
            return;
        }
    }
    if (device) {
        pace::forget_device(device);
        nr::pe::menu::vulkan_forget(device);
        vk_route_teardown(device);
        forget_queues(device);
        nr::pe::vkdevice::forget_device(device);
        std::lock_guard<std::mutex> guard(g_devices_lock);
        g_devices.erase(std::remove_if(g_devices.begin(), g_devices.end(), [device](const SeenDevice& d) { return d.device == device; }),
                        g_devices.end());
    }
    end_receipts(device);
    real_destroy_device(device, a);
}

VkResult create_instance_common(PFN_vkCreateInstance create, const VkInstanceCreateInfo* ci,
                                const VkAllocationCallbacks* a, VkInstance* out) {
    struct Inside { Inside() { ++t_in_create_instance; } ~Inside() { --t_in_create_instance; } } inside;
    const VkResult r = create(ci, a, out);
    if (r == VK_SUCCESS && out && *out && !nr::pe::bridge::creating_device()) {
        if (is_internal_vk_app(ci)) {   // one of OpenRR's
            {
                std::lock_guard<std::mutex> guard(g_devices_lock);
                g_internal_instances.insert(*out);
                g_internal_any.store(true, std::memory_order_release);
            }
            static std::atomic<bool> said{false};
            if (!said.exchange(true))
                log("[nr] OpenRR's own Vulkan instance (%s): kept apart - its devices are not the game's",
                    ci->pApplicationInfo->pApplicationName);
        } else {
            if (g_internal_any.load(std::memory_order_acquire)) {   // (a handle one of OpenRR's instances had)
                std::lock_guard<std::mutex> guard(g_devices_lock);
                g_internal_instances.erase(*out);
            }
            nr::pe::vkdevice::note_instance(*out, ci);
        }
    }
    return r;
}

VKAPI_ATTR VkResult VKAPI_CALL hk_export_create_instance(const VkInstanceCreateInfo* ci,
                                                         const VkAllocationCallbacks* a, VkInstance* out) {
    if (t_in_create_instance) return real_export_create_instance(ci, a, out);
    return create_instance_common(real_export_create_instance, ci, a, out);
}

VKAPI_ATTR VkResult VKAPI_CALL hk_gipa_create_instance(const VkInstanceCreateInfo* ci,
                                                       const VkAllocationCallbacks* a, VkInstance* out) {
    PFN_vkCreateInstance next = g_next_create_instance.load(std::memory_order_acquire);
    if (!next) next = real_export_create_instance;
    if (!next) return VK_ERROR_INITIALIZATION_FAILED;
    if (t_in_create_instance) return next(ci, a, out);
    return create_instance_common(next, ci, a, out);
}

void destroy_instance_common(PFN_vkDestroyInstance destroy, VkInstance instance, const VkAllocationCallbacks* a) {
    struct Inside { Inside() { ++t_in_destroy_instance; } ~Inside() { --t_in_destroy_instance; } } inside;
    if (!forget_internal_instance(instance) && instance && !nr::pe::bridge::creating_device()) forget_asi_instance(instance);
    destroy(instance, a);
}

VKAPI_ATTR void VKAPI_CALL hk_export_destroy_instance(VkInstance instance, const VkAllocationCallbacks* a) {
    if (t_in_destroy_instance) {
        real_export_destroy_instance(instance, a);
        return;
    }
    destroy_instance_common(real_export_destroy_instance, instance, a);
}

VKAPI_ATTR void VKAPI_CALL hk_gipa_destroy_instance(VkInstance instance, const VkAllocationCallbacks* a) {
    PFN_vkDestroyInstance next = nullptr;
    if (instance) {
        std::lock_guard<std::mutex> guard(g_devices_lock);
        if (const auto it = g_instance_destroy_procs.find(instance); it != g_instance_destroy_procs.end()) {
            next = it->second;
            g_instance_destroy_procs.erase(it);
        }
    }
    if (!next) next = g_next_destroy_instance.load(std::memory_order_acquire);
    if (!next) next = real_export_destroy_instance;
    if (!next) return;
    if (t_in_destroy_instance) {
        next(instance, a);
        return;
    }
    destroy_instance_common(next, instance, a);
}

VkResult enumerate_physical_common(PFN_vkEnumeratePhysicalDevices enumerate, VkInstance instance, uint32_t* n,
                                   VkPhysicalDevice* list) {
    struct Inside { Inside() { ++t_in_enum_phys; } ~Inside() { --t_in_enum_phys; } } inside;
    const VkResult r = enumerate(instance, n, list);
    if ((r == VK_SUCCESS || r == VK_INCOMPLETE) && instance && list && n && !nr::pe::bridge::creating_device()) {
        if (is_internal_vk_instance(instance)) {   // OpenRR's: its physical devices kept apart
            std::lock_guard<std::mutex> guard(g_devices_lock);
            for (uint32_t i = 0; i < *n; ++i)
                if (list[i] != VK_NULL_HANDLE) g_internal_physical_instance[list[i]] = instance;
            return r;
        }
        nr::pe::vkdevice::note_physical_devices(instance, *n, list);
        std::lock_guard<std::mutex> guard(g_devices_lock);
        for (uint32_t i = 0; i < *n; ++i)
            if (list[i] != VK_NULL_HANDLE) {
                g_physical_instance[list[i]] = instance;
                if (!g_internal_physical_instance.empty()) g_internal_physical_instance.erase(list[i]);   // (OpenRR's had it)
            }
    }
    return r;
}

VKAPI_ATTR VkResult VKAPI_CALL hk_enumerate_physical(VkInstance instance, uint32_t* n, VkPhysicalDevice* list) {
    if (t_in_enum_phys) return real_enumerate_physical(instance, n, list);
    return enumerate_physical_common(real_enumerate_physical, instance, n, list);
}

VKAPI_ATTR VkResult VKAPI_CALL hk_gipa_enumerate_physical(VkInstance instance, uint32_t* n, VkPhysicalDevice* list) {
    PFN_vkEnumeratePhysicalDevices next = nullptr;
    if (instance) {
        std::lock_guard<std::mutex> guard(g_devices_lock);
        if (const auto it = g_instance_enum_phys_procs.find(instance); it != g_instance_enum_phys_procs.end())
            next = it->second;
    }
    if (!next) next = g_next_enum_phys.load(std::memory_order_acquire);
    if (!next) next = real_enumerate_physical;
    if (!next) return VK_ERROR_INITIALIZATION_FAILED;
    if (t_in_enum_phys) return next(instance, n, list);
    return enumerate_physical_common(next, instance, n, list);
}

VkResult create_win32_surface_common(PFN_vkCreateWin32SurfaceKHR create, VkInstance instance,
                                     const VkWin32SurfaceCreateInfoKHR* ci, const VkAllocationCallbacks* a,
                                     VkSurfaceKHR* out) {
    struct Inside { Inside() { ++t_in_create_win32_surface; } ~Inside() { --t_in_create_win32_surface; } } inside;
    const VkResult r = create(instance, ci, a, out);
    if (r == VK_SUCCESS && out && *out && ci && ci->hwnd && !nr::pe::bridge::creating_device() &&
        !is_internal_vk_instance(instance)) {
        std::lock_guard<std::mutex> guard(g_surfaces_lock);
        g_surface_windows[*out] = {instance, ci->hwnd};
    }
    return r;
}

void destroy_surface_common(PFN_vkDestroySurfaceKHR destroy, VkInstance instance, VkSurfaceKHR surface,
                            const VkAllocationCallbacks* a) {
    struct Inside { Inside() { ++t_in_destroy_surface; } ~Inside() { --t_in_destroy_surface; } } inside;
    if (surface != VK_NULL_HANDLE && !nr::pe::bridge::creating_device() && !is_internal_vk_instance(instance)) {
        std::lock_guard<std::mutex> guard(g_surfaces_lock);
        g_surface_windows.erase(surface);
    }
    destroy(instance, surface, a);
}

VKAPI_ATTR VkResult VKAPI_CALL hk_export_create_win32_surface(VkInstance instance,
                                                              const VkWin32SurfaceCreateInfoKHR* ci,
                                                              const VkAllocationCallbacks* a, VkSurfaceKHR* out) {
    if (t_in_create_win32_surface) return real_export_create_win32_surface(instance, ci, a, out);
    return create_win32_surface_common(real_export_create_win32_surface, instance, ci, a, out);
}

VKAPI_ATTR void VKAPI_CALL hk_export_destroy_surface(VkInstance instance, VkSurfaceKHR surface,
                                                     const VkAllocationCallbacks* a) {
    if (t_in_destroy_surface) {
        real_export_destroy_surface(instance, surface, a);
        return;
    }
    destroy_surface_common(real_export_destroy_surface, instance, surface, a);
}

VKAPI_ATTR VkResult VKAPI_CALL hk_gipa_create_win32_surface(VkInstance instance,
                                                            const VkWin32SurfaceCreateInfoKHR* ci,
                                                            const VkAllocationCallbacks* a, VkSurfaceKHR* out) {
    PFN_vkCreateWin32SurfaceKHR next = nullptr;
    if (instance) {
        std::lock_guard<std::mutex> guard(g_surfaces_lock);
        if (const auto it = g_instance_create_win32_surface_procs.find(instance);
            it != g_instance_create_win32_surface_procs.end())
            next = it->second;
    }
    if (!next) next = g_next_create_win32_surface.load(std::memory_order_acquire);
    if (!next) next = real_export_create_win32_surface;
    if (!next) return VK_ERROR_EXTENSION_NOT_PRESENT;
    if (t_in_create_win32_surface) return next(instance, ci, a, out);
    return create_win32_surface_common(next, instance, ci, a, out);
}

VKAPI_ATTR void VKAPI_CALL hk_gipa_destroy_surface(VkInstance instance, VkSurfaceKHR surface,
                                                   const VkAllocationCallbacks* a) {
    PFN_vkDestroySurfaceKHR next = nullptr;
    if (instance) {
        std::lock_guard<std::mutex> guard(g_surfaces_lock);
        if (const auto it = g_instance_destroy_surface_procs.find(instance);
            it != g_instance_destroy_surface_procs.end())
            next = it->second;
    }
    if (!next) next = g_next_destroy_surface.load(std::memory_order_acquire);
    if (!next) next = real_export_destroy_surface;
    if (!next) return;
    if (t_in_destroy_surface) {
        next(instance, surface, a);
        return;
    }
    destroy_surface_common(next, instance, surface, a);
}

VKAPI_ATTR VkResult VKAPI_CALL hk_layer_create_win32_surface(VkInstance instance,
                                                             const VkWin32SurfaceCreateInfoKHR* ci,
                                                             const VkAllocationCallbacks* a, VkSurfaceKHR* out) {
    PFN_vkCreateWin32SurfaceKHR next = nullptr;
    if (instance) {
        std::lock_guard<std::mutex> guard(g_surfaces_lock);
        if (const auto it = g_layer_create_win32_surface_procs.find(instance);
            it != g_layer_create_win32_surface_procs.end())
            next = it->second;
    }
    if (!next && instance) {
        PFN_vkGetInstanceProcAddr next_gipa = nullptr;
        {
            std::lock_guard<std::mutex> guard(g_layer_instances_lock);
            if (const auto it = g_layer_instances.find(instance); it != g_layer_instances.end()) next_gipa = it->second;
        }
        if (next_gipa) next = reinterpret_cast<PFN_vkCreateWin32SurfaceKHR>(next_gipa(instance, "vkCreateWin32SurfaceKHR"));
    }
    if (!next) return VK_ERROR_EXTENSION_NOT_PRESENT;
    if (t_in_create_win32_surface) return next(instance, ci, a, out);
    return create_win32_surface_common(next, instance, ci, a, out);
}

VKAPI_ATTR void VKAPI_CALL hk_layer_destroy_surface(VkInstance instance, VkSurfaceKHR surface,
                                                    const VkAllocationCallbacks* a) {
    PFN_vkDestroySurfaceKHR next = nullptr;
    if (instance) {
        std::lock_guard<std::mutex> guard(g_surfaces_lock);
        if (const auto it = g_layer_destroy_surface_procs.find(instance);
            it != g_layer_destroy_surface_procs.end())
            next = it->second;
    }
    if (!next && instance) {
        PFN_vkGetInstanceProcAddr next_gipa = nullptr;
        {
            std::lock_guard<std::mutex> guard(g_layer_instances_lock);
            if (const auto it = g_layer_instances.find(instance); it != g_layer_instances.end()) next_gipa = it->second;
        }
        if (next_gipa) next = reinterpret_cast<PFN_vkDestroySurfaceKHR>(next_gipa(instance, "vkDestroySurfaceKHR"));
    }
    if (!next) return;
    if (t_in_destroy_surface) {
        next(instance, surface, a);
        return;
    }
    destroy_surface_common(next, instance, surface, a);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL hk_gipa(VkInstance instance, const char* name) {
    const PFN_vkVoidFunction f = real_gipa(instance, name);
    if (!f || !name) return f;
    if (is_internal_vk_instance(instance)) {   // OpenRR's own instance: its device calls kept apart
        if (!std::strcmp(name, "vkDestroyInstance")) {
            if (f == reinterpret_cast<PFN_vkVoidFunction>(&nr_layer_destroy_instance) ||
                f == reinterpret_cast<PFN_vkVoidFunction>(&hk_gipa_destroy_instance))
                return f;
            {
                std::lock_guard<std::mutex> guard(g_devices_lock);
                g_instance_destroy_procs[instance] = reinterpret_cast<PFN_vkDestroyInstance>(f);
            }
            return reinterpret_cast<PFN_vkVoidFunction>(&hk_gipa_destroy_instance);
        }
        if (!std::strcmp(name, "vkEnumeratePhysicalDevices")) {
            if (f == reinterpret_cast<PFN_vkVoidFunction>(&hk_gipa_enumerate_physical)) return f;
            {
                std::lock_guard<std::mutex> guard(g_devices_lock);
                g_instance_enum_phys_procs[instance] = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(f);
            }
            return reinterpret_cast<PFN_vkVoidFunction>(&hk_gipa_enumerate_physical);
        }
        if (!std::strcmp(name, "vkCreateDevice")) {
            if (is_own_create_device(f)) return f;
            {
                std::lock_guard<std::mutex> guard(g_devices_lock);
                g_internal_create_device_procs[instance] = reinterpret_cast<PFN_vkCreateDevice>(f);
            }
            return reinterpret_cast<PFN_vkVoidFunction>(&hk_internal_create_device);
        }
        return f;
    }
    if (!std::strcmp(name, "vkCreateInstance")) {
        if (f == reinterpret_cast<PFN_vkVoidFunction>(&nr_layer_create_instance) ||
            f == reinterpret_cast<PFN_vkVoidFunction>(&hk_gipa_create_instance))
            return f;
        g_next_create_instance.store(reinterpret_cast<PFN_vkCreateInstance>(f), std::memory_order_release);
        return reinterpret_cast<PFN_vkVoidFunction>(&hk_gipa_create_instance);
    }
    if (!std::strcmp(name, "vkDestroyInstance")) {
        if (f == reinterpret_cast<PFN_vkVoidFunction>(&nr_layer_destroy_instance) ||
            f == reinterpret_cast<PFN_vkVoidFunction>(&hk_gipa_destroy_instance))
            return f;
        if (instance) {
            std::lock_guard<std::mutex> guard(g_devices_lock);
            g_instance_destroy_procs[instance] = reinterpret_cast<PFN_vkDestroyInstance>(f);
        }
        g_next_destroy_instance.store(reinterpret_cast<PFN_vkDestroyInstance>(f), std::memory_order_release);
        return reinterpret_cast<PFN_vkVoidFunction>(&hk_gipa_destroy_instance);
    }
    if (!std::strcmp(name, "vkEnumeratePhysicalDevices")) {
        if (f == reinterpret_cast<PFN_vkVoidFunction>(&hk_gipa_enumerate_physical)) return f;
        if (instance) {
            std::lock_guard<std::mutex> guard(g_devices_lock);
            g_instance_enum_phys_procs[instance] = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(f);
        }
        g_next_enum_phys.store(reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(f), std::memory_order_release);
        return reinterpret_cast<PFN_vkVoidFunction>(&hk_gipa_enumerate_physical);
    }
    if (!std::strcmp(name, "vkCreateDevice")) {
        if (is_own_create_device(f)) return f;
        g_next_create_device.store(reinterpret_cast<PFN_vkCreateDevice>(f));
        if (instance) g_create_instance.store(instance);
        return reinterpret_cast<PFN_vkVoidFunction>(&hk_create_device);
    }
    if (!std::strcmp(name, "vkCreateWin32SurfaceKHR")) {
        if (f == reinterpret_cast<PFN_vkVoidFunction>(&hk_gipa_create_win32_surface) ||
            f == reinterpret_cast<PFN_vkVoidFunction>(&hk_layer_create_win32_surface))
            return f;
        if (instance) {
            std::lock_guard<std::mutex> guard(g_surfaces_lock);
            g_instance_create_win32_surface_procs[instance] = reinterpret_cast<PFN_vkCreateWin32SurfaceKHR>(f);
        }
        g_next_create_win32_surface.store(reinterpret_cast<PFN_vkCreateWin32SurfaceKHR>(f), std::memory_order_release);
        return reinterpret_cast<PFN_vkVoidFunction>(&hk_gipa_create_win32_surface);
    }
    if (!std::strcmp(name, "vkDestroySurfaceKHR")) {
        if (f == reinterpret_cast<PFN_vkVoidFunction>(&hk_gipa_destroy_surface) ||
            f == reinterpret_cast<PFN_vkVoidFunction>(&hk_layer_destroy_surface))
            return f;
        if (instance) {
            std::lock_guard<std::mutex> guard(g_surfaces_lock);
            g_instance_destroy_surface_procs[instance] = reinterpret_cast<PFN_vkDestroySurfaceKHR>(f);
        }
        g_next_destroy_surface.store(reinterpret_cast<PFN_vkDestroySurfaceKHR>(f), std::memory_order_release);
        return reinterpret_cast<PFN_vkVoidFunction>(&hk_gipa_destroy_surface);
    }
    return f;
}

// The queues the game takes (winevulkan's vkGetDeviceQueue / vkGetDeviceQueue2, which its vkGetDeviceProcAddr hands
// out too): device, queue -> family, so a present queue's family is known for a device whose vkCreateDevice ran before
// this module was loaded. A device's records go with it (hk_destroy_device: a handle may be made again).
struct QueueRecord { VkDevice device; VkQueue queue; uint32_t family; };
std::mutex g_queue_records_lock;
std::vector<QueueRecord> g_queue_records;
PFN_vkGetDeviceQueue real_get_queue = nullptr;
PFN_vkGetDeviceQueue2 real_get_queue2 = nullptr;
void record_queue(VkDevice device, VkQueue queue, uint32_t family) {
    if (!device || !queue) return;
    std::lock_guard<std::mutex> guard(g_queue_records_lock);
    for (QueueRecord& r : g_queue_records)
        if (r.device == device && r.queue == queue) { r.family = family; return; }
    g_queue_records.push_back({device, queue, family});
}
bool recorded_family(VkDevice device, VkQueue queue, uint32_t* family) {
    std::lock_guard<std::mutex> guard(g_queue_records_lock);
    for (const QueueRecord& r : g_queue_records)
        if (r.device == device && r.queue == queue) { *family = r.family; return true; }
    return false;
}
void forget_queues(VkDevice device) {
    std::lock_guard<std::mutex> guard(g_queue_records_lock);
    g_queue_records.erase(std::remove_if(g_queue_records.begin(), g_queue_records.end(),
                                         [device](const QueueRecord& r) { return r.device == device; }),
                          g_queue_records.end());
}
VKAPI_ATTR void VKAPI_CALL hk_get_queue(VkDevice device, uint32_t family, uint32_t index, VkQueue* out) {
    real_get_queue(device, family, index, out);
    if (out && !is_internal_vk_device(device)) record_queue(device, *out, family);
}
VKAPI_ATTR void VKAPI_CALL hk_get_queue2(VkDevice device, const VkDeviceQueueInfo2* info, VkQueue* out) {
    real_get_queue2(device, info, out);
    if (out && info && !is_internal_vk_device(device)) record_queue(device, *out, info->queueFamilyIndex);
}

// The loader kept in the process from now on: its hooked exports never go away under them.
HMODULE pin_vulkan_loader(HMODULE mod) {
    HMODULE pinned = nullptr;
    const DWORD flags = GET_MODULE_HANDLE_EX_FLAG_PIN | (mod ? GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS : 0);
    if (!GetModuleHandleExW(flags, mod ? reinterpret_cast<LPCWSTR>(mod) : L"vulkan-1.dll", &pinned))
        log("[nr] vulkan-1.dll could not be pinned; its exports are not hooked");
    return pinned;
}
void hook_device_creation(HMODULE mod) {
    // At start (a Vulkan game that imports vulkan-1.dll has it by now; nothing is loaded here: this runs under the loader
    // lock, inside OptiScaler's DllMain), or from the loader notification when the game loads it later (fg_library_loaded).
    HMODULE m = mod ? mod : GetModuleHandleW(L"vulkan-1.dll");
    if (!m) {
        static std::atomic<bool> said_missing{false};
        if (!said_missing.exchange(true, std::memory_order_relaxed))
            log("[nr] no vulkan-1.dll in the process yet: a D3D game (NR runs on a Vulkan device of its own), or a Vulkan "
                "game that loads it later (hooked then)");
        return;
    }
    static std::atomic<bool> started{false};
    if (started.load(std::memory_order_acquire)) return;
    m = pin_vulkan_loader(mod);
    if (!m || started.exchange(true, std::memory_order_acq_rel)) return;
    {
        g_enumerate = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(
            reinterpret_cast<void*>(GetProcAddress(m, "vkEnumerateDeviceExtensionProperties")));
        g_features2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(
            reinterpret_cast<void*>(GetProcAddress(m, "vkGetPhysicalDeviceFeatures2")));
        void* gipa = reinterpret_cast<void*>(GetProcAddress(m, "vkGetInstanceProcAddr"));
        if (!gipa || MH_CreateHook(gipa, reinterpret_cast<void*>(&hk_gipa), reinterpret_cast<void**>(&real_gipa)) != MH_OK ||
            MH_EnableHook(gipa) != MH_OK)
            log("[nr] vulkan-1.dll's vkGetInstanceProcAddr could not be hooked: the network's device features are "
                "not added");
        void* create_inst = reinterpret_cast<void*>(GetProcAddress(m, "vkCreateInstance"));
        void* destroy_inst = reinterpret_cast<void*>(GetProcAddress(m, "vkDestroyInstance"));
        if (!create_inst ||
            MH_CreateHook(create_inst, reinterpret_cast<void*>(&hk_export_create_instance),
                          reinterpret_cast<void**>(&real_export_create_instance)) != MH_OK ||
            MH_EnableHook(create_inst) != MH_OK)
            log("[nr] vulkan-1.dll's vkCreateInstance could not be hooked: instance API version falls back to "
                "physical device inference");
        if (!destroy_inst ||
            MH_CreateHook(destroy_inst, reinterpret_cast<void*>(&hk_export_destroy_instance),
                          reinterpret_cast<void**>(&real_export_destroy_instance)) != MH_OK ||
            MH_EnableHook(destroy_inst) != MH_OK)
            log("[nr] vulkan-1.dll's vkDestroyInstance could not be hooked: destroyed instance records may linger");
        void* create = reinterpret_cast<void*>(GetProcAddress(m, "vkCreateDevice"));
        void* enumerate = reinterpret_cast<void*>(GetProcAddress(m, "vkEnumeratePhysicalDevices"));
        void* destroy = reinterpret_cast<void*>(GetProcAddress(m, "vkDestroyDevice"));
        const bool destroy_ok = destroy && MH_CreateHook(destroy, reinterpret_cast<void*>(&hk_destroy_device),
                                                         reinterpret_cast<void**>(&real_destroy_device)) == MH_OK &&
                                MH_EnableHook(destroy) == MH_OK;
        g_destroy_hooked.store(destroy_ok, std::memory_order_release);
        if (!destroy_ok)
            log("[nr] vulkan-1.dll's vkDestroyDevice could not be hooked: NR does not run on Vulkan games (its objects "
                "would outlive the game's device)");
        if (!create || !enumerate ||
            MH_CreateHook(enumerate, reinterpret_cast<void*>(&hk_enumerate_physical),
                          reinterpret_cast<void**>(&real_enumerate_physical)) != MH_OK ||
            MH_EnableHook(enumerate) != MH_OK ||
            MH_CreateHook(create, reinterpret_cast<void*>(&hk_export_create_device), reinterpret_cast<void**>(&real_export_create)) != MH_OK ||
            MH_EnableHook(create) != MH_OK)
            log("[nr] vulkan-1.dll's exported vkCreateDevice could not be hooked: a Vulkan game calling it directly gets no "
                "int4 extensions and no NR");
        // the game's queues (optional: without them a present queue the device's creation did not show is looked up
        // as before)
        for (auto [name, detour, real] : {std::tuple{"vkGetDeviceQueue", reinterpret_cast<void*>(&hk_get_queue), reinterpret_cast<void**>(&real_get_queue)},
                                          std::tuple{"vkGetDeviceQueue2", reinterpret_cast<void*>(&hk_get_queue2), reinterpret_cast<void**>(&real_get_queue2)}}) {
            void* fn = reinterpret_cast<void*>(GetProcAddress(m, name));
            if (!fn || MH_CreateHook(fn, detour, real) != MH_OK || MH_EnableHook(fn) != MH_OK)
                log("[nr] vulkan-1.dll's %s could not be hooked: the game's queues are known from its vkCreateDevice only", name);
        }
        for (auto [name, detour, real] : {std::tuple{"vkCreateWin32SurfaceKHR", reinterpret_cast<void*>(&hk_export_create_win32_surface), reinterpret_cast<void**>(&real_export_create_win32_surface)},
                                          std::tuple{"vkDestroySurfaceKHR", reinterpret_cast<void*>(&hk_export_destroy_surface), reinterpret_cast<void**>(&real_export_destroy_surface)}}) {
            void* fn = reinterpret_cast<void*>(GetProcAddress(m, name));
            if (fn && MH_CreateHook(fn, detour, real) == MH_OK) MH_EnableHook(fn);
        }
    }
}

// ---- Vulkan games --------------------------------------------------------------------------------------------------
// OptiScaler's Vulkan inputs (FSR2 / FidelityFX API / XeSS on Vulkan, and the game's own DLSS) all reach the exported
// NVSDK_NGX_VULKAN_EvaluateFeature (inputs/*_Vk.cpp, OptiScaler c4668477), as the D3D12 ones reach the D3D12 export:
// detoured the same way, NR recorded into the game's command buffer through the model's Vulkan session
// (nr_dlssnr_model.cpp evaluate_vk_asi), as the 0.0.7 route's forked OptiScaler ran it in IFeature_Vk. The device and
// the queue families it was made with come from the game's vkCreateDevice (hk_create_device above); the network's
// builds submit onto the game's queue, so from the first Vulkan evaluate on the game's queue calls take the same
// per-queue lock as ours (nr_pe_vkdevice.hpp enable_queue_locks). During the call the inputs are in
// SHADER_READ_ONLY_OPTIMAL and the output in GENERAL (NGX's Vulkan contract, how OptiScaler's upscalers take them).
// Present layers run at the game's vkQueuePresentKHR (the Vulkan Present section below), never here. The wilsjo2 style
// runs its own Vulkan flow (nr_asi_wilsjo2_vk.cpp). NR Control is the Vulkan layer's menu, not drawn here.
using PFN_VkCreate1 = NVSDK_NGX_Result(NR_NGX_MSABI*)(VkDevice, VkCommandBuffer, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*,
                                                     NVSDK_NGX_Handle**);
using PFN_VkCreate = NVSDK_NGX_Result(NR_NGX_MSABI*)(VkCommandBuffer, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*,
                                                    NVSDK_NGX_Handle**);
using PFN_VkEvaluate = NVSDK_NGX_Result(NR_NGX_MSABI*)(VkCommandBuffer, const NVSDK_NGX_Handle*, NVSDK_NGX_Parameter*, void*);
PFN_VkCreate1 real_vk_create1 = nullptr;
PFN_VkCreate real_vk_create = nullptr;
PFN_VkEvaluate real_vk_evaluate = nullptr;
PFN_Release real_vk_release = nullptr;

// Our own image on the game's device (the colour NR runs on before the upscaler, an output subrect's region), with
// the view and the NGX description OptiScaler's upscaler takes it through.
struct OwnImage {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t width = 0, height = 0;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    NVSDK_NGX_Resource_VK ngx{};
    uint32_t shared[2] = {~0u, ~0u};   // a CONCURRENT image's two queue families (ensure_xfer_image)
};
struct RetiredImage { uint64_t at; ULONGLONG ms; OwnImage im; uint64_t ring; nr::gpu::Uses uses; };
// As release_resource: 64 more Vulkan evaluates AND 2 s, AND every submission of our Present ring made before it went
// done (its fences: the proof for what we submit ourselves; time stays the rule for the game's command buffers) (g_lock)
std::vector<RetiredImage> g_retired_images;
uint64_t vk_ring_submits();                      // the Present ring's submissions so far (below)
bool vk_ring_done_through(uint64_t submission);  // every one of them up to `submission` has completed
uint64_t g_vk_clock = 0;

struct VkRoute {
    bool tried = false, ready = false;
    ULONGLONG retry_ms = 0;   // the session could not start: tried again from then (0: not to be retried)
    SeenDevice dev;
    VkPhysicalDeviceMemoryProperties memory{};
} g_vk;   // g_lock
bool g_vk_is_dxvk = false;   // the session's device is DXVK's (a D3D11 game, the D3D11 section below)

void destroy_image(OwnImage& im) {
    if (im.view) vkDestroyImageView(g_vk.dev.device, im.view, nullptr);
    if (im.image) vkDestroyImage(g_vk.dev.device, im.image, nullptr);
    if (im.memory) vkFreeMemory(g_vk.dev.device, im.memory, nullptr);
    im = OwnImage{};
}
void retire_image(OwnImage& im) {
    if (im.image) g_retired_images.push_back({g_vk_clock + 64, GetTickCount64() + 2000, im, vk_ring_submits(), g_native_uses});
    im = OwnImage{};
}
void tick_vk_retired() {
    g_native_uses.touch();
    ++g_vk_clock;
    if (g_retired_images.empty()) return;
    const ULONGLONG now = GetTickCount64();
    for (size_t i = g_retired_images.size(); i-- > 0;)
        if (g_retired_images[i].at <= g_vk_clock && g_retired_images[i].ms <= now &&
            vk_ring_done_through(g_retired_images[i].ring) && g_retired_images[i].uses.ready()) {
            destroy_image(g_retired_images[i].im);
            g_retired_images.erase(g_retired_images.begin() + long(i));
        }
}

bool depth_format(VkFormat f) {
    switch (f) {
        case VK_FORMAT_D16_UNORM: case VK_FORMAT_X8_D24_UNORM_PACK32: case VK_FORMAT_D32_SFLOAT:
        case VK_FORMAT_D16_UNORM_S8_UINT: case VK_FORMAT_D24_UNORM_S8_UINT: case VK_FORMAT_D32_SFLOAT_S8_UINT:
            return true;
        default:
            return false;
    }
}
// `im` at this format and extent (made again otherwise; its contents are not kept), storage + sampled + transfer.
// `guide`: a copy of a game's guide (depth or motion) - sampled + transfer only, a depth format's view of its depth.
bool ensure_image(OwnImage& im, VkFormat format, uint32_t w, uint32_t h, bool guide = false) {
    if (im.image && im.format == format && im.width == w && im.height == h) return true;
    retire_image(im);
    const VkDevice dev = g_vk.dev.device;
    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(g_vk.dev.physical, format, &fp);
    const VkFormatFeatureFlags need = (guide ? 0u : VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                      VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    const VkImageAspectFlags aspect = guide && depth_format(format) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    if ((fp.optimalTilingFeatures & need) != need) {
        static VkFormat said = VK_FORMAT_UNDEFINED;
        if (said != format) {
            said = format;
            log("[nr] Vulkan route: format %d cannot be written by a compute shader here; NR does not run on it", int(format));
        }
        return false;
    }
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D; ii.format = format; ii.extent = {w, h, 1}; ii.mipLevels = 1; ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT; ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = (guide ? 0u : VK_IMAGE_USAGE_STORAGE_BIT) | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
               VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    OwnImage n;
    if (vkCreateImage(dev, &ii, nullptr, &n.image) != VK_SUCCESS) return false;
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(dev, n.image, &req);
    uint32_t type = ~0u;
    for (uint32_t i = 0; i < g_vk.memory.memoryTypeCount; ++i)
        if ((req.memoryTypeBits & (1u << i)) && (g_vk.memory.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            type = i;
            break;
        }
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size; ai.memoryTypeIndex = type;
    {
        nr::vram::Scope tag(nr::vram::kCopies);
        if (type == ~0u || test_fault("image_alloc") || vkAllocateMemory(dev, &ai, nullptr, &n.memory) != VK_SUCCESS) {
            destroy_image(n);
            return false;
        }
    }
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = n.image; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = format;
    vi.subresourceRange = {aspect, 0, 1, 0, 1};
    if (vkBindImageMemory(dev, n.image, n.memory, 0) != VK_SUCCESS || vkCreateImageView(dev, &vi, nullptr, &n.view) != VK_SUCCESS) {
        destroy_image(n);
        return false;
    }
    n.format = format; n.width = w; n.height = h;
    n.ngx.Type = NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW;
    n.ngx.ReadWrite = !guide;
    auto& info = n.ngx.Resource.ImageViewInfo;
    info.ImageView = reinterpret_cast<void*>(n.view);
    info.Image = reinterpret_cast<void*>(n.image);
    info.SubresourceRange.aspectMask = aspect;
    info.SubresourceRange.levelCount = 1;
    info.SubresourceRange.layerCount = 1;
    info.Format = uint32_t(format);
    info.Width = w; info.Height = h;
    im = n;
    return true;
}

void vk_barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to, bool depth = false) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = from; b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VkImageAspectFlags(depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT), 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &b);
}

void vk_copy(VkCommandBuffer cmd, VkImage src, uint32_t sx, uint32_t sy, VkImage dst, uint32_t dx, uint32_t dy, uint32_t w,
             uint32_t h) {
    VkImageCopy c{};
    c.srcSubresource = c.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    c.srcOffset = {int32_t(sx), int32_t(sy), 0};
    c.dstOffset = {int32_t(dx), int32_t(dy), 0};
    c.extent = {w, h, 1};
    vkCmdCopyImage(cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
}

// ---- the game's images where a transfer copy or a view of ours cannot take them -------------------------------------
// 0.0.7's Vulkan NR read the game's images through the views the call hands (their mip level, array layer and channel
// order) with compute copies (sampled use only). Here a transfer copy and our own views (mip 0, layer 0) serve where the
// image allows them, and our copy program (wilsjo2_copy.comp) through the game's view where it does not.
// A view a transfer copy and a view of ours take as it is: mip 0, layer 0, channels in their own order (a view whose
// vkCreateImageView was not seen: taken as in order).
bool plain_view(const NVSDK_NGX_Resource_VK* r) {
    const auto& v = r->Resource.ImageViewInfo;
    return !v.SubresourceRange.baseMipLevel && !v.SubresourceRange.baseArrayLayer &&
           !nr::asi::hudcap::vk_view_reordered(reinterpret_cast<VkImageView>(v.ImageView));
}
// The image's usage from its vkCreateImage (hudcap), else `given` (DXVK's on D3D11; 0: not known).
VkImageUsageFlags seen_usage(const NVSDK_NGX_Resource_VK* r, VkImageUsageFlags given = 0) {
    // NR_TEST_USAGE_UNKNOWN=1 (tests): as if no vkCreateImage had been seen
    static const bool unknown = [] { const char* e = std::getenv("NR_TEST_USAGE_UNKNOWN"); return e && e[0] == '1'; }();
    if (unknown) return given;
    VkImageUsageFlags u = 0;
    if (r && nr::asi::hudcap::vk_image_usage(reinterpret_cast<VkImage>(r->Resource.ImageViewInfo.Image), &u)) return u;
    return given;
}
// `r` used where it is for every use in `need`: a plain view, and its usage allows them. Usage not known (its
// vkCreateImage not seen): only what NGX's contract promises every resource - sampled use (the upscaler's output's
// storage use is the caller's to add) - so a transfer copy is never made on an image that may not allow it (0.0.7 read
// the game's images by compute copies only).
bool usable_in_place(const NVSDK_NGX_Resource_VK* r, VkImageUsageFlags usage, VkImageUsageFlags need) {
    return plain_view(r) && (usage ? (usage & need) == need : (VK_IMAGE_USAGE_SAMPLED_BIT & need) == need);
}
VkImageAspectFlags layout_aspect(VkFormat f) {   // a barrier's aspects (a depth-stencil format: both)
    if (!depth_format(f)) return VK_IMAGE_ASPECT_COLOR_BIT;
    const bool stencil = f == VK_FORMAT_D16_UNORM_S8_UINT || f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT;
    return VK_IMAGE_ASPECT_DEPTH_BIT | (stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0u);
}
void vk_barrier_at(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to, VkImageAspectFlags aspect,
                   uint32_t mip, uint32_t layer) {
    if (from == to) return;
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = from; b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {aspect, mip, 1, layer, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &b);
}
nr::asi::VkCopySide copy_side(const OwnImage& im, VkImageLayout layout) {
    nr::asi::VkCopySide c;
    c.image = im.image; c.format = im.format; c.width = im.width; c.height = im.height; c.layout = layout;
    return c;
}
nr::asi::VkCopySide copy_side(const NVSDK_NGX_Resource_VK* r, VkImageLayout layout, bool through_view) {
    const auto& v = r->Resource.ImageViewInfo;
    nr::asi::VkCopySide c;
    c.image = reinterpret_cast<VkImage>(v.Image);
    c.view = through_view ? reinterpret_cast<VkImageView>(v.ImageView) : VK_NULL_HANDLE;
    c.format = VkFormat(v.Format); c.width = v.Width; c.height = v.Height; c.layout = layout;
    c.mip = v.SubresourceRange.baseMipLevel; c.layer = v.SubresourceRange.baseArrayLayer;
    return c;
}
// The region (sx, sy, w x h) of the game's image `r` (in `layout`, left in it; `usage` as seen_usage gives it) into
// `dst` at its origin, `dst` made for it and left in `dst_end`. A transfer copy where `r` allows one; else our copy
// program through the game's view (sampled, as NGX's inputs are), or as a storage image when the image has storage use
// and no sampled use (an upscaler's output) - into a 32-bit float image for a depth format. `wide`: a format our program
// cannot write is taken into 32-bit float RGBA (a guide's copy; not the colour or the output, kept in their format).
bool copy_in(VkCommandBuffer cmd, const NVSDK_NGX_Resource_VK* r, VkImageLayout layout, VkImageUsageFlags usage,
             uint32_t sx, uint32_t sy, uint32_t w, uint32_t h, OwnImage& dst, VkImageLayout dst_end, bool wide = false,
             bool written = false, uint32_t cap_w = 0, uint32_t cap_h = 0) {
    // (a dynamic resolution) `dst` made at cap_w x cap_h (at least w x h): one image for every region size, the region at its origin
    const uint32_t aw = std::max(w, cap_w), ah = std::max(h, cap_h);
    const auto& v = r->Resource.ImageViewInfo;
    if (!rect_fits(sx, sy, w, h, v.Width, v.Height)) return false;
    const VkFormat format = VkFormat(v.Format);
    const VkImage game = reinterpret_cast<VkImage>(v.Image);
    const bool depth = depth_format(format);
    if (plain_view(r) && (usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) {   // (usage not known: the program, as 0.0.7)
        if (!ensure_image(dst, format, aw, ah, depth)) return false;
        const VkImageAspectFlags aspect = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        vk_barrier_at(cmd, game, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, layout_aspect(format), 0, 0);
        vk_barrier_at(cmd, dst.image, dst.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, aspect, 0, 0);
        VkImageCopy c{};
        c.srcSubresource = c.dstSubresource = {aspect, 0, 0, 1};
        c.srcOffset = {int32_t(sx), int32_t(sy), 0};
        c.extent = {w, h, 1};
        vkCmdCopyImage(cmd, game, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
        vk_barrier_at(cmd, game, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, layout, layout_aspect(format), 0, 0);
        vk_barrier_at(cmd, dst.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, dst_end, aspect, 0, 0);
        dst.layout = dst_end;
        return true;
    }
    // usage not known: NGX's contract - an input is sampled, the upscaler's output (`written`) a storage image (read
    // with imageLoad: it need not be sampled)
    const bool sampled = usage ? (usage & VK_IMAGE_USAGE_SAMPLED_BIT) != 0 : !written;
    if (!sampled && !(usage ? (usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0 : written)) return false;
    const VkFormat to = depth ? VK_FORMAT_R32_SFLOAT : format;
    if (!ensure_image(dst, to, aw, ah) && !(wide && ensure_image(dst, VK_FORMAT_R32G32B32A32_SFLOAT, aw, ah))) return false;
    static bool said = false;
    if (!said) {
        said = true;
        log("[nr] Vulkan route: a game image is read through its own view (%s) by our copy program",
            !plain_view(r) ? "a mip level, array layer or channel order of its own" : usage ? "no transfer use"
                                                                                           : "its usage not known");
    }
    vk_barrier_at(cmd, dst.image, dst.layout, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0);
    const bool ok = nr::asi::wilsjo2_copy_vk(cmd, copy_side(r, layout, sampled), !sampled, sx, sy,
                                             copy_side(dst, VK_IMAGE_LAYOUT_GENERAL), 0, 0, w, h);
    vk_barrier_at(cmd, dst.image, VK_IMAGE_LAYOUT_GENERAL, dst_end, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0);
    dst.layout = dst_end;
    return ok;
}
// `src` (ours, GENERAL; w x h from its origin) back into the game's image `r` at (dx, dy) (in `layout`, left in it): a
// transfer copy where `r` allows one, else our copy program into a storage view of ours at the view's mip level and
// array layer (an upscaler's output has storage use).
bool copy_out(VkCommandBuffer cmd, const OwnImage& src, const NVSDK_NGX_Resource_VK* r, VkImageLayout layout,
              VkImageUsageFlags usage, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h) {
    const auto& v = r->Resource.ImageViewInfo;
    const VkImage game = reinterpret_cast<VkImage>(v.Image);
    const VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    if (plain_view(r) && (usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {   // (usage not known: the storage store, NGX's
                                                                         // contract for an upscaler's output)
        vk_barrier_at(cmd, src.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, aspect, 0, 0);
        vk_barrier_at(cmd, game, layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, aspect, 0, 0);
        vk_copy(cmd, src.image, 0, 0, game, dx, dy, w, h);
        vk_barrier_at(cmd, game, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, layout, aspect, 0, 0);
        vk_barrier_at(cmd, src.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, aspect, 0, 0);
        return true;
    }
    if (usage && !(usage & VK_IMAGE_USAGE_STORAGE_BIT)) return false;
    const auto side = copy_side(r, VK_IMAGE_LAYOUT_GENERAL, false);
    vk_barrier_at(cmd, game, layout, VK_IMAGE_LAYOUT_GENERAL, aspect, side.mip, side.layer);
    const bool ok = nr::asi::wilsjo2_copy_vk(cmd, copy_side(src, VK_IMAGE_LAYOUT_GENERAL), false, 0, 0, side, dx, dy, w, h);
    vk_barrier_at(cmd, game, VK_IMAGE_LAYOUT_GENERAL, layout, aspect, side.mip, side.layer);
    return ok;
}

// The game's queue calls with the per-queue lock our submits take too. Two detour instances a call: [0] winevulkan's
// export, [1] the address the device's vkGetDeviceProcAddr gives when it is another one (vkQueueSubmit2KHR has no
// export). vkDeviceWaitIdle takes the lock of the queue our builds submit on (it needs every queue of the device).
struct QueueHold {
    VkQueue q;
    bool held;
    explicit QueueHold(VkQueue queue) : q(queue), held(nr::pe::vkdevice::lock_queue_held(queue)) {}
    ~QueueHold() { nr::pe::vkdevice::unlock_queue_held(q, held); }
};
PFN_vkQueueSubmit real_queue_submit[2] = {};
PFN_vkQueueSubmit2 real_queue_submit2[2] = {}, real_queue_submit2_khr[2] = {};
PFN_vkQueueWaitIdle real_queue_wait_idle[2] = {};
PFN_vkQueuePresentKHR real_queue_present[2] = {};
PFN_vkQueueBindSparse real_queue_bind_sparse[2] = {};
PFN_vkDeviceWaitIdle real_device_wait_idle[2] = {};
// The device and queue NR's Vulkan session runs on (the Vulkan route's, or DXVK's for the D3D11 route; null: none).
std::atomic<VkDevice> g_route_device{VK_NULL_HANDLE};
std::atomic<VkQueue> g_route_queue{VK_NULL_HANDLE};
std::atomic<uint32_t> g_route_family{~0u};   // g_route_queue's family (vkdevice::queue_for's answer; D3D11: DXVK's)
namespace receipts = nr::pe::receipts;
PFN_vkResetFences real_reset_fences[2] = {};
PFN_vkDestroyFence real_destroy_fence[2] = {};
std::atomic<bool> g_fence_hooks{false};
thread_local unsigned t_submit_depth = 0;
struct SubmitDepth { SubmitDepth() { ++t_submit_depth; } ~SubmitDepth() { --t_submit_depth; } };

template <int I> VKAPI_ATTR VkResult VKAPI_CALL hk_reset_fences(VkDevice d, uint32_t n, const VkFence* f) {
    std::lock_guard<std::recursive_mutex> guard(receipts::mutex);
    for (uint32_t i = 0; i < n; ++i) receipts::invalidate(d, f[i]);
    return real_reset_fences[I](d, n, f);
}
template <int I> VKAPI_ATTR void VKAPI_CALL hk_destroy_fence(VkDevice d, VkFence f, const VkAllocationCallbacks* a) {
    std::lock_guard<std::recursive_mutex> guard(receipts::mutex);
    receipts::invalidate(d, f);
    real_destroy_fence[I](d, f, a);
}
void end_receipts(VkDevice device) { receipts::end(device); }

// When the game's reset/destroy entry points are covered, its fence supplies the receipt. With no game fence,
// attach a pooled one to the original submit. Only an uncovered game fence requires another submit.
template<class Submit> VkResult tracked_submit(VkQueue q, VkFence game, const std::vector<nr::gpu::Ticket>& tickets,
        const std::vector<VkSemaphore>& sems, Submit submit, PFN_vkQueueSubmit fallback) {
    const VkDevice device = g_route_device.load();
    if (!device || (tickets.empty() && !receipts::watched(device, uint32_t(sems.size()), sems.data()))) return submit(game);
    const bool extra = game && !g_fence_hooks.load();
    auto receipt = receipts::acquire(device, extra ? VK_NULL_HANDLE : game);
    const VkResult result = submit(game ? game : receipt ? receipt->fence : VK_NULL_HANDLE);
    if (result != VK_SUCCESS) { receipts::cancel(receipt); return result; }
    if (extra && (!receipt || !fallback || fallback(q, 0, nullptr, receipt->fence) != VK_SUCCESS)) {
        receipts::cancel(receipt); receipt.reset();
    }
    receipts::submitted(receipt);
    for (const auto& t : tickets) t->submitted(receipt ? std::function<bool()>([receipt] { return receipts::done(receipt); }) : std::function<bool()>{});
    if (!receipt && !tickets.empty()) { static std::atomic<bool> said{false}; if (!said.exchange(true)) log("[nr] Vulkan: a submission with NR's recordings got no completion fence: they are taken as finished by the time rule (64 later submissions and 2 s; no completion proof)"); }
    for (VkSemaphore sem : sems) receipts::used(device, sem, receipt);
    return result;
}
template <int I> VKAPI_ATTR VkResult VKAPI_CALL hk_queue_submit(VkQueue q, uint32_t n, const VkSubmitInfo* s, VkFence f) {
    pace::submitted(q);
    if (t_submit_depth) return real_queue_submit[I](q, n, s, f);
    SubmitDepth depth;
    QueueHold hold(q);
    std::vector<nr::gpu::Ticket> tickets;
    std::vector<VkSemaphore> sems;
    for (uint32_t i = 0; s && i < n; ++i) {
        nr::asi::hudcap::vk_submitted(s[i].commandBufferCount, s[i].pCommandBuffers);
        for (uint32_t j = 0; j < s[i].commandBufferCount; ++j)
            if (auto t = nr::gpu::find(s[i].pCommandBuffers[j])) tickets.push_back(std::move(t));
        for (uint32_t j = 0; j < s[i].waitSemaphoreCount; ++j) sems.push_back(s[i].pWaitSemaphores[j]);
        for (uint32_t j = 0; j < s[i].signalSemaphoreCount; ++j) sems.push_back(s[i].pSignalSemaphores[j]);
    }
    return tracked_submit(q, f, tickets, sems, [&](VkFence fence) { return real_queue_submit[I](q, n, s, fence); }, real_queue_submit[I]);
}
VkResult tracked_submit2(PFN_vkQueueSubmit2 submit, PFN_vkQueueSubmit fallback, VkQueue q, uint32_t n, const VkSubmitInfo2* s, VkFence f) {
    if (t_submit_depth) return submit(q, n, s, f);
    SubmitDepth depth;
    QueueHold hold(q);
    nr::asi::hudcap::vk_submitted2(n, s);
    std::vector<nr::gpu::Ticket> tickets;
    std::vector<VkSemaphore> sems;
    for (uint32_t i = 0; s && i < n; ++i) {
        for (uint32_t j = 0; j < s[i].commandBufferInfoCount; ++j)
            if (auto t = nr::gpu::find(s[i].pCommandBufferInfos[j].commandBuffer)) tickets.push_back(std::move(t));
        for (uint32_t j = 0; j < s[i].waitSemaphoreInfoCount; ++j) sems.push_back(s[i].pWaitSemaphoreInfos[j].semaphore);
        for (uint32_t j = 0; j < s[i].signalSemaphoreInfoCount; ++j) sems.push_back(s[i].pSignalSemaphoreInfos[j].semaphore);
    }
    return tracked_submit(q, f, tickets, sems, [&](VkFence fence) { return submit(q, n, s, fence); }, fallback);
}
template <int I> VKAPI_ATTR VkResult VKAPI_CALL hk_queue_submit2(VkQueue q, uint32_t n, const VkSubmitInfo2* s, VkFence f) {
    pace::submitted(q);
    return tracked_submit2(real_queue_submit2[I], real_queue_submit[I] ? real_queue_submit[I] : real_queue_submit[0], q, n, s, f);
}
template <int I> VKAPI_ATTR VkResult VKAPI_CALL hk_queue_submit2_khr(VkQueue q, uint32_t n, const VkSubmitInfo2* s, VkFence f) {
    pace::submitted(q);
    return tracked_submit2(real_queue_submit2_khr[I], real_queue_submit[I] ? real_queue_submit[I] : real_queue_submit[0], q, n, s, f);
}
template <int I> VKAPI_ATTR VkResult VKAPI_CALL hk_queue_wait_idle(VkQueue q) {
    QueueHold hold(q);
    return real_queue_wait_idle[I](q);
}
// The Present layers of a native Vulkan game from the lowest present hook (null: the present as it came); see the
// Vulkan Present section.
thread_local VkResult t_present_failure = VK_SUCCESS;
// the game's present served in front of OptiScaler's detour (nr_vk_front_present), on its way down through the detour:
// it reaches the lowest hook from OptiScaler's module, still the game's frame end (taken there once)
thread_local bool t_front_game = false;
const VkPresentInfoKHR* vk_present_bottom(VkQueue q, const VkPresentInfoKHR* p, void* caller);
VkResult present_receipt(PFN_vkQueuePresentKHR present, VkQueue q, const VkPresentInfoKHR* p);
bool game_caller(void* address);
namespace pace { bool take(VkQueue q, const VkPresentInfoKHR* p, PFN_vkQueuePresentKHR real, VkResult* out); }
template <int I> VKAPI_ATTR VkResult VKAPI_CALL hk_queue_present(VkQueue q, const VkPresentInfoKHR* p) {
    nr::pe::watchdog::beat();   // a Vulkan game's frame (it has no DXGI Present)
    t_present_failure = VK_SUCCESS;
    // a Vulkan game's own present ends its frame (Anti-Latency / even frame pacing); D3D games' frames end at their DXGI Present
    const bool front = t_front_game;
    t_front_game = false;
    const bool vk_owned = g_vk_standalone.load(std::memory_order_acquire) || g_vk_swap_active.load(std::memory_order_acquire);
    const bool vk_game = (vk_owned || pace::api.load() != 1) && (front || game_caller(__builtin_return_address(0)));
    if (vk_game && g_vk_standalone.load(std::memory_order_acquire)) pace_chain_refresh();
    if (const VkPresentInfoKHR* mine = vk_present_bottom(q, p, __builtin_return_address(0))) p = mine;
    if (t_present_failure < 0) return t_present_failure;
    if (vk_game) pace::frame_end(2);
    VkResult r = VK_SUCCESS;
    // (not under the queue's lock: take() may wait for the presents it holds, which the pacer presents under that lock -
    // an earlier build deadlocked there when both switches went off)
    if (!pace::take(q, p, real_queue_present[I], &r)) {
        QueueHold hold(q);
        r = present_receipt(real_queue_present[I], q, p);
    }
    if (vk_game) pace::limiter(2);
    return r;
}
template <int I> VKAPI_ATTR VkResult VKAPI_CALL hk_queue_bind_sparse(VkQueue q, uint32_t n, const VkBindSparseInfo* b, VkFence f) {
    QueueHold hold(q);
    return real_queue_bind_sparse[I](q, n, b, f);
}
template <int I> VKAPI_ATTR VkResult VKAPI_CALL hk_device_wait_idle(VkDevice d) {
    // the lock of the queue our builds submit on, for that device only (another device's queues are not ours)
    QueueHold hold(d && d == g_route_device.load() ? g_route_queue.load() : VK_NULL_HANDLE);
    return real_device_wait_idle[I](d);
}

// `device`: the game's. 2 when every submit and present call the game can reach takes the lock, 1 when some cannot (a
// hook that did not take, or a submit / present entry missing), 0 when the command buffers' lifetime cannot be followed
// (our objects in the game's command buffers would be freed blind).
int hook_queue_calls(VkDevice device) {
    if (!nr::asi::hudcap::vk_lifetime(device)) return 0;
    HMODULE m = GetModuleHandleW(L"vulkan-1.dll");
    if (!m) return false;
    const auto gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(reinterpret_cast<void*>(GetProcAddress(m, "vkGetDeviceProcAddr")));
    struct Entry { const char* name; void* detour[2]; void** real[2]; bool needed; };
#define NR_QUEUE_ENTRY(name, hk, real, needed)                                                                          \
    Entry{name, {reinterpret_cast<void*>(&hk<0>), reinterpret_cast<void*>(&hk<1>)},                                     \
          {reinterpret_cast<void**>(&real[0]), reinterpret_cast<void**>(&real[1])}, needed}
    const Entry entries[] = {NR_QUEUE_ENTRY("vkQueueSubmit", hk_queue_submit, real_queue_submit, true),
                             NR_QUEUE_ENTRY("vkQueueSubmit2", hk_queue_submit2, real_queue_submit2, true),
                             NR_QUEUE_ENTRY("vkQueueSubmit2KHR", hk_queue_submit2_khr, real_queue_submit2_khr, false),
                             NR_QUEUE_ENTRY("vkQueueWaitIdle", hk_queue_wait_idle, real_queue_wait_idle, false),
                             NR_QUEUE_ENTRY("vkQueuePresentKHR", hk_queue_present, real_queue_present, true),
                             NR_QUEUE_ENTRY("vkQueueBindSparse", hk_queue_bind_sparse, real_queue_bind_sparse, false),
                             NR_QUEUE_ENTRY("vkDeviceWaitIdle", hk_device_wait_idle, real_device_wait_idle, false),
                             NR_QUEUE_ENTRY("vkResetFences", hk_reset_fences, real_reset_fences, false),
                             NR_QUEUE_ENTRY("vkDestroyFence", hk_destroy_fence, real_destroy_fence, false)};
#undef NR_QUEUE_ENTRY
    int hooked = 0, addresses = 0;
    bool covered = true, fences_covered = true;
    for (const Entry& e : entries) {
        void* exported = reinterpret_cast<void*>(GetProcAddress(m, e.name));
        void* asked = gdpa && device ? reinterpret_cast<void*>(gdpa(device, e.name)) : nullptr;
        void* targets[2] = {exported, asked && asked != exported ? asked : nullptr};
        bool any = false, missed = false;
        for (int i = 0; i < 2; ++i) {
            if (!targets[i]) continue;
            ++addresses;
            const MH_STATUS c = MH_CreateHook(targets[i], e.detour[i], e.real[i]);
            // ALREADY_CREATED: vkQueuePresentKHR's export, hooked at start (hook_present_beat), or a second route's
            // start; enabled again to be sure (ERROR_ENABLED: it is)
            const MH_STATUS en = c == MH_OK || c == MH_ERROR_ALREADY_CREATED ? MH_EnableHook(targets[i]) : c;
            if (en == MH_OK || en == MH_ERROR_ENABLED) {
                any = true;
                ++hooked;
            } else {
                missed = true;
                log("[nr] Vulkan route: %s (%p) could not be hooked", e.name, targets[i]);
            }
        }
        // a call the device has must take the lock; vkQueueSubmit / Submit2 / QueuePresentKHR must exist and take it
        if (missed || (e.needed && !any)) covered = false;
        if (!std::strcmp(e.name, "vkResetFences") || !std::strcmp(e.name, "vkDestroyFence")) fences_covered &= any && !missed;
    }
    g_fence_hooks.store(fences_covered);
    // NR_TEST_QUEUE_PARTIAL=1 (tests): as if a call were not covered (the hooks stay as made)
    static const bool partial = [] { const char* e = std::getenv("NR_TEST_QUEUE_PARTIAL"); return e && e[0] == '1'; }();
    if (partial) covered = false;
    log("[nr] Vulkan route: %d of %d queue-call addresses take the queue's lock%s", hooked, addresses,
        covered ? "" : " - a submit or present call is not covered");
    return covered ? 2 : 1;
}

// At start, or when the game loads vulkan-1.dll later (fg_library_loaded): its vkQueuePresentKHR, so a Vulkan game's
// frames tell the watchdog the game runs (it has no DXGI Present); it takes the queue's lock only once the locks are on
// (hook_queue_calls counts it as hooked then).
void hook_swapchains(HMODULE winevulkan);
void hook_present_beat(HMODULE mod) {
    HMODULE m = mod ? mod : GetModuleHandleW(L"vulkan-1.dll");
    if (!m) {
        static std::atomic<bool> said_missing{false};
        if (!said_missing.exchange(true, std::memory_order_relaxed))
            log("[nr] vulkan-1.dll's vkQueuePresentKHR could not be hooked: a Vulkan game's frames are not seen by the "
                "stall watch");
        return;
    }
    static std::atomic<bool> started{false};
    if (started.load(std::memory_order_acquire)) return;
    m = pin_vulkan_loader(mod);
    if (!m || started.exchange(true, std::memory_order_acq_rel)) return;
    hook_swapchains(m);
    void* fn = reinterpret_cast<void*>(GetProcAddress(m, "vkQueuePresentKHR"));
    if (!fn || MH_CreateHook(fn, reinterpret_cast<void*>(&hk_queue_present<0>), reinterpret_cast<void**>(&real_queue_present[0])) != MH_OK ||
        MH_EnableHook(fn) != MH_OK)
        log("[nr] vulkan-1.dll's vkQueuePresentKHR could not be hooked: a Vulkan game's frames are not seen by the "
            "stall watch");
}

// The first Vulkan evaluate: the game's device (the newest one made; OptiScaler's own CreateFeature1 says which when
// it was seen), its queue, the model's Vulkan session. Once; false from then on when it could not be done.
bool vk_route_ready(VkDevice wanted) {
    if (g_vk_is_dxvk) return false;   // one Vulkan session a process: it serves the D3D11 route here
    if (!g_destroy_hooked.load(std::memory_order_acquire)) {   // vulkan-1.dll there by now, the notification missed it
        if (HMODULE m = GetModuleHandleW(L"vulkan-1.dll")) {
            hook_device_creation(m);
            hook_present_beat(m);
        }
    }
    if (!g_destroy_hooked.load(std::memory_order_acquire)) return false;   // said at start
    if (g_vk.tried) {
        if (g_vk.ready || !g_vk.retry_ms || GetTickCount64() < g_vk.retry_ms) return g_vk.ready;
        g_vk.tried = false;   // the session's start failed: once more (5 s later)
        g_vk.dev = SeenDevice{};
    }
    bool from_ngx = false;
    {
        std::lock_guard<std::mutex> guard(g_devices_lock);
        // the device OptiScaler's CreateFeature1 named; else the newest one the game made itself (not one of
        // vkd3d-proton's or DXVK's: OptiScaler's own D3D12 device for an upscaler bridged to D3D12); else the newest.
        const bool unseen = test_device_unseen();
        for (auto it = g_devices.rbegin(); !unseen && it != g_devices.rend() && !g_vk.dev.device; ++it)
            if (wanted ? it->device == wanted : !it->translator) g_vk.dev = *it;
        // (none of the game's own: the device NGX's Vulkan init was given, below, before the newest of any)
        if (!unseen && !g_vk.dev.device && !wanted && !g_devices.empty() && !g_ngx_vk.device) g_vk.dev = g_devices.back();
        // its creation not seen (this module loaded after it): the device NGX's Vulkan init was given, its queue the
        // first of a graphics family (the game's queues are not known: the one nearly every game makes)
        if (!g_vk.dev.device && g_ngx_vk.device && (!wanted || wanted == g_ngx_vk.device)) {
            g_vk.dev = g_ngx_vk;
            nr::pe::vulkan_entry_points();
            uint32_t n = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(g_vk.dev.physical, &n, nullptr);
            std::vector<VkQueueFamilyProperties> fam(n);
            vkGetPhysicalDeviceQueueFamilyProperties(g_vk.dev.physical, &n, fam.data());
            for (uint32_t i = 0; i < n && g_vk.dev.families.empty(); ++i)
                if (fam[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { g_vk.dev.families = {i}; g_vk.dev.counts = {1}; }
            static bool said = false;
            if (!said) {
                said = true;
                log("[nr] Vulkan route: the game's device was not seen being made; the one NGX's Vulkan init was given is "
                    "taken (%p), its queue the first of family %d", static_cast<void*>(g_vk.dev.device),
                    g_vk.dev.families.empty() ? -1 : int(g_vk.dev.families[0]));
            }
            if (g_vk.dev.families.empty()) g_vk.dev = SeenDevice{};
            else from_ngx = true;
        }
    }
    // HUD FIX's capture and the images' usage from now on (the creation hooks a seen device got at its vkCreateDevice)
    if (from_ngx) nr::asi::hudcap::vk_device(g_vk.dev.device, false);
    if (!g_vk.dev.device || !g_vk.dev.instance || !g_vk.dev.physical) {
        // asked again at the next evaluate (a device made later, or the named one recorded later): said once
        static bool said = false;
        if (!said) {
            said = true;
            log("[nr] Vulkan route: the game's Vulkan device was not seen being made (vulkan-1.dll's vkCreateDevice / "
                "vkGetInstanceProcAddr); NR does not run on it");
        }
        g_vk.dev = SeenDevice{};
        return false;
    }
    g_vk.tried = true;
    nr::pe::vulkan_entry_points();
    vkGetPhysicalDeviceMemoryProperties(g_vk.dev.physical, &g_vk.memory);
    nr::pe::vkdevice::enable_queue_locks();   // before the hooks: no queue call enters unlocked and leaves locked
    static int coverage = -1;   // the hooks once (a retry keeps them)
    if (coverage < 0) coverage = hook_queue_calls(g_vk.dev.device);
    if (coverage == 0) {
        log("[nr] Vulkan route: the game's command buffers cannot be followed (their lifetime calls could not be "
            "hooked); NR does not run on this Vulkan game");
        return false;
    }
    if (coverage == 1) {   // as 0.0.7 (no lock at all): the covered calls wait for our submits, the others do not
        static bool said = false;
        if (!said) {
            said = true;
            log("[nr] Vulkan route: not every queue call of the game takes the lock our background submits take; NR runs "
                "(as 0.0.7, which had no such lock) - a game calling an uncovered one at the same moment as our build "
                "could collide");
        }
    }
    nr::pe::vkdevice::note_device(g_vk.dev.instance, g_vk.dev.physical, g_vk.dev.device, g_vk.dev.families);
    nr::asi::wilsjo2_vk_device(g_vk.dev.device, g_vk.dev.physical);
    const int rc = test_fault("vk_init") ? int(NVSDK_NGX_Result_Fail)
                                         : nr::dlssnr::vk_init(g_vk.dev.instance, g_vk.dev.physical, g_vk.dev.device);
    {
        VkQueue queue = VK_NULL_HANDLE;
        uint32_t family = 0;
        nr::pe::vkdevice::queue_for(g_vk.dev.device, &queue, &family);
        g_route_queue.store(queue);
        g_route_family.store(queue ? family : ~0u);
        g_route_device.store(g_vk.dev.device);
    }
    if (rc != int(NVSDK_NGX_Result_Success)) {
        static bool said = false;
        if (!said) {
            said = true;
            log("[nr] Vulkan route: the model's Vulkan session could not start (0x%08X); NR does not run - tried again "
                "every 5 s", unsigned(rc));
        }
        g_vk.retry_ms = GetTickCount64() + 5000;
        return false;
    }
    g_vk.ready = true;
    g_vk.retry_ms = 0;
    log("[nr] Vulkan route: NR runs in OptiScaler's Vulkan evaluate (device %p)", static_cast<void*>(g_vk.dev.device));
    return true;
}

struct VkLayerState {
    OwnImage pq[3];
    uint32_t pq_index = 0;
    nr::pe::Processing processing = nr::pe::Processing::kRenoDX;
    Feature* nr[2] = {};                    // the model's feature for each placement: 0 after, 1 before
    nr::asi::Wilsjo2VkOwner* w2[2] = {};    // wilsjo2: its state for each placement
};
void vk_layer_release(VkLayerState& l) {
    for (auto& p : l.pq) retire_image(p);
    for (Feature*& f : l.nr)
        if (f) { nr::dlssnr::release_vk(f); f = nullptr; }
    for (nr::asi::Wilsjo2VkOwner*& o : l.w2)
        if (o) { nr::asi::wilsjo2_vk_release(o); o = nullptr; }
}
// What the game's Vulkan evaluate carries for NR (as Frame / read_frame for D3D12; the extents are the resources').
struct VkFrame {
    const NVSDK_NGX_Resource_VK *color = nullptr, *output = nullptr, *depth = nullptr, *motion = nullptr, *exposure = nullptr;
    const char* color_key = "Color";
    uint32_t color_x = 0, color_y = 0, render_w = 0, render_h = 0, out_x = 0, out_y = 0, out_w = 0, out_h = 0;
    uint32_t subrect_w = 0, subrect_h = 0;   // DLSS.Render.Subrect.Dimensions as given (0: not given)
    Rect depth_rect, motion_rect;
    uint32_t flags = 0;
    bool flags_known = false, reset = false;
    float pre_exposure = 1.0f, exposure_scale = 1.0f, mv_x = 1.0f, mv_y = 1.0f;
    // the layouts the images are in during the call: NGX's Vulkan contract, or what DXVK says (a D3D11 game)
    VkImageLayout color_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, output_layout = VK_IMAGE_LAYOUT_GENERAL,
                  depth_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                  motion_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                  exposure_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    // the images' usage when known (DXVK says it on D3D11, the game's vkCreateImage on Vulkan; 0: NGX's contract
    // assumed, vk_ref)
    VkImageUsageFlags output_usage = 0, depth_usage = 0, motion_usage = 0, color_usage = 0, exposure_usage = 0;
};

struct VkTracked {
    OwnImage tool_input[3];
    nr::frame_pair::History tool_history;
    void clear_tool_inputs() {
        if (!tool_history.width) return;
        for (auto& input : tool_input) retire_image(input);
        tool_history = {};
    }
    OwnImage hold_guides[3];
    VkFrame hold_input;
    nr::asi::Wilsjo2VkFrame hold_w2;
    bool hold_inputs_ready = false;
    uint32_t hold_encoding = 0; float hold_white = 0.f;

    int feature = -1;
    VkDevice device = VK_NULL_HANDLE;   // the device OptiScaler's CreateFeature1 named (null: not said)
    bool flags_known = false;
    uint32_t flags = 0;
    CreateSizes create;                 // its create block's sizes (as Tracked)
    std::map<int, VkLayerState> layers;
    uint64_t chain_version = 0;
    OwnImage copy, out_copy;
    // (a dynamic resolution) the region size the copy was last used at, and whether it has moved: then made at the colour's extent
    uint32_t copy_w = 0, copy_h = 0;
    bool copy_drs = false;
    OwnImage guides[3];                 // depth, motion, exposure where read through their views (vk_plain_guides)
    OwnImage out_whole;                 // the output where it cannot be used in place (run_after_vk)
    OwnImage inspect_off, inspect_on;   // [Inspect]: the frame before the compared layers, and after them
    OwnImage hold;                      // [Inspect] HoldFrame: the chosen layer's input, held (`held`)
    bool held = false;
    int hold_layer = -1;                // as HoldCopy: the row it was held for, its last use
    ULONGLONG hold_ms = 0;
    bool said = false;
};
std::unordered_map<uint32_t, VkTracked> g_vk_features;   // g_lock
VkDevice g_vk_created_on = VK_NULL_HANDLE;                // the device OptiScaler's last CreateFeature1 named

void vk_forget(VkTracked& t) {
    for (auto& [n, l] : t.layers) vk_layer_release(l);
    t.layers.clear();
    retire_image(t.copy);
    retire_image(t.out_copy);
    for (auto& im : t.guides) retire_image(im);
    retire_image(t.out_whole);
    t.clear_tool_inputs();
    retire_image(t.inspect_off);
    retire_image(t.inspect_on);
    retire_image(t.hold);
    for (auto& im : t.hold_guides) retire_image(im);
    t.hold_inputs_ready = false;
    if (t.held) g_hold_released.insert(t.hold_layer);
    t.held = false;
}

void vk_present_forget();
void forget_vk_swapchains(VkDevice device);
void vk_route_teardown(VkDevice device) {
    std::lock_guard<std::mutex> guard(g_lock);
    if (g_vk_created_on == device) g_vk_created_on = VK_NULL_HANDLE;
    // features made on that device: never served again
    for (auto it = g_vk_features.begin(); it != g_vk_features.end();)
        if (it->second.device == device) { vk_forget(it->second); it = g_vk_features.erase(it); } else ++it;
    if (g_vk_is_dxvk || !g_vk.tried || device != g_vk.dev.device || !g_vk.ready)
        forget_vk_swapchains(device);
    if (g_vk_is_dxvk || !g_vk.tried || device != g_vk.dev.device) return;
    if (!g_vk.ready) {   // the route had picked it and failed to start: another device may be tried again; whatever
                         // the start made on it before it failed goes with it
        nr::asi::wilsjo2_vk_device_destroyed();
        nr::dlssnr::vk_device_destroyed();
        g_route_device.store(VK_NULL_HANDLE);
        g_route_queue.store(VK_NULL_HANDLE);
        g_vk = VkRoute{};
        return;
    }
    log("[nr] Vulkan route: the game destroys device %p, NR's session runs on it: everything of NR's on it goes now",
        static_cast<void*>(device));
    {   // its queues idle (our builds submit on the game's queue: under its lock)
        QueueHold hold(g_route_queue.load());
        // winevulkan's own (the detour's trampoline when it is hooked: this lock is taken already)
        PFN_vkDeviceWaitIdle wait = real_device_wait_idle[0];
        if (!wait)
            if (HMODULE m = GetModuleHandleW(L"vulkan-1.dll"))
                wait = reinterpret_cast<PFN_vkDeviceWaitIdle>(reinterpret_cast<void*>(GetProcAddress(m, "vkDeviceWaitIdle")));
        if (wait) wait(device);
    }
    // features of other devices stay known (a later route on their device serves them); only their state on this
    // device goes (they have none unless the route ran them: it runs features of its own device only)
    for (auto& [id, t] : g_vk_features) vk_forget(t);
    vk_present_forget();   // the Present layers' state and images, our present command buffers
    for (auto& r : g_retired_images) destroy_image(r.im);
    g_retired_images.clear();
    nr::asi::wilsjo2_vk_device_destroyed();
    nr::dlssnr::vk_device_destroyed();
    g_route_device.store(VK_NULL_HANDLE);
    g_route_queue.store(VK_NULL_HANDLE);
    g_vk = VkRoute{};   // a later Vulkan evaluate may start the route on the game's next device
}

void vk_track(NVSDK_NGX_Handle** out, NVSDK_NGX_Feature feature, NVSDK_NGX_Parameter* p, VkDevice device,
              CreateBlock block) {
    create_block_after(block, p);
    std::lock_guard<std::mutex> guard(g_lock);
    VkTracked& t = g_vk_features[(*out)->Id];
    vk_forget(t);
    t = VkTracked{};
    t.feature = int(feature);
    t.device = device;
    t.create = block.sizes;
    if (device) g_vk_created_on = device;
    t.flags = block.flags;
    t.flags_known = block.flags_known;
    log("[nr] OptiScaler Vulkan feature %u made: NGX feature %d, flags 0x%x%s", (*out)->Id, int(feature), t.flags,
        t.flags_known ? "" : " (not given)");
}
NVSDK_NGX_Result NR_NGX_MSABI hk_vk_create1(VkDevice dev, VkCommandBuffer cmd, NVSDK_NGX_Feature feature,
                                           NVSDK_NGX_Parameter* p, NVSDK_NGX_Handle** out) {
    const CreateBlock block = create_block_before(p);
    const NVSDK_NGX_Result r = real_vk_create1(dev, cmd, feature, p, out);
    if (r == NVSDK_NGX_Result_Success && out && *out) vk_track(out, feature, p, dev, block);
    return r;
}
NVSDK_NGX_Result NR_NGX_MSABI hk_vk_create(VkCommandBuffer cmd, NVSDK_NGX_Feature feature, NVSDK_NGX_Parameter* p,
                                          NVSDK_NGX_Handle** out) {
    const CreateBlock block = create_block_before(p);
    const NVSDK_NGX_Result r = real_vk_create(cmd, feature, p, out);
    if (r == NVSDK_NGX_Result_Success && out && *out) vk_track(out, feature, p, VK_NULL_HANDLE, block);
    return r;
}
NVSDK_NGX_Result NR_NGX_MSABI hk_vk_release(NVSDK_NGX_Handle* h) {
    if (h) {
        std::lock_guard<std::mutex> guard(g_lock);
        auto it = g_vk_features.find(h->Id);
        if (it != g_vk_features.end()) { vk_forget(it->second); g_vk_features.erase(it); }
    }
    return real_vk_release(h);
}

// An NGX Vulkan resource as the model takes it.
// `usage`: the image's usage when known (DXVK says it on D3D11), else 0: what NGX's contract implies is taken
// (sampled + transfer, storage when written) - an NGX Vulkan resource does not carry it.
nr::dlssnr::VkImageRef vk_ref(const NVSDK_NGX_Resource_VK* r, VkImageLayout layout, bool written, VkImageUsageFlags usage = 0) {
    nr::dlssnr::VkImageRef out;
    if (!r || r->Type != NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW || !r->Resource.ImageViewInfo.Image) return out;
    const auto& i = r->Resource.ImageViewInfo;
    out.image = uint64_t(reinterpret_cast<uintptr_t>(i.Image));
    out.format = i.Format; out.width = i.Width; out.height = i.Height;
    out.layout = uint32_t(layout);
    out.usage = usage ? usage
                      : VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                            (written || r->ReadWrite ? VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT : 0u);
    return out;
}
nr::dlssnr::VkImageRef own_ref(const OwnImage& im) {
    nr::dlssnr::VkImageRef out;
    out.image = uint64_t(reinterpret_cast<uintptr_t>(im.image));
    out.format = im.format; out.width = im.width; out.height = im.height;
    out.layout = uint32_t(VK_IMAGE_LAYOUT_GENERAL);
    out.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    return out;
}
const NVSDK_NGX_Resource_VK* vk_resource(const NVSDK_NGX_Parameter* p, const char* name, const char* rr_name) {
    void* v = nullptr;
    if (p->Get(name, &v) == NVSDK_NGX_Result_Success && v) return static_cast<const NVSDK_NGX_Resource_VK*>(v);
    if (rr_name && p->Get(rr_name, &v) == NVSDK_NGX_Result_Success && v) return static_cast<const NVSDK_NGX_Resource_VK*>(v);
    return nullptr;
}
bool vk_float(uint32_t f) {
    switch (VkFormat(f)) {
        case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R32G32B32A32_SFLOAT: case VK_FORMAT_R32G32B32_SFLOAT:
        case VK_FORMAT_R16G16B16_SFLOAT:   // as 0.0.7's Vulkan NR (FormatCanHoldLinearHdr)
        case VK_FORMAT_B10G11R11_UFLOAT_PACK32: case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32:
            return true;
        default:
            return false;
    }
}


bool read_frame_dims(const NVSDK_NGX_Parameter* p, VkFrame& f, const CreateSizes& create);
// OptiScaler.ini [InitFlags]' overrides of the game's DLSS flags (AutoExposure, HDR, DepthInverted, DisplayResolution:
// true / false, else the game's), as OptiScaler's Vulkan feature applies them and 0.0.7's Vulkan NR got them with it.
// Read again every 5 s: a change made in OptiScaler's menu reaches NR once it is saved (Save Settings) - the menu's
// unsaved values live only inside OptiScaler (a plugin of the official OptiScaler has no way to them).
// Not taken: OptiScaler's [OutputScaling] rule (Enabled with render size = display size: low-resolution vectors). It is
// for its upscaler, whose target is then the display size times the multiplier; NR works on the game's own output, the
// display size the vectors are given in - with dynamic resolution the rule would scale them wrongly for NR.
uint32_t optiscaler_init_flags(uint32_t flags) {
    struct Key { const char* name; uint32_t bit; bool set_when_true; };
    static const Key kKeys[] = {{"AutoExposure", kFlagAutoExposure, true}, {"HDR", kFlagIsHdr, true},
                                {"DepthInverted", kFlagDepthInverted, true}, {"DisplayResolution", kFlagMvLowRes, false}};
    static int forced[4] = {-1, -1, -1, -1};   // -1 the game's, 0 false, 1 true
    static ULONGLONG read = 0;
    const ULONGLONG now = GetTickCount64();
    if (!read || now - read >= 5000) {
        read = now;
        char path[MAX_PATH * 4 + 32];
        std::snprintf(path, sizeof path, "%s\\OptiScaler.ini", nr::pe::module_folder());
        for (int i = 0; i < 4; ++i) {
            char v[16] = {};
            nr::u8::profile("InitFlags", kKeys[i].name, "", v, sizeof v, path);
            forced[i] = _stricmp(v, "true") == 0 ? 1 : _stricmp(v, "false") == 0 ? 0 : -1;
        }
    }
    for (int i = 0; i < 4; ++i) {
        if (forced[i] < 0) continue;
        const bool on = (forced[i] == 1) == kKeys[i].set_when_true;   // DisplayResolution true = not low-res vectors
        flags = on ? (flags | kKeys[i].bit) : (flags & ~kKeys[i].bit);
    }
    return flags;
}
bool read_vk_frame(const NVSDK_NGX_Parameter* p, const VkTracked& t, VkFrame& f) {
    f.color = vk_resource(p, "Color", "DLSSD.Color");
    void* probe = nullptr;
    if (p->Get("Color", &probe) != NVSDK_NGX_Result_Success || !probe) f.color_key = "DLSSD.Color";
    f.output = vk_resource(p, "Output", "DLSSD.Output");
    f.depth = vk_resource(p, "Depth", "DLSSD.Depth");
    f.motion = vk_resource(p, "MotionVectors", "DLSSD.MotionVectors");
    f.exposure = vk_resource(p, "ExposureTexture", nullptr);
    if (!f.depth && !reuse_needs_vectors_only()) return false;
    if (f.depth && (f.depth->Type != NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW || !f.depth->Resource.ImageViewInfo.Image)) return false;
    for (const NVSDK_NGX_Resource_VK* r : {f.color, f.output, f.motion})
        if (!r || r->Type != NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW || !r->Resource.ImageViewInfo.Image) return false;
    if (f.exposure && (f.exposure->Type != NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW || !f.exposure->Resource.ImageViewInfo.Image))
        f.exposure = nullptr;
    // The inputs' layouts stay SHADER_READ_ONLY_OPTIMAL whatever their ReadWrite says: ReadWrite is the image's
    // storage (UAV) use, not its layout - OptiScaler's own upscalers take every input as COMPUTE_READ (FFXFeature_Vk:
    // FFX_API_RESOURCE_STATE_COMPUTE_READ, ReadWrite only adds the UAV usage), so a game it runs keeps them there.
    // (10-27: taking ReadWrite as GENERAL, as the 0.0.7 fork did for depth / motion, read the stand-ins' storage-usage
    // guides from the wrong layout: gates/vkinputs.sh failed.)
    // a view at another mip level or array layer, or with its channels reordered, is read through that view (copy_in,
    // vk_plain_guides); the images' usage where the game's vkCreateImage was seen
    f.color_usage = seen_usage(f.color);
    f.output_usage = seen_usage(f.output);
    f.depth_usage = seen_usage(f.depth);
    f.motion_usage = seen_usage(f.motion);
    f.exposure_usage = seen_usage(f.exposure);
    f.flags_known = t.flags_known;
    f.flags = t.flags;
    if (!f.flags_known) {
        int flags = 0;
        if (p->Get("DLSS.Feature.Create.Flags", &flags) == NVSDK_NGX_Result_Success) { f.flags = uint32_t(flags); f.flags_known = true; }
    }
    if (f.flags_known) f.flags = optiscaler_init_flags(f.flags);
    return read_frame_dims(p, f, t.create);
}
// The extents, regions and scalars of the call (as read_frame does on D3D12; the extents are the images').
bool read_frame_dims(const NVSDK_NGX_Parameter* p, VkFrame& f, const CreateSizes& create) {
    const auto& ci = f.color->Resource.ImageViewInfo;
    const auto& oi = f.output->Resource.ImageViewInfo;
    f.render_w = f.subrect_w = get_uint(p, "DLSS.Render.Subrect.Dimensions.Width");
    f.render_h = f.subrect_h = get_uint(p, "DLSS.Render.Subrect.Dimensions.Height");
    if (!f.render_w || !f.render_h)   // as read_frame
        evaluate_render_size(p, create, ci.Width, ci.Height, &f.render_w, &f.render_h);
    f.color_x = get_uint(p, "DLSS.Input.Color.Subrect.Base.X");
    f.color_y = get_uint(p, "DLSS.Input.Color.Subrect.Base.Y");
    if (!ci.Width || !ci.Height) return false;
    f.out_x = create.out_subrects != 0 ? get_uint(p, "DLSS.Output.Subrect.Base.X") : 0;   // (as read_frame)
    f.out_y = create.out_subrects != 0 ? get_uint(p, "DLSS.Output.Subrect.Base.Y") : 0;
    output_size(p, create, oi.Width, oi.Height, &f.out_w, &f.out_h);
    if (!f.out_w || !f.out_h) { f.out_w = oi.Width; f.out_h = oi.Height; }
    if (f.out_x >= oi.Width || f.out_y >= oi.Height) { f.out_x = f.out_y = 0; }
    f.out_w = std::min<uint32_t>(f.out_w, oi.Width - f.out_x);
    f.out_h = std::min<uint32_t>(f.out_h, oi.Height - f.out_y);
    f.depth_rect = {get_uint(p, "DLSS.Input.Depth.Subrect.Base.X"), get_uint(p, "DLSS.Input.Depth.Subrect.Base.Y"), f.render_w,
                    f.render_h};
    const bool low_res_mv = !f.flags_known || (f.flags & kFlagMvLowRes) != 0;
    f.motion_rect = {motion_base(p, true), motion_base(p, false),
                     low_res_mv ? f.render_w : f.out_w, low_res_mv ? f.render_h : f.out_h};
    if (f.depth) {
        const auto& d = f.depth->Resource.ImageViewInfo;
        if (!fit_guide(f.depth_rect, d.Width, d.Height)) return false;
    }
    if (f.motion) {
        const auto& d = f.motion->Resource.ImageViewInfo;
        if (!fit_guide(f.motion_rect, d.Width, d.Height)) return false;
    }
    f.reset = get_uint(p, "Reset") != 0;
    if (!get_float(p, "DLSS.Pre.Exposure", &f.pre_exposure) || !(f.pre_exposure > 1e-6f) || !std::isfinite(f.pre_exposure)) f.pre_exposure = 1.0f;
    if (!get_float(p, "DLSS.Exposure.Scale", &f.exposure_scale) || !(f.exposure_scale > 0.0f) || !std::isfinite(f.exposure_scale)) f.exposure_scale = 1.0f;
    if (!get_float(p, "MV.Scale.X", &f.mv_x) || !std::isfinite(f.mv_x) || f.mv_x == 0.0f) f.mv_x = 1.0f;
    if (!get_float(p, "MV.Scale.Y", &f.mv_y) || !std::isfinite(f.mv_y) || f.mv_y == 0.0f) f.mv_y = 1.0f;
    return true;
}

// The depth, motion vectors and exposure as every layer reads them where they are (sampled, and a transfer source for
// the copies some take): where the call's view or the image does not allow that (another mip level or array layer,
// reordered channels, no such use), read through the view into images of ours (copy_in) the frame uses instead, in
// SHADER_READ_ONLY_OPTIMAL. False when depth or motion cannot be read (the frame is not run on); an exposure that
// cannot is left out.
bool vk_plain_guides(VkCommandBuffer cmd, VkTracked& t, VkFrame& f) {
    const NVSDK_NGX_Resource_VK** r[3] = {&f.depth, &f.motion, &f.exposure};
    VkImageLayout* layout[3] = {&f.depth_layout, &f.motion_layout, &f.exposure_layout};
    VkImageUsageFlags* usage[3] = {&f.depth_usage, &f.motion_usage, &f.exposure_usage};
    for (int i = 0; i < 3; ++i) {
        if (!*r[i]) continue;
        if (usable_in_place(*r[i], *usage[i], VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) continue;
        const auto& v = (*r[i])->Resource.ImageViewInfo;
        if (!copy_in(cmd, *r[i], *layout[i], *usage[i], 0, 0, v.Width, v.Height, t.guides[i],
                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, true)) {
            static bool said[3] = {};
            if (!said[i]) {
                said[i] = true;
                log("[nr] Vulkan route: the %s could not be read through its view; %s", i == 0 ? "depth" : i == 1 ? "motion vectors" : "exposure texture",
                    i == 2 ? "NR runs without it" : "NR does not run on such frames");
            }
            if (i < 2) return false;
            f.exposure = nullptr;
            continue;
        }
        *r[i] = &t.guides[i].ngx;
        *layout[i] = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        *usage[i] = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;   // ours
    }
    return true;
}

// The wilsjo2 processing's view of the frame (as wilsjo2_frame does on D3D12): the guides and the exposure where the
// call has them (SHADER_READ_ONLY_OPTIMAL), the guide regions clipped to the images.
nr::asi::Wilsjo2VkImage w2_image(const NVSDK_NGX_Resource_VK* r, VkImageLayout layout) {
    nr::asi::Wilsjo2VkImage out;
    if (!r || r->Type != NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW || !r->Resource.ImageViewInfo.Image) return out;
    const auto& i = r->Resource.ImageViewInfo;
    out.image = reinterpret_cast<VkImage>(i.Image);
    out.format = VkFormat(i.Format);
    out.width = i.Width; out.height = i.Height;
    out.layout = layout;
    return out;
}
Rect vk_guide_subrect(const NVSDK_NGX_Resource_VK* r, uint32_t want_w, uint32_t want_h, uint32_t x, uint32_t y) {
    if (!r) return {};
    const uint32_t aw = r->Resource.ImageViewInfo.Width, ah = r->Resource.ImageViewInfo.Height;
    Rect out;
    out.x = std::min(x, aw);
    out.y = std::min(y, ah);
    const uint32_t vw = aw - out.x, vh = ah - out.y;
    out.width = std::min(want_w ? want_w : vw, vw);
    out.height = std::min(want_h ? want_h : vh, vh);
    return out;
}
nr::asi::Wilsjo2VkFrame wilsjo2_vk_frame(const NVSDK_NGX_Parameter* p, const VkFrame& f) {
    nr::asi::Wilsjo2VkFrame w;
    w.depth = w2_image(f.depth, f.depth_layout);
    w.motion = w2_image(f.motion, f.motion_layout);
    w.exposure = w2_image(f.exposure, f.exposure_layout);
    w.flags = f.flags_known ? f.flags : 0u;
    // 4.4: IsHDR (or AutoExposure, OptiScaler fix 5) and the authority, a float format: after the upscaler the output
    // (else the colour), before it the colour - the image processed there (0.0.7's Vulkan NR: the colour's format;
    // a float colour with a UNORM output is linear light before the upscaler)
    const uint32_t authority = (f.output ? f.output : f.color)->Resource.ImageViewInfo.Format;
    const bool says_hdr = f.flags_known && (f.flags & (kFlagIsHdr | kFlagAutoExposure)) != 0;
    w.hdr = says_hdr && vk_float(authority);
    w.hdr_before = says_hdr && vk_float((f.color ? f.color : f.output)->Resource.ImageViewInfo.Format);
    w.reset = f.reset;
    w.pre_exposure = f.pre_exposure;
    w.mv_x = std::isfinite(f.mv_x) && f.mv_x != 0.0f ? f.mv_x : 1.0f;
    w.mv_y = std::isfinite(f.mv_y) && f.mv_y != 0.0f ? f.mv_y : 1.0f;
    // (display-size vectors the image cannot hold: the part it holds, vk_guide_subrect - 0.0.7's GuideSubrect)
    const bool low_res_mv = !f.flags_known || (f.flags & kFlagMvLowRes) != 0;
    w.depth_rect = vk_guide_subrect(f.depth, f.subrect_w, f.subrect_h, get_uint(p, "DLSS.Input.Depth.Subrect.Base.X"),
                                    get_uint(p, "DLSS.Input.Depth.Subrect.Base.Y"));
    w.motion_rect = vk_guide_subrect(f.motion, low_res_mv ? f.subrect_w : f.out_w, low_res_mv ? f.subrect_h : f.out_h,
                                     motion_base(p, true), motion_base(p, false));
    return w;
}
// As wilsjo2_before_ok: the colour at origin 0 and a valid active extent (`aw` x `ah`).
bool wilsjo2_vk_before_ok(const VkFrame& f, uint32_t* aw, uint32_t* ah) {
    const auto& ci = f.color->Resource.ImageViewInfo;
    const uint32_t cw = ci.Width, ch = ci.Height;
    *aw = f.subrect_w; *ah = f.subrect_h;
    if (!*aw && !*ah) { *aw = cw; *ah = ch; }
    const bool active_ok = cw >= 1 && ch >= 1 && cw <= 16384 && ch <= 16384 && *aw && *ah && *aw <= cw && *ah <= ch;
    // the colour is read through its view (copy_in): any mip level, array layer or level count
    return !f.color_x && !f.color_y && active_ok;
}

// A RenoDX layer on `target` (GENERAL, in place), as run_renodx does on D3D12.
void run_renodx_vk(VkCommandBuffer cmd, VkLayerState& ls, const Layer& layer, int placement, const VkFrame& f,
                   const nr::dlssnr::VkImageRef& target, uint32_t w, uint32_t h) {
    Feature*& feature = ls.nr[placement];
    if (!feature) {
        int rc = 0;
        feature = nr::dlssnr::create_vk_asi(w, h, &rc);
        if (!feature) { log("[nr] Vulkan route: NR feature could not be made (0x%08X)", unsigned(rc)); return; }
    }
    // the image processed decides (before the upscaler the colour, as 0.0.7's Vulkan NR)
    const bool hdr = f.flags_known && (f.flags & (kFlagIsHdr | kFlagAutoExposure)) != 0 &&
                     vk_float((placement == 1 ? f.color : f.output)->Resource.ImageViewInfo.Format);
    namespace route = nr::pe::renodx_route;
    route::note_pass(f.flags_known ? f.flags : 0u, f.exposure_scale, f.render_w, f.render_h, f.out_w, f.out_h);
    route::Frame rf;
    rf.before_upscale = placement == 1;
    rf.pre_exposure = f.pre_exposure;
    const bool exposure = f.exposure && f.exposure->Type == NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW &&
                          f.exposure->Resource.ImageViewInfo.Image;
    if (exposure) {   // read in GENERAL by the RenoDX stage: moved there for the call, and back
        const auto& e = f.exposure->Resource.ImageViewInfo;
        rf.vk_exposure = uint64_t(reinterpret_cast<uintptr_t>(e.Image));
        rf.vk_exposure_format = e.Format; rf.vk_exposure_width = e.Width; rf.vk_exposure_height = e.Height;
        vk_barrier(cmd, reinterpret_cast<VkImage>(e.Image), f.exposure_layout, VK_IMAGE_LAYOUT_GENERAL);
    }
    route::begin_run(rf);
    route::note_encode(hdr, w, h);
    {
        route::CallStyle style(true);
        route::CallSettings settings(&layer.cfg.renodx.values);
        route::CallNetwork network(layer.network);
        route::CallLayer number(row_number(layer));
        nr::dlssnr::evaluate_vk_asi(cmd, feature, target, target,
                                    vk_ref(f.depth, f.depth_layout, false, f.depth_usage),
                                    vk_ref(f.motion, f.motion_layout, false, f.motion_usage), w, h, f.depth_rect,
                                    f.motion_rect, (f.flags & kFlagDepthInverted) ? 1 : 0, f.reset || hold_released(row_number(layer)) ? 1 : 0,
                                    nr::dlssnr::Controls6{}, f.mv_x, f.mv_y);
    }
    cmd = nr::pe::present_tail(cmd);   // (its network in our parts - nr::pe::PresentPieces: what follows, in the last)
    route::end_run();
    if (exposure)
        vk_barrier(cmd, reinterpret_cast<VkImage>(f.exposure->Resource.ImageViewInfo.Image), VK_IMAGE_LAYOUT_GENERAL,
                   f.exposure_layout);
}

// The layers of the NR chain by placement for one evaluate (as hk_evaluate sorts them on D3D12): the feature's layer
// states matched to the chain first (as match_layers). `who` names the games, for NR Control's notes.
struct VkPlan {
    std::shared_ptr<const Chain> chain;   // the chain the pointers below are into, held for the whole evaluate
    std::vector<const Layer*> before, after;
    bool before_renodx = false;
    bool present = false;                 // the chain has Present layers (the route's Present path runs them)
    bool present_takes = false;           // and that path is alive: they run after this evaluate (D3D12's present_takes)
    uint32_t w2_aw = 0, w2_ah = 0;
};
struct VkPresentPath;
bool vk_present_alive(const VkPresentPath& P);
// `present`: the route's Present path (its layers are left to it; while it has not run, their rows say what they wait
// for).
void plan_layers_vk(VkTracked& t, const VkFrame& f, bool nr_on, const char* who, VkPlan& plan, const VkPresentPath& present) {
    plan.chain = chain_now();
    const std::shared_ptr<const Chain>& chain = plan.chain;
    if (t.chain_version != chain->version) {   // as match_layers
        t.chain_version = chain->version;
        for (auto it = t.layers.begin(); it != t.layers.end();) {
            const bool keep = std::any_of(chain->layers.begin(), chain->layers.end(), [&](const Layer& l) {
                return l.cfg.number == it->first && l.cfg.processing == it->second.processing;
            });
            if (keep) { ++it; continue; }
            vk_layer_release(it->second);
            it = t.layers.erase(it);
        }
    }
    // The layers by placement, as on D3D12 (hk_evaluate): before Ray Reconstruction too; a wilsjo2 layer before only
    // where its own conditions allow, and with an output subrect away from the origin not at all. Present
    // layers run at the game's present only (never here).
    const bool w2_before_ok = wilsjo2_vk_before_ok(f, &plan.w2_aw, &plan.w2_ah);
    for (const Layer& l : chain->layers) {
        if (refuse_reuse_placement(l)) continue;
        const bool wilsjo2 = l.cfg.processing == nr::pe::Processing::kWilsjo2;
        if (present_layer(l)) {
            plan.present = true;
            if (vk_present_alive(present)) plan.present_takes = true;
            else layer_note(l, 2, 3, "waits for a Present of the game's");
            continue;
        }
        if (!f.depth) { layer_note(l, l.cfg.placement == nr::pe::Placement::kBefore ? 1 : 0, 3, "the game did not supply depth"); continue; }
        if (wilsjo2 && (f.out_x || f.out_y)) {
            layer_note(l, 0, 3, "the output is a region away from the corner");
            continue;
        }
        const bool want_before = l.cfg.placement == nr::pe::Placement::kBefore;
        const bool b = want_before && (!wilsjo2 || w2_before_ok);
        (b ? plan.before : plan.after).push_back(&l);
        plan.before_renodx |= b && !wilsjo2;
        const char* note = want_before && !b ? "after the upscaler: this frame does not allow before" : "";
        layer_note(l, b ? 1u : 0u, wilsjo2 && !nr_on ? 3u : 1u, wilsjo2 && !nr_on ? "NR is off (toggle key)" : note);
    }
}

// ---- [Inspect] on the Vulkan and D3D11 routes (as inspect_copy / inspect_show on D3D12) -----------------------------
// `frame` (GENERAL, whole, w x h) copied into `im` (made in its format and size; GENERAL after).
bool vk_inspect_copy(VkCommandBuffer cmd, OwnImage& im, VkImage frame, VkFormat format, uint32_t w, uint32_t h) {
    if (!ensure_image(im, format, w, h)) return false;
    vk_barrier(cmd, frame, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    vk_barrier(cmd, im.image, im.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vk_copy(cmd, frame, 0, 0, im.image, 0, 0, w, h);
    vk_barrier(cmd, frame, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
    vk_barrier(cmd, im.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
    im.layout = VK_IMAGE_LAYOUT_GENERAL;
    return true;
}
// [Inspect] HoldFrame before the chosen layer runs on `frame` (GENERAL, whole), as hold_frame on D3D12.
void vk_hold_frame(VkCommandBuffer cmd, const nr::pe::InspectConfig& ic, VkTracked& t, VkImage frame, VkFormat format,
                   uint32_t w, uint32_t h, int row) {
    if (!ic.hold) {
        if (t.held) g_hold_released.insert(t.hold_layer);
        t.held = false;
        return;
    }
    const ULONGLONG now = GetTickCount64();
    if (t.held && (t.hold_layer != row || t.hold.format != format || t.hold.width != w ||
                   t.hold.height != h)) {   // another layer, a pause, a new size: the old one back to live
        g_hold_released.insert(t.hold_layer);
        t.held = false;
    }
    t.hold_layer = row;
    t.hold_ms = now;
    if (!t.held) { t.hold_inputs_ready = false; t.held = vk_inspect_copy(cmd, t.hold, frame, format, w, h); return; }
    vk_barrier(cmd, t.hold.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    vk_barrier(cmd, frame, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vk_copy(cmd, t.hold.image, 0, 0, frame, 0, 0, w, h);
    vk_barrier(cmd, frame, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
    vk_barrier(cmd, t.hold.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
}

bool vk_hold_inputs(VkCommandBuffer cmd, VkTracked& t, VkFrame& f, nr::asi::Wilsjo2VkFrame& wf) {
    if (!t.held) return false;
    if (!t.hold_inputs_ready) {
        const NVSDK_NGX_Resource_VK* src[] = {f.depth, f.motion, f.exposure};
        const VkImageLayout layout[] = {f.depth_layout, f.motion_layout, f.exposure_layout};
        for (auto& im : t.hold_guides) retire_image(im);
        for (int i = 0; i < 3; ++i) if (src[i] && src[i]->Resource.ImageViewInfo.Image) {
            const auto& d = src[i]->Resource.ImageViewInfo;
            if (!ensure_image(t.hold_guides[i], VkFormat(d.Format), d.Width, d.Height, true)) { t.held = false; return false; }
        }
        for (int i = 0; i < 3; ++i) if (t.hold_guides[i].image) {
            auto& dst = t.hold_guides[i];
            const auto& d = src[i]->Resource.ImageViewInfo;
            const auto image = reinterpret_cast<VkImage>(d.Image);
            const VkImageAspectFlags aspect = depth_format(dst.format) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT; b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            b.oldLayout = layout[i]; b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.image = image;
            const bool stencil = dst.format == VK_FORMAT_D16_UNORM_S8_UINT || dst.format == VK_FORMAT_D24_UNORM_S8_UINT ||
                                 dst.format == VK_FORMAT_D32_SFLOAT_S8_UINT;
            b.subresourceRange = {aspect | (stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0u), 0, 1, 0, 1};
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
            VkImageMemoryBarrier out = b; out.srcAccessMask = 0; out.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            out.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; out.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; out.image = dst.image;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &out);
            VkImageCopy copy{}; copy.srcSubresource = copy.dstSubresource = {aspect, 0, 0, 1}; copy.extent = {dst.width, dst.height, 1};
            vkCmdCopyImage(cmd, image, b.newLayout, dst.image, out.newLayout, 1, &copy);
            b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT; b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            std::swap(b.oldLayout, b.newLayout);
            out.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; out.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            out.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; out.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            const VkImageMemoryBarrier back[] = {b, out};
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 2, back);
            dst.layout = out.newLayout;
        }
        t.hold_input = f; t.hold_w2 = wf;
        auto& hf = t.hold_input; auto& hw = t.hold_w2;
        hf.depth = t.hold_guides[0].image ? &t.hold_guides[0].ngx : nullptr;
        hf.motion = t.hold_guides[1].image ? &t.hold_guides[1].ngx : nullptr;
        hf.exposure = t.hold_guides[2].image ? &t.hold_guides[2].ngx : nullptr;
        hf.depth_layout = hf.motion_layout = hf.exposure_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        nr::asi::Wilsjo2VkImage* wi[] = {&hw.depth, &hw.motion, &hw.exposure};
        for (int i = 0; i < 3; ++i) {
            const auto& im = t.hold_guides[i];
            *wi[i] = {im.image, im.format, im.width, im.height, im.layout,
                VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        }
        hf.depth_usage = hf.motion_usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        t.hold_inputs_ready = true;
    }
    const auto* color = f.color; const auto* output = f.output;
    f = t.hold_input; wf = t.hold_w2; f.color = color; f.output = output;
    t.hold_input.reset = t.hold_w2.reset = false;
    return true;
}

nr::asi::Wilsjo2VkImage w2_of(const OwnImage& im) {
    nr::asi::Wilsjo2VkImage g;
    g.image = im.image; g.format = im.format; g.width = im.width; g.height = im.height; g.layout = VK_IMAGE_LAYOUT_GENERAL;
    g.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
              VK_IMAGE_USAGE_TRANSFER_DST_BIT;   // ensure_image's (not a guide's)
    return g;
}
// After the compared layers: `frame` (GENERAL) shown as [Inspect] asks - the frame before them (ApplyModel off), or
// the comparison of before (t.inspect_off, taken by vk_inspect_copy) and now.
void vk_inspect_show(VkCommandBuffer cmd, const nr::pe::InspectConfig& ic, VkTracked& t, VkImage frame, VkFormat format,
                     uint32_t w, uint32_t h, OwnImage* paired = nullptr) {
    OwnImage& off = paired ? *paired : t.inspect_off;
    if (!off.image || off.format != format || off.width != w || off.height != h) return;
    if (!ic.apply_model) {
        vk_barrier(cmd, off.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        vk_barrier(cmd, frame, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vk_copy(cmd, off.image, 0, 0, frame, 0, 0, w, h);
        vk_barrier(cmd, frame, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
        vk_barrier(cmd, off.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
        return;
    }
    if (!vk_inspect_copy(cmd, t.inspect_on, frame, format, w, h)) return;
    nr::asi::Wilsjo2VkImage target;
    target.image = frame; target.format = format; target.width = w; target.height = h;
    target.layout = VK_IMAGE_LAYOUT_GENERAL;
    nr::asi::wilsjo2_inspect_vk(cmd, w2_of(off), w2_of(t.inspect_on), target, w, h, ic.compare, ic.split, ic.zoom,
                                ic.swap, true);
}

void run_after_one(VkCommandBuffer cmd, VkTracked& t2, const Layer& layer, const VkFrame& f,
                   const nr::asi::Wilsjo2VkFrame& wf, bool nr_on, VkImage output, bool whole);

// The layers after the upscaler on its output (f.output, in f.output_layout), in place, recorded into `cmd`.
// `ic`: [Inspect] (the comparison spans these layers when they are the last that run, or holds the chosen one).
// `final_here`: no layer runs at Present after these (the comparison of the final picture is theirs).
void run_after_vk(VkCommandBuffer cmd, VkTracked& t2, const std::vector<const Layer*>& after, const VkFrame& f,
                  const nr::asi::Wilsjo2VkFrame& wf, bool nr_on, const nr::pe::InspectConfig& ic, bool final_here) {
    // The layers read and write the output where it is (sampled, storage; transfer for the copies some make): where
    // its view or its usage does not allow that, they run on our copy of it, read through its view, written back
    // after them (0.0.7's after-SR NR ran on an image of its own too).
    const VkImageUsageFlags in_place = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                                       VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (!usable_in_place(f.output, f.output_usage, in_place)) {
        const auto& gi = f.output->Resource.ImageViewInfo;
        static bool said = false;
        if (!copy_in(cmd, f.output, f.output_layout, f.output_usage, 0, 0, gi.Width, gi.Height, t2.out_whole,
                     VK_IMAGE_LAYOUT_GENERAL, false, true)) {
            if (!said) { said = true; log("[nr] Vulkan route: the upscaler's output cannot be read here; the layers after it do not run"); }
            return;
        }
        if (!said) { said = true; log("[nr] Vulkan route: the layers after the upscaler run on a copy of its output (its view or usage does not allow them in place)"); }
        VkFrame g = f;
        g.output = &t2.out_whole.ngx;
        g.output_layout = VK_IMAGE_LAYOUT_GENERAL;
        g.output_usage = in_place;   // ours (ensure_image: storage, sampled, transfer both ways). Not 0: 0 is "not
                                     // known" (usable_in_place: sampled only) - the copy was taken for not in place
                                     // again, and the layers never ran (10-27, vkinputs mip1 / nosrc after the upscaler)
        run_after_vk(cmd, t2, after, g, wf, nr_on, ic, final_here);
        cmd = nr::pe::present_tail(cmd);
        if (!copy_out(cmd, t2.out_whole, f.output, f.output_layout, f.output_usage, 0, 0, gi.Width, gi.Height)) {
            static bool said_back = false;
            if (!said_back) { said_back = true; log("[nr] Vulkan route: the layers' answer could not be written back into the upscaler's output"); }
        }
        return;
    }
    const auto& oi = f.output->Resource.ImageViewInfo;
    const VkImage output = reinterpret_cast<VkImage>(oi.Image);
    const bool whole = !f.out_x && !f.out_y && oi.Width == f.out_w && oi.Height == f.out_h;
    size_t ia = 0, ib = 0;
    const bool inspect = nr_on && inspect_span(ic, after, final_here, &ia, &ib) && f.output_layout == VK_IMAGE_LAYOUT_GENERAL;
    const long held = f.output_layout == VK_IMAGE_LAYOUT_GENERAL ? chosen_index(ic, after) : -1;
    const VkFrame live_frame = f; const auto live_wf = wf;
    for (size_t k = 0; k < after.size(); ++k) {
        VkFrame f = live_frame; auto wf = live_wf;
        const Layer* l = after[k];
        if (long(k) == held) vk_hold_frame(cmd, ic, t2, output, VkFormat(oi.Format), oi.Width, oi.Height, row_number(*l));
        if (long(k) == held && ic.hold) vk_hold_inputs(cmd, t2, f, wf);
        if (inspect && k == ia) vk_inspect_copy(cmd, t2.inspect_off, output, VkFormat(oi.Format), oi.Width, oi.Height);
        run_after_one(cmd, t2, *l, f, wf, nr_on, output, whole);
        cmd = nr::pe::present_tail(cmd);
        if (inspect && k == ib) vk_inspect_show(cmd, ic, t2, output, VkFormat(oi.Format), oi.Width, oi.Height);
    }
}

// One layer of run_after_vk.
void run_after_one(VkCommandBuffer cmd, VkTracked& t2, const Layer& layer, const VkFrame& f,
                   const nr::asi::Wilsjo2VkFrame& wf, bool nr_on, VkImage output, bool whole) {
    const auto& oi = f.output->Resource.ImageViewInfo;
    const Layer* l = &layer;
    {
        VkLayerState& ls = t2.layers[l->cfg.number];
        ls.processing = l->cfg.processing;
        if (l->cfg.processing == nr::pe::Processing::kWilsjo2) {
            // on the whole output image (the native extent)
            if (!nr_on) return;
            if (!ls.w2[0]) ls.w2[0] = nr::asi::wilsjo2_vk_owner();
            nr::pe::renodx_route::CallNetwork network(l->network);
            nr::pe::renodx_route::CallLayer number(row_number(*l));
            nr::asi::Wilsjo2VkImage target;
            target.image = output; target.format = VkFormat(oi.Format); target.width = oi.Width; target.height = oi.Height;
            target.layout = f.output_layout;
            // what the output is taken to allow wherever its usage is not known (vk_ref's, as the RenoDX layers read it)
            target.usage = VkImageUsageFlags(vk_ref(f.output, f.output_layout, true, f.output_usage).usage);
            nr::asi::Wilsjo2VkFrame wr = wf;
            wr.reset = wr.reset || hold_released(row_number(*l));
            nr::asi::wilsjo2_run_vk(cmd, *ls.w2[0], wr, l->w2, target, oi.Width, oi.Height, false);
        } else if (whole) {
            run_renodx_vk(cmd, ls, *l, 0, f, vk_ref(f.output, f.output_layout, true, f.output_usage), f.out_w, f.out_h);
        } else if (ensure_image(t2.out_copy, VkFormat(oi.Format), f.out_w, f.out_h)) {
            vk_barrier(cmd, output, f.output_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            vk_barrier(cmd, t2.out_copy.image, t2.out_copy.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            vk_copy(cmd, output, f.out_x, f.out_y, t2.out_copy.image, 0, 0, f.out_w, f.out_h);
            vk_barrier(cmd, t2.out_copy.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
            run_renodx_vk(cmd, ls, *l, 0, f, own_ref(t2.out_copy), f.out_w, f.out_h);
            cmd = nr::pe::present_tail(cmd);
            vk_barrier(cmd, t2.out_copy.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            vk_barrier(cmd, output, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            vk_copy(cmd, t2.out_copy.image, 0, 0, output, f.out_x, f.out_y, f.out_w, f.out_h);
            vk_barrier(cmd, output, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, f.output_layout);
            vk_barrier(cmd, t2.out_copy.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
            t2.out_copy.layout = VK_IMAGE_LAYOUT_GENERAL;
        }
    }
}

void run_before_one(VkCommandBuffer cmd, VkTracked& t, const Layer& layer, const VkFrame& f,
                    const nr::asi::Wilsjo2VkFrame& wf, bool nr_on, const nr::dlssnr::VkImageRef& copy, uint32_t rw,
                    uint32_t rh);

// The layers before the upscaler on `copy` (our image or texture with the colour's region, GENERAL, rw x rh).
// `ic`: [Inspect], `final_here`: no layer runs after these (the comparison of the final picture is theirs).
void run_before_vk(VkCommandBuffer cmd, VkTracked& t, const std::vector<const Layer*>& before, const VkFrame& f,
                   const nr::asi::Wilsjo2VkFrame& wf, bool nr_on, const nr::dlssnr::VkImageRef& copy, uint32_t rw,
                   uint32_t rh, const nr::pe::InspectConfig& ic, bool final_here) {
    const VkImage frame = reinterpret_cast<VkImage>(uintptr_t(copy.image));
    const VkFormat format = VkFormat(copy.format);
    size_t ia = 0, ib = 0;
    const bool inspect = nr_on && inspect_span(ic, before, final_here, &ia, &ib) &&
                         VkImageLayout(copy.layout) == VK_IMAGE_LAYOUT_GENERAL;
    const long held = VkImageLayout(copy.layout) == VK_IMAGE_LAYOUT_GENERAL ? chosen_index(ic, before) : -1;
    const VkFrame live_frame = f; const auto live_wf = wf;
    for (size_t k = 0; k < before.size(); ++k) {
        VkFrame f = live_frame; auto wf = live_wf;
        const Layer* l = before[k];
        if (long(k) == held) vk_hold_frame(cmd, ic, t, frame, format, rw, rh, row_number(*l));
        if (long(k) == held && ic.hold) vk_hold_inputs(cmd, t, f, wf);
        if (inspect && k == ia) vk_inspect_copy(cmd, t.inspect_off, frame, format, rw, rh);
        run_before_one(cmd, t, *l, f, wf, nr_on, copy, rw, rh);
        cmd = nr::pe::present_tail(cmd);
        if (inspect && k == ib) vk_inspect_show(cmd, ic, t, frame, format, rw, rh);
    }
}

// One layer of run_before_vk.
void run_before_one(VkCommandBuffer cmd, VkTracked& t, const Layer& layer, const VkFrame& f,
                    const nr::asi::Wilsjo2VkFrame& wf, bool nr_on, const nr::dlssnr::VkImageRef& copy, uint32_t rw,
                    uint32_t rh) {
    const Layer* l = &layer;
    {
        VkLayerState& ls = t.layers[l->cfg.number];
        ls.processing = l->cfg.processing;
        if (l->cfg.processing == nr::pe::Processing::kRenoDX) {
            run_renodx_vk(cmd, ls, *l, 1, f, copy, rw, rh);
        } else if (nr_on) {
            if (!ls.w2[1]) ls.w2[1] = nr::asi::wilsjo2_vk_owner();
            nr::pe::renodx_route::CallNetwork network(l->network);
            nr::pe::renodx_route::CallLayer number(row_number(*l));
            nr::asi::Wilsjo2VkImage target;
            target.image = reinterpret_cast<VkImage>(uintptr_t(copy.image)); target.format = VkFormat(copy.format);
            target.width = rw; target.height = rh; target.layout = VkImageLayout(copy.layout);
            if (copy.width > rw || copy.height > rh) { target.extent_w = copy.width; target.extent_h = copy.height; }
            target.usage = VkImageUsageFlags(copy.usage);
            nr::asi::Wilsjo2VkFrame wr = wf;
            wr.reset = wr.reset || hold_released(row_number(*l));
            wr.out_w = f.out_w; wr.out_h = f.out_h;
            nr::asi::wilsjo2_run_vk(cmd, *ls.w2[1], wr, l->w2, target, rw, rh, true);
        }
    }
}

// ---- Present layers on the model's Vulkan session (D3D11 games through DXVK, native Vulkan games) ------------------
// The rules of present_layers (D3D12) on a frame of ours in GENERAL: the back buffer's (or swap-chain image's) copy,
// the layers placed at Present run on it in layer order, the copy goes back. Guides: copies of the game's depth and
// motion vectors taken at its evaluates (VkGuideSet), the newest fresh one of the frame's aspect for RenoDX (none:
// neutral guides, NRPresentGuides as on D3D12), the newest not yet used of exactly the frame's size for wilsjo2.
// These presents are the game's own (before OptiScaler's frame generation, where it has one): one game frame
// a present, so no cadence (D3D12's present_layers counts DLSS-G's generated presents; none reach these).
struct VkGuideSet {
    bool pending_evaluate = false;
    uint32_t feature=0;
    nr::dlssnr::VkImageRef depth, motion;   // as the present reads them (filled by the route before the run)
    nr::asi::Wilsjo2VkFrame w2;             // the wilsjo2 view (its depth / motion = the images above)
    Rect depth_rect, motion_rect;
    bool inverted = false, reset = false;
    float mv_x = 1.0f, mv_y = 1.0f;
    uint64_t serial = 0;                    // 0: empty
    uint64_t captured_at = 0;               // presents seen at the capture
    ULONGLONG captured_ms = 0;
    uint32_t out_w = 0, out_h = 0;          // the upscaler's output
};
struct VkPresentLayer {
    uint8_t input_age=0;
    uint32_t w = 0, h = 0;                  // RenoDX: its feature's extent
    bool real_guides = false;
    uint64_t consumed = 0, consumed_present = 0;
    bool w2_reset = true;
};
struct VkPresentPath {
    const char* who = "";                   // the games, for the log
    VkTracked vk;                           // the layers' features (nr[0], w2[0]) and the [Inspect] images
    std::map<int, VkPresentLayer> layers;
    std::vector<VkGuideSet> sets = std::vector<VkGuideSet>(kPresentGuideSets);
    uint64_t presents = 0, serial = 0, chain_version = 0;
    OwnImage frame, hudless;                // this swap chain's copies
    OwnImage stage;                         // the blits' way in and out of an *_SRGB swap chain (its UNORM twin)
    OwnImage xfer;                          // the copy bridge's picture (a swap chain not shared with NR's family)
    bool said_xfer = false;
    OwnImage linear, encoded;               // wilsjo2's HDR10 finished picture (as D3D12's)
    // HUD FIX (hudfix.comp): the frame before the layers and the counts (R32_UINT, kHudStatsW x kHudStatsH)
    struct HudInput {
        OwnImage back, clean, stats;
        uint64_t tick=0, version=0;
    };
    HudInput hud_inputs[3];
    uint64_t guide_history[3]{};
    uint64_t hud_tick=0;
    void clear_hud_inputs() {
        for (auto& slot : hud_inputs) {
            retire_image(slot.back); retire_image(slot.clean); retire_image(slot.stats);
            slot={};
        }
        std::fill_n(guide_history,3,0); hud_tick=0;
    }
    OwnImage hud_back, hud_stats;
    bool hud_said = false;
    std::atomic<bool> wanted{false};        // the chain has Present layers (evaluates copy guides)
    std::atomic<uint64_t> served_ms{0};     // a present of the game's last reached the layers
    std::atomic<uint64_t> checked_ms{0};    // present_due's
    std::atomic<uint64_t> top_ms{0};        // served at the game's own call (the lower hook then leaves it)
    bool said_blit = false;                 // the blits' fallback said (vk_present_layers)
    bool unusable = false;
    explicit VkPresentPath(const char* games) : who(games) {}
};
VkPresentPath g_vk_present{"Vulkan games"};    // native Vulkan games (vk_present_layers), under g_lock
VkPresentPath g_d11_present{"D3D11 games"};    // D3D11 games (d11_present_layers), under g_lock

// As present_due (D3D12): while the chain has Present layers every present, else twice a second.
bool vk_present_due(VkPresentPath& P) {
    if (P.wanted.load()) return true;
    const uint64_t now = GetTickCount64();
    if (now - P.checked_ms.load() < 500) return false;
    P.checked_ms = now;
    return true;
}
// Whether this route's Present is alive (a present of the game's reached the layers within a second): the evaluates
// leave the Present layers' rows to it; else they say what the layers wait for.
bool vk_present_alive(const VkPresentPath& P) { return GetTickCount64() - P.served_ms.load() <= 1000; }

// The oldest set no present still reads (the route's command buffers are ordered on one queue: none is), for a new
// capture; its serial etc. set by the caller once the copies are recorded.
// A swap chain can be one or two Presents behind another on the same Vulkan device.
template<class Retained>
size_t oldest_free_guide(const VkPresentPath& path, Retained retained) {
    size_t oldest = path.sets.size();
    for (size_t i = 0; i < path.sets.size(); ++i) {
        const uint64_t serial = path.sets[i].serial;
        if (!serial) return i;
        if (!retained(serial) && (oldest == path.sets.size() || serial < path.sets[oldest].serial))
            oldest = i;
    }
    return oldest;
}
bool holds_guide(const VkPresentPath& path, uint64_t serial) {
    const auto& history = path.guide_history;
    return std::find(std::begin(history), std::end(history), serial) != std::end(history);
}
void vk_guide_stamp(VkPresentPath& P, VkGuideSet& g, const VkFrame& f,uint32_t feature) {
    g.feature=feature;
    g.depth_rect = f.depth_rect;
    g.motion_rect = f.motion_rect;
    g.inverted = (f.flags & kFlagDepthInverted) != 0;
    g.reset = f.reset;
    g.mv_x = f.mv_x; g.mv_y = f.mv_y;
    g.pending_evaluate = true;
    g.serial = ++P.serial;
    g.captured_at = P.presents;
    g.captured_ms = GetTickCount64();
    g.out_w = f.out_w; g.out_h = f.out_h;
}

// The layers of the chain placed at Present (layer order); layers gone or switched processing let go of theirs.
std::vector<const Layer*> vk_present_plan(VkPresentPath& P, const std::shared_ptr<const Chain>& chain) {
    std::vector<const Layer*> layers;
    for (const Layer& l : chain->layers)
        if (present_layer(l)) layers.push_back(&l);
    P.wanted = !layers.empty();
    if (P.hud_tick && std::none_of(layers.begin(),layers.end(),[](const Layer* l){return delayed_layer(*l);})) P.clear_hud_inputs();
    if (P.vk.tool_history.width &&
        (layers.empty() || (!chain->inspect.compare && chain->inspect.apply_model && !nr::pe::screenshot::wants_final())))
        P.vk.clear_tool_inputs();
    if (P.chain_version != chain->version) {
        P.chain_version = chain->version;
        for (auto it = P.vk.layers.begin(); it != P.vk.layers.end();) {
            const bool keep = std::any_of(layers.begin(), layers.end(), [&](const Layer* l) {
                return l->cfg.number == it->first && l->cfg.processing == it->second.processing;
            });
            if (keep) { ++it; continue; }
            vk_layer_release(it->second);
            P.layers.erase(it->first);
            it = P.vk.layers.erase(it);
        }
    }
    return layers;
}

struct VkPresentRun { const Layer* layer; uint32_t encoding; float white; };
// The back buffer's (or swap-chain image's) encodings, in DXGI's terms (as present_layers on D3D12): RenoDX's by present_encoding, wilsjo2's finished
// picture 1 SDR, 2 PQ, 3 scRGB, 0 refused - an 8-bit BGRA back buffer taken as its RGBA twin (the stage
// writes it through a view of its own format).
uint32_t w2_present_encoding(int space, bool space_set, DXGI_FORMAT format,bool extended_sdr) {
    const int s = space_set ? space
                            : int(format == DXGI_FORMAT_R16G16B16A16_FLOAT ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709
                                                                          : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
    const bool b8or10 = format == DXGI_FORMAT_R8G8B8A8_UNORM || format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                        format == DXGI_FORMAT_R10G10B10A2_UNORM;
    if (extended_sdr && s==DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 &&
        (format==DXGI_FORMAT_R16G16B16A16_FLOAT || format==DXGI_FORMAT_R16G16B16A16_UNORM || format==DXGI_FORMAT_R11G11B10_FLOAT)) return 1;
    return s == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 ? (format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 3u : 0u)
           : s == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ? (b8or10 ? 2u : 0u)
           : s == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 ? ((b8or10 || format == DXGI_FORMAT_R16G16B16A16_FLOAT || format == DXGI_FORMAT_R11G11B10_FLOAT) ? 1u : 0u) : 0u;
}

// The runs for `layers` on a back buffer of this encoding (rows of the refused ones say so).
std::vector<VkPresentRun> present_runs(const std::vector<const Layer*>& layers, int space, bool space_set,
                                       DXGI_FORMAT format, float windows_white, bool plain, bool* unusable,
                                       int api_id = -1, const char* place = nullptr, IDXGISwapChain* sc = nullptr) {
    std::vector<VkPresentRun> runs;
    const uint32_t w2_default=plain?w2_present_encoding(space,space_set,format):0;
    for (const Layer* l : layers) {
        if (!renodx_layer(*l)) {
            const uint32_t w2e=w2_default?w2_default:plain && l->w2.frame_reuse?w2_present_encoding(space,space_set,format,true):0;
            if (w2e) runs.push_back({l, w2e, 203.0f});
            else layer_note(*l, 2, 3, "Present cannot serve this swap chain's colour format (wilsjo2)");
            continue;
        }
        const nr::renodx::Settings& rs = l->cfg.renodx.values;
        PresentEncodingSource enc_src = rs.present_encoding == 0
            ? PresentEncodingSource::kAuto : PresentEncodingSource::kOverride;
        const uint32_t e = plain ? present_encoding(rs, space, space_set, format, &enc_src) : 0u;
        if (api_id >= 0 && place)
            log_renodx_present_encoding(api_id, uint8_t(api_id == 1 ? 3u : 4u), place, row_number(*l), format, space_set, space, e,
                                        rs.present_encoding, enc_src, true, sc);
        if (!e) {
            *unusable = true;
            layer_note(*l, 2, 3, "Present cannot serve this swap chain's colour format");
            if(reuse_layer(*l))nr::pe::control::layer_reuse_failed(row_number(*l),nr::frame_reuse::unsupported_format);
            continue;
        }
        runs.push_back({l, e, e == 1u ? 0.f : present_white_of(rs, windows_white)});
    }
    return runs;
}

// This Present's HUD-less frame (HUD FIX's capture, nr_asi_hudcap.hpp; image null: none): the layers run on it and the
// composition is against it (source 2). Without one HUD FIX does nothing on these routes.
struct VkHudless {
    nr::asi::Wilsjo2VkImage image;   // its layout as handed (copied from, left so)
};

// The frame before the layers kept for HUD FIX (its images made), the HUD-less frame copied into `frame`.
bool vk_hud_begin(VkCommandBuffer cmd, VkPresentPath& P, VkImage frame, VkFormat format, uint32_t w, uint32_t h,
                  const VkHudless& hl) {
    if (!ensure_image(P.hud_back, format, w, h) || !ensure_image(P.hud_stats, VK_FORMAT_R32_UINT, kHudStatsW, kHudStatsH)) {
        if (!P.hud_said) { P.hud_said = true; log("[nr] HUD FIX (%s): its images could not be made; it does not run", P.who); }
        return false;
    }
    for (OwnImage* im : {&P.hud_back, &P.hud_stats})
        if (im->layout != VK_IMAGE_LAYOUT_GENERAL) {
            vk_barrier(cmd, im->image, im->layout, VK_IMAGE_LAYOUT_GENERAL);
            im->layout = VK_IMAGE_LAYOUT_GENERAL;
        }
    vk_barrier(cmd, frame, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    vk_barrier(cmd, P.hud_back.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vk_copy(cmd, frame, 0, 0, P.hud_back.image, 0, 0, w, h);
    vk_barrier(cmd, P.hud_back.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
    vk_barrier(cmd, frame, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
    if (hl.image.image) {   // the layers run on the frame without its HUD
        const VkImageLayout at = hl.image.layout;
        vk_barrier(cmd, hl.image.image, at, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        vk_barrier(cmd, frame, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vk_copy(cmd, hl.image.image, 0, 0, frame, 0, 0, w, h);
        vk_barrier(cmd, frame, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
        vk_barrier(cmd, hl.image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, at);
    }
    return true;
}
// After the layers: the composition into `frame`.
void vk_hud_end(VkCommandBuffer cmd, OwnImage& back, OwnImage& stats, const nr::pe::HudFixConfig& hud, VkImage frame, VkFormat format,
                uint32_t w, uint32_t h, const VkHudless& hl) {
    nr::asi::HudFixVkImages im;
    im.back = w2_of(back);
    im.stats = w2_of(stats);
    im.frame.image = frame; im.frame.format = format; im.frame.width = w; im.frame.height = h;
    im.frame.layout = VK_IMAGE_LAYOUT_GENERAL;
    im.hudless = hl.image;
    if (!nr::asi::hudfix_vk(cmd, im, w, h, 2u, hud.show_mask)) {
        if (hl.image.image) {   // the layers ran on the copy without the HUD: the frame as the game drew it goes back
            vk_barrier(cmd, back.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            vk_barrier(cmd, frame, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            vk_copy(cmd, back.image, 0, 0, frame, 0, 0, w, h);
            vk_barrier(cmd, frame, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
            vk_barrier(cmd, back.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
        }
        nr::pe::control::hud_facts("nothing this frame: its composition could not be recorded", nullptr, nullptr, nullptr);
    }
}

// `frame` (ours, GENERAL, w x h, `format`): the runs on it in order, recorded into `cmd`. True when a layer changed it.

// `from`: when given, `frame` does not hold the picture yet - the first layer, a RenoDX one, reads it from
// `from` (the game's back buffer, in its layout) and stores its answer into `frame`; anything that reads `frame` before
// then has it copied in first. `*filled` (with `from`): whether `frame` holds the picture now.
bool vk_present_run(VkCommandBuffer cmd, VkPresentPath& P, const std::shared_ptr<const Chain>& chain,
                    const std::vector<VkPresentRun>& runs, VkImage frame, VkFormat format, uint32_t w, uint32_t h,
                    const VkHudless& hudless = VkHudless{}, const nr::dlssnr::VkImageRef* from = nullptr,
                    bool* filled = nullptr) {
    bool frame_filled = !from;
    const auto fill_frame = [&] {
        if (frame_filled) return;
        frame_filled = true;
        const VkImage src = reinterpret_cast<VkImage>(uintptr_t(from->image));
        const VkImageLayout at = VkImageLayout(from->layout);
        vk_barrier(cmd, src, at, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        vk_barrier(cmd, frame, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vk_copy(cmd, src, 0, 0, frame, 0, 0, w, h);
        vk_barrier(cmd, frame, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
        vk_barrier(cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, at);
    };
    struct Filled { bool* out; const bool& v; ~Filled() { if (out) *out = v; } } report_filled{filled, frame_filled};
    // whatever reads the frame before the first layer (F5's pair, HUD FIX, a comparison, a held frame), or a first
    // layer that is not RenoDX: the picture copied in now
    if (from && (nr::pe::screenshot::wants_final() || hudless.image.image ||
                 runs.empty() || !renodx_layer(*runs.front().layer) || reuse_layer(*runs.front().layer) || chain->inspect.compare || chain->inspect.hold))
        fill_frame();
    namespace route = nr::pe::renodx_route;
    // HUD FIX: the frame before the layers kept; the composition after the last of them (before a final-picture
    // comparison shows it)
    std::vector<const Layer*> run_layers;
    for (const VkPresentRun& r : runs) run_layers.push_back(r.layer);
    size_t ia = 0, ib = 0;
    const bool inspect = inspect_span(chain->inspect, run_layers, true, &ia, &ib);
    const long held = chosen_index(chain->inspect, run_layers);
    const bool want_shot = nr::pe::screenshot::wants_final();
    // F5 / Compare with a delayed layer in the compared span: paired by tags (as on D3D12, its notes)
    const size_t pair_from = inspect ? ia : 0;
    const bool delayed_span = !runs.empty() && std::any_of(run_layers.begin() + pair_from,
        run_layers.begin() + (want_shot ? runs.size() : ib + 1), [](const Layer* l) { return delayed_layer(*l); });
    const bool pair_tools = (want_shot || inspect) && !chain->hud.mode && (!inspect || !want_shot || ia == 0) && delayed_span;
    const bool defer_shot = want_shot && chain->hud.mode && !runs.empty() &&
                            std::any_of(run_layers.begin(), run_layers.end(), [](const Layer* l) { return delayed_layer(*l); });
    // (defer_shot too: a stage's own screenshot - the session's, Direct's - is not taken mid-chain while this one waits)
    nr::frame_pair::Observation pair(pair_tools || defer_shot);
    bool pair_copy_failed = false;
    if (!pair_tools) P.vk.clear_tool_inputs();
    const bool compare_before_hud = inspect && chain->inspect.layer == 0 && chain->hud.mode != 0;
    if (compare_before_hud) {
        fill_frame();
        vk_inspect_copy(cmd, P.vk.inspect_off, frame, format, w, h);
    }
    bool shot_chain = false;
    if (want_shot && !pair_tools && !defer_shot && !runs.empty())
        nr::dlssnr::with_vk_session([&](nr::pe::Session& s) {
            const uint8_t hdr = runs.front().encoding == 2 ? 2 : runs.front().encoding == 1 ? 0 : 1;
            shot_chain = s.capture_begin(cmd, frame, format, w, h, VK_IMAGE_LAYOUT_GENERAL, hdr, "present");
        });
    const bool hud = hudless.image.image && !runs.empty() &&
                     vk_hud_begin(cmd, P, frame, format, w, h, hudless);
    nr::frame_pair::PresentAge age; age.publish=&nr::pe::Session::publish_delay;
    age.terminal_chain=terminal_chain(*chain,run_layers);
    age.version=chain->version;
    age.multiple=chain->layers.size()>1;
    age.interleaved_conflict=std::any_of(chain->layers.begin(),chain->layers.end(),[](const Layer& l){
        return renodx_layer(l)?l.cfg.renodx.values.passes_mode==1 && l.cfg.renodx.values.fast_method==0
                              :l.w2.passes_mode==1 && l.w2.fast_method==0;
    });
    age.isolate_chain=age.multiple && !age.terminal_chain && delayed_present_runs(chain->layers,age.interleaved_conflict)==1;
    group_reuse(age,run_layers);
    const bool watch_age = std::any_of(run_layers.begin(),run_layers.end(),[](const Layer* l){return delayed_layer(*l);});
    const uint64_t tick=watch_age?++P.hud_tick:0;
    auto& current=P.hud_inputs[tick%3];
    current.tick=0;
    if (watch_age && hud) {
        const bool saved=vk_inspect_copy(cmd,current.back,P.hud_back.image,format,w,h) &&
                         vk_inspect_copy(cmd,current.clean,frame,format,w,h) &&
                         vk_inspect_copy(cmd,current.stats,P.hud_stats.image,VK_FORMAT_R32_UINT,kHudStatsW,kHudStatsH);
        if (saved) { current.tick=tick; current.version=chain->version; }
        nr::pe::Session::note_hud_fix(!saved);
    } else nr::pe::Session::note_hud_fix(false);
    const ULONGLONG now = GetTickCount64();
    const auto fresh = [&](const VkGuideSet& gs) {
        return gs.serial && !gs.pending_evaluate && aspect_matches(gs.out_w, gs.out_h, w, h) &&
               (guide_age(P.presents, gs.captured_at) <= kPresentGuideMaxAge || guide_age(now, gs.captured_ms) <= kPresentGuideMaxAgeMs);
    };
    VkGuideSet* guides = nullptr;
    for (VkGuideSet& gs : P.sets)
        if (fresh(gs) && (!guides || gs.serial > guides->serial)) guides = &gs;
    P.guide_history[tick%3]=age.isolate_chain && guides?guides->serial:0;
    nr::dlssnr::VkImageRef target;
    target.image = uint64_t(reinterpret_cast<uintptr_t>(frame));
    target.format = uint32_t(format); target.width = w; target.height = h;
    target.layout = uint32_t(VK_IMAGE_LAYOUT_GENERAL);
    target.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                   VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    nr::asi::Wilsjo2VkImage w2_target;
    w2_target.image = frame; w2_target.format = format; w2_target.width = w; w2_target.height = h;
    w2_target.layout = VK_IMAGE_LAYOUT_GENERAL;
    w2_target.usage = VkImageUsageFlags(target.usage);
    if (held < 0 && P.vk.held) { g_hold_released.insert(P.vk.hold_layer); P.vk.held = false; }
    nr::pe::control::PresentEvaluation present_eval;
    bool ran = false;
    for (size_t k = 0; k < runs.size(); ++k) {
        age.in_group=k>=age.group_first && k<age.group_first+age.group_size;
        age.group_index=age.in_group?unsigned(k-age.group_first):0;
        age.before_terminal=k+1<runs.size();
        age.isolated_layer=age.isolate_chain && (age.in_group || delayed_layer(*runs[k].layer));
        auto* shown_guides=guides;
        if (age.frames) {
            shown_guides=nullptr;
            const uint64_t wanted=P.guide_history[(tick+3-age.frames)%3];
            if (wanted) for (auto& gs : P.sets) if (gs.serial==wanted) { shown_guides=&gs; break; }
        }
        VkPresentRun run = runs[k];
        const bool holding = long(k) == held && chain->inspect.hold;
        const Layer& layer = *run.layer;
        if (long(k) == held) vk_hold_frame(cmd, chain->inspect, P.vk, frame, format, w, h, row_number(layer));
        auto& hi = P.vk;
        if (holding && hi.held) {
            if (!hi.hold_inputs_ready) { hi.hold_encoding = run.encoding; hi.hold_white = run.white; }
            else { run.encoding = hi.hold_encoding; run.white = hi.hold_white; }
        }
        VkGuideSet held_set;
        const auto frozen = [&](VkGuideSet* live, nr::asi::Wilsjo2VkFrame wf) -> VkGuideSet* {
            if (!holding || !hi.held) return live;
            NVSDK_NGX_Resource_VK resources[3] = {};
            VkFrame f;
            const nr::asi::Wilsjo2VkImage images[] = {wf.depth, wf.motion, wf.exposure};
            for (int i = 0; i < 3; ++i) {
                auto& r = resources[i]; r.Type = NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW;
                auto& d = r.Resource.ImageViewInfo;
                d.Image = reinterpret_cast<void*>(images[i].image); d.Format = images[i].format;
                d.Width = images[i].width; d.Height = images[i].height;
            }
            f.depth = &resources[0]; f.motion = &resources[1]; f.exposure = &resources[2];
            f.depth_layout = wf.depth.layout; f.motion_layout = wf.motion.layout; f.exposure_layout = wf.exposure.layout;
            f.depth_rect = live ? live->depth_rect : Rect{0, 0, w, h};
            f.motion_rect = live ? live->motion_rect : Rect{0, 0, w, h};
            f.flags = (!live || live->inverted) ? kFlagDepthInverted : 0u;
            f.mv_x = live ? live->mv_x : 1.f; f.mv_y = live ? live->mv_y : 1.f;
            f.reset = live && live->reset;
            if (!vk_hold_inputs(cmd, hi, f, wf)) return live;
            held_set.w2 = wf; held_set.depth = own_ref(hi.hold_guides[0]); held_set.motion = own_ref(hi.hold_guides[1]);
            held_set.depth.layout = held_set.motion.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            held_set.depth_rect = f.depth_rect; held_set.motion_rect = f.motion_rect;
            held_set.inverted = (f.flags & kFlagDepthInverted) != 0; held_set.reset = f.reset;
            held_set.mv_x = f.mv_x; held_set.mv_y = f.mv_y; held_set.serial = live ? live->serial : 0;
            return &held_set;
        };

        if (k > 0) fill_frame();
        if (pair_tools && k == pair_from) {
            fill_frame();
            auto& history = P.vk.tool_history;
            const int slot = history.begin(w, h, uint32_t(format), inspect);
            if (slot >= 0) {
                pair_copy_failed = !vk_inspect_copy(cmd, P.vk.tool_input[slot], frame, format, w, h);
                history.tags[slot] = pair_copy_failed ? 0 : pair.output;   // (the picture coming into the span)
            }
        } else if (inspect && k == ia && !compare_before_hud)
            vk_inspect_copy(cmd, P.vk.inspect_off, frame, format, w, h);
        VkPresentLayer& pl = P.layers[layer.cfg.number];
        const bool age_changed=pl.input_age!=age.frames; pl.input_age=uint8_t(age.frames);
        VkLayerState& ls = P.vk.layers[layer.cfg.number];
        ls.processing = layer.cfg.processing;
        [&] {
            if (!renodx_layer(layer)) {
                if (!nr::dlssnr::nr_on_now()) {   // NRToggleKey, as the layers at the upscaler take it
                    pl.w2_reset = true;
                    layer_note(layer, 2, 3, "NR is off (toggle key)");
                    return;
                }
                VkGuideSet* g = nullptr;
                for (VkGuideSet& gs : P.sets) {
                    if (!fresh(gs) || gs.serial <= pl.consumed || (g && gs.serial < g->serial))   // as on D3D12
                        continue;
                    g = &gs;
                }
                if (age.frames) g=shown_guides;
                if (!g && holding && hi.hold_inputs_ready) g = frozen(nullptr, hi.hold_w2);
                if (!g) {
                    if (layer.w2.frame_reuse) {pl.w2_reset=true;no_reuse_motion(layer);return;}
                    if (pl.consumed && P.presents - pl.consumed_present <= 2u) {   // one capture, one run
                        nr::pe::control::layer_keep(row_number(layer), 2u);
                        return;
                    }
                    pl.w2_reset = true;
                    layer_note(layer, 2, 3, "waits for a recent game frame of the back buffer's aspect ratio");
                    return;
                }
                pl.consumed = g->serial;
                pl.consumed_present = P.presents;
                nr::asi::Wilsjo2VkFrame wf = g->w2;
                wf.exposure = nr::asi::Wilsjo2VkImage{};
                wf.hdr = run.encoding != 1;
                wf.pre_exposure = 1.0f;
                if (auto* h = frozen(g, wf); h == &held_set) wf = h->w2;
                wf.reset = wf.reset || age_changed || pl.w2_reset || hold_released(row_number(layer));
                nr::wilsjo2::Settings ws = layer.w2;
                if (wf.hdr) { ws.white_point_scale = 203.0f / 80.0f; ws.white_point_source = 0; }
                if (!ls.w2[0]) { ls.w2[0] = nr::asi::wilsjo2_vk_owner(); nr::asi::wilsjo2_vk_owner_at_present(*ls.w2[0]); }
                route::CallNetwork network(layer.network);
                route::CallLayer number(row_number(layer));
                (void)layer_begin(layer, 2);   // keep last completed status while recording (as on D3D12)
                bool done = false;
                const bool park_pq = run.encoding == 2 && ws.frame_reuse && !age.gathering();
                const unsigned frames_before = age.frames;   // (as on D3D12)
                if (!park_pq && ls.pq[0].image) { for (auto& p : ls.pq) retire_image(p); ls.pq_index = 0; }
                if (park_pq && !vk_inspect_copy(cmd, ls.pq[ls.pq_index], frame, format, w, h)) {
                    pl.w2_reset = true;
                    layer_note(layer, 2, 3, "Frame reuse could not save the HDR10 picture");
                    return;
                }
                if (run.encoding == 2 && !age.gathering()) {   // grouped wilsjo2 converts its own computed anchor
                    if (ensure_image(P.linear, VK_FORMAT_R16G16B16A16_SFLOAT, w, h) && ensure_image(P.encoded, format, w, h)) {
                        for (OwnImage* im : {&P.linear, &P.encoded})
                            if (im->layout != VK_IMAGE_LAYOUT_GENERAL) {
                                vk_barrier(cmd, im->image, im->layout, VK_IMAGE_LAYOUT_GENERAL);
                                im->layout = VK_IMAGE_LAYOUT_GENERAL;
                            }
                        if (nr::asi::wilsjo2_convert_vk(cmd, w2_target, nullptr, w2_of(P.linear), w, h, true) &&
                            nr::asi::wilsjo2_run_vk(cmd, *ls.w2[0], wf, ws, w2_of(P.linear), w, h, false) && [&] {
                                cmd = nr::pe::present_tail(cmd);   // (its network in our parts: what follows, in the last)
                                const uint32_t lag = park_pq ? std::min<uint32_t>(age.frames - frames_before, 2u) : 0u;
                                const auto source = park_pq ? w2_of(ls.pq[(ls.pq_index + 3 - lag) % 3]) : w2_target;
                                return nr::asi::wilsjo2_convert_vk(cmd, w2_of(P.linear), &source, w2_of(P.encoded), w, h, false);
                            }()) {
                            vk_barrier(cmd, P.encoded.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                            vk_barrier(cmd, frame, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                            vk_copy(cmd, P.encoded.image, 0, 0, frame, 0, 0, w, h);
                            vk_barrier(cmd, frame, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
                            vk_barrier(cmd, P.encoded.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
                            done = true;
                        }
                    }
                } else {
                    done = nr::asi::wilsjo2_run_vk(cmd, *ls.w2[0], wf, ws, w2_target, w, h, false);
                }
                cmd = nr::pe::present_tail(cmd);
                if (park_pq && done) ls.pq_index = (ls.pq_index + 1) % 3;
                pl.w2_reset = !done;
                if (done && age.gathering() && !layer.w2.frame_reuse && !g->depth.image)   // (as on D3D12)
                    layer_note(layer, 2, 3, "waits for the game's depth");
                else if (done) nr::pe::control::layer_keep(row_number(layer), 2u);
                if (!done) layer_note(layer, 2, 3, "its run could not be recorded (see the log)");
                ran |= done;
                return;
            }
            const nr::renodx::Settings& rs = layer.cfg.renodx.values;
            // NRPresentGuides: 2 never the game's; 1 required (none: this layer leaves the frame alone); 0 optional
            VkGuideSet* g = rs.present_guides == 2u ? nullptr : shown_guides;
            auto hw = g ? g->w2 : nr::asi::Wilsjo2VkFrame{};
            hw.exposure = {};
            g = frozen(g, hw);
            if (!g && rs.present_guides == 1u) {
            if (rs.frame_reuse) {pl.real_guides=false;no_reuse_motion(layer);return;}
                layer_note(layer, 2, 3, "waits for the game's depth and motion (NRPresentGuides)");
                return;
            }
            const bool new_frame = g && g->serial != pl.consumed;
            if (!holding && rs.present_frames == 1u && g && !new_frame) {   // NRPresentFrames = 1: once per game frame
                nr::pe::control::layer_keep(row_number(layer), 2u);
                return;
            }
            Feature*& feature = ls.nr[0];
            if (feature && (pl.w != w || pl.h != h)) { nr::dlssnr::release_vk(feature); feature = nullptr; }
            if (!feature) {
                int rc = 0;
                feature = nr::dlssnr::create_vk_asi(w, h, &rc);
                if (!feature) {
                    log("[nr] Present layers (%s): NR feature could not be made (0x%08X)", P.who, unsigned(rc));
                    layer_note(layer, 2, 3, "its NR feature could not be made (see the log)");
                    return;
                }
                pl.w = w; pl.h = h;
            }
            const uint64_t report_seq = layer_begin(layer, 2);
            bool reset = age_changed || (new_frame && g->reset) || hold_released(row_number(layer));   // the game's Reset: its frame's first present only
            if ((g != nullptr) != pl.real_guides) { pl.real_guides = g != nullptr; reset = true; }
            route::Frame rf;
            rf.present = run.encoding;
            rf.present_white_nits = run.white;
            route::begin_run(rf);
            route::note_encode(run.encoding == 3, w, h);
            bool recorded_run = false;
            {
                route::CallStyle style(true);
                route::CallSettings settings(&rs);
                route::CallNetwork network(layer.network);
                route::CallLayer number(row_number(layer));
                const Rect whole{0, 0, w, h};
                const bool first_from = !frame_filled;   // the back buffer read where it is, the answer into frame
                frame_filled = true;
                nr::dlssnr::evaluate_vk_asi(cmd, feature, first_from ? *from : target, target,
                                            g ? g->depth : nr::dlssnr::VkImageRef{},
                                            g ? g->motion : nr::dlssnr::VkImageRef{}, w, h, g ? g->depth_rect : whole,
                                            g ? g->motion_rect : whole, g ? (g->inverted ? 1 : 0) : 1, reset ? 1 : 0,
                                            nr::dlssnr::Controls6{}, g ? g->mv_x : 1.f, g ? g->mv_y : 1.f, &recorded_run);
            }
            cmd = nr::pe::present_tail(cmd);   // (its network in our parts - nr::pe::PresentPieces: what follows, in the last)
            route::end_run();
            layer_end_unrecorded(layer, 2, report_seq, "not recorded yet");
            if (g) pl.consumed = g->serial;
            ran |= recorded_run;
        }();
        if (age.gathering() && age.group_index+1==age.group_size)
            for(unsigned i=0;i<age.group_size;++i) if(delayed_layer(*run_layers[age.group_first+i]) && group_kind(*run_layers[age.group_first+i],age))
                nr::pe::control::layer_reuse_group(row_number(*run_layers[age.group_first+i]),age.group_written,age.group_share,age.group_reason.c_str());
        if (k + 1 == runs.size()) {
            if (!age.frames && hud) vk_hud_end(cmd,P.hud_back,P.hud_stats,chain->hud,frame,format,w,h,hudless);
            else if (watch_age && age.frames && age.frames<=2 && tick>age.frames) {
                auto& old=P.hud_inputs[(tick-age.frames)%3];
                if (old.tick==tick-age.frames && old.version==chain->version && old.back.format==format &&
                    old.back.width==w && old.back.height==h)
                    vk_hud_end(cmd,old.back,old.stats,chain->hud,frame,format,w,h,VkHudless{w2_of(old.clean)});
            }
        }
        if (inspect && k == ib) {
            const int slot = P.vk.tool_history.find(pair.output);
            if (pair_tools && slot >= 0)
                vk_inspect_show(cmd, chain->inspect, P.vk, frame, format, w, h, &P.vk.tool_input[slot]);
            else if (!pair_tools && compare_before_hud && age.frames) {   // HUD FIX, the picture late: its own frame
                auto& old = P.hud_inputs[(tick - age.frames) % 3];
                if (tick > age.frames && old.tick == tick - age.frames && old.version == chain->version)
                    vk_inspect_show(cmd, chain->inspect, P.vk, frame, format, w, h, &old.back);
            } else if (!pair_tools)
                vk_inspect_show(cmd, chain->inspect, P.vk, frame, format, w, h);
        }
    }
    if (defer_shot && ran) {   // HUD FIX with a delayed layer: the shown frame as the game drew it, saved at its Present
        auto& old = P.hud_inputs[(tick - age.frames) % 3];
        if (tick >= age.frames && old.tick == tick - age.frames && old.version == chain->version && old.back.image &&
            old.back.format == format && old.back.width == w && old.back.height == h)
            nr::dlssnr::with_vk_session([&](nr::pe::Session& s) {
                const uint8_t hdr = runs.front().encoding == 2 ? 2 : runs.front().encoding == 1 ? 0 : 1;
                shot_chain = s.capture_begin(cmd, old.back.image, format, w, h, old.back.layout, hdr, "present");
            });
    }   // (none saved: the request waits for a frame that has it)
    if (pair_tools && want_shot && ran) {
        const int slot = P.vk.tool_history.find(pair.output);
        if (slot >= 0) nr::dlssnr::with_vk_session([&](nr::pe::Session& s) {
            const uint8_t hdr = runs[0].encoding == 2 ? 2 : runs[0].encoding == 1 ? 0 : 1;
            shot_chain = s.capture_begin(cmd, P.vk.tool_input[slot].image, format, w, h, VK_IMAGE_LAYOUT_GENERAL, hdr, "present");
        });
        else if (pair_copy_failed)
            nr::pe::screenshot::fail("allocation_failed", "the readback buffers could not be allocated");
    }
    if (shot_chain) nr::dlssnr::with_vk_session([&](nr::pe::Session& s) {
        if (ran) s.capture_end(cmd, frame, VK_IMAGE_LAYOUT_GENERAL); else s.capture_abort();
    });
    return ran || inspect || held >= 0 || hud;   // a held frame is put back too
}

// ---- Present layers on native Vulkan games -------------------------------------------------------------------------
// At the game's vkQueuePresentKHR, before OptiScaler's own present work (its menu, its frame generation: the frames it
// generates are then made from the picture with the layers, as on D3D12). OptiScaler detours winevulkan's
// vkQueuePresentKHR (hooks/Vulkan_Hooks.cpp HookDevice) after this module hooked it at start (hook_present_beat), so
// its detour runs first; once it is there (seen at the first present that reaches ours), its detour gets one of ours
// in front: a thunk that calls vk_present_front and jumps on with the caller's own return address, which OptiScaler's
// detour reads (IsDxgiBackedCaller: DXVK's and vkd3d-proton's presents; FromFGOutput: its frame generation's). Without
// OptiScaler's detour the lowest hook runs the layers itself (vk_present_bottom). Only the game's presents: not
// DXVK's or vkd3d-proton's (D3D11 / D3D12 games: their DXGI Present serves them), not OptiScaler's or a frame
// generator's. Our command buffer waits for the present's semaphores, copies the swap-chain image into an image of
// ours, runs the layers (vk_present_run), copies it back and signals a semaphore of ours, which the present then
// waits for instead. The swap chains are seen being made at winevulkan (under OptiScaler: the real ones), which adds
// the transfer usage the copies need where the surface allows it (as ReShade does).
struct PresentSignals {
    VkDevice device{};
    std::vector<VkSemaphore> images;
};

struct SwapRec {
    VkDevice device = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkColorSpaceKHR space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    VkExtent2D extent{};
    VkImageUsageFlags usage = 0;
    std::shared_ptr<VkPresentPath> path;
    std::shared_ptr<PresentSignals> signals;
    VkSharingMode sharing = VK_SHARING_MODE_EXCLUSIVE;
    std::vector<uint32_t> families;
    std::vector<VkImage> images;   // as the game sees them (asked through the present path's own entry), at first use
    HWND hwnd = nullptr;
    bool translator = false;
};
std::mutex g_swap_lock;
std::unordered_map<VkSwapchainKHR, SwapRec> g_swaps;
VkSwapchainKHR g_swap_latest = VK_NULL_HANDLE;
PFN_vkCreateSwapchainKHR real_create_swapchain[2] = {};
PFN_vkDestroySwapchainKHR real_destroy_swapchain[2] = {};
thread_local int t_swap_inside = 0;

void refresh_vk_swap_active_locked() {
    bool active = false;
    for (const auto& [sc, rec] : g_swaps)
        if (!rec.translator) { active = true; break; }
    g_vk_swap_active.store(active, std::memory_order_release);
    nr::pe::menu::set_dxgi_suppressed(active);
}

VkResult present_receipt(PFN_vkQueuePresentKHR present, VkQueue q, const VkPresentInfoKHR* p) {
    static thread_local bool inside = false;
    if (inside || !p) return present(q, p);
    struct Inside { bool& v; Inside(bool& b) : v(b) { v = true; } ~Inside() { v = false; } } depth(inside);
    const VkDevice device = g_route_device.load();
    receipts::collect();
    if (!device || !receipts::watched(device, p->waitSemaphoreCount, p->pWaitSemaphores)) return present(q, p);
    bool enabled = false;
    { std::lock_guard<std::mutex> guard(g_devices_lock);
      for (const auto& d : g_devices) if (d.device == device) enabled = d.present_fences; }
    const VkSwapchainPresentFenceInfoEXT* supplied = nullptr;
    for (auto* b = static_cast<const VkBaseInStructure*>(p->pNext); b; b = b->pNext)
        if (b->sType == VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_EXT)
            supplied = reinterpret_cast<const VkSwapchainPresentFenceInfoEXT*>(b);
    receipts::Token receipt;
    VkPresentInfoKHR copy = *p;
    VkSwapchainPresentFenceInfoEXT fences{VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_EXT};
    std::vector<VkFence> handles;
    if (enabled && supplied && g_fence_hooks.load()) {
        for (uint32_t i = 0; i < supplied->swapchainCount; ++i) if (supplied->pFences[i]) {
            receipt = receipts::acquire(device, supplied->pFences[i]); break;
        }
    } else if (enabled && !supplied && p->swapchainCount) {
        receipt = receipts::acquire(device);
        if (receipt) {
            handles.resize(p->swapchainCount); handles[0] = receipt->fence;
            fences.pNext = p->pNext; fences.swapchainCount = p->swapchainCount; fences.pFences = handles.data();
            copy.pNext = &fences;
        }
    }
    const VkResult result = present(q, &copy);
    // Some present errors still enqueue waits. Keep an unsignalled receipt until device teardown.
    receipts::submitted(receipt);
    for (uint32_t i = 0; i < p->waitSemaphoreCount; ++i) receipts::used(device, p->pWaitSemaphores[i], receipt);
    return result;
}


namespace pace {
struct Job {
    VkQueue q{}; PFN_vkQueuePresentKHR real{}; VkDevice device{}; VkSwapchainKHR sc{}; uint32_t index{}; VkSemaphore wait{};
    VkFence fence{}; double s{}, c{};   // c: its GPU completion, seen by the watcher (0: not yet)
    bool lost = false;                  // its fence was not seen signalled (a 5 s wait ran out, an error): never reused
    double a{};                         // its game frame's first GPU work (Vulkan / D3D11 games' limiter)
    uint32_t gj = 0, gk = 1;            // its place in the game frame's group of presents (frame generation: k a game frame)
    bool has_id{}; uint64_t id{}; bool has_id2{}; uint64_t id2{}; bool has_fi{}; VkFence fi{}; bool has_mode{}; VkPresentModeKHR mode{};
};
std::condition_variable cv, hold_cv;   // hold_cv: the staged submission's gate (a present made / its target set)
uint64_t pres_seq = 0;      // presents the worker made (under m)
double pres_at = 0.0;       // when the last one returned (under m)
double cur_target = 0.0;    // the present the worker waits to make: its time (0: none) (under m)
double cur_period = 0.0;    // its period (under m)
std::deque<std::shared_ptr<Job>> jobs, watch;   // to present / to see completed, in order (under m)
int working = 0;             // a job out of the queue, not yet presented (under m)
PieceGate piece_gate_begin() {
    PieceGate pg;
    if (!holding()) return pg;
    std::lock_guard<std::mutex> g(m);
    if (!working && jobs.empty()) return pg;
    const double now = now_ms();
    const double per = (limit_on() && T > 0.0) ? T : cur_period;
    if (per <= 4.0) return pg;
    const double dl = (limit_on() && T > 0.0 && s_cur > 0.0)
        ? (s_cur + T + 1.5)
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
// Whether a run asks for parts (nr::pe::PresentPieces::staged): a present held, unless the staged submission is sure not to
// put it between them - the frame's deadline (Anti-Latency's s_cur + T + 1.5, fixed) within 1 ms already, or the held
// present due only at or after it (it would go after all the parts: "past the frame's time"). Then the run stays whole.
bool parts_possible() {
    if (!holding()) return false;
    std::lock_guard<std::mutex> g(m);
    if (!(limit_on() && T > 0.0 && s_cur > 0.0)) return true;
    const double dl = s_cur + T + 1.5;
    if (dl <= now_ms() + 1.0) return false;
    return !(cur_target > 0.0 && (working || !jobs.empty()) && cur_target >= dl);
}
nr::pe::PartsGate parts_gate() {
    nr::pe::PartsGate gate;
    const PieceGate pg = piece_gate_begin();
    if (!pg.active) return gate;
    gate.active = true;
    gate.check = [pg](double grace, double horizon, bool& imminent, bool& presented, double& cap) {
        return piece_gate_check(pg, grace, horizon, imminent, presented, cap);
    };
    gate.wait = [pg](double max_ms) { piece_gate_wait(pg, max_ms); };
    gate.now = [] { return now_ms(); };
    gate.sleep_until = [](double t) { sleep_until(t); };
    return gate;
}
VkSwapchainKHR working_sc = VK_NULL_HANDLE;   // its swap chain (under m)
std::atomic<bool> any{false};   // jobs or working (take's fast way out when both switches are off)
std::unordered_map<VkSwapchainKHR, VkResult> results;      // a deferred present's result, given at the next call (under m)
std::map<std::pair<VkSwapchainKHR, uint32_t>, VkSemaphore> sems;   // ours, one a swap-chain image (under m)
std::vector<std::pair<VkDevice, VkFence>> fences;          // free (under m)
std::map<VkDevice, int> covered;   // a device whose queue calls were made to take the lock: 2 all (under m)
std::map<std::string, uint64_t> unpaced;                   // presents not taken, by reason (the 10 s line, under m)
void note(const char* why) {   // (under m)
    static std::set<std::string> said;
    if (said.insert(why).second) log("[nr] Anti-Latency / even frame pacing: a present not taken: %s", why);
    ++unpaced[why];
}
// waits until nothing of `sc` (null: of any) is held: its presents keep their order when one goes straight; before it is destroyed
void drain(VkSwapchainKHR sc, std::unique_lock<std::mutex>& g) {
    cv.wait(g, [&] {
        if (working) return false;
        for (const auto& j : jobs) if (!sc || j->sc == sc) return false;
        return true;
    });
}
void worker();
void watcher();
bool take(VkQueue q, const VkPresentInfoKHR* p, PFN_vkQueuePresentKHR real, VkResult* out) {
    if (!p) return false;
    // both switches off and nothing held: straight (no lock). Presents still held (the switches just went off, a swap chain
    // remade): the following ones of that swap chain are taken too - shown when done - so their order holds and nothing waits
    // (an earlier build deadlocked waiting under the queue's lock; another waited 2-3 s: a held present's completion can need later presents)
    if (!on() && !any.load()) return false;
    static std::once_flag once;
    std::call_once(once, [] { std::thread(worker).detach(); std::thread(watcher).detach(); });
    std::unique_lock<std::mutex> g(m);
    const VkSwapchainKHR sc = p->swapchainCount == 1 ? p->pSwapchains[0] : VK_NULL_HANDLE;
    // held: a swap chain this present names has presents held (several swap chains at once: any of them - then all held go first)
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
        std::lock_guard<std::mutex> sg(g_swap_lock);
        newest = sc && sc == g_swap_latest;
        if (sc && (newest || held)) { const auto it = g_swaps.find(sc); if (it != g_swaps.end()) device = it->second.device; }
    }
    // a present not taken: straight - after its swap chain's held ones (rare: an unknown structure with presents held)
    const auto straight = [&](const char* why) { note(why); if (held) drain(sc, g); return false; };
    if (!device) return straight(!sc ? "several swap chains at once" : newest || held ? "a swap chain not seen made" : "not the game's newest swap chain");
    {   // the present goes from our thread: every queue call of the device takes the queue's lock (once a device)
        auto it = covered.find(device);
        if (it == covered.end()) {
            nr::pe::vkdevice::enable_queue_locks();
            const int c = hook_queue_calls(device);
            it = covered.emplace(device, c).first;
            log("[nr] Anti-Latency / even frame pacing: the swap chain's device %p: %s", static_cast<void*>(device),
                c == 2 ? "its queue calls take the lock" : c == 1 ? "not every queue call takes the lock: presents not taken"
                                                                 : "its command buffers cannot be followed: presents not taken");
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
        } else if (b->sType == VK_STRUCTURE_TYPE_PRESENT_ID_2_KHR) {   // (DXVK)
            const auto* x = reinterpret_cast<const VkPresentId2KHR*>(b);
            if (x->swapchainCount == 1 && x->pPresentIds) { j.has_id2 = true; j.id2 = x->pPresentIds[0]; }
        } else if (b->sType == VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_EXT) {
            const auto* x = reinterpret_cast<const VkSwapchainPresentFenceInfoEXT*>(b);
            if (x->swapchainCount == 1) { j.has_fi = true; j.fi = x->pFences[0]; }
        } else if (b->sType == VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODE_INFO_EXT) {
            const auto* x = reinterpret_cast<const VkSwapchainPresentModeInfoEXT*>(b);
            if (x->swapchainCount == 1) { j.has_mode = true; j.mode = x->pPresentModes[0]; }
        } else {
            static std::set<int> said;
            if (said.insert(int(b->sType)).second) log("[nr] Anti-Latency / even frame pacing: a present names structure %d: not taken", int(b->sType));
            return straight("a present structure not known");
        }
    }
    VkSemaphore& sem = sems[{sc, j.index}];
    if (!sem) {
        VkSemaphoreCreateInfo ci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        if (vkCreateSemaphore(device, &ci, nullptr, &sem) != VK_SUCCESS) { sem = VK_NULL_HANDLE; return straight("no semaphore"); }
        receipts::watch(device, sem);
    }
    j.wait = sem;
    for (size_t i = 0; i < fences.size(); ++i)
        if (fences[i].first == device) { j.fence = fences[i].second; fences.erase(fences.begin() + long(i)); break; }
    if (!j.fence) {
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (vkCreateFence(device, &fi, nullptr, &j.fence) != VK_SUCCESS) return straight("no fence");
    } else if (vkResetFences(device, 1, &j.fence) != VK_SUCCESS) { fences.push_back({device, j.fence}); return straight("a fence could not be reset"); }
    // the frame's completion: an empty submit waits the present's semaphores, signals ours (the present then waits it) + the fence
    std::vector<VkPipelineStageFlags> stages(p->waitSemaphoreCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.waitSemaphoreCount = p->waitSemaphoreCount; si.pWaitSemaphores = p->pWaitSemaphores; si.pWaitDstStageMask = stages.data();
    si.signalSemaphoreCount = 1; si.pSignalSemaphores = &j.wait;
    VkResult sr;
    { QueueHold hq(q); sr = vkQueueSubmit(q, 1, &si, j.fence); }   // (the queue's lock for this submit only)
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
    }
    { auto jp = std::make_shared<Job>(j); jobs.push_back(jp); watch.push_back(jp); any = true; }
    if (hold_on()) held_at = now_ms();
    VkResult r = VK_SUCCESS;
    if (const auto it = results.find(sc); it != results.end()) { r = it->second; results.erase(it); }
    *out = r;
    if (p->pResults) p->pResults[0] = r;
    cv.notify_all();
    return true;
}
// (hk_destroy_swapchain, before the real destroy): its held presents go first; its semaphores come back to be retired after the
// real destroy - its last present may still wait on one until then (the D3D12 route tracks no present's use of them)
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
// a device destroyed: its pool's fences destroyed, its record of queue calls locked dropped (a later device may get its handle)
void forget_device(VkDevice device) {
    std::unique_lock<std::mutex> g(m);
    drain(VK_NULL_HANDLE, g);
    for (auto it = fences.begin(); it != fences.end();)
        if (it->first == device) { vkDestroyFence(device, it->second, nullptr); it = fences.erase(it); }
        else ++it;
    covered.erase(device);
}
void watcher() {
    for (;;) {
        std::shared_ptr<Job> jp;
        {
            std::unique_lock<std::mutex> g(m);
            cv.wait(g, [] { return !watch.empty(); });
            jp = watch.front(); watch.pop_front();
        }
        const double from = now_ms();
        VkResult w;
        do w = vkWaitForFences(jp->device, 1, &jp->fence, VK_TRUE, 1000000000ull); while (w == VK_TIMEOUT && now_ms() - from < 5000.0);
        const double c = now_ms();
        { std::lock_guard<std::mutex> g(m); jp->c = c; jp->lost = w != VK_SUCCESS; }
        cv.notify_all();
    }
}
void worker() {
    // NR_TEST_PACE_TRACE=1 (tests): one line a present into dlssnr-amd-pace.csv (the game's folder)
    static const bool trace_on = [] { char b[8] = {}; return GetEnvironmentVariableA("NR_TEST_PACE_TRACE", b, 8) && b[0] == '1'; }();
    FILE* trace = trace_on ? nr::u8::fopen((std::string(nr::pe::module_folder()) + "\\dlssnr-amd-pace.csv").c_str(), "w") : nullptr;
    if (trace) std::fprintf(trace, "s,a,c,shown,T,D,call,target,j,k\n");
    const size_t W = 16;
    double D = 0.0, c_prev = 0.0, shown_prev = 0.0, window_from = now_ms(), status_from = now_ms(), s_prev = 0.0, s_per = 0.0;
    uint64_t stalls = 0, capped = 0; size_t stall_run = 0;
    std::deque<double> h_busy, h_lat, h_slack, h_per, h_wait;
    std::deque<bool> h_end;   // (h_lat's presents: a game frame's last - its entry in h_busy)
    double grid_prev = 0.0;   // the last present's time on the grid of Anti-Latency off
    std::vector<double> iv, held, lat;
    nr::pe::frame_latency::Lateness hlp;   // the presents' start -> done for the game's frame latency object
    double st_lat = 0.0, st_hold = 0.0, st_holdx = 0.0; uint64_t st_n = 0;   // the status's window (0.5 s)
    for (;;) {
        Job j;
        {
            std::unique_lock<std::mutex> g(m);
            cv.wait(g, [] { return !jobs.empty(); });
            std::shared_ptr<Job> jp = jobs.front(); jobs.pop_front(); working = 1; working_sc = jp->sc;
            cv.wait(g, [&] { return jp->c > 0.0; });
            j = *jp;
        }
        const double c = j.c;
        const bool pacing = hold_on();
        // present j of k at s + off + D, off = (j - (k - 1)) Teff / k; Teff the game frames' measured period (== T where the
        // limiter sets the rate); a stall (latency > 2 x the window's median + 5 ms) is not counted and shown at once, and
        // more than half a window of them is a new level; D decays fast; a present is held at most D (Anti-Latency on), one game
        // frame on the grid (off)
        if (j.gj == 0) {   // the game frame's period: the median of the last 16 intervals (a stall's one does not move it)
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
        double Tcur; { std::lock_guard<std::mutex> g(m); Tcur = T; }
        const double Teff = s_per > 0.0 ? s_per : Tcur;
        const double off = j.gk > 1 ? (double(j.gj) - double(j.gk - 1)) * Teff / double(j.gk) : 0.0;
        const bool group_end = j.gj + 1 == j.gk;
        const double L = c - (j.s + off), b = c - std::max(c_prev, j.a);
        late_pacer = hlp.add(L);
        const double wq = c_prev > 0.0 && j.a > j.s ? c_prev - j.a : -1.0;   // (its first submit seen: its wait behind the frame before)
        if (group_end) c_prev = c;
        double med = 0.0;
        if (!h_lat.empty()) { std::vector<double> x(h_lat.begin(), h_lat.end()); std::nth_element(x.begin(), x.begin() + long(x.size() / 2), x.end()); med = x[x.size() / 2]; }
        const bool stall = h_lat.size() >= W / 2 && L > 2.0 * med + 5.0;
        if (stall) { ++stalls; grid_prev = 0.0; if (++stall_run > W / 2) { h_lat.clear(); h_end.clear(); h_busy.clear(); h_wait.clear(); stall_run = 0; } }
        else {
            stall_run = 0;
            if (group_end) { h_busy.push_back(b); while (h_busy.size() > W) h_busy.pop_front(); h_wait.push_back(wq); while (h_wait.size() > W) h_wait.pop_front(); }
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
                        if (e && ib < h_busy.size()) { h_busy.erase(h_busy.begin() + long(ib)); if (ib < h_wait.size()) h_wait.erase(h_wait.begin() + long(ib)); }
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
            std::lock_guard<std::mutex> g(m);
            if (now_ms() - gf_seen.load() > 500.0) {   // (no game fence: Vulkan / D3D11 games - the presents' busy)
                const double Tt = A * 1.015 + 0.03;
                T = T <= 0.0 || Tt > T ? Tt : T + std::max(-0.01 * T, Tt - T);   // (a rise at once: the frames never start faster than the GPU ends them)
                t_calm = std::abs(Tt - T) <= 0.03 * T ? std::min(t_calm.load() + 1, 1 << 20) : 0;
                double wmin = 1e300; for (double v : h_wait) wmin = std::min(wmin, v);
                q_drain = h_wait.size() >= 16 && wmin > 1.0 ? wmin / 8.0 : 0.0; q_drain_at = now_ms();
            }
        }
        double target = c;
        if (ready && pacing && limit_on()) {   // Anti-Latency on: the starts are even - start + D
            target = j.s + off + D;
            if (target > c + D) target = c + D;   // (every frame as late as the NR frame: more than one game frame at times)
            if (Teff > 0.0 && target > c + Teff) ++capped;
        } else if (ready && pacing && Teff > 0.0) {
            // Anti-Latency off: the starts follow the GPU's queue (measured: start + D as uneven as the frames) - an even grid of
            // the presents themselves: the one before + the period / k, never before its frame is done (late: the grid moves),
            // pulled earlier while every present of the window waited, at most one game frame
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
        const void* chain = nullptr;
        if (j.has_id) { pid.pNext = chain; pid.swapchainCount = 1; pid.pPresentIds = &j.id; chain = &pid; }
        if (j.has_fi) { pfi.pNext = chain; pfi.swapchainCount = 1; pfi.pFences = &j.fi; chain = &pfi; }
        if (j.has_mode) { pmi.pNext = chain; pmi.swapchainCount = 1; pmi.pPresentModes = &j.mode; chain = &pmi; }
        if (j.has_id2) { pid2.pNext = chain; pid2.swapchainCount = 1; pid2.pPresentIds = &j.id2; chain = &pid2; }
        info.pNext = chain;
        info.waitSemaphoreCount = 1; info.pWaitSemaphores = &j.wait;
        info.swapchainCount = 1; info.pSwapchains = &j.sc; info.pImageIndices = &j.index;
        VkResult r;
        const double call_from = now_ms();
        { QueueHold hq(j.q); r = present_receipt(j.real, j.q, &info); }
        const double shown = now_ms();
        {
            std::lock_guard<std::mutex> g(m);
            ++pres_seq;
            pres_at = shown;
            cur_target = 0.0;
        }
        hold_cv.notify_all();
        if (trace) std::fprintf(trace, "%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%u,%u\n", j.s, j.a, c, call_from, T, D, shown - call_from, target, j.gj, j.gk);
        if (shown_prev > 0.0 && call_from - shown_prev < 1000.0) iv.push_back(call_from - shown_prev);
        shown_prev = call_from;
        held.push_back(call_from - c); lat.push_back(call_from - j.s);
        st_lat += call_from - j.s; st_hold = std::max(st_hold, call_from - c); st_holdx = std::max(st_holdx, Teff > 0.0 ? (call_from - c) / Teff : 0.0); ++st_n;
        std::map<std::string, uint64_t> un;
        double lms = 0.0, Tnow = 0.0; uint64_t ln = 0;
        bool status = false;
        {
            std::lock_guard<std::mutex> g(m);
            if (r != VK_SUCCESS) results[j.sc] = r;
            if (!j.lost) fences.push_back({j.device, j.fence});   // (a fence maybe still pending: left, never reset)
            working = 0;
            any = !jobs.empty();
            if (shown - window_from >= 10000.0) un.swap(unpaced);
            if (shown - status_from >= 500.0) { status = true; lms = lim_ms; ln = lim_n; lim_ms = 0.0; lim_n = 0; Tnow = T; }
        }
        cv.notify_all();
        if (status && st_n) {   // NR Control: Anti-Latency runs where it waits (else the CPU or a frame cap sets the rate)
            const bool binds = ln && lms / double(ln) > 0.05;
            nr::pe::control::latency_facts(limit_on() ? (binds ? 1u : 2u) : 0u, float(Teff > 0.0 ? Teff : Tnow),
                                           float(st_lat / double(st_n)), pacing ? 1u : 0u, float(st_hold), float(st_holdx), j.gk);
            st_lat = st_hold = st_holdx = 0.0; st_n = 0; status_from = shown;
        }
        if (shown - window_from >= 10000.0 && !iv.empty()) {
            std::vector<double> a = iv;
            std::sort(a.begin(), a.end());
            const auto pct = [&](double q) { return a[std::min(a.size() - 1, size_t(q * double(a.size())))]; };
            double mi = 0.0; for (double v : a) mi += v; mi /= double(a.size());
            double hm = 0.0, hx = 0.0, lm = 0.0, lx = 0.0;
            for (double v : held) { hm += v; hx = std::max(hx, v); }
            for (double v : lat) { lm += v; lx = std::max(lx, v); }
            hm /= double(held.size()); lm /= double(lat.size());
            std::string u;
            for (const auto& [k, v] : un) { char one[120]; std::snprintf(one, sizeof one, "%s%s %llu", u.empty() ? "" : ", ", k.c_str(), (unsigned long long)v); u += one; }
            if (trace) std::fflush(trace);
            log("[nr] Anti-Latency %s, even frame pacing %s (10 s): %zu presents, %.1f /s, %u a game frame; apart p1 %.2f / p50 %.2f / "
                "p99 %.2f / max %.2f ms; held after the GPU mean %.2f / max %.2f ms; start -> screen mean %.2f / max %.2f ms; "
                "period %.2f ms; stalls %llu, held over one frame %llu%s%s", limit_on() ? "on" : "off", pacing ? "on" : "off",
                held.size(), 1000.0 / mi, j.gk, a.front(), pct(0.5), pct(0.99), a.back(), hm, hx, lm, lx, Teff,
                (unsigned long long)stalls, (unsigned long long)capped, u.empty() ? "" : "; not taken: ", u.c_str());
            stalls = capped = 0;
            iv.clear(); held.clear(); lat.clear();
            window_from = shown;
        }
    }
}
}  // namespace pace

template <int I>
VKAPI_ATTR VkResult VKAPI_CALL hk_create_swapchain(VkDevice device, const VkSwapchainCreateInfoKHR* ci,
                                                   const VkAllocationCallbacks* a, VkSwapchainKHR* out) {
    if (t_swap_inside) return real_create_swapchain[I](device, ci, a, out);
    struct Inside { Inside() { ++t_swap_inside; } ~Inside() { --t_swap_inside; } } inside;
    VkSwapchainCreateInfoKHR c = *ci;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    bool translator = false;
    {
        std::lock_guard<std::mutex> guard(g_devices_lock);
        for (const SeenDevice& d : g_devices)
            if (d.device == device) { physical = d.physical; translator = d.translator; }
    }
    VkSurfaceCapabilitiesKHR caps{};
    static const auto surface_caps = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR>(reinterpret_cast<void*>(
        GetProcAddress(GetModuleHandleW(L"vulkan-1.dll"), "vkGetPhysicalDeviceSurfaceCapabilitiesKHR")));
    if (physical && surface_caps && surface_caps(physical, ci->surface, &caps) == VK_SUCCESS)
        c.imageUsage |= caps.supportedUsageFlags & (VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                                   VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    // a held present keeps its image up to a frame: two more (Anti-Latency or even frame pacing on when the chain is made)
    if (pace::on() && physical && surface_caps) {
        c.minImageCount += 2;
        if (caps.maxImageCount && c.minImageCount > caps.maxImageCount) c.minImageCount = caps.maxImageCount;
    }
    if (!translator) {
        g_vk_swap_active.store(true, std::memory_order_release);
        nr::pe::menu::set_dxgi_suppressed(true);
    }
    VkResult r = real_create_swapchain[I](device, &c, a, out);
    if (r != VK_SUCCESS && (c.imageUsage != ci->imageUsage || c.minImageCount != ci->minImageCount)) {   // as the game asked, rather than none
        c = *ci;
        r = real_create_swapchain[I](device, &c, a, out);
    }
    if (r == VK_SUCCESS && out && *out) {
        HWND surface_hwnd = nullptr;
        {
            std::lock_guard<std::mutex> sguard(g_surfaces_lock);
            if (const auto it = g_surface_windows.find(ci->surface); it != g_surface_windows.end())
                surface_hwnd = it->second.hwnd;
        }
        std::lock_guard<std::mutex> guard(g_swap_lock);
        SwapRec& rec = g_swaps[*out];
        rec = SwapRec{};
        rec.device = device; rec.format = c.imageFormat; rec.space = c.imageColorSpace; rec.extent = c.imageExtent;
        rec.usage = c.imageUsage; rec.sharing = c.imageSharingMode; rec.hwnd = surface_hwnd; rec.translator = translator;
        if (c.queueFamilyIndexCount) rec.families.assign(c.pQueueFamilyIndices, c.pQueueFamilyIndices + c.queueFamilyIndexCount);
        rec.path = std::make_shared<VkPresentPath>("Vulkan games");
        rec.signals = std::make_shared<PresentSignals>(); rec.signals->device = device;
        g_swap_latest = *out;
        refresh_vk_swap_active_locked();
    } else {
        std::lock_guard<std::mutex> guard(g_swap_lock);
        refresh_vk_swap_active_locked();
    }
    return r;
}
void retire_present_path(VkPresentPath& P);
template <int I>
VKAPI_ATTR void VKAPI_CALL hk_destroy_swapchain(VkDevice device, VkSwapchainKHR sc, const VkAllocationCallbacks* a) {
    if (t_swap_inside) { real_destroy_swapchain[I](device, sc, a); return; }
    struct Inside { Inside() { ++t_swap_inside; } ~Inside() { --t_swap_inside; } } inside;
    const std::vector<VkSemaphore> paced = pace::forget(sc);   // (its held presents first)
    {
        std::lock_guard<std::mutex> route_guard(g_lock);
        std::lock_guard<std::mutex> guard(g_swap_lock);
        const auto it = g_swaps.find(sc);
        if (it != g_swaps.end()) {
            if (it->second.path) retire_present_path(*it->second.path);
            if (it->second.signals) for (VkSemaphore sem : it->second.signals->images) receipts::retire(device, sem);
        }
        g_swaps.erase(sc);
        if (g_swap_latest == sc) g_swap_latest = VK_NULL_HANDLE;
        refresh_vk_swap_active_locked();
    }
    nr::pe::menu::vulkan_forget(device, sc);
    real_destroy_swapchain[I](device, sc, a);
    for (VkSemaphore sem : paced) receipts::retire(device, sem);   // (after the swap chain: no present of it waits any more)
}
void hook_swapchains(HMODULE m) {
    void* create = reinterpret_cast<void*>(GetProcAddress(m, "vkCreateSwapchainKHR"));
    void* destroy = reinterpret_cast<void*>(GetProcAddress(m, "vkDestroySwapchainKHR"));
    const bool ok = create && destroy &&
                    MH_CreateHook(create, reinterpret_cast<void*>(&hk_create_swapchain<0>),
                                  reinterpret_cast<void**>(&real_create_swapchain[0])) == MH_OK &&
                    MH_CreateHook(destroy, reinterpret_cast<void*>(&hk_destroy_swapchain<0>),
                                  reinterpret_cast<void**>(&real_destroy_swapchain[0])) == MH_OK &&
                    MH_EnableHook(create) == MH_OK && MH_EnableHook(destroy) == MH_OK;
    if (!ok) log("[nr] vulkan-1.dll's swap-chain calls could not be hooked: no Present layers on Vulkan games");
}
void hook_native_vk_device_procs(VkDevice device) {
    HMODULE m = GetModuleHandleW(L"vulkan-1.dll");
    if (!m || !device) return;
    const auto gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(reinterpret_cast<void*>(GetProcAddress(m, "vkGetDeviceProcAddr")));
    if (!gdpa) return;
    struct Entry { const char* name; void* detour; void** real; };
    const Entry entries[] = {
        {"vkCreateSwapchainKHR", reinterpret_cast<void*>(&hk_create_swapchain<1>), reinterpret_cast<void**>(&real_create_swapchain[1])},
        {"vkDestroySwapchainKHR", reinterpret_cast<void*>(&hk_destroy_swapchain<1>), reinterpret_cast<void**>(&real_destroy_swapchain[1])},
        {"vkQueuePresentKHR", reinterpret_cast<void*>(&hk_queue_present<1>), reinterpret_cast<void**>(&real_queue_present[1])},
    };
    for (const Entry& e : entries) {
        void* exported = reinterpret_cast<void*>(GetProcAddress(m, e.name));
        void* asked = reinterpret_cast<void*>(gdpa(device, e.name));
        if (!asked || asked == exported) continue;
        if (*e.real) {
            MH_EnableHook(asked);
            continue;
        }
        const MH_STATUS c = MH_CreateHook(asked, e.detour, e.real);
        if (c == MH_OK || c == MH_ERROR_ALREADY_CREATED) MH_EnableHook(asked);
    }
}

// Whether a present call comes from the game (not from DXVK / vkd3d-proton, OptiScaler, this module, a frame
// generator or Streamline). The last module asked is kept (one call per present).
// A module left out by its name only as a frame generator or Streamline (ffx, fidelityfx, sl., nvngx, libxess) through
// which every present has come for 2 s - no present from the game itself meanwhile - is the game's present path (a
// game whose presents all go through Streamline's interposer, say): taken as the game's from then on, said once (0.0.7
// served every present).
std::atomic<ULONGLONG> g_game_present_ms{0}, g_wrapped_since_ms{0};
std::mutex g_wrapper_lock;
std::vector<HMODULE> g_wrappers;   // promoted (g_wrapper_lock)
bool game_caller(void* address) {
    // asked inside vkd3d-proton's / DXVK's present, under their queue lock: the loader (GetModuleHandleExW, the loader
    // lock) only for a caller outside the module asked last
    static thread_local HMODULE last = nullptr;
    static thread_local ModuleRange last_range;
    static thread_local bool last_game = false, last_wrapper = false;
    HMODULE m = nullptr;
    if (last && in_range(last_range, address)) m = last;
    else if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                 static_cast<LPCWSTR>(address), &m) || !m)
        return true;   // code outside any module (generated): the game's
    const ULONGLONG now = GetTickCount64();
    const auto served = [&](bool game, bool wrapper) {
        if (game) { g_game_present_ms = now; g_wrapped_since_ms = 0; return true; }
        if (!wrapper) return false;
        {
            std::lock_guard<std::mutex> g(g_wrapper_lock);
            if (std::find(g_wrappers.begin(), g_wrappers.end(), m) != g_wrappers.end()) { g_game_present_ms = now; return true; }
        }
        ULONGLONG since = g_wrapped_since_ms.load();
        if (!since) { g_wrapped_since_ms = now; return false; }
        if (now - since < 2000 || now - g_game_present_ms.load() < 2000) return false;
        wchar_t path[MAX_PATH] = {};
        GetModuleFileNameW(m, path, MAX_PATH);
        {
            std::lock_guard<std::mutex> g(g_wrapper_lock);
            if (std::find(g_wrappers.begin(), g_wrappers.end(), m) == g_wrappers.end()) g_wrappers.push_back(m);
        }
        log("[nr] Vulkan presents: every present for 2 s came through %s; taken as the game's present path",
            nr::u8::narrow(path).c_str());
        g_game_present_ms = now;
        return true;
    };
    if (m == last && (last_game || m != g_ngx_vk_client.load(std::memory_order_relaxed)))
        return served(last_game, last_wrapper);
    const bool vk_ngx_engine = (m != g_opti && m != g_self) && is_vulkan_ngx_engine(m);
    bool game = false, wrapper = false;
    if (vk_ngx_engine) {
        game = true;
        static std::atomic<HMODULE> logged_ngx_engine{nullptr};
        if (logged_ngx_engine.exchange(m, std::memory_order_relaxed) != m) {
            wchar_t path[MAX_PATH] = {};
            GetModuleFileNameW(m, path, MAX_PATH);
            log("[nr] Vulkan presents: RTX Remix / Vulkan-NGX module %s accepted as the game's present path",
                nr::u8::narrow(path).c_str());
        }
    } else {
        game = m != g_opti && m != g_self && !in_translator(address);
        if (game) {
            wchar_t path[MAX_PATH] = {};
            GetModuleFileNameW(m, path, MAX_PATH);
            std::wstring name = path;
            const size_t slash = name.find_last_of(L"\\/");
            if (slash != std::wstring::npos) name = name.substr(slash + 1);
            for (wchar_t& c : name) c = wchar_t(std::towlower(c));
            // by name too: DXVK's / vkd3d-proton's DLLs share their names with OptiScaler's proxy (in_translator finds the
            // first module of a name only)
            for (const wchar_t* not_game : {L"fidelityfx", L"ffx", L"sl.", L"nvngx", L"libxess", L"vulkan-1", L"dxgi", L"d3d9",
                                            L"d3d10", L"d3d11", L"d3d12", L"dxvk", L"vkd3d"})
                if (name.find(not_game) != std::wstring::npos) game = false;
            if (!game) {   // a frame generator's or Streamline's only (not a translator's name): may be the game's path
                wrapper = true;
                for (const wchar_t* translator : {L"vulkan-1", L"dxgi", L"d3d9", L"d3d10", L"d3d11", L"d3d12", L"dxvk", L"vkd3d"})
                    if (name.find(translator) != std::wstring::npos) wrapper = false;
            }
        }
    }
    last = m;
    last_range = range_of(m);
    last_game = game;
    last_wrapper = wrapper;
    return served(game, wrapper);
}

// Command buffers are reused after their submit fence. Present wait semaphores belong to swap-chain images:
// reacquiring that image and waiting for the game's rendering proves that its earlier presentation consumed them.
struct VkPresentRing {
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = ~0u;
    VkCommandPool pool = VK_NULL_HANDLE;
    static constexpr int kSlots = 8;
    VkCommandBuffer cmd[kSlots] = {};
    VkFence fence[kSlots] = {};
    uint64_t ticket[kSlots] = {};   // the submission number each slot's fence stands for (0: none)
    // an unsplit frame reuse network run's further parts (nr::pe::PresentPieces): command buffers of the slot's own, made
    // when first wanted, submitted after cmd[slot] (vk_submit_parts; the slot's fence is on the last)
    std::vector<VkCommandBuffer> pieces[kSlots];
    std::vector<VkFence> marks[kSlots];   // the staged submission's (nr::pe::vk_submit_parts_staged), made when first wanted
    uint64_t submits = 0;
    int slot = 0;
    bool said_wait = false;
};
VkPresentRing g_vk_ring;   // g_lock
// A command buffer of ours recorded with the session's timing and not submitted: that timing is not read
// (Session::discard_timing).
void discard_session_timing() { nr::dlssnr::discard_vk_timing(); }
uint64_t vk_ring_submits() { return g_vk_ring.submits; }
bool vk_ring_done_through(uint64_t submission) {
    const VkPresentRing& R = g_vk_ring;
    if (!R.device) return true;   // no ring (made anew or gone after the device idled)
    for (int s = 0; s < VkPresentRing::kSlots; ++s)
        if (R.ticket[s] && R.ticket[s] <= submission && R.fence[s] &&
            vkWaitForFences(R.device, 1, &R.fence[s], VK_TRUE, 0) != VK_SUCCESS)   // not signalled yet
            return false;
    return true;
}
OwnImage g_vk_frame;       // the swap-chain image's copy the layers run on
OwnImage g_vk_hudless;     // HUD FIX's capture: the swap-chain image as it was before the game's HUD (GENERAL)
std::vector<std::array<OwnImage, 2>> g_vk_guides(kPresentGuideSets);   // [set][0 depth, 1 motion]: the evaluates' copies

// `device_going`: the device is destroyed next (vk_present_forget, after vk_route_teardown idled it) - the ring goes
// whatever its wait says, no handle of that device is kept.
void vk_ring_destroy(bool device_going = false) {
    VkPresentRing& R = g_vk_ring;
    if (!R.device) return;
    {   // its submissions done first (fences and command buffers in flight are not destroyed; at most 2 s)
        VkFence f[VkPresentRing::kSlots];
        uint32_t n = 0;
        for (int i = 0; i < VkPresentRing::kSlots; ++i)
            if (R.fence[i] && R.ticket[i]) f[n++] = R.fence[i];
        const VkResult w = !n ? VK_SUCCESS : test_fault("ring_wait") ? VK_TIMEOUT
                                                                       : vkWaitForFences(R.device, n, f, VK_TRUE, 2000000000ull);
        if (w != VK_SUCCESS && w != VK_ERROR_DEVICE_LOST && !device_going) {
            // not done in time: nothing of it destroyed (the ring stays; a new one is not made for another queue)
            static bool said = false;
            if (!said) { said = true; log("[nr] Present layers (Vulkan): our ring's work did not finish in 2 s; it is kept"); }
            return;
        }
        if (w != VK_SUCCESS) {   // a lost device's work never finishes: its objects may go (and must, if it is going)
            static bool said = false;
            if (!said) { said = true; log("[nr] Present layers (Vulkan): our ring's wait returned %d; the ring goes", int(w)); }
        }
    }
    for (int i = 0; i < VkPresentRing::kSlots; ++i) {
        if (R.fence[i]) vkDestroyFence(R.device, R.fence[i], nullptr);
        for (VkFence f : R.marks[i]) vkDestroyFence(R.device, f, nullptr);   // (each before its slot's fence)
    }
    if (R.pool) vkDestroyCommandPool(R.device, R.pool, nullptr);   // frees its command buffers
    const uint64_t submits = R.submits;   // the next ring numbers on from here (retired images compare against them)
    R = VkPresentRing{};
    R.submits = submits;
}
uint32_t queue_family(VkDevice device, VkQueue queue) {
    // the queues the game took (hk_get_queue), then the ones its vkCreateDevice asked for (each asked of the device:
    // only queues it was made with - vkGetDeviceQueue's rule), then NR's own queue
    uint32_t family = ~0u;
    if (!test_device_unseen() && recorded_family(device, queue, &family)) return family;
    {
        std::lock_guard<std::mutex> guard(g_devices_lock);
        for (const SeenDevice& d : g_devices) {
            if (test_device_unseen()) break;
            if (d.device != device) continue;
            for (size_t i = 0; i < d.families.size() && family == ~0u; ++i)
                for (uint32_t k = 0; k < (i < d.counts.size() ? d.counts[i] : 1u); ++k) {
                    VkQueue q = VK_NULL_HANDLE;
                    vkGetDeviceQueue(device, d.families[i], k, &q);
                    if (q == queue) { family = d.families[i]; break; }
                }
        }
    }
    if (family == ~0u && device && device == g_route_device.load() && queue == g_route_queue.load()) family = g_route_family.load();
    if (family != ~0u) record_queue(device, queue, family);
    return family;
}
// All NR work stays on the session's queue, so its graph arenas never change queue-family ownership.
bool vk_ring_for(VkDevice device, VkQueue queue) {
    VkPresentRing& R = g_vk_ring;
    if (R.device == device && R.queue == queue && R.pool) return true;
    const uint32_t family = queue_family(device, queue);
    if (family == ~0u) return false;
    if (R.device && R.family == family && R.device == device) { R.queue = queue; return true; }
    if (R.device) {   // another family: the old ring once it is idle (still busy: kept, and no layers this Present)
        vk_ring_destroy();
        if (R.device) return false;
    }
    R.device = device; R.queue = queue; R.family = family;
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = family;
    bool made = vkCreateCommandPool(device, &pci, nullptr, &R.pool) == VK_SUCCESS;
    if (made) {
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = R.pool; ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ai.commandBufferCount = VkPresentRing::kSlots;
        made = vkAllocateCommandBuffers(device, &ai, R.cmd) == VK_SUCCESS;
    }
    for (int i = 0; made && i < VkPresentRing::kSlots; ++i) {
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        made = vkCreateFence(device, &fi, nullptr, &R.fence[i]) == VK_SUCCESS;
    }
    if (!made) {
        log("[nr] Present layers (Vulkan games): our command buffers could not be made on the present's queue family %u",
            family);
        vk_ring_destroy();
        return false;
    }
    return true;
}

// An exclusive swap-chain image presented on another family visits the NR family with paired ownership
// barriers. Only these bridge command buffers touch it on the present family; graph resources stay on NR's queue.
struct PresentBridge {
    VkDevice device{}; VkQueue queue{}; uint32_t family = ~0u;
    VkCommandPool pool{}; VkCommandBuffer cmd[2]{};
    VkSemaphore to_nr{}, from_nr{}; VkFence fence{};
};
std::map<std::pair<VkQueue, int>, PresentBridge> present_bridges;
void ownership(VkCommandBuffer cmd, VkImage image, uint32_t from, uint32_t to, bool acquire) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.oldLayout = b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    b.srcQueueFamilyIndex = from; b.dstQueueFamilyIndex = to; b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    b.srcAccessMask = acquire ? 0u : VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = acquire ? VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT : 0u;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
                         0, nullptr, 0, nullptr, 1, &b);
}
PresentBridge* prepare_bridge(VkDevice device, VkQueue queue, uint32_t family, uint32_t nr_family,
                              int slot, VkImage image) {
    auto& b = present_bridges[{queue, slot}];
    if (!b.pool) {
        b.device = device; b.queue = queue; b.family = family;
        VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT; pi.queueFamilyIndex = family;
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ai.commandBufferCount = 2;
        VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}; fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        const bool made = vkCreateCommandPool(device, &pi, nullptr, &b.pool) == VK_SUCCESS &&
                          (ai.commandPool = b.pool, vkAllocateCommandBuffers(device, &ai, b.cmd) == VK_SUCCESS) &&
                          vkCreateSemaphore(device, &si, nullptr, &b.to_nr) == VK_SUCCESS &&
                          vkCreateSemaphore(device, &si, nullptr, &b.from_nr) == VK_SUCCESS && !test_fault("bridge_make") &&
                          vkCreateFence(device, &fi, nullptr, &b.fence) == VK_SUCCESS;
        if (!made) {   // nothing half made is kept: the next present makes it all again
            if (b.fence) vkDestroyFence(device, b.fence, nullptr);
            if (b.to_nr) vkDestroySemaphore(device, b.to_nr, nullptr);
            if (b.from_nr) vkDestroySemaphore(device, b.from_nr, nullptr);
            if (b.pool) vkDestroyCommandPool(device, b.pool, nullptr);   // (its command buffers with it)
            present_bridges.erase({queue, slot});
            return nullptr;
        }
    }
    if (!b.fence || vkWaitForFences(device, 1, &b.fence, VK_TRUE, 2000000000ull) != VK_SUCCESS) return nullptr;
    if (!image) return &b;   // the copy bridge records its own (prepare_copy_bridge)
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}; bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    for (int i = 0; i < 2; ++i) {
        if (vkResetCommandBuffer(b.cmd[i], 0) != VK_SUCCESS || vkBeginCommandBuffer(b.cmd[i], &bi) != VK_SUCCESS) return nullptr;
        ownership(b.cmd[i], image, i ? nr_family : family, i ? family : nr_family, i != 0);
        if (vkEndCommandBuffer(b.cmd[i]) != VK_SUCCESS) return nullptr;
    }
    return &b;
}
// The copy bridge (a CONCURRENT swap chain that leaves NR's family out): `xfer` made shared by the present family and
// NR's (transfer only), at rest in GENERAL.
bool ensure_xfer_image(OwnImage& im, VkFormat format, uint32_t w, uint32_t h, uint32_t family, uint32_t nr_family) {
    // (shared by exactly these two families: another present family makes it again)
    if (im.image && im.format == format && im.width == w && im.height == h && im.shared[0] == family &&
        im.shared[1] == nr_family)
        return true;
    retire_image(im);
    const VkDevice dev = g_vk.dev.device;
    const uint32_t families[2] = {family, nr_family};
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D; ii.format = format; ii.extent = {w, h, 1}; ii.mipLevels = 1; ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT; ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (family != nr_family) {   // (one family - NR_TEST_PRESENT_XFER only: CONCURRENT needs two different ones)
        ii.sharingMode = VK_SHARING_MODE_CONCURRENT; ii.queueFamilyIndexCount = 2; ii.pQueueFamilyIndices = families;
    }
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    OwnImage n;
    if (test_fault("xfer_image") || vkCreateImage(dev, &ii, nullptr, &n.image) != VK_SUCCESS) return false;
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(dev, n.image, &req);
    uint32_t type = ~0u;
    for (uint32_t i = 0; i < g_vk.memory.memoryTypeCount; ++i)
        if ((req.memoryTypeBits & (1u << i)) && (g_vk.memory.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            type = i;
            break;
        }
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size; ai.memoryTypeIndex = type;
    {
        nr::vram::Scope tag(nr::vram::kCopies);
        if (type == ~0u || test_fault("image_alloc") || vkAllocateMemory(dev, &ai, nullptr, &n.memory) != VK_SUCCESS) {
            destroy_image(n);
            return false;
        }
    }
    if (vkBindImageMemory(dev, n.image, n.memory, 0) != VK_SUCCESS) { destroy_image(n); return false; }
    n.format = format; n.width = w; n.height = h;
    n.shared[0] = family; n.shared[1] = nr_family;
    im = n;
    return true;
}
// Its two command buffers on the present queue: the swap chain's picture into `xfer` before our work, back after it
PresentBridge* prepare_copy_bridge(VkDevice device, VkQueue queue, uint32_t family, int slot, VkImage image, OwnImage& xfer,
                                   uint32_t w, uint32_t h) {
    PresentBridge* b = prepare_bridge(device, queue, family, family, slot, VK_NULL_HANDLE);
    if (!b) return nullptr;
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}; bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    for (int i = 0; i < 2; ++i) {
        if (vkResetCommandBuffer(b->cmd[i], 0) != VK_SUCCESS || vkBeginCommandBuffer(b->cmd[i], &bi) != VK_SUCCESS) return nullptr;
        const VkCommandBuffer c = b->cmd[i];
        if (i == 0) {
            vk_barrier(c, image, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            vk_barrier(c, xfer.image, xfer.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            vk_copy(c, image, 0, 0, xfer.image, 0, 0, w, h);
            vk_barrier(c, xfer.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
            vk_barrier(c, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        } else {
            vk_barrier(c, image, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            vk_barrier(c, xfer.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            vk_copy(c, xfer.image, 0, 0, image, 0, 0, w, h);
            vk_barrier(c, xfer.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
            vk_barrier(c, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        }
        if (vkEndCommandBuffer(c) != VK_SUCCESS) return nullptr;
    }
    xfer.layout = VK_IMAGE_LAYOUT_GENERAL;
    return b;
}
void destroy_present_bridges(VkDevice device) {
    for (auto i = present_bridges.begin(); i != present_bridges.end();) {
        auto& b = i->second;
        if (b.device != device) { ++i; continue; }
        if (b.fence) vkDestroyFence(device, b.fence, nullptr);
        if (b.to_nr) vkDestroySemaphore(device, b.to_nr, nullptr);
        if (b.from_nr) vkDestroySemaphore(device, b.from_nr, nullptr);
        if (b.pool) vkDestroyCommandPool(device, b.pool, nullptr);
        i = present_bridges.erase(i);
    }
}

// The swap chain's encoding in DXGI's terms, for present_encoding / w2_present_encoding: its format's DXGI twin and
// its colour space (always set on Vulkan).
DXGI_FORMAT dxgi_twin(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R16G16B16A16_SFLOAT: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return DXGI_FORMAT_R10G10B10A2_UNORM;
        // the same encodings with red and blue the other way round (the frame is worked in its own format; the twin
        // only names the encoding): X11 / Wayland's usual 10-bit swap chains, as 0.0.7's Vulkan Present took them
        case VK_FORMAT_A2R10G10B10_UNORM_PACK32: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case VK_FORMAT_R16G16B16A16_UNORM: return DXGI_FORMAT_R16G16B16A16_UNORM;
        case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case VK_FORMAT_A8B8G8R8_UNORM_PACK32: case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
        default: return DXGI_FORMAT_UNKNOWN;
    }
}
int dxgi_space(VkColorSpaceKHR s) {
    switch (s) {
        case VK_COLOR_SPACE_SRGB_NONLINEAR_KHR: return int(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        case VK_COLOR_SPACE_HDR10_ST2084_EXT: return int(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
        case VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT: return int(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709);
        default: return -1;   // not served
    }
}
VkFormat unorm_twin(VkFormat f) {   // a storage-writable view of the same bytes
    switch (f) {
        case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
        case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
        case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return VK_FORMAT_A8B8G8R8_UNORM_PACK32;
        default: return f;
    }
}
bool vk_format_has(VkFormat f, VkFormatFeatureFlags need) {
    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(g_vk.dev.physical, f, &fp);
    return (fp.optimalTilingFeatures & need) == need;
}
// The Present layers' frame where the swap chain's format (its UNORM twin) cannot be the layers' (not one they know, or
// not one our programs can store into): a wider one of the same meaning, the swap chain's picture taken in and given
// back by blits (0.0.7's Vulkan finished picture went through RGBA16F the same way) - 16-bit UNORM for UNORM formats
// (code values kept: a blit between UNORM formats converts the normalised value), 16-bit float for float ones;
// VK_FORMAT_UNDEFINED for anything else (SNORM, integer: not a picture of a known meaning).
VkFormat present_blit_format(VkFormat f) {
    switch (unorm_twin(f)) {
        case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_B10G11R11_UFLOAT_PACK32: case VK_FORMAT_R32G32B32A32_SFLOAT:
        case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32:
            return VK_FORMAT_R16G16B16A16_SFLOAT;
        case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_A8B8G8R8_UNORM_PACK32:
        case VK_FORMAT_A2R10G10B10_UNORM_PACK32: case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_R16G16B16A16_UNORM:
        case VK_FORMAT_R5G6B5_UNORM_PACK16: case VK_FORMAT_B5G6R5_UNORM_PACK16: case VK_FORMAT_R5G5B5A1_UNORM_PACK16:
        case VK_FORMAT_B5G5R5A1_UNORM_PACK16: case VK_FORMAT_A1R5G5B5_UNORM_PACK16: case VK_FORMAT_R4G4B4A4_UNORM_PACK16:
        case VK_FORMAT_B4G4R4A4_UNORM_PACK16: case VK_FORMAT_A4R4G4B4_UNORM_PACK16: case VK_FORMAT_A4B4G4R4_UNORM_PACK16:
            return VK_FORMAT_R16G16B16A16_UNORM;
        default:
            return VK_FORMAT_UNDEFINED;
    }
}
void vk_blit(VkCommandBuffer cmd, VkImage src, VkImage dst, uint32_t w, uint32_t h) {   // TRANSFER_SRC -> TRANSFER_DST
    VkImageBlit b{};
    b.srcSubresource = b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    b.srcOffsets[1] = b.dstOffsets[1] = {int32_t(w), int32_t(h), 1};
    vkCmdBlitImage(cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b,
                   VK_FILTER_NEAREST);
}

// NR_DEBUG_PRESENT_DUMP=<folder> (measurement only, as on D3D12): the swap-chain image as our command buffer leaves it
// (after the Present layers), copied to the CPU (the present waits for it) and written raw, rows packed, p_NNNNN.raw;
// 60 presents from NR_DEBUG_PRESENT_FROM on.
struct VkDump {
    std::string folder;
    uint64_t from = 0, seen = 0, written = 0;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize size = 0;
    void* mapped = nullptr;
    VkDump() {
        char b[MAX_PATH * 4] = {};
        if (GetEnvironmentVariableA("NR_DEBUG_PRESENT_DUMP", b, MAX_PATH)) folder = b;
        char f[32] = {};
        if (GetEnvironmentVariableA("NR_DEBUG_PRESENT_FROM", f, 32)) from = std::strtoull(f, nullptr, 10);
        if (!folder.empty()) nr::u8::make_dir(folder.c_str(), nullptr);
    }
    bool wanted() { return !folder.empty() && seen++ >= from && written < 60; }
    bool ensure(VkDevice d, VkDeviceSize bytes) {
        if (buffer && size >= bytes) return true;
        if (buffer) { vkUnmapMemory(d, memory); vkDestroyBuffer(d, buffer, nullptr); vkFreeMemory(d, memory, nullptr); buffer = VK_NULL_HANDLE; }
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = bytes; bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (vkCreateBuffer(d, &bi, nullptr, &buffer) != VK_SUCCESS) { buffer = VK_NULL_HANDLE; return false; }
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(d, buffer, &req);
        const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        uint32_t type = ~0u;
        for (uint32_t i = 0; i < g_vk.memory.memoryTypeCount; ++i)
            if ((req.memoryTypeBits & (1u << i)) && (g_vk.memory.memoryTypes[i].propertyFlags & want) == want) { type = i; break; }
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size; ai.memoryTypeIndex = type;
        if (type == ~0u || vkAllocateMemory(d, &ai, nullptr, &memory) != VK_SUCCESS || vkBindBufferMemory(d, buffer, memory, 0) != VK_SUCCESS ||
            vkMapMemory(d, memory, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS) {
            vkDestroyBuffer(d, buffer, nullptr); buffer = VK_NULL_HANDLE;
            return false;
        }
        size = bytes;
        return true;
    }
};
VkDump g_vk_dump;

const VkPresentInfoKHR* vk_present_one(VkQueue queue, const VkPresentInfoKHR* info) {
    nr::pe::watchdog::Phase phase("Present layers (Vulkan)");
    static thread_local VkPresentInfoKHR t_info;
    static thread_local VkSemaphore t_done;
    std::unique_lock<std::mutex> guard(g_lock);
    const nr::asi::hudcap::Own own;   // its commands pass HUD FIX's capture hooks unseen
    if (!info || info->swapchainCount != 1) return nullptr;
    const VkSwapchainKHR sc = info->pSwapchains[0];
    SwapRec rec;
    bool known = false;
    {
        std::lock_guard<std::mutex> sg(g_swap_lock);
        auto it = g_swaps.find(sc);
        known = it != g_swaps.end();
        if (!known) it = g_swaps.find(g_swap_latest);
        if (it == g_swaps.end()) return nullptr;
        rec = it->second;
    }
    if (!rec.path || !rec.signals) return nullptr;
    if (!known) {
        // A frame generator's unobserved chain may use the same format, but owns different images and waits.
        rec.path = std::make_shared<VkPresentPath>("Vulkan games");
        rec.signals = std::make_shared<PresentSignals>(); rec.signals->device = rec.device;
        rec.images.clear();
        std::lock_guard<std::mutex> sg(g_swap_lock);
        g_swaps[sc] = rec; known = true;
    }
    VkPresentPath& P = *rec.path;
    P.presents = g_vk_present.presents;
    P.sets = g_vk_present.sets;
    tick_vk_retired();
    nr::asi::wilsjo2_vk_tick();
    const std::shared_ptr<const Chain> chain = chain_now();
    const std::vector<const Layer*> layers = vk_present_plan(P, chain);
    g_vk_present.wanted = P.wanted.load();
    if (layers.empty() && !g_vk_is_dxvk) {
        nr::asi::hudcap::vk_present(VK_NULL_HANDLE, {}, VK_NULL_HANDLE, VK_NULL_HANDLE, 0, 0, false);
        hud_report(false, true);
    }
    if (layers.empty() || g_vk_is_dxvk) return nullptr;
    if (GetTickCount64() - g_present.evaluate_ms.load() > 1000) nr::dlssnr::frame_keys();   // as on D3D12
    // HUD FIX's capture (nr_asi_hudcap.hpp): its verdict once our command buffer has begun (below); a Present that
    // leaves before it (or whose command buffer is not submitted) disarms it, so no copy of it outlives the layers
    const uint32_t hud_mode = chain->hud.mode;
    struct HudDisarm {
        bool on = true;
        ~HudDisarm() {
            if (!on) return;
            nr::asi::hudcap::vk_present(VK_NULL_HANDLE, {}, VK_NULL_HANDLE, VK_NULL_HANDLE, 0, 0, false);
            hud_report(false, true);
        }
    } hud_disarm;
    const auto note_all = [&](const char* why) {
        for (const Layer* l : layers) layer_note(*l, 2, 3, why);
        P.served_ms = GetTickCount64(); g_vk_present.served_ms = P.served_ms.load();
    };
    if (!vk_route_ready(rec.device) || g_vk.dev.device != rec.device) {
        note_all("NR cannot run on this Vulkan device (see the log)");
        return nullptr;
    }
    if (rec.images.empty() || !known) {
        // winevulkan's export, through OptiScaler's detour where it has one: the images the game presents
        static const auto get_images = reinterpret_cast<PFN_vkGetSwapchainImagesKHR>(reinterpret_cast<void*>(
            GetProcAddress(GetModuleHandleW(L"vulkan-1.dll"), "vkGetSwapchainImagesKHR")));
        uint32_t n = 0;
        if (get_images) get_images(rec.device, sc, &n, nullptr);
        rec.images.resize(n);
        if (!n || get_images(rec.device, sc, &n, rec.images.data()) < 0) rec.images.clear();
        if (known) { std::lock_guard<std::mutex> sg(g_swap_lock); g_swaps[sc].images = rec.images; }
    }
    const uint32_t index = info->pImageIndices ? info->pImageIndices[0] : ~0u;
    if (index >= rec.images.size()) { note_all("its swap-chain images could not be read"); return nullptr; }
    const VkImage image = rec.images[index];
    auto& signals = rec.signals->images;
    while (signals.size() < rec.images.size()) {
        VkSemaphoreCreateInfo ci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO}; VkSemaphore sem{};
        if (vkCreateSemaphore(rec.device, &ci, nullptr, &sem) != VK_SUCCESS) return nullptr;
        receipts::watch(rec.device, sem);
        signals.push_back(sem);
    }
    const VkSemaphore done = signals[index];
    const uint32_t w = rec.extent.width, h = rec.extent.height;
    // The layers' frame: the swap chain's format (its UNORM twin for *_SRGB) copied in and out where the layers know it and
    // our programs store into it (the fast way); else a wider format by blits (present_blit_format), an *_SRGB swap
    // chain's bits copied into P.stage (its UNORM twin) first so the blits keep the encoded values.
    // NR_TEST_PRESENT_BLIT=1 (tests): the blits for every format.
    static const bool force_blit = [] { const char* e = std::getenv("NR_TEST_PRESENT_BLIT"); return e && e[0] == '1'; }();
    const VkFormat own_twin = unorm_twin(rec.format);
    const VkFormatFeatureFlags storable = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                          VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    const bool direct = !force_blit && dxgi_twin(rec.format) != DXGI_FORMAT_UNKNOWN && vk_format_has(own_twin, storable);
    const bool via_stage = !direct && own_twin != rec.format;
    const VkFormatFeatureFlags blits = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
    const VkFormat ff = direct ? own_twin
                        : present_blit_format(rec.format) != VK_FORMAT_UNDEFINED &&
                                  vk_format_has(present_blit_format(rec.format), storable | blits) &&
                                  vk_format_has(via_stage ? own_twin : rec.format, blits)
                              ? present_blit_format(rec.format) : VK_FORMAT_UNDEFINED;
    if (!direct && ff != VK_FORMAT_UNDEFINED && !P.said_blit) {
        P.said_blit = true;
        log("[nr] Present layers (Vulkan): the swap chain's format %d is taken in and out by blits through format %d%s",
            int(rec.format), int(ff), force_blit ? " (NR_TEST_PRESENT_BLIT)" : "");
    }
    const DXGI_FORMAT twin = dxgi_twin(direct || ff == VK_FORMAT_UNDEFINED ? rec.format : ff);
    const int space = dxgi_space(rec.space);
    bool unusable = false;
    const std::vector<VkPresentRun> runs = present_runs(layers, space, true, twin, 0.f, twin != DXGI_FORMAT_UNKNOWN && space >= 0,
                                                        &unusable, 2, "Vulkan Present", nullptr);
    if (unusable != P.unusable) {
        P.unusable = unusable;
        log(unusable ? "[nr] Present layers (Vulkan): this swap chain cannot be served (colour space %d, format %d); the "
                       "RenoDX ones do not run until it can (never in another place)"
                     : "[nr] Present layers (Vulkan): the swap chain can be served again (colour space %d, format %d)",
            int(rec.space), int(rec.format));
    }
    P.served_ms = GetTickCount64(); g_vk_present.served_ms = P.served_ms.load();
    if (runs.empty()) return nullptr;
    const VkQueue work_queue = g_route_queue.load();
    const uint32_t present_family = queue_family(rec.device, queue), nr_family = queue_family(rec.device, work_queue);
    if (present_family == ~0u || nr_family == ~0u) { note_all("the present queue's family is not known"); return nullptr; }
    // A swap chain shared (CONCURRENT) by families that leave NR's out: the present queue copies its picture into P.xfer
    // (shared by both families) and back around our work (0.0.7 worked on the present queue itself); the swap chain's
    // image is not touched by NR's queue. NR_TEST_PRESENT_XFER=1 (tests): this way for every swap chain.
    static const bool force_xfer = [] { const char* e = std::getenv("NR_TEST_PRESENT_XFER"); return e && e[0] == '1'; }();
    const bool copy_bridge = force_xfer || (rec.sharing == VK_SHARING_MODE_CONCURRENT && present_family != nr_family &&
                                            std::find(rec.families.begin(), rec.families.end(), nr_family) == rec.families.end());
    const VkImageUsageFlags copies = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    const char* refused = (rec.usage & copies) != copies ? "its swap-chain images cannot be copied (their usage)"
                          : ff == VK_FORMAT_UNDEFINED || !ensure_image(P.frame, ff, w, h) ||
                                    (via_stage && !ensure_image(P.stage, own_twin, w, h, true))
                              ? "Present cannot serve this swap chain's colour format"
                          : !vk_ring_for(rec.device, work_queue) ? "our command buffers could not be made (see the log)" : nullptr;
    if (refused) {
        for (const VkPresentRun& r : runs) layer_note(*r.layer, 2, 3, refused);
        return nullptr;
    }
    VkPresentRing& R = g_vk_ring;
    const int s = R.slot;
    if (!R.fence[s]) {   // a failed submit's fence that could not be made again: made here, or no layers this Present
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}; fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        const VkResult e = test_fault("present_fence") ? VK_ERROR_OUT_OF_DEVICE_MEMORY : vkCreateFence(R.device, &fi, nullptr, &R.fence[s]);
        if (e != VK_SUCCESS) {
            R.fence[s] = VK_NULL_HANDLE;
            for (const VkPresentRun& r : runs) layer_note(*r.layer, 2, 3, "our command buffers could not be made (see the log)");
            static bool said = false;
            if (!said) { said = true; log("[nr] Present layers (Vulkan): our fence could not be made (%d); tried again at the next Present", int(e)); }
            return nullptr;
        }
    }
    if (const VkResult w = test_fault("present_wait") ? VK_ERROR_DEVICE_LOST
                                                       : vkWaitForFences(R.device, 1, &R.fence[s], VK_TRUE, 2000000000ull);
        w != VK_SUCCESS) {
        if (!R.said_wait) {
            R.said_wait = true;
            if (w == VK_TIMEOUT)
                log("[nr] Present layers (Vulkan): our previous command buffer did not finish in 2 s; presents go on "
                    "without the layers until it does");
            else
                log("[nr] Present layers (Vulkan): waiting for our previous command buffer returned %d; presents go on "
                    "without the layers", int(w));
        }
        return nullptr;
    }
    R.said_wait = false;
    PresentBridge* bridge = nullptr;
    if (copy_bridge) {
        if (!ensure_xfer_image(P.xfer, rec.format, w, h, present_family, nr_family) ||
            !(bridge = prepare_copy_bridge(rec.device, queue, present_family, s, image, P.xfer, w, h))) {
            note_all("the swap chain is not shared with NR's queue family and its copy for NR could not be made");
            return nullptr;
        }
        if (!P.said_xfer) {
            P.said_xfer = true;
            log("[nr] Present layers (Vulkan): the swap chain is not shared with NR's queue family (%u); the present "
                "queue's family (%u) copies its picture for NR and back%s", nr_family, present_family,
                force_xfer ? " (NR_TEST_PRESENT_XFER)" : "");
        }
    } else if (present_family != nr_family && rec.sharing == VK_SHARING_MODE_EXCLUSIVE) {
        bridge = prepare_bridge(rec.device, queue, present_family, nr_family, s, image);
        if (!bridge) { note_all("the present queue's ownership bridge is not ready"); return nullptr; }
    }
    // the picture NR's command buffer reads and writes: the swap chain's image (at rest PRESENT_SRC), or its copy
    const VkImage pic = copy_bridge ? P.xfer.image : image;
    const VkImageLayout pic_rest = copy_bridge ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    const VkCommandBuffer first = R.cmd[s];
    VkCommandBuffer cmd = first;   // (where the recording goes on: a network run in parts ends in its last part)
    if (vkResetCommandBuffer(cmd, 0) != VK_SUCCESS || vkBeginCommandBuffer(cmd, &bi) != VK_SUCCESS) return nullptr;
    nr::gpu::reset(cmd);
    nr::gpu::Scope recording(nr::gpu::recording(cmd));
    g_native_uses.touch();
    if (bridge && !copy_bridge) ownership(cmd, image, present_family, nr_family, true);
    const VkImageLayout frame_layout_was = P.frame.layout, stage_layout_was = P.stage.layout;
    static const bool read_back_off = [] { const char* e = std::getenv("NR_PRESENT_READ_BACK"); return e && e[0] == '0'; }();
    const bool read_back = !read_back_off && direct && !copy_bridge && rec.format == own_twin &&
                           (rec.usage & VK_IMAGE_USAGE_SAMPLED_BIT) &&
                           vk_format_has(rec.format, VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) &&
                           !runs.empty() && renodx_layer(*runs.front().layer);
    const VkImageLayout pic_now = read_back ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    nr::dlssnr::VkImageRef back_ref{};
    if (read_back) {
        vk_barrier(cmd, pic, pic_rest, pic_now);
        if (P.frame.layout != VK_IMAGE_LAYOUT_GENERAL)
            vk_barrier(cmd, P.frame.image, P.frame.layout, VK_IMAGE_LAYOUT_GENERAL);
        P.frame.layout = VK_IMAGE_LAYOUT_GENERAL;
        back_ref.image = uint64_t(reinterpret_cast<uintptr_t>(pic));
        back_ref.format = uint32_t(rec.format);
        back_ref.width = w;
        back_ref.height = h;
        back_ref.layout = uint32_t(pic_now);
        back_ref.usage = uint32_t(rec.usage);
    } else {
        vk_barrier(cmd, pic, pic_rest, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        vk_barrier(cmd, P.frame.image, P.frame.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        if (direct) {
            vk_copy(cmd, pic, 0, 0, P.frame.image, 0, 0, w, h);
        } else {   // (the blits: the swap chain's picture, through its UNORM twin for *_SRGB, into the wider frame)
            VkImage from = pic;
            if (via_stage) {
                vk_barrier(cmd, P.stage.image, P.stage.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                vk_copy(cmd, pic, 0, 0, P.stage.image, 0, 0, w, h);
                vk_barrier(cmd, P.stage.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                P.stage.layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                from = P.stage.image;
            }
            vk_blit(cmd, from, P.frame.image, w, h);
        }
        vk_barrier(cmd, P.frame.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
        P.frame.layout = VK_IMAGE_LAYOUT_GENERAL;
    }
    // HUD FIX's capture: armed for Auto and Captured (only where the swap chain's images can be copied: it copies from
    // them in the game's command buffers), copying into P.hudless - made GENERAL here, before the game's next
    // command buffers (they run after this one) copy into it; its verdict on this frame
    const bool hud_armed = (hud_mode == 1 || hud_mode == 3) && (rec.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    const bool hud_image = hud_armed && ensure_image(P.hudless, unorm_twin(rec.format), w, h);
    const VkImageLayout hud_layout_was = P.hudless.layout;
    if (hud_image && P.hudless.layout != VK_IMAGE_LAYOUT_GENERAL) {
        vk_barrier(cmd, P.hudless.image, P.hudless.layout, VK_IMAGE_LAYOUT_GENERAL);
        P.hudless.layout = VK_IMAGE_LAYOUT_GENERAL;
    }
    const nr::asi::hudcap::FrameVk hud_cap = nr::asi::hudcap::vk_present(
        rec.device, rec.images, image, hud_image ? P.hudless.image : VK_NULL_HANDLE, w, h, hud_armed);
    const bool hud_captured = hud_image && hud_cap.result == nr::asi::hudcap::Result::kCaptured;
    hud_report(!runs.empty(), true, hud_captured, hud_cap.why, false, false, std::string(), "", hud_cap.broken);
    // not submitted: the layouts this command buffer would have set are not there, and the capture is disarmed
    const auto unsubmitted = [&] {
        P.hudless.layout = hud_layout_was;
        P.frame.layout = frame_layout_was;
        P.stage.layout = stage_layout_was;
        hud_disarm.on = true;
        discard_session_timing();   // its timing queries were never reset on the GPU
    };
    hud_disarm.on = false;
    VkHudless hudless;
    if (hud_captured) {
        hudless.image = w2_of(P.hudless);
    }
    // An unsplit frame reuse network run's parts (nr::pe::PresentPieces): further command buffers of this slot, submitted
    // after this one, each alone - its own GPU job (a compositor's work waits for one part, not the whole network); what
    // follows the run goes into the last one handed out. `parts`: those handed out this Present.
    std::vector<VkCommandBuffer> parts;
    nr::pe::PresentPieces pieces;
    pieces.next_vk = [&parts, &R, s] { return nr::pe::vk_piece_begin(R.device, R.pool, R.pieces[s], parts, "Present layers (Vulkan)"); };
    // (staged: a present held on this queue goes in between the parts - NR's work on another queue does not hold it back)
    pieces.staged = work_queue == queue && pace::parts_possible();
    bool filled = !read_back;
    bool changed = false;
    {
        const nr::pe::PiecesOn on(&pieces);
        changed = vk_present_run(cmd, P, chain, runs, P.frame.image, ff, w, h, hudless,
                                 read_back ? &back_ref : nullptr, &filled);
    }
    if (pieces.last_vk) cmd = pieces.last_vk;
    if (changed && filled) {
        vk_barrier(cmd, P.frame.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        vk_barrier(cmd, pic, pic_now, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        if (direct) {
            vk_copy(cmd, P.frame.image, 0, 0, pic, 0, 0, w, h);
        } else if (via_stage) {
            vk_barrier(cmd, P.stage.image, P.stage.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            vk_blit(cmd, P.frame.image, P.stage.image, w, h);
            vk_barrier(cmd, P.stage.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            P.stage.layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            vk_copy(cmd, P.stage.image, 0, 0, pic, 0, 0, w, h);
        } else {
            vk_blit(cmd, P.frame.image, pic, w, h);
        }
        vk_barrier(cmd, pic, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, pic_rest);
        vk_barrier(cmd, P.frame.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
    } else {
        vk_barrier(cmd, pic, pic_now, pic_rest);
    }
    const uint32_t bpp = rec.format == VK_FORMAT_R16G16B16A16_SFLOAT ? 8u : 4u;
    const bool dump = g_vk_dump.wanted() && g_vk_dump.ensure(R.device, VkDeviceSize(w) * h * bpp);
    if (dump) {
        vk_barrier(cmd, pic, pic_rest, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy c{};
        c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        c.imageExtent = {w, h, 1};
        vkCmdCopyImageToBuffer(cmd, pic, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_vk_dump.buffer, 1, &c);
        vk_barrier(cmd, pic, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, pic_rest);
    }
    if (bridge && !copy_bridge) ownership(cmd, image, nr_family, present_family, false);
    if (vkEndCommandBuffer(first) != VK_SUCCESS || !nr::pe::vk_end_parts(parts) || vkResetFences(R.device, 1, &R.fence[s]) != VK_SUCCESS) {
        unsubmitted();
        return nullptr;
    }
    std::vector<VkPipelineStageFlags> stages(info->waitSemaphoreCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.waitSemaphoreCount = info->waitSemaphoreCount;
    si.pWaitSemaphores = info->pWaitSemaphores;
    si.pWaitDstStageMask = stages.data();
    si.commandBufferCount = 1; si.pCommandBuffers = &first;
    si.signalSemaphoreCount = 1; si.pSignalSemaphores = &done;
    R.ticket[s] = ++R.submits;   // under g_lock (a failed submit re-makes the fence signalled: then done at once)
    guard.unlock();   // our submit takes the queue's lock (hk_queue_submit), as the game's do
    VkResult r = VK_SUCCESS;
    bool work_submitted = false, released = false;
    const VkPipelineStageFlags all = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    if (bridge) {
        VkSubmitInfo release{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        release.waitSemaphoreCount = si.waitSemaphoreCount; release.pWaitSemaphores = si.pWaitSemaphores;
        release.pWaitDstStageMask = si.pWaitDstStageMask;
        release.commandBufferCount = 1; release.pCommandBuffers = &bridge->cmd[0];
        release.signalSemaphoreCount = 1; release.pSignalSemaphores = &bridge->to_nr;
        r = vkQueueSubmit(queue, 1, &release, VK_NULL_HANDLE);
        released = r == VK_SUCCESS;
        si.waitSemaphoreCount = 1; si.pWaitSemaphores = &bridge->to_nr; si.pWaitDstStageMask = &all;
        si.pSignalSemaphores = &bridge->from_nr;
    }
    // our work: its command buffer - or, a network run in parts, the first one with the waits, then each part alone, the
    // last with the signals and the fence (vk_submit_parts). `went`: the first went (its waits are taken).
    const auto submit_work = [&](bool& went) -> VkResult {
        VkSubmitInfo head = si;
        if (!parts.empty()) { head.signalSemaphoreCount = 0; head.pSignalSemaphores = nullptr; }
        if (!parts.empty()) {   // (staged: the gate asked here, g_lock open)
            const nr::pe::PartsGate gate = pace::parts_gate();
            VkResult staged = VK_SUCCESS;
            if (gate.active && nr::pe::vk_submit_parts_staged(R.device, work_queue, head, si, parts, R.fence[s], R.marks[s],
                                                              gate, {}, {}, staged, went, "present_submit",
                                                              "Present layers (Vulkan)"))
                return staged;
            if (!gate.active) nr::pe::staged_count(nr::pe::StagedOutcome::closed, pace::now_ms());
        }
        const VkResult e = test_fault("present_submit") ? VK_ERROR_OUT_OF_DEVICE_MEMORY
                           : vkQueueSubmit(work_queue, 1, &head, parts.empty() ? R.fence[s] : VK_NULL_HANDLE);
        went = e == VK_SUCCESS;
        return !went || parts.empty() ? e : nr::pe::vk_submit_parts(work_queue, si, parts, R.fence[s], "Present layers (Vulkan)");
    };
    if (r == VK_SUCCESS) {
        r = submit_work(work_submitted);
        if (!work_submitted && bridge && !copy_bridge)   // the exclusive image's ownership went to NR's family with the
            // release: only NR's work gives it back - once more (a failed submit leaves everything it names as it was)
            r = submit_work(work_submitted);
    }
    if (r == VK_SUCCESS && bridge) {
        VkSubmitInfo acquire{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        acquire.waitSemaphoreCount = 1; acquire.pWaitSemaphores = &bridge->from_nr; acquire.pWaitDstStageMask = &all;
        acquire.commandBufferCount = 1; acquire.pCommandBuffers = &bridge->cmd[1];
        acquire.signalSemaphoreCount = 1; acquire.pSignalSemaphores = &done;
        r = vkResetFences(rec.device, 1, &bridge->fence);
        if (r == VK_SUCCESS) r = vkQueueSubmit(queue, 1, &acquire, bridge->fence);
    }
    if (r != VK_SUCCESS && released) {   // a bridge step went without the bridge's fence: its queues drained before its
                                         // command buffers are recorded again (rare: the failure path only)
        vkQueueWaitIdle(queue);
        if (work_submitted && work_queue != queue) vkQueueWaitIdle(work_queue);
    }
    guard.lock();
    if (r != VK_SUCCESS) {
        // Never destroy the fence of NR work that was successfully submitted before the error. A failed submit leaves
        // its semaphores as they were (the spec): what decides is whether anything that did go consumed the waits.
        if (!work_submitted) {
            vkDestroyFence(R.device, R.fence[s], nullptr);
            VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}; fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
            if (test_fault("present_fence") || vkCreateFence(R.device, &fi, nullptr, &R.fence[s]) != VK_SUCCESS)
                R.fence[s] = VK_NULL_HANDLE;
            unsubmitted();
        }
        static bool said = false;
        if (!released) {   // the present's own waits untouched: it goes on as the game made it, without the layers
            if (!said) { said = true; log("[nr] Present layers (Vulkan): our submit returned %d; that present goes on without the layers", int(r)); }
            return nullptr;
        }
        if (copy_bridge) {   // the swap-chain image itself untouched (its copy is NR's): presented once the bridge's
                             // last submitted step is done
            if (!said) { said = true; log("[nr] Present layers (Vulkan): our submit returned %d; that present goes on without the layers", int(r)); }
            t_info = *info;
            t_info.waitSemaphoreCount = 1;
            t_done = work_submitted ? bridge->from_nr : bridge->to_nr;
            t_info.pWaitSemaphores = &t_done;
            return &t_info;
        }
        // The exclusive bridge stopped half way (NR's work not taken twice, or the way back not): the image's ownership
        // is not the present family's. Reported to the caller; the bridge (its semaphores may be left signalled, its
        // queues drained above) is made anew.
        if (!said) { said = true; log("[nr] Present layers (Vulkan): our submit returned %d; reported to the caller", int(r)); }
        t_present_failure = r;
        for (auto i = present_bridges.begin(); i != present_bridges.end(); ++i)
            if (&i->second == bridge) {
                PresentBridge& b = i->second;
                vkDestroyFence(b.device, b.fence, nullptr);
                vkDestroySemaphore(b.device, b.to_nr, nullptr);
                vkDestroySemaphore(b.device, b.from_nr, nullptr);
                vkDestroyCommandPool(b.device, b.pool, nullptr);
                present_bridges.erase(i);
                break;
            }
        return nullptr;
    }
    if (dump && vkWaitForFences(R.device, 1, &R.fence[s], VK_TRUE, 5000000000ull) == VK_SUCCESS) {
        char path[MAX_PATH * 4 + 32];
        std::snprintf(path, sizeof path, "%s\\p_%05llu.raw", g_vk_dump.folder.c_str(),
                      static_cast<unsigned long long>(g_vk_dump.written));
        if (FILE* f = nr::u8::fopen(path, "wb")) {
            std::fwrite(g_vk_dump.mapped, 1, size_t(w) * h * bpp, f);
            std::fclose(f);
        }
        log("[nr] debug present dump %llu: %ux%u VkFormat %d (Vulkan)", static_cast<unsigned long long>(g_vk_dump.written),
            w, h, int(rec.format));
        ++g_vk_dump.written;
    }
    R.slot = (s + 1) % VkPresentRing::kSlots;
    t_info = *info;
    t_info.waitSemaphoreCount = 1;
    t_done = done;
    t_info.pWaitSemaphores = &t_done;
    return &t_info;
}

// Each served image consumes the preceding wait chain. Keep the original Present's pNext/results and all images,
// including unsupported ones; only its final wait list changes.
const VkPresentInfoKHR* vk_present_layers(VkQueue queue, const VkPresentInfoKHR* info) {
    if (!info || !info->pSwapchains || !info->pImageIndices) return nullptr;
    static thread_local VkPresentInfoKHR result;
    static thread_local VkSemaphore done;
    { std::lock_guard<std::mutex> guard(g_lock); ++g_vk_present.presents; }
    std::vector<VkSemaphore> waits;
    if (info->waitSemaphoreCount) waits.assign(info->pWaitSemaphores, info->pWaitSemaphores + info->waitSemaphoreCount);
    bool changed = false;
    for (uint32_t i = 0; i < info->swapchainCount; ++i) {
        VkPresentInfoKHR one = *info;
        one.pNext = nullptr; one.pResults = nullptr; one.swapchainCount = 1;
        one.pSwapchains = info->pSwapchains + i; one.pImageIndices = info->pImageIndices + i;
        one.waitSemaphoreCount = uint32_t(waits.size()); one.pWaitSemaphores = waits.data();
        if (const auto* served = vk_present_one(queue, &one)) {
            waits.assign(served->pWaitSemaphores, served->pWaitSemaphores + served->waitSemaphoreCount);
            changed = true;
        }
        if (t_present_failure < 0) return nullptr;
    }
    if (!changed) return nullptr;
    result = *info; done = waits.front(); result.waitSemaphoreCount = 1; result.pWaitSemaphores = &done;
    return &result;
}

void retire_present_path(VkPresentPath& P) {
    vk_forget(P.vk); P.layers.clear();
    P.clear_hud_inputs();
    for (OwnImage* im : {&P.frame, &P.stage, &P.xfer, &P.hudless, &P.linear, &P.encoded, &P.hud_back, &P.hud_stats})
        retire_image(*im);
    for (auto& set : P.sets) set = VkGuideSet{};
}

// The device goes (vk_route_teardown, its queues idle): everything of the Present layers on it.
void vk_present_forget() {
    VkPresentPath& P = g_vk_present;
    vk_forget(P.vk);
    P.layers.clear();
    for (VkGuideSet& g : P.sets) g = VkGuideSet{};
    retire_image(P.linear);
    retire_image(P.encoded);
    P.clear_hud_inputs();
    for (OwnImage* im : {&P.hud_back, &P.hud_stats}) retire_image(*im);
    retire_image(g_vk_frame);
    retire_image(g_vk_hudless);
    for (auto& set : g_vk_guides) for (OwnImage& im : set) retire_image(im);
    vk_ring_destroy(true);
    destroy_present_bridges(g_vk.dev.device);
    forget_vk_swapchains(g_vk.dev.device);
}

// g_lock already held. A missed per-swapchain destroy must not leave a
// handle or a latest-chain alias pointing at a destroyed device.
void forget_vk_swapchains(VkDevice device) {
    std::lock_guard<std::mutex> sg(g_swap_lock);
    for (auto it = g_swaps.begin(); it != g_swaps.end();) {
        auto& rec = it->second;
        if (rec.device != device) { ++it; continue; }
        if (rec.path) retire_present_path(*rec.path);
        if (rec.signals) {
            for (VkSemaphore sem : rec.signals->images) receipts::retire(device, sem);
            rec.signals->images.clear();
        }
        if (g_swap_latest == it->first) g_swap_latest = VK_NULL_HANDLE;
        it = g_swaps.erase(it);
    }
    refresh_vk_swap_active_locked();
}

// At a Vulkan evaluate while the chain has Present layers: its depth and motion copied (in the game's command buffer,
// before the upscaler) into the oldest guide set, kept SHADER_READ_ONLY_OPTIMAL.
void vk_capture_guides(VkCommandBuffer cmd, const VkFrame& f, const nr::asi::Wilsjo2VkFrame& wf,uint32_t feature) {
    VkPresentPath& P = g_vk_present;
    size_t k;
    {
        std::lock_guard<std::mutex> lock(g_swap_lock);
        k = oldest_free_guide(P, [](uint64_t serial) {
            return std::any_of(g_swaps.begin(), g_swaps.end(), [serial](const auto& entry) {
                return entry.second.path && holds_guide(*entry.second.path, serial);
            });
        });
    }
    if (k == P.sets.size()) {
        g_vk_guides.resize(k + 1);
        P.sets.emplace_back();
    }
    auto& g = P.sets[k];
    const NVSDK_NGX_Resource_VK* src[2] = {f.depth, f.motion};
    const VkImageLayout layout[2] = {f.depth_layout, f.motion_layout};
    for (int i = 0; i < 2; ++i) {
        if (!src[i]) continue;
        const auto& v = src[i]->Resource.ImageViewInfo;
        if (!ensure_image(g_vk_guides[k][i], VkFormat(v.Format), v.Width, v.Height, true)) { g.serial = 0; return; }
    }
    for (int i = 0; i < 2; ++i) {
        if (!src[i]) continue;
        const auto& v = src[i]->Resource.ImageViewInfo;
        OwnImage& im = g_vk_guides[k][i];
        const VkFormat fmt = VkFormat(v.Format);
        const VkImageAspectFlags aspect = depth_format(fmt)
            ? VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT) |
                  (fmt == VK_FORMAT_D16_UNORM_S8_UINT || fmt == VK_FORMAT_D24_UNORM_S8_UINT || fmt == VK_FORMAT_D32_SFLOAT_S8_UINT
                       ? VK_IMAGE_ASPECT_STENCIL_BIT : 0)
            : VK_IMAGE_ASPECT_COLOR_BIT;
        const auto barrier = [&](VkImage img, VkImageLayout from, VkImageLayout to) {
            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.srcAccessMask = b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            b.oldLayout = from; b.newLayout = to;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = img;
            b.subresourceRange = {aspect, 0, 1, 0, 1};
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
                                 0, nullptr, 1, &b);
        };
        const VkImage game = reinterpret_cast<VkImage>(v.Image);
        barrier(game, layout[i], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        barrier(im.image, im.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageCopy c{};
        const VkImageAspectFlags copy_aspect = depth_format(fmt) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        c.srcSubresource = c.dstSubresource = {copy_aspect, 0, 0, 1};
        c.extent = {v.Width, v.Height, 1};
        vkCmdCopyImage(cmd, game, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, im.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
        barrier(game, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, layout[i]);
        barrier(im.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        im.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    vk_guide_stamp(P, g, f,feature);
    const auto ref = [](const OwnImage& im) {
        nr::dlssnr::VkImageRef r;
        r.image = uint64_t(reinterpret_cast<uintptr_t>(im.image));
        r.format = uint32_t(im.format); r.width = im.width; r.height = im.height;
        r.layout = uint32_t(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        r.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        return r;
    };
    g.depth = f.depth ? ref(g_vk_guides[k][0]) : nr::dlssnr::VkImageRef{};
    g.motion = ref(g_vk_guides[k][1]);
    g.w2 = wf;
    for (int i = 0; i < 2; ++i) {
        if (!src[i]) continue;
        nr::asi::Wilsjo2VkImage& wi = i ? g.w2.motion : g.w2.depth;
        const OwnImage& im = g_vk_guides[k][i];
        wi.image = im.image; wi.format = im.format; wi.width = im.width; wi.height = im.height;
        wi.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    g.w2.exposure = nr::asi::Wilsjo2VkImage{};
}

// ---- the front hook: in front of OptiScaler's vkQueuePresentKHR detour -------------------------------------------
std::atomic<int> g_front{0};   // 0 not decided, 1 in front of OptiScaler's detour, 2 none: the lowest hook serves
}  // namespace
extern "C" {
void* nr_vk_front_original = nullptr;   // OptiScaler's detour, past ours (MinHook's trampoline)
void* nr_vk_front_present(VkQueue queue, const VkPresentInfoKHR* info, void* caller);
void nr_vk_front_thunk();
}
#if defined(__x86_64__)
// rcx queue, rdx info; the caller's return address at [rsp]. Calls nr_vk_front_present(queue, info, caller) and jumps
// to OptiScaler's detour with rdx = what it returned and the stack as the caller left it.
asm(R"(
    .text
    .globl nr_vk_front_thunk
    .def nr_vk_front_thunk; .scl 2; .type 32; .endef
    .seh_proc nr_vk_front_thunk
nr_vk_front_thunk:
    push %rcx
    .seh_pushreg %rcx
    push %rdx
    .seh_pushreg %rdx
    sub $0x28, %rsp
    .seh_stackalloc 0x28
    .seh_endprologue
    mov 0x38(%rsp), %r8
    call nr_vk_front_present
    add $0x28, %rsp
    pop %rdx
    pop %rcx
    test %rax, %rax
    js 1f
    mov %rax, %rdx
    jmp *nr_vk_front_original(%rip)
1:
    ret
    .seh_endproc
)");
#endif
namespace {

// The function `fn` jumps to (jmp rel8 / rel32 / [rip+disp32]), followed up to 6 times, stopping in a module's code
// that is no jump.
void* jump_target(void* fn) {
    auto* p = static_cast<uint8_t*>(fn);
    for (int i = 0; i < 6 && p; ++i) {
        if (p[0] == 0xE9) p = p + 5 + *reinterpret_cast<int32_t*>(p + 1);
        else if (p[0] == 0xEB) p = p + 2 + int8_t(p[1]);
        else if (p[0] == 0xFF && p[1] == 0x25) p = *reinterpret_cast<uint8_t**>(p + 6 + *reinterpret_cast<int32_t*>(p + 2));
        else break;
    }
    return p;
}

void decide_front(VkQueue queue) {
    static std::once_flag once;
    std::call_once(once, [queue] {
        (void)queue;
        g_front = 2;
#if defined(__x86_64__)
        HMODULE wv = GetModuleHandleW(L"vulkan-1.dll");
        void* fns[2] = {wv ? reinterpret_cast<void*>(GetProcAddress(wv, "vkQueuePresentKHR")) : nullptr, nullptr};
        {
            VkDevice d = VK_NULL_HANDLE;
            { std::lock_guard<std::mutex> guard(g_swap_lock); if (const auto it = g_swaps.find(g_swap_latest); it != g_swaps.end()) d = it->second.device; }
            const auto gdpa = wv ? reinterpret_cast<PFN_vkGetDeviceProcAddr>(reinterpret_cast<void*>(GetProcAddress(wv, "vkGetDeviceProcAddr"))) : nullptr;
            if (d && gdpa) fns[1] = reinterpret_cast<void*>(gdpa(d, "vkQueuePresentKHR"));
        }
        for (void* fn : fns) {
            if (!fn) continue;
            void* target = jump_target(fn);
            HMODULE owner = nullptr;
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               static_cast<LPCWSTR>(target), &owner);
            if (owner != g_opti || !g_opti) continue;
            if (MH_CreateHook(target, reinterpret_cast<void*>(&nr_vk_front_thunk), &nr_vk_front_original) == MH_OK &&
                MH_EnableHook(target) == MH_OK) {
                g_front = 1;
                log("[nr] Present layers (Vulkan games): in front of OptiScaler's vkQueuePresentKHR (%p)", target);
            } else {
                log("[nr] Present layers (Vulkan games): OptiScaler's vkQueuePresentKHR (%p) could not be hooked; the "
                    "layers run under it (after its frame generation)", target);
            }
            return;
        }
        log("[nr] Present layers (Vulkan games): no OptiScaler detour on vkQueuePresentKHR; the layers run at "
            "the Vulkan loader's");
#endif
    });
}

// The menu also draws while no Present NR layer runs (including all layers off).
const VkPresentInfoKHR* vk_present_menu(VkQueue queue, const VkPresentInfoKHR* info) {
    if (!info || info->swapchainCount != 1) return nullptr;
    const VkSwapchainKHR sc = info->pSwapchains[0];
    SwapRec rec;
    SeenDevice dev;
    uint32_t family = ~0u;
    {
        std::lock_guard<std::mutex> guard(g_lock);
        {
            std::lock_guard<std::mutex> sg(g_swap_lock);
            auto it=g_swaps.find(sc);
            if(it==g_swaps.end())return nullptr;
            rec=it->second;
        }
        if (!(rec.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) || !vk_route_ready(rec.device)) return nullptr;
        dev=g_vk.dev;
        if(dev.device!=rec.device || dev.translator)return nullptr;
        for(size_t i=0;i<dev.families.size() && family==~0u;++i)
            for(uint32_t j=0;j<(i<dev.counts.size()?dev.counts[i]:1u);++j) {
                VkQueue q{};vkGetDeviceQueue(dev.device,dev.families[i],j,&q);
                if(q==queue){family=dev.families[i];break;}
            }
        if(family==~0u)return nullptr;
        uint32_t count=0;
        vkGetPhysicalDeviceQueueFamilyProperties(dev.physical,&count,nullptr);
        std::vector<VkQueueFamilyProperties> properties(count);
        vkGetPhysicalDeviceQueueFamilyProperties(dev.physical,&count,properties.data());
        if(family>=count || !(properties[family].queueFlags&VK_QUEUE_GRAPHICS_BIT))return nullptr;
        if(rec.images.empty()) {
            static const auto get=reinterpret_cast<PFN_vkGetSwapchainImagesKHR>(reinterpret_cast<void*>(
                GetProcAddress(GetModuleHandleW(L"vulkan-1.dll"),"vkGetSwapchainImagesKHR")));
            count=0;if(!get || get(rec.device,sc,&count,nullptr)!=VK_SUCCESS || !count)return nullptr;
            rec.images.resize(count);
            if(get(rec.device,sc,&count,rec.images.data())!=VK_SUCCESS)return nullptr;
            std::lock_guard<std::mutex> sg(g_swap_lock);g_swaps[sc].images=rec.images;
        }
    }
    const nr::asi::hudcap::Own own;
    if (rec.hwnd && IsWindow(rec.hwnd)) nr::pe::control::menu_window(rec.hwnd);
    return nr::pe::menu::vulkan_present(dev.instance,dev.physical,dev.device,queue,family,sc,rec.format,rec.space,
                                       rec.extent,rec.images,info);
}

thread_local int t_present_inside = 0;
// A present that came through OptiScaler's detour (served in front of it) reaches here from OptiScaler's module and is
// left alone; one that did not (no detour of OptiScaler's, or the game calling an address it did not detour) is served
// here.
const VkPresentInfoKHR* vk_present_bottom(VkQueue q, const VkPresentInfoKHR* p, void* caller) {
    if (!p || t_present_inside) return nullptr;
    if (g_front.load() == 0) decide_front(q);
    if (!game_caller(caller)) return nullptr;
    struct Inside { Inside() { ++t_present_inside; } ~Inside() { --t_present_inside; } } inside;
    const VkPresentInfoKHR* layers = (g_vk_present.wanted.load() || vk_present_due(g_vk_present)) ? vk_present_layers(q, p) : nullptr;
    if (t_present_failure < 0) return nullptr;
    const VkPresentInfoKHR* menu = vk_present_menu(q, layers ? layers : p);
    return menu ? menu : layers;
}
}  // namespace
void* nr_vk_front_present(VkQueue queue, const VkPresentInfoKHR* info, void* caller) {
    t_present_failure = VK_SUCCESS;
    if (!info || t_present_inside || !game_caller(caller)) return const_cast<VkPresentInfoKHR*>(info);
    nr::pe::watchdog::beat();
    struct Inside { Inside() { ++t_present_inside; } ~Inside() { --t_present_inside; } } inside;
    const VkPresentInfoKHR* mine = (g_vk_present.wanted.load() || vk_present_due(g_vk_present)) ? vk_present_layers(queue, info) : nullptr;
    if (t_present_failure < 0) return reinterpret_cast<void*>(intptr_t(t_present_failure));
    if (const VkPresentInfoKHR* menu = vk_present_menu(queue, mine ? mine : info)) mine = menu;
    t_front_game = true;   // (hk_queue_present: the frame ends there, past OptiScaler's detour)
    return const_cast<VkPresentInfoKHR*>(mine ? mine : info);
}
namespace {

thread_local int t_vk_inside = 0;

NVSDK_NGX_Result NR_NGX_MSABI hk_vk_evaluate(VkCommandBuffer cmd, const NVSDK_NGX_Handle* h, NVSDK_NGX_Parameter* p,
                                             void* callback) {
    if (t_vk_inside || !cmd || !h || !p) return real_vk_evaluate(cmd, h, p, callback);
    struct Inside { Inside() { ++t_vk_inside; } ~Inside() { --t_vk_inside; } } inside;
    nr::gpu::Scope recording(nr::gpu::recording(cmd));
    nr::pe::watchdog::Phase phase("OptiScaler's Vulkan evaluate (NR)");
    std::unique_lock<std::mutex> guard(g_lock);
    tick_vk_retired();
    nr::asi::wilsjo2_vk_tick();
    VkTracked& t = g_vk_features[h->Id];
    if (t.feature < 0) {
        HMODULE caller = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(__builtin_return_address(0)), &caller);
        t.feature = caller == g_opti ? kFeatureSuperSampling : unseen_feature([p](const char* n) {
            void* v = nullptr;
            return p->Get(n, &v) == NVSDK_NGX_Result_Success && v;
        });
        log("[nr] OptiScaler Vulkan feature %u first seen at an evaluate from %s: taken as %s", h->Id,
            caller == g_opti ? "OptiScaler's own input" : "the game (its create not seen; by what the call carries)",
            feature_name(t.feature));
    }
    if (t.feature != kFeatureSuperSampling && t.feature != kFeatureRayReconstruction) {
        guard.unlock();
        return real_vk_evaluate(cmd, h, p, callback);
    }
    VkFrame f;
    const bool inputs_ready = read_vk_frame(p, t, f);
    if (!inputs_ready) {
        cut_reuse_guides(g_vk_present.sets,h->Id);
        if (!t.said) {
            t.said = true;
            log("[nr] OptiScaler Vulkan feature %u: no colour, output, depth or motion vector image in its evaluate; NR "
                "does not run", h->Id);
        }
        guard.unlock();
        return real_vk_evaluate(cmd, h, p, callback);
    }
    if (!vk_route_ready(t.device ? t.device : g_vk_created_on)) {
        guard.unlock();
        return real_vk_evaluate(cmd, h, p, callback);
    }
    if (t.device && t.device != g_vk.dev.device) {   // a feature on another device than the session's: not served
        if (!t.said) {
            t.said = true;
            log("[nr] OptiScaler Vulkan feature %u is on device %p, NR's session on %p; NR does not run on it", h->Id,
                static_cast<void*>(t.device), static_cast<void*>(g_vk.dev.device));
        }
        guard.unlock();
        return real_vk_evaluate(cmd, h, p, callback);
    }
    const bool nr_on = nr::dlssnr::frame_keys();
    nr::pe::control::LayerEvaluation layer_frame;
    VkPlan plan;
    plan_layers_vk(t, f, nr_on, "Vulkan games", plan, g_vk_present);
    g_vk_present.wanted = plan.present;
    g_present.evaluate_ms = GetTickCount64();
    std::vector<const Layer*>& before = plan.before;
    std::vector<const Layer*>& after = plan.after;
    bool before_renodx = plan.before_renodx;
    const uint32_t w2_aw = plan.w2_aw, w2_ah = plan.w2_ah;
    if ((!before.empty() || !after.empty() || plan.present) && !vk_plain_guides(cmd, t, f)) {
        guard.unlock();
        return real_vk_evaluate(cmd, h, p, callback);
    }
    const nr::asi::Wilsjo2VkFrame wf = wilsjo2_vk_frame(p, f);
    const uint32_t evaluated_feature = h->Id;
    const uint64_t previous_guide = g_vk_present.serial;
    if (plan.present) {
        vk_capture_guides(cmd, f, wf,h->Id);
        if (g_front.load() == 0) decide_front(VK_NULL_HANDLE);   // the game may present through an address of its own
    }
    ++g_fg_frames;
    const uint64_t captured_guide = g_vk_present.serial;
    NVSDK_NGX_Result r;
    if (!before.empty()) {
        // The colour's region copied into our own image, the layers on it in order, handed to the upscaler in the
        // colour's place (SHADER_READ_ONLY_OPTIMAL, base 0); the game's colour is never written. The region: the
        // render region from the colour's base (RenoDX's), or for wilsjo2 layers alone their active extent at origin 0.
        const uint32_t rx = before_renodx ? f.color_x : 0u, ry = before_renodx ? f.color_y : 0u;
        const uint32_t rw = before_renodx ? f.render_w : w2_aw, rh = before_renodx ? f.render_h : w2_ah;
        // the colour as its view gives it (a transfer copy where the image allows one, else our copy program: 0.0.7's)
        // (a dynamic resolution) at the region's size until that size moves, then at the colour's extent (as the D3D12 route)
        const auto& cvi = f.color->Resource.ImageViewInfo;
        if (t.copy_w && (t.copy_w != rw || t.copy_h != rh) && !t.copy_drs) {
            t.copy_drs = true;
            log("[nr] Vulkan route: the render size moves (a dynamic resolution): the colour's copy before the upscaler made for "
                "sizes up to %ux%u", std::max(rw, uint32_t(cvi.Width)), std::max(rh, uint32_t(cvi.Height)));
        }
        t.copy_w = rw; t.copy_h = rh;
        const uint32_t copy_aw = t.copy_drs ? std::max(rw, uint32_t(cvi.Width)) : rw;
        const uint32_t copy_ah = t.copy_drs ? std::max(rh, uint32_t(cvi.Height)) : rh;
        if (!copy_in(cmd, f.color, f.color_layout, f.color_usage, rx, ry, rw, rh, t.copy, VK_IMAGE_LAYOUT_GENERAL, false, false,
                     copy_aw, copy_ah)) {
            // the layers before the upscaler cannot run this frame (said by copy_in's caller once): the upscaler and the
            // layers after it still do (0.0.7 ran its after-SR NR on its own)
            const auto& ci = f.color->Resource.ImageViewInfo;
            skip_before_layers(before, nr_on,
                               rect_fits(rx, ry, rw, rh, ci.Width, ci.Height)
                                   ? "the colour could not be copied (see the log)"
                                   : "the game's colour region lies outside its texture");
            static bool said = false;
            if (!said) { said = true; log("[nr] Vulkan route: the colour could not be read for the layers before the upscaler; they skip such frames, the layers after it run"); }
            guard.unlock();
            r = real_vk_evaluate(cmd, h, p, callback);
        } else {
        run_before_vk(cmd, t, before, f, wf, nr_on, own_ref(t.copy), rw, rh, plan.chain->inspect,
                      after.empty() && !plan.present_takes);
        vk_barrier(cmd, t.copy.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        t.copy.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        void* copy = &t.copy.ngx;
        guard.unlock();
        p->Set(f.color_key, copy);
        const bool moved = rx || ry;
        if (moved) { p->Set("DLSS.Input.Color.Subrect.Base.X", 0u); p->Set("DLSS.Input.Color.Subrect.Base.Y", 0u); }
        r = real_vk_evaluate(cmd, h, p, callback);
        p->Set(f.color_key, static_cast<void*>(const_cast<NVSDK_NGX_Resource_VK*>(f.color)));
        if (moved) { p->Set("DLSS.Input.Color.Subrect.Base.X", f.color_x); p->Set("DLSS.Input.Color.Subrect.Base.Y", f.color_y); }
        }
    } else {
        guard.unlock();
        r = real_vk_evaluate(cmd, h, p, callback);
    }
    if (plan.present && (captured_guide != previous_guide || r != NVSDK_NGX_Result_Success)) {
        guard.lock();
        finish_guides(g_vk_present, evaluated_feature, captured_guide, r == NVSDK_NGX_Result_Success);
    }
    if (r != NVSDK_NGX_Result_Success) return r;
    if (after.empty()) return r;
    // After the upscaler: the layers on its output (GENERAL), in place, on the same command buffer.
    if (!guard.owns_lock()) guard.lock();
    const auto it = g_vk_features.find(evaluated_feature);
    if (it == g_vk_features.end()) return r;
    VkTracked& t2 = it->second;
    run_after_vk(cmd, t2, after, f, wf, nr_on, plan.chain->inspect, !plan.present_takes);
    return r;
}

// ---- D3D11 games ---------------------------------------------------------------------------------------------------
// OptiScaler's D3D11 inputs (the game's DLSS, FSR 2 / XeSS on D3D11) reach the exported NVSDK_NGX_D3D11_EvaluateFeature;
// detoured the same way. D3D11 has no command list to record into: under DXVK a D3D11 game is a Vulkan game whose
// command buffer is ours - recorded with the Vulkan route's layers above (the model's Vulkan session on DXVK's device),
// submitted on DXVK's queue after its pending work (FlushRenderingCommands, then under LockSubmissionQueue: DXVK's
// documented interop, the ReShade route's D3D11 path). The images are DXVK's, in the layouts DXVK keeps them in; the
// upscaler's output is moved to GENERAL for our work and back. Before the upscaler: the colour's region copied by the
// game's context into a texture of ours, the layers on it, that texture handed to the upscaler in the colour's place.
// The 0.0.7 route ran NR for D3D11 games inside the forked OptiScaler's D3D11-on-D3D12 features; here every D3D11
// upscaler of OptiScaler's is served. Present layers: at the game's DXGI Present (d11_present_layers below), never here.
using PFN_D11Create = NVSDK_NGX_Result(NR_NGX_MSABI*)(ID3D11DeviceContext*, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*,
                                                     NVSDK_NGX_Handle**);
using PFN_D11Evaluate = NVSDK_NGX_Result(NR_NGX_MSABI*)(ID3D11DeviceContext*, const NVSDK_NGX_Handle*, NVSDK_NGX_Parameter*,
                                                       void*);
PFN_D11Create real_d11_create = nullptr;
PFN_D11Evaluate real_d11_evaluate = nullptr;
PFN_Release real_d11_release = nullptr;

struct D11Route {
    bool tried = false, ready = false;
    ID3D11Device* device = nullptr;            // the game's (a reference held)
    IDXGIVkInteropDevice* interop = nullptr;   // DXVK's (a reference held)
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = 0;
    VkCommandPool pool = VK_NULL_HANDLE;
    static constexpr int kRing = 4;
    VkCommandBuffer cmd[kRing] = {};
    VkFence fence[kRing] = {};
    // the D3D11 objects a slot's command buffer reads or writes, a reference each until its fence is waited for: DXVK
    // keeps them for its own work only, and a game may let a guide go right after the evaluate
    std::vector<IUnknown*> held[kRing];
    // an unsplit frame reuse network run's further parts (nr::pe::PresentPieces, d11_pieces): command buffers of the slot's
    // own (made when first wanted), and those the recording begun last handed out - submitted after cmd[slot], each alone
    std::vector<VkCommandBuffer> pieces[kRing];
    std::vector<VkFence> marks[kRing];   // the staged submission's (nr::pe::vk_submit_parts_staged), made when first wanted
    std::vector<VkCommandBuffer> parts;
    int slot = 0;
    bool said_wait = false;
    VkResult last_error = VK_SUCCESS;   // our last command buffer's failure (d11_route_failed)
    bool recording = false;             // d11_begin gave a command buffer that d11_submit has not taken yet
    int failures = 0;                   // in a row
    ULONGLONG retry_ms = 0;             // stopped on its failures: started again from then (0: not)
    const void* tried_on = nullptr;     // the device the route was last started on (compared only, no reference)
    // The native D3D11 runtime (or NR_BRIDGE=1): the model's Vulkan session on the bridge's device (nr_pe_bridge.hpp),
    // each recording a job of it run between the immediate context's work, the textures through their twins.
    nr::pe::bridge::Device* bdev = nullptr;
    VkCommandBuffer job_cmd = VK_NULL_HANDLE;   // the bridge's recording d11_begin gave
} g_d11;   // g_lock

// A texture the recording d11_begin gave reads (or writes: `write`). Through DXVK a reference until its fence is waited
// for; on the bridge the texture's twin taken into the recording (copied in right before it runs, back after it when
// written).
void d11_hold(IUnknown* r, bool write = false) {
    if (!r) return;
    if (g_d11.bdev) {
        nr::dlssnr::with_vk_session([&](nr::pe::Session& s) { s.bridge11_image(r, write); });
        return;
    }
    r->AddRef();
    g_d11.held[g_d11.slot].push_back(r);
}
// nr::pe::PresentPieces for a recording of ours (d11_begin's): its parts in the slot's further command buffers, submitted by
// d11_submit after the first, each alone (where the recording goes on: nr::pe::present_tail); on the bridge, the job's
nr::pe::PresentPieces d11_pieces() {
    nr::pe::PresentPieces p;
    if (g_d11.bdev)   // the bridge: further command buffers of the session's job, submitted with it (bridge11_submit)
        p.next_vk = [] {
            VkCommandBuffer c = VK_NULL_HANDLE;
            nr::dlssnr::with_vk_session([&](nr::pe::Session& s) { c = s.bridge11_piece(); });
            return c;
        };
    else
        p.next_vk = [] { return nr::pe::vk_piece_begin(g_vk.dev.device, g_d11.pool, g_d11.pieces[g_d11.slot], g_d11.parts, "D3D11 route"); };
    p.staged = pace::parts_possible();   // (d11_submit: a present held on DXVK's queue goes in between the parts)
    return p;
}

// Our textures (the colour's copy), released as the D3D12 ones: 64 more D3D11 evaluates AND 2 s.
struct RetiredTexture { uint64_t at; ULONGLONG ms; ID3D11Texture2D* t; };
std::vector<RetiredTexture> g_d11_retired;
uint64_t g_d11_clock = 0;
void retire_texture(ID3D11Texture2D*& t) {
    if (t) g_d11_retired.push_back({g_d11_clock + 64, GetTickCount64() + 2000, t});
    t = nullptr;
}
void tick_d11_retired() {
    ++g_d11_clock;
    const ULONGLONG now = GetTickCount64();
    for (size_t i = g_d11_retired.size(); i-- > 0;)
        if (g_d11_retired[i].at <= g_d11_clock && g_d11_retired[i].ms <= now) {
            g_d11_retired[i].t->Release();
            g_d11_retired.erase(g_d11_retired.begin() + long(i));
        }
}

struct D11Tracked {
    VkTracked vk;                         // the layers' states (the Vulkan route's)
    ID3D11Texture2D* copy = nullptr;      // the colour's region, before the upscaler
    // (a dynamic resolution) the region size last used and whether it has moved: then the copy (and the mirror) at the colour's size
    uint32_t copy_w = 0, copy_h = 0;
    bool copy_drs = false;
    ID3D11Texture2D* mirror = nullptr;    // _SRGB twin back for the upscaler when colour is _SRGB
};
std::unordered_map<uint32_t, D11Tracked> g_d11_features;   // g_lock

void d11_forget(D11Tracked& t) {
    vk_forget(t.vk);
    retire_texture(t.copy);
    retire_texture(t.mirror);
}

bool d11_route_release(const char* why);
// The native D3D11 runtime: the bridge's device for the model's Vulkan session (nr_pe_bridge.hpp), on the adapter the
// game renders with.
bool d11_bridge_ready(ID3D11Device* device) {
    LUID luid{};
    {
        IDXGIDevice* dxgi = nullptr;
        IDXGIAdapter* adapter = nullptr;
        DXGI_ADAPTER_DESC ad{};
        if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) && dxgi && SUCCEEDED(dxgi->GetAdapter(&adapter)) &&
            adapter && SUCCEEDED(adapter->GetDesc(&ad)))
            luid = ad.AdapterLuid;
        if (adapter) adapter->Release();
        if (dxgi) dxgi->Release();
    }
    std::string why;
    nr::pe::bridge::Device* bdev = nr::pe::bridge::Device::get(luid, &why);
    if (!bdev) {
        nr::pe::control::route_state(("D3D11 bridge unavailable: " + why).c_str());
        log("[nr] D3D11 route: no Vulkan device of our own on the game's adapter (%s); NR does not run on D3D11",
            why.c_str());
        return false;
    }
    const nr::pe::DeviceHandles hd = bdev->handles();
    g_d11.queue = bdev->queue();
    g_d11.family = bdev->family();
    g_vk.tried = g_vk.ready = true;
    g_vk_is_dxvk = true;   // the session serves the D3D11 route
    g_vk.dev.instance = hd.instance; g_vk.dev.physical = hd.physical; g_vk.dev.device = hd.device;
    g_vk.dev.families = {g_d11.family};
    vkGetPhysicalDeviceMemoryProperties(hd.physical, &g_vk.memory);
    nr::pe::vkdevice::note_device(hd.instance, hd.physical, hd.device, g_vk.dev.families);
    nr::asi::wilsjo2_vk_device(hd.device, hd.physical);
    const int rc = test_fault("d11_init") ? int(NVSDK_NGX_Result_Fail) : nr::dlssnr::vk_init(hd.instance, hd.physical, hd.device);
    g_route_queue.store(g_d11.queue);
    g_route_family.store(g_d11.family);
    g_route_device.store(hd.device);
    if (rc != int(NVSDK_NGX_Result_Success)) {
        char msg[96];
        std::snprintf(msg, sizeof msg, "D3D11 route init failed (0x%08X)", unsigned(rc));
        nr::pe::control::route_state(msg);
        log("[nr] D3D11 route: the model's Vulkan session could not be made on our device (0x%08X); NR does not run - "
            "tried again in 5 s", unsigned(rc));
        g_d11.retry_ms = GetTickCount64() + 5000;
        return false;
    }
    // Our queue is ours: the only other submitter is the build thread's weight upload.
    nr::dlssnr::vk_queue_lock([bdev] { bdev->lock(); }, [bdev] { bdev->unlock(); });
    device->AddRef();
    g_d11.device = device;
    g_d11.bdev = bdev;
    g_d11.ready = true;
    nr::pe::control::route_state("");
    log("[nr] D3D11 route: NR runs in OptiScaler's D3D11 evaluate, on a Vulkan device of its own beside the game's "
        "D3D11 (queue family %u)", g_d11.family);
    return true;
}
// The first D3D11 evaluate: DXVK's Vulkan device and queue under the game's D3D11 device, the model's Vulkan session on
// them, our command buffers. Made again when the game evaluates on another D3D11 device for 30 evaluates in a row (it
// made a new one: after a device loss, or a first device that was only a probe), and 5 s after the route stopped on
// its failures (d11_route_failed); a device that is not DXVK's is not asked again.
bool d11_route_ready(ID3D11Device* device) {
    static int other = 0;   // evaluates in a row on a device other than the route's
    if (g_d11.tried) {
        if (g_d11.ready && device == g_d11.device) { other = 0; return true; }
        const bool moved = device != (g_d11.device ? static_cast<const void*>(g_d11.device) : g_d11.tried_on);
        if (moved) {
            if (g_d11.ready && ++other < 30) return false;
        } else if (g_d11.ready || !g_d11.retry_ms || GetTickCount64() < g_d11.retry_ms) {
            return false;
        }
        other = 0;
        if (!d11_route_release(moved ? "the game evaluates on another D3D11 device; NR starts on it"
                                     : "starting again after its command buffers failed"))
            return false;
    }
    g_d11.tried = true;
    g_d11.tried_on = device;
    if (g_vk.tried) {
        nr::pe::control::route_state("D3D11 route unavailable: Vulkan session already active");
        log("[nr] D3D11 route: the model's Vulkan session already serves a Vulkan device; NR does not run on D3D11 here");
        return false;
    }
    static const bool forced = [] {
        char v[4] = {};
        const DWORD n = GetEnvironmentVariableA("NR_BRIDGE", v, sizeof v);
        return n > 0 && n < sizeof v && v[0] == '1';
    }();
    if (forced) return d11_bridge_ready(device);
    IDXGIVkInteropDevice* interop = nullptr;
    const nr::pe::DeviceHandles hd = nr::pe::d3d11_handles(device, &interop);
    if (!hd.valid() || !interop) {
        if (interop) interop->Release();
        return d11_bridge_ready(device);
    }
    interop->GetSubmissionQueue(&g_d11.queue, &g_d11.family);
    if (!g_d11.queue) {
        interop->Release();
        nr::pe::control::route_state("D3D11 route unavailable: DXVK gave no submission queue");
        log("[nr] D3D11 route: DXVK gave no submission queue; NR does not run on D3D11 (tried again in 5 s)");
        g_d11.retry_ms = GetTickCount64() + 5000;
        return false;
    }
    g_vk.tried = g_vk.ready = true;
    g_vk_is_dxvk = true;
    g_vk.dev.instance = hd.instance; g_vk.dev.physical = hd.physical; g_vk.dev.device = hd.device;
    g_vk.dev.families = {g_d11.family};
    vkGetPhysicalDeviceMemoryProperties(hd.physical, &g_vk.memory);
    nr::pe::vkdevice::enable_queue_locks();   // before the hooks, as on the Vulkan route
    hook_queue_calls(hd.device);   // DXVK's submissions take its own lock too, which our submits take (d11_submit)
    nr::pe::vkdevice::note_device(hd.instance, hd.physical, hd.device, g_vk.dev.families);
    nr::asi::wilsjo2_vk_device(hd.device, hd.physical);
    const int rc = test_fault("d11_init") ? int(NVSDK_NGX_Result_Fail) : nr::dlssnr::vk_init(hd.instance, hd.physical, hd.device);
    g_route_queue.store(g_d11.queue);
    g_route_family.store(g_d11.family);
    g_route_device.store(hd.device);
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = g_d11.family;
    const char* fail_step = nullptr;
    VkResult vk_rc = VK_SUCCESS;
    VkCommandPool pool{};
    bool made = rc == int(NVSDK_NGX_Result_Success);
    if (made) {
        vk_rc = test_fault("d11_pool") ? VK_ERROR_OUT_OF_HOST_MEMORY
                                       : vkCreateCommandPool(hd.device, &pci, nullptr, &pool);
        if (vk_rc != VK_SUCCESS) { made = false; fail_step = "vkCreateCommandPool"; }
    }
    if (made) {
        g_d11.pool = pool;
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = g_d11.pool; ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ai.commandBufferCount = D11Route::kRing;
        vk_rc = vkAllocateCommandBuffers(hd.device, &ai, g_d11.cmd);
        if (vk_rc != VK_SUCCESS) { made = false; fail_step = "vkAllocateCommandBuffers"; }
        for (int i = 0; made && i < D11Route::kRing; ++i) {
            VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
            VkFence fence{};
            vk_rc = vkCreateFence(hd.device, &fi, nullptr, &fence);
            if (vk_rc == VK_SUCCESS) g_d11.fence[i] = fence;
            else { made = false; fail_step = "vkCreateFence"; }
        }
    }
    if (!made) {
        char msg[96];
        if (fail_step) {
            std::snprintf(msg, sizeof msg, "D3D11 route DXVK %s failed (%d)", fail_step, int(vk_rc));
            log("[nr] D3D11 route: %s failed on DXVK's device (%d); NR does not run - tried again in 5 s",
                fail_step, int(vk_rc));
        } else {
            std::snprintf(msg, sizeof msg, "D3D11 route init failed on DXVK (0x%08X)", unsigned(rc));
            log("[nr] D3D11 route: the model's Vulkan session or our command buffers could not be made on DXVK's device "
                "(0x%08X); NR does not run - tried again in 5 s", unsigned(rc));
        }
        nr::pe::control::route_state(msg);
        g_d11.retry_ms = GetTickCount64() + 5000;   // what was made goes with d11_route_release before the next try
        interop->Release();
        return false;
    }
    device->AddRef();
    g_d11.device = device;
    g_d11.interop = interop;
    // the builds' uploads under DXVK's own submission-queue lock, as the ReShade route's D3D11 path takes it (DXVK's
    // submissions: its lock, then the per-queue one inside our detour of vkQueueSubmit - the same order)
    nr::dlssnr::vk_queue_lock([interop] { interop->LockSubmissionQueue(); }, [interop] { interop->ReleaseSubmissionQueue(); });
    g_d11.ready = true;
    nr::pe::control::route_state("");
    log("[nr] D3D11 route: NR runs in OptiScaler's D3D11 evaluate (DXVK device %p, queue family %u)",
        static_cast<void*>(hd.device), g_d11.family);
    return true;
}

void d11_route_failed(bool at_once = false);

// One of our command buffers, recording (its last use finished: the ring is 4 deep and each is waited for, at most 2 s).
VkCommandBuffer d11_begin() {
    if (g_d11.recording) discard_session_timing();   // the last one was begun and never submitted
    g_d11.recording = false;
    g_d11.parts.clear();
    if (g_d11.bdev) {
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        nr::dlssnr::with_vk_session([&](nr::pe::Session& s) { cmd = s.bridge11_begin(g_d11.device); });
        if (!cmd) return VK_NULL_HANDLE;   // (not now: the frame goes on without NR's work)
        nr::gpu::reset(cmd);
        g_d11.job_cmd = cmd;
        g_d11.recording = true;
        return cmd;
    }
    const int s = g_d11.slot;
    if (!g_d11.fence[s]) {   // a failed submit's fence that could not be made again (d11_submit): made here; else this
        // frame goes on without NR's work and the next tries again (a failure like a failed submit: 30 in a row stop NR
        // on D3D11 until it starts again in 5 s - a stress test: stopping at the first one rebuilt the network each time)
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        const VkResult e = test_fault("d11_fence") ? VK_ERROR_OUT_OF_DEVICE_MEMORY : vkCreateFence(g_vk.dev.device, &fi, nullptr, &g_d11.fence[s]);
        if (e != VK_SUCCESS) {
            g_d11.fence[s] = VK_NULL_HANDLE;
            static bool said = false;
            if (!said) { said = true; log("[nr] D3D11 route: our fence could not be made (%d); that frame goes on without NR's work", int(e)); }
            g_d11.last_error = e;
            d11_route_failed();
            return VK_NULL_HANDLE;
        }
    }
    const VkResult w = test_fault("d11_wait") ? VK_ERROR_DEVICE_LOST : test_fault("d11_timeout") ? VK_TIMEOUT
                       : vkWaitForFences(g_vk.dev.device, 1, &g_d11.fence[s], VK_TRUE, 2000000000ull);
    if (w == VK_TIMEOUT) {
        if (!g_d11.said_wait) {
            g_d11.said_wait = true;
            log("[nr] D3D11 route: our previous command buffer did not finish in 2 s; NR skips frames until it does");
        }
        return VK_NULL_HANDLE;
    }
    if (w != VK_SUCCESS) {   // device lost, out of memory: NR on D3D11 stops (again in 5 s, or on the game's new device)
        log("[nr] D3D11 route: waiting for our previous command buffer returned %d", int(w));
        g_d11.last_error = w;
        d11_route_failed(true);
        return VK_NULL_HANDLE;
    }
    for (IUnknown* r : g_d11.held[s]) r->Release();   // its last use is done
    g_d11.held[s].clear();
    // the fence is reset last: a failure before it leaves the slot signalled (never waited on for nothing)
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VkResult e = vkResetCommandBuffer(g_d11.cmd[s], 0);
    const char* step = "reset";
    if (e == VK_SUCCESS) { e = vkBeginCommandBuffer(g_d11.cmd[s], &bi); step = "begin"; }
    if (e == VK_SUCCESS) { e = vkResetFences(g_vk.dev.device, 1, &g_d11.fence[s]); step = "fence reset"; }
    if (e != VK_SUCCESS) {
        log("[nr] D3D11 route: our command buffer's %s returned %d", step, int(e));
        g_d11.last_error = e;
        d11_route_failed();
        return VK_NULL_HANDLE;
    }
    nr::gpu::reset(g_d11.cmd[s]);
    g_d11.recording = true;
    return g_d11.cmd[s];
}
// Submitted after everything the game's context has recorded so far. False when it was not (the frame then goes on
// without what was recorded: an in-place change of ours never ran).
std::string g_d11_submit_reason;   // under g_lock, the most recent actual submit failure
bool d11_submit(VkCommandBuffer cmd) {
    const int s = g_d11.slot;
    g_d11.recording = false;
    if (g_d11.bdev) {   // (a network run in parts: the job's own further command buffers, submitted with it)
        bool ran = false;
        std::function<bool()> done;
        nr::dlssnr::with_vk_session([&](nr::pe::Session& se) {
            ran = se.bridge11_submit(&done);
            g_d11_submit_reason = ran ? std::string{} : se.status();
        });
        if (const auto t = nr::gpu::find(g_d11.job_cmd)) t->submitted(done);   // (a run in parts went on in the job's last)
        g_d11.job_cmd = VK_NULL_HANDLE;
        if (!ran) discard_session_timing();
        return ran;
    }
    // (a network run in parts - d11_pieces: the recording went on in its last part; the parts go after the first, each alone)
    std::vector<VkCommandBuffer> parts;
    parts.swap(g_d11.parts);
    if (!parts.empty()) cmd = parts.back();
    {   // DXVK's later work on what we read or wrote (guide copies, its own images) waits for ours: it does not know of it
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0,
                             nullptr, 0, nullptr);
    }
    const VkCommandBuffer first = g_d11.cmd[s];
    VkResult r = vkEndCommandBuffer(first);
    if (r == VK_SUCCESS && !nr::pe::vk_end_parts(parts)) r = VK_ERROR_UNKNOWN;
    const char* step = "end";
    nr::pe::PartsGate gate;   // (staged: the network's parts with a present held - d11_pieces)
    if (r == VK_SUCCESS && !parts.empty() && g_d11.fence[s]) {
        gate = pace::parts_gate();
        if (!gate.active) nr::pe::staged_count(nr::pe::StagedOutcome::closed, pace::now_ms());
    }
    if (r == VK_SUCCESS && gate.active) {
        g_d11.interop->FlushRenderingCommands();
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1; si.pCommandBuffers = &first;
        bool went = false;
        IDXGIVkInteropDevice* const ix = g_d11.interop;
        if (!nr::pe::vk_submit_parts_staged(g_vk.dev.device, g_d11.queue, si, VkSubmitInfo{VK_STRUCTURE_TYPE_SUBMIT_INFO},
                                            parts, g_d11.fence[s], g_d11.marks[s], gate, [ix] { ix->LockSubmissionQueue(); },
                                            [ix] { ix->ReleaseSubmissionQueue(); }, r, went, "d11_submit", "D3D11 route"))
            gate.active = false;   // (its fences could not be made: as without staging, below)
        step = "submit on DXVK's queue";
    }
    if (r == VK_SUCCESS && !gate.active) {
        g_d11.interop->FlushRenderingCommands();
        g_d11.interop->LockSubmissionQueue();
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1; si.pCommandBuffers = &first;
        r = !g_d11.fence[s] ? VK_ERROR_INITIALIZATION_FAILED : test_fault("d11_submit") ? VK_ERROR_OUT_OF_DEVICE_MEMORY
            : vkQueueSubmit(g_d11.queue, 1, &si, parts.empty() ? g_d11.fence[s] : VK_NULL_HANDLE);
        if (r == VK_SUCCESS && !parts.empty())
            r = nr::pe::vk_submit_parts(g_d11.queue, VkSubmitInfo{VK_STRUCTURE_TYPE_SUBMIT_INFO}, parts, g_d11.fence[s], "D3D11 route");
        step = "submit on DXVK's queue";
        g_d11.interop->ReleaseSubmissionQueue();
    }
    if (r != VK_SUCCESS) {
        static bool said = false;
        if (!said) { said = true; log("[nr] D3D11 route: our command buffer's %s returned %d", step, int(r)); }
        // the fence stays unsignalled: re-made signalled so the slot is not waited on for ever
        vkDestroyFence(g_vk.dev.device, g_d11.fence[s], nullptr);
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        if (test_fault("d11_fence") || vkCreateFence(g_vk.dev.device, &fi, nullptr, &g_d11.fence[s]) != VK_SUCCESS)
            g_d11.fence[s] = VK_NULL_HANDLE;
    }
    g_d11.slot = (s + 1) % D11Route::kRing;
    if (r == VK_SUCCESS) g_d11.failures = 0;
    else { g_d11.last_error = r; discard_session_timing(); }
    return r == VK_SUCCESS;
}

// Our submit failed: what was recorded (histories, first layout changes of new surfaces) never ran, so nothing of
// the route can be trusted from here: NR stops on D3D11 for this run, said once.
// A failure of our command buffer: that frame goes on without NR's work; the route stops for the run only when the device
// is lost or 30 in a row failed (0.0.7's D3D11 NR, through OptiScaler's D3D12 bridge, had no such latch of its own).
void d11_route_failed(bool at_once) {
    if (!g_d11.ready) return;
    if (!at_once && g_d11.last_error != VK_ERROR_DEVICE_LOST && ++g_d11.failures < 30) {
        static bool said = false;
        if (!said) { said = true; log("[nr] D3D11 route: our command buffer failed (%d); that frame goes on without NR's work", int(g_d11.last_error)); }
        return;
    }
    g_d11.ready = false;
    g_d11.retry_ms = GetTickCount64() + 5000;
    log("[nr] D3D11 route: our command buffers keep failing (%d); NR stops on D3D11, started again in 5 s (or on the "
        "game's new device)", int(g_d11.last_error));
}

// A D3D11 resource of the call as DXVK has it: the NGX Vulkan description the layers read, and its layout.
struct D11Image {
    ID3D11Resource* res = nullptr;
    bool as_resource = true;
    NVSDK_NGX_Resource_VK ngx{};
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageUsageFlags usage = 0;
    bool ok() const { return ngx.Resource.ImageViewInfo.Image != nullptr; }
};
ID3D11Resource* d11_resource(const NVSDK_NGX_Parameter* p, const char* name, bool* as_resource) {
    ID3D11Resource* r = nullptr;
    if (p->Get(name, &r) == NVSDK_NGX_Result_Success && r) { *as_resource = true; return r; }
    void* v = nullptr;
    if (p->Get(name, &v) == NVSDK_NGX_Result_Success && v) { *as_resource = false; return static_cast<ID3D11Resource*>(v); }
    return nullptr;
}
bool d11_image(ID3D11Resource* r, D11Image& out) {
    out.res = r;
    if (!r) return false;
    nr::pe::ResourceHandle h{};
    if (g_d11.bdev) {   // its twin (its content only in a recording that holds it: d11_hold)
        nr::dlssnr::with_vk_session([&](nr::pe::Session& s) {
            const auto t = s.bridge11_twin(g_d11.device, r);
            h.image = t.image; h.format = t.format; h.width = t.width; h.height = t.height; h.layout = t.layout;
            h.usage = t.usage;
        });
    } else {
        h = nr::pe::d3d11_image(r, g_d11.device);
    }
    if (!h.usable()) return false;
    out.layout = h.layout;
    out.usage = h.usage;
    out.ngx.Type = NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW;
    out.ngx.ReadWrite = (h.usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0;
    auto& i = out.ngx.Resource.ImageViewInfo;
    i.Image = reinterpret_cast<void*>(h.image);
    i.SubresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    i.SubresourceRange.levelCount = 1;
    i.SubresourceRange.layerCount = 1;
    i.Format = uint32_t(h.format);
    i.Width = h.width; i.Height = h.height;
    return true;
}

// ---- Present layers on D3D11 games ---------------------------------------------------------------------------------
// At the Present of the game's swap chain (game_present_before, or NR Control's DXGI hook when the game's own call was
// not reached): the back buffer copied by the game's immediate context into a texture of ours, the Present layers on
// it in our command buffer on DXVK's queue (vk_present_run), the copy back by the context - the order of the layers
// before the upscaler above (copy, FlushRenderingCommands + our submit, the context's next work). NR Control and
// OptiScaler's menu are drawn after (under this call). Guides: the depth and motion textures copied by the context at
// each D3D11 evaluate while the chain has Present layers, into textures cloned from them.
ID3D11Texture2D* g_d11_guides[kPresentGuideSets][2] = {};   // [set][0 depth, 1 motion], g_lock
ID3D11Texture2D* g_d11_target = nullptr;                    // the back buffer's copy

// `copy` a texture like `src` (its format, extent, mips, bind flags), made again when it differs. False: none.
bool d11_clone(ID3D11Texture2D*& copy, ID3D11Resource* src) {
    ID3D11Texture2D* s = nullptr;
    if (!src || FAILED(src->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&s))) || !s) return false;
    D3D11_TEXTURE2D_DESC d{};
    s->GetDesc(&d);
    s->Release();
    if (d.ArraySize != 1 || d.SampleDesc.Count != 1) return false;
    d.Usage = D3D11_USAGE_DEFAULT; d.CPUAccessFlags = 0; d.MiscFlags = 0;
    if (copy) {
        D3D11_TEXTURE2D_DESC have{};
        copy->GetDesc(&have);
        if (have.Format == d.Format && have.Width == d.Width && have.Height == d.Height && have.MipLevels == d.MipLevels &&
            have.BindFlags == d.BindFlags)
            return true;
        retire_texture(copy);
    }
    if (FAILED(g_d11.device->CreateTexture2D(&d, nullptr, &copy))) { copy = nullptr; return false; }
    return true;
}

// At a D3D11 evaluate while the chain has Present layers: its depth and motion copied (by the game's context, before
// the upscaler) into the oldest guide set.
void d11_capture_guides(ID3D11DeviceContext* ctx, const D11Image& depth, const D11Image& motion, const VkFrame& f,uint32_t feature) {
    // This D3D11 path retains at most three serials.
    static_assert(kPresentGuideSets > 3);
    const size_t k = oldest_free_guide(g_d11_present, [](uint64_t serial) { return holds_guide(g_d11_present, serial); });
    auto& g = g_d11_present.sets[k];
    if (!depth.res && g_d11_guides[k][0]) retire_texture(g_d11_guides[k][0]);
    if ((depth.res && !d11_clone(g_d11_guides[k][0], depth.res)) || !d11_clone(g_d11_guides[k][1], motion.res)) { g.serial = 0; return; }
    {
        nr::asi::hudcap::CopyScope11 allow_copy(ctx);
        if (depth.res) ctx->CopyResource(g_d11_guides[k][0], depth.res);
        ctx->CopyResource(g_d11_guides[k][1], motion.res);
    }
    vk_guide_stamp(g_d11_present, g, f,feature);
    g.w2 = nr::asi::Wilsjo2VkFrame{};
    g.w2.flags = f.flags_known ? f.flags : 0u;
    g.w2.reset = f.reset;
    g.w2.mv_x = std::isfinite(f.mv_x) && f.mv_x != 0.0f ? f.mv_x : 1.0f;
    g.w2.mv_y = std::isfinite(f.mv_y) && f.mv_y != 0.0f ? f.mv_y : 1.0f;
    // the guide regions as wilsjo2_vk_frame clips them
    // (display-size vectors the image cannot hold: the part it holds, as wilsjo2_vk_frame)
    const bool low_res_mv = !f.flags_known || (f.flags & kFlagMvLowRes) != 0;
    g.w2.depth_rect = vk_guide_subrect(f.depth, f.subrect_w, f.subrect_h, f.depth_rect.x, f.depth_rect.y);
    g.w2.motion_rect = vk_guide_subrect(f.motion, low_res_mv ? f.subrect_w : f.out_w, low_res_mv ? f.subrect_h : f.out_h,
                                        f.motion_rect.x, f.motion_rect.y);
}

// Everything of the D3D11 route's on DXVK's device goes, the device's references too (g_lock held), so the route can
// start on another device or again on this one: once our submitted work there is done (false when it does not finish
// in 2 s - asked again later). `why` is said.
bool d11_route_release(const char* why) {
    if (g_d11.interop) g_d11.interop->FlushRenderingCommands();
    for (int i = 0; i < D11Route::kRing; ++i) {   // (a lost device has nothing running any more)
        const VkResult w = g_d11.fence[i] ? vkWaitForFences(g_vk.dev.device, 1, &g_d11.fence[i], VK_TRUE, 2000000000ull) : VK_SUCCESS;
        if (w != VK_SUCCESS && w != VK_ERROR_DEVICE_LOST) return false;
    }
    // Session teardown also joins pending builders. No record is reusable after its pool is destroyed.
    for (auto cmd : g_d11.cmd) if (cmd) nr::gpu::reset(cmd);
    for (const auto& ring : g_d11.pieces) for (auto cmd : ring) nr::gpu::reset(cmd);
    for (auto& [id, t] : g_d11_features) d11_forget(t);
    retire_present_path(g_d11_present);
    g_d11_present.chain_version = 0;
    for (auto& set : g_d11_guides) for (auto& r : set) retire_texture(r);
    retire_texture(g_d11_target);
    if (g_vk_is_dxvk) {
        nr::dlssnr::vk_device_destroyed();
        nr::asi::wilsjo2_vk_device_destroyed();
        end_receipts(g_vk.dev.device);
        for (auto& r : g_retired_images) destroy_image(r.im);
        g_retired_images.clear();
    }
    for (auto& r : g_d11_retired) r.t->Release();
    g_d11_retired.clear();
    for (int i = 0; i < D11Route::kRing; ++i) {
        for (IUnknown* r : g_d11.held[i]) r->Release();
        if (g_d11.fence[i]) vkDestroyFence(g_vk.dev.device, g_d11.fence[i], nullptr);
        for (VkFence f : g_d11.marks[i]) vkDestroyFence(g_vk.dev.device, f, nullptr);   // (each before its slot's fence)
    }
    if (g_d11.pool) vkDestroyCommandPool(g_vk.dev.device, g_d11.pool, nullptr);
    if (g_d11.interop) g_d11.interop->Release();
    if (g_d11.device) g_d11.device->Release();
    g_d11 = D11Route{};
    if (g_vk_is_dxvk) {
        g_vk = VkRoute{};
        g_vk_is_dxvk = false;
        g_route_device.store(VK_NULL_HANDLE); g_route_queue.store(VK_NULL_HANDLE);
    }
    log("[nr] D3D11 route: %s", why);
    return true;
}

// A helper/off-screen device may evaluate first. The device whose swap chain actually presents gets the route;
// finish our submitted work before moving the single Vulkan session and its private images to that device.
bool d11_select_present_device(ID3D11Device* device) {
    if (!g_d11.device || g_d11.device == device) return true;
    if (!g_vk_is_dxvk || (!g_d11.interop && !g_d11.bdev)) return false;
    return d11_route_release("the presenting device changed; NR follows its frame");
}

bool d11_present_due() { return vk_present_due(g_d11_present); }

void d11_present_layers(IDXGISwapChain* sc, ID3D11Device* device) {
    nr::pe::watchdog::Phase phase("Present layers (D3D11)");
    std::unique_lock<std::mutex> guard(g_lock);
    const nr::asi::hudcap::Own own;   // its commands pass HUD FIX's capture hooks unseen
    VkPresentPath& P = g_d11_present;
    ++P.presents;
    tick_d11_retired();
    tick_vk_retired();
    nr::asi::wilsjo2_vk_tick();
    const std::shared_ptr<const Chain> chain = chain_now();
    const std::vector<const Layer*> layers = vk_present_plan(P, chain);
    if (!d11_select_present_device(device)) return;
    if (layers.empty()) {
        nr::asi::hudcap::d3d11_present(nullptr, nullptr, DXGI_FORMAT_UNKNOWN, 0, 0, false);
        hud_report(false, true);
        return;
    }
    if (GetTickCount64() - g_present.evaluate_ms.load() > 1000) nr::dlssnr::frame_keys();   // as on D3D12
    auto publish_failure = [&](const std::string& detail) {
        const std::string why = "Cannot run: D3D11: " + detail;
        for (const Layer* layer : layers) if (reuse_layer(*layer)) {
            layer_note(*layer, 2, 3, why.c_str());
            nr::pe::control::layer_reuse_failed(row_number(*layer), why.c_str());
        }
    };
    if (!d11_route_ready(device)) {
        for (const Layer* l : layers) layer_note(*l, 2, 3, "NR cannot run on this D3D11 device (see the log)");
        if (!g_d11_submit_reason.empty()) publish_failure(g_d11_submit_reason);
        P.served_ms = GetTickCount64();
        return;
    }
    ID3D11Texture2D* back = nullptr;
    if (FAILED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back))) || !back) return;
    struct Back { ID3D11Texture2D* t; ~Back() { t->Release(); } } back_hold{back};
    D3D11_TEXTURE2D_DESC bd{};
    back->GetDesc(&bd);
    const DXGI_FORMAT format = writable(bd.Format);
    const uint32_t w = bd.Width, h = bd.Height;
    const bool plain = bd.ArraySize == 1 && bd.SampleDesc.Count == 1 && bd.MipLevels == 1;
    int space = 0;
    const bool space_set = nr::pe::menu::colour_space_of(sc, bd.Format, &space);
    static ULONGLONG polled = 0;
    static float windows_white = 0.f;
    if (const ULONGLONG now = GetTickCount64(); !polled || now - polled >= 1000) { polled = now; windows_white = sdr_white(sc); }
    bool unusable = false;
    const std::vector<VkPresentRun> runs = present_runs(layers, space, space_set, format, windows_white, plain, &unusable,
                                                        1, "D3D11 Present", sc);
    if (unusable != P.unusable) {
        P.unusable = unusable;
        log(unusable ? "[nr] Present layers (D3D11): this swap chain cannot be served (colour space %d%s, format %u); the "
                       "RenoDX ones do not run until it can (never in another place)"
                     : "[nr] Present layers (D3D11): the swap chain can be served again (colour space %d%s, format %u)",
            space, space_set ? "" : " (not set)", unsigned(bd.Format));
    }
    P.served_ms = GetTickCount64();
    // HUD FIX's capture (nr_asi_hudcap.hpp): armed for Auto and Captured, its verdict on this frame
    const uint32_t hud_mode = chain->hud.mode;
    const nr::asi::hudcap::Frame11 hud_cap = nr::asi::hudcap::d3d11_present(
        device, back, format, w, h, !runs.empty() && (hud_mode == 1 || hud_mode == 3));
    const bool hud_captured = hud_cap.result == nr::asi::hudcap::Result::kCaptured && hud_cap.hudless;
    hud_report(!runs.empty(), true, hud_captured, hud_cap.why, false, false, std::string(), "", hud_cap.broken);
    if (runs.empty()) return;
    // the back buffer's copy, a texture NR can write (an sRGB back buffer: its UNORM twin; CopyResource takes the pair)
    D3D11_TEXTURE2D_DESC have{};
    if (g_d11_target) g_d11_target->GetDesc(&have);
    if (!g_d11_target || have.Format != format || have.Width != w || have.Height != h) {
        retire_texture(g_d11_target);
        D3D11_TEXTURE2D_DESC d{};
        d.Width = w; d.Height = h; d.MipLevels = 1; d.ArraySize = 1; d.Format = format;
        d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        if (FAILED(g_d11.device->CreateTexture2D(&d, nullptr, &g_d11_target))) {
            g_d11_target = nullptr;
            static DXGI_FORMAT said = DXGI_FORMAT_UNKNOWN;
            if (said != format) { said = format; log("[nr] Present layers (D3D11): the back buffer's copy (DXGI format %d) could not be made", int(format)); }
            for (const VkPresentRun& r : runs) layer_note(*r.layer, 2, 3, "Present cannot serve this swap chain's colour format");
            return;
        }
    }
    D11Image target;
    if (!d11_image(g_d11_target, target)) return;
    if ((target.usage & VK_IMAGE_USAGE_STORAGE_BIT) == 0) {
        static DXGI_FORMAT said_ro = DXGI_FORMAT_UNKNOWN;
        if (said_ro != format) { said_ro = format; log("[nr] Present layers (D3D11): the back buffer's copy (DXGI format %d) has no storage use", int(format)); }
        for (const VkPresentRun& r : runs) layer_note(*r.layer, 2, 3, "Present cannot serve this swap chain's colour format");
        return;
    }
    // the guide sets as DXVK has them now
    for (uint32_t k = 0; k < kPresentGuideSets; ++k) {
        VkGuideSet& g = P.sets[k];
        if (!g.serial || g.pending_evaluate) continue;
        D11Image d, m;
        if ((g_d11_guides[k][0] && !d11_image(g_d11_guides[k][0], d)) || !d11_image(g_d11_guides[k][1], m)) { g.serial = 0; continue; }
        g.depth = vk_ref(&d.ngx, d.layout, false, d.usage);
        g.motion = vk_ref(&m.ngx, m.layout, false, m.usage);
        g.w2.depth = w2_image(&d.ngx, d.layout);
        g.w2.motion = w2_image(&m.ngx, m.layout);
    }
    ID3D11DeviceContext* ctx = nullptr;
    device->GetImmediateContext(&ctx);
    if (!ctx) return;
    struct Ctx { ID3D11DeviceContext* c; ~Ctx() { c->Release(); } } ctx_hold{ctx};
    // The first layer reads the back buffer where it is (DXVK's image, sampled) and stores into our copy - the
    // context's copy of the back buffer into ours goes; vk_present_run copies it in itself when something reads our copy
    // first. Only for a back buffer in our copy's format that can be sampled, and not on the Vulkan bridge (every
    // texture there is copied into a twin of its own: the back buffer's would only add one). NR_PRESENT_READ_BACK=0:
    // as before.
    static const bool read_back_off = [] { const char* e = std::getenv("NR_PRESENT_READ_BACK"); return e && e[0] == '0'; }();
    D11Image back_img;
    const bool read_back = !read_back_off && !g_d11.bdev && bd.Format == format && d11_image(back, back_img) &&
                           (back_img.usage & VK_IMAGE_USAGE_SAMPLED_BIT) && back_img.ngx.Resource.ImageViewInfo.Width == w &&
                           back_img.ngx.Resource.ImageViewInfo.Height == h;
    nr::dlssnr::VkImageRef back_ref;
    if (read_back) back_ref = vk_ref(&back_img.ngx, back_img.layout, false, back_img.usage);
    else {
        nr::asi::hudcap::CopyScope11 allow_copy(ctx);
        ctx->CopyResource(g_d11_target, back);
    }
    VkCommandBuffer cmd = d11_begin();
    if (!cmd) return;
    nr::gpu::Scope recording(nr::gpu::recording(cmd));
    g_native_uses.touch();
    d11_hold(g_d11_target, true);
    if (read_back) d11_hold(back);
    for (auto& set : g_d11_guides) for (ID3D11Texture2D* t : set) d11_hold(t);
    const VkImage ti = reinterpret_cast<VkImage>(target.ngx.Resource.ImageViewInfo.Image);
    const VkFormat tf = VkFormat(target.ngx.Resource.ImageViewInfo.Format);
    if (target.layout != VK_IMAGE_LAYOUT_GENERAL) vk_barrier(cmd, ti, target.layout, VK_IMAGE_LAYOUT_GENERAL);
    VkHudless hudless;   // Captured: the frame copied before its HUD, as DXVK has it now
    D11Image hl;
    if (hud_captured && d11_image(hud_cap.hudless, hl)) {
        d11_hold(hud_cap.hudless);
        hudless.image = w2_image(&hl.ngx, hl.layout);
    }
    // Captured with no copy this frame: the layers' answer as it is
    bool filled = true;
    bool changed = false;
    {   // (an unsplit frame reuse network run in parts: d11_pieces)
        nr::pe::PresentPieces pieces = d11_pieces();
        const nr::pe::PiecesOn on(&pieces);
        changed = vk_present_run(cmd, P, chain, runs, ti, tf, w, h, hudless, read_back ? &back_ref : nullptr, &filled);
        cmd = nr::pe::present_tail(cmd);
    }
    if (target.layout != VK_IMAGE_LAYOUT_GENERAL) vk_barrier(cmd, ti, VK_IMAGE_LAYOUT_GENERAL, target.layout);
    if (!d11_submit(cmd)) {
        publish_failure(!g_d11_submit_reason.empty() ? g_d11_submit_reason :
                        "Vulkan command submission returned " + std::to_string(int(g_d11.last_error)));
        nr::pe::Session::note_frames_delayed(0);
        d11_route_failed();
        return;
    }
    if (changed && filled) {
        nr::asi::hudcap::CopyScope11 allow_copy(ctx);
        ctx->CopyResource(back, g_d11_target);
    }
}

NVSDK_NGX_Result NR_NGX_MSABI hk_d11_create(ID3D11DeviceContext* ctx, NVSDK_NGX_Feature feature, NVSDK_NGX_Parameter* p,
                                           NVSDK_NGX_Handle** out) {
    CreateBlock block = create_block_before(p);
    const NVSDK_NGX_Result r = real_d11_create(ctx, feature, p, out);
    if (r == NVSDK_NGX_Result_Success && out && *out) {
        create_block_after(block, p);
        std::lock_guard<std::mutex> guard(g_lock);
        D11Tracked& t = g_d11_features[(*out)->Id];
        d11_forget(t);
        t = D11Tracked{};
        t.vk.feature = int(feature);
        t.vk.create = block.sizes;
        t.vk.flags = block.flags;
        t.vk.flags_known = block.flags_known;
        log("[nr] OptiScaler D3D11 feature %u made: NGX feature %d, flags 0x%x%s", (*out)->Id, int(feature), t.vk.flags,
            t.vk.flags_known ? "" : " (not given)");
    }
    return r;
}
NVSDK_NGX_Result NR_NGX_MSABI hk_d11_release(NVSDK_NGX_Handle* h) {
    if (h) {
        std::lock_guard<std::mutex> guard(g_lock);
        auto it = g_d11_features.find(h->Id);
        if (it != g_d11_features.end()) { d11_forget(it->second); g_d11_features.erase(it); }
    }
    return real_d11_release(h);
}

thread_local int t_d11_inside = 0;

NVSDK_NGX_Result NR_NGX_MSABI hk_d11_evaluate(ID3D11DeviceContext* ctx, const NVSDK_NGX_Handle* h, NVSDK_NGX_Parameter* p,
                                             void* callback) {
    if (t_d11_inside || !ctx || !h || !p) return real_d11_evaluate(ctx, h, p, callback);
    struct Inside { Inside() { ++t_d11_inside; } ~Inside() { --t_d11_inside; } } inside;
    nr::pe::watchdog::Phase phase("OptiScaler's D3D11 evaluate (NR)");
    std::unique_lock<std::mutex> guard(g_lock);
    tick_d11_retired();
    tick_vk_retired();
    nr::asi::wilsjo2_vk_tick();
    D11Tracked& t = g_d11_features[h->Id];
    if (t.vk.feature < 0) {
        HMODULE caller = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(__builtin_return_address(0)), &caller);
        t.vk.feature = caller == g_opti ? kFeatureSuperSampling : unseen_feature([p](const char* n) {
            bool as_resource = false;
            return d11_resource(p, n, &as_resource) != nullptr;
        });
        log("[nr] OptiScaler D3D11 feature %u first seen at an evaluate from %s: taken as %s", h->Id,
            caller == g_opti ? "OptiScaler's own input" : "the game (its create not seen; by what the call carries)",
            feature_name(t.vk.feature));
    }
    if (t.vk.feature != kFeatureSuperSampling && t.vk.feature != kFeatureRayReconstruction) {
        guard.unlock();
        return real_d11_evaluate(ctx, h, p, callback);
    }
    ID3D11Device* device = nullptr;
    ctx->GetDevice(&device);
    // NR Control, drawn by this module over the game's D3D11 swap chain (nr_pe_menu.hpp's D3D11 overlay), from the
    // first frame NR sees, as on D3D12
    menu_once11();
    const bool ready = device && d11_route_ready(device);
    if (device) device->Release();
    if (!ready) {
        guard.unlock();
        return real_d11_evaluate(ctx, h, p, callback);
    }
    // The call's resources (DLSS-D blocks may name them DLSSD.*), as DXVK has them.
    D11Image colour, output, depth, motion, exposure;
    VkFrame f;
    bool got = true;
    {
        ID3D11Resource* c = d11_resource(p, "Color", &colour.as_resource);
        if (!c && (c = d11_resource(p, "DLSSD.Color", &colour.as_resource))) f.color_key = "DLSSD.Color";
        bool unused = true;
        ID3D11Resource* o = d11_resource(p, "Output", &unused);
        if (!o) o = d11_resource(p, "DLSSD.Output", &unused);
        ID3D11Resource* d = d11_resource(p, "Depth", &unused);
        if (!d) d = d11_resource(p, "DLSSD.Depth", &unused);
        ID3D11Resource* m = d11_resource(p, "MotionVectors", &unused);
        if (!m) m = d11_resource(p, "DLSSD.MotionVectors", &unused);
        ID3D11Resource* e = d11_resource(p, "ExposureTexture", &unused);
        got = d11_image(c, colour) && d11_image(o, output) && (d ? d11_image(d, depth) : reuse_needs_vectors_only()) && d11_image(m, motion);
        if (e && d11_image(e, exposure)) {
            // a typeless exposure (DXVK makes it an integer image of that size, its format changeable) read as the
            // float it holds, as the 0.0.7 route's D3D12 view of it (R32_TYPELESS as R32_FLOAT)
            ID3D11Texture2D* tex = nullptr;
            if (SUCCEEDED(e->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex))) && tex) {
                D3D11_TEXTURE2D_DESC ed{};
                tex->GetDesc(&ed);
                tex->Release();
                auto& fmt = exposure.ngx.Resource.ImageViewInfo.Format;
                if (ed.Format == DXGI_FORMAT_R32_TYPELESS) fmt = uint32_t(VK_FORMAT_R32_SFLOAT);
                else if (ed.Format == DXGI_FORMAT_R16_TYPELESS) fmt = uint32_t(VK_FORMAT_R16_SFLOAT);
            }
        }
    }
    if (!got) {
        cut_reuse_guides(g_d11_present.sets,h->Id);
        if (!t.vk.said) {
            t.vk.said = true;
            log("[nr] OptiScaler D3D11 feature %u: no colour, output, depth or motion vector texture %s can show; NR "
                "does not run", h->Id, g_d11.bdev ? "the Vulkan bridge" : "DXVK");
        }
        guard.unlock();
        return real_d11_evaluate(ctx, h, p, callback);
    }
    f.color = &colour.ngx; f.output = &output.ngx; f.depth = depth.ok() ? &depth.ngx : nullptr; f.motion = &motion.ngx;
    f.exposure = exposure.ok() ? &exposure.ngx : nullptr;
    f.color_layout = colour.layout; f.output_layout = output.layout; f.depth_layout = depth.layout;
    f.motion_layout = motion.layout; f.exposure_layout = exposure.layout;
    f.output_usage = output.usage; f.depth_usage = depth.usage; f.motion_usage = motion.usage;
    f.flags_known = t.vk.flags_known;
    f.flags = t.vk.flags;
    if (!f.flags_known) {
        int flags = 0;
        if (p->Get("DLSS.Feature.Create.Flags", &flags) == NVSDK_NGX_Result_Success) { f.flags = uint32_t(flags); f.flags_known = true; }
    }
    if (!read_frame_dims(p, f, t.vk.create)) {
        cut_reuse_guides(g_d11_present.sets, h->Id);
        guard.unlock();
        return real_d11_evaluate(ctx, h, p, callback);
    }
    const bool nr_on = nr::dlssnr::frame_keys();
    nr::pe::control::LayerEvaluation layer_frame;
    VkPlan plan;
    plan_layers_vk(t.vk, f, nr_on, "D3D11 games", plan, g_d11_present);
    g_d11_present.wanted = plan.present;
    g_present.evaluate_ms = GetTickCount64();
    const uint32_t evaluated_feature = h->Id;
    const uint64_t previous_guide = g_d11_present.serial;
    if (plan.present) d11_capture_guides(ctx, depth, motion, f,h->Id);
    const nr::asi::Wilsjo2VkFrame wf = wilsjo2_vk_frame(p, f);
    ++g_fg_frames;
    const uint64_t captured_guide = g_d11_present.serial;
    NVSDK_NGX_Result r;
    if (!plan.before.empty()) {
        // The colour's region into a texture of ours by the game's context, the layers on it in our command buffer,
        // that texture handed to the upscaler in the colour's place (base 0); the game's colour is never written.
        const uint32_t rx = plan.before_renodx ? f.color_x : 0u, ry = plan.before_renodx ? f.color_y : 0u;
        const uint32_t rw = plan.before_renodx ? f.render_w : plan.w2_aw, rh = plan.before_renodx ? f.render_h : plan.w2_ah;
        ID3D11Texture2D* src = nullptr;
        D3D11_TEXTURE2D_DESC cd{};
        if (SUCCEEDED(colour.res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&src))) && src) {
            src->GetDesc(&cd);
            src->Release();
        }
        const DXGI_FORMAT copy_fmt = writable(cd.Format);
        D11Image copy;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        const bool copy_fits = rect_fits(rx, ry, rw, rh, cd.Width, cd.Height);
        // (a dynamic resolution) at the region's size until that size moves, then at the colour's (as the D3D12 route)
        if (t.copy_w && (t.copy_w != rw || t.copy_h != rh) && !t.copy_drs) {
            t.copy_drs = true;
            log("[nr] D3D11 route: the render size moves (a dynamic resolution): the colour's copy before the upscaler made for "
                "sizes up to %ux%u", std::max<uint32_t>(rw, cd.Width), std::max<uint32_t>(rh, cd.Height));
        }
        t.copy_w = rw; t.copy_h = rh;
        const uint32_t copy_aw = t.copy_drs ? std::max<uint32_t>(rw, cd.Width) : rw;
        const uint32_t copy_ah = t.copy_drs ? std::max<uint32_t>(rh, cd.Height) : rh;
        if (copy_fits) {
            D3D11_TEXTURE2D_DESC have{};
            if (t.copy) t.copy->GetDesc(&have);
            if (!t.copy || have.Format != copy_fmt || have.Width != copy_aw || have.Height != copy_ah) {
                retire_texture(t.copy);
                D3D11_TEXTURE2D_DESC d{};
                d.Width = copy_aw; d.Height = copy_ah; d.MipLevels = 1; d.ArraySize = 1; d.Format = copy_fmt;
                d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT;
                d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
                if (!copy_fmt || FAILED(g_d11.device->CreateTexture2D(&d, nullptr, &t.copy))) {
                    t.copy = nullptr;
                    static bool said = false;
                    if (!said) { said = true; log("[nr] D3D11 route: the colour's copy (DXGI format %d) could not be made; NR "
                                                  "before the upscaler does not run", int(copy_fmt)); }
                }
            }
            if (t.copy && d11_image(t.copy, copy) && (copy.usage & VK_IMAGE_USAGE_STORAGE_BIT)) {
                const D3D11_BOX box{rx, ry, 0, rx + rw, ry + rh, 1};
                {
                    nr::asi::hudcap::CopyScope11 allow_copy(ctx);
                    ctx->CopySubresourceRegion(t.copy, 0, 0, 0, 0, colour.res, 0, &box);
                }
                cmd = d11_begin();
            }
        }
        if (cmd) {
            nr::gpu::Scope recording(nr::gpu::recording(cmd));
            g_native_uses.touch();
            d11_hold(t.copy, true);
            for (IUnknown* r : {static_cast<IUnknown*>(depth.res), static_cast<IUnknown*>(motion.res),
                                static_cast<IUnknown*>(exposure.res)})
                d11_hold(r);
            const VkImage ci = reinterpret_cast<VkImage>(copy.ngx.Resource.ImageViewInfo.Image);
            if (copy.layout != VK_IMAGE_LAYOUT_GENERAL) vk_barrier(cmd, ci, copy.layout, VK_IMAGE_LAYOUT_GENERAL);
            nr::dlssnr::VkImageRef ref;
            ref.image = uint64_t(reinterpret_cast<uintptr_t>(ci));
            ref.format = copy.ngx.Resource.ImageViewInfo.Format; ref.width = copy_aw; ref.height = copy_ah;   // (its own extent)
            ref.layout = uint32_t(VK_IMAGE_LAYOUT_GENERAL);
            ref.usage = copy.usage;
            {   // (an unsplit frame reuse network run in parts: d11_pieces)
                nr::pe::PresentPieces pieces = d11_pieces();
                const nr::pe::PiecesOn on(&pieces);
                run_before_vk(cmd, t.vk, plan.before, f, wf, nr_on, ref, rw, rh, plan.chain->inspect,
                              plan.after.empty() && !plan.present_takes);
                cmd = nr::pe::present_tail(cmd);
            }
            if (copy.layout != VK_IMAGE_LAYOUT_GENERAL) vk_barrier(cmd, ci, VK_IMAGE_LAYOUT_GENERAL, copy.layout);
            if (!d11_submit(cmd)) d11_route_failed();   // the copy holds the colour as it came
            ID3D11Texture2D* mine = t.copy;
            // (an sRGB colour: our copy is its UNORM twin, the same bytes read as other values - only a mirror in the
            // colour's format may go; without one the game's colour goes, this frame's layers before the upscaler lost)
            bool own = false;
            if (copy_fmt != cd.Format) {
                D3D11_TEXTURE2D_DESC mh{};
                if (t.mirror) t.mirror->GetDesc(&mh);
                if (!t.mirror || mh.Format != cd.Format || mh.Width != copy_aw || mh.Height != copy_ah) {
                    retire_texture(t.mirror);
                    D3D11_TEXTURE2D_DESC md{};
                    md.Width = copy_aw; md.Height = copy_ah; md.MipLevels = 1; md.ArraySize = 1; md.Format = cd.Format;
                    md.SampleDesc.Count = 1; md.Usage = D3D11_USAGE_DEFAULT;
                    md.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                    if (FAILED(g_d11.device->CreateTexture2D(&md, nullptr, &t.mirror))) t.mirror = nullptr;
                }
                if (t.mirror) {
                    {
                        nr::asi::hudcap::CopyScope11 allow_copy(ctx);
                        ctx->CopyResource(t.mirror, t.copy);
                    }
                    mine = t.mirror;
                } else {
                    own = true;
                    static bool said = false;
                    if (!said) { said = true; log("[nr] D3D11 route: the sRGB colour's mirror could not be made; the layers before "
                                                  "the upscaler skip such frames, the layers after it run"); }
                }
            }
            guard.unlock();
            if (!own) {
                if (colour.as_resource) p->Set(f.color_key, static_cast<ID3D11Resource*>(mine));
                else p->Set(f.color_key, static_cast<void*>(mine));
            }
            const bool moved = !own && (rx || ry);
            if (moved) { p->Set("DLSS.Input.Color.Subrect.Base.X", 0u); p->Set("DLSS.Input.Color.Subrect.Base.Y", 0u); }
            r = real_d11_evaluate(ctx, h, p, callback);
            if (colour.as_resource) p->Set(f.color_key, colour.res); else p->Set(f.color_key, static_cast<void*>(colour.res));
            if (moved) { p->Set("DLSS.Input.Color.Subrect.Base.X", f.color_x); p->Set("DLSS.Input.Color.Subrect.Base.Y", f.color_y); }
        } else {
            skip_before_layers(plan.before, nr_on,
                               copy_fits
                                   ? "the colour could not be copied (see the log)"
                                   : "the game's colour region lies outside its texture");
            guard.unlock();
            r = real_d11_evaluate(ctx, h, p, callback);
        }
    } else {
        guard.unlock();
        r = real_d11_evaluate(ctx, h, p, callback);
    }
    if (plan.present && (captured_guide != previous_guide || r != NVSDK_NGX_Result_Success)) {
        guard.lock();
        finish_guides(g_d11_present, evaluated_feature, captured_guide, r == NVSDK_NGX_Result_Success);
    }
    if (r != NVSDK_NGX_Result_Success) return r;
    if (plan.after.empty()) return r;
    // After the upscaler: the layers on its output in our command buffer, behind the upscaler's work.
    if (!guard.owns_lock()) guard.lock();
    if (!g_d11.ready) return r;   // the route stopped (a failure before the upscaler, or another thread's)
    const auto it = g_d11_features.find(evaluated_feature);
    if (it == g_d11_features.end()) return r;
    D11Tracked& t2 = it->second;
    VkCommandBuffer cmd = d11_begin();
    if (!cmd) return r;
    nr::gpu::Scope recording(nr::gpu::recording(cmd));
    g_native_uses.touch();
    d11_hold(output.res, true);
    for (IUnknown* res : {static_cast<IUnknown*>(depth.res), static_cast<IUnknown*>(motion.res),
                          static_cast<IUnknown*>(exposure.res)})
        d11_hold(res);
    const VkImage oi = reinterpret_cast<VkImage>(output.ngx.Resource.ImageViewInfo.Image);
    const VkImageLayout kept = f.output_layout;
    if (kept != VK_IMAGE_LAYOUT_GENERAL) vk_barrier(cmd, oi, kept, VK_IMAGE_LAYOUT_GENERAL);
    f.output_layout = VK_IMAGE_LAYOUT_GENERAL;
    {   // (an unsplit frame reuse network run in parts: d11_pieces)
        nr::pe::PresentPieces pieces = d11_pieces();
        const nr::pe::PiecesOn on(&pieces);
        run_after_vk(cmd, t2.vk, plan.after, f, wf, nr_on, plan.chain->inspect, !plan.present_takes);
        cmd = nr::pe::present_tail(cmd);
    }
    if (kept != VK_IMAGE_LAYOUT_GENERAL) vk_barrier(cmd, oi, VK_IMAGE_LAYOUT_GENERAL, kept);
    if (!d11_submit(cmd)) d11_route_failed();
    return r;
}

bool hook(const char* name, void* detour, void** real, bool required) {
    if (g_standalone.load(std::memory_order_acquire)) return false;
    void* fn = reinterpret_cast<void*>(GetProcAddress(g_opti, name));
    if (!fn) {
        if (required) log("[nr] OptiScaler exports no %s", name);
        return false;
    }
    const MH_STATUS c = MH_CreateHook(fn, detour, real);
    const MH_STATUS e = c == MH_OK ? MH_EnableHook(fn) : c;
    if (e != MH_OK) log("[nr] %s could not be hooked (%s)", name, MH_StatusToString(e));
    return e == MH_OK;
}

}  // namespace

// The game ended by TerminateProcess (its own crash reporter or watchdog, an anti-cheat, another module): no exception
// and no ExitProcess to see (PBZ: games ended with nothing logged). ntdll's NtTerminateProcess on this process logged
// with its callers. ExitProcess calls it too: with a null handle first (the other threads), and on this process after
// the modules' DLL_PROCESS_DETACH (which says that exit) - neither is logged.
using PFN_NtTerminateProcess = LONG(NTAPI*)(HANDLE, LONG);
PFN_NtTerminateProcess real_terminate = nullptr;
std::atomic<bool> g_terminate_said{false}, g_exiting{false};
LONG NTAPI hk_terminate(HANDLE process, LONG status) {
    const bool self = process == GetCurrentProcess() || (process && GetProcessId(process) == GetCurrentProcessId());
    if (self && !g_exiting.load() && !g_terminate_said.exchange(true)) {
        log("[nr] the process is being ended by TerminateProcess (exit status 0x%08lX), thread %lu, called from:",
            static_cast<unsigned long>(status), GetCurrentThreadId());
        if (const char* st = nr::pe::diag_stage(); st && st[0])
            log("[nr]   init stage: %s", st);
        void* frames[24] = {};
        const USHORT n = RtlCaptureStackBackTrace(1, 24, frames, nullptr);
        for (USHORT i = 0; i < n; ++i) log("[nr]   from %s", nr::pe::where_address(frames[i]).c_str());
    }
    return real_terminate(process, status);
}
void watch_termination() {
    void* fn = reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtTerminateProcess"));
    if (!fn || MH_CreateHook(fn, reinterpret_cast<void*>(&hk_terminate), reinterpret_cast<void**>(&real_terminate)) != MH_OK ||
        MH_EnableHook(fn) != MH_OK)
        log("[nr] NtTerminateProcess could not be hooked: a game ended by TerminateProcess leaves no line here");
}

// HUD FIX wants the capture ([HudFix] Mode Auto / Captured) as the game makes its D3D12 device: read from the ini on its
// own (no g_lock: a device can be made anywhere), for nr_asi_hudcap's view bookkeeping.
bool hud_capture_wanted_at_start() {
    nr::pe::ChainFile file;
    nr::pe::ChainConfig config;
    file.poll(nr::u8::ini_file(nr::pe::module_folder()), config);
    return config.hud.mode == 1 || config.hud.mode == 3;
}
// The game asking to quit (PostQuitMessage: its window closed, its main loop ending): the watchdog then holds its stall
// reports - a closing game stops its frames for seconds while it tears down (nr_pe_watchdog.hpp quit_asked)
using PFN_PostQuitMessage = void(WINAPI*)(int);
PFN_PostQuitMessage real_post_quit = nullptr;
void WINAPI hk_post_quit(int code) {
    nr::pe::watchdog::quit_asked();
    real_post_quit(code);
}
void watch_quit() {
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    void* fn = user32 ? reinterpret_cast<void*>(GetProcAddress(user32, "PostQuitMessage")) : nullptr;
    if (!fn || MH_CreateHook(fn, reinterpret_cast<void*>(&hk_post_quit), reinterpret_cast<void**>(&real_post_quit)) != MH_OK ||
        MH_EnableHook(fn) != MH_OK)
        log("[nr] watchdog: PostQuitMessage could not be followed: a closing game is told by its windows going only");
}

// Called by OptiScaler from its DllMain, under the loader lock: hooks only.
extern "C" __declspec(dllexport) void InitializeASI() {
    void* const caller_ret = __builtin_return_address(0);
    HMODULE caller = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(caller_ret), &caller);
    // The host can enter under the loader lock. Do not wait for another
    // thread or re-enter the hook installer through a nested load.
    static std::atomic_flag started = ATOMIC_FLAG_INIT;
    static std::atomic<bool> minhook_ready{false};
    static std::atomic<HMODULE> pending_standalone_dxgi{nullptr};
    if (started.test_and_set(std::memory_order_acq_rel)) {
        // Late-loaded standalone dxgi.dll after Vulkan layer init: hook its factory entry points only.
        // Leave menu::install() to adopt_swapchain() so pure Vulkan / Chromium Vulkan processes whose
        // ICD or ANGLE touches dxgi.dll without presenting a DXGI swap chain never spawn the probe.
        if (caller && GetProcAddress(caller, "NR_Standalone_DXGI") != nullptr) {
            pending_standalone_dxgi.store(caller, std::memory_order_seq_cst);
            if (minhook_ready.load(std::memory_order_seq_cst) && g_standalone.load(std::memory_order_acquire))
                hook_game_dxgi(caller);
        }
        return;
    }
    // Pin our own module before installing process-wide hooks or background threads so a
    // Vulkan loader vkDestroyInstance cannot FreeLibrary us while hooks/threads are live.
    HMODULE self_pinned = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                       reinterpret_cast<LPCWSTR>(&InitializeASI), &self_pinned);
    g_opti = caller ? caller : GetModuleHandleW(nullptr);
    const bool standalone =
        g_vk_standalone.load(std::memory_order_acquire) || GetProcAddress(g_opti, "NR_Standalone_DXGI") != nullptr;
    g_standalone.store(standalone, std::memory_order_release);
    g_opti_range = range_of(g_opti);
    g_self_range = range_of(g_self);
    // frame generation's HUD-less hand-overs: the game's own only (not OptiScaler's own frame generation's calls)
    nr::asi::hudcap::set_game_caller(&game_fg_call);
    // NRFrameReuse's even frames: OptiScaler's own frame generation's inputs are followed too, while it calls
    nr::asi::hudcap::set_opti_caller([](void* caller) { return in_range(g_opti_range, caller); });
    nr::asi::hudcap::set_capture_wanted_query(&hud_capture_wanted_at_start);
    nr::pe::set_module(g_opti);   // dlssnr-amd.ini, dlssnr-amd\, the log and control.bin sit beside OptiScaler
    nr::pe::install_crash_watch(reinterpret_cast<void*>(g_opti));
    // an exception that leaves one of NR's threads ends the process through std::terminate: said in the log first
    std::set_terminate([] {
        log("[nr] std::terminate: an exception left one of NR's threads; the process ends");
        std::abort();
    });
    {   // and RenoDX's NR screenshots go to <game>\NR Screenshots, as on the OptiScaler route (the game's folder read-only:
        // NR's folder in Documents, nr::u8::writable_folder)
        nr::pe::screenshot::set_folder(nr::u8::wide(nr::u8::writable_folder(nr::pe::module_folder())) + L"\\NR Screenshots");
    }
    log("[nr] dlssnr-amd.asi %s loaded by %s", NR_BUILD_STAMP, nr::u8::module_file(g_opti).c_str());
    nr::pe::restore_ini(nr::pe::module_folder());   // a deleted dlssnr-amd.ini: the installed one, before anything reads it
    nr::pe::apply_debug_env(nr::pe::module_folder());   // [Debug]: before anything reads the environment
    // ACO Mode: decided before any device of ours (or a game's we add features to) is made.
    nr::pe::configure_network(nr::pe::module_folder());
    nr::pe::control::asi_facts(NR_BUILD_STAMP, nullptr);
    nr::pe::watchdog::start();   // its thread runs once OptiScaler's DllMain has returned
    // The D3D12 passthrough (nr_d3d12_passthrough.hpp): dlssnr-amd.ini [D3D12Passthrough] Enabled. On: the D3D12
    // evaluate offers it each frame first (its check runs on the game's device at the first one).
    nr::pe::d3d12_passthrough::start();
    if (nr::pe::d3d12_passthrough::enabled()) {
        nr::pe::d3d12_passthrough::set_net_planner(
            [](uint32_t w, uint32_t h, int model, nr::D3d12NetPlan* out, std::string* why) {
                // RDNA3: its lowering, its stand-ins and records
                return nr::plan_d3d12_network(nr::pe::module_folder(), w, h, out, why, model,
                                              nr::pe::d3d12_passthrough::arch());
            },
            &nr::d3d12_net_controls, &nr::dlssnr::frame_network);
        nr::dlssnr::set_d3d12_backend(&nr::pe::d3d12_passthrough::evaluate_backend);
        // (the process flag that NR's network choice is the passthrough's, set_d3d12_native, is set by its check on a
        // D3D12 game's RDNA4 device - a D3D11 or Vulkan game, OptiScaler's D3D11-with-D3D12 included, never sets it)
    }
    nr::pe::menu::set_extra_diagnostics(&nr::pe::d3d12_passthrough::draw_panel);
    nr::pe::menu::set_extra_network(&nr::pe::d3d12_passthrough::draw_network);
    judge_executable();
    read_ini_barriers();
    const MH_STATUS init = MH_Initialize();
    if (init != MH_OK && init != MH_ERROR_ALREADY_INITIALIZED) {
        log("[nr] MinHook could not start (%s): NR does not run", MH_StatusToString(init));
        return;
    }
    minhook_ready.store(true, std::memory_order_seq_cst);
    watch_termination();
    watch_quit();
    bool ok = false;
    if (!standalone) {
        ok = hook("NVSDK_NGX_D3D12_EvaluateFeature", reinterpret_cast<void*>(&hk_evaluate),
                  reinterpret_cast<void**>(&real_evaluate), true) &&
             hook("NVSDK_NGX_D3D12_CreateFeature", reinterpret_cast<void*>(&hk_create),
                  reinterpret_cast<void**>(&real_create), true) &&
             hook("NVSDK_NGX_D3D12_ReleaseFeature", reinterpret_cast<void*>(&hk_release),
                  reinterpret_cast<void**>(&real_release), true);
        // Vulkan games (the Vulkan route above): optional, OptiScaler exports them all
        const bool vk_ok = hook("NVSDK_NGX_VULKAN_EvaluateFeature", reinterpret_cast<void*>(&hk_vk_evaluate),
                                reinterpret_cast<void**>(&real_vk_evaluate), false) &&
                           hook("NVSDK_NGX_VULKAN_ReleaseFeature", reinterpret_cast<void*>(&hk_vk_release),
                                reinterpret_cast<void**>(&real_vk_release), false);
        hook("NVSDK_NGX_VULKAN_CreateFeature1", reinterpret_cast<void*>(&hk_vk_create1), reinterpret_cast<void**>(&real_vk_create1),
             false);
        hook("NVSDK_NGX_VULKAN_CreateFeature", reinterpret_cast<void*>(&hk_vk_create), reinterpret_cast<void**>(&real_vk_create),
             false);
        if (!vk_ok) log("[nr] OptiScaler's Vulkan evaluate could not be hooked: no NR on Vulkan games");
        hook("NVSDK_NGX_VULKAN_Init", reinterpret_cast<void*>(&hk_vk_init<0>), reinterpret_cast<void**>(&real_vk_init[0]), false);
        hook("NVSDK_NGX_VULKAN_Init_Ext", reinterpret_cast<void*>(&hk_vk_init<1>), reinterpret_cast<void**>(&real_vk_init[1]), false);
        hook("NVSDK_NGX_VULKAN_Init_Ext2", reinterpret_cast<void*>(&hk_vk_init<2>), reinterpret_cast<void**>(&real_vk_init[2]), false);
        hook("NVSDK_NGX_VULKAN_Init_ProjectID", reinterpret_cast<void*>(&hk_vk_init_project<0>),
             reinterpret_cast<void**>(&real_vk_init_project[0]), false);
        hook("NVSDK_NGX_VULKAN_Init_ProjectID_Ext", reinterpret_cast<void*>(&hk_vk_init_project<1>),
             reinterpret_cast<void**>(&real_vk_init_project[1]), false);
        // D3D11 games (the D3D11 route above): optional too
        const bool d11_ok = hook("NVSDK_NGX_D3D11_EvaluateFeature", reinterpret_cast<void*>(&hk_d11_evaluate),
                                 reinterpret_cast<void**>(&real_d11_evaluate), false) &&
                            hook("NVSDK_NGX_D3D11_ReleaseFeature", reinterpret_cast<void*>(&hk_d11_release),
                                 reinterpret_cast<void**>(&real_d11_release), false);
        hook("NVSDK_NGX_D3D11_CreateFeature", reinterpret_cast<void*>(&hk_d11_create), reinterpret_cast<void**>(&real_d11_create),
             false);
        if (!d11_ok) log("[nr] OptiScaler's D3D11 evaluate could not be hooked: no NR on D3D11 games");
        hook("NVSDK_NGX_D3D12_Init_ProjectID", reinterpret_cast<void*>(&hk_init_project_id),
             reinterpret_cast<void**>(&real_init_project_id), false);
        hook("NVSDK_NGX_D3D12_Init_with_ProjectID", reinterpret_cast<void*>(&hk_init_with_project_id),
             reinterpret_cast<void**>(&real_init_with_project_id), false);
    } else {
        nr::pe::menu::on_d3d11_present(&on_present11);
        nr::pe::menu::on_d3d12_present(&on_present);
        nr::pe::menu::on_d3d12_shown(&on_shown);
        nr::pe::menu::on_execute(&on_execute);
        if (!g_vk_standalone.load(std::memory_order_acquire)) nr::pe::menu::install();
    }
    hook_device_creation();
    hook_present_beat();
    hook_game_dxgi(standalone ? pending_standalone_dxgi.load(std::memory_order_seq_cst) : nullptr);
    hook_fg_libraries();
    nr::asi::hudcap::d3d12_module(GetModuleHandleW(L"d3d12.dll"));
    log("[nr] %s (Unreal Engine by the executable: %s)",
        standalone ? (g_vk_standalone.load(std::memory_order_acquire)
                          ? "NR runs standalone on Vulkan / DXGI Present (no OptiScaler/upscaler host)"
                          : "NR runs standalone on DXGI Present (no OptiScaler/upscaler host)")
        : ok       ? "NR runs in OptiScaler's D3D12 evaluate"
                   : "OptiScaler's D3D12 evaluate could not be hooked: NR does not run",
        g_unreal_by_exe ? "yes" : "no");
}

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = module;
        DisableThreadLibraryCalls(module);
    } else if (reason == DLL_PROCESS_DETACH && reserved) {
        nr::gpu::process_ending = true;
        g_exiting = true;
        log("[nr] the process is ending (ExitProcess: the game's own exit, not a crash)");
        // The game's own exit (ExitProcess): no crash to watch for from here. The static destructors that run after this
        // fault under Proton (libstdc++'s std::ios_base::Init::~Init flushing std::cout, a first-chance access violation
        // the exit goes on past); the watch would log it and write a minidump on every exit.
        nr::pe::remove_crash_watch();
        // The process is ending (before this module's static destructors run): the game's other threads are gone,
        // possibly inside vkd3d-proton's / DXVK's locks, and d3d12 / winevulkan were detached before us (loaded after
        // us). Nothing of NR's GPU state is destroyed or waited for now - that could wait for ever and the game would
        // never end; the process's end frees it all.
        new decltype(dlssg_delay::pre_lists)(std::move(dlssg_delay::pre_lists));
        nr::dlssnr::abandon_at_exit();
        nr::asi::wilsjo2_abandon_at_exit();
        nr::asi::wilsjo2_vk_abandon_at_exit();
        nr::pe::menu::abandon_at_exit();
        nr::pe::bridge::Device::abandon_at_exit();
        // the D3D12 passthrough's network and stages (amdxc64.dll is detached by now)
        nr::pe::d3d12_passthrough::abandon_at_exit();
    } else if (reason == DLL_PROCESS_DETACH) {
        nr::pe::remove_crash_watch();   // unloaded while the game runs: the handler must not outlive this module's code
    }
    return TRUE;
}

namespace {
VkLayerInstanceCreateInfo* layer_chain_info(const VkInstanceCreateInfo* ci, VkLayerFunction func) {
    for (const auto* p = static_cast<const VkBaseInStructure*>(ci ? ci->pNext : nullptr); p; p = p->pNext) {
        if (p->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO) {
            auto* info = const_cast<VkLayerInstanceCreateInfo*>(reinterpret_cast<const VkLayerInstanceCreateInfo*>(p));
            if (info->function == func) return info;
        }
    }
    return nullptr;
}

VKAPI_ATTR VkResult VKAPI_CALL nr_layer_create_instance(const VkInstanceCreateInfo* ci,
                                                        const VkAllocationCallbacks* a, VkInstance* out) {
    VkLayerInstanceCreateInfo* chain_info = layer_chain_info(ci, VK_LAYER_LINK_INFO);
    if (!chain_info || !chain_info->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;
    const PFN_vkGetInstanceProcAddr next_gipa = chain_info->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    if (!next_gipa) return VK_ERROR_INITIALIZATION_FAILED;
    chain_info->u.pLayerInfo = chain_info->u.pLayerInfo->pNext;
    const auto next_ci = reinterpret_cast<PFN_vkCreateInstance>(next_gipa(VK_NULL_HANDLE, "vkCreateInstance"));
    if (!next_ci) return VK_ERROR_INITIALIZATION_FAILED;

    g_vk_standalone.store(true, std::memory_order_release);
    InitializeASI();
    hook_device_creation();
    hook_present_beat();

    const VkResult r = next_ci(ci, a, out);
    if (r == VK_SUCCESS && out && *out) {
        const bool internal = nr::pe::bridge::creating_device() || is_internal_vk_app(ci);
        if (internal) {
            std::lock_guard<std::mutex> guard(g_devices_lock);
            g_internal_instances.insert(*out);
            g_internal_any.store(true, std::memory_order_release);
        } else {
            if (g_internal_any.load(std::memory_order_acquire)) {
                std::lock_guard<std::mutex> guard(g_devices_lock);
                g_internal_instances.erase(*out);
            }
            nr::pe::vkdevice::note_instance(*out, ci);
        }
        std::lock_guard<std::mutex> guard(g_layer_instances_lock);
        g_layer_instances[*out] = next_gipa;
        if (!internal) g_layer_last_instance = *out;
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL nr_layer_destroy_instance(VkInstance instance, const VkAllocationCallbacks* a) {
    PFN_vkGetInstanceProcAddr next_gipa = nullptr;
    std::vector<VkInstance> candidates;
    {
        std::lock_guard<std::mutex> guard(g_layer_instances_lock);
        if (const auto it = g_layer_instances.find(instance); it != g_layer_instances.end()) {
            next_gipa = it->second;
            g_layer_instances.erase(it);
        }
        if (g_layer_last_instance == instance) {
            g_layer_last_instance = VK_NULL_HANDLE;
            for (const auto& entry : g_layer_instances) candidates.push_back(entry.first);
        }
    }
    if (!candidates.empty()) {
        VkInstance replacement = VK_NULL_HANDLE;
        for (VkInstance cand : candidates) {
            if (!is_internal_vk_instance(cand)) {
                replacement = cand;
                break;
            }
        }
        if (replacement) {
            std::lock_guard<std::mutex> guard(g_layer_instances_lock);
            if (g_layer_last_instance == VK_NULL_HANDLE && g_layer_instances.count(replacement) != 0)
                g_layer_last_instance = replacement;
        }
    }
    if (!forget_internal_instance(instance)) forget_asi_instance(instance);
    if (next_gipa) {
        if (const auto next_di = reinterpret_cast<PFN_vkDestroyInstance>(next_gipa(instance, "vkDestroyInstance")))
            next_di(instance, a);
    }
}
}  // namespace

extern "C" __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL
vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* v);

extern "C" __declspec(dllexport) VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
NR_Layer_GetInstanceProcAddr(VkInstance instance, const char* name) {
    if (name) {
        if (!std::strcmp(name, "vkGetInstanceProcAddr"))
            return reinterpret_cast<PFN_vkVoidFunction>(&NR_Layer_GetInstanceProcAddr);
        if (!std::strcmp(name, "vkCreateInstance"))
            return reinterpret_cast<PFN_vkVoidFunction>(&nr_layer_create_instance);
        if (!std::strcmp(name, "vkDestroyInstance"))
            return reinterpret_cast<PFN_vkVoidFunction>(&nr_layer_destroy_instance);
        if (!std::strcmp(name, "vkNegotiateLoaderLayerInterfaceVersion"))
            return reinterpret_cast<PFN_vkVoidFunction>(&vkNegotiateLoaderLayerInterfaceVersion);
    }
    if (!instance) return nullptr;
    PFN_vkGetInstanceProcAddr next_gipa = nullptr;
    {
        std::lock_guard<std::mutex> guard(g_layer_instances_lock);
        if (const auto it = g_layer_instances.find(instance); it != g_layer_instances.end()) next_gipa = it->second;
    }
    if (!next_gipa) return nullptr;
    const PFN_vkVoidFunction f = next_gipa(instance, name);
    if (is_internal_vk_instance(instance)) {
        if (f && name && !std::strcmp(name, "vkCreateDevice")) {
            if (is_own_create_device(f)) return f;
            {
                std::lock_guard<std::mutex> guard(g_devices_lock);
                g_internal_create_device_procs[instance] = reinterpret_cast<PFN_vkCreateDevice>(f);
            }
            return reinterpret_cast<PFN_vkVoidFunction>(&hk_internal_create_device);
        }
        return f;
    }
    if (f && name && !std::strcmp(name, "vkCreateDevice")) {
        if (is_own_create_device(f)) return f;
        g_layer_next_create_device.store(reinterpret_cast<PFN_vkCreateDevice>(f), std::memory_order_release);
        g_layer_create_instance.store(instance, std::memory_order_relaxed);
        return reinterpret_cast<PFN_vkVoidFunction>(&hk_layer_create_device);
    }
    if (f && name && !std::strcmp(name, "vkCreateWin32SurfaceKHR")) {
        if (f == reinterpret_cast<PFN_vkVoidFunction>(&hk_layer_create_win32_surface) ||
            f == reinterpret_cast<PFN_vkVoidFunction>(&hk_gipa_create_win32_surface))
            return f;
        {
            std::lock_guard<std::mutex> guard(g_surfaces_lock);
            g_layer_create_win32_surface_procs[instance] = reinterpret_cast<PFN_vkCreateWin32SurfaceKHR>(f);
        }
        return reinterpret_cast<PFN_vkVoidFunction>(&hk_layer_create_win32_surface);
    }
    if (f && name && !std::strcmp(name, "vkDestroySurfaceKHR")) {
        if (f == reinterpret_cast<PFN_vkVoidFunction>(&hk_layer_destroy_surface) ||
            f == reinterpret_cast<PFN_vkVoidFunction>(&hk_gipa_destroy_surface))
            return f;
        {
            std::lock_guard<std::mutex> guard(g_surfaces_lock);
            g_layer_destroy_surface_procs[instance] = reinterpret_cast<PFN_vkDestroySurfaceKHR>(f);
        }
        return reinterpret_cast<PFN_vkVoidFunction>(&hk_layer_destroy_surface);
    }
    return f;
}

extern "C" __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL
vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* v) {
    if (!v || v->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT) return VK_ERROR_INITIALIZATION_FAILED;
    if (v->loaderLayerInterfaceVersion > CURRENT_LOADER_LAYER_INTERFACE_VERSION)
        v->loaderLayerInterfaceVersion = CURRENT_LOADER_LAYER_INTERFACE_VERSION;
    v->pfnGetInstanceProcAddr = &NR_Layer_GetInstanceProcAddr;
    v->pfnGetDeviceProcAddr = nullptr;
    v->pfnGetPhysicalDeviceProcAddr = nullptr;
    return VK_SUCCESS;
}

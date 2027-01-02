// See nr_pe_menu.hpp.
#include "nr_path_win.hpp"
#include "nr_vk_receipts.hpp"
#include "nr_number.hpp"
#include "nr_pe_menu.hpp"
#include "nr_stack_guard.hpp"
#include "nr_swapchain_arbiter.hpp"
#include "nr_pe_d3d12split.hpp"
#include "mingw_d3d12_compat.h"
#include "nr_control_shared.hpp"
#include "nr_ini_network.hpp"
#include "nr_control_pages.hpp"
#include "nr_control_ui.hpp"
#include "nr_ini_edit.hpp"
#include "nr_wilsjo2_keys.hpp"
#include "nr_menu_font.hpp"   // Inter, embedded by linux/build/build_asi.sh (embed_font.py)
#include "nr_pe_config.hpp"
#include "nr_dlssnr_model.hpp"
#include "nr_asi_wilsjo2.hpp"
#include "nr_wilsjo2.hpp"
#include "nr_pe_control.hpp"
#include "nr_pe_log.hpp"
#include "nr_vram_ledger.hpp"

#include "MinHook.h"
#include "nr_hud_method_hook.hpp"
#include "imgui.h"
#include "imgui_internal.h"   // (tests: GetItemFlags, NR_CONTROL_CLICKS)
#include "imgui_impl_dx11.h"
#include "imgui_impl_dx12.h"
#include "imgui_impl_vulkan.h"
#include "nr_theme_ember.hpp"
#include "menu_compose_vert.h"
#include "menu_compose_frag.h"
#include "nr_pe_vkdevice.hpp"

#include <windows.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <array>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

// The ImGui D3D backends compile their shaders with D3DCompile; so do we. Resolved from d3dcompiler_47.dll on first
// use, so the DLL imports no shader compiler at load.
extern "C" HRESULT WINAPI D3DCompile(LPCVOID data, SIZE_T size, LPCSTR name, const D3D_SHADER_MACRO* defines,
                                     ID3DInclude* include, LPCSTR entry, LPCSTR target, UINT flags1, UINT flags2,
                                     ID3DBlob** code, ID3DBlob** errors) {
    using Fn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT,
                                UINT, ID3DBlob**, ID3DBlob**);
    static const Fn fn = [] {
        HMODULE m = LoadLibraryW(L"d3dcompiler_47.dll");
        return m ? reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(m, "D3DCompile"))) : nullptr;
    }();
    if (!fn) return E_NOTIMPL;
    return fn(data, size, name, defines, include, entry, target, flags1, flags2, code, errors);
}
// The D3D12 and DXGI entry points the menu (and ImGui's D3D12 backend, in its multi-viewport code, not used) name,
// taken from the modules already in the process when called: imported, they would load d3d12.dll from OptiScaler's
// DllMain (this module is loaded there) and bind dxgi.dll to OptiScaler itself (it is the game's dxgi.dll).
extern "C" HRESULT WINAPI D3D12SerializeRootSignature(const D3D12_ROOT_SIGNATURE_DESC* desc, D3D_ROOT_SIGNATURE_VERSION version,
                                                      ID3DBlob** blob, ID3DBlob** errors) {
    using Fn = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
    HMODULE m = GetModuleHandleW(L"d3d12.dll");
    const Fn fn = m ? reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(m, "D3D12SerializeRootSignature"))) : nullptr;
    return fn ? fn(desc, version, blob, errors) : E_NOTIMPL;
}
extern "C" HRESULT WINAPI CreateDXGIFactory1(REFIID riid, void** factory) {
    using Fn = HRESULT(WINAPI*)(REFIID, void**);
    HMODULE m = GetModuleHandleW(L"dxgi.dll");
    const Fn fn = m ? reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(m, "CreateDXGIFactory1"))) : nullptr;
    return fn ? fn(riid, factory) : E_NOTIMPL;
}
// The vendored Win32 backend's module handle (mingw_d3d12_compat.h); that backend is not linked here.
HMODULE dllModule = nullptr;

namespace nr::pe::menu {
namespace {
std::atomic<void (*)()> g_extra_diagnostics{nullptr};   // set_extra_diagnostics
std::atomic<void (*)()> g_extra_network{nullptr};       // set_extra_network
using nr::lang::tr;
using nr::lang::tr_text;

void say(const std::string& s) { log("[nr] NR Control: %s", s.c_str()); }

template <class T> void release(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

nr::control::Shared* shared() { return nr::pe::control::page(); }

// The menus' language files (nr_lang.hpp)
std::string lang_folder() { return std::string(nr::pe::module_folder()) + "\\dlssnr-amd\\lang"; }

// dlssnr-amd.ini edited in place, a key table's values by section, the chain's global keys: nr_ini_edit.hpp (shared with
// the ReShade add-on's layer page)
using nr::ini_edit::Ini;
using nr::ini_edit::KeyValues;
using nr::ini_edit::chain_global;

// NR_CONTROL_AT=<n>: NR_CONTROL_SET, NR_CONTROL_SHOT and NR_CONTROL_DUMP wait until the menu has been drawn n times.
uint64_t control_at() {
    const char* e = std::getenv("NR_CONTROL_AT");
    return e ? std::strtoull(e, nullptr, 10) : 0;
}
uint64_t g_drawn = 0;   // frames the menu was drawn in
// NR_CONTROL_TRACE=1 (tests): every Present's menu outcome in the log - drawn (ImGui's vertex and list counts) or why not
void trace(const char* what, int vertices = -1, int lists = -1) {
    static const bool on = [] { const char* e = std::getenv("NR_CONTROL_TRACE"); return e && e[0] == '1'; }();
    if (!on) return;
    char t[160];
    std::snprintf(t, sizeof t, "menu trace: drawn %llu %s vertices %d lists %d", static_cast<unsigned long long>(g_drawn),
                  what, vertices, lists);
    say(t);
}
void trace_drawn() {
    const ImDrawData* d = ImGui::GetDrawData();
    trace("drawn", d ? d->TotalVtxCount : -1, d ? d->CmdListsCount : -1);
}

// NR_CONTROL_CLICKS=<menu frame>:<item>;... (tests): a left click on an item by its name, where it was drawn on the last
// frame (nr_control_ui.hpp test_mark: a key's name, "<key>=<value>" for a list's value, "AntiLatency.Enabled",
// "NeuralRendering", "page=<n>", "layer=<n>"; "a|b": the first of them drawn), pressed three frames in place of the
// game's mouse; each in the log, with "(greyed)" when the item was disabled
struct TestClicks {
    struct Mark { float x = 0, y = 0; bool greyed = false; uint64_t frame = ~0ull; };
    std::map<std::string, Mark> marks;
    std::vector<std::pair<uint64_t, std::string>> plan;
    size_t next = 0;
    int held = -1;   // frames the press has left (-1: none)
    float x = 0, y = 0;
    TestClicks() {
        const char* e = std::getenv("NR_CONTROL_CLICKS");
        const std::string s = e ? e : "";
        for (size_t p = 0; p < s.size();) {
            size_t q = s.find(';', p);
            if (q == std::string::npos) q = s.size();
            const std::string item = s.substr(p, q - p);
            if (const size_t c = item.find(':'); c != std::string::npos)
                plan.push_back({std::strtoull(item.c_str(), nullptr, 10), item.substr(c + 1)});
            p = q + 1;
        }
        if (!plan.empty()) nr::control_ui::test_mark_hook() = &TestClicks::mark;
    }
    static void mark(const char* key, int value, const char* section);
    // the mouse of this frame: the press in place of the game's while one runs
    bool mouse(float& mx, float& my, bool& left) {
        if (held < 0 && next < plan.size() && g_drawn >= plan[next].first) {
            const std::string want = plan[next++].second;
            const Mark* m = nullptr;
            std::string name;
            for (size_t p = 0; p <= want.size();) {
                size_t q = want.find('|', p);
                if (q == std::string::npos) q = want.size();
                const auto it = marks.find(want.substr(p, q - p));
                if (!m && it != marks.end() && it->second.frame + 1 == g_drawn) { m = &it->second; name = it->first; }
                p = q + 1;
            }
            char t[240];
            if (m) {
                x = m->x; y = m->y; held = 3;
                std::snprintf(t, sizeof t, "NR_CONTROL_CLICKS at menu frame %llu: %s at %.0f, %.0f%s",
                              static_cast<unsigned long long>(g_drawn), name.c_str(), double(x), double(y), m->greyed ? " (greyed)" : "");
            } else {
                std::snprintf(t, sizeof t, "NR_CONTROL_CLICKS at menu frame %llu: %s not drawn on the last frame - no click",
                              static_cast<unsigned long long>(g_drawn), want.c_str());
            }
            say(t);
        }
        if (held < 0) return false;
        mx = x; my = y; left = held > 0; --held;
        return true;
    }
};
TestClicks g_clicks;
void TestClicks::mark(const char* key, int value, const char* section) {
    std::string n = section ? std::string(section) + "." + key : std::string(key);
    if (value >= 0) n += "=" + std::to_string(value);
    Mark& m = g_clicks.marks[n];
    const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
    m.x = .5f * (a.x + b.x); m.y = .5f * (a.y + b.y);
    m.greyed = (ImGui::GetItemFlags() & ImGuiItemFlags_Disabled) != 0;
    m.frame = g_drawn;
}

bool open_at_start() {
    const char* e = std::getenv("NR_CONTROL_OPEN");
    return e && e[0] == '1';
}

// ---- input: the game window's keyboard and mouse as the DLL reads them (nr_pe_control.cpp) ----
struct Input {
    bool open = open_at_start();
    int open_vk = 0x23, open_mods = 0;   // the key that opens and closes NR Control ([NRControl] MenuKey, End)
    uint32_t keys_before[8]{};
    int32_t wheel_seen = 0;
    uint32_t chars_seen = 0;
    bool primed = false;
    static ImGuiKey key_of(unsigned vk) {
        if (vk >= 'A' && vk <= 'Z') return ImGuiKey(ImGuiKey_A + int(vk - 'A'));
        if (vk >= '0' && vk <= '9') return ImGuiKey(ImGuiKey_0 + int(vk - '0'));
        if (vk >= 0x70 && vk <= 0x87) return ImGuiKey(ImGuiKey_F1 + int(vk - 0x70));   // F1-F24 (a hotkey taking its key)
        switch (vk) {
            case 0x13: return ImGuiKey_Pause; case 0x91: return ImGuiKey_ScrollLock;
            case 0x08: return ImGuiKey_Backspace; case 0x09: return ImGuiKey_Tab; case 0x0D: return ImGuiKey_Enter;
            case 0x1B: return ImGuiKey_Escape; case 0x20: return ImGuiKey_Space; case 0x21: return ImGuiKey_PageUp;
            case 0x22: return ImGuiKey_PageDown; case 0x23: return ImGuiKey_End; case 0x24: return ImGuiKey_Home;
            case 0x25: return ImGuiKey_LeftArrow; case 0x26: return ImGuiKey_UpArrow; case 0x27: return ImGuiKey_RightArrow;
            case 0x28: return ImGuiKey_DownArrow; case 0x2D: return ImGuiKey_Insert; case 0x2E: return ImGuiKey_Delete;
            case 0xA0: return ImGuiKey_LeftShift; case 0xA1: return ImGuiKey_RightShift;
            case 0xA2: return ImGuiKey_LeftCtrl; case 0xA3: return ImGuiKey_RightCtrl;
            case 0xA4: return ImGuiKey_LeftAlt; case 0xA5: return ImGuiKey_RightAlt;
            default: return ImGuiKey_None;
        }
    }
    // MenuKey (End) opens and closes, Esc closes; the rest goes to ImGui while open - every key while a hotkey takes
    // its key (nr_control_pages.hpp key_capture). `width` x `height`: the back buffer.
    void update(ImGuiIO& io, uint32_t width, uint32_t height) {
        auto* s = shared();
        s->wayland = 1;
        auto down = [&](unsigned vk) { return (s->keys[vk / 32] >> (vk % 32)) & 1u; };
        auto was = [&](unsigned vk) { return (keys_before[vk / 32] >> (vk % 32)) & 1u; };
        // a press of `vk` since the last look, taken (also one that went down and up between two drawn frames)
        auto pressed = [&](unsigned vk) {
            const LONG bit = LONG(1u << (vk % 32));
            return (InterlockedAnd(reinterpret_cast<volatile LONG*>(&s->pressed[vk / 32]), ~bit) & bit) != 0;
        };
        if (!primed) {   // what was already held or typed before the first look is not input to the menu
            std::memcpy(keys_before, s->keys, sizeof keys_before);
            wheel_seen = s->wheel;
            chars_seen = s->chars_written;
            for (auto& w : s->pressed) InterlockedExchange(reinterpret_cast<volatile LONG*>(&w), 0);   // (nor its presses)
            primed = true;
        }
        // the menu's key with its modifiers held (not while a field takes typing: a letter key would close the menu)
        const bool taking = open && nr::control_ui::capturing_key();
        const bool mods_held = (!(open_mods & MOD_CONTROL) || down(0x11)) && (!(open_mods & MOD_SHIFT) || down(0x10)) &&
                               (!(open_mods & MOD_ALT) || down(0x12));
        bool toggled = false;
        // (the press alone, not also the change since the last frame: one press, one toggle)
        const bool open_hit = open_vk && pressed(unsigned(open_vk));
        const bool esc_hit = pressed(0x1B);
        if (open_hit && mods_held && !(open && io.WantTextInput) && !taking) {
            open = !open;
            toggled = true;
            log("[nr] NR Control: MenuKey requested the menu %s", open ? "open" : "closed");
        } else if (open_hit) {
            static bool blocked_said = false;
            if (!blocked_said) {
                blocked_said = true;
                log("[nr] NR Control: MenuKey (vk=0x%02X, mods=0x%X) ignored (mods_held=%d, want_text=%d, taking=%d)",
                    open_vk, open_mods, mods_held ? 1 : 0, (open && io.WantTextInput) ? 1 : 0, taking ? 1 : 0);
            }
        }
        if (open && esc_hit && !io.WantTextInput && !taking) open = false;   // Esc
        s->menu_open = open ? 1 : 0;
        // the game hid its cursor (mouse look): the menu draws one
        io.MouseDrawCursor = open && !s->cursor_shown;
        if (open) {
            const float sx = s->client_w ? float(width) / float(s->client_w) : 1.f;
            const float sy = s->client_h ? float(height) / float(s->client_h) : 1.f;
            float mx = float(s->mouse_x) * sx, my = float(s->mouse_y) * sy;
            bool test_left = false;
            const bool test = g_clicks.mouse(mx, my, test_left);   // (tests: NR_CONTROL_CLICKS)
            io.AddMousePosEvent(mx, my);
            for (int b = 0; b < 3; ++b) io.AddMouseButtonEvent(b, test ? b == 0 && test_left : ((s->buttons >> b) & 1u) != 0);
            const int32_t wheel = s->wheel;
            if (wheel != wheel_seen) io.AddMouseWheelEvent(0.f, float(wheel - wheel_seen) / 120.f);
            // The press that opened the menu is not ImGui's: End is its keyboard navigation's "scroll to the bottom"
            for (unsigned vk = 8; vk < 256; ++vk)
                if (down(vk) != was(vk) && !(toggled && vk == unsigned(open_vk)))
                    if (ImGuiKey k = key_of(vk); k != ImGuiKey_None) io.AddKeyEvent(k, down(vk) != 0);
            io.AddKeyEvent(ImGuiMod_Ctrl, down(0x11) != 0);
            io.AddKeyEvent(ImGuiMod_Shift, down(0x10) != 0);
            io.AddKeyEvent(ImGuiMod_Alt, down(0x12) != 0);
            for (uint32_t c = chars_seen; c != s->chars_written; ++c) io.AddInputCharacter(s->chars[c % 64]);
        }
        wheel_seen = s->wheel;
        chars_seen = s->chars_written;
        std::memcpy(keys_before, s->keys, sizeof keys_before);
    }
    void close() {
        open = false;
        shared()->menu_open = 0;
    }
};
Input g_input;   // one menu for the process, whichever swap chain shows it
std::string g_api_name;   // the API of the swap chain the menu was last drawn on (its header line; under the draw lock)

// ---- the NR chain on this route (nr_control_pages.hpp ChainEditor): layers before or after the upscaler or at Present;
// a file without [LayerN] is one layer, as the .asi reads it: wilsjo2 with [RenoDX] Enabled = 0 given, else RenoDX
using nr::control_ui::chain_rows;
using nr::control_ui::draw_layer_status;
using nr::control_ui::draw_vram;
const nr::control_ui::ChainRoute kAsiChain = [] {
    nr::control_ui::ChainRoute r;
    r.chain_help = NR_N("Each layer is an NR pass of its own: its processing (RenoDX or wilsjo2), its network ([Network] "
                   "Model, or one of its own), where it runs, and its own settings (click its name: its page). Layers at one place run "
                   "in layer order; before the upscaler, then after it, then at Present. Each layer costs a network "
                   "run, and a layer with another network or size its own memory.");
    r.wilsjo2_about = NR_N("The OptiScaler-NR fork's processing around the network, ported.");
    r.wilsjo2_table = nr::wilsjo2_keys::kKeys;
    r.wilsjo2_count = nr::wilsjo2_keys::kCount;
    r.passes_help = NR_N("Passes. Model passes a frame, 1-3 (up to 30 with Unlock passes); each costs one more network "
                    "run. Only the last pass's answer is composed onto the frame.");
    r.pass_same_help = NR_N("On: pass 1's settings, with the local tone at 0 (the fork's rule for later passes). Off: "
                       "this pass's own settings below.");
    r.legacy_row = [](const Ini& ini) {
        nr::control_ui::ChainRow r;
        r.number = 1;
        const bool wilsjo2 = ini.get("RenoDX", "Enabled", "") == "0";
        r.processing = wilsjo2 ? "wilsjo2" : "RenoDX";
        const std::string hp = ini.get("RenoDX", "NRHookPoint", "2");
        const std::string rb = ini.get("wilsjo2", "RunBeforeSR", "auto");
        r.placement = wilsjo2 ? (rb == "1" || rb == "true" ? "before" : rb == "0" || rb == "false" ? "after" : "present")
                              : hp == "1" ? "before" : hp == "0" ? "after" : "present";
        return r;
    };
    r.legacy_source = [](const Ini& ini, const nr::control_ui::ChainRow& row) {
        return std::make_pair(&ini, std::string(row.processing == "wilsjo2" ? "wilsjo2" : "RenoDX"));
    };
    // The first change of a file without [LayerN] writes its one layer as [Layer1], its settings copied over
    r.materialize = [legacy_row = r.legacy_row](Ini& ini) {
        const nr::control_ui::ChainRow r = legacy_row(ini);
        const std::string sec = "Layer1";
        ini.set(sec, "Enabled", "1");
        ini.set(sec, "Processing", r.processing);
        ini.set(sec, "Placement", r.placement);
        if (r.processing == "RenoDX") {
            for (const auto& [k, v] : ini.keys("RenoDX"))
                if (!chain_global(k)) ini.set(sec, k, v);
        } else {
            for (const auto& [k, v] : ini.keys("wilsjo2")) {
                std::string lk = k;
                for (char& c : lk) c = char(std::tolower(static_cast<unsigned char>(c)));
                if (lk != "runbeforesr") ini.set(sec, k, v);
            }
        }
        say("the one layer of [RenoDX] / [wilsjo2] written as [Layer1]");
    };
    r.renodx_route = [](const std::string& placement) {
        return placement == "present" ? nr::control_ui::Route::kOptiScalerPresent : nr::control_ui::Route::kOptiScaler;
    };
    return r;
}();

// ---- the menu's content: the same as the Linux layer's ----
thread_local bool t_same_frame = false;   // this present's game frame had the per-frame bookkeeping already
// The game's own Present (draw_game) last seen, and whether a game frame began there since NR Control was last drawn at
// the system's Present: frame generation shows two or more frames a game frame, and the bookkeeping (layers not run on
// this presented frame, the spatial outlines) is done once a game frame - else the layer rows flicker.
std::atomic<ULONGLONG> g_game_present_ms{0};
std::atomic<bool> g_game_frame_new{false};

struct Menu {
    ImGuiContext* context{};
    std::chrono::steady_clock::time_point previous = std::chrono::steady_clock::now();
    Ini ini{nr::u8::path(nr::u8::ini_file(nr::pe::module_folder()))};
    KeyValues renodx;            // [RenoDX]: NR on / off and the screenshot keys (all layers)
    // the NR chain's list and the selected layer's page (nr_control_pages.hpp); the selected layer's number at start:
    // NR_CONTROL_LAYER=<n>, for tests
    nr::control_ui::ChainEditor chain{ini, kAsiChain, [] { const char* e = std::getenv("NR_CONTROL_LAYER"); return e ? std::atoi(e) : 0; }()};
    int64_t loaded = -1;

    Menu() {
        context = ImGui::CreateContext();
        ImGui::SetCurrentContext(context);
        auto& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.LogFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
        io.ConfigDebugHighlightIdConflicts = false;   // a developer aid, not a player's message
        apply_style(1.f, theme());
    }

    static ImVec4 rgb(uint32_t hex, float a = 1.f) {
        return {float((hex >> 16) & 255) / 255.f, float((hex >> 8) & 255) / 255.f, float(hex & 255) / 255.f, a};
    }
    // NR Control's colour presets ([NRControl] Theme): 0-5 mix an accent into OptiScaler's dark palette, 6 is Ember Noir.
    static constexpr int kThemes = 7;
    static constexpr const char* kThemeNames[kThemes] = {NR_N("Blue"), NR_N("Teal"), NR_N("Violet"), NR_N("Amber"), NR_N("Crimson"),
                                                         NR_N("Graphite"), NR_N("Ember Noir")};
    static ImVec4 theme_accent(int theme) {
        static const ImVec4 accents[kThemes] = {
            {0.00f, 0.40f, 0.77f, 1.f},   // blue (OptiScaler's)
            {0.08f, 0.62f, 0.58f, 1.f},   // teal
            {0.52f, 0.36f, 0.86f, 1.f},   // violet
            {0.86f, 0.56f, 0.10f, 1.f},   // amber
            {0.80f, 0.20f, 0.26f, 1.f},   // crimson
            {0.50f, 0.54f, 0.60f, 1.f},   // graphite
            {0.910f, 0.204f, 0.180f, 1.f}};  // Ember Noir
        return accents[std::clamp(theme, 0, kThemes - 1)];
    }
    static void apply_style(float scale, int theme = 0) {
        if (theme == 6) { nr::ember::ApplyStyle(scale); return; }
        // Built the way OptiScaler's menu builds its dark theme (menu_common.cpp: near-black panels, one accent mixed in at
        // fixed strengths, 2 px rounding, 1 px borders, compact spacing. The accent: [NRControl] Theme, one of
        // kThemeNames (0: OptiScaler's blue).
        const ImVec4 accent = theme_accent(theme);
        const auto mix = [](const ImVec4& a, const ImVec4& b, float t, float alpha = 1.f) {
            return ImVec4(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, alpha);
        };
        const ImVec4 bg_dark(0.09f, 0.09f, 0.10f, 1.f), bg_mid(0.11f, 0.11f, 0.12f, 1.f), bg_light(0.14f, 0.14f, 0.15f, 1.f);
        const ImVec4 black(0.f, 0.f, 0.f, 1.f), text(0.90f, 0.93f, 0.95f, 1.f), dim(0.54f, 0.58f, 0.62f, 1.f);
        const ImVec4 border(0.24f, 0.24f, 0.26f, 1.f);
        const auto tint = [&](const ImVec4& base, float strength = 1.f, float alpha = 1.f) {
            return mix(base, black, 0.12f * strength, alpha);
        };
        const auto soft = [&](float a = 1.f) { return mix(bg_dark, accent, 0.32f, a); };
        const auto med = [&](float a = 1.f) { return mix(bg_dark, accent, 0.55f, a); };
        const auto strong = [&](float a = 1.f) { return ImVec4(accent.x, accent.y, accent.z, a); };
        const ImVec4 readable = mix(accent, ImVec4(1.f, 1.f, 1.f, 1.f), 0.25f);
        ImGuiStyle st;
        ImGui::StyleColorsDark(&st);
        st.WindowRounding = 2; st.ChildRounding = 2; st.FrameRounding = 2; st.PopupRounding = 2;
        st.ScrollbarRounding = 2; st.GrabRounding = 2; st.TabRounding = 2;
        st.WindowBorderSize = 1; st.ChildBorderSize = 1; st.PopupBorderSize = 1; st.FrameBorderSize = 0;
        st.ScrollbarSize = 10; st.GrabMinSize = 10; st.SeparatorTextBorderSize = 1;
        st.WindowPadding = {8, 8}; st.FramePadding = {6, 3}; st.ItemSpacing = {8, 5}; st.ItemInnerSpacing = {6, 4};
        st.WindowTitleAlign = {0.0f, 0.5f};
        ImVec4* c = st.Colors;
        c[ImGuiCol_Text] = text;
        c[ImGuiCol_TextDisabled] = dim;
        c[ImGuiCol_WindowBg] = tint(bg_dark, 1.f, 0.93f);
        c[ImGuiCol_ChildBg] = tint(bg_mid, 1.1f, 0.35f);
        c[ImGuiCol_PopupBg] = tint(bg_dark, 1.f, 0.98f);
        c[ImGuiCol_Border] = border;
        c[ImGuiCol_BorderShadow] = {0, 0, 0, 0};
        c[ImGuiCol_FrameBg] = tint(bg_light, 0.5f, 0.6f);
        c[ImGuiCol_FrameBgHovered] = mix(bg_light, accent, 0.18f);
        c[ImGuiCol_FrameBgActive] = mix(bg_light, accent, 0.28f);
        c[ImGuiCol_TitleBg] = soft(0.85f);
        c[ImGuiCol_TitleBgActive] = mix(soft(), accent, 0.16f);
        c[ImGuiCol_TitleBgCollapsed] = soft(0.75f);
        c[ImGuiCol_ScrollbarBg] = tint(bg_dark, 0.6f, 0.4f);
        c[ImGuiCol_ScrollbarGrab] = soft();
        c[ImGuiCol_ScrollbarGrabHovered] = med();
        c[ImGuiCol_ScrollbarGrabActive] = strong();
        c[ImGuiCol_CheckMark] = readable;
        c[ImGuiCol_SliderGrab] = med();
        c[ImGuiCol_SliderGrabActive] = readable;
        c[ImGuiCol_Button] = soft();
        c[ImGuiCol_ButtonHovered] = med();
        c[ImGuiCol_ButtonActive] = strong();
        c[ImGuiCol_Header] = soft(0.9f);
        c[ImGuiCol_HeaderHovered] = med(0.95f);
        c[ImGuiCol_HeaderActive] = strong();
        c[ImGuiCol_Separator] = border;
        c[ImGuiCol_SeparatorHovered] = med(0.85f);
        c[ImGuiCol_SeparatorActive] = strong();
        c[ImGuiCol_ResizeGrip] = soft(0.3f);
        c[ImGuiCol_ResizeGripHovered] = strong(0.7f);
        c[ImGuiCol_ResizeGripActive] = strong(0.95f);
        c[ImGuiCol_Tab] = tint(bg_dark, 0.6f);
        c[ImGuiCol_TabHovered] = med(0.85f);
        c[ImGuiCol_TabSelected] = med();
        c[ImGuiCol_TableHeaderBg] = tint(bg_mid, 0.8f, 0.6f);
        c[ImGuiCol_TableBorderStrong] = border;
        c[ImGuiCol_TableBorderLight] = soft();
        c[ImGuiCol_TableRowBg] = {0, 0, 0, 0};
        c[ImGuiCol_TableRowBgAlt] = {1, 1, 1, 0.03f};
        c[ImGuiCol_TextSelectedBg] = med(0.38f);
        c[ImGuiCol_NavCursor] = readable;
        c[ImGuiCol_PlotHistogram] = mix(accent, ImVec4(1, 1, 1, 1), 0.35f, 0.85f);
        st.ScaleAllSizes(scale);
        ImGui::GetStyle() = st;
    }
    static ImVec4 accent_of(int theme) {
        const ImVec4 a = theme_accent(theme);   // made readable on the dark panels
        return ImVec4(a.x + (1.f - a.x) * 0.25f, a.y + (1.f - a.y) * 0.25f, a.z + (1.f - a.z) * 0.25f, 1.f);
    }
    int theme() const {
        if (const char* e = std::getenv("NR_CONTROL_THEME")) return std::clamp(std::atoi(e), 0, kThemes - 1);   // tests
        return std::clamp(nr::parse_integer<int>(ini.get("NRControl", "Theme", "6"), 6), 0, kThemes - 1);
    }

    // NR Control's size: the font by the screen's height (17 px at 1080 lines) times [NRControl] MenuScale, every
    // spacing with it. True when the font was made again: the backend makes its font texture again at its next frame.
    float font_px = 0.f;
    float style_scale = 1.f;   // Menu size alone (the spacing; the text has TextScale on top)
    float window_scale = 0.f;  // the Menu size the window was last sized for
    ImVec2 window_size{};      // the window's size at the last frame
    int theme_now = -1;
    std::string font_key;   // the language's font and letters the font was last made with
    bool fonts_for(uint32_t height) {
        if (const int t = theme(); t != theme_now && font_px > 0.f) { theme_now = t; apply_style(style_scale, t); }
        float scale = nr::parse_float(ini.get("NRControl", "MenuScale", "1"), 1.0f);
        if (!(scale >= 0.5f && scale <= 3.f)) scale = 1.f;
        // [NRControl] TextScale: the text alone on top of that (the spacing stays the menu's)
        float text = nr::parse_float(ini.get("NRControl", "TextScale", "1"), 1.0f);
        if (!(text >= 0.75f && text <= 2.f)) text = 1.f;
        const float menu_px = std::clamp(std::round(float(height) / 1080.f * 17.f * scale), 12.f, 72.f);
        const float px = std::clamp(std::round(menu_px * text), 9.f, 144.f);
        const nr::lang::Table& lt = nr::lang::table();
        const std::string key = (lt.font.empty() ? std::string() : lt.name + "|" + lt.font + "|" + std::to_string(lt.letters.size())) +
                                "|" + std::to_string(menu_px);
        if (px == font_px && key == font_key) return false;
        font_px = px;
        font_key = key;
        auto& io = ImGui::GetIO();
        io.Fonts->Clear();
        ImFontConfig cfg;
        cfg.FontDataOwnedByAtlas = false;   // the embedded font stays ours
        cfg.OversampleH = 2;
        cfg.OversampleV = 1;
        io.Fonts->AddFontFromMemoryTTF(const_cast<unsigned char*>(kMenuFont), int(kMenuFontSize), px, &cfg);
        if (!lt.font.empty()) add_language_font(px);
        theme_now = theme();
        style_scale = menu_px / 17.f;
        apply_style(style_scale, theme_now);
        return true;
    }
    // The language file's @font merged into NR Control's for the letters of its translations (Inter has Latin, Greek and
    // Cyrillic only): the glyphs those texts use, so a CJK font adds only what the menu shows.
    std::vector<char> lang_font;
    ImVector<ImWchar> lang_ranges;
    void add_language_font(float px) {
        const nr::lang::Table& lt = nr::lang::table();
        std::string path = lt.font;
        if (path.size() < 2 || (path[1] != ':' && path[0] != '\\' && path[0] != '/')) path = lang_folder() + "\\" + path;
        lang_font.clear();
        if (FILE* f = nr::u8::fopen(path.c_str(), "rb")) {
            char buf[65536];
            for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) lang_font.insert(lang_font.end(), buf, buf + n);
            std::fclose(f);
        }
        if (lang_font.empty()) {
            log("[nr] NR Control: the language's font %s could not be read; its letters may not show", path.c_str());
            return;
        }
        ImFontGlyphRangesBuilder b;
        b.AddText(lt.letters.c_str());
        lang_ranges.clear();
        b.BuildRanges(&lang_ranges);
        ImFontConfig cfg;
        cfg.MergeMode = true;
        cfg.FontDataOwnedByAtlas = false;   // lang_font stays ours
        cfg.GlyphRanges = lang_ranges.Data;
        ImGui::GetIO().Fonts->AddFontFromMemoryTTF(lang_font.data(), int(lang_font.size()), px, &cfg);
        log("[nr] NR Control: language %s with the font %s", lt.name.c_str(), path.c_str());
    }
    ~Menu() { if (context) ImGui::DestroyContext(context); }

    // This frame's input; whether anything is to be drawn (the menu, or with the menu closed the OSD when it is due).
    // The caller has made `context` current.
    bool input(uint32_t width, uint32_t height) {
        ++shared()->menu_seq;
        ++shared()->dll_menu;   // the Vulkan layer's menu steps aside
        auto& io = ImGui::GetIO();
        const auto now = std::chrono::steady_clock::now();
        io.DeltaTime = std::clamp(std::chrono::duration<float>(now - previous).count(), .001f, .1f);
        previous = now;
        io.DisplaySize = {float(width), float(height)};
        menu_key();
        g_input.update(io, width, height);
        const bool osd = osd_due(now);   // also re-reads the file once a second (the marks with it)
        nr::lang::sync(lang_folder(), ini.get("NRControl", "Language", ""));   // (fonts_for makes the font for its letters)
        if (!t_same_frame) {   // a new game frame (g_game_frame_new)
            nr::pe::control::present_layers();
            nr::asi::wilsjo2_present_spatial();
        }
        read_marks(width, height);
        if (std::getenv("NR_SPATIAL_TRACE")) {
            static int previous = -1;
            if (previous != int(marks.outlines)) {
                previous = int(marks.outlines);
                nr::pe::log("[nr] spatial outlines: %s at presentation %u", previous ? "drawn" : "absent", shared()->menu_seq);
            }
        }
        osd_shown = osd;
        osd_only = !g_input.open && (osd || marks.any());
        return g_input.open || osd_only;
    }

    // [Network] OSD with the menu closed: while a switch builds, its progress, then the network now running for 3 s
    // (switch, the default); the running network all the time (always); nothing (off). The mode is read from the file
    // once a second.
    bool osd_only = false, osd_shown = false;
    int osd_mode = 1;
    // [Inspect]'s marks (nr_control_pages.hpp draw_inspect_marks), from the file with the OSD's mode
    nr::control_ui::InspectMarks marks;
    nr::pe::ChainFile marks_chain_file;
    nr::pe::ChainConfig marks_chain;
    void read_marks(uint32_t width, uint32_t height) {
        marks = nr::control_ui::inspect_marks(ini);
        const std::string v = ini.get("Inspect", "SpatialOutlines", "0");
        if (v != "1" && v != "true") return;
        marks_chain_file.poll(nr::u8::ini_file(nr::pe::module_folder()), marks_chain);
        const int chosen = std::max(1, marks_chain.inspect.layer);   // the final picture: the first layer's
        for (const nr::pe::LayerConfig& l : marks_chain.layers) {
            if (!l.enabled || std::max(l.number, 1) != chosen || l.processing != nr::pe::Processing::kWilsjo2) continue;
            // The layout recorded for this presented frame, including fallback and resize decisions.
            marks.outlines = nr::control_ui::spatial_rects(nr::asi::wilsjo2_spatial_layout(chosen), marks.centre, marks.work);
            break;
        }
    }
    uint32_t osd_want = ~0u, osd_running = ~0u;
    std::chrono::steady_clock::time_point osd_until{}, osd_read{};
    bool osd_due(std::chrono::steady_clock::time_point now) {
        if (now - osd_read > std::chrono::seconds(1)) {
            osd_read = now;
            if (ini.refresh()) loaded = -1;   // the menu loads the rest when it opens
            const std::string m = ini.get("Network", "OSD", "switch");
            osd_mode = m == "off" ? 0 : m == "always" ? 2 : m == "cost" ? 3 : 1;

        }
        const nr::control::Shared* s = shared();
        if (!s || !s->route || !s->net_known) return false;
        // The .asi's chain: the networks its layers run, together (the page's net_running is the last layer's)
        const uint32_t running = chain_rows(s) ? layer_networks(s) : s->net_running < nr::control::kNoNet ? s->net_running + 1u : ~0u;
        if (s->net_want != osd_want || (running != ~0u && running != osd_running)) {
            if (osd_want != ~0u && osd_running != ~0u && (s->net_want != osd_want || switched(osd_running, running)))
                osd_until = now + std::chrono::seconds(3);
            osd_want = s->net_want;
            if (running != ~0u) osd_running = running;
        }
        if (osd_mode != 0 && switching(s)) return true;   // a build's bar, the first one too (nothing has run yet)
        if (osd_mode == 0 || running == ~0u) return false;
        return osd_mode >= 2 || switching(s) || now < osd_until;
    }
    // The layers' running networks as one number (4 bits a layer by row; ~0u: none has run yet).
    static uint32_t layer_networks(const nr::control::Shared* s) {
        uint32_t v = 0;
        bool any = false;
        for (uint32_t i = 0; i < nr::control::kMaxLayers; ++i) {
            const auto& r = s->layers[i];
            if (!r.number || r.net >= nr::control::kNoNet) continue;
            v |= (r.net + 1u) << (4 * i);
            any = true;
        }
        return any ? v : ~0u;
    }
    // A network that changed under a layer (or the one instance); a layer that only started or went is no switch.
    static bool switched(uint32_t before, uint32_t after) {
        if (before == ~0u || after == ~0u) return false;
        for (int i = 0; i < 8; ++i) {
            const uint32_t a = (before >> (4 * i)) & 15u, b = (after >> (4 * i)) & 15u;
            if (a && b && a != b) return true;
        }
        return false;
    }
    static bool switching(const nr::control::Shared* s) { return nr::control_ui::osd_switching(s); }
    void draw_osd() {
        nr::control_ui::check_letters();   // (the OSD is drawn with the menu closed too)
        const nr::control::Shared* s = shared();
        nr::control_ui::osd_window("##nr-osd", 0, [&] { nr::control_ui::draw_osd_lines(s, osd_mode); });
    }

    // The menu's draw data (or the OSD's alone), after the backend's NewFrame.
    void build(uint32_t height) {
        if (osd_only) {
            auto& io = ImGui::GetIO();
            const bool cursor = io.MouseDrawCursor;
            io.MouseDrawCursor = false;
            ImGui::NewFrame();
            if (osd_shown) draw_osd();
            nr::control_ui::draw_inspect_marks(marks);
            ImGui::Render();
            io.MouseDrawCursor = cursor;
            return;
        }
        if (ini.refresh() || loaded < 0) { renodx.load(ini); loaded = loaded < 0 ? 1 : loaded + 1; }   // layer page reloads too
        // tests: NR_CONTROL_SET=<section.key=value,...> once at NR_CONTROL_AT; or a schedule of such groups,
        // "<draw>@<section.key=value,...>;<draw>@..." (each written once the menu has been drawn that often)
        static size_t set_next = 0;
        if (const char* e = std::getenv("NR_CONTROL_SET")) {
            std::vector<std::pair<uint64_t, std::string>> groups;
            {
                std::stringstream all(e);
                std::string g;
                while (std::getline(all, g, ';')) {
                    const auto at = g.find('@');
                    if (at == std::string::npos) groups.push_back({control_at(), g});
                    else groups.push_back({std::strtoull(g.substr(0, at).c_str(), nullptr, 10), g.substr(at + 1)});
                }
            }
            if (set_next < groups.size() && g_drawn >= groups[set_next].first) {
                const std::string& items = groups[set_next++].second;
                std::stringstream ss(items);
                std::string item;
                while (std::getline(ss, item, ',')) {
                    const auto dot = item.find('.'), eq = item.find('=');
                    if (dot != std::string::npos && eq != std::string::npos && dot < eq)
                        ini.set(item.substr(0, dot), item.substr(dot + 1, eq - dot - 1), item.substr(eq + 1));
                }
                ini.save();
                renodx.load(ini);
                say("NR_CONTROL_SET written at menu frame " + std::to_string(g_drawn) + ": " + items);
            }
        }
        static bool shot_done = false;
        if (const char* e = std::getenv("NR_CONTROL_SHOT"); e && e[0] == '1' && !shot_done && g_drawn >= control_at()) {
            shot_done = true;
            ++shared()->screenshot_request;
            say("NR_CONTROL_SHOT: the screenshot button pressed at menu frame " + std::to_string(g_drawn));
        }
        ImGui::NewFrame();
        // The window by Menu size alone, resized with it (Text size makes the text larger in the same window: lines
        // wrap, a table its columns no longer fit scrolls sideways in its page)
        const float u = style_scale;
        const ImVec2 ds = ImGui::GetIO().DisplaySize;
        ImGui::SetNextWindowPos({24 * u, 24 * u}, ImGuiCond_FirstUseEver);
        ImGui::SetNextWindowSize({std::min(1080.f * u, ds.x - 48.f), std::min(float(height) - 48.f, 760.f * u)},
                                 ImGuiCond_FirstUseEver);
        if (window_scale > 0.f && window_scale != u && window_size.x > 0.f) {
            const float r = u / window_scale;
            ImGui::SetNextWindowSize({std::min(window_size.x * r, ds.x - 48.f), std::min(window_size.y * r, ds.y - 48.f)},
                                     ImGuiCond_Always);
        }
        window_scale = u;
        bool open = true;
        char title[160];
        const nr::control::Shared* sh = shared();
        std::snprintf(title, sizeof title, "NR Control  -  dlssnr-amd.asi %.*s###NR Control",
                      sh ? int(strnlen(sh->asi_build, sizeof sh->asi_build)) : 0, sh ? sh->asi_build : "");
        if (ImGui::Begin(title, &open, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
            draw();
            window_size = ImGui::GetWindowSize();   // (not while collapsed: the title bar's)
        }
        ImGui::End();
        if (osd_shown) draw_osd();   // the OSD stays while the menu is open (it used to go with it)
        nr::control_ui::draw_inspect_marks(marks);
        ImGui::Render();
        if (!open) g_input.close();
        ini.save();
    }

    // NR on / off and the screenshot keys, NR Control's for every layer ([RenoDX], as the OptiScaler route keeps them)
    // [NRControl] MenuKey: the key that opens NR Control (End); empty: none (as the other keys); one that names no key
    // keeps End. Read from the file once a second while the menu is closed (it may be edited there), from the menu's
    // own copy while open (the Hotkeys section); said once a change.
    std::string menu_key_seen = "\x01";
    ULONGLONG menu_key_read = 0;
    void menu_key() {
        std::string text;
        if (g_input.open) {
            text = ini.get("NRControl", "MenuKey", "End");
        } else {
            const ULONGLONG now = GetTickCount64();
            if (menu_key_read && now - menu_key_read < 1000) return;
            menu_key_read = now;
            char v[64] = {};
            const std::string path = nr::u8::ini_file(nr::pe::module_folder());
            nr::u8::profile("NRControl", "MenuKey", "End", v, sizeof v, path.c_str());
            text = v;
        }
        if (text == menu_key_seen) return;
        menu_key_seen = text;
        int vk = 0, mods = 0;
        if (text.find_first_not_of(" \t") == std::string::npos) {
            log("[nr] NR Control: [NRControl] MenuKey is empty: no key opens the menu");
        } else if (!nr::pe::parse_key(text, &vk, &mods)) {
            vk = 0x23; mods = 0;
            log("[nr] NR Control: [NRControl] MenuKey '%s' names no key; End opens the menu", text.c_str());
        } else if (text != "End") {
            log("[nr] NR Control: %s opens the menu ([NRControl] MenuKey)", text.c_str());
        }
        g_input.open_vk = vk; g_input.open_mods = mods;
    }

    // The Hotkeys section: NR Control's own key, and OptiScaler's menu key as its OptiScaler.ini sets it ([Menu]
    // ShortcutKey, Insert), read once a second. Its frame-generation key (FGShortcutKey, End by default) is set to none
    // at install, so it is not listed.
    nr::control_ui::HotkeysMenu hotkeys;
    ULONGLONG hotkeys_read = 0;
    const nr::control_ui::HotkeysMenu& hotkeys_menu() {
        const ULONGLONG now = GetTickCount64();
        if (hotkeys_read && now - hotkeys_read < 1000) return hotkeys;
        hotkeys_read = now;
        hotkeys.menu_key = true;
        hotkeys.pass_opti_key = true;
        hotkeys.taken.clear();
        const std::string path = std::string(nr::pe::module_folder()) + "\\OptiScaler.ini";
        const auto opti_key = [&](const char* key, int def, const char* what) {
            char v[32] = {};
            nr::u8::profile("Menu", key, "auto", v, sizeof v, path.c_str());
            const std::string t = v;
            const int vk = t.empty() || t == "auto" ? def : int(std::strtol(t.c_str(), nullptr, 0));
            const std::string word = vk > 0 ? nr::control_ui::vk_word(vk) : std::string();
            if (!word.empty()) hotkeys.taken.push_back({word, what});
        };
        opti_key("ShortcutKey", 0x2D, tr("OptiScaler's menu"));
        return hotkeys;
    }

    void draw_globals(const nr::control::Shared* s) {
        nr::control_ui::draw_nr_switch(ini, renodx, [s] { if (s) ++const_cast<nr::control::Shared*>(s)->screenshot_request; },
                                       s && s->screenshot[0] ? std::string(s->screenshot) : std::string());
    }

    // NR Control itself: its size ([NRControl] MenuScale)
    // ---- Diagnostics: what NR did (its events, the last stop) and what it runs, in one text for a bug report
    // (nr_control_pages.hpp) ----
    std::string report_said;
    void copy_report(const nr::control::Shared* s) {
        const std::string text = nr::control_ui::report_text(s, "dlssnr-amd.asi", nr::u8::ini_file(nr::pe::module_folder()),
                                                             nr::pe::log_path());
        report_said = nr::control_ui::copy_report(text, nr::u8::writable_data(nr::pe::module_folder()) + "\\nr-report.txt");
    }
    void draw_diagnostics(const nr::control::Shared* s) {
        static const bool diag_test = [] { const char* e = std::getenv("NR_CONTROL_DIAG_OPEN"); return e && e[0] == '1'; }();
        if (diag_test) { ImGui::SetNextItemOpen(true); ImGui::SetScrollHereY(0.f); }   // tests: open, in view
        if (!nr::control_ui::section("Diagnostics")) return;
        nr::control_ui::draw_events();
        if (nr::control_ui::draw_key(renodx, nr::control_ui::key_index("NROutputRect"))) {
            renodx.store(ini); ini.save();
        }

        if (s && s->asi_build[0]) ImGui::TextDisabled("dlssnr-amd.asi %.*s", int(sizeof s->asi_build), s->asi_build);
        if (s && s->frame_gen[0]) ImGui::TextUnformatted(tr_text(std::string(s->frame_gen, strnlen(s->frame_gen, sizeof s->frame_gen))).c_str());   // ImGui takes a "%.*s" length as it is (no stop at the NUL)
        if (ImGui::Button(tr("Copy a report"))) copy_report(s);
        nr::control_ui::help("For a bug report: the layers as they run, their engine data, the video memory and its "
                             "residency, the events above, dlssnr-amd.ini and the last lines of dlssnr-amd.log, as text. "
                             "Copied to the clipboard and saved as dlssnr-amd\\nr-report.txt next to the game (in NR's "
                             "folder in Documents when the game's folder cannot be written). Nothing is sent anywhere.");
        if (!report_said.empty()) nr::control_ui::text_dim_wrapped("%s", report_said.c_str());
        nr::control_ui::draw_files_place(nr::pe::module_folder());
        nr::control_ui::draw_diag_package([s] { return diag_request(s); });
        ImGui::Separator();
        nr::control_ui::draw_session_stats();
        if (auto draw = g_extra_diagnostics.load()) draw();
    }
    // The diagnostic package's request (Diagnostics' button; tests: NR_CONTROL_DIAG_AT)
    static nr::pe::diag::Request diag_request(const nr::control::Shared* s) {
        nr::pe::diag::Request r;
        r.game = nr::u8::path(nr::pe::module_folder());
        r.log = nr::u8::path(nr::pe::log_path());
        r.report = nr::control_ui::report_text(s, "dlssnr-amd.asi", nr::u8::ini_file(nr::pe::module_folder()),
                                               nr::pe::log_path());
        r.gpu = nr::pe::vkdevice::gpu_name();
        r.driver = nr::pe::vkdevice::driver_name();
        r.request_shot = [s] { if (s) ++const_cast<nr::control::Shared*>(s)->screenshot_request; };
        return r;
    }

    void draw_menu_settings() {
        if (!nr::control_ui::section("NR Control")) return;
        static float pending = -1.f;
        float v = pending > 0.f ? pending : nr::parse_float(ini.get("NRControl", "MenuScale", "1"), 1.0f);
        if (!(v >= 0.5f && v <= 3.f)) v = 1.f;
        if (ImGui::SliderFloat(tr("Menu size"), &v, 0.75f, 2.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp)) pending = v;
        if (ImGui::IsItemDeactivatedAfterEdit() && pending > 0.f) {
            char t[16];
            std::snprintf(t, sizeof t, "%.2f", double(pending));
            ini.set("NRControl", "MenuScale", t);
            pending = -1.f;
        }
        nr::control_ui::help("[NRControl] MenuScale. The whole menu: its window, controls and text, on top of the size the "
                             "screen gives them (17 px text at 1080 lines). Taken when the slider is let go.");
        nr::control_ui::draw_text_size(ini);
        int t = std::clamp(nr::parse_integer<int>(ini.get("NRControl", "Theme", "6"), 6), 0, kThemes - 1);
        const char* themes[kThemes];
        for (int i = 0; i < kThemes; ++i) themes[i] = tr(kThemeNames[i]);
        if (ImGui::Combo(tr("Colours"), &t, themes, kThemes)) ini.set("NRControl", "Theme", std::to_string(t));
        if (t == 6) ImGui::TextDisabled("Theme UI: kushlna");
        nr::control_ui::draw_language(ini, lang_folder());
    }

    // The .asi's NR chain as it runs, the video memory: nr_control_pages.hpp

    // The pages of the sidebar (OptiScaler's menu's layout): the status, the chain and the selected layer, the settings
    // for every layer, the tools. NR_CONTROL_PAGE=<name> (tests) opens one.
    enum Page { kChain, kLayer, kNetwork, kPreprocess, kHudFix, kAntiLatency, kHotkeys, kScreenshot, kCompare, kDiagnostics,
                kMenu, kStatus, kPages };
    int page = [] {
        static const char* const names[] = {"chain", "layer", "network", "preprocess", "hudfix", "antilatency", "hotkeys",
                                            "screenshot", "compare", "diagnostics", "menu", "status"};
        const char* e = std::getenv("NR_CONTROL_PAGE");
        if (std::getenv("NR_CONTROL_HOTKEYS_OPEN")) return int(kHotkeys);
        for (int i = 0; e && i < kPages; ++i) if (!std::strcmp(e, names[i])) return i;
        return int(kChain);
    }();

    // What runs, as it ran last (the DLL's status)
    void draw_status_page(const nr::control::Shared* s) {
        if (!s || !s->route) {
            if (s && s->state[0]) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.72f, 0.3f, 1.0f));
                ImGui::TextWrapped("%s", tr_text(std::string(s->state, strnlen(s->state, sizeof s->state))).c_str());
                ImGui::PopStyleColor();
                ImGui::Spacing();
                ImGui::TextDisabled("%s", tr("See dlssnr-amd.log for details."));
                return;
            }
            ImGui::TextWrapped(tr("Waiting for the game's upscaler: DLSS, FSR or XeSS in the game's settings (OptiScaler's "
                               "own menu, for the upscaler and frame generation: Insert)."));
            return;
        }
        if (s->width) {
            const bool before = s->placement == 2 ||
                                (s->placement == 0 && s->render_width == s->width && s->render_height == s->height);
            const uint32_t ow = s->output_width ? s->output_width : before ? 0u : s->width;
            const uint32_t oh = s->output_width ? s->output_height : before ? 0u : s->height;
            (void)ow; (void)oh;   // (the sizes: on the NR switch's row)
            if (!chain_rows(s)) {
                const char* where = s->placement == 1 ? tr(" (after the upscaler)") : s->placement == 2 ? tr(" (before the upscaler)") : "";
                ImGui::Text(tr("NR on %ux%u%s, network %ux%u, %u pass%s"), s->width, s->height, where, s->nr_width,
                            s->nr_height, s->passes, s->passes == 1 ? "" : "es");
            }
        }
        if (chain_rows(s)) {
            draw_layer_status(s);
            nr::control_ui::draw_flapping();
            nr::control_ui::draw_missing_data(s->layers, nr::control::kMaxLayers, &ini);
        }
        else ImGui::TextDisabled(tr(chain.many() ? "No layer is on (the NR chain page): NR does not run."
                                                 : "NR is off (Enabled on the NR settings page): NR does not run."));
        if (s->net_running < nr::control::kNoNet && !chain_rows(s)) ImGui::Text(tr("Network: %s"), nr::control_ui::net_name(int(s->net_running)));
        if (s->building) {   // the build's progress, as the OSD and the ReShade route's page show it
            ImGui::Text(tr("Building %s"), s->building_net < nr::control::kNoNet ? nr::control_ui::net_name(int(s->building_net)) : tr("the network"));
            char phase[sizeof s->build_phase + 1] = {};
            std::memcpy(phase, s->build_phase, sizeof s->build_phase);   // (the page may not end it)
            ImGui::ProgressBar(std::clamp(s->build_progress, 0.f, 1.f), ImVec2(-1.0f, 0.0f), phase);
        }
        if (s->state[0]) ImGui::TextWrapped("%s", tr_text(std::string(s->state, strnlen(s->state, sizeof s->state))).c_str());
        if (s->frame_gen[0]) ImGui::TextWrapped("%s", tr_text(std::string(s->frame_gen, strnlen(s->frame_gen, sizeof s->frame_gen))).c_str());   // ImGui takes a "%.*s" length as it is (no stop at the NUL)
        draw_vram(s);
        nr::control_ui::draw_residency();
    }

    // The line under the title (OptiScaler's menu's layout): the API the game presents with, the GPU NR runs on, its
    // driver; NR's switch below it
    void draw_header(const nr::control::Shared* s) {
        nr::control_ui::info_bar(nr::control_ui::info_line(g_api_name, nr::pe::vkdevice::gpu_name(), nr::pe::vkdevice::driver_name()));
        // NR on / off for this run: the same as NRToggleKey ([RenoDX] NeuralUplift: on or off at the start)
        bool on = !s || !s->route || nr::dlssnr::nr_on_now();
        const bool toggled = theme_now == 6 ? nr::ember::HeaderToggleSwitch(tr("Neural Rendering"), &on)
                                            : ImGui::Checkbox(tr("Neural Rendering"), &on);
        if (toggled)
            nr::pe::request_nr_toggle(!(ImGui::IsItemHovered() && ImGui::IsMouseReleased(ImGuiMouseButton_Left)));
        nr::control_ui::test_mark("NeuralRendering");
        ImGui::SameLine();
        const std::string key = ini.get("RenoDX", "NRToggleKey", "F6");
        ImGui::TextDisabled(tr("on / off for this run%s%s%s"), key.empty() ? "" : " (", key.c_str(), key.empty() ? "" : ")");
        nr::control_ui::help("Every layer off or on again, for this run only (never written to the file). Its key is on "
                             "the Hotkeys page; whether NR is on when the game starts: the Screenshot page's "
                             "\"Neural Rendering\" ([RenoDX] NeuralUplift).");
        ImGui::SameLine();
        const float btn_w = ImGui::GetFrameHeight();
        const float right_x = ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - btn_w;
        if (right_x > ImGui::GetCursorPosX()) ImGui::SetCursorPosX(right_x);
        const bool pop_open = ImGui::IsPopupOpen("##theme_pop");
        if (nr::ember::QuickThemeButton(pop_open)) ImGui::OpenPopup("##theme_pop");
        if (!pop_open && ImGui::IsItemHovered()) nr::control_ui::tooltip("Colours");
        if (ImGui::BeginPopup("##theme_pop")) {
            const int cur = theme();
            for (int i = 0; i < kThemes; ++i) {
                if (ImGui::MenuItem(tr(kThemeNames[i]), nullptr, i == cur))
                    ini.set("NRControl", "Theme", std::to_string(i));
            }
            ImGui::EndPopup();
        }
        nr::control_ui::draw_save_error(ini.save_error());
    }
    // The render size and the upscaler's output as NR last saw them (0: not known)
    static void upscaling(const nr::control::Shared* s, uint32_t* rw, uint32_t* rh, uint32_t* ow, uint32_t* oh) {
        *rw = *rh = *ow = *oh = 0;
        if (!s || !s->route || !s->width) return;
        const bool before = s->placement == 2 ||
                            (s->placement == 0 && s->render_width == s->width && s->render_height == s->height);
        *rw = s->render_width; *rh = s->render_height;
        *ow = s->output_width ? s->output_width : before ? 0u : s->width;
        *oh = s->output_width ? s->output_height : before ? 0u : s->height;
    }

    // The sidebar: the pages, and below them what runs in a few words
    void draw_nav(const nr::control::Shared* s, float height) {
        const float u = ImGui::GetFontSize() / 17.f;
        const bool ember = theme_now == 6;
        // every layer of the chain by its number and processing ("Layer 1 (RenoDX)"; a file without [LayerN]: its one
        // layer), each opening its own page
        const std::vector<nr::control_ui::ChainRow> layer_rows = chain.legacy() ? std::vector<nr::control_ui::ChainRow>{chain.legacy_row()}
                                                                                : chain.layers();
        const char* const labels[kPages] = {NR_N("NR chain"), NR_N("Layer settings"), NR_N("Network"), NR_N("Preprocess"),
                                            NR_N("HUD FIX"), NR_N("Anti-Latency"), NR_N("Hotkeys"), NR_N("Screenshot"),
                                            NR_N("Compare"), NR_N("Diagnostics"), NR_N("NR Control"), NR_N("Status")};
        static constexpr int icons[kPages] = {
            nr::ember::kGlyphChain,       nr::ember::kGlyphSliders,     nr::ember::kGlyphNetwork,
            nr::ember::kGlyphPreprocess,  nr::ember::kGlyphHudFix,      nr::ember::kGlyphAntiLatency,
            nr::ember::kGlyphHotkeys,     nr::ember::kGlyphScreenshot,  nr::ember::kGlyphCompare,
            nr::ember::kGlyphDiagnostics, nr::ember::kGlyphMenu,        nr::ember::kGlyphStatus};
        // [NRControl] Layers off: no NR chain page; the one layer's page is "NR settings" (its choices and settings)
        const bool many = chain.many();
        float nav_w = 176.f * u;
        if (ember) {
            float max_item = 0.f;
            for (int i = 0; i < kPages; ++i) {
                if (i == kChain && !many) continue;
                if (i == kLayer && !layer_rows.empty()) {
                    for (const auto& r : layer_rows) {
                        char label[112];
                        if (many) std::snprintf(label, sizeof label, tr("Layer %d (%s)"), r.number, r.processing.c_str());
                        else std::snprintf(label, sizeof label, "%s", tr("NR settings"));
                        max_item = std::max(max_item, nr::ember::NavItemWidth(label));
                    }
                    continue;
                }
                max_item = std::max(max_item, nr::ember::NavItemWidth(tr(labels[i])));
            }
            const float chrome = 2.f * ImGui::GetStyle().WindowPadding.x + ImGui::GetStyle().ScrollbarSize;
            nav_w = std::min(std::max(176.f * u, max_item + chrome), 280.f * u);
        }
        if (ember) ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.f, 0.f, 0.f, 0.f));
        ImGui::BeginChild("##nav", ImVec2(nav_w, height), ImGuiChildFlags_Borders);
        if (ember) ImGui::PopStyleColor();
        if (ember) ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGui::GetStyle().ItemSpacing.x, 4.f * u));
        for (int i = 0; i < kPages; ++i) {
            if (i == kChain && !many) continue;
            if (i == kNetwork || i == kHotkeys || i == kMenu || i == kStatus) ImGui::Separator();
            if (i == kLayer && !layer_rows.empty()) {
                for (size_t k = 0; k < layer_rows.size(); ++k) {
                    const auto& r = layer_rows[k];
                    const bool chosen = page == kLayer && (r.number == chain.layer || (chain.layer <= 0 && k == 0));
                    char label[112];
                    if (many) std::snprintf(label, sizeof label, tr("Layer %d (%s)"), r.number, r.processing.c_str());
                    else std::snprintf(label, sizeof label, "%s", tr("NR settings"));
                    ImGui::PushID(int(k));
                    const bool hit = ember ? nr::ember::NavItem(nr::ember::kGlyphSliders, label, chosen)
                                           : ImGui::Selectable(label, chosen);
                    if (hit) { chain.layer = r.number; page = kLayer; }
                    nr::control_ui::test_mark("layer", r.number);
                    ImGui::PopID();
                }
                continue;
            }
            const bool hit = ember ? nr::ember::NavItem(icons[i], tr(labels[i]), page == i)
                                   : ImGui::Selectable(tr(labels[i]), page == i);
            if (hit) page = i;
            nr::control_ui::test_mark("page", i);
        }
        // what runs, at the sidebar's foot: the upscaling factor, frame generation's multiplier (presents a game frame,
        // measured), NR's layers, ACO Mode, the network's device (Path) and the networks
        uint32_t rw = 0, rh = 0, ow = 0, oh = 0;
        upscaling(s, &rw, &rh, &ow, &oh);
        std::vector<nr::control_ui::FootRow> rows;
        char t[32] = "-";
        if (rw && ow && (rw != ow || rh != oh)) std::snprintf(t, sizeof t, "%.2fx", double(oh) / double(std::max(rh, 1u)));
        else if (rw && ow) std::snprintf(t, sizeof t, "%s", tr("none"));
        rows.push_back({NR_N("SR"), t, rw && ow && (rw != ow || rh != oh)});
        double ratio = 0.0;
        if (s)
            if (const char* f = std::strstr(s->frame_gen, "Frame generation: "))
                std::sscanf(f + 18, "%lf presents per game frame", &ratio);
        std::snprintf(t, sizeof t, "%.0fx", ratio);
        rows.push_back({NR_N("FG"), ratio >= 1.8 ? t : tr("Off"), ratio >= 1.8});
        const bool on = s && s->route && nr::dlssnr::nr_on_now();
        int layers_on = 0;
        if (s) for (const auto& l : s->layers) if (l.number && l.state && l.state != 3) ++layers_on;
        std::snprintf(t, sizeof t, tr(layers_on == 1 ? "%d layer" : "%d layers"), layers_on);
        rows.push_back({NR_N("NR"), on ? t : tr("Off"), on});
        rows.push_back(nr::control_ui::aco_row(s));
        rows.push_back(nr::control_ui::path_row(s));
        nr::control_ui::nav_foot(rows, nr::control_ui::ran_networks(s, s ? s->net_running : nr::control::kNoNet));
        if (ember) ImGui::PopStyleVar();
        ImGui::EndChild();
    }

    void draw() {
        const nr::control::Shared* s = shared();
        nr::control_ui::check_letters();   // a language whose letters the font lacks: English
        draw_header(s);
        const float foot = ImGui::GetFrameHeightWithSpacing() + ImGui::GetStyle().ItemSpacing.y;
        const float body = std::max(ImGui::GetContentRegionAvail().y - foot, 100.f);
        if (page == kChain && !chain.many()) page = kLayer;   // Layers off: no NR chain page
        draw_nav(s, body);
        ImGui::SameLine();
        const bool ember = theme_now == 6;
        if (ember) ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.f, 0.f, 0.f, 0.f));
        ImGui::BeginChild("##page", ImVec2(0, body), ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar);
        if (ember) ImGui::PopStyleColor();
        nr::control_ui::paged() = true;
        {   // Anti-Latency and even frame pacing as the DLL last said (the page; the layer page's Frame reuse group)
            nr::control_ui::LatencyMenu& lm = nr::control_ui::latency_now();
            lm = nr::control_ui::LatencyMenu{};
            if (s && s->latency_updated && uint32_t(GetTickCount64()) - s->latency_updated < 1500u) {
                lm.fresh = true; lm.al_state = s->al_state; lm.pace_state = s->pace_state; lm.presents = s->pace_presents;
                lm.period_ms = s->al_period_ms; lm.latency_ms = s->al_latency_ms; lm.hold_ms = s->pace_hold_ms;
                lm.hold_frames = s->pace_hold_frames;
            }
        }
        switch (page) {
            case kStatus: draw_status_page(s); break;
            case kChain:
                chain.nr_on = !s || !s->route || nr::dlssnr::nr_on_now();
                chain.flipped = [](int n) { return nr::pe::layer_flipped(n); };
                chain.draw_chain(s);
                if (chain.picked) { chain.picked = false; page = kLayer; }   // a layer's name: its page
                break;
            case kLayer:
                chain.nr_on = !s || !s->route || nr::dlssnr::nr_on_now();
                chain.draw_layer_page(s, loaded, accent_of(theme_now));
                break;
            case kPreprocess: nr::control_ui::draw_preprocess(ini); break;
            case kHudFix: {   // what it does now and why a method cannot run (the DLL's lines)
                nr::control_ui::HudFixMenu hm;
                if (s) {
                    for (int i = 0; i < 3; ++i) hm.why[2 + i] = std::string(s->hud_why[i], strnlen(s->hud_why[i], sizeof s->hud_why[i]));
                    hm.now = std::string(s->hud_now, strnlen(s->hud_now, sizeof s->hud_now));
                }
                nr::control_ui::draw_hudfix(ini, hm);
                break;
            }
            case kAntiLatency: nr::control_ui::draw_anti_latency(ini, nr::control_ui::latency_now()); break;
            case kNetwork:
                nr::control_ui::draw_network_options(ini, s, nr::control_ui::NetworkOptions{});
                if (auto draw = g_extra_network.load()) draw();
                // What the game hands NR, and who covers what it does not (the DLL's lines, nr_engine_panel.hpp)
                if (s && s->route && s->panel_lines && !chain_rows(s) && nr::control_ui::section("Engine data")) {
                    nr::control_ui::engine_legend();
                    for (uint32_t i = 0; i < std::min(s->panel_lines, nr::control::kPanelLines); ++i) {
                        char line[sizeof s->panel[0] + 1];
                        std::snprintf(line, sizeof line, "%s", s->panel[i]);
                        nr::control_ui::engine_line(line);
                    }
                }
                ImGui::Separator();
                nr::control_ui::draw_layers_switch(ini);   // the page's foot
                break;
            case kScreenshot: draw_globals(s); break;
            case kHotkeys:
                nr::control_ui::draw_hotkeys(ini, renodx, hotkeys_menu());
                break;
            case kCompare:
                nr::control_ui::draw_inspect(ini, NR_N("What is compared. The final picture: the layers of the last place that "
                                                  "runs (Present, else after the upscaler), all off against all on. A layer: "
                                                  "its own input and output, where it runs (before the upscaler: the "
                                                  "comparison is upscaled too)."));
                break;
            case kDiagnostics: draw_diagnostics(s); nr::control_ui::draw_log(ini); break;
            case kMenu: draw_menu_settings(); break;
            default: break;
        }
        nr::control_ui::paged() = false;
        if (const char* y = std::getenv("NR_CONTROL_SCROLL")) ImGui::SetScrollY(std::max(0.f, float(std::atof(y))));   // tests
        ImGui::EndChild();
        if (nr::control_ui::capturing_key()) nr::pe::pause_hotkeys();   // the key being set acts as nothing else
        // tests (NR_CONTROL_REPORT_AT=<draws>): the report made once, as its button would
        static int report_at = [] { const char* e = std::getenv("NR_CONTROL_REPORT_AT"); return e ? std::atoi(e) : 0; }();
        if (report_at > 0 && --report_at == 0) copy_report(s);
        // tests (NR_CONTROL_DIAG_AT=<draws>[,shots]): the diagnostic package written once, as its button would
        static int diag_at = [] { const char* e = std::getenv("NR_CONTROL_DIAG_AT"); return e ? std::atoi(e) : 0; }();
        if (diag_at > 0 && --diag_at == 0) {
            nr::pe::diag::Request r = diag_request(s);
            const char* e = std::getenv("NR_CONTROL_DIAG_AT");
            r.shots = e && std::strstr(e, "shots");
            nr::pe::diag::start(std::move(r));
        }
        // tests (NR_CONTROL_REPORT_EVERY=<draws>): the report appended to nr-report-series.txt beside dlssnr-amd.ini that often
        static const int report_every = [] { const char* e = std::getenv("NR_CONTROL_REPORT_EVERY"); return e ? std::atoi(e) : 0; }();
        static int draws = 0;
        if (report_every > 0 && ++draws % report_every == 0) {
            const std::string text = nr::control_ui::report_text(s, "dlssnr-amd.asi",
                                                                 nr::u8::ini_file(nr::pe::module_folder()),
                                                                 nr::pe::log_path());
            if (FILE* f = nr::u8::fopen((nr::u8::writable_folder(nr::pe::module_folder()) + "\\nr-report-series.txt").c_str(), "ab")) {
                std::fprintf(f, "--- draw %d\n%s\n", draws, text.c_str());
                std::fclose(f);
            }
        }
        // the footer: NR's GPU time a frame in its parts, the game's render size and the upscaler's output, and a close
        // button (changes are written at once: no save button)
        uint32_t rw = 0, rh = 0, ow = 0, oh = 0;
        upscaling(s, &rw, &rh, &ow, &oh);
        char sizes[96] = "";
        if (rw && ow && (rw != ow || rh != oh)) std::snprintf(sizes, sizeof sizes, tr("    Upscaling %ux%u -> %ux%u"), rw, rh, ow, oh);
        else if (rw && ow) std::snprintf(sizes, sizeof sizes, tr("    No upscaling: %ux%u"), ow, oh);
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("%s%s", nr::control_ui::cost_text(s).c_str(), sizes);
        const float bw = ImGui::CalcTextSize(tr("Close")).x + 2 * ImGui::GetStyle().FramePadding.x;
        ImGui::SameLine(std::max(0.f, ImGui::GetWindowWidth() - bw - ImGui::GetStyle().WindowPadding.x));
        if (ImGui::Button(tr("Close"))) g_input.close();
    }
};

// ---- how the menu is laid over the back buffer ----
// The menu is drawn into an 8-bit image as for an SDR screen, then written into the back buffer in the swap chain's
// own encoding. mode 0: as it is (UNORM, SDR); 1: an _SRGB format (the hardware encodes, so linear here); 2: scRGB
// (linear, 1.0 = 80 nits; scale = white in those units); 3: HDR10 (BT.2020 primaries, PQ; scale = white / 10000
// nits). Blended over the game's colour with the menu's coverage; the game's alpha is kept. (menu_compose.frag of the
// Linux layer, in HLSL.)
const char kComposeHlsl[] = R"(
Texture2D<float4> menu : register(t0);
cbuffer Push : register(b0) { uint mode; float scale; };
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 p = float2((id << 1) & 2, id & 2);
    return float4(p * 2.0 - 1.0, 0.0, 1.0);
}
float3 srgb_to_linear(float3 c) {
    return c > 0.04045 ? pow((c + 0.055) / 1.055, 2.4) : c / 12.92;
}
float3 pq(float3 n) {
    const float m1 = 0.1593017578125, m2 = 78.84375, c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    float3 p = pow(max(n, 0.0), m1);
    return pow((c1 + c2 * p) / (1.0 + c3 * p), m2);
}
float4 ps(float4 pos : SV_Position) : SV_Target {
    float4 m = menu.Load(int3(int2(pos.xy), 0));
    if (m.a <= 0.0) discard;
    float3 c = saturate(m.rgb / m.a);
    if (mode == 1u) {
        c = srgb_to_linear(c);
    } else if (mode == 2u) {
        c = srgb_to_linear(c) * scale;
    } else if (mode == 3u) {
        float3 l = srgb_to_linear(c);
        float3 w = float3(dot(float3(0.627404, 0.329283, 0.043313), l),
                          dot(float3(0.069097, 0.919540, 0.011362), l),
                          dot(float3(0.016391, 0.088013, 0.895595), l));
        c = pq(w * scale);
    }
    return float4(c * m.a, m.a);
}
)";

struct Encoding { uint32_t mode; float scale; const char* name; };

const char* colour_space_name(int space) {
    switch (space) {
        case DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709: return "SDR (G22 P709)";
        case DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709: return "scRGB (G10 P709)";
        case DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020: return "HDR10 PQ (G2084 P2020)";
        case DXGI_COLOR_SPACE_RGB_STUDIO_G22_NONE_P709: return "studio G22 P709";
        case DXGI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020: return "studio G2084 P2020";
        default: return "other";
    }
}

const GUID kStreamlineUnwrapIID = {
    0xadec44e2, 0x61f0, 0x45c3, {0xad, 0x9f, 0x1b, 0x37, 0x37, 0x92, 0x84, 0xff}};
const GUID kSpecialKUnwrapIID = {
    0xe8a33b4a, 0x1405, 0x424c, {0xae, 0x88, 0x0d, 0x3e, 0x9d, 0x46, 0xc9, 0x14}};

uintptr_t com_identity_key(IUnknown* obj) {
    if (!obj) return 0;
    IUnknown* identity = nullptr;
    if (FAILED(obj->QueryInterface(IID_PPV_ARGS(&identity))) || !identity)
        return reinterpret_cast<uintptr_t>(obj);
    const auto key = reinterpret_cast<uintptr_t>(identity);
    identity->Release();
    return key;
}

// Walks transparent proxy layers (Streamline, Special K) while holding each hop
// alive so inner pointers stay valid until the keys are collected.
size_t collect_colour_keys(IDXGISwapChain* sc, uintptr_t out[5]) {
    if (!sc) return 0;
    size_t count = 0;
    out[count++] = com_identity_key(sc);
    IUnknown* held[4]{};
    size_t held_count = 0;
    IUnknown* cur = sc;
    for (int depth = 0; depth < 4 && count < 5 && cur; ++depth) {
        IUnknown* raw = nullptr;
        if (FAILED(cur->QueryInterface(kStreamlineUnwrapIID, reinterpret_cast<void**>(&raw))) || !raw || raw == cur) {
            release(raw);
            if (FAILED(cur->QueryInterface(kSpecialKUnwrapIID, reinterpret_cast<void**>(&raw))) || !raw || raw == cur) {
                release(raw);
                break;
            }
        }
        const uintptr_t key = com_identity_key(raw);
        bool seen = !key;
        for (size_t i = 0; i < count && !seen; ++i)
            if (out[i] == key) seen = true;
        if (seen) {
            raw->Release();
            break;
        }
        out[count++] = key;
        held[held_count++] = raw;
        cur = raw;
    }
    while (held_count > 0) held[--held_count]->Release();
    return count;
}

// A wrapper and its inner chain can each receive SetColorSpace1. Record their own
// writes and only share across verified proxy/wrapper edges, never across unrelated
// chains on the same window.
struct Space { DXGI_COLOR_SPACE_TYPE value; DXGI_FORMAT format; uint64_t serial; };
struct ColourLink { uintptr_t a; uintptr_t b; uint64_t serial; };
constexpr size_t kMaxColourLinks = 64;
std::mutex g_spaces_mutex;
std::atomic<uint64_t> g_space_serial{0};        // incremented only on SetColorSpace1 writes
std::atomic<uint64_t> g_colour_epoch{0};        // incremented on writes and link additions
std::atomic<uint64_t> g_new_swapchain_epoch{0}; // invalidates thread-local nested Present cache
std::unordered_map<uintptr_t, Space> g_spaces;
std::vector<ColourLink> g_colour_links;
thread_local OuterSwapChain t_present_outer{};
thread_local OuterSwapChain t_colour_outer{};

void add_colour_link_locked(uintptr_t a, uintptr_t b, uint64_t serial) {
    if (!a || !b || a == b) return;
    for (ColourLink& e : g_colour_links) {
        if ((e.a == a && e.b == b) || (e.a == b && e.b == a)) {
            if (serial > e.serial) e.serial = serial;
            return;
        }
    }
    if (g_colour_links.size() >= kMaxColourLinks) g_colour_links.erase(g_colour_links.begin());
    g_colour_links.push_back({a, b, serial});
}

// Snapshot an outer wrapper's OutputWindow and identity keys BEFORE entering its original Present/SetColorSpace1,
// so inner hooks never invoke GetDesc()/QueryInterface() re-entrantly on a proxy holding a non-recursive lock.
OuterSwapChain snapshot_outer_swapchain(IDXGISwapChain* sc) {
    OuterSwapChain out{};
    if (!sc) return out;
    struct CacheEntry { OuterSwapChain snap; uint64_t reset; };
    thread_local CacheEntry cache[4]{};
    thread_local unsigned next_slot = 0;
    const uint64_t reset = g_new_swapchain_epoch.load(std::memory_order_acquire);
    for (const CacheEntry& e : cache)
        if (e.snap.sc == sc && e.reset == reset) return e.snap;
    out.sc = sc;
    DXGI_SWAP_CHAIN_DESC desc{};
    if (SUCCEEDED(sc->GetDesc(&desc))) out.hwnd = desc.OutputWindow;
    out.key_count = static_cast<uint8_t>(collect_colour_keys(sc, out.keys));
    cache[next_slot++ & 3u] = {out, reset};
    return out;
}

void observe_nested_present(IDXGISwapChain* inner) {
    const OuterSwapChain& outer = t_present_outer;
    if (!outer.sc || !inner || outer.sc == inner || !outer.hwnd || !outer.key_count) return;
    struct CacheEntry { IDXGISwapChain* outer; IDXGISwapChain* inner; uint64_t reset; };
    thread_local CacheEntry cache[4]{};
    thread_local unsigned next_slot = 0;
    const uint64_t reset = g_new_swapchain_epoch.load(std::memory_order_acquire);
    for (const CacheEntry& e : cache)
        if (e.outer == outer.sc && e.inner == inner && e.reset == reset) return;
    DXGI_SWAP_CHAIN_DESC id{};
    if (SUCCEEDED(inner->GetDesc(&id)) && id.OutputWindow == outer.hwnd) {
        uintptr_t kb[5]{};
        const size_t nb = collect_colour_keys(inner, kb);
        if (nb) {
            std::lock_guard<std::mutex> lock(g_spaces_mutex);
            const uint64_t serial = g_colour_epoch.fetch_add(1, std::memory_order_acq_rel) + 1;
            for (size_t i = 0; i + 1 < outer.key_count; ++i)
                add_colour_link_locked(outer.keys[i], outer.keys[i + 1], serial);
            for (size_t i = 0; i + 1 < nb; ++i) add_colour_link_locked(kb[i], kb[i + 1], serial);
            add_colour_link_locked(outer.keys[0], kb[0], serial);
        }
    }
    cache[next_slot++ & 3u] = {outer.sc, inner, reset};
}

uintptr_t colour_key(IDXGISwapChain* sc) {
    return com_identity_key(sc);
}
bool explicit_space(IDXGISwapChain* sc, DXGI_FORMAT format, DXGI_COLOR_SPACE_TYPE& space) {
    if (!sc || !g_space_serial.load(std::memory_order_acquire)) return false;
    uintptr_t self_keys[5]{};
    const size_t self_n = collect_colour_keys(sc, self_keys);
    if (!self_n) return false;
    std::lock_guard<std::mutex> lock(g_spaces_mutex);
    uintptr_t visited[16]{};
    size_t vis_n = 0;
    for (size_t i = 0; i < self_n && vis_n < 16; ++i) visited[vis_n++] = self_keys[i];
    for (size_t qi = 0; qi < vis_n && vis_n < 16; ++qi) {
        const uintptr_t cur = visited[qi];
        for (const ColourLink& e : g_colour_links) {
            const uintptr_t next = (e.a == cur) ? e.b : (e.b == cur) ? e.a : 0;
            if (!next) continue;
            bool seen = false;
            for (size_t j = 0; j < vis_n; ++j)
                if (visited[j] == next) { seen = true; break; }
            if (!seen) {
                visited[vis_n++] = next;
                if (vis_n >= 16) break;
            }
        }
    }
    bool found = false;
    uint64_t best_serial = 0;
    DXGI_COLOR_SPACE_TYPE best_space{};
    for (size_t i = 0; i < vis_n; ++i) {
        const auto it = g_spaces.find(visited[i]);
        if (it == g_spaces.end()) continue;
        const auto stored = it->second.value;
        const bool incompatible =
            (it->second.format != DXGI_FORMAT_UNKNOWN && it->second.format != format) ||
            (stored == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 && format != DXGI_FORMAT_R16G16B16A16_FLOAT) ||
            (stored == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 && format != DXGI_FORMAT_R10G10B10A2_UNORM &&
             format != DXGI_FORMAT_R16G16B16A16_FLOAT);
        if (incompatible) {
            // Only clear the queried swap chain's own entry; never erase unwrapped inner chains or linked peers.
            if (i == 0) g_spaces.erase(it);
            continue;
        }
        if (!found || it->second.serial > best_serial) {
            found = true;
            best_serial = it->second.serial;
            best_space = stored;
        }
    }
    if (!found) return false;
    space = best_space;
    return true;
}

Encoding encoding_of(IDXGISwapChain* sc, DXGI_FORMAT format) {
    constexpr float kWhiteNits = 203.f;
    DXGI_COLOR_SPACE_TYPE space = format == DXGI_FORMAT_R16G16B16A16_FLOAT
        ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    explicit_space(sc, format, space);
    if (space == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709) return {2, kWhiteNits / 80.f, "scRGB, white at 203 nits"};
    if (space == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) return {3, kWhiteNits / 10000.f, "HDR10 (PQ), white at 203 nits"};
    switch (format) {
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
            return {1, 1.f, "sRGB format"};
        default: return {0, 1.f, "SDR"};
    }
}

ID3DBlob* compile(const char* entry, const char* target) {
    ID3DBlob* code = nullptr;
    ID3DBlob* errors = nullptr;
    const HRESULT hr = nr::stack_guard::run([&]() {
        return D3DCompile(kComposeHlsl, sizeof kComposeHlsl - 1, "nr_menu_compose", nullptr, nullptr, entry,
                          target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
    });
    std::string why = errors ? std::string(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize()) : "";
    release(errors);
    if (FAILED(hr) || !code) throw std::runtime_error("the composite shader " + std::string(entry) + " did not compile: " + why);
    return code;
}

void check(HRESULT hr, const char* what) {
    if (FAILED(hr)) {
        char t[160];
        std::snprintf(t, sizeof t, "%s failed (0x%08lx)", what, static_cast<unsigned long>(hr));
        throw std::runtime_error(t);
    }
}

// ---- NR_CONTROL_DUMP: one drawn back buffer as a PPM ----
struct Dump {
    std::string path;
    bool done = false;
};
Dump g_dump{[] { const char* e = std::getenv("NR_CONTROL_DUMP"); return std::string(e ? e : ""); }()};
bool dump_wanted() { return !g_dump.path.empty() && !g_dump.done && g_drawn > control_at(); }

float half_to_float(uint16_t h) {
    const uint32_t e = (h >> 10) & 31u, m = h & 1023u;
    const float v = e == 0 ? std::ldexp(float(m), -24) : e == 31 ? 65504.f : std::ldexp(float(m | 1024u), int(e) - 25);
    return (h & 0x8000u) ? -v : v;
}
// One pixel as 8-bit sRGB for a look: HDR is shown with 203 nits as white (clipped above).
void dump_pixel(const uint8_t* px, DXGI_FORMAT format, uint32_t mode, uint8_t rgb[3]) {
    float c[3];
    auto oetf = [](float v) {
        v = std::clamp(v, 0.f, 1.f);
        return v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.f / 2.4f) - 0.055f;
    };
    auto pq_nits = [](float e) {
        const float m1 = 0.1593017578125f, m2 = 78.84375f, c1 = 0.8359375f, c2 = 18.8515625f, c3 = 18.6875f;
        const float p = std::pow(std::max(e, 0.f), 1.f / m2);
        return 10000.f * std::pow(std::max(p - c1, 0.f) / (c2 - c3 * p), 1.f / m1);
    };
    switch (format) {
        case DXGI_FORMAT_R16G16B16A16_FLOAT: {
            uint16_t h[3];
            std::memcpy(h, px, sizeof h);
            for (int i = 0; i < 3; ++i)
                c[i] = mode == 2 ? oetf(half_to_float(h[i]) * 80.f / 203.f) : std::clamp(half_to_float(h[i]), 0.f, 1.f);
            break;
        }
        case DXGI_FORMAT_R10G10B10A2_UNORM: {
            uint32_t w;
            std::memcpy(&w, px, 4);
            const float v[3] = {float(w & 1023u) / 1023.f, float((w >> 10) & 1023u) / 1023.f, float((w >> 20) & 1023u) / 1023.f};
            for (int i = 0; i < 3; ++i) c[i] = mode == 3 ? oetf(pq_nits(v[i]) / 203.f) : v[i];   // BT.2020 primaries kept
            break;
        }
        default: {
            const bool bgra = format == DXGI_FORMAT_B8G8R8A8_UNORM || format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
                              format == DXGI_FORMAT_B8G8R8X8_UNORM || format == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
            for (int i = 0; i < 3; ++i) c[i] = px[bgra ? 2 - i : i] / 255.f;
        }
    }
    for (int i = 0; i < 3; ++i) rgb[i] = uint8_t(std::lround(std::clamp(c[i], 0.f, 1.f) * 255.f));
}
void dump_write(const uint8_t* data, uint32_t pitch, uint32_t w, uint32_t h, DXGI_FORMAT format, uint32_t mode) {
    g_dump.done = true;
    FILE* f = nr::u8::fopen(g_dump.path.c_str(), "wb");
    if (!f) { say("NR_CONTROL_DUMP: cannot write " + g_dump.path); return; }
    std::fprintf(f, "P6\n%u %u\n255\n", w, h);
    const size_t step = format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8 : 4;
    std::vector<uint8_t> row(size_t(w) * 3);
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) dump_pixel(data + size_t(y) * pitch + x * step, format, mode, &row[size_t(x) * 3]);
        std::fwrite(row.data(), 1, row.size(), f);
    }
    std::fclose(f);
    say("drawn frame written to " + g_dump.path + " (DXGI format " + std::to_string(int(format)) + ", mode " +
        std::to_string(mode) + ")");
}

// ---- D3D11 ----
struct D3D11Overlay {
    ID3D11Device* device{};
    ID3D11Device1* device1{};
    ID3D11DeviceContext* context{};
    ID3D11DeviceContext1* context1{};
    ID3DDeviceContextState* state{};   // our own pipeline state: the game's is swapped out and back whole
    ID3D11Texture2D* menu{};
    ID3D11RenderTargetView* menu_rtv{};
    ID3D11ShaderResourceView* menu_srv{};
    ID3D11VertexShader* vs{};
    ID3D11PixelShader* ps{};
    ID3D11BlendState* blend{};
    ID3D11RasterizerState* raster{};
    ID3D11Buffer* constants{};
    uint32_t width{}, height{};
    Menu menu_ui;
    bool backend = false;

    explicit D3D11Overlay(ID3D11Device* d) : device(d) {
        device->AddRef();
        device->GetImmediateContext(&context);
        check(device->QueryInterface(IID_PPV_ARGS(&device1)), "ID3D11Device1");
        check(context->QueryInterface(IID_PPV_ARGS(&context1)), "ID3D11DeviceContext1");
        const D3D_FEATURE_LEVEL level = device->GetFeatureLevel();
        const UINT flags = (device->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED)
                               ? D3D11_1_CREATE_DEVICE_CONTEXT_STATE_SINGLETHREADED : 0;
        check(device1->CreateDeviceContextState(flags, &level, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device1), nullptr,
                                                &state), "CreateDeviceContextState");
        ID3DBlob* v = compile("vs", "vs_5_0");
        const HRESULT vr = device->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &vs);
        v->Release();
        check(vr, "the composite vertex shader");
        ID3DBlob* p = compile("ps", "ps_5_0");
        const HRESULT pr = device->CreatePixelShader(p->GetBufferPointer(), p->GetBufferSize(), nullptr, &ps);
        p->Release();
        check(pr, "the composite pixel shader");
        D3D11_BLEND_DESC bd{};
        auto& rt = bd.RenderTarget[0];
        rt.BlendEnable = TRUE;   // premultiplied over the game's colour; the game's alpha kept
        rt.SrcBlend = D3D11_BLEND_ONE; rt.DestBlend = D3D11_BLEND_INV_SRC_ALPHA; rt.BlendOp = D3D11_BLEND_OP_ADD;
        rt.SrcBlendAlpha = D3D11_BLEND_ZERO; rt.DestBlendAlpha = D3D11_BLEND_ONE; rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        check(device->CreateBlendState(&bd, &blend), "the blend state");
        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE; rd.DepthClipEnable = TRUE;
        check(device->CreateRasterizerState(&rd, &raster), "the rasterizer state");
        D3D11_BUFFER_DESC cd{};
        cd.ByteWidth = 16; cd.Usage = D3D11_USAGE_DEFAULT; cd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        check(device->CreateBuffer(&cd, nullptr, &constants), "the constant buffer");
        ImGui::SetCurrentContext(menu_ui.context);
        // ImGui's backend in our own state, so what it creates and binds never reaches the game's.
        ID3DDeviceContextState* game = nullptr;
        context1->SwapDeviceContextState(state, &game);
        backend = ImGui_ImplDX11_Init(device, context);
        context1->SwapDeviceContextState(game, nullptr);
        release(game);
        if (!backend) throw std::runtime_error("ImGui's D3D11 backend did not start");
    }
    ~D3D11Overlay() {
        ImGui::SetCurrentContext(menu_ui.context);
        if (backend) ImGui_ImplDX11_Shutdown();
        free_menu();
        release(constants); release(raster); release(blend); release(ps); release(vs);
        release(state); release(context1); release(context); release(device1); release(device);
    }
    void free_menu() { release(menu_srv); release(menu_rtv); release(menu); }
    void ensure_menu(uint32_t w, uint32_t h) {
        if (menu && w == width && h == height) return;
        free_menu();
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        check(device->CreateTexture2D(&td, nullptr, &menu), "the menu image");
        check(device->CreateRenderTargetView(menu, nullptr, &menu_rtv), "the menu's render target");
        check(device->CreateShaderResourceView(menu, nullptr, &menu_srv), "the menu's view");
        width = w; height = h;
    }

    void present(IDXGISwapChain* sc) {
        DXGI_SWAP_CHAIN_DESC desc{};
        check(sc->GetDesc(&desc), "GetDesc");
        const uint32_t w = desc.BufferDesc.Width, h = desc.BufferDesc.Height;
        if (!w || !h) return;
        ImGui::SetCurrentContext(menu_ui.context);
        if (!menu_ui.input(w, h)) { trace("closed"); return; }
        ID3D11Texture2D* back = nullptr;
        check(sc->GetBuffer(0, IID_PPV_ARGS(&back)), "GetBuffer");
        ID3DDeviceContextState* game = nullptr;
        context1->SwapDeviceContextState(state, &game);
        ID3D11RenderTargetView* rtv = nullptr;
        try {
            ensure_menu(w, h);
            if (menu_ui.fonts_for(h)) ImGui_ImplDX11_InvalidateDeviceObjects();
            ImGui_ImplDX11_NewFrame();
            menu_ui.build(h);
            const float clear[4] = {0, 0, 0, 0};
            context->ClearRenderTargetView(menu_rtv, clear);
            context->OMSetRenderTargets(1, &menu_rtv, nullptr);
            D3D11_VIEWPORT vp{0, 0, float(w), float(h), 0, 1};
            context->RSSetViewports(1, &vp);
            ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
            // over the back buffer
            check(device->CreateRenderTargetView(back, nullptr, &rtv), "the back buffer's render target");
            const Encoding enc = encoding_of(sc, desc.BufferDesc.Format);
            const struct { uint32_t mode; float scale; uint32_t pad[2]; } push{enc.mode, enc.scale, {}};
            context->UpdateSubresource(constants, 0, nullptr, &push, 0, 0);
            context->OMSetRenderTargets(1, &rtv, nullptr);
            context->OMSetBlendState(blend, nullptr, 0xffffffffu);
            context->OMSetDepthStencilState(nullptr, 0);
            context->RSSetState(raster);
            context->RSSetViewports(1, &vp);
            context->IASetInputLayout(nullptr);
            context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            context->VSSetShader(vs, nullptr, 0);
            context->PSSetShader(ps, nullptr, 0);
            context->PSSetShaderResources(0, 1, &menu_srv);
            context->PSSetConstantBuffers(0, 1, &constants);
            context->Draw(3, 0);
            ID3D11ShaderResourceView* none = nullptr;
            context->PSSetShaderResources(0, 1, &none);
            ++g_drawn;
            trace_drawn();
            if (dump_wanted()) dump(back, desc.BufferDesc.Format, enc.mode);
        } catch (...) {
            context->OMSetRenderTargets(0, nullptr, nullptr);
            release(rtv);
            context1->SwapDeviceContextState(game, nullptr);
            release(game);
            release(back);
            throw;
        }
        // Our context state keeps what is bound in it while the game's is current: a back buffer view left bound
        // there is a reference the game's ResizeBuffers fails on (window size, fullscreen switch).
        context->OMSetRenderTargets(0, nullptr, nullptr);
        release(rtv);
        context1->SwapDeviceContextState(game, nullptr);
        release(game);
        release(back);
    }
    void dump(ID3D11Texture2D* back, DXGI_FORMAT format, uint32_t mode) {
        D3D11_TEXTURE2D_DESC td{};
        back->GetDesc(&td);
        td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ; td.MiscFlags = 0;
        ID3D11Texture2D* staging = nullptr;
        if (FAILED(device->CreateTexture2D(&td, nullptr, &staging))) { g_dump.done = true; return; }
        context->CopyResource(staging, back);
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(context->Map(staging, 0, D3D11_MAP_READ, 0, &m))) {
            dump_write(static_cast<const uint8_t*>(m.pData), m.RowPitch, td.Width, td.Height, format, mode);
            context->Unmap(staging, 0);
        }
        g_dump.done = true;
        staging->Release();
    }
};

// ---- D3D12 ----
struct D3D12Overlay {
    // Six slots: drawn at the system's Present on every frame shown, frame generation's two or more a game frame - a slot
    // still on the GPU makes the presenting thread wait (wait() below), so there are enough for the GPU to be behind.
    static constexpr uint32_t kFrames = 6, kSrvs = 64;
    ID3D12Device* device{};
    ID3D12CommandQueue* queue{};   // the swap chain's: the menu goes in after the game's frame, before the Present
    ID3D12CommandAllocator* allocators[kFrames]{};
    uint64_t done_at[kFrames]{};
    ID3D12GraphicsCommandList* list{};
    ID3D12Fence* fence{};
    uint64_t fence_value{};
    HANDLE event{};
    uint32_t frame{};
    ID3D12DescriptorHeap* rtvs{};   // 0 the menu, 1 the back buffer
    ID3D12DescriptorHeap* srvs{};   // 0 the menu (the composite), 1.. ImGui's textures
    uint32_t rtv_step{}, srv_step{};
    std::vector<bool> srv_used = std::vector<bool>(kSrvs, false);
    ID3D12Resource* menu{};
    uint32_t width{}, height{};
    ID3D12RootSignature* root{};
    std::map<DXGI_FORMAT, ID3D12PipelineState*> pipelines;   // per back-buffer format
    ID3DBlob* vs_code{};
    ID3DBlob* ps_code{};
    Menu menu_ui;
    bool backend = false;

    D3D12Overlay(ID3D12Device* d, ID3D12CommandQueue* q) : device(d), queue(q) {
        device->AddRef();
        queue->AddRef();
        for (auto& a : allocators)
            check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)), "a command allocator");
        check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[0], nullptr, IID_PPV_ARGS(&list)),
              "the command list");
        list->Close();
        check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "the fence");
        event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = 2;
        check(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvs)), "the render-target heap");
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = kSrvs;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        check(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&srvs)), "the shader-resource heap");
        rtv_step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        srv_step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        srv_used[0] = true;
        // the composite: the menu's SRV (t0) and two root constants (b0)
        D3D12_DESCRIPTOR_RANGE range{};
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; range.NumDescriptors = 1;
        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[0].DescriptorTable.NumDescriptorRanges = 1; params[0].DescriptorTable.pDescriptorRanges = &range;
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[1].Constants.Num32BitValues = 2;
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_SIGNATURE_DESC rd{};
        rd.NumParameters = 2; rd.pParameters = params;
        ID3DBlob* blob = nullptr;
        ID3DBlob* errors = nullptr;
        const HRESULT sr = D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors);
        release(errors);
        check(sr, "the root signature's serialisation");
        const HRESULT rr = device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root));
        blob->Release();
        check(rr, "the root signature");
        vs_code = compile("vs", "vs_5_0");
        ps_code = compile("ps", "ps_5_0");
        ImGui::SetCurrentContext(menu_ui.context);
        ImGui_ImplDX12_InitInfo init;
        init.Device = device;
        init.CommandQueue = queue;
        init.NumFramesInFlight = int(kFrames);
        init.RTVFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
        init.DSVFormat = DXGI_FORMAT_UNKNOWN;
        init.UserData = this;
        init.SrvDescriptorHeap = srvs;
        init.SrvDescriptorAllocFn = [](ImGui_ImplDX12_InitInfo* info, D3D12_CPU_DESCRIPTOR_HANDLE* cpu,
                                       D3D12_GPU_DESCRIPTOR_HANDLE* gpu) {
            auto* o = static_cast<D3D12Overlay*>(info->UserData);
            for (uint32_t i = 1; i < kSrvs; ++i)
                if (!o->srv_used[i]) {
                    o->srv_used[i] = true;
                    *cpu = o->srv_cpu(i);
                    *gpu = o->srv_gpu(i);
                    return;
                }
            *cpu = o->srv_cpu(kSrvs - 1);   // out of slots: ImGui's few textures never get here
            *gpu = o->srv_gpu(kSrvs - 1);
        };
        init.SrvDescriptorFreeFn = [](ImGui_ImplDX12_InitInfo* info, D3D12_CPU_DESCRIPTOR_HANDLE cpu,
                                      D3D12_GPU_DESCRIPTOR_HANDLE) {
            auto* o = static_cast<D3D12Overlay*>(info->UserData);
            const uint32_t i = uint32_t((cpu.ptr - o->srvs->GetCPUDescriptorHandleForHeapStart().ptr) / o->srv_step);
            if (i < kSrvs) o->srv_used[i] = false;
        };
        backend = ImGui_ImplDX12_Init(&init);
        if (!backend) throw std::runtime_error("ImGui's D3D12 backend did not start");
    }
    ~D3D12Overlay() {
        if (!wait_all() && fence->GetCompletedValue() != UINT64_MAX) {   // the GPU may still run our last list: its objects are left as they are (kept, not freed)
            say("the menu's last list did not finish in 2 s; its objects are kept, not freed");
            return;
        }
        ImGui::SetCurrentContext(menu_ui.context);
        if (backend) ImGui_ImplDX12_Shutdown();
        for (auto& p : pipelines) p.second->Release();
        release(vs_code); release(ps_code); release(root); release(menu); release(srvs); release(rtvs);
        if (event) CloseHandle(event);
        release(fence); release(list);
        for (auto& a : allocators) release(a);
        release(queue); release(device);
    }
    D3D12_CPU_DESCRIPTOR_HANDLE srv_cpu(uint32_t i) const {
        D3D12_CPU_DESCRIPTOR_HANDLE h = srvs->GetCPUDescriptorHandleForHeapStart();
        h.ptr += SIZE_T(i) * srv_step;
        return h;
    }
    D3D12_GPU_DESCRIPTOR_HANDLE srv_gpu(uint32_t i) const {
        D3D12_GPU_DESCRIPTOR_HANDLE h = srvs->GetGPUDescriptorHandleForHeapStart();
        h.ptr += UINT64(i) * srv_step;
        return h;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE rtv(uint32_t i) const {
        D3D12_CPU_DESCRIPTOR_HANDLE h = rtvs->GetCPUDescriptorHandleForHeapStart();
        h.ptr += SIZE_T(i) * rtv_step;
        return h;
    }
    // Whether the GPU is past `value` (waited for up to 2 s): what it still runs is not reset or released when not.
    bool wait(uint64_t value) {
        uint64_t done = fence->GetCompletedValue();
        if (done == UINT64_MAX) return false;
        if (done >= value) return true;
        if (SUCCEEDED(fence->SetEventOnCompletion(value, event))) WaitForSingleObject(event, 2000);
        done = fence->GetCompletedValue();
        if (done == UINT64_MAX) return false;
        if (done >= value) return true;
        static bool said = false;
        if (!said) {
            said = true;
            log("[nr] NR Control: its last drawing is still on the GPU after 2 s; the menu skips Presents until it is done");
        }
        return false;
    }
    bool wait_all() { return !fence || wait(fence_value); }
    bool ensure_menu(uint32_t w, uint32_t h) {
        if (menu && w == width && h == height) return true;
        if (!wait_all()) return false;
        release(menu);
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; rd.Width = w; rd.Height = h; rd.DepthOrArraySize = 1;
        rd.MipLevels = 1; rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; rd.SampleDesc.Count = 1;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        D3D12_CLEAR_VALUE clear{};
        clear.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                              &clear, IID_PPV_ARGS(&menu)), "the menu image");
        nr::vram::track_d3d12(device, menu, nr::vram::kMenu);
        device->CreateRenderTargetView(menu, nullptr, rtv(0));
        device->CreateShaderResourceView(menu, nullptr, srv_cpu(0));
        width = w; height = h;
        return true;
    }
    ID3D12PipelineState* pipeline(DXGI_FORMAT format) {
        const auto it = pipelines.find(format);
        if (it != pipelines.end()) return it->second;
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = root;
        pd.VS = {vs_code->GetBufferPointer(), vs_code->GetBufferSize()};
        pd.PS = {ps_code->GetBufferPointer(), ps_code->GetBufferSize()};
        auto& rt = pd.BlendState.RenderTarget[0];
        rt.BlendEnable = TRUE;   // premultiplied over the game's colour; the game's alpha kept
        rt.SrcBlend = D3D12_BLEND_ONE; rt.DestBlend = D3D12_BLEND_INV_SRC_ALPHA; rt.BlendOp = D3D12_BLEND_OP_ADD;
        rt.SrcBlendAlpha = D3D12_BLEND_ZERO; rt.DestBlendAlpha = D3D12_BLEND_ONE; rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        rt.LogicOp = D3D12_LOGIC_OP_NOOP;
        rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pd.SampleMask = UINT_MAX;
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pd.RasterizerState.DepthClipEnable = TRUE;
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = 1;
        pd.RTVFormats[0] = format;
        pd.SampleDesc.Count = 1;
        ID3D12PipelineState* p = nullptr;
        check(device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&p)), "the composite pipeline");
        pipelines[format] = p;
        return p;
    }
    static void transition(ID3D12GraphicsCommandList* l, ID3D12Resource* r, D3D12_RESOURCE_STATES from,
                           D3D12_RESOURCE_STATES to) {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = r;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = from;
        b.Transition.StateAfter = to;
        l->ResourceBarrier(1, &b);
    }

    void present(IDXGISwapChain* sc) {
        DXGI_SWAP_CHAIN_DESC desc{};
        check(sc->GetDesc(&desc), "GetDesc");
        const uint32_t w = desc.BufferDesc.Width, h = desc.BufferDesc.Height;
        if (!w || !h) return;
        ImGui::SetCurrentContext(menu_ui.context);
        if (!menu_ui.input(w, h)) { trace("closed"); return; }
        if (!ensure_menu(w, h)) { trace("skipped: the menu image"); return; }
        const Encoding enc = encoding_of(sc, desc.BufferDesc.Format);
        ID3D12PipelineState* compose = pipeline(desc.BufferDesc.Format);
        if (!wait(done_at[frame])) { trace("skipped: the slot on the GPU"); return; }   // this slot's list is still on the GPU: no menu on this Present
        if (menu_ui.fonts_for(h)) {   // the old font texture may still be read by a frame on the GPU
            if (!wait_all()) { trace("skipped: the font"); return; }
            ImGui_ImplDX12_InvalidateDeviceObjects();
        }
        ImGui_ImplDX12_NewFrame();
        menu_ui.build(h);
        // Acquire the current buffer only after slot waits and font uploads.
        // Failure here still leaves the command list closed.
        IDXGISwapChain3* sc3 = nullptr;
        check(sc->QueryInterface(IID_PPV_ARGS(&sc3)), "IDXGISwapChain3");
        if (!sc3) check(E_NOINTERFACE, "IDXGISwapChain3");
        const UINT index = sc3->GetCurrentBackBufferIndex();
        sc3->Release();
        ID3D12Resource* back = nullptr;
        struct Hold { ID3D12Resource*& r; ~Hold() { release(r); } } hold{back};
        check(sc->GetBuffer(index, IID_PPV_ARGS(&back)), "GetBuffer");
        if (!back) check(E_FAIL, "GetBuffer");
        check(allocators[frame]->Reset(), "the command allocator's reset");
        check(list->Reset(allocators[frame], nullptr), "the command list's reset");
        // ImGui into the menu image, from transparent black
        transition(list, menu, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        const float clear[4] = {0, 0, 0, 0};
        const D3D12_CPU_DESCRIPTOR_HANDLE menu_rtv = rtv(0), back_rtv = rtv(1);
        list->ClearRenderTargetView(menu_rtv, clear, 0, nullptr);
        list->OMSetRenderTargets(1, &menu_rtv, FALSE, nullptr);
        list->SetDescriptorHeaps(1, &srvs);
        ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), list);
        transition(list, menu, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        // over the back buffer, which is in PRESENT (COMMON) at a Present
        device->CreateRenderTargetView(back, nullptr, back_rtv);
        transition(list, back, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
        list->OMSetRenderTargets(1, &back_rtv, FALSE, nullptr);
        D3D12_VIEWPORT vp{0, 0, float(w), float(h), 0, 1};
        D3D12_RECT scissor{0, 0, LONG(w), LONG(h)};
        list->RSSetViewports(1, &vp);
        list->RSSetScissorRects(1, &scissor);
        list->SetPipelineState(compose);
        list->SetGraphicsRootSignature(root);
        list->SetDescriptorHeaps(1, &srvs);
        list->SetGraphicsRootDescriptorTable(0, srv_gpu(0));
        const uint32_t push[2] = {enc.mode, 0};
        list->SetGraphicsRoot32BitConstant(1, push[0], 0);
        uint32_t scale_bits;
        std::memcpy(&scale_bits, &enc.scale, 4);
        list->SetGraphicsRoot32BitConstant(1, scale_bits, 1);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list->DrawInstanced(3, 1, 0, 0);
        ++g_drawn;
        trace_drawn();
        // NR_CONTROL_DUMP: the drawn back buffer into a readback buffer
        ID3D12Resource* readback = nullptr;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
        const bool dumping = dump_wanted();
        if (dumping) {
            const D3D12_RESOURCE_DESC bd = back->GetDesc();
            UINT64 bytes = 0;
            device->GetCopyableFootprints(&bd, 0, 1, 0, &layout, nullptr, nullptr, &bytes);
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = D3D12_HEAP_TYPE_READBACK;
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = bytes; rd.Height = 1; rd.DepthOrArraySize = 1;
            rd.MipLevels = 1; rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                          nullptr, IID_PPV_ARGS(&readback)))) {
                transition(list, back, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
                D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
                dst.pResource = readback; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint = layout;
                src.pResource = back; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; src.SubresourceIndex = 0;
                list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                transition(list, back, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
            } else {
                g_dump.done = true;
                transition(list, back, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
            }
        } else {
            transition(list, back, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
        }
        check(list->Close(), "the command list's close");
        ID3D12CommandList* lists[] = {list};
        queue->ExecuteCommandLists(1, lists);
        // the slot's completion value set before the signal: if the signal fails, the fence never reaches it and the
        // slot's allocator is not reused (wait() times out) rather than reset under the list just executed
        done_at[frame] = fence_value + 1;
        check(queue->Signal(fence, ++fence_value), "the fence signal");
        frame = (frame + 1) % kFrames;
        if (readback) {
            if (!wait(fence_value)) {   // a test's dump only: not read, and the buffer left to the GPU (kept)
                say("NR_CONTROL_DUMP: the copy did not finish in 2 s; no dump");
                g_dump.done = true;
                return;
            }
            void* p = nullptr;
            const D3D12_RANGE range{0, SIZE_T(layout.Footprint.RowPitch) * h};
            if (SUCCEEDED(readback->Map(0, &range, &p))) {
                dump_write(static_cast<const uint8_t*>(p) + layout.Offset, layout.Footprint.RowPitch, w, h,
                           desc.BufferDesc.Format, enc.mode);
                const D3D12_RANGE none{0, 0};
                readback->Unmap(0, &none);
            }
            g_dump.done = true;
            readback->Release();
        }
    }
};

// ---- the queue a D3D12 swap chain presents on ----
// Under Proton DXVK's DXGI gives a D3D12 swap chain's device, not its queue: the queue is the direct queue this thread
// last executed command lists on (the frame's). ID3D12CommandQueue::ExecuteCommandLists of the game's queue class is
// hooked to know it (watch_queues).
using ExecuteFn = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
ExecuteFn g_execute = nullptr;
std::atomic<void*> g_queue_hook_fn{nullptr};
std::atomic<ExecuteObserver> g_execute_observer{nullptr};   // on_execute
thread_local ID3D12CommandQueue* t_last_direct = nullptr;
thread_local ID3D12CommandQueue* t_last_seen = nullptr;
void STDMETHODCALLTYPE execute_hook(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists) {
    if (q != t_last_seen) {   // asked once per change of queue on this thread
        t_last_seen = q;
        if (q->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) t_last_direct = q;
    }
    g_execute(q, n, lists);
    if (const ExecuteObserver observer = g_execute_observer.load()) observer(q, n, lists);
}
ID3D12CommandQueue* last_direct_queue() { return t_last_direct; }
std::atomic<D3D12PresentHook> g_d3d12_hook{nullptr};   // on_d3d12_present
std::atomic<D3D11PresentHook> g_d3d11_hook{nullptr};   // on_d3d11_present
std::atomic<D3D12ShownHook> g_d3d12_shown{nullptr};    // on_d3d12_shown

// ---- the hooks ----
std::mutex g_mutex;   // one Present at a time draws the menu
std::atomic<uint64_t> g_presents{0};   // Presents that reached the hooks
// One overlay per D3D11 device / D3D12 queue that presents (each holds a reference to it): one not presented on for
// kIdle is let go, so a device the game replaced is not kept alive by the menu.
template <class T> struct Kept { std::unique_ptr<T> overlay; std::chrono::steady_clock::time_point used; };
std::map<void*, Kept<D3D11Overlay>> g_d3d11;
std::map<void*, Kept<D3D12Overlay>> g_d3d12;
constexpr std::chrono::seconds kIdle{3};
IDXGISwapChain* g_failed_for = nullptr;   // the swap chain the menu could not be drawn on (said once)
nr::pe::SwapChainArbiter g_sc_arbiter;
thread_local bool t_inside = false;

template <class T> void let_go_idle(std::map<void*, Kept<T>>& m, std::chrono::steady_clock::time_point now) {
    for (auto it = m.begin(); it != m.end();)
        if (now - it->second.used > kIdle) it = m.erase(it);
        else ++it;
}

#include "nr_pe_menu_vk.inl"

// The queue a D3D12 swap chain was made with, as the .asi saw it made (note_swapchain_queue), in a table of our own:
// not in the swap chain's private data - set on OptiScaler's XeFG output's swap chain, that changed the frames XeFG
// generated (1/255 on every generated frame with NR at Present). Each entry holds a reference to its
// queue. Not let go by time: a swap chain that stops presenting (a minimised game) and presents again from a thread
// that executed nothing would have no other way to its queue. Let go when a swap chain is made again at the same
// address, when its queue's device is removed, and the oldest beyond kCreatedKept (a game making chain after chain).
struct CreatedQueue {
    IDXGISwapChain* sc;
    HWND hwnd;
    std::shared_ptr<ID3D12CommandQueue> queue;
    std::shared_ptr<ID3D12Device> native;
};
std::mutex g_created_mutex;
std::vector<CreatedQueue> g_created;   // oldest first
bool g_abandon_queues = false;   // set only on process exit, before static destruction
constexpr size_t kCreatedKept = 8;
// Take an owning snapshot. Do not call through a proxy while holding
// g_created_mutex, including when dropping a removed queue.
std::array<CreatedQueue, kCreatedKept> created_queues() {
    std::array<CreatedQueue, kCreatedKept> snapshot{};
    std::lock_guard<std::mutex> g(g_created_mutex);
    std::copy(g_created.begin(), g_created.end(), snapshot.begin());
    return snapshot;
}
bool same_com_object(IUnknown* a, IUnknown* b);

// Query a child for its owning device. Some device proxies return a
// native child. Keep the returned interface alive through its last use.
ID3D12Device* heap_device(ID3D12Device* owner) {
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 1;
    ID3D12DescriptorHeap* heap = nullptr;
    if (FAILED(owner->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap))) || !heap) return nullptr;
    ID3D12Device* result = nullptr;
    if (FAILED(heap->GetDevice(IID_PPV_ARGS(&result)))) release(result);
    heap->Release();
    return result;
}

// Whether queue `q` belongs to device `target` - the same object, or (a proxy device, Streamline's) the native device
// under it: the one this queue's menu overlay heap reports (`lock_held`: g_mutex held, g_d3d12 readable), else a
// one-descriptor heap made on the queue's device on the same adapter.
bool queue_on_device(ID3D12CommandQueue* q, ID3D12Device* target, bool lock_held, ID3D12Device* native = nullptr) {
    if (!q || !target || (native && native->GetDeviceRemovedReason() != S_OK)) return false;
    if (native && same_com_object(native, target)) return true;
    ID3D12Device* owner = nullptr;
    if (FAILED(q->GetDevice(IID_PPV_ARGS(&owner))) || !owner) return false;
    if (owner->GetDeviceRemovedReason() != S_OK) { owner->Release(); return false; }
    if (same_com_object(owner, target)) { owner->Release(); return true; }
    bool ok = false;
    if (lock_held) {
        const auto it = g_d3d12.find(q);
        if (it != g_d3d12.end() && it->second.overlay && it->second.overlay->rtvs) {
            ID3D12Device* nat = nullptr;
            ok = SUCCEEDED(it->second.overlay->rtvs->GetDevice(IID_PPV_ARGS(&nat))) && same_com_object(nat, target);
            release(nat);
        }
    }
    if (!ok && !native && target->GetDeviceRemovedReason() == S_OK) {
        const LUID la = owner->GetAdapterLuid(), lb = target->GetAdapterLuid();
        if (la.LowPart == lb.LowPart && la.HighPart == lb.HighPart) {
            ID3D12Device* nat = heap_device(owner);
            ok = same_com_object(nat, target);
            release(nat);
        }
    }
    owner->Release();
    return ok;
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

// The menu over this swap chain's back buffer, before its Present. Never throws.
// NR Control is drawn as OptiScaler draws its own menu (its wrapper of the real swap chain, under every proxy): at the
// system's Present, on every frame shown - the game's, and every one frame generation makes, whichever generator and
// however it makes them - on the queue the swap chain presents on, after the layers that run there. Frame generation
// never sees the menu. Drawn at the game's own Present instead (before frame generation), it was on the generated
// frames only where the generator made them from the back buffer at that Present; a generator that takes the game's
// frame earlier (a game dispatching FSR frame generation itself, DLSS-G through NGX) showed it on every other frame.
// Protected by g_mutex. A live system Present without a known queue
// must not redirect rendering onto an FG proxy's rotating buffers.
HWND g_unresolved_window = nullptr;
ULONGLONG g_unresolved_ms = 0;
std::atomic<ULONGLONG> g_system_drawn_ms{0};   // NR Control drawn at the system's Present then
std::atomic<bool> g_dxgi_suppressed{false};
// `known`: the game's own swap chain's queue (D3D12) or device (D3D11), given by draw_game while the system's Present
// has not drawn the menu for a second (it is not hooked, or sees no presents) - the menu drawn there, no hooks run;
// null: the system's Present - the hooks run, and the menu is drawn.
void draw_on(IDXGISwapChain* sc, UINT flags, IUnknown* known = nullptr) {
    if (t_inside || (flags & DXGI_PRESENT_TEST)) return;
    if (!known && g_dxgi_suppressed.load(std::memory_order_acquire)) return;
    if (!known && !is_primary_swapchain(sc)) return;
    if (!known) ++g_presents;
    t_inside = true;
    // The system's Present never waits for the menu's lock: under frame generation it is called on the generator's own
    // presenting thread, while the game's thread may hold g_mutex drawing the menu at the game's Present (draw_game, the
    // fallback) and be waiting inside the generator's swap chain (its back buffer, its index) for that very thread to
    // present - each waited for the other (FSR frame generation). Busy: the hooks still run, without the menu on this
    // present.
    std::unique_lock<std::mutex> lock(g_mutex, std::defer_lock);
    if (known) lock.lock();
    else (void)lock.try_lock();
    const auto now = std::chrono::steady_clock::now();
    const bool menu_here = lock.owns_lock();
    if (menu_here) {   // the menu's input is read from the window this swap chain presents to
        DXGI_SWAP_CHAIN_DESC wd{};
        if (SUCCEEDED(sc->GetDesc(&wd))) nr::pe::control::menu_window(wd.OutputWindow);
    }
    // the system's Present while the game's own is seen: a new game frame's first presented frame does the bookkeeping
    struct SameFrame { bool was; bool on; ~SameFrame() { if (on) t_same_frame = was; } } same{t_same_frame, false};
    if (!known && menu_here && GetTickCount64() - g_game_present_ms.load() < 1000) {
        same.on = true;
        t_same_frame = !g_game_frame_new.exchange(false);
    }
    // Refresh the presenting device before reaping idle overlays. A slow first frame or a pause must not
    // destroy its ImGui context on the very Present that is using it again. (Only under the lock: the overlays are its.)
    struct Reap { std::chrono::steady_clock::time_point now; bool owned; ~Reap() {
        if (owned) { let_go_idle(g_d3d11, now); let_go_idle(g_d3d12, now); }
    } } reap{now, lock.owns_lock()};
    const auto said = [sc, known](const char* api) {
        DXGI_SWAP_CHAIN_DESC desc{};
        sc->GetDesc(&desc);
        DXGI_COLOR_SPACE_TYPE sp = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        const bool sp_set = explicit_space(sc, desc.BufferDesc.Format, sp);
        const std::string origin = sp_set
            ? " (space_set=1, space=" + std::to_string(int(sp)) + ")"
            : " (default, no SetColorSpace1 seen)";
        say(std::string("ready to draw over ") + (known ? "the game's own " : "a ") + api + " swap chain, " + std::to_string(desc.BufferDesc.Width) + "x" +
            std::to_string(desc.BufferDesc.Height) + ", DXGI format " + std::to_string(int(desc.BufferDesc.Format)) +
            ": " + encoding_of(sc, desc.BufferDesc.Format).name + origin);
    };
    try {
        ID3D11Device* d11 = nullptr;
        ID3D12CommandQueue* q12 = nullptr;
        ID3D12Device* d12dev = nullptr;
        // A D3D12 swap chain's device is the queue it presents on where DXGI hands that out; else (DXVK's DXGI) the
        // D3D12 device, and the queue is the direct queue this thread has just executed the frame on (watch_queues).
        // Where the .asi saw the swap chain made, the queue it was made with (note_swapchain_queue). At the game's own
        // Present (draw_game, the fallback) the queue or device it was made with.
        if (known) {
            if (FAILED(known->QueryInterface(IID_PPV_ARGS(&d11))) || !d11) {
                release(d11);
                if (FAILED(known->QueryInterface(IID_PPV_ARGS(&q12)))) q12 = nullptr;
            }
            if (!d11 && !q12) { t_inside = false; return; }
            if (q12 && g_unresolved_ms && GetTickCount64() - g_unresolved_ms < 1000) {
                DXGI_SWAP_CHAIN_DESC desc{};
                if (!g_unresolved_window || FAILED(sc->GetDesc(&desc)) || desc.OutputWindow == g_unresolved_window) {
                    q12->Release();
                    if (!t_same_frame) g_game_frame_new = true;
                    t_inside = false;
                    return;
                }
            }
        } else if (!(d11 = swapchain_get_device_checked<ID3D11Device>(sc))) {
            if (!(q12 = swapchain_get_device_checked<ID3D12CommandQueue>(sc)) &&
                (d12dev = swapchain_get_device_checked<ID3D12Device>(sc))) {
                // the queue it was made with (frame generation's presenting thread may execute nothing), else the
                // direct queue this thread executed on last
                const auto created = created_queues();
                for (const auto& rec : created)
                    if (rec.sc == sc && queue_on_device(rec.queue.get(), d12dev, menu_here, rec.native.get())) {
                        q12 = rec.queue.get();
                        q12->AddRef();
                        break;
                    }
                if (ID3D12CommandQueue* last = q12 ? nullptr : last_direct_queue())
                    if (queue_on_device(last, d12dev, menu_here)) { q12 = last; q12->AddRef(); }
                if (!q12) {   // a queue a swap chain for this window was made with - only when exactly one is this device's
                    DXGI_SWAP_CHAIN_DESC wd{};
                    if (SUCCEEDED(sc->GetDesc(&wd)) && wd.OutputWindow) {
                        ID3D12CommandQueue* unique = nullptr;
                        bool ambiguous = false;
                        for (const auto& rec : created) {
                            if (rec.hwnd != wd.OutputWindow) continue;
                            auto* c = rec.queue.get();
                            if (queue_on_device(c, d12dev, menu_here, rec.native.get())) {
                                if (!unique) unique = c;
                                else if (!same_com_object(unique, c)) ambiguous = true;
                            }
                        }
                        if (unique && !ambiguous) { q12 = unique; q12->AddRef(); }
                    }
                }
                release(d12dev);
                if (!q12) {   // no frame executed on this thread yet: next Present
                    // said (the first three, then every 1000th): a Present thread of frame generation's that never
                    // executes a list would leave the menu off its frames - it would flicker
                    if (menu_here) {
                        DXGI_SWAP_CHAIN_DESC desc{};
                        g_unresolved_window = SUCCEEDED(sc->GetDesc(&desc)) ? desc.OutputWindow : nullptr;
                        g_unresolved_ms = GetTickCount64();
                    }
                    static std::atomic<uint64_t> skipped{0};
                    const uint64_t n = ++skipped;
                    if (n <= 3 || n % 1000 == 0)
                        say("a Present on thread " + std::to_string(GetCurrentThreadId()) + " has no D3D12 queue to draw on; "
                            "the menu is not on that frame (" + std::to_string(n) + " so far)");
                    t_inside = false;
                    return;
                }
            }
        }
        if (d11 && !menu_here) {   // another Present is drawing the menu now: the hook only
            if (const D3D11PresentHook hook = g_d3d11_hook.load()) hook(sc, d11);
            d11->Release();
        } else if (q12 && !menu_here) {
            if (const D3D12PresentHook hook = g_d3d12_hook.load()) {
                DXGI_SWAP_CHAIN_DESC d{};
                if (SUCCEEDED(sc->GetDesc(&d))) hook(sc, q12, int(encoding_of(sc, d.BufferDesc.Format).mode));
            }
            if (const D3D12ShownHook shown = g_d3d12_shown.load()) shown(sc, q12);
            q12->Release();
        } else if (d11) {
            auto& k = g_d3d11[d11];
            k.used = now;
            if (!k.overlay) {
                try {
                    k.overlay = std::make_unique<D3D11Overlay>(d11);
                } catch (...) {
                    d11->Release();
                    g_d3d11.erase(d11);
                    throw;
                }
                said("D3D11");
            }
            if (const D3D11PresentHook hook = known ? nullptr : g_d3d11_hook.load()) hook(sc, d11);
            d11->Release();
            g_api_name = "D3D11";
            k.overlay->present(sc);
            if (!known) g_system_drawn_ms = GetTickCount64();
        } else if (q12) {
            if (!known && g_unresolved_ms) {
                DXGI_SWAP_CHAIN_DESC desc{};
                if (!g_unresolved_window || (SUCCEEDED(sc->GetDesc(&desc)) && desc.OutputWindow == g_unresolved_window))
                    g_unresolved_ms = 0;
            }
            auto& k = g_d3d12[q12];
            k.used = now;
            if (!k.overlay) {
                ID3D12Device* d12 = nullptr;
                try {
                    if (FAILED(q12->GetDevice(IID_PPV_ARGS(&d12))) || !d12)
                        throw std::runtime_error("the swap chain's queue gives no device");
                    k.overlay = std::make_unique<D3D12Overlay>(d12, q12);
                } catch (...) {
                    release(d12);
                    q12->Release();
                    g_d3d12.erase(q12);
                    throw;
                }
                d12->Release();
                said("D3D12");
            }
            {   // a removed device (the game may end itself on it, with nothing else to see): said once, with the reason
                static bool removed_said = false;
                ID3D12Device* d12 = nullptr;
                if (!removed_said && SUCCEEDED(q12->GetDevice(IID_PPV_ARGS(&d12))) && d12) {
                    const HRESULT why = d12->GetDeviceRemovedReason();
                    if (why != S_OK) {
                        removed_said = true;
                        log("[nr] the game's D3D12 device was removed (reason 0x%08lX)", static_cast<unsigned long>(why));
                    }
                }
                release(d12);
            }
            {   // the shown hook after the menu, whether or not it was drawn (it reads what is shown); the queue let go
                struct Shown { IDXGISwapChain* sc; ID3D12CommandQueue* q; bool on; ~Shown() {
                    if (on) try { if (const D3D12ShownHook shown = g_d3d12_shown.load()) shown(sc, q); } catch (...) {}
                    q->Release();
                } } shown{sc, q12, !known};
                if (const D3D12PresentHook hook = known ? nullptr : g_d3d12_hook.load()) {
                    DXGI_SWAP_CHAIN_DESC d{};
                    if (SUCCEEDED(sc->GetDesc(&d))) hook(sc, q12, int(encoding_of(sc, d.BufferDesc.Format).mode));
                }
                g_api_name = "D3D12";
                k.overlay->present(sc);
            }
            if (!known) g_system_drawn_ms = GetTickCount64();
        } else if (g_failed_for != sc) {
            g_failed_for = sc;
            IUnknown* u = nullptr;
            ID3D12Device* d = nullptr;
            const HRESULT hu = sc->GetDevice(IID_PPV_ARGS(&u)), hd = sc->GetDevice(IID_PPV_ARGS(&d));
            char t[200];
            std::snprintf(t, sizeof t, "a swap chain whose device is neither D3D11 nor a D3D12 queue (GetDevice: IUnknown "
                          "0x%08lx, ID3D12Device 0x%08lx); the menu is not drawn on it",
                          static_cast<unsigned long>(hu), static_cast<unsigned long>(hd));
            release(u);
            release(d);
            say(t);
        }
    } catch (const std::exception& e) {
        if (g_failed_for != sc) {
            g_failed_for = sc;
            say(std::string("the menu is not drawn on this swap chain: ") + e.what());
        }
    }
    t_inside = false;
}

using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using Present1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
using SetColorSpace1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain3*, DXGI_COLOR_SPACE_TYPE);
// A D3D11 and a D3D12 swap chain may be of different classes (they are under Proton): two of each at most.
PresentFn g_present[2]{};
Present1Fn g_present1[2]{};
SetColorSpace1Fn g_colour_space[4]{};

// After the first evaluates (trace_arm): each Present step by step
template <int N> HRESULT STDMETHODCALLTYPE present_hook(IDXGISwapChain* sc, UINT interval, UINT flags) {
    const int tr = nr::pe::trace_present();
    if (tr) log("[nr] trace p%d: Present in (swap chain %p, thread %lu)", tr, static_cast<void*>(sc), GetCurrentThreadId());
    if (!(flags & DXGI_PRESENT_TEST)) observe_nested_present(sc);
    draw_on(sc, flags);
    if (tr) log("[nr] trace p%d: NR Control's part done; the Present itself next", tr);
    const HRESULT hr = g_present[N](sc, interval, flags);
    if (tr) log("[nr] trace p%d: Present out (0x%08lX)", tr, static_cast<unsigned long>(hr));
    return hr;
}
template <int N> HRESULT STDMETHODCALLTYPE present1_hook(IDXGISwapChain1* sc, UINT interval, UINT flags,
                                                         const DXGI_PRESENT_PARAMETERS* p) {
    const int tr = nr::pe::trace_present();
    if (tr) log("[nr] trace p%d: Present1 in (swap chain %p, thread %lu)", tr, static_cast<void*>(sc), GetCurrentThreadId());
    if (!(flags & DXGI_PRESENT_TEST)) observe_nested_present(sc);
    draw_on(sc, flags);
    if (tr) log("[nr] trace p%d: NR Control's part done; the Present itself next", tr);
    const HRESULT hr = g_present1[N](sc, interval, flags, p);
    if (tr) log("[nr] trace p%d: Present1 out (0x%08lX)", tr, static_cast<unsigned long>(hr));
    return hr;
}
template <int N> HRESULT STDMETHODCALLTYPE colour_space_hook(IDXGISwapChain3* sc, DXGI_COLOR_SPACE_TYPE space) {
    HRESULT hr;
    {
        const ColourScope scope(sc);
        hr = g_colour_space[N](sc, space);
    }
    if (SUCCEEDED(hr)) set_colour_space(sc, int(space), "system");
    return hr;
}

// The methods as nr_present_probe.exe found them in a process of its own (see there), hooked in the same modules here.
void install_now() {
    const std::string folder = nr::pe::module_folder();
    {
        char v[16] = {};
        const std::string ini_path = nr::u8::ini_file(folder);
        nr::u8::profile("NRControl", "SystemPresentHook", "1", v, sizeof v, ini_path.c_str());
        if (v[0] == '0' && v[1] == '\0') {
            say("[NRControl] SystemPresentHook = 0 in dlssnr-amd.ini; skipping System32\\dxgi.dll Present hooks");
            return;
        }
    }
    std::wstring probe, out;
    {
        probe = nr::u8::wide(folder + "\\dlssnr-amd\\nr_present_probe.exe");
        wchar_t tmp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tmp);
        out = std::wstring(tmp) + L"dlssnr-amd-present-" + std::to_wstring(GetCurrentProcessId()) + L".txt";
    }
    std::wstring command = L"\"" + probe + L"\" \"" + out + L"\"";
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(probe.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        say("dlssnr-amd\\nr_present_probe.exe could not be started (error " + std::to_string(GetLastError()) + "); no menu");
        return;
    }
    const DWORD waited = WaitForSingleObject(pi.hProcess, 20000);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    if (waited != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 1);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    std::ifstream in{std::filesystem::path(out)};
    std::vector<std::string> lines;
    for (std::string l; std::getline(in, l);) if (!l.empty()) lines.push_back(l);
    in.close();
    DeleteFileW(out.c_str());
    if (lines.empty()) {
        say("the swap-chain probe found nothing (exit " + std::to_string(code) + "); no menu");
        return;
    }
    const MH_STATUS init = MH_Initialize();
    if (init != MH_OK && init != MH_ERROR_ALREADY_INITIALIZED) { say("MinHook did not start; no menu"); return; }
    struct Target { const char* name; void* detour[2]; void** real[2]; int used; };
    Target targets[] = {
        {"Present", {reinterpret_cast<void*>(&present_hook<0>), reinterpret_cast<void*>(&present_hook<1>)},
         {reinterpret_cast<void**>(&g_present[0]), reinterpret_cast<void**>(&g_present[1])}, 0},
        {"Present1", {reinterpret_cast<void*>(&present1_hook<0>), reinterpret_cast<void*>(&present1_hook<1>)},
         {reinterpret_cast<void**>(&g_present1[0]), reinterpret_cast<void**>(&g_present1[1])}, 0},
    };
    std::vector<std::string> apis;
    std::vector<void*> hooked;
    for (const std::string& l : lines) {
        std::istringstream ls(l);
        std::string name, api, offset, bytes, path;
        ls >> name >> api >> offset >> bytes;
        std::getline(ls >> std::ws, path);
        if (std::find(apis.begin(), apis.end(), api) == apis.end()) apis.push_back(api);
        Target* t = nullptr;
        for (auto& c : targets) if (name == c.name) t = &c;
        if (name != "SetColorSpace1" && (!t || t->used == 2)) continue;
        wchar_t wpath[MAX_PATH * 2] = {};
        MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath, MAX_PATH * 2);
        HMODULE module = GetModuleHandleW(wpath);
        if (!module) { say(name + " is in " + path + ", which this process has not loaded; not hooked"); continue; }
        auto* base = reinterpret_cast<uint8_t*>(module);
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
        const unsigned long long at = std::strtoull(offset.c_str(), nullptr, 16);
        if (at >= nt->OptionalHeader.SizeOfImage) { say(name + ": the probe's offset is outside the module; not hooked"); continue; }
        void* fn = base + at;
        if (name == "SetColorSpace1") {
            if (!watch_system_colour(fn, "probe")) say("SetColorSpace1 could not be hooked");
            continue;
        }
        if (std::find(hooked.begin(), hooked.end(), fn) != hooked.end()) continue;   // the same class for both APIs
        char here[33] = {};
        for (int i = 0; i < 16; ++i) std::snprintf(here + 2 * i, 3, "%02x", static_cast<const unsigned char*>(fn)[i]);
        if (bytes != here) say(name + " in " + path + " is already patched in this process (another hook); hooked over it");
        if (MH_CreateHook(fn, t->detour[t->used], t->real[t->used]) != MH_OK) {
            *t->real[t->used] = nullptr;
            say(name + " could not be hooked");
            continue;
        }
        if (MH_EnableHook(fn) != MH_OK) {
            MH_RemoveHook(fn);
            *t->real[t->used] = nullptr;
            say(name + " could not be enabled");
            continue;
        }
        ++t->used;
        hooked.push_back(fn);
    }
    std::string list;
    for (const auto& a : apis) list += (list.empty() ? "" : ", ") + a;
    if (!targets[0].used) { say("Present was not hooked; no menu"); return; }
    say("DXGI Present hooks installed ([NRControl] MenuKey defaults to End; probed with " + list +
        " swap chains)");
    nr::pe::control::start_input();   // its keys from now on, not from NR's first evaluate
}

}  // namespace

void set_extra_diagnostics(void (*draw)()) { g_extra_diagnostics = draw; }
void set_extra_network(void (*draw)()) { g_extra_network = draw; }

void abandon_at_exit() {
    g_abandon_queues = true;
    for (auto& [k, v] : g_vulkan) (void)v.release();
    for (auto& [k, v] : g_d3d11) (void)v.overlay.release();
    for (auto& [k, v] : g_d3d12) (void)v.overlay.release();
}


// The swap chains with a Vulkan overlay (g_vulkan's keys), under their own lock: vulkan_forget is called from inside
// vkd3d-proton's / DXVK's vkDestroySwapchainKHR on their queue thread, and must not wait for g_mutex there - the game's
// thread may hold it drawing the menu over a D3D12 swap chain while ImGui's texture upload waits for that very queue
// (the game hung at a resize, RE Requiem demo, 11-06). Their swap chains never have a Vulkan overlay.
std::mutex g_vulkan_keys_mutex;
std::vector<std::pair<VkDevice, VkSwapchainKHR>> g_vulkan_keys;

const VkPresentInfoKHR* vulkan_present(VkInstance instance, VkPhysicalDevice physical, VkDevice device,
        VkQueue queue, uint32_t family, VkSwapchainKHR sc, VkFormat format, VkColorSpaceKHR space,
        VkExtent2D extent, const std::vector<VkImage>& images, const VkPresentInfoKHR* info) {
    std::lock_guard<std::mutex> lock(g_mutex);
    static thread_local VkPresentInfoKHR result;
    if (!info || info->swapchainCount != 1 || !info->pImageIndices || info->pImageIndices[0] >= images.size()) return nullptr;
    auto& o = g_vulkan[sc];
    // a present that waits on the menu's own semaphore is the one the menu has just drawn on (a second call down the
    // same present): not drawn again
    if (o && info->pWaitSemaphores) {
        for (uint32_t wi = 0; wi < info->waitSemaphoreCount; ++wi) {
            const VkSemaphore ws = info->pWaitSemaphores[wi];
            for (const auto& s : o->submits)
                if (s.done && s.done == ws) return nullptr;
        }
    }
    bool submitted_frame = false;
    try {
        nr::pe::control::start_input();
        if (!o) {
            {
                std::lock_guard<std::mutex> keys(g_vulkan_keys_mutex);
                g_vulkan_keys.emplace_back(device, sc);
            }
            o = std::make_unique<VulkanOverlay>();
            o->init(instance,physical,device,queue,family,format,space,extent,images);
            say("drawn over a Vulkan swap chain, " + std::to_string(extent.width) + "x" + std::to_string(extent.height) +
                ": " + o->encoding.name);
        }
        if (o->failed || !o->input()) return nullptr;
        // A shared menu image and ImGui upload buffers: finish our prior draw before changing either.
        if (o->last && vkWaitForFences(device,1,&o->last,VK_TRUE,2000000000ull)!=VK_SUCCESS) return nullptr;
        const uint32_t index=info->pImageIndices[0];
        auto& f=o->submits[index];
        if (vkWaitForFences(device,1,&f.fence,VK_TRUE,2000000000ull)!=VK_SUCCESS) return nullptr;
        vk_check(vkResetCommandBuffer(f.cmd,0),"menu reset");
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};bi.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vk_check(vkBeginCommandBuffer(f.cmd,&bi),"menu begin");
        o->record(f.cmd,index);
        ++g_drawn;
        const bool dump=vk_dump_record(*o,f.cmd,index);
        vk_check(vkEndCommandBuffer(f.cmd),"menu end");
        std::vector<VkPipelineStageFlags> waits(info->waitSemaphoreCount,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};si.waitSemaphoreCount=info->waitSemaphoreCount;
        si.pWaitSemaphores=info->pWaitSemaphores;si.pWaitDstStageMask=waits.data();si.commandBufferCount=1;si.pCommandBuffers=&f.cmd;
        si.signalSemaphoreCount=1;si.pSignalSemaphores=&f.done;
        vk_check(vkResetFences(device,1,&f.fence),"menu fence reset");
        const bool held=nr::pe::vkdevice::lock_queue_held(queue);
        const VkResult submitted=vkQueueSubmit(queue,1,&si,f.fence);
        nr::pe::vkdevice::unlock_queue_held(queue,held);
        vk_check(submitted,"menu submit");
        o->last=f.fence;
        result=*info;result.waitSemaphoreCount=1;result.pWaitSemaphores=&f.done;
        submitted_frame = true;
        if (dump && vkWaitForFences(device,1,&f.fence,VK_TRUE,2000000000ull)==VK_SUCCESS) {
            const uint32_t bpp=format==VK_FORMAT_R16G16B16A16_SFLOAT?8:4;
            dump_write(static_cast<const uint8_t*>(o->mapped),extent.width*bpp,extent.width,extent.height,
                       dump_format(format),o->encoding.mode);
            g_dump.done=true;
        }
        return &result;
    } catch (const std::exception& e) {
        if(o)o->failed=true;
        say(std::string("Vulkan menu: ")+e.what());
        return submitted_frame ? &result : nullptr;
    }
}

void vulkan_forget(VkDevice device, VkSwapchainKHR sc) {
    {   // nothing of ours on it (vkd3d-proton's, DXVK's swap chains): g_mutex not waited for (above)
        std::lock_guard<std::mutex> keys(g_vulkan_keys_mutex);
        const auto mine = [&](const std::pair<VkDevice, VkSwapchainKHR>& k) { return k.first == device && (!sc || k.second == sc); };
        if (std::none_of(g_vulkan_keys.begin(), g_vulkan_keys.end(), mine)) {
            nr::pe::receipts::collect();
            return;
        }
        g_vulkan_keys.erase(std::remove_if(g_vulkan_keys.begin(), g_vulkan_keys.end(), mine), g_vulkan_keys.end());
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    for(auto it=g_vulkan.begin();it!=g_vulkan.end();) {
        auto& o=it->second;
        if(!o || (o->device==device && (!sc || it->first==sc))) {
            // Finish the menu commands before releasing their images and views.
            if(o) {
                const bool held=nr::pe::vkdevice::lock_queue_held(o->queue);
                const VkResult idle=vkQueueWaitIdle(o->queue);
                nr::pe::vkdevice::unlock_queue_held(o->queue,held);
                if(idle!=VK_SUCCESS) (void)o.release();
            }
            it=g_vulkan.erase(it);
        } else ++it;
    }
    nr::pe::receipts::collect();
}

void watch_queues(ID3D12Device* device) {
    static std::once_flag once;
    std::call_once(once, [device] {
        if (!device || device->GetDeviceRemovedReason() != S_OK) return;
        // Streamline can wrap a second proxy. The temporary probe queue
        // only identifies ExecuteCommandLists, never presents a frame.
        static const GUID unwrap = {0xadec44e2, 0x61f0, 0x45c3, {0xad, 0x9f, 0x1b, 0x37, 0x37, 0x92, 0x84, 0xff}};
        IUnknown* inner = nullptr;
        ID3D12Device* sl = nullptr;
        if (SUCCEEDED(device->QueryInterface(unwrap, reinterpret_cast<void**>(&inner))) && inner)
            inner->QueryInterface(IID_PPV_ARGS(&sl));
        release(inner);
        ID3D12Device* owner = sl ? sl : device;
        ID3D12Device* native = heap_device(owner);
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ID3D12CommandQueue* q = nullptr;
        const HRESULT hr = (native ? native : owner)->CreateCommandQueue(&qd, IID_PPV_ARGS(&q));
        release(native);
        release(sl);
        if (FAILED(hr) || !q) {
            say("no queue to learn the swap chains' queue from; no menu over D3D12 swap chains");
            return;
        }
        // IUnknown 3, ID3D12Object 4, ID3D12DeviceChild 1, ID3D12CommandQueue: UpdateTileMappings, CopyTileMappings,
        // ExecuteCommandLists
        void* fn = nr::pe::split::unwrap_peer_queue_execute(*reinterpret_cast<void***>(q));
        q->Release();
        if (nr::hudcap::MethodHook<ExecuteFn>::install_raw(fn, &execute_hook, &g_execute) == MH_OK)
            g_queue_hook_fn.store(fn, std::memory_order_release);
        else
            say("ExecuteCommandLists could not be hooked; no menu over D3D12 swap chains");
    });
}

bool queue_hooked(void* target) {
    void* const fn = g_queue_hook_fn.load(std::memory_order_acquire);
    return fn != nullptr && (!target || fn == target);
}

void on_d3d12_present(D3D12PresentHook hook) { g_d3d12_hook.store(hook); }
void on_d3d12_shown(D3D12ShownHook hook) { g_d3d12_shown.store(hook); }
void note_swapchain_queue(IDXGISwapChain* swap_chain, ID3D12CommandQueue* queue) {
    if (!swap_chain || !queue) return;
    {   // where DXGI hands out the swap chain's queue (Windows' own DXGI) no record is needed
        ID3D12CommandQueue* own = swapchain_get_device_checked<ID3D12CommandQueue>(swap_chain);
        const bool handed = own && same_com_object(own, queue);
        release(own);
        if (handed) return;
    }
    HWND hwnd = nullptr;
    DXGI_SWAP_CHAIN_DESC sd{};
    if (SUCCEEDED(swap_chain->GetDesc(&sd))) hwnd = sd.OutputWindow;
    // A proxy may stop exposing the underlying device after setup. Obtain
    // the child owner now and retain it together with its queue.
    ID3D12Device* owner = nullptr;
    ID3D12Device* native = nullptr;
    if (SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&owner))) && owner && owner->GetDeviceRemovedReason() == S_OK)
        native = heap_device(owner);
    release(owner);
    queue->AddRef();
    const auto drop = [](auto* object) { if (object && !g_abandon_queues) object->Release(); };
    CreatedQueue record{swap_chain, hwnd, {queue, drop}, {native, drop}};
    const auto snapshot = created_queues();
    std::vector<ID3D12CommandQueue*> removed;
    for (const auto& rec : snapshot)
        if (rec.native && rec.native->GetDeviceRemovedReason() != S_OK) removed.push_back(rec.queue.get());
    std::vector<CreatedQueue> retired;
    std::lock_guard<std::mutex> g(g_created_mutex);
    for (auto it = g_created.begin(); it != g_created.end();) {
        if (it->sc == swap_chain || std::find(removed.begin(), removed.end(), it->queue.get()) != removed.end()) {
            retired.push_back(std::move(*it));
            it = g_created.erase(it);
        } else ++it;
    }
    if (g_created.size() >= kCreatedKept) {
        retired.push_back(std::move(g_created.front()));
        g_created.erase(g_created.begin());
    }
    g_created.push_back(std::move(record));
}
void draw_game(IDXGISwapChain* swap_chain, IUnknown* device, bool new_frame) {
    if (!swap_chain || !device) return;
    if (g_dxgi_suppressed.load(std::memory_order_acquire)) return;
    const ULONGLONG now = GetTickCount64();
    g_game_present_ms = now;
    if (now - g_system_drawn_ms.load() < 1000) {   // drawn at the system's Present, on every frame shown
        if (new_frame) g_game_frame_new = true;     // (its first one after this does the frame's bookkeeping)
        return;
    }
    // the fallback: drawn here, and this game frame's bookkeeping done here - not again at the system's Present when it
    // takes over (the layer rows would read "not run" for a frame)
    g_game_frame_new = false;
    t_same_frame = !new_frame;
    draw_on(swap_chain, 0, device);
    t_same_frame = false;
}
void on_d3d11_present(D3D11PresentHook hook) { g_d3d11_hook.store(hook); }
void on_execute(ExecuteObserver observer) { g_execute_observer.store(observer); }
// The startup probe and the factory detour can discover the same system
// method concurrently. They share the hook, trampoline and enable step.
bool watch_system_colour(void* fn, const char* source) {
    static std::mutex lock;
    static void* installed[4]{};
    static const SetColorSpace1Fn detours[] = {
        colour_space_hook<0>, colour_space_hook<1>, colour_space_hook<2>, colour_space_hook<3>};
    bool ok = false;
    bool newly_installed = false;
    {
        std::lock_guard<std::mutex> guard(lock);
        for (unsigned i = 0; i < 4; ++i) {
            if (installed[i] == fn) { ok = true; break; }
            if (installed[i]) continue;
            if (MH_CreateHook(fn, reinterpret_cast<void*>(detours[i]), reinterpret_cast<void**>(&g_colour_space[i])) != MH_OK)
                break;
            const auto result = MH_EnableHook(fn);
            if (result != MH_OK && result != MH_ERROR_ENABLED) {
                MH_RemoveHook(fn);
                g_colour_space[i] = nullptr;
                break;
            }
            installed[i] = fn;
            ok = true;
            newly_installed = true;
            break;
        }
    }
    if (newly_installed)
        log("[nr] DXGI SetColorSpace1 hook installed (%s, %p)", source ? source : "system", fn);
    return ok;
}

uint64_t colour_serial() {
    return g_colour_epoch.load(std::memory_order_acquire);
}
uintptr_t colour_key_of(IDXGISwapChain* sc) {
    return sc ? colour_key(sc) : 0;
}
void link_swapchains(IDXGISwapChain* a, IDXGISwapChain* b) {
    if (!a || !b || a == b) return;
    uintptr_t ka[5]{}, kb[5]{};
    const size_t na = collect_colour_keys(a, ka);
    const size_t nb = collect_colour_keys(b, kb);
    if (!na || !nb) return;
    std::lock_guard<std::mutex> lock(g_spaces_mutex);
    const uint64_t serial = g_colour_epoch.fetch_add(1, std::memory_order_acq_rel) + 1;
    for (size_t i = 0; i + 1 < na; ++i) add_colour_link_locked(ka[i], ka[i + 1], serial);
    for (size_t i = 0; i + 1 < nb; ++i) add_colour_link_locked(kb[i], kb[i + 1], serial);
    add_colour_link_locked(ka[0], kb[0], serial);
}
void link_swapchain_key(IDXGISwapChain* sc, uintptr_t peer_key) {
    if (!sc || !peer_key) return;
    uintptr_t keys[5]{};
    const size_t n = collect_colour_keys(sc, keys);
    if (!n) return;
    std::lock_guard<std::mutex> lock(g_spaces_mutex);
    const uint64_t serial = g_colour_epoch.fetch_add(1, std::memory_order_acq_rel) + 1;
    for (size_t i = 0; i + 1 < n; ++i) add_colour_link_locked(keys[i], keys[i + 1], serial);
    add_colour_link_locked(keys[0], peer_key, serial);
}
PresentScope::PresentScope(IDXGISwapChain* sc, bool enable) {
    if (!enable || !sc) return;
    observe_nested_present(sc);
    prev = t_present_outer;
    t_present_outer = snapshot_outer_swapchain(sc);
    active = true;
}
PresentScope::~PresentScope() {
    if (active) t_present_outer = prev;
}
ColourScope::ColourScope(IDXGISwapChain* sc) : prev(t_colour_outer) {
    t_colour_outer = snapshot_outer_swapchain(sc);
}
ColourScope::~ColourScope() {
    t_colour_outer = prev;
}
void set_colour_space(IDXGISwapChain* sc, int space, const char* source) {
    if (!sc) return;
    DXGI_SWAP_CHAIN_DESC desc{};
    const bool desc_ok = SUCCEEDED(sc->GetDesc(&desc));
    const auto format = desc_ok ? desc.BufferDesc.Format : DXGI_FORMAT_UNKNOWN;
    uintptr_t keys[5]{};
    const size_t n = collect_colour_keys(sc, keys);
    if (!n) return;
    const OuterSwapChain& outer = t_colour_outer;
    const bool link_outer = outer.sc && outer.sc != sc && outer.hwnd && outer.key_count > 0 &&
                            desc_ok && desc.OutputWindow == outer.hwnd;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(g_spaces_mutex);
        const auto prev = g_spaces.find(keys[0]);
        changed = (prev == g_spaces.end() || prev->second.value != DXGI_COLOR_SPACE_TYPE(space) ||
                   prev->second.format != format);
        const uint64_t serial = g_colour_epoch.fetch_add(1, std::memory_order_acq_rel) + 1;
        for (size_t i = 0; i < n; ++i) g_spaces[keys[i]] = {DXGI_COLOR_SPACE_TYPE(space), format, serial};
        for (size_t i = 0; i + 1 < n; ++i) add_colour_link_locked(keys[i], keys[i + 1], serial);
        if (link_outer) {
            add_colour_link_locked(outer.keys[0], keys[0], serial);
            for (size_t i = 0; i + 1 < outer.key_count; ++i)
                add_colour_link_locked(outer.keys[i], outer.keys[i + 1], serial);
        }
        g_space_serial.fetch_add(1, std::memory_order_release);
    }
    if (changed) {
        if (n > 1)
            log("[nr] DXGI SetColorSpace1 (%s): swap chain %p (key 0x%llx, base 0x%llx), format %u -> space %d (%s)",
                source ? source : "unknown", static_cast<void*>(sc), (unsigned long long)keys[0],
                (unsigned long long)keys[n - 1], unsigned(format), space, colour_space_name(space));
        else
            log("[nr] DXGI SetColorSpace1 (%s): swap chain %p (key 0x%llx), format %u -> space %d (%s)",
                source ? source : "unknown", static_cast<void*>(sc), (unsigned long long)keys[0],
                unsigned(format), space, colour_space_name(space));
    }
}
void new_swapchain(IDXGISwapChain* sc, uint64_t before_create) {
    if (!sc) return;
    const uintptr_t key = colour_key(sc);
    if (!key) return;
    {
        std::lock_guard<std::mutex> lock(g_spaces_mutex);
        const auto it = g_spaces.find(key);
        // A nested factory or proxy may already have set the new chain's space.
        if (it != g_spaces.end() && it->second.serial <= before_create) g_spaces.erase(it);
        g_colour_links.erase(std::remove_if(g_colour_links.begin(), g_colour_links.end(),
                                            [key, before_create](const ColourLink& e) {
                                                return e.serial <= before_create && (e.a == key || e.b == key);
                                            }),
                             g_colour_links.end());
    }
    g_new_swapchain_epoch.fetch_add(1, std::memory_order_release);
}
void forget_swapchain_key(uintptr_t key) {
    if (!key) return;
    {
        std::lock_guard<std::mutex> lock(g_spaces_mutex);
        g_spaces.erase(key);
        g_colour_links.erase(std::remove_if(g_colour_links.begin(), g_colour_links.end(),
                                            [key](const ColourLink& e) { return e.a == key || e.b == key; }),
                             g_colour_links.end());
    }
    g_new_swapchain_epoch.fetch_add(1, std::memory_order_release);
}
bool colour_space_of(IDXGISwapChain* swap_chain, unsigned format, int* space) {
    DXGI_COLOR_SPACE_TYPE found{};
    if (swap_chain && explicit_space(swap_chain, DXGI_FORMAT(format), found)) {
        *space = int(found);
        return true;
    }
    static const int forced = [] { const char* e = std::getenv("NR_TEST_COLOUR_SPACE"); return e ? std::atoi(e) : -1; }();
    if (forced < 0) return false;
    *space = forced;
    return true;
}

bool is_primary_swapchain(IDXGISwapChain* swap_chain) {
    nr::pe::SwapChainArbiter::ChangeInfo info{};
    const bool ok = g_sc_arbiter.is_primary(swap_chain, &info);
    if (info.changed && info.active_count >= 2) {
        log("[nr] Present target: swap chain %p (%ux%u, hwnd %p) chosen among %zu active swap chains",
            static_cast<void*>(info.sc), info.w, info.h, static_cast<void*>(info.hwnd), info.active_count);
    }
    return ok;
}
void set_dxgi_suppressed(bool suppressed) {
    g_dxgi_suppressed.store(suppressed, std::memory_order_release);
}

void install() {
    static std::once_flag once;
    std::call_once(once, [] {
        // Its own thread: the probe process takes a moment, which must not be spent inside the game's frame.
        std::thread([] {
            try {
                install_now();
            } catch (const std::exception& e) {
                say(std::string("no menu: ") + e.what());
            }
        }).detach();
    });
}

}  // namespace nr::pe::menu

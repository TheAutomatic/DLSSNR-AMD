// dlssnr-amd.ini: the ReShade add-on's settings, and [Preprocess] for every
// route. Re-read while the game runs.
#include <atomic>
#include "nr_path_win.hpp"
#include "nr_number.hpp"
#include "nr_pe_config.hpp"
#include "nr_pe_events.hpp"
#include "nr_ini_int4.hpp"
#include "nr_ini_network.hpp"
#include "nr_pe_log.hpp"
#include "nr_d3d12_passthrough.hpp"
#include "nr_pipeline_binary.hpp"
#include "nr_gpu_arch.hpp"   // (manual_reader: gpu_manual registered there, for the identification)

#include <windows.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace nr::pe {
namespace {

const bool number_reporting = [] {
    nr::number_error = [](const std::string& value) {
        static std::mutex mutex;
        static std::set<std::string> said;
        std::lock_guard<std::mutex> guard(mutex);
        if (said.insert(value).second) log("[nr] invalid number '%s': keeping the key's default", value.c_str());
    };
    return true;
}();

std::string trim(std::string s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

std::string lower(std::string s) {
    for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::optional<bool> parse_bool(const std::string& v) {
    const std::string s = lower(v);
    if (s == "1" || s == "true" || s == "on" || s == "yes") return true;
    if (s == "0" || s == "false" || s == "off" || s == "no") return false;
    nr::bad_number(v);
    return std::nullopt;
}

float number(const std::string& v, float lo, float hi, float def) {
    const float x = nr::parse_float(v, def);
    return std::isnan(x) ? lo : std::clamp(x, lo, hi);   // finite values are clamped to the key's range
}

uint64_t stamp_of(const std::string& path) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!nr::u8::attributes_ex(path.c_str(), &data)) return 0;
    return (uint64_t(data.ftLastWriteTime.dwHighDateTime) << 32) | data.ftLastWriteTime.dwLowDateTime;
}

// One pass field, named as OptiScaler's Pass<N><Field> (Pass2Intensity ...).
bool set_pass_field(PassOverride& o, const std::string& field, const std::string& value) {
    if (field != "automask" && field != "automatic_mask") {
        size_t end = 0; nr::parse_float(value, 0.f, &end); if (!end) return true;
    }
    if (field == "style") { const int v = nr::parse_integer<int>(value, -1); if (v >= 0 && v <= 2) o.style = v; }
    else if (field == "intensity") o.intensity = number(value, 0, 2, o.intensity.value_or(0.f));
    else if (field == "localstructure" || field == "local_structure") o.local_structure = number(value, 0, 2, o.local_structure.value_or(0.f));
    else if (field == "localtone" || field == "local_tone") o.local_tone = number(value, 0, 2, o.local_tone.value_or(0.f));
    else if (field == "skinstructure" || field == "skin_structure") o.skin_structure = number(value, -1, 2, o.skin_structure.value_or(0.f));
    else if (field == "automask" || field == "automatic_mask") { if (auto b = parse_bool(value)) o.automatic_mask = *b; }
    else return false;
    return true;
}

const char* const kCurves[] = {"none", "neutral", "reinhard", "filmic", "gt", "aces", "agx"};
const char* const kExposures[] = {"off", "auto", "fixed"};

// "Ctrl+Shift+F10" -> a virtual key and MOD_* bits; false when unreadable.
bool parse_hotkey(const std::string& text, int& vk, int& mods) {
    vk = 0; mods = 0;
    std::string rest = lower(text);
    while (!rest.empty()) {
        const auto plus = rest.find('+');
        const std::string part = trim(rest.substr(0, plus));
        rest = plus == std::string::npos ? std::string() : rest.substr(plus + 1);
        if (part == "ctrl" || part == "control") mods |= MOD_CONTROL;
        else if (part == "shift") mods |= MOD_SHIFT;
        else if (part == "alt") mods |= MOD_ALT;
        else if (vk) return false;
        else if (part.size() >= 2 && part[0] == 'f' && std::isdigit(static_cast<unsigned char>(part[1]))) {
            const int n = nr::parse_integer<int>(part.substr(1), -1);
            if (n < 1 || n > 24) return false;
            vk = VK_F1 + n - 1;
        } else if (part.size() == 1 && std::isalnum(static_cast<unsigned char>(part[0])))
            vk = std::toupper(static_cast<unsigned char>(part[0]));
        else if (part == "insert") vk = VK_INSERT;
        else if (part == "delete") vk = VK_DELETE;
        else if (part == "home") vk = VK_HOME;
        else if (part == "end") vk = VK_END;
        else if (part == "pageup") vk = VK_PRIOR;
        else if (part == "pagedown") vk = VK_NEXT;
        else if (part == "pause") vk = VK_PAUSE;
        else if (part == "scrolllock") vk = VK_SCROLL;
        else return false;
    }
    return vk != 0;
}

bool key_down(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

// The switch's cue, a WAV made here: two notes going up for on (660 -> 990 Hz), two going down for
// off (990 -> 495 Hz), 110 ms each, soft. Played on a thread of its own; winmm is loaded on first use, never
// imported, so nothing about loading this module changes.
std::vector<char> make_cue(bool on) {
    const int rate = 44100, note = rate * 11 / 100, gap = rate / 50;
    // -20 dBFS, about a system notification: quiet enough not to startle on a loud system.
    const float kLevel = 0.1f;
    const float hz[2] = {on ? 660.0f : 990.0f, on ? 990.0f : 495.0f};
    std::vector<int16_t> pcm;
    for (int k = 0; k < 2; ++k) {
        for (int i = 0; i < note; ++i) {
            const float env = std::min({1.0f, float(i) / (0.01f * rate), float(note - i) / (0.03f * rate)});
            pcm.push_back(int16_t(kLevel * 32767.0f * env * std::sin(6.2831853f * hz[k] * float(i) / float(rate))));
        }
        if (k == 0) pcm.insert(pcm.end(), size_t(gap), int16_t(0));
    }
    const uint32_t data = uint32_t(pcm.size() * 2);
    std::vector<char> wav(44 + data);
    auto put32 = [&](size_t at, uint32_t v) { std::memcpy(&wav[at], &v, 4); };
    auto put16 = [&](size_t at, uint16_t v) { std::memcpy(&wav[at], &v, 2); };
    std::memcpy(&wav[0], "RIFF", 4); put32(4, 36 + data); std::memcpy(&wav[8], "WAVEfmt ", 8);
    put32(16, 16); put16(20, 1); put16(22, 1); put32(24, uint32_t(rate)); put32(28, uint32_t(rate * 2));
    put16(32, 2); put16(34, 16); std::memcpy(&wav[36], "data", 4); put32(40, data);
    std::memcpy(&wav[44], pcm.data(), data);
    return wav;
}

// One soft note (CC_SMALL_FP8's switch cue), the same envelope and level as make_cue's.
void play_note(float hz) {
    static std::vector<char> wav;
    if (wav.empty()) {
        const int rate = 44100, note = rate * 11 / 100;
        std::vector<int16_t> pcm;
        for (int i = 0; i < note; ++i) {
            const float env = std::min({1.0f, float(i) / (0.01f * rate), float(note - i) / (0.03f * rate)});
            pcm.push_back(int16_t(0.1f * 32767.0f * env * std::sin(6.2831853f * hz * float(i) / float(rate))));
        }
        const uint32_t data = uint32_t(pcm.size() * 2);
        wav.resize(44 + data);
        auto put32 = [&](size_t at, uint32_t v) { std::memcpy(&wav[at], &v, 4); };
        auto put16 = [&](size_t at, uint16_t v) { std::memcpy(&wav[at], &v, 2); };
        std::memcpy(&wav[0], "RIFF", 4); put32(4, 36 + data); std::memcpy(&wav[8], "WAVEfmt ", 8);
        put32(16, 16); put16(20, 1); put16(22, 1); put32(24, uint32_t(rate)); put32(28, uint32_t(rate * 2));
        put16(32, 2); put16(34, 16); std::memcpy(&wav[36], "data", 4); put32(40, data);
        std::memcpy(&wav[44], pcm.data(), data);
    }
    std::thread([] {
        using PlaySoundFn = BOOL(WINAPI*)(LPCSTR, HMODULE, DWORD);
        static const PlaySoundFn play = [] {
            const HMODULE winmm = LoadLibraryW(L"winmm.dll");
            return winmm ? reinterpret_cast<PlaySoundFn>(GetProcAddress(winmm, "PlaySoundA")) : nullptr;
        }();
        if (play) play(wav.data(), nullptr, 0x0004 | 0x0002);   // SND_MEMORY | SND_NODEFAULT, synchronous
    }).detach();
}

void play_cue(bool on) {
    static const std::vector<char> cues[2] = {make_cue(false), make_cue(true)};
    std::thread([on] {
        using PlaySoundFn = BOOL(WINAPI*)(LPCSTR, HMODULE, DWORD);
        static const PlaySoundFn play = [] {
            const HMODULE winmm = LoadLibraryW(L"winmm.dll");
            return winmm ? reinterpret_cast<PlaySoundFn>(GetProcAddress(winmm, "PlaySoundA")) : nullptr;
        }();
        const DWORD kMemory = 0x0004, kNoDefault = 0x0002;   // SND_MEMORY | SND_NODEFAULT, synchronous
        if (play) play(cues[on ? 1 : 0].data(), nullptr, kMemory | kNoDefault);
    }).detach();
}

// Only while one of this process's windows has the focus.
std::atomic<uint64_t> g_hotkeys_paused_until{0};
std::atomic<uint64_t> g_nr_toggle_requests{0};
std::atomic<bool> g_nr_toggle_keyboard{false};   // the last request came from keyboard navigation (the log line)
std::atomic<HWND> g_focus_window{nullptr};

bool focused() {
    if (GetTickCount64() < g_hotkeys_paused_until.load()) return false;   // NR Control takes a key (pause_hotkeys)
    DWORD pid = 0;
    const HWND w = GetForegroundWindow();
    if (!w) return false;
    if (GetWindowThreadProcessId(w, &pid) && pid == GetCurrentProcessId()) return true;
    const HWND target = g_focus_window.load(std::memory_order_acquire);
    return target && IsWindow(target) &&
           (w == target || w == GetAncestor(target, GA_ROOT) || w == GetAncestor(target, GA_ROOTOWNER));
}

float renodx_float(const std::string& v, float def, float lo, float hi);

// Passes (fast): one method's own key (<prefix>Extrapolation / Feedback / Hybrid + Passes / HaloLimit / Fine, lower
// case) into that method's slot. `strict` (a RenoDX layer's): a value outside the range keeps the slot's default, as
// RenoDX's own keys do; else it is clamped. False when `key` is not one of them.
bool fast_method_key(const std::string& prefix, const std::string& key, const std::string& value, float passes[3],
                     bool halo[3], float fine[3], bool strict) {
    static const char* const names[] = {"extrapolation", "feedback", "hybrid"};
    for (int m = 0; m < 3; ++m) {
        const std::string head = prefix + names[m];
        if (key.compare(0, head.size(), head) != 0) continue;
        const std::string rest = key.substr(head.size());
        const float def_fine = m == 0 ? 0.f : 1.f;
        if (rest == "passes") passes[m] = strict ? renodx_float(value, 3.f, 1.f, 8.f) : number(value, 1, 8, 3.f);
        else if (rest == "halolimit") { if (auto b = parse_bool(value)) halo[m] = *b; }
        else if (rest == "fine") fine[m] = strict ? renodx_float(value, def_fine, 0.f, 2.f) : number(value, 0, 2, def_fine);
        else return false;
        return true;
    }
    return false;
}

// One key of [DlssNr] into `c` (`passes`: Passes as written, clamped by the caller). `layer`: a wilsjo2 [LayerN] of the
// ReShade route, which has the original's key names and numbers: Transfer as OptiScaler DLSS-NR numbers it (ours as 5
// and 6), WhitePointScale for WhitePoint, Preset. False when it is not one of the keys.
bool dlssnr_key(Config& c, int& passes, const std::string& key, const std::string& value, bool layer) {
    auto& k = c.controls;
    if (key == "passes" || key == "style" || key == "scalingdownscaler" || key == "transfer" || key == "reversiblemode") {
        bool ok = false; nr::parse_integer<int>(value, 0, &ok); if (!ok) return true;
    }

    if (key == "enabled") { if (auto b = parse_bool(value)) k.enabled = *b; }
    else if (key == "applymodel" || key == "apply") {
        static bool noted = false;
        if (!noted) { log("[nr] layer ApplyModel is ignored; use Compare's Apply NR"); noted = true; }
    }
    else if (key == "passes") passes = nr::parse_integer<int>(value, passes);
    else if (key == "unlockpasses") { if (auto b = parse_bool(value)) c.unlock_passes = *b; }
    else if (key == "colourlimit") { if (auto b = parse_bool(value)) c.colour_limit = *b; }
    else if (key == "workingscale" || key == "model_scale") c.model_scale = number(value, 0.25f, 2.0f, c.model_scale);
    else if (key == "downscale") {
        const std::string v = lower(value);
        if (v == "area" || v == "0") c.downscale = 0;
        else if (v == "bilinear" || v == "1") c.downscale = 1;
    }
    else if (key == "passesmode") {
        const std::string v = lower(value);
        if (v == "legacy" || v == "0") c.passes_mode = 0;
        else if (v == "fast" || v == "1") c.passes_mode = 1;
    }
    else if (key == "fastmethod") {   // as a RenoDX layer's NRFastMethod
        const std::string v = lower(value);
        if (v == "interleaved" || v == "0") c.fast_method = 0;
        else if (v == "extrapolation" || v == "1") c.fast_method = 1;
        else if (v == "feedback" || v == "2") c.fast_method = 2;
        else if (v == "hybrid" || v == "3") c.fast_method = 3;
        else if (v == "edit strength" || v == "editstrength" || v == "4") c.fast_method = 4;
    }
    else if (key == "fastinterleavedpasses") c.fast_interleaved_passes = uint32_t(number(value, 2, 8, float(c.fast_interleaved_passes)));
    else if (key == "fastinterleavedpreset") {   // 1 | 2 (another value: the default, as the .asi's wilsjo2 parse)
        const float n = number(value, 0, 9, float(nr::fast::kDefaultInterleavedPreset));
        c.fast_interleaved_preset = n == 1.f || n == 2.f ? uint32_t(n) : nr::fast::kDefaultInterleavedPreset;
    }
    else if (key == "fastinterleaveddepthdisocclusion") { if (auto b = parse_bool(value)) c.fast_interleaved_depth_disocclusion = *b; }
    else if (key == "framereuse") { if (auto b = parse_bool(value)) c.frame_reuse = *b; }
    else if (key == "framereuseframes") c.frame_reuse_frames = uint32_t(number(value, 1, 7, float(c.frame_reuse_frames)));
    else if (key == "framereusepacing") { if (auto b = parse_bool(value)) c.frame_reuse_pacing = *b; }
    else if (key == "framereusemode") {   // 0 bidirectional, 1 / 2 unidirectional split / unsplit, 3 bidirectional, unsplit
        const float n = number(value, 0, 3, float(c.frame_reuse_mode));
        c.frame_reuse_mode = n >= 2.5f ? 3u : n >= 1.5f ? 2u : n >= .5f ? 1u : 0u;
    }
    else if (fast_method_key("fast", key, value, c.fast_passes, c.fast_halo_limit, c.fast_fine, false)) {}
    else if (key == "fasteditstrength") c.fast_edit_strength = number(value, 0, 4, c.fast_edit_strength);
    else if (key == "scalingdownscaler") { const int v = nr::parse_integer<int>(value, -1); if (v >= 0 && v <= 7) k.scaling_downscaler = v; }
    else if (key == "style") { const int v = nr::parse_integer<int>(value, -1); if (v >= 0 && v <= 2) k.style = v; }
    else if (key == "intensity") k.intensity = number(value, 0, 2, k.intensity);
    else if (key == "localstructure" || key == "local_structure") k.local_structure = number(value, 0, 2, k.local_structure);
    else if (key == "localtone" || key == "local_tone") k.local_tone = number(value, 0, 2, k.local_tone);
    else if (key == "skinstructure" || key == "skin_structure") k.skin_structure = number(value, -1, 2, k.skin_structure);
    else if (key == "automask" || key == "automatic_mask") { if (auto b = parse_bool(value)) k.automatic_mask = *b; }
    else if (key == "transferstrength") k.detail_strength = number(value, 0, 2, k.detail_strength);
    else if (key == "colourstrength" || key == "colour" || key == "color") k.colour_strength = number(value, 0, 4, k.colour_strength);
    else if (key == "maxratio") k.max_ratio = number(value, 1, 8, k.max_ratio);
    else if (key == "transfer") {
        const int v = nr::parse_integer<int>(value, -1);
        k.transfer = v >= 0 && v <= 4 ? kEnlargeFromIni[v] : kEnlargeMatched;   // the ini's numbers (kEnlargeFromIni)
    }
    else if (key == "classicscaler" || key == "classic_scaler") {
        const std::string v = lower(value);
        if (v == "bilinear" || v == "0") k.classic_scaler = 0;
        else if (v == "catmullrom" || v == "catmull-rom" || v == "1") k.classic_scaler = 1;
        else if (v == "lanczos" || v == "lanczos3" || v == "2") k.classic_scaler = 2;
        else if (v == "fsr1" || v == "fsr" || v == "3") k.classic_scaler = 3;
    }
    else if (key == "posthistory") c.history = number(value, 0, 1, c.history);
    else if (key == "noiseeveryframe") { if (auto b = parse_bool(value)) k.noise_every_frame = *b; }
    else if (key == "prehistory") { if (auto b = parse_bool(value)) k.pre_history = *b; }
    else if (key == "spatialcompression") { if (auto b = parse_bool(value)) c.spatial.on = *b; }
    else if (key == "spatialcenterx") c.spatial.centre[0] = number(value, 1, 99, c.spatial.centre[0]);
    else if (key == "spatialcentery") c.spatial.centre[1] = number(value, 1, 99, c.spatial.centre[1]);
    else if (key == "spatialworkx") c.spatial.work[0] = number(value, 25, 100, c.spatial.work[0]);
    else if (key == "spatialworky") c.spatial.work[1] = number(value, 25, 100, c.spatial.work[1]);
    else if (key == "spatialoffsetx") c.spatial.offset[0] = number(value, -50, 50, c.spatial.offset[0]);
    else if (key == "spatialoffsety") c.spatial.offset[1] = number(value, -50, 50, c.spatial.offset[1]);
    else if (key == "spatialshiftx") c.spatial.shift[0] = number(value, -50, 50, c.spatial.shift[0]);
    else if (key == "spatialshifty") c.spatial.shift[1] = number(value, -50, 50, c.spatial.shift[1]);
    else if (key == "reversiblemode") { const int v = nr::parse_integer<int>(value, -1); if (v >= 0 && v <= 4) k.reversible_mode = v; }
    else if (key == "replacedetailstrength") k.replace_detail = number(value, 0, 2, k.replace_detail);
    else if (key == "skinprotection") { if (auto b = parse_bool(value)) k.skin_protection = *b; }
    else if (key == "skindetail") k.skin_detail = number(value, 0, 1, k.skin_detail);
    else if (key == "skincolour" || key == "skincolor") k.skin_colour = number(value, 0, 1, k.skin_colour);
    else if (key == "environmentdetail") k.environment_detail = number(value, 0, 1, k.environment_detail);
    else if (key == "environmentcolour" || key == "environmentcolor") k.environment_colour = number(value, 0, 1, k.environment_colour);
    else if (key == "whitepoint" || key == "white_point" || (layer && key == "whitepointscale"))
        c.white_point = number(value, 0.01f, 100.0f, c.white_point);
    else if (layer && key == "preset") {}   // the model's creation hint: our model records it only
    else if (key == "motionvectors") {
        const std::string v = lower(value);
        if (v == "vort") c.motion_vectors = 0;
        else if (v == "lumenite") c.motion_vectors = 1;
    } else if (!layer && key == "directpresent") {
        const std::string v = lower(value);
        if (v == "off" || v == "false" || v == "0") c.direct_present = 0;
        else if (v == "auto" || v == "1") c.direct_present = 1;
        else if (v == "always" || v == "true" || v == "2") c.direct_present = 2;
    }
    else if (key.rfind("pass", 0) == 0 && key.size() > 5 && std::isdigit(static_cast<unsigned char>(key[4]))) {
        // Pass<N><Field>, or the old pass<N>_<field>.
        size_t end = 4;
        while (end < key.size() && std::isdigit(static_cast<unsigned char>(key[end]))) ++end;
        const int n = std::atoi(key.substr(4, end - 4).c_str());
        std::string field = key.substr(end);
        if (!field.empty() && field.front() == '_') field.erase(0, 1);
        if (n >= 2 && n <= kMaxPasses) set_pass_field(c.pass[size_t(n) - 2], field, value);
    }
    else return false;
    return true;
}

// What parse() and layer_config() do once every key is in.
void finish(Config& c, int passes) {
    c.controls.passes = std::clamp(passes, 1, c.pass_limit());
    c.resolve();
}

// Parse one file into `c`. Returns false if it could not be opened. `legacy`
// is set when the file uses the old lowercase keys (before 2026-09-23).
bool parse(const std::string& path, Config& c, bool& legacy) {
    FILE* file = nr::u8::fopen(path.c_str(), "r");
    if (!file) return false;
    int passes = c.controls.passes;
    bool section = false;
    std::string name;   // the current section, lower case
    char line[512];
    while (std::fgets(line, sizeof line, file)) {
        std::string text = line;
        const auto comment = text.find_first_of(";#");
        if (comment != std::string::npos) text = text.substr(0, comment);
        text = trim(text);
        if (text.empty()) continue;
        if (text.front() == '[') {
            section = true;
            name = lower(trim(text.substr(1, text.find(']') == std::string::npos ? std::string::npos
                                                                                 : text.find(']') - 1)));
            continue;
        }
        const auto equals = text.find('=');
        if (equals == std::string::npos) continue;
        const std::string key = lower(trim(text.substr(0, equals)));
        const std::string value = trim(text.substr(equals + 1));
        if (name == "preprocess") { parse_preprocess_key(c.preprocess, key, value); continue; }
        if (name == "renodx") { parse_renodx_key(c.renodx, key, value); continue; }
        if (name == "log") {
            if (key == "enabled") { if (auto b = parse_bool(value)) c.log_enabled = *b; }
            else if (key == "clearonstart") { if (auto b = parse_bool(value)) c.log_clear = *b; }
            continue;
        }
        if (name == "network") {
            auto& n = c.network;
            if (key == "model") { if (const int m = nr::network_choice(value); m >= 0) n.model = m; }
            else if (key == "hotkey") n.hotkey = value;
            else if (key == "sound") { if (auto b = parse_bool(value)) n.sound = *b; }
            else if (key == "residency") {
                const std::string v = lower(value);
                for (int r = 0; r < 4; ++r) if (v == residency_name(r)) n.residency = r;
            }
            else if (key == "motion without depth") { if (auto b = parse_bool(value)) n.motion_without_depth = *b; }
            else if (key == "resize history") { if (auto b = parse_bool(value)) n.resize_history = *b; }
            else if (key == "style grade") { if (auto b = parse_bool(value)) n.style_grade = *b; }
            else if (key == "style grade acceleration") { if (auto b = parse_bool(value)) n.style_grade_accel = *b; }
            else if (key == "memory guard") { if (auto b = parse_bool(value)) n.memory_guard = *b; }
            else if (key == "history precision") {
                const std::string v = lower(value);
                if (v == "16" || v == "fp16" || v == "half" || v == "rgba16f") n.history_f16 = true;
                if (v == "32" || v == "fp32" || v == "full" || v == "rgba32f") n.history_f16 = false;
            }
            else if (key == "osd") {
                const std::string v = lower(value);
                for (int o = 0; o < 4; ++o) if (v == osd_name(o)) n.osd = o;
            }
            continue;
        }
        // an optimized network's level of its optimized layers: Layers in the section of its codename
        if (name == "cc_silver_aardwold_optimized" || name == "cc_small_fp8_optimized") {
            if (key == "layers")
                if (const int v = nr::layers_value(value); v >= 0)
                    (name == "cc_small_fp8_optimized" ? c.network.small_fp8_layers : c.network.silver_aardwold_layers) = v;
            continue;
        }
        // "auto" (every [wilsjo2] key a new file writes): the key's default, as layer_config takes it - not a bad number
        if (value.empty() || lower(value) == "auto") continue;
        // Anything else (the old module's placement/overlay/hooks/intercept/
        // menu_key/toggle_key/spoof_nvidia) is ignored and dropped on save.
        dlssnr_key(c, passes, key, value, false);
    }
    std::fclose(file);
    legacy = !section;
    if (legacy && passes > 3) c.unlock_passes = true;   // the old file allowed up to 16
    finish(c, passes);
    c.network.model = nr::network_with_levels(c.network.model, c.network.silver_aardwold_layers, c.network.small_fp8_layers);
    return true;
}

// RenoDX's SanitizeFloatKey / SanitizeEnumKey: a value outside [lo, hi] (or not a number) is the default.
float renodx_float(const std::string& v, float def, float lo, float hi) {
    size_t end = 0;
    const float x = nr::parse_float(v, def, &end);
    return end != 0 && std::isfinite(x) && x >= lo && x <= hi ? x : def;
}
uint32_t renodx_enum(const std::string& v, uint32_t def, uint32_t lo, uint32_t hi) {
    bool ok = false;
    const uint32_t x = nr::parse_integer<uint32_t>(v, def, &ok);
    return ok && x >= lo && x <= hi ? x : def;
}

// The [Preprocess] section of `path` alone into `p`. False if it could not be opened.
bool parse_preprocess_file(const std::string& path, PreprocessConfig& p) {
    FILE* file = nr::u8::fopen(path.c_str(), "r");
    if (!file) return false;
    std::string name;
    char line[512];
    while (std::fgets(line, sizeof line, file)) {
        std::string text = line;
        const auto comment = text.find_first_of(";#");
        if (comment != std::string::npos) text = text.substr(0, comment);
        text = trim(text);
        if (text.empty()) continue;
        if (text.front() == '[') {
            const auto close = text.find(']');
            name = lower(trim(text.substr(1, close == std::string::npos ? std::string::npos : close - 1)));
            continue;
        }
        const auto equals = text.find('=');
        if (equals == std::string::npos || name != "preprocess") continue;
        parse_preprocess_key(p, lower(trim(text.substr(0, equals))), trim(text.substr(equals + 1)));
    }
    std::fclose(file);
    return true;
}

}  // namespace

bool parse_preprocess_key(PreprocessConfig& p, const std::string& key, const std::string& value) {
    auto& v = p.values;
    const std::string low = lower(value);
    if (key == "enabled") { if (auto b = parse_bool(value)) v.enabled = *b; }
    else if (key == "exposure") {
        bool found = false;
        for (int i = 0; i < 3; ++i) if (low == kExposures[i]) { v.exposure = i; found = true; }
        if (!found) nr::bad_number(value);
    } else if (key == "exposurebias") v.bias_ev = number(value, -8, 8, v.bias_ev);
    else if (key == "curve") {
        bool found = false;
        for (int i = 0; i < 7; ++i) if (low == kCurves[i]) { v.curve = i; found = true; }
        if (!found) nr::bad_number(value);
    } else if (key == "contrast") v.contrast = number(value, 0.5f, 2, v.contrast);
    else if (key == "saturation") v.saturation = number(value, 0.05f, 2, v.saturation);
    else if (key == "inverse") { if (auto b = parse_bool(value)) v.inverse = *b; }
    else if (key == "hotkey") p.hotkey = value;
    else if (key == "sound") { if (auto b = parse_bool(value)) p.sound = *b; }
    else return false;
    return true;
}

// The field behind nr_renodx_keys.hpp's key `index` (renodx_keys::Kind says its type).
void* renodx_field(RenoDXConfig& r, int index) {
    auto& v = r.values;
    switch (index) {
        case 0: return &r.enabled;
        case 1: return &v.nr_enabled;
        case 2: return &r.toggle_key;
        case 3: return &v.hook_point;
        case 4: return &v.intensity;
        case 5: return &v.style;
        case 6: return &v.local_tone;
        case 7: return &v.local_structure;
        case 8: return &v.skin_structure;
        case 9: return &v.auto_mask;
        case 10: return &v.skin_independent;
        case 11: return &v.passes;
        case 12: return &v.unlock_passes;
        case 13: return &v.chained_history;
        case 14: return &v.pass_transfer[0];
        case 15: return &v.pass_color[0];
        case 16: return &v.pass_intensity[0];
        case 17: return &v.pass_follow[0];
        case 18: return &v.pass_style[0];
        case 19: return &v.pass_local_tone[0];
        case 20: return &v.pass_local_structure[0];
        case 21: return &v.pass_skin_structure[0];
        case 22: return &v.pass_auto_mask[0];
        case 23: return &v.pass_transfer[1];
        case 24: return &v.pass_color[1];
        case 25: return &v.pass_intensity[1];
        case 26: return &v.pass_follow[1];
        case 27: return &v.pass_style[1];
        case 28: return &v.pass_local_tone[1];
        case 29: return &v.pass_local_structure[1];
        case 30: return &v.pass_skin_structure[1];
        case 31: return &v.pass_auto_mask[1];
        case 32: return &v.pass_transfer[2];
        case 33: return &v.pass_color[2];
        case 34: return &v.pass_intensity[2];
        case 35: return &v.pass_follow[2];
        case 36: return &v.pass_style[2];
        case 37: return &v.pass_local_tone[2];
        case 38: return &v.pass_local_structure[2];
        case 39: return &v.pass_skin_structure[2];
        case 40: return &v.pass_auto_mask[2];
        case 41: return &v.color_strength;
        case 42: return &v.transfer_strength;
        case 43: return &v.chroma_clamp_stops;
        case 44: return &v.transfer_mode;
        case 45: return &v.style_highlight_guard;
        case 46: return &v.detail_stability;
        case 47: return &v.resolution_scale;
        case 48: return &v.follow_input_res;
        case 49: return &v.look_upsample;
        case 50: return &v.look_mode;
        case 51: return &v.look_strength;
        case 52: return &v.look_brighten;
        case 53: return &v.look_darken;
        case 54: return &v.look_colour;
        case 55: return &v.look_hue;
        case 56: return &v.look_shadows;
        case 57: return &v.look_midtones;
        case 58: return &v.look_highlights;
        case 59: return &v.look_max_brighten;
        case 60: return &v.look_max_darken;
        case 61: return &v.look_max_colour;
        case 62: return &v.look_tone;
        case 63: return &v.look_detail;
        case 64: return &v.look_detail_radius;
        case 65: return &v.look_halo;
        case 66: return &v.look_halo_bright;
        case 67: return &v.look_stabilize;
        case 68: return &v.look_stabilize_ms;
        case 69: return &v.look_stabilize_detail;
        case 70: return &v.sdr_black_restore;
        case 71: return &v.display_pedestal;
        case 72: return &v.codec_mode;
        case 73: return &v.neural_floor_guard;
        case 74: return &v.source_encoding;
        case 75: return &v.linear_unit_nits;
        case 76: return &v.proxy_anchor_nits;
        case 77: return &v.paper_white_scale;
        case 78: return &v.diffuse_white_nits;
        case 79: return &v.pq_calibration;
        case 80: return &v.feed_mode;
        case 81: return &v.present_encoding;
        case 82: return &v.present_white_nits;
        case 83: return &v.present_white_source;
        case 84: return &v.norm_governor;
        case 85: return &v.norm_cut_aware;
        case 86: return &v.norm_attack_stops;
        case 87: return &v.norm_release_stops;
        case 88: return &v.norm_slew_stops;
        case 89: return &v.present_guides;
        case 90: return &v.depth_mode;
        case 91: return &v.mvec_scale_x;
        case 92: return &v.mvec_scale_y;
        case 93: return &r.screenshot_key;
        case 94: return &r.screenshot_source;
        case 95: return &r.screenshot_format;
        case 96: return &r.screenshot_layout;
        case 97: return &r.screenshot_jpeg_quality;
        case 98: return &r.screenshot_max_mb;
        case 99: return &v.noise_every_frame;
        case 100: return &r.output_rect;
        case 101: return &v.present_frames;
        case 102: return &v.present_fg_source;
        case 103: return &v.passes_mode;
        case 104: return &v.fast_passes[0];
        case 105: return &v.fast_method;
        case 106: return &v.fast_halo_limit[0];
        case 107: return &v.fast_fine[0];
        case 108: return &v.fast_edit_strength;
        case 109: return &v.fast_passes[1];
        case 110: return &v.fast_halo_limit[1];
        case 111: return &v.fast_fine[1];
        case 112: return &v.fast_passes[2];
        case 113: return &v.fast_halo_limit[2];
        case 114: return &v.fast_fine[2];
        case 115: return &v.fast_interleaved_passes;
        case 116: return &v.fast_interleaved_preset;
        case 117: return &v.frame_reuse;
        case 118: return &v.fast_interleaved_depth_disocclusion;
        case 119: return &v.pre_history;
        case 120: return &v.post_history;
        case 121: return &v.spatial;
        case 122: return &v.spatial_centre[0];
        case 123: return &v.spatial_centre[1];
        case 124: return &v.spatial_work[0];
        case 125: return &v.spatial_work[1];
        case 126: return &v.spatial_offset[0];
        case 127: return &v.spatial_offset[1];
        case 128: return &v.spatial_shift[0];
        case 129: return &v.spatial_shift[1];
        case 130: return &v.spatial_upsample;
        case 131: return &v.frame_reuse_mode;
        case 132: return &v.frame_reuse_frames;
        case 133: return &v.frame_reuse_pacing;
        case 134: return &v.il_antighost;
        case 135: return &v.il_debug;
        default: return nullptr;
    }
}

bool parse_renodx_key(RenoDXConfig& r, const std::string& key, const std::string& value) {
    auto& v = r.values;
    const renodx::Settings d{};
    if (key == "enabled") { if (auto b = parse_bool(value)) { r.enabled = *b; r.enabled_given = true; } }
    else if (key == "neuraluplift") { if (auto b = parse_bool(value)) v.nr_enabled = *b; }
    else if (key == "nrtogglekey") r.toggle_key = value;
    else if (key == "nroutputrect") r.output_rect = renodx_enum(value, 1, 0, 2);
    else if (key == "nrhookpoint") v.hook_point = renodx_enum(value, d.hook_point, 0, 2);
    else if (key == "nrintensity") v.intensity = renodx_float(value, d.intensity, 0.0f, 2.0f);
    else if (key == "nrstyle") v.style = renodx_enum(value, d.style, 0, 2);
    else if (key == "nrlocaltone") v.local_tone = renodx_float(value, d.local_tone, 0.0f, 2.0f);
    else if (key == "nrlocalstructure") v.local_structure = renodx_float(value, d.local_structure, 0.0f, 2.0f);
    else if (key == "nrskinstructure") v.skin_structure = renodx_float(value, d.skin_structure, -1.0f, 1.0f);
    else if (key == "nrautomask") { if (auto b = parse_bool(value)) v.auto_mask = *b; }
    else if (key == "nrskinindependent") { if (auto b = parse_bool(value)) v.skin_independent = *b; }
    else if (key == "nrpassesmode") {
        const auto mode = lower(value);
        if (mode == "legacy") v.passes_mode = 0;
        else if (mode == "fast") v.passes_mode = 1;
        else nr::bad_number(value);
    }
    else if (key == "nrfastmethod") v.fast_method = renodx_enum(value, d.fast_method, 0, 4);
    else if (key == "nrfastinterleavedpasses") v.fast_interleaved_passes = renodx_enum(value, d.fast_interleaved_passes, 2, 8);
    else if (key == "nrfastinterleavedpreset") v.fast_interleaved_preset = renodx_enum(value, d.fast_interleaved_preset, 1, 2);
    else if (key == "nrfastinterleaveddepthdisocclusion") { if (auto b = parse_bool(value)) v.fast_interleaved_depth_disocclusion = *b; }
    else if (key == "nrilhist") { if (auto b = parse_bool(value)) v.il_hist = *b; }
    else if (key == "nrilantighost") { if (auto b = parse_bool(value)) v.il_antighost = *b; }
    else if (key == "nriltrust") { if (auto b = parse_bool(value)) v.il_trust = *b; }
    else if (key == "nrilvtrust") { if (auto b = parse_bool(value)) v.il_vtrust = *b; }
    else if (key == "nrilvlin") v.il_vlin = renodx_enum(value, d.il_vlin, 0, 2);
    else if (key == "nrilvprev") v.il_vprev = renodx_enum(value, d.il_vprev, 0, 2);
    else if (key == "nrilbox") { if (auto b = parse_bool(value)) v.il_box = *b; }
    else if (key == "nrilboxk0") v.il_box_k0 = renodx_float(value, d.il_box_k0, 0.0f, 1.0f);
    else if (key == "nrilboxk1") v.il_box_k1 = renodx_float(value, d.il_box_k1, 0.0f, 1.0f);
    else if (key == "nriljudge") { if (auto b = parse_bool(value)) v.il_judge = *b; }
    else if (key == "nriljudgek0") v.il_judge_k0 = renodx_float(value, d.il_judge_k0, 0.0f, 4.0f);
    else if (key == "nriljudgek1") v.il_judge_k1 = renodx_float(value, d.il_judge_k1, 0.0f, 4.0f);
    else if (key == "nrilfill") { if (auto b = parse_bool(value)) v.il_fill = *b; }
    else if (key == "nrildfill") { if (auto b = parse_bool(value)) v.il_dfill = *b; }
    else if (key == "nriledge") { if (auto b = parse_bool(value)) v.il_edge = *b; }
    else if (key == "nrildepth") {
        bool ok = false;
        const int32_t x = nr::parse_integer<int32_t>(value, d.il_depth, &ok);
        if (ok && x >= -1 && x <= 3) v.il_depth = x;
    }
    else if (key == "nrildebug") v.il_debug = renodx_enum(value, d.il_debug, 0, 3);
    else if (fast_method_key("nrfast", key, value, v.fast_passes, v.fast_halo_limit, v.fast_fine, true)) {}
    else if (key == "nrfasteditstrength") v.fast_edit_strength = renodx_float(value, d.fast_edit_strength, 0.f, 4.f);
    else if (key == "nrpasses") v.passes = renodx_enum(value, d.passes, 1, 30);
    else if (key == "nrunlockpasses") { if (auto b = parse_bool(value)) v.unlock_passes = *b; }
    else if (key == "nrframereuse") { if (auto b = parse_bool(value)) v.frame_reuse = *b; }
    else if (key == "nrframereusemode") v.frame_reuse_mode = renodx_enum(value, d.frame_reuse_mode, 0, 3);
    else if (key == "nrframereuseframes") v.frame_reuse_frames = renodx_enum(value, d.frame_reuse_frames, 1, 7);
    else if (key == "nrframereusepacing") { if (auto b = parse_bool(value)) v.frame_reuse_pacing = *b; }
    else if (key == "nrchainedhistory") { if (auto b = parse_bool(value)) v.chained_history = *b; }
    else if (key == "nrnoiseeveryframe") { if (auto b = parse_bool(value)) v.noise_every_frame = *b; }
    else if (key == "nrprehistory") { if (auto b = parse_bool(value)) v.pre_history = *b; }
    else if (key == "nrposthistory") v.post_history = renodx_float(value, d.post_history, 0.0f, 1.0f);
    else if (key == "nrpass2transfer") v.pass_transfer[0] = renodx_float(value, d.pass_transfer[0], 0.0f, 1.0f);
    else if (key == "nrpass2color") v.pass_color[0] = renodx_float(value, d.pass_color[0], 0.0f, 1.0f);
    else if (key == "nrpass2intensity") v.pass_intensity[0] = renodx_float(value, d.pass_intensity[0], 0.0f, 2.0f);
    else if (key == "nrpass2followpass1") { if (auto b = parse_bool(value)) v.pass_follow[0] = *b; }
    else if (key == "nrpass2style") v.pass_style[0] = renodx_enum(value, d.pass_style[0], 0, 2);
    else if (key == "nrpass2localtone") v.pass_local_tone[0] = renodx_float(value, d.pass_local_tone[0], 0.0f, 2.0f);
    else if (key == "nrpass2structure") v.pass_local_structure[0] = renodx_float(value, d.pass_local_structure[0], 0.0f, 2.0f);
    else if (key == "nrpass2skin") v.pass_skin_structure[0] = renodx_float(value, d.pass_skin_structure[0], -1.0f, 1.0f);
    else if (key == "nrpass2automask") { if (auto b = parse_bool(value)) v.pass_auto_mask[0] = *b; }
    else if (key == "nrpass3transfer") v.pass_transfer[1] = renodx_float(value, d.pass_transfer[1], 0.0f, 1.0f);
    else if (key == "nrpass3color") v.pass_color[1] = renodx_float(value, d.pass_color[1], 0.0f, 1.0f);
    else if (key == "nrpass3intensity") v.pass_intensity[1] = renodx_float(value, d.pass_intensity[1], 0.0f, 2.0f);
    else if (key == "nrpass3followpass1") { if (auto b = parse_bool(value)) v.pass_follow[1] = *b; }
    else if (key == "nrpass3style") v.pass_style[1] = renodx_enum(value, d.pass_style[1], 0, 2);
    else if (key == "nrpass3localtone") v.pass_local_tone[1] = renodx_float(value, d.pass_local_tone[1], 0.0f, 2.0f);
    else if (key == "nrpass3structure") v.pass_local_structure[1] = renodx_float(value, d.pass_local_structure[1], 0.0f, 2.0f);
    else if (key == "nrpass3skin") v.pass_skin_structure[1] = renodx_float(value, d.pass_skin_structure[1], -1.0f, 1.0f);
    else if (key == "nrpass3automask") { if (auto b = parse_bool(value)) v.pass_auto_mask[1] = *b; }
    else if (key == "nrpass4transfer") v.pass_transfer[2] = renodx_float(value, d.pass_transfer[2], 0.0f, 1.0f);
    else if (key == "nrpass4color") v.pass_color[2] = renodx_float(value, d.pass_color[2], 0.0f, 1.0f);
    else if (key == "nrpass4intensity") v.pass_intensity[2] = renodx_float(value, d.pass_intensity[2], 0.0f, 2.0f);
    else if (key == "nrpass4followpass1") { if (auto b = parse_bool(value)) v.pass_follow[2] = *b; }
    else if (key == "nrpass4style") v.pass_style[2] = renodx_enum(value, d.pass_style[2], 0, 2);
    else if (key == "nrpass4localtone") v.pass_local_tone[2] = renodx_float(value, d.pass_local_tone[2], 0.0f, 2.0f);
    else if (key == "nrpass4structure") v.pass_local_structure[2] = renodx_float(value, d.pass_local_structure[2], 0.0f, 2.0f);
    else if (key == "nrpass4skin") v.pass_skin_structure[2] = renodx_float(value, d.pass_skin_structure[2], -1.0f, 1.0f);
    else if (key == "nrpass4automask") { if (auto b = parse_bool(value)) v.pass_auto_mask[2] = *b; }
    else if (key == "nrcolorstrength") v.color_strength = renodx_float(value, d.color_strength, 0.0f, 1.0f);
    else if (key == "nrtransferstrength") v.transfer_strength = renodx_float(value, d.transfer_strength, 0.0f, 1.0f);
    else if (key == "nrchromaclamp") v.chroma_clamp_stops = renodx_float(value, d.chroma_clamp_stops, 0.25f, 2.0f);
    else if (key == "nrtransfermode") v.transfer_mode = renodx_enum(value, d.transfer_mode, 0, 1);
    else if (key == "nrstylehighlightguard") v.style_highlight_guard = renodx_float(value, d.style_highlight_guard, 0.0f, 2.0f);
    else if (key == "nrdetailstability") v.detail_stability = renodx_enum(value, d.detail_stability, 0, 2);
    else if (key == "nrresolutionscale") v.resolution_scale = renodx_float(value, d.resolution_scale, 0.33f, 1.0f);
    else if (key == "nrfollowinputres") { if (auto b = parse_bool(value)) v.follow_input_res = *b; }
    else if (key == "nrspatialcompression") { if (auto b = parse_bool(value)) v.spatial = *b; }
    else if (key == "nrspatialcenterx") v.spatial_centre[0] = renodx_float(value, d.spatial_centre[0], 1.0f, 99.0f);
    else if (key == "nrspatialcentery") v.spatial_centre[1] = renodx_float(value, d.spatial_centre[1], 1.0f, 99.0f);
    else if (key == "nrspatialworkx") v.spatial_work[0] = renodx_float(value, d.spatial_work[0], 25.0f, 100.0f);
    else if (key == "nrspatialworky") v.spatial_work[1] = renodx_float(value, d.spatial_work[1], 25.0f, 100.0f);
    else if (key == "nrspatialoffsetx") v.spatial_offset[0] = renodx_float(value, d.spatial_offset[0], -50.0f, 50.0f);
    else if (key == "nrspatialoffsety") v.spatial_offset[1] = renodx_float(value, d.spatial_offset[1], -50.0f, 50.0f);
    else if (key == "nrspatialshiftx") v.spatial_shift[0] = renodx_float(value, d.spatial_shift[0], -50.0f, 50.0f);
    else if (key == "nrspatialshifty") v.spatial_shift[1] = renodx_float(value, d.spatial_shift[1], -50.0f, 50.0f);
    else if (key == "nrspatialupsample") v.spatial_upsample = renodx_enum(value, d.spatial_upsample, 0, 1);
    else if (key == "nrlookupsample") v.look_upsample = renodx_enum(value, d.look_upsample, 0, 3);
    else if (key == "nrlookmode") { if (auto b = parse_bool(value)) v.look_mode = *b; }
    else if (key == "nrlookstrength") v.look_strength = renodx_float(value, d.look_strength, 0.0f, 2.0f);
    else if (key == "nrlookbrighten") v.look_brighten = renodx_float(value, d.look_brighten, 0.0f, 2.0f);
    else if (key == "nrlookdarken") v.look_darken = renodx_float(value, d.look_darken, 0.0f, 2.0f);
    else if (key == "nrlookcolour") v.look_colour = renodx_float(value, d.look_colour, 0.0f, 2.0f);
    else if (key == "nrlookhue") v.look_hue = renodx_float(value, d.look_hue, 0.0f, 2.0f);
    else if (key == "nrlookshadows") v.look_shadows = renodx_float(value, d.look_shadows, 0.0f, 2.0f);
    else if (key == "nrlookmidtones") v.look_midtones = renodx_float(value, d.look_midtones, 0.0f, 2.0f);
    else if (key == "nrlookhighlights") v.look_highlights = renodx_float(value, d.look_highlights, 0.0f, 2.0f);
    else if (key == "nrlookmaxbrighten") v.look_max_brighten = renodx_float(value, d.look_max_brighten, 0.0f, 4.0f);
    else if (key == "nrlookmaxdarken") v.look_max_darken = renodx_float(value, d.look_max_darken, 0.0f, 4.0f);
    else if (key == "nrlookmaxcolour") v.look_max_colour = renodx_float(value, d.look_max_colour, 0.0f, 2.0f);
    else if (key == "nrlooktone") v.look_tone = renodx_float(value, d.look_tone, 0.0f, 2.0f);
    else if (key == "nrlookdetail") v.look_detail = renodx_float(value, d.look_detail, 0.0f, 2.0f);
    else if (key == "nrlookdetailradius") v.look_detail_radius = renodx_float(value, d.look_detail_radius, 0.25f, 4.0f);
    else if (key == "nrlookhalo") v.look_halo = renodx_float(value, d.look_halo, 0.0f, 1.0f);
    else if (key == "nrlookhalobrightside") v.look_halo_bright = renodx_float(value, d.look_halo_bright, 0.0f, 1.0f);
    else if (key == "nrlookstabilize") v.look_stabilize = renodx_enum(value, d.look_stabilize, 0, 2);
    else if (key == "nrlookstabilizems") v.look_stabilize_ms = renodx_float(value, d.look_stabilize_ms, 10.0f, 250.0f);
    else if (key == "nrlookstabilizedetail") { if (auto b = parse_bool(value)) v.look_stabilize_detail = *b; }
    else if (key == "nrsdrblackrestore") v.sdr_black_restore = renodx_enum(value, d.sdr_black_restore, 0, 3);
    else if (key == "nrdisplaypedestal") v.display_pedestal = renodx_enum(value, d.display_pedestal, 0, 3);
    else if (key == "nrcodecmode") v.codec_mode = renodx_enum(value, d.codec_mode, 0, 3);
    else if (key == "nrneuralfloorguard") { if (auto b = parse_bool(value)) v.neural_floor_guard = *b; }
    else if (key == "nrsourceencoding") v.source_encoding = renodx_enum(value, d.source_encoding, 0, 3);
    else if (key == "nrlinearunitnits") v.linear_unit_nits = renodx_float(value, d.linear_unit_nits, 0.0f, 10000.0f);
    else if (key == "nrproxyanchor") v.proxy_anchor_nits = renodx_float(value, d.proxy_anchor_nits, 0.5f, 32.0f);
    else if (key == "nrpaperwhitescale") v.paper_white_scale = renodx_float(value, d.paper_white_scale, 0.005f, 16.0f);
    else if (key == "nrdiffusewhitenits") v.diffuse_white_nits = renodx_float(value, d.diffuse_white_nits, 80.0f, 1000.0f);
    else if (key == "nrpqcalibration") v.pq_calibration = renodx_float(value, d.pq_calibration, 0.005f, 16.0f);
    else if (key == "nrfeedmode") v.feed_mode = renodx_enum(value, d.feed_mode, 0, 2);
    else if (key == "nrpresentencoding") v.present_encoding = renodx_enum(value, d.present_encoding, 0, 3);
    else if (key == "nrpresentwhitenits") v.present_white_nits = renodx_float(value, d.present_white_nits, 0.0f, 10000.0f);
    else if (key == "nrpresentwhitesource") v.present_white_source = renodx_enum(value, d.present_white_source, 0, 1);
    else if (key == "nrnormgovernor") v.norm_governor = renodx_enum(value, d.norm_governor, 0, 2);
    else if (key == "nrnormcutaware") { if (auto b = parse_bool(value)) v.norm_cut_aware = *b; }
    else if (key == "nrnormattackstops") v.norm_attack_stops = renodx_float(value, d.norm_attack_stops, 0.1f, 64.0f);
    else if (key == "nrnormreleasestops") v.norm_release_stops = renodx_float(value, d.norm_release_stops, 0.05f, 16.0f);
    else if (key == "nrnormslewstops") v.norm_slew_stops = renodx_float(value, d.norm_slew_stops, 0.0f, 0.5f);
    else if (key == "nrpresentguides") v.present_guides = renodx_enum(value, d.present_guides, 0, 2);
    else if (key == "nrpresentframes") v.present_frames = renodx_enum(value, d.present_frames, 0, 1);
    else if (key == "nrpresentfgsource") v.present_fg_source = renodx_enum(value, d.present_fg_source, 0, 2);
    else if (key == "nrdepthmode") v.depth_mode = renodx_enum(value, d.depth_mode, 0, 2);
    else if (key == "nrmvecscalex") v.mvec_scale_x = renodx_float(value, d.mvec_scale_x, -2.0f, 2.0f);
    else if (key == "nrmvecscaley") v.mvec_scale_y = renodx_float(value, d.mvec_scale_y, -2.0f, 2.0f);
    else if (key == "nrscreenshotkey") r.screenshot_key = value;
    else if (key == "nrscreenshotsource") r.screenshot_source = renodx_enum(value, r.screenshot_source, 0, 2);
    else if (key == "nrscreenshotformat") r.screenshot_format = renodx_enum(value, r.screenshot_format, 0, 2);
    else if (key == "nrscreenshotlayout") r.screenshot_layout = renodx_enum(value, r.screenshot_layout, 0, 1);
    else if (key == "nrscreenshotjpegquality") r.screenshot_jpeg_quality = renodx_enum(value, r.screenshot_jpeg_quality, 80, 100);
    else if (key == "nrscreenshotmaxmb") r.screenshot_max_mb = renodx_enum(value, r.screenshot_max_mb, 0, 500);
    else return false;
    return true;
}

void write_renodx(FILE* f, const RenoDXConfig& r) {
    const auto& v = r.values;
    std::fprintf(f,
        "\n[RenoDX]\n"
        "; RenoDX style: the processing around NR (how the picture is handed to NR and how NR's result is put back) follows RenoDX's DLSS5 add-on\n"
        "; v8.5.0-rc10, with its own shaders (MIT). The NR network itself is the same.\n"
        "; The RenoDX style's NR settings are in this section (the network in [Network], Preprocess in [Preprocess]); on the OptiScaler\n"
        "; route OptiScaler only does upscaling and frame generation. In game: End opens NR Control on the OptiScaler route; ReShade's Add-ons page on the ReShade route.\n"
        "; On the OptiScaler route, with [LayerN] sections (layers stacked in NR Control) each layer's settings are in its own section and this one is not used.\n"
        "; The keys other than Enabled keep RenoDX's names, defaults and ranges; a value out of range is taken as the default.\n"
        "; On the OptiScaler route the keys of this section (Enabled too) apply when saved, also in game; on the ReShade route Enabled applies after a\n"
        "; game restart, the other keys when saved.\n"
        "\n"
        "Enabled = %d\n"
        "; 1 = RenoDX style\n"
        "; 0 = OptiScaler route: the wilsjo2 style (settings in [wilsjo2]); ReShade route: this project's own processing (settings in [DlssNr])\n"
        "\n"
        "NeuralUplift = %d\n"
        "; 1 = NR on (default); 0 = off, the picture passes through unchanged\n"
        "\n"
        "NRToggleKey = %s\n"
        "; hotkey that switches NR on / off in game (for the current run only, not written back), default F6; empty = none\n"
        "\n"
        "NRHookPoint = %u\n"
        "; OptiScaler route only: where NR runs. 0 = after the upscaler; 1 = before the upscaler;\n"
        "; 2 = Present, on the finished picture the game hands to the system (default). The ReShade route does not use this key: NR is always at Present.\n"
        "\n"
        "; the network's own settings (pass 1)\n"
        "\n"
        "NRIntensity = %.2f\n"
        "; 0 .. 2, default 1. Strength of the enhancement\n"
        "\n"
        "NRStyle = %u\n"
        "; 0 = Standard (default); 1 = Natural; 2 = Cinematic\n"
        "\n"
        "NRLocalTone = %.2f\n"
        "; 0 .. 2, default 1. Local tone\n"
        "\n"
        "NRLocalStructure = %.2f\n"
        "; 0 .. 2, default 1. Local structure\n"
        "\n"
        "NRSkinStructure = %.2f\n"
        "; -1 .. 1, default -1 (unchanged). Structure on skin, only with NRAutoMask = 1\n"
        "\n"
        "NRAutoMask = %d\n"
        "; 1 = automatic mask (Character mask): skin is found and treated on its own; 0 = off (default)\n"
        "\n"
        "NRSkinIndependent = %d\n"
        "; 1 = with the automatic mask on, skin follows only NRSkinStructure, not NRLocalStructure; NRLocalStructure then reaches\n"
        "; the network as at most 1 (above 1 the network ignores the skin setting) (default); 0 = both values go to the network as they are\n"
        "\n"
        "; Passes (stacking): how many times the network runs a frame; each pass hands the previous pass's result to the network again and puts it back with this pass's strength.\n"
        "; Every pass costs one more network run; the frame rate drops noticeably.\n"
        "\n"
        "NRPassesMode = %s\n"
        "; legacy = Passes (legacy), the network runs again for every pass (default); fast = Passes (fast), the network runs once a frame.\n"
        "NRFastMethod = %u\n"
        "; 0 = Interleaved%s: the legacy passes run one per frame in turn, each with its own history; a still picture looks as legacy's. Needs motion vectors: without them it does not run (one network pass).\n"
        "; 1 = Extrapolation%s: strengthens this frame's one network change; needs no motion vectors, works from the first frame.\n"
        "; 2 = Feedback: feeds the last frame's change back into this frame's network input along the motion vectors; builds up over the first frames.\n"
        "; 3 = Hybrid: Feedback where the history can be trusted, Extrapolation on new surfaces, scene cuts and edges.\n"
        "; 4 = Edit strength: the same method as Adjust NR's look's Edit strength, the network's change (in code values) times the strength; needs no motion vectors.\n"
        "; Without motion vectors Interleaved / Feedback / Hybrid do not run (one network pass) and the status line says why. Each method has its own settings:\n"
        "; Passes = how strong (1.00 .. 8.00, default 3.00, in legacy passes); HaloLimit = limits new halos (default 0);\n"
        "; Fine = the amount of the fine detail in the strengthening (0 .. 2; lower it when the game's own grain gets amplified). In fast mode the legacy passes and the settings of pass 2 on below are ignored.\n"
        "NRFastExtrapolationPasses = %.2f\n"
        "NRFastExtrapolationHaloLimit = %d\n"
        "NRFastExtrapolationFine = %.2f\n"
        "; Extrapolation's Fine: default 0.00\n"
        "NRFastFeedbackPasses = %.2f\n"
        "NRFastFeedbackHaloLimit = %d\n"
        "NRFastFeedbackFine = %.2f\n"
        "NRFastHybridPasses = %.2f\n"
        "NRFastHybridHaloLimit = %d\n"
        "NRFastHybridFine = %.2f\n"
        "; Feedback's and Hybrid's Fine: default 1.00\n"
        "NRFastEditStrength = %.2f\n"
        "; the Edit strength method's strength: 0 .. 4, default 2.00; 1 = the network as it is.\n"
        "NRFastInterleavedPasses = %u\n"
        "; Interleaved: 2 .. 8 (default 3) legacy passes, one of them each frame. Every pass more holds two more pictures at the network's size in video memory.\n"
        "NRFastInterleavedPreset = %u\n"
        "; Interleaved's processing method: 1 or 2 (default %u).\n"
        "NRFastInterleavedDepthDisocclusion = %d\n"
        "; Interleaved also uses the game's depth to find surfaces that just came into view (its depth disocclusion check):\n"
        "; 1 = on (default); 0 = off, for games where Interleaved shows a grid of light squares (strong upscaling, e.g. Ray Reconstruction).\n"
        "; Interleaved diagnostic & anti-ghost switches (corresponding to NR_IL_* env vars; env vars still override if set):\n"
        "NRILHist = %d\n"
        "; 1 = fresh 1-frame history from last frame's increments (default); 0 = slot's own history.\n"
        "NRILAntiGhost = %d\n"
        "; 1 = anti-ghosting on (default); 0 = master off for VTrust / Box / Fill / DFill / Edge / Depth.\n"
        "NRILTrust = %d\n"
        "; 1 = 3x3 luma fit trust test (flags & 4); 0 = off (default).\n"
        "NRILVTrust = %d\n"
        "; 1 = motion-vector disocclusion test (default); 0 = off.\n"
        "NRILVLin = %u\n"
        "; 0..2 (default 2): MV gradient prediction for wide-FOV camera turns (0 = off, 1 = local, 2 = local + source + mean).\n"
        "NRILVPrev = %u\n"
        "; 0..2 (default 2): compare against previous frame's MV at source.\n"
        "NRILBox = %d\n"
        "; 1 = 3x3 neighbourhood box test (default); 0 = off.\n"
        "NRILBoxK0 = %.3f\n"
        "NRILBoxK1 = %.3f\n"
        "; Box test thresholds (default 0.020 / 0.060).\n"
        "NRILJudge = %d\n"
        "; 1 = network self-judge in step 1 (can cause N-frame flicker); 0 = off (default).\n"
        "NRILJudgeK0 = %.3f\n"
        "NRILJudgeK1 = %.3f\n"
        "; Judge relative difference thresholds (default 0.600 / 1.200).\n"
        "NRILFill = %d\n"
        "; 1 = push-pull pyramid fill for low-trust pixels (default); 0 = off.\n"
        "NRILDFill = %d\n"
        "; 1 = depth-aware joint bilateral fill (default); 0 = off.\n"
        "NRILEdge = %d\n"
        "; 1 = fill newly entered screen-edge strips (default); 0 = off.\n"
        "NRILDepth = %d\n"
        "; -1 = follow NRFastInterleavedDepthDisocclusion (default); 0 = off, 1 = disocc + dilation, 2 = disocc only, 3 = dilation only.\n"
        "NRILDebug = %u\n"
        "; 0 = off (default); 1 = low-trust red, 2 = MV(R)/Box(G)/Depth(B), 3 = depth map.\n"
        "\n"
        "NRPasses = %u\n"
        "; 1 .. 4, default 1; 1 .. 30 with NRUnlockPasses = 1\n"
        "NRUnlockPasses = %d\n"
        "; 1 = NRPasses may go above 4, up to 30 (as OptiScaler's UnlockPasses; RenoDX itself stops at 4); passes 5 and later take pass 4's settings.\n"
        "; Every pass runs the network once more, which lowers the frame rate a lot. 0 = off (default)\n"
        "\n"
        "NRChainedHistory = %d\n"
        "; 1 = from pass 2 on every pass keeps its own history, restarted only on scene cuts and the like (default); 0 = from pass 2 on, every frame starts afresh\n"
        "; (RenoDX's diagnostic mode, may flicker, for comparison only)\n"
        "\n"
        "NRNoiseEveryFrame = %d\n"
        "; ours. 1 = the network's noise seed changes every frame, as NVIDIA's original does (default); 0 = the same seed every frame\n"
        "\n"
        "NRPreHistory = %d\n"
        "; ours. 1 = the network's input block also reads its previous answer, moved along the motion vectors, as NVIDIA's original (default); 0 = off\n"
        "NRPostHistory = %.2f\n"
        "; ours. 0 .. 1: how much the network's output block blends its previous answer into this one; 1 = as NVIDIA's original (default), 0 = off\n"
        "; Without motion vectors there is no history either way.\n"
        "\n"
        "; settings of passes 2, 3 and 4 (passes after 4 use pass 4's):\n"
        "; Transfer / Color: how strongly this pass is put back, as NRTransferStrength / NRColorStrength, 0 .. 1, default 1;\n"
        "; Intensity: this pass's strength of the enhancement, 0 .. 2, default 1;\n"
        "; FollowPass1: 1 = this pass's network settings are pass 1's (default); 0 = this pass's own Style / LocalTone / Structure /\n"
        "; Skin / AutoMask (meaning as for pass 1 above)\n"
        "\n"
        "NRPass2Transfer = %.2f\n"
        "NRPass2Color = %.2f\n"
        "NRPass2Intensity = %.2f\n"
        "NRPass2FollowPass1 = %d\n"
        "NRPass2Style = %u\n"
        "NRPass2LocalTone = %.2f\n"
        "NRPass2Structure = %.2f\n"
        "NRPass2Skin = %.2f\n"
        "NRPass2AutoMask = %d\n"
        "\n"
        "NRPass3Transfer = %.2f\n"
        "NRPass3Color = %.2f\n"
        "NRPass3Intensity = %.2f\n"
        "NRPass3FollowPass1 = %d\n"
        "NRPass3Style = %u\n"
        "NRPass3LocalTone = %.2f\n"
        "NRPass3Structure = %.2f\n"
        "NRPass3Skin = %.2f\n"
        "NRPass3AutoMask = %d\n"
        "\n"
        "NRPass4Transfer = %.2f\n"
        "NRPass4Color = %.2f\n"
        "NRPass4Intensity = %.2f\n"
        "NRPass4FollowPass1 = %d\n"
        "NRPass4Style = %u\n"
        "NRPass4LocalTone = %.2f\n"
        "NRPass4Structure = %.2f\n"
        "NRPass4Skin = %.2f\n"
        "NRPass4AutoMask = %d\n"
        "\n"
        "; how NR's result is put back into the picture\n"
        "\n"
        "NRColorStrength = %.2f\n"
        "; 0 .. 1, default 1. Float HDR pictures: how much of NR's change is used (0 = the original picture); SDR and HDR10 pictures: how much of NR's colour is used\n"
        "; (0 = only NR's change of brightness)\n"
        "\n"
        "NRTransferStrength = %.2f\n"
        "; 0 .. 1, default 1. Strength of NR's change on HDR10 pictures, and of the HDR shadow restore\n"
        "\n"
        "NRChromaClamp = %.2f\n"
        "; 0.25 .. 2 stops, default 1. How far NR may change a colour on HDR pictures\n"
        "\n"
        "NRTransferMode = %u\n"
        "; HDR pictures: 0 = by the ratio before / after NR only (default); 1 = also compensated by the slope of the display curve, less of the change is lost in bright areas\n"
        "\n"
        "NRStyleHighlightGuard = %.2f\n"
        "; 0 .. 2 stops, default 0 (off). How far NR may darken highlights on HDR pictures\n"
        "\n"
        "NRDetailStability = %u\n"
        "; smooths NR's change over time along the motion vectors, less flickering detail: 0 = auto (on after the upscaler with motion vectors); 1 = off (default); 2 = always on\n"
        "\n"
        "NRResolutionScale = %.2f\n"
        "; the NR network's resolution, 0.33 .. 1 of the picture, default 1. Below 1 the network is faster; the change is enlarged back to the picture by NRLookUpsample below\n"
        "\n"
        "NRFollowInputRes = %d\n"
        "; 1 = the NR network runs at the game's render resolution (the motion vectors' resolution) instead of NRResolutionScale; 0 = off (default)\n"
        "\n"
        "NRLookUpsample = %u\n"
        "; with the network below the picture's resolution, how the change is enlarged back: 0 = auto (edge-aware, default); 1 = edge-aware; 2 = classic (plain enlargement);\n"
        "; 3 = edge-aware, with SDR pictures reduced by area for the network (a change restarts the network's history)\n"
        "\n"
        "NRLookMode = %d\n"
        "; RenoDX's Adjust NR's look: adjusts how much NR changed, directly on its result; changes apply at once, the network does not restart.\n"
        "; 1 = on, the NRLook* keys below apply; 0 = off, NR's result is used as it is (default). Every NRLook* default leaves the result as it is\n"
        "\n"
        "NRLookStrength = %.2f\n"
        "; 0 .. 2, default 1. NR's whole change (in stops): 0 = removed, 1 = kept, 2 = doubled\n"
        "\n"
        "NRLookBrighten = %.2f\n"
        "; 0 .. 2, default 1. How much of NR's brightening is kept: 0 = none, 2 = doubled\n"
        "\n"
        "NRLookDarken = %.2f\n"
        "; 0 .. 2, default 1. How much of NR's darkening is kept (including the dark halos it leaves around bright objects)\n"
        "\n"
        "NRLookColour = %.2f\n"
        "; 0 .. 2, default 1. How far NR moves colours towards or away from grey: 0 = keep the game's saturation, 2 = doubled\n"
        "\n"
        "NRLookHue = %.2f\n"
        "; 0 .. 2, default 1. How far NR turns hues (colour casts): 0 = keep the game's hues\n"
        "\n"
        "NRLookShadows = %.2f\n"
        "; 0 .. 2, default 1. Multiplier of the change in the game picture's dark areas\n"
        "\n"
        "NRLookMidtones = %.2f\n"
        "; 0 .. 2, default 1. Multiplier of the change in midtones\n"
        "\n"
        "NRLookHighlights = %.2f\n"
        "; 0 .. 2, default 1. Multiplier of the change in bright areas\n"
        "\n"
        "NRLookMaxBrighten = %.2f\n"
        "; 0 .. 4 stops, default 0 (no limit). How far NR may brighten a pixel (soft limit)\n"
        "\n"
        "NRLookMaxDarken = %.2f\n"
        "; 0 .. 4 stops, default 0 (no limit). How far NR may darken a pixel (soft limit)\n"
        "\n"
        "NRLookMaxColour = %.2f\n"
        "; 0 .. 2 stops, default 0 (no limit). How far NR may change a colour (soft limit)\n"
        "\n"
        "NRLookTone = %.2f\n"
        "; 0 .. 2, default 1. Multiplier of NR's broad lighting changes (fine ones: NRLookDetail)\n"
        "\n"
        "NRLookDetail = %.2f\n"
        "; 0 .. 2, default 1. Multiplier of NR's fine detail changes\n"
        "\n"
        "NRLookDetailRadius = %.2f\n"
        "; 0.25 .. 4, default 1. Where broad turns into fine, in percent of the network picture's height\n"
        "\n"
        "NRLookHalo = %.2f\n"
        "; 0 .. 1, default 0. Weakens the dark halos NR leaves beside bright objects; even darkening of whole areas and shadows beside dark objects stay.\n"
        "; The larger NRLookDetailRadius, the wider the halos it handles\n"
        "\n"
        "NRLookHaloBrightSide = %.2f\n"
        "; 0 .. 1, default 0. Weakens the soft dark edge NR leaves on the brighter side of dark objects (deeper with every pass)\n"
        "\n"
        "NRLookStabilize = %u\n"
        "; smooths NR's broad changes over time: 0 = off (default); 1 = static (for still pictures); 2 = along the motion vectors.\n"
        "; When on, it replaces NRDetailStability; lighting changes lag slightly\n"
        "\n"
        "NRLookStabilizeMs = %.0f\n"
        "; 10 .. 250 ms, default 60. How long the smoothing remembers: longer is steadier and follows lighting changes more slowly\n"
        "\n"
        "NRLookStabilizeDetail = %d\n"
        "; 1 = fine detail is smoothed too; 0 = broad changes only (default)\n"
        "\n"
        "NRSdrBlackRestore = %u\n"
        "; SDR pictures, taking back NR's lift in dark areas: 0 = near-black areas only (default); 1 = all areas; 2 = as 0, with a smooth transition at the threshold\n"
        "\n"
        "NRDisplayPedestal = %u\n"
        "; HDR pictures, shadow restore: 0 = auto (none on float HDR, default); 1 = always; 2 = as 0, with a smooth transition at the threshold\n"
        "\n"
        "NRCodecMode = %u\n"
        "; HDR encoding: 0 = classic; 1 = anchored; 2 = auto (default); 3 = display\n"
        "\n"
        "NRNeuralFloorGuard = %d\n"
        "; 1 = protects colours where NR's result is near black (default); 0 = off\n"
        "\n"
        "; the picture's encoding and brightness\n"
        "\n"
        "NRSourceEncoding = %u\n"
        "; what the picture's values mean: 0 = auto (default: by the format; on the OptiScaler route also the game's HDR / AutoExposure flags); 1 = SDR;\n"
        "; 2 = linear light; 3 = PQ\n"
        "; it reads the units within the encoder the format and the HDR flag chose; it does not switch encoders\n"
        "\n"
        "NRLinearUnitNits = %.1f\n"
        "; 0 .. 10000, default 0. Above 0, float pictures are taken in absolute units: 1.0 = this many nits\n"
        "\n"
        "NRProxyAnchor = %.2f\n"
        "; 0.5 .. 32 nits, default 4. Encoding anchor of absolute-unit HDR\n"
        "\n"
        "NRPaperWhiteScale = %.4f\n"
        "; 0.005 .. 16, default 2.5375 (203/80)\n"
        "\n"
        "NRDiffuseWhiteNits = %.1f\n"
        "; 80 .. 1000, default 203. Diffuse white of PQ pictures\n"
        "\n"
        "NRPQCalibration = %.3f\n"
        "; 0.005 .. 16, default 1\n"
        "\n"
        "NRFeedMode = %u\n"
        "; what float HDR pictures are divided by before NR: 0 = auto (the game's exposure when it hands over a readable exposure texture without AutoExposure,\n"
        "; range-checked, otherwise computed from the picture, default); 1 = always computed from the picture; 2 = always the game's exposure (1 without a texture)\n"
        "; The ReShade routes have no game exposure and always compute it from the picture\n"
        "\n"
        "NRPresentEncoding = %u\n"
        "; RenoDX layers at Present (ReShade and OptiScaler routes): the picture's encoding.\n"
        "; 0 = from the swap chain's colour space (default); 1 = SDR; 2 = HDR10; 3 = scRGB\n"
        "\n"
        "NRPresentWhiteNits = %.1f\n"
        "; HDR pictures with NR at Present: diffuse white in nits. 0 = auto (default; on both routes a RenoDX mod's Game\n"
        "; Brightness, Windows' SDR content brightness, NRDiffuseWhiteNits, in this order)\n"
        "\n"
        "NRPresentWhiteSource = %u\n"
        "; 0 = auto (default); 1 = do not take a RenoDX mod's Game Brightness\n"
        "\n"
        "NRNormGovernor = %u\n"
        "; how the automatic divisor of relative-unit HDR follows the picture: 0 = taken every frame as it is; 1 = rate-limited every frame; 2 = steady (default)\n"
        "\n"
        "NRNormCutAware = %d\n"
        "; 1 = the automatic divisor restarts at once on the game's scene cuts (Reset) (default); 0 = off\n"
        "\n"
        "NRNormAttackStops = %.2f\n"
        "; 0.1 .. 64, default 4. In steady mode, how many stops a second the divisor may grow (the picture NR sees gets darker)\n"
        "\n"
        "NRNormReleaseStops = %.2f\n"
        "; 0.05 .. 16, default 0.5. In steady mode, how many stops a second the divisor may shrink\n"
        "\n"
        "NRNormSlewStops = %.3f\n"
        "; 0 .. 0.5, default 0.02. In rate-limited mode, how many stops a frame at most\n"
        "\n"
        "; depth and motion vectors\n"
        "\n"
        "NRPresentGuides = %u\n"
        "; RenoDX layers at Present (ReShade and OptiScaler routes): 0 = motion vectors when there are some (DLSS5_Feed on the ReShade\n"
        "; route, on the OptiScaler route what the game handed the upscaler this frame), neutral ones (no motion, no depth) otherwise, NR runs either way\n"
        "; (default); 1 = no NR without motion vectors; 2 = always neutral ones (games whose motion vectors are not used)\n"
        "\n"
        "NRDepthMode = %u\n"
        "; depth direction: 0 = by the game's flag (default); 1 = taken as normal depth; 2 = taken as reversed depth\n"
        "\n"
        "NRMVecScaleX = %.3f\n"
        "; -2 .. 2, default 1. Multiplier of the game's motion vectors in X (for games that hand over wrong ones)\n"
        "\n"
        "NRMVecScaleY = %.3f\n"
        "; -2 .. 2, default 1. Multiplier of the game's motion vectors in Y\n"
        "\n"
        "; screenshots: the same frame without and with NR (RenoDX's NR screenshot), saved to the NR Screenshots folder in the game folder\n"
        "\n"
        "NRScreenshotKey = %s\n"
        "; screenshot hotkey, default F5; empty = none (NR Control has a screenshot button too)\n"
        "\n"
        "NRScreenshotSource = %u\n"
        "; what is captured: 0 = auto (default, as 1); 1 = the final picture (on the ReShade route the picture sent to the display; on the OptiScaler\n"
        "; route NR moves to the finished picture for one frame in DirectX 12 games; DirectX 11 and Vulkan games capture the picture where NR runs);\n"
        "; 2 = the model's input and output (for diagnosis)\n"
        "\n"
        "NRScreenshotFormat = %u\n"
        "; 0 = PNG (default, lossless; HDR as 16-bit PQ, kept HDR); 1 = JPEG; 2 = both\n"
        "\n"
        "NRScreenshotLayout = %u\n"
        "; 0 = two pictures (default); 1 = also a side-by-side picture (left NR off, right NR on)\n"
        "\n"
        "NRScreenshotJpegQuality = %u\n"
        "; 80 .. 100, default 95. JPEG quality\n"
        "\n"
        "NRScreenshotMaxMB = %u\n"
        "; 0 .. 500, default 10. Above this many MB a JPEG's quality is lowered (to 85 at the least, the picture is not scaled down); 0 = no limit\n",
        r.enabled ? 1 : 0, v.nr_enabled ? 1 : 0, r.toggle_key.c_str(), v.hook_point, v.intensity, v.style,
        v.local_tone, v.local_structure, v.skin_structure, v.auto_mask ? 1 : 0, v.skin_independent ? 1 : 0, v.passes_mode == 1u ? "fast" : "legacy", v.fast_method,
        fast::kDefaultMethod == 0u ? " (default)" : "", fast::kDefaultMethod == 1u ? " (default)" : "",
        v.fast_passes[0], v.fast_halo_limit[0] ? 1 : 0, v.fast_fine[0], v.fast_passes[1], v.fast_halo_limit[1] ? 1 : 0,
        v.fast_fine[1], v.fast_passes[2], v.fast_halo_limit[2] ? 1 : 0, v.fast_fine[2], double(v.fast_edit_strength), v.fast_interleaved_passes, v.fast_interleaved_preset, fast::kDefaultInterleavedPreset,
        v.fast_interleaved_depth_disocclusion ? 1 : 0,
        v.il_hist ? 1 : 0, v.il_antighost ? 1 : 0, v.il_trust ? 1 : 0, v.il_vtrust ? 1 : 0, v.il_vlin, v.il_vprev,
        v.il_box ? 1 : 0, double(v.il_box_k0), double(v.il_box_k1), v.il_judge ? 1 : 0, double(v.il_judge_k0), double(v.il_judge_k1),
        v.il_fill ? 1 : 0, v.il_dfill ? 1 : 0, v.il_edge ? 1 : 0, v.il_depth, v.il_debug,
        v.passes,
        v.unlock_passes ? 1 : 0, v.chained_history ? 1 : 0, v.noise_every_frame ? 1 : 0, v.pre_history ? 1 : 0, double(v.post_history), v.pass_transfer[0], v.pass_color[0], v.pass_intensity[0],
        v.pass_follow[0] ? 1 : 0, v.pass_style[0], v.pass_local_tone[0], v.pass_local_structure[0],
        v.pass_skin_structure[0], v.pass_auto_mask[0] ? 1 : 0, v.pass_transfer[1], v.pass_color[1],
        v.pass_intensity[1], v.pass_follow[1] ? 1 : 0, v.pass_style[1], v.pass_local_tone[1],
        v.pass_local_structure[1], v.pass_skin_structure[1], v.pass_auto_mask[1] ? 1 : 0, v.pass_transfer[2],
        v.pass_color[2], v.pass_intensity[2], v.pass_follow[2] ? 1 : 0, v.pass_style[2], v.pass_local_tone[2],
        v.pass_local_structure[2], v.pass_skin_structure[2], v.pass_auto_mask[2] ? 1 : 0, v.color_strength,
        v.transfer_strength, v.chroma_clamp_stops, v.transfer_mode, v.style_highlight_guard, v.detail_stability,
        v.resolution_scale, v.follow_input_res ? 1 : 0, v.look_upsample, v.look_mode ? 1 : 0, v.look_strength,
        v.look_brighten, v.look_darken, v.look_colour, v.look_hue, v.look_shadows, v.look_midtones,
        v.look_highlights, v.look_max_brighten, v.look_max_darken, v.look_max_colour, v.look_tone, v.look_detail,
        v.look_detail_radius, v.look_halo, v.look_halo_bright, v.look_stabilize, v.look_stabilize_ms,
        v.look_stabilize_detail ? 1 : 0, v.sdr_black_restore, v.display_pedestal, v.codec_mode,
        v.neural_floor_guard ? 1 : 0, v.source_encoding, v.linear_unit_nits, v.proxy_anchor_nits,
        v.paper_white_scale, v.diffuse_white_nits, v.pq_calibration, v.feed_mode, v.present_encoding,
        v.present_white_nits, v.present_white_source, v.norm_governor, v.norm_cut_aware ? 1 : 0, v.norm_attack_stops,
        v.norm_release_stops, v.norm_slew_stops, v.present_guides, v.depth_mode, v.mvec_scale_x, v.mvec_scale_y,
        r.screenshot_key.c_str(), r.screenshot_source, r.screenshot_format, r.screenshot_layout,
        r.screenshot_jpeg_quality, r.screenshot_max_mb);
    std::fprintf(f, "\nNROutputRect = %u\n; OptiScaler route: 0 Auto (the size at creation first), 1 Declared (default, as 0.0.7: the evaluate's size first), 2 Resource (the resource's size)\n", r.output_rect);
    std::fprintf(f,
        "\nNRPresentFrames = %u\n"
        "; RenoDX Present layers on the OptiScaler route: 0 = NR runs at every Present, the motion vectors scaled by the presents a game frame (default);\n"
        "; 1 = NR runs at the first Present after each game frame only.\n"
        "\nNRPresentFgSource = %u\n"
        "; RenoDX Present layers on the OptiScaler route: how the frame generation factor is found. 0 = DLSSG.MultiFrameCount first, else steady timing (default);\n"
        "; 1 = steady timing; 2 = the old timing rule.\n", v.present_frames, v.present_fg_source);
    std::fprintf(f,
        "\nNRSpatialCompression = %d\n"
        "; peripheral compression (as OptiScaler DLSS-NR's SpatialCompression): 1 = the centre of the picture the network sees (NRSpatialCenterX/Y,\n"
        "; percent of the picture, default 80) keeps its density and the surround is compressed, into NRSpatialWorkX/Y (percent, default 90); faster,\n"
        "; less NR at the edges; NRSpatialOffsetX/Y move the centre, NRSpatialShiftX/Y share the compression between the sides (percent, default 0).\n"
        "; 0 = off (default)\n"
        "NRSpatialCenterX = %.1f\nNRSpatialCenterY = %.1f\nNRSpatialWorkX = %.1f\nNRSpatialWorkY = %.1f\n"
        "NRSpatialOffsetX = %.1f\nNRSpatialOffsetY = %.1f\nNRSpatialShiftX = %.1f\nNRSpatialShiftY = %.1f\n"
        "NRSpatialUpsample = %u\n"
        "; how NR's change is enlarged back from the compressed picture: 0 = edge-aware (default), it stays on its own side of an\n"
        "; object's edge; 1 = bilinear, spread evenly across edges as the wilsjo2 style does. With compression on it replaces NRLookUpsample\n",
        v.spatial ? 1 : 0, double(v.spatial_centre[0]), double(v.spatial_centre[1]), double(v.spatial_work[0]),
        double(v.spatial_work[1]), double(v.spatial_offset[0]), double(v.spatial_offset[1]), double(v.spatial_shift[0]),
        double(v.spatial_shift[1]), v.spatial_upsample);
}

// [wilsjo2] (the OptiScaler route's wilsjo2 style, nr_wilsjo2.hpp Settings): every key at auto, the default.
void write_wilsjo2(FILE* f) {
    std::fprintf(f,
        "\n[wilsjo2]\n"
        "; wilsjo2 style (OptiScaler route, with [RenoDX] Enabled = 0): the processing around NR of the OptiScaler-NR fork that 0.0.7's\n"
        "; OptiScaler route used, ported. Key names as in 0.0.7's OptiScaler.ini [DlssNr]; auto = the default. Applies when saved, also in game.\n"
        "; NR Control (End) in game sets them too; with [LayerN] sections each layer's settings are in its own section.\n"
        "\n"
        "RunBeforeSR = auto\n"
        "; true = NR before the upscaler; false = after the upscaler;\n"
        "; auto = Present, on the finished picture the game hands to the system (default)\n"
        "\n"
        "Passes = auto\n"
        "; how many times the network runs a frame, 1 .. 3, default 1; every pass costs one more network run\n"
        "UnlockPasses = auto\n"
        "; true = Passes up to 30; default false\n"
        "; values of passes 2 and 3 (auto = pass 1's; LocalTone's auto is 0). Passes 4 and later (UnlockPasses) the same way:\n"
        "; Pass4Style, Pass4Intensity ... Pass30AutoMask; what is not written follows pass 1\n"
        "Pass2Style = auto\n"
        "Pass2Intensity = auto\n"
        "Pass2LocalStructure = auto\n"
        "Pass2LocalTone = auto\n"
        "Pass2SkinStructure = auto\n"
        "Pass2AutoMask = auto\n"
        "Pass3Style = auto\n"
        "Pass3Intensity = auto\n"
        "Pass3LocalStructure = auto\n"
        "Pass3LocalTone = auto\n"
        "Pass3SkinStructure = auto\n"
        "Pass3AutoMask = auto\n"
        "\n"
        "Style = auto\n"
        "; 0 = Standard (default); 1 = Natural; 2 = Cinematic\n"
        "Intensity = auto\n"
        "; 0 .. 2, default 1. Strength of the enhancement\n"
        "LocalStructure = auto\n"
        "; 0 .. 2, default 1. Local structure\n"
        "LocalTone = auto\n"
        "; 0 .. 2, default 1. Local tone\n"
        "SkinStructure = auto\n"
        "; -1 .. 2, default -1 (as LocalStructure). Structure on skin\n"
        "AutoMask = auto\n"
        "; true = automatic mask (Character mask, default); false = off\n"
        "NoiseEveryFrame = auto\n"
        "; ours. true = the network's noise seed changes every frame, as NVIDIA's original (default); false = the same seed every frame\n"
        "PreHistory = auto\n"
        "; ours. true = the network's input block also reads its previous answer, moved along the motion vectors, as NVIDIA's original (default); false = off\n"
        "PostHistory = auto\n"
        "; ours. 0 .. 1: how much the network's output block blends its previous answer into this one; 1 = as NVIDIA's original (default), 0 = off\n"
        "; Without motion vectors there is no history either way.\n"
        "\n"
        "TransferStrength = auto\n"
        "; 0 .. 2, default 1. How much of the network's detail change is kept\n"
        "ColourStrength = auto\n"
        "; 0 .. 2, default 1. How much of the network's colour change is kept\n"
        "MaxRatio = auto\n"
        "; 1 .. 8, default 2. How many times brighter or darker a pixel may become at most\n"
        "ReversibleMode = auto\n"
        "; the highlight curve of HDR pictures handed to the network, and whether its result is laid over the picture or replaces it: 0 = Soft knee (default); 1 = Neutwo;\n"
        "; 2 = Neutwo, replace; 3 = Hybrid; 4 = Hybrid, replace\n"
        "ReplaceDetailStrength = auto\n"
        "; 0 .. 2, default 0. Detail recovery in the replace modes\n"
        "\n"
        "WorkingScale = auto\n"
        "; 0.25 .. 2, default 1. The network's resolution relative to the picture: below 1 faster, the result enlarged back; above 1 (supersampling) slower\n"
        "Transfer = auto\n"
        "; below 1, how the result is enlarged back: 0 = bilinear; 1 = matched residual (default); 2 = lighting + colour\n"
        "ScalingDownscaler = auto\n"
        "; above 1 only: the filter that brings the result back to the picture's size, 0 .. 7 (FSR 1, Bicubic, Catmull-Rom, Lanczos 2, Lanczos 3, Kaiser 2,\n"
        "; Kaiser 3, MAGIC), default 4 (Lanczos 3)\n"
        "\n"
        "SpatialCompression = auto\n"
        "; true = spatial compression: the network sees the centre at full resolution and the surround compressed; faster, the edges get less NR; default false\n"
        "SpatialCenterX = auto\n"
        "SpatialCenterY = auto\n"
        "; the centre's width and height, percent of the picture, 1 .. 99, default 80\n"
        "SpatialWorkX = auto\n"
        "SpatialWorkY = auto\n"
        "; the compressed picture's width and height, percent of the picture, 25 .. 100, default 90\n"
        "SpatialOffsetX = auto\n"
        "SpatialOffsetY = auto\n"
        "; the centre's offset, -50 .. 50, default 0\n"
        "SpatialShiftX = auto\n"
        "SpatialShiftY = auto\n"
        "; how the space is shared between the two sides, -50 .. 50, default 0\n"
        "\n"
        "; exposure (HDR pictures only)\n"
        "WhitePointSource = auto\n"
        "; 0 = manual (WhitePointScale); 1 = the game's exposure (default); 3 = automatic\n"
        "WhitePointScale = auto\n"
        "; 0.01 .. 16, default 1. Manual white point\n"
        "WhitePointTrim = auto\n"
        "; 0.001 .. 16, default 1. Multiplier of the game's exposure\n"
        "ExposureTrimAnchors = auto\n"
        "; point:trim pairs, e.g. 0.5:1.2 2:0.9; empty = none\n"
        "AutoExposureTrim = auto\n"
        "; 0.001 .. 16, default 5. Multiplier of the automatic exposure\n"
        "AutoExposureHighlightProtection = auto\n"
        "; 0 .. 100, default 0. Keeps bright areas from pulling the automatic exposure down\n"
        "AutoExposureTrimAnchors = auto\n"
        "; point:trim pairs; empty = none\n"
        "\n"
        "SkinProtection = auto\n"
        "; true = weaker changes on skin colours; default false\n"
        "SkinDetail = auto\n"
        "SkinColour = auto\n"
        "EnvironmentDetail = auto\n"
        "EnvironmentColour = auto\n"
        "; 0 .. 1, default 1. How much of the detail and colour change is kept on skin / elsewhere (with SkinProtection on)\n");
}

bool KeyPress::frame(const std::string& key_text) {
    if (key_text != key_text_) {
        key_text_ = key_text;
        vk_ = 0;
        if (!key_text_.empty() && !parse_hotkey(key_text_, vk_, mods_)) {
            log("[nr] RenoDX-style option: NRScreenshotKey \"%s\" not understood; no hotkey", key_text_.c_str());
            vk_ = 0;
        }
    }
    if (!vk_) return false;
    const bool down = key_down(vk_) && ((mods_ & MOD_CONTROL) != 0) == key_down(VK_CONTROL) &&
                      ((mods_ & MOD_SHIFT) != 0) == key_down(VK_SHIFT) && ((mods_ & MOD_ALT) != 0) == key_down(VK_MENU);
    const bool pressed = down && !down_ && focused();
    down_ = down;
    return pressed;
}

bool NrToggle::frame(const RenoDXConfig& file) {
    if (file.toggle_key != key_text_) {
        key_text_ = file.toggle_key;
        vk_ = 0;
        if (!key_text_.empty() && !parse_hotkey(key_text_, vk_, mods_)) {
            log("[nr] RenoDX-style option: NRToggleKey \"%s\" not understood; no hotkey", key_text_.c_str());
            vk_ = 0;
        }
    }
    if (file.values.nr_enabled != file_on_) { file_on_ = file.values.nr_enabled; have_override_ = false; }
    if (vk_) {
        const bool down = key_down(vk_) && ((mods_ & MOD_CONTROL) != 0) == key_down(VK_CONTROL) &&
                          ((mods_ & MOD_SHIFT) != 0) == key_down(VK_SHIFT) &&
                          ((mods_ & MOD_ALT) != 0) == key_down(VK_MENU);
        if (down && !down_ && focused()) {
            override_ = !(have_override_ ? override_ : file_on_);
            have_override_ = true;
            by_ = "NRToggleKey";
        }
        down_ = down;
    }
    // NR Control's switch: a press of the key, wherever the focus is (the click was in the game's window)
    const uint64_t requests = g_nr_toggle_requests.load();
    if (requests_ == ~0ull) requests_ = requests;
    if (requests != requests_) {
        if ((requests - requests_) % 2) {
            override_ = !(have_override_ ? override_ : file_on_);
            have_override_ = true;
            by_ = g_nr_toggle_keyboard.load() ? "NR Control's switch, keyboard" : "NR Control's switch, mouse";
        }
        requests_ = requests;
    }
    const bool on = have_override_ ? override_ : file_on_;
    if (logged_ && on != last_)
        nr::pe::events::note(nr::pe::events::kSettings, "RenoDX-style option: NR %s (%s)", on ? "on" : "off",
                             have_override_ ? by_ : "[RenoDX] NeuralUplift");
    logged_ = true;
    last_ = on;
    return on;
}

bool read_renodx(const std::string& path, RenoDXConfig& out) {
    FILE* file = nr::u8::fopen(path.c_str(), "r");
    if (!file) return false;
    RenoDXConfig r{};
    std::string name;
    char line[512];
    while (std::fgets(line, sizeof line, file)) {
        std::string text = line;
        const auto comment = text.find_first_of(";#");
        if (comment != std::string::npos) text = text.substr(0, comment);
        text = trim(text);
        if (text.empty()) continue;
        if (text.front() == '[') {
            const auto close = text.find(']');
            name = lower(trim(text.substr(1, close == std::string::npos ? std::string::npos : close - 1)));
            continue;
        }
        const auto equals = text.find('=');
        if (equals == std::string::npos || name != "renodx") continue;
        parse_renodx_key(r, lower(trim(text.substr(0, equals))), trim(text.substr(equals + 1)));
    }
    std::fclose(file);
    out = r;
    return true;
}

const char* processing_name(Processing p) { return p == Processing::kWilsjo2 ? "wilsjo2" : "RenoDX"; }
const char* placement_name(Placement p) {
    return p == Placement::kBefore ? "before" : p == Placement::kPresent ? "present" : "after";
}

namespace {
uint32_t g_hudfix_default = 0;
// [LayerN] ToggleKey (layer_keys_frame): the keys as the chain was last read, the layers turned round for this run
std::mutex g_layer_keys_lock;
std::map<int, std::string> g_layer_key_text;
std::map<int, bool> g_layer_flipped;
std::atomic<uint64_t> g_layer_flips{0};
}  // namespace
void set_hudfix_default(uint32_t mode) { g_hudfix_default = mode; }

bool read_chain(const std::string& path, ChainConfig& out) {
    FILE* file = nr::u8::fopen(path.c_str(), "r");
    if (!file) return false;
    // Every section's keys, as written, in file order.
    std::vector<std::pair<std::string, std::vector<std::pair<std::string, std::string>>>> sections;
    char line[1024];
    while (std::fgets(line, sizeof line, file)) {
        std::string text = line;
        const auto comment = text.find_first_of(";#");
        if (comment != std::string::npos) text = text.substr(0, comment);
        text = trim(text);
        if (text.empty()) continue;
        if (text.front() == '[') {
            const auto close = text.find(']');
            sections.push_back({lower(trim(text.substr(1, close == std::string::npos ? std::string::npos : close - 1))), {}});
            continue;
        }
        const auto equals = text.find('=');
        if (equals == std::string::npos || sections.empty()) continue;
        sections.back().second.push_back({trim(text.substr(0, equals)), trim(text.substr(equals + 1))});
    }
    std::fclose(file);
    auto section = [&](const char* name) -> const std::vector<std::pair<std::string, std::string>>* {
        for (const auto& s : sections)
            if (s.first == name) return &s.second;
        return nullptr;
    };
    ChainConfig c;
    c.hud.mode = g_hudfix_default;
    if (const auto* r = section("renodx"))
        for (const auto& [key, value] : *r)
            if (lower(key) == "nroutputrect") c.output_rect = renodx_enum(value, 1, 0, 2);
    if (const auto* r = section("inspect"))
        for (const auto& [key, value] : *r) {
            const std::string k = lower(key);
            InspectConfig& i = c.inspect;
            if (k == "compare" || k == "layer" || k == "debugview") {
                bool ok = false; nr::parse_integer<int>(value, 0, &ok); if (!ok) continue;
            }
            if (k == "compare") i.compare = std::min(uint32_t(std::max(0, nr::parse_integer<int>(value, -1))), 2u);
            else if (k == "split") i.split = number(value, 0.f, 1.f, i.split);
            else if (k == "zoom") i.zoom = number(value, 1.f, 2.f, i.zoom);
            else if (k == "swap") { if (auto b = parse_bool(value)) i.swap = *b; }
            else if (k == "tags") { if (auto b = parse_bool(value)) i.tags = *b; }
            else if (k == "tagscale") i.tag_scale = number(value, 0.5f, 4.f, i.tag_scale);
            else if (k == "layer") i.layer = std::max(0, nr::parse_integer<int>(value, -1));
            else if (k == "debugview") i.debug_view = std::min(uint32_t(std::max(0, nr::parse_integer<int>(value, -1))), 3u);
            else if (k == "applymodel") { if (auto b = parse_bool(value)) i.apply_model = *b; }
            else if (k == "holdframe") { if (auto b = parse_bool(value)) i.hold = *b; }
            else if (k == "skinmask") { if (auto b = parse_bool(value)) i.skin_mask = *b; }
            else if (k == "spatialoutlines") { if (auto b = parse_bool(value)) i.spatial_outlines = *b; }
        }
    if (const auto* r = section("hudfix"))
        for (const auto& [key, value] : *r) {
            const std::string k = lower(key), v = lower(value);
            if (k == "mode") {
                if (v == "off" || v == "0") c.hud.mode = 0;
                else if (v == "auto" || v == "1") c.hud.mode = 1;
                else if (v == "game" || v == "fg" || v == "2") c.hud.mode = 2;
                else if (v == "captured" || v == "capture" || v == "3") c.hud.mode = 3;
                else if (v == "estimated" || v == "estimate" || v == "4") c.hud.mode = 4;
                c.hud.estimated_asked = c.hud.mode == 4 && !nr::control::kHudEstimated;
                if (c.hud.estimated_asked) c.hud.mode = 0;
            } else if (k == "showmask") {
                if (auto b = parse_bool(value)) c.hud.show_mask = *b;
            }
        }
    if (const auto* r = section("antilatency"))
        for (const auto& [key, value] : *r)
            if (lower(key) == "enabled") { if (auto b = parse_bool(value)) c.anti_latency.enabled = *b; }
    for (const auto& s : sections) {
        if (s.first.size() < 6 || s.first.compare(0, 5, "layer") != 0) continue;
        const std::string digits = s.first.substr(5);
        if (digits.find_first_not_of("0123456789") != std::string::npos || digits.size() > 4) continue;
        const int n = std::atoi(digits.c_str());
        if (n < 1) continue;
        LayerConfig l;
        l.number = n;
        l.renodx.enabled = true;
        for (const auto& [key, value] : s.second) {
            const std::string k = lower(key);
            if (k == "enabled") { if (auto b = parse_bool(value)) l.enabled = *b; }
            else if (k == "processing") {
                const std::string v = lower(value);
                if (v == "renodx") l.processing = Processing::kRenoDX;
                else if (v == "wilsjo2") l.processing = Processing::kWilsjo2;
                else log("[nr] dlssnr-amd.ini [Layer%d] Processing = %s not known; RenoDX", n, value.c_str());
            } else if (k == "placement") {
                const std::string v = lower(value);
                if (v == "after") l.placement = Placement::kAfter;
                else if (v == "before") l.placement = Placement::kBefore;
                else if (v == "present") l.placement = Placement::kPresent;
                else log("[nr] dlssnr-amd.ini [Layer%d] Placement = %s not known; after", n, value.c_str());
            } else if (k == "network") {
                l.network = value;
            } else if (k == "togglekey") {
                l.toggle_key = value;
            } else {
                parse_renodx_key(l.renodx, k, value);
                l.keys.push_back({key, value});
            }
        }
        l.renodx.enabled = true;
        l.renodx.values.hook_point = l.placement == Placement::kBefore ? 1u : l.placement == Placement::kPresent ? 2u : 0u;
        c.layers.push_back(std::move(l));
    }
    std::stable_sort(c.layers.begin(), c.layers.end(),
                     [](const LayerConfig& a, const LayerConfig& b) { return a.number < b.number; });
    // [Layer3] twice: the later one is the layer (as a key written twice in one section)
    for (size_t i = 0; i + 1 < c.layers.size();)
        if (c.layers[i].number == c.layers[i + 1].number) c.layers.erase(c.layers.begin() + long(i)); else ++i;
    // [NRControl] Layers (off by default: layers were taken for Passes): off, the first [LayerN] alone; the others stay
    // in the file and do not run
    bool many = false;
    if (const auto* r = section("nrcontrol"))
        for (const auto& [key, value] : *r)
            if (lower(key) == "layers")
                if (auto b = parse_bool(value)) many = *b;
    if (!many && c.layers.size() > 1) c.layers.erase(c.layers.begin() + 1, c.layers.end());
    c.layered = !c.layers.empty();
    {   // ToggleKey: the keys for layer_keys_frame, and this run's turns applied
        std::lock_guard<std::mutex> hold(g_layer_keys_lock);
        g_layer_key_text.clear();
        for (LayerConfig& l : c.layers) {
            if (!l.toggle_key.empty()) g_layer_key_text[l.number] = l.toggle_key;
            const auto f = g_layer_flipped.find(l.number);
            if (f != g_layer_flipped.end() && f->second) { l.enabled = !l.enabled; l.flipped = true; }
        }
    }
    if (!c.layered) {
        LayerConfig l;
        if (const auto* r = section("renodx"))
            for (const auto& [key, value] : *r) parse_renodx_key(l.renodx, lower(key), value);
        if (l.renodx.enabled_given && !l.renodx.enabled) {
            l.processing = Processing::kWilsjo2;
            if (const auto* w = section("wilsjo2"))
                for (const auto& [key, value] : *w) {
                    l.keys.push_back({key, value});
                    if (lower(key) == "runbeforesr")
                        if (auto b = parse_bool(value)) l.placement = *b ? Placement::kBefore : Placement::kAfter;
                }
        } else {
            const uint32_t hp = l.renodx.values.hook_point;
            l.placement = hp == 1 ? Placement::kBefore : hp == 2 ? Placement::kPresent : Placement::kAfter;
        }
        l.renodx.enabled = true;
        c.layers.push_back(std::move(l));
    }
    out = std::move(c);
    return true;
}

Config layer_config(const LayerConfig& l) {
    Config c;
    int passes = 1;
    for (const auto& [key, value] : l.keys) {
        if (value.empty() || lower(value) == "auto") continue;   // the original's "auto": the default
        if (dlssnr_key(c, passes, lower(key), value, true)) continue;
        static std::set<std::string> said;
        if (said.insert(lower(key)).second)
            log("[nr] dlssnr-amd.ini [Layer%d] %s = %s is not a setting of this route's wilsjo2 layers; ignored", l.number,
                key.c_str(), value.c_str());
    }
    finish(c, passes);
    return c;
}

bool ChainFile::poll(const std::string& path, ChainConfig& out) {
    if (const uint64_t e = config_epoch(); e != epoch_) { epoch_ = e; checked_ms_ = 0; }
    const uint64_t flips = layer_flips();   // a layer's ToggleKey: the chain again at once
    if (flips != flips_) { flips_ = flips; checked_ms_ = 0; stamp_ = 0; }
    const uint64_t now = GetTickCount64();
    if (stamp_ && now - checked_ms_ < 1000) return false;
    checked_ms_ = now;
    const uint64_t stamp = stamp_of(path);
    if (!stamp || stamp == stamp_) return false;
    ChainConfig next;
    if (!read_chain(path, next)) return false;
    stamp_ = stamp;
    out = std::move(next);
    return true;
}

namespace {
std::atomic<uint64_t> g_config_epoch{0};
}  // namespace
void touch_config() { g_config_epoch.fetch_add(1); }

void request_nr_toggle(bool keyboard) { g_nr_toggle_keyboard.store(keyboard); g_nr_toggle_requests.fetch_add(1); }
bool parse_key(const std::string& text, int* vk, int* mods) { return parse_hotkey(text, *vk, *mods); }
void pause_hotkeys(uint32_t ms) { g_hotkeys_paused_until.store(GetTickCount64() + ms); }
void set_focus_window(void* window) { g_focus_window.store(static_cast<HWND>(window), std::memory_order_release); }

void layer_keys_frame() {
    struct State { std::string text; int vk = 0, mods = 0; bool down = false; };
    static std::map<int, State> keys;   // by layer number (one frame-keys caller a route)
    std::map<int, std::string> now;
    {
        std::lock_guard<std::mutex> hold(g_layer_keys_lock);
        now = g_layer_key_text;
    }
    for (auto it = keys.begin(); it != keys.end();) it = now.count(it->first) ? std::next(it) : keys.erase(it);
    for (const auto& [n, text] : now) {
        State& k = keys[n];
        if (k.text != text) {
            k.text = text;
            k.vk = 0;
            if (!parse_hotkey(text, k.vk, k.mods)) {
                log("[nr] dlssnr-amd.ini [Layer%d] ToggleKey \"%s\" not understood; no hotkey", n, text.c_str());
                k.vk = 0;
            }
            k.down = true;   // held while it was set: not a press
        }
        if (!k.vk) continue;
        const bool down = key_down(k.vk) && ((k.mods & MOD_CONTROL) != 0) == key_down(VK_CONTROL) &&
                          ((k.mods & MOD_SHIFT) != 0) == key_down(VK_SHIFT) && ((k.mods & MOD_ALT) != 0) == key_down(VK_MENU);
        if (down && !k.down && focused()) {
            bool turned;
            {
                std::lock_guard<std::mutex> hold(g_layer_keys_lock);
                turned = g_layer_flipped[n] = !g_layer_flipped[n];
            }
            g_layer_flips.fetch_add(1);
            nr::pe::events::note(nr::pe::events::kSettings, "Layer %d %s (its ToggleKey)", n,
                                 turned ? "on / off the other way for this run" : "back as dlssnr-amd.ini has it");
        }
        k.down = down;
    }
}
bool layer_flipped(int number) {
    std::lock_guard<std::mutex> hold(g_layer_keys_lock);
    const auto f = g_layer_flipped.find(number);
    return f != g_layer_flipped.end() && f->second;
}
uint64_t layer_flips() { return g_layer_flips.load(); }
uint64_t config_epoch() { return g_config_epoch.load(); }

bool RenoDXFile::poll(const std::string& path, RenoDXConfig& out) {
    if (const uint64_t e = config_epoch(); e != epoch_) { epoch_ = e; checked_ms_ = 0; }
    const uint64_t now = GetTickCount64();
    if (stamp_ && now - checked_ms_ < 1000) return false;
    checked_ms_ = now;
    const uint64_t stamp = stamp_of(path);
    if (!stamp || stamp == stamp_) return false;
    RenoDXConfig next{};
    if (!read_renodx(path, next)) return false;
    stamp_ = stamp;
    out = next;
    return true;
}

std::string describe(const Preprocess& p) {
    char text[192];
    std::snprintf(text, sizeof text,
                  "exposure %s, ExposureBias %+.2f EV, curve %s, contrast %.2f, saturation %.2f, inverse %d",
                  kExposures[std::clamp(p.exposure, 0, 2)], p.exposure == 0 ? 0.0f : p.bias_ev,
                  kCurves[std::clamp(p.curve, 0, 6)], p.contrast, p.saturation, p.inverse ? 1 : 0);
    return text;
}

const char* osd_name(int o) {
    static const char* const names[] = {"off", "switch", "always", "cost"};
    return names[o >= 0 && o < 4 ? o : 1];
}

const char* residency_name(int r) {
    static const char* const names[4] = {"auto", "resident", "offload", "minimal"};
    return names[std::clamp(r, 0, 3)];
}

void write_network(FILE* f, const NetworkConfig& n) {
    std::fprintf(f,
        "[Network]\n"
        "; Which network NR runs. It can be changed in game at any time: the drop-down in NR Control (OptiScaler\n"
        "; routes, opened with End) or on ReShade's Add-ons page, or the Hotkey; a change is written here, so the next\n"
        "; game start uses it.\n"
        "\n"
        "Model = %s\n"
        "; CC_SMALL_FP8                  = the default network of NVIDIA 310.9.16\n"
        "; CC_SMALL_FP8_OPTIMIZED        = this project's network: CC_SMALL_FP8 made faster; its weights are\n"
        ";                                 made from CC_SMALL_FP8's model at install; ACO Mode only (below)\n"
        "; CC_SILVER_AARDWOLD            = the network of 310.8.0 (also preset 1 of 310.9.16)\n"
        "; CC_SILVER_AARDWOLD_OPTIMIZED  = this project's faster CC_SILVER_AARDWOLD, its picture very close to it; its weights\n"
        ";                                 are made from CC_SILVER_AARDWOLD's model at install; ACO Mode only (below)\n"
        "; A network that cannot run (e.g. no 310.9.16 model file) is greyed out in the menus with the reason, and the\n"
        "; hotkey skips it.\n"
        "\n"
        "Hotkey = %s\n"
        "; Cycles through the networks that can run, to compare them on the same picture. Empty = no hotkey. Ctrl,\n"
        "; Shift, Alt and one key, e.g. Alt+F9\n"
        "\n"
        "Sound = %d\n"
        "; A sound when the network changes (hotkey, menu or this file): one note = CC_SMALL_FP8, two notes going down = CC_SILVER_AARDWOLD,\n"
        "; two notes going up = CC_SILVER_AARDWOLD_OPTIMIZED, one high note = CC_SMALL_FP8_OPTIMIZED. 0 = silent\n"
        "\n"
        "Residency = %s\n"
        "; What is kept of a network that is no longer running. The networks share one activation memory, so what is kept is mainly the weights.\n"
        "; When switching back, the current network keeps running until the other one is ready.\n"
        "; auto     = only the weights stay in video memory, switching back is quick; when video memory runs short they move to RAM, and are freed when RAM runs short too (default)\n"
        "; resident = the whole network stays in video memory; switching back is instant, uses the most video memory\n"
        "; offload  = the weights move to RAM and all video memory is freed; switching back copies them back\n"
        "; minimal  = video memory and RAM are freed; switching back builds the network again\n"
        "; NR off for more than 10 s: offload and minimal also treat the running network so; auto only when video memory runs short\n"
        "\n"
        "Motion Without Depth = %d\n"
        "; Where the network reads a pixel's motion vector to fetch the previous frame. Applied after a game restart.\n"
        "; 1 = the pixel's own motion vector, depth not used, as NVIDIA's DLL does (default)\n"
        "; 0 = with depth, the motion vector of whichever of the pixel and its four diagonal neighbours is nearest\n"
        ";     the camera\n"
        "; Only matters for consecutive frames with motion vectors and depth: the edges of moving objects\n"
        "\n"
        "Resize History = %d\n"
        "; What happens to NR's previous result when the game's render size changes (dynamic resolution). Only\n"
        "; matters with NR before the upscaler.\n"
        "; 0 = dropped, NR starts again at the new size, as NVIDIA's DLL does (default)\n"
        "; 1 = scaled to the new size and kept. Steadier in our tests when the size changes often, but not what\n"
        ";     NVIDIA's DLL does. Most DLSS games jitter their input, which hides most of the restart, so it is off\n"
        ";     by default\n"
        "\n"
        "Style Grade = %d\n"
        "; The grade of the Natural and Cinematic styles:\n"
        "; 1 = as NVIDIA's DLL: the picture is graded for the style after the network (default)\n"
        "; 0 = the picture of 0.0.6 and earlier (without that step after the network). Standard is not affected;\n"
        ";     applied at once\n"
        "\n"
        "Style Grade Acceleration = %d\n"
        "; The Style grade's calculation (only with Style Grade = 1):\n"
        "; 1 = an equivalent formula that takes less GPU time (default)\n"
        "; 0 = computed step by step; applied at once\n"
        "\n"
        "OSD = %s\n"
        "; the running network in the corner of the picture:\n"
        "; switch = while a switch builds, its progress; then the new network for 3 s (default)\n"
        "; always = all the time\n"
        "; cost   = all the time, with each layer's GPU time split into the network and its processing, and the sums\n"
        "; off    = never\n"
        "\n"
        "Memory Guard = %d\n"
        "; 1 = a network is built only while the video memory it needs is free (what it needs: measured on your GPU\n"
        ";     at its first build), and the running one steps aside once video memory has run out\n"
        "; 0 = no such check: NR builds and runs in whatever video memory is left (default). A game left short of video\n"
        ";     memory may stutter or fail to load its own data. Applied at once\n"
        "\n"
        "History Precision = %d\n"
        "; The precision of the images NR keeps its previous result in:\n"
        "; 16 = 16-bit, as NVIDIA's DLL keeps it; half the memory (default)\n"
        "; 32 = 32-bit, as up to 0.0.8.1 (4K: 133 MB more a network, 66 MB more each further pass)\n"
        "; With several passes the two can differ in fine detail. Applied at once (the previous result starts afresh)\n"
        "\n"
        "; ACO Mode is not a setting: the network always runs as machine code made in advance by the ACO compiler (the\n"
        "; one the Linux version uses), loaded by the AMD driver. When that cannot be used, NR Control and dlssnr-amd.log\n"
        "; say why, and RDNA4 runs the network compiled by the AMD driver instead (without CC_SMALL_FP8_OPTIMIZED\n"
        "; and CC_SILVER_AARDWOLD_OPTIMIZED); RDNA3 and RDNA3.5 have no NR then.\n"
        "\n"
        "[CC_SILVER_AARDWOLD_OPTIMIZED]\n"
        "Layers = %d\n"
        "; How many of CC_SILVER_AARDWOLD_OPTIMIZED's layers run in a faster form. It changes only how the network\n"
        "; computes, not the resolution; every level's picture stays very close to CC_SILVER_AARDWOLD's. 0 = Quality: none\n"
        "; in int4, every layer at CC_SILVER_AARDWOLD's precision;\n"
        "; 1 = Balanced: some of them in int4; 2 = Performance: also fixed attention on the first full-resolution\n"
        "; layers; 3 = Ultra Performance (default): also more int4 layers, the fastest.\n"
        "; Changed in game, the network is built again\n"
        "\n"
        "[CC_SMALL_FP8_OPTIMIZED]\n"
        "Layers = %d\n"
        "; The same for CC_SMALL_FP8_OPTIMIZED. 0 and 1 = Quality (default); 2 = Performance: fixed attention on\n"
        "; the first full-resolution layer and, at 4K-class resolutions, fewer keys in some attention heads; 3 = Ultra\n"
        "; Performance: also int4 layers in the middle of the network, the fastest. 2 and 3 run on RDNA4 only for now\n"
        "; (RDNA3 / RDNA3.5: Quality).\n"
        "; Changed in game, the network is built again\n"
        "\n", nr::network_codename(n.model), n.hotkey.c_str(), n.sound ? 1 : 0, residency_name(n.residency),
        n.motion_without_depth ? 1 : 0, n.resize_history ? 1 : 0, n.style_grade ? 1 : 0, n.style_grade_accel ? 1 : 0, osd_name(n.osd),
        n.memory_guard ? 1 : 0, n.history_f16 ? 16 : 32, n.silver_aardwold_layers, n.small_fp8_layers);
}

void write_preprocess(FILE* f, const PreprocessConfig& p) {
    const auto& v = p.values;
    std::fprintf(f,
        "[Preprocess]\n"
        "; Changes the picture the NR network is shown (exposure, display curve, contrast, saturation),\n"
        "; and so how NR edits the picture.\n"
        "; Two uses:\n"
        ";   - a personal look, in any game: change the settings below. It departs from the original look;\n"
        ";     it may be better or worse.\n"
        ";   - games that do not hand their exposure to the upscaler: NR gets a picture several stops too\n"
        ";     dark and turns it green and grainy (007 First Light); turning it on fixes that.\n"
        "; Values marked [upstream] are the same as off; with every value at [upstream] nothing runs.\n"
        "; Numbers may have decimals.\n"
        "; The first time it is turned on (the hotkey too) NR rebuilds, and a second or two of frames\n"
        "; go without NR.\n"
        "\n"
        "Enabled = %d\n"
        "; 0 = off, no preprocessing runs (default)\n"
        "; 1 = on; by default only the filmic curve, no exposure change. The Hotkey switches it in game for this run, never written to this file\n"
        "\n"
        "Exposure = %s\n"
        "; off   = no exposure change [upstream] (the game's exposure when it gives one, else a fixed white point)\n"
        "; auto  = auto exposure after Unreal Engine's design: adjusts to the picture's brightness, up or\n"
        ";         down, and follows scene changes smoothly. For games that give no exposure, such as 007\n"
        ";         First Light. When a game gives its exposure properly and you want your own colour look,\n"
        ";         use off, not auto\n"
        "; fixed = no automatic change; ExposureBias alone\n"
        "\n"
        "ExposureBias = %.2f\n"
        "; exposure compensation in EV (stops), -8 .. +8. 0 = none [upstream]\n"
        "; every stop is a factor of 2: +1 = the network sees it twice as bright, -1 = half\n"
        "; fixed: the whole gain, the same every frame\n"
        "; auto:  added to what auto works out; the sum is the gain. Auto +4.5 with ExposureBias = 0.5 =\n"
        ";        5 stops up\n"
        "; off:   unused\n"
        "\n"
        "Curve = %s\n"
        "; the display curve of the picture the NR network is shown. Test the effect yourself; the hotkey\n"
        "; compares on the same picture\n"
        "; none = no change [upstream], neutral, reinhard, filmic, gt, aces, agx\n"
        "\n"
        "Contrast = %.2f\n"
        "; contrast of the picture the NR network is shown, about mid grey, 0.5 .. 2. 1.0 = no change\n"
        "; [upstream]\n"
        "\n"
        "Saturation = %.2f\n"
        "; saturation of the picture the NR network is shown, 0.05 .. 2 (not 0). 1.0 = no change [upstream]\n"
        "\n"
        "Inverse = %d\n"
        "; how NR's change is put back (only when Curve, Contrast or Saturation is not at its [upstream] value):\n"
        ";   1 = through the bounded inverse of the curve and the rest (default); clipping, the gain limit and storage precision still affect changes in bright areas\n"
        ";   0 = by the ratio of NR's change in the picture it saw; gentler changes in bright areas\n"
        "\n"
        "Hotkey = %s\n"
        "; switches the whole preprocess on and off in the game (flips Enabled for this run), to compare\n"
        "; on the same picture. Never written to this file. Empty = no hotkey. Ctrl, Shift, Alt and one\n"
        "; key, e.g. Alt+F9\n"
        "\n"
        "Sound = %d\n"
        "; a short sound when it switches (hotkey or this file): two notes going up = on, going down = off.\n"
        "; 0 = silent\n",
        v.enabled ? 1 : 0, kExposures[std::clamp(v.exposure, 0, 2)], v.bias_ev,
        kCurves[std::clamp(v.curve, 0, 6)], v.contrast, v.saturation, v.inverse ? 1 : 0, p.hotkey.c_str(),
        p.sound ? 1 : 0);
}

void write_inspect(FILE* f, const InspectConfig& i) {
    std::fprintf(f,
        "\n[Inspect]\n"
        "; NR Control's comparison and debugging tools (the menu's Compare page); apply when saved. On the ReShade route: the Add-ons page.\n"
        "\n"
        "Compare = %u\n"
        "; 0 = off (default); 1 = side by side; 2 = split line (NR off on one side, on on the other)\n"
        "Split = %.2f\n"
        "; 0 .. 1, default 0.5. Where the split line is\n"
        "Zoom = %.2f\n"
        "; 1 .. 2, default 1. Side by side: 1 = each side the whole picture (black bars above and below); 2 = each half filled (sides cropped).\n"
        "Swap = %s\n"
        "; true = the NR-on side on the left\n"
        "Tags = %s\n"
        "TagScale = %.2f\n"
        "; Tags = true: NR off / NR on written at the top of each side; TagScale 0.5 .. 4, default 1.5, the text size\n"
        "Layer = %d\n"
        "; 0 = compare the final picture (every layer at the last place that runs, all off against all on, default); N = only layer N's own input and output\n"
        "ApplyModel = %s\n"
        "; false = the layer runs as usual (same cost) but its result is not put on the picture, to compare back and forth\n"
        "; for the chosen layer only (Layer = N):\n"
        "DebugView = %u\n"
        "; 0 = off (default); 1 = the network's input; 2 = the network's output; 3 = the network's change x20 (grey = no change).\n"
        "; RenoDX layers show it in the network's own encoding\n"
        "SkinMask = %s\n"
        "; true = wilsjo2 layers: the skin weight (white = skin) in place of the picture\n"
        "HoldFrame = %s\n"
        "; true = this layer's input is kept from one frame and used every frame after (for tuning; motion and neighbouring frames are not representative)\n"
        "SpatialOutlines = %s\n"
        "; true = wilsjo2 layers with SpatialCompression: the work area (orange) and the centre band (cyan) drawn\n",
        i.compare, double(i.split), double(i.zoom), i.swap ? "true" : "false", i.tags ? "true" : "false",
        double(i.tag_scale), i.layer, i.apply_model ? "true" : "false", i.debug_view, i.skin_mask ? "true" : "false",
        i.hold ? "true" : "false", i.spatial_outlines ? "true" : "false");
}

void write_hudfix(FILE* f, const HudFixConfig& h) {
    std::fprintf(f,
        "\n[HudFix]\n"
        "; HUD FIX: layers at Present leave the game's HUD (crosshair, health bars, subtitles, menus) as it is. Applies when saved.\n"
        "\n"
        "Mode = %s\n"
        "; off = off (the default); auto = the best of the ones below that can be used;\n"
        "; game = the HUD-less picture the game hands to frame generation (FSR 3.1, XeSS frame generation, DLSS-G through Streamline or NGX; D3D12 games):\n"
        ";        NR runs on the HUD-less picture, the HUD is put back as it was, frame generation gets NR's picture; only when the game runs frame\n"
        ";        generation and hands over a HUD-less picture. OptiScaler's own frame generation gets no such picture; captured serves those games;\n"
        "; captured = the picture taken before the game draws its HUD: NR runs on it, the HUD is put back as it was (games that draw the HUD over\n"
        ";            the finished picture; not Vulkan or D3D9 games on the ReShade route); where a D3D12 game composes its HUD in its final pass,\n"
        ";            the picture that pass reads, used where it matches the presented frame outside the HUD.\n"
        "; A method that cannot be used is greyed out in the menu with the reason\n"
        "ShowMask = %s\n"
        "; true = shows the HUD's area (white = HUD, kept as the game drew it), for debugging\n",
        h.mode == 1 ? "auto" : h.mode == 2 ? "game" : h.mode == 3 ? "captured" : h.mode == 4 ? "estimated" : "off",
        h.show_mask ? "true" : "false");
}

void write_nrcontrol(FILE* f) {
    std::fprintf(f,
        "\n[NRControl]\n"
        "; NR Control, this project's menu (the OptiScaler route).\n"
        "\n"
        "MenuKey = End\n"
        "; The key that opens and closes NR Control (Esc closes it too): one key, with Ctrl, Shift or Alt if wanted,\n"
        "; e.g. End, F7, Ctrl+M, Alt+Home. Empty = no key: NR Control cannot be opened until a key is set here again.\n"
        "; A text that names no key leaves End. Applied at once\n"
        "\n"
        "PassOptiScalerKey = 0\n"
        "; 1 = while NR Control is open, OptiScaler's menu key (Insert, or OptiScaler.ini [Menu] ShortcutKey) still reaches\n"
        "; OptiScaler, so its menu opens and closes over NR Control. 0 (default) = NR Control keeps every key while open\n"
        "\n"
        "Language =\n"
        "; The menus' language (NR Control and the ReShade Add-ons page): the name of a file in the lang folder of\n"
        "; dlssnr-amd, without .txt; empty = English. The README.txt there says how to make one. Applied at once\n"
        "\n"
        "Layers = 0\n"
        "; 0 = one layer (default): only the first [LayerN] runs (without any [LayerN]: the one layer of [RenoDX] /\n"
        "; [wilsjo2]); other [LayerN] sections stay in the file and do not run. 1 = several layers (Add a layer on the\n"
        "; NR chain page), each a whole NR run with its own processing, network, place and settings. For ordinary\n"
        "; stacking use the layer's Passes, not layers. Applied at once\n");
}

void write_gpu(FILE* f) {
    std::fprintf(f,
        "\n[GPU]\n"
        "; Which network the GPU runs is decided by its architecture. Takes effect when the game restarts.\n"
        "\n"
        "Architecture = auto\n"
        "; auto (default) = AMD's driver tells it (its compiler names the GPU the code is for; a renamed or spoofed GPU -\n"
        ";                  OptiScaler's GPU spoofing - does not change that)\n"
        "; rdna4 = RDNA4. rdna3 = RDNA3 or RDNA3.5\n"
        "; Set it by hand where NR says it cannot tell the GPU: it is then used as set, whatever the driver or the GPU's\n"
        "; IDs say (a wrong one runs another GPU's machine code: the game may stop - set it back to auto)\n");
}

nr::arch::GpuArch gpu_manual(std::string* said) {
    static const std::pair<nr::arch::GpuArch, std::string> v = [] {
        char b[32] = {};
        nr::u8::profile("GPU", "Architecture", "auto", b, sizeof b,
                        nr::u8::ini_file(nr::pe::module_folder()));
        std::string t;
        for (const char* c = b; *c; ++c) if (!std::isspace(static_cast<unsigned char>(*c))) t += char(std::tolower(static_cast<unsigned char>(*c)));
        if (t == "rdna4") return std::make_pair(nr::arch::GpuArch::rdna4, t);
        if (t == "rdna3") return std::make_pair(nr::arch::GpuArch::rdna3, t);
        if (!t.empty() && t != "auto")
            log("[nr] dlssnr-amd.ini [GPU] Architecture = %s not understood (auto, rdna4 or rdna3): auto", t.c_str());
        return std::make_pair(nr::arch::GpuArch::unknown, std::string("auto"));
    }();
    if (said) *said = v.second;
    return v.first;
}
// (the identification asks through nr::arch::manual_reader: registered when this module loads)
const bool g_gpu_manual_registered = (nr::arch::manual_reader() = &gpu_manual, true);

void write_d3d12(FILE* f, bool enabled) {
    std::fprintf(f,
        "\n[D3D12Passthrough]\n"
        "; The OptiScaler route in D3D12 games on RDNA4, RDNA3 or RDNA3.5 (experimental): NR's network runs on the game's\n"
        "; own D3D12 device as ACO's machine code instead of through the Vulkan bridge. A game or GPU it cannot serve\n"
        "; uses the bridge (NR Control > Diagnostics says which). Takes effect when the game restarts.\n"
        "\n"
        "Enabled = %d\n"
        "; 1 = on, 0 = off (the Vulkan bridge for every D3D12 game, as before 0.0.8.4)\n", enabled ? 1 : 0);
}

void write_log(FILE* f, bool enabled, bool clear) {
    std::fprintf(f,
        "\n[Log]\n"
        "; dlssnr-amd.log in the game folder. Takes effect when the game restarts.\n"
        "\n"
        "Enabled = %d\n"
        "; 1 = write the log (default)\n"
        "; 0 = no log\n"
        "\n"
        "ClearOnStart = %d\n"
        "; 1 = clear the previous log at every game start (default)\n"
        "; 0 = keep appending to the previous log\n",
        enabled ? 1 : 0, clear ? 1 : 0);
}

bool restore_ini(const std::string& folder) {
    const std::string base = folder.empty() ? std::string(".") : folder;
    // (the game's folder not writable: the one in Documents, nr::u8::ini_file - made there from the game's own)
    const std::string ini = folder.empty() ? base + "\\dlssnr-amd.ini" : nr::u8::ini_file(folder);
    const std::string copy = base + "\\dlssnr-amd\\dlssnr-amd.default.ini";
    if (nr::u8::attributes(ini.c_str()) != INVALID_FILE_ATTRIBUTES) return false;
    if (nr::u8::attributes(copy.c_str()) == INVALID_FILE_ATTRIBUTES || !nr::u8::copy_file(copy.c_str(), ini.c_str(), TRUE))
        return false;
    nr::u8::clear_readonly(ini);
    log("[nr] dlssnr-amd.ini was missing: put back from dlssnr-amd\\dlssnr-amd.default.ini (the settings as installed)");
    return true;
}

void apply_debug_env(const std::string& folder) {
    static std::once_flag once;
    std::call_once(once, [&] {
        const std::string ini = nr::u8::ini_file(folder);
        FILE* file = nr::u8::fopen(ini.c_str(), "r");
        if (!file) return;
        std::string section;
        char line[1024];
        while (std::fgets(line, sizeof line, file)) {
            std::string text = line;
            const auto comment = text.find_first_of(";#");
            if (comment != std::string::npos) text = text.substr(0, comment);
            text = trim(text);
            if (text.empty()) continue;
            if (text.front() == '[') { section = lower(trim(text.substr(1, text.find(']') - 1))); continue; }
            const auto equals = text.find('=');
            if (section != "debug" || equals == std::string::npos) continue;
            const std::string key = trim(text.substr(0, equals)), value = trim(text.substr(equals + 1));
            if (key.rfind("NR_", 0) != 0 && key.rfind("DLSSNR_", 0) != 0) continue;
            SetEnvironmentVariableA(key.c_str(), value.c_str());   // GetEnvironmentVariable's readers
            _putenv((key + "=" + value).c_str());                    // and getenv's (the C runtime's own copy)
            log("[nr] [Debug] %s = %s (dlssnr-amd.ini)", key.c_str(), value.c_str());
        }
        std::fclose(file);
    });
}

void configure_network(const std::string& folder) {
    static std::once_flag once;
    std::call_once(once, [&] {
        const std::string root = folder.empty() ? std::string(".") : folder;
        // The bundle holds each architecture's network in its own folder (aco\rdna4, aco\rdna3); the process starts on
        // RDNA4's, and an RDNA3 device switches it to RDNA3's (nr::binary::use_rdna3).
        const std::string data = root + "\\dlssnr-amd",
                          bundle = data + "\\aco\\" + nr::arch::aco_folder(nr::arch::GpuArch::rdna4);
        if (nr::u8::attributes((bundle + "\\records").c_str()) == INVALID_FILE_ATTRIBUTES ||
            nr::u8::attributes((bundle + "\\shaders").c_str()) == INVALID_FILE_ATTRIBUTES) {
            log("[nr] ACO Mode: %s has no ACO network (records\\, shaders\\): the driver's compiler is used", bundle.c_str());
            nr::binary::disable("this installation has no ACO network (dlssnr-amd\\aco; run install.bat again)");
            return;
        }
        // Templates: the native network shaders, under their own name or the one shell-aliases.txt gives
        // ("<bundle name> <native name>" per line: a kernel the Windows build names otherwise).
        std::map<std::string, std::string> aliases;
        if (FILE* file = nr::u8::fopen((bundle + "\\shell-aliases.txt").c_str(), "r")) {
            char a[128], b[128];
            while (std::fscanf(file, "%127s %127s", a, b) == 2) aliases[a] = b;
            std::fclose(file);
        }
        // The imported binaries are kept in aco-cache\ (made again when the driver or the files change).
        const std::string cache = nr::u8::writable_data(root) + "\\aco-cache";   // (Documents when the folder is read-only)
        nr::u8::make_dir(cache.c_str(), nullptr);
        nr::binary::configure(bundle, {bundle + "\\shell", data + "\\shaders", data + "\\shaders\\temporal"}, cache,
                              std::move(aliases));
        log("[nr] ACO Mode: the network runs ACO's machine code from %s", bundle.c_str());
    });
}

bool PreprocessFile::poll(const std::string& path, PreprocessConfig& out) {
    uint64_t stamp = stamp_of(path);
    if (!stamp && !tried_) {   // the installed copy first (restore_ini)
        // (the game's folder read-only: `path` is the file in Documents, the installed copy is in the game's folder)
        const std::string game = nr::pe::module_folder() ? nr::pe::module_folder() : "";
        const size_t cut = path.find_last_of("\\/");
        const std::string folder = !game.empty() && nr::u8::ini_file(game) == path ? game
                                   : cut == std::string::npos                     ? std::string()
                                                                                   : path.substr(0, cut);
        if (restore_ini(folder)) stamp = stamp_of(path);
    }
    if (!stamp) {
        if (tried_) return false;
        tried_ = true;
        // No file and no installed copy: the OptiScaler route's file as install.ps1 writes it without the RenoDX style
        // (make_ini.py dlssnr-amd-optiscaler.ini: every section, the same functions, the same defaults, the same order),
        // so everything can be edited and NR Control's settings have their places.
        if (FILE* f = nr::u8::fopen(path.c_str(), "w")) {
            const Config d{};
            RenoDXConfig renodx = d.renodx;
            renodx.enabled = false;
            write_network(f, d.network);
            write_preprocess(f, d.preprocess);
            write_renodx(f, renodx);
            write_wilsjo2(f);
            write_inspect(f, InspectConfig{});
            write_hudfix(f, HudFixConfig{});
            write_nrcontrol(f);
            write_d3d12(f, nr::pe::d3d12_passthrough::kDefaultEnabled);
            write_gpu(f);
            write_log(f, d.log_enabled, d.log_clear);
            std::fclose(f);
            log("[nr] dlssnr-amd.ini was missing (and dlssnr-amd\\dlssnr-amd.default.ini too): written with the defaults");
            stamp_ = stamp_of(path);
        }
        out = PreprocessConfig{};
        return true;
    }
    if (stamp == stamp_) return false;
    PreprocessConfig next{};
    if (!parse_preprocess_file(path, next)) return false;
    stamp_ = stamp;
    tried_ = false;   // deleted later (the game running): put back again
    out = next;
    return true;
}

Preprocess PreprocessSwitch::frame(const PreprocessConfig& file) {
    if (file.hotkey != key_text_) {
        key_text_ = file.hotkey;
        if (!key_text_.empty() && !parse_hotkey(key_text_, vk_, mods_)) {
            log("[nr] preprocess: Hotkey \"%s\" not understood; no hotkey", key_text_.c_str());
            vk_ = 0;
        } else if (key_text_.empty()) vk_ = 0;
    }
    if (file.values.enabled != file_enabled_) { file_enabled_ = file.values.enabled; have_override_ = false; }
    if (vk_) {
        const bool down = key_down(vk_) && ((mods_ & MOD_CONTROL) != 0) == key_down(VK_CONTROL) &&
                          ((mods_ & MOD_SHIFT) != 0) == key_down(VK_SHIFT) &&
                          ((mods_ & MOD_ALT) != 0) == key_down(VK_MENU);
        if (down && !down_ && focused()) {
            override_ = !(have_override_ ? override_ : file_enabled_);
            have_override_ = true;
        }
        down_ = down;
    }
    Preprocess p = file.values;
    p.enabled = have_override_ ? override_ : file_enabled_;
    const bool on = p.active();
    if (logged_ && on != last_on_) {
        switched_ms_ = GetTickCount64();
        if (file.sound) play_cue(on);
    }
    if (!logged_ || on != last_on_ || (on && p != last_)) {
        if (on) log("[nr] preprocess on: %s", describe(p).c_str());
        else if (logged_) log("[nr] preprocess off");
        logged_ = true;
    }
    last_on_ = on; last_ = p;
    return p;
}

// The network switch's cue: one note for CC_SMALL_FP8 (a higher one for CC_SMALL_FP8_OPTIMIZED), two going down
// for CC_SILVER_AARDWOLD, two going up for CC_SILVER_AARDWOLD_OPTIMIZED.
void play_network_cue(int n) {
    if (nr::network_silver_aardwold_optimized(n)) play_cue(true);
    else if (n == nr::kSilverAardwold) play_cue(false);
    else play_note(nr::network_small_fp8_optimized(n) ? 1320.0f : 880.0f);
}

// What runs instead of a network that cannot: the same model's other network first (an optimized network at a lower
// level - Ultra Performance, Performance, Balanced, Quality - before its model), else the other model.
int NetworkSwitch::fallback(int n) const {
    static const int order[nr::kNetworkChoices][4] = {
        {nr::kSilverAardwold, nr::kSilverAardwoldOptimizedFp8, nr::kSilverAardwoldOptimized, nr::kSilverAardwoldOptimizedFp8},  // kSmallFp8
        {nr::kSmallFp8, nr::kSilverAardwoldOptimizedFp8, nr::kSilverAardwoldOptimized, nr::kSmallFp8},          // kSilverAardwold
        {nr::kSilverAardwoldOptimizedFp8, nr::kSilverAardwold, nr::kSmallFp8, nr::kSmallFp8},                  // kSilverAardwoldOptimized
        {nr::kSmallFp8, nr::kSilverAardwold, nr::kSilverAardwoldOptimizedFp8, nr::kSilverAardwoldOptimized},   // kSmallFp8Optimized
        {nr::kSilverAardwold, nr::kSmallFp8, nr::kSmallFp8, nr::kSmallFp8},                                    // kSilverAardwoldOptimizedFp8
        {nr::kSilverAardwoldOptimized, nr::kSilverAardwoldOptimizedFp8, nr::kSilverAardwold, nr::kSmallFp8},   // kSilverAardwoldOptimizedPerformance
        {nr::kSilverAardwoldOptimizedPerformance, nr::kSilverAardwoldOptimized, nr::kSilverAardwoldOptimizedFp8, nr::kSilverAardwold},  // kSilverAardwoldOptimizedUltra
        {nr::kSmallFp8Optimized, nr::kSmallFp8, nr::kSilverAardwold, nr::kSilverAardwoldOptimizedFp8},        // kSmallFp8OptimizedPerformance
        {nr::kSmallFp8OptimizedPerformance, nr::kSmallFp8Optimized, nr::kSmallFp8, nr::kSilverAardwold}};     // kSmallFp8OptimizedUltra
    for (int c : order[n]) if (available(c)) return c;
    return n;
}

// A list entry as it runs now: an optimized network as its Layers key picks it (a lower level when that one cannot
// run here).
int NetworkSwitch::listed(int c) const {
    int n = nr::network_with_levels(c, file_.silver_aardwold_layers, file_.small_fp8_layers);
    if (n == nr::kSmallFp8OptimizedUltra && !available(n)) n = nr::kSmallFp8OptimizedPerformance;
    if (n == nr::kSmallFp8OptimizedPerformance && !available(n)) return nr::kSmallFp8Optimized;
    if (n == nr::kSilverAardwoldOptimizedUltra && !available(n)) n = nr::kSilverAardwoldOptimizedPerformance;
    if (n == nr::kSilverAardwoldOptimizedPerformance && !available(n)) n = nr::kSilverAardwoldOptimized;
    return n == nr::kSilverAardwoldOptimized && !available(n) ? nr::kSilverAardwoldOptimizedFp8 : n;
}

int NetworkSwitch::next_available(int from) const {   // in the order they are listed (nr::kNetworkList)
    const int at = nr::network_rank(from);
    for (int k = 1; k <= nr::kNetworkListed; ++k) {
        const int c = listed(nr::kNetworkList[(at + k) % nr::kNetworkListed]);
        if (available(c)) return c;
    }
    return from;
}

void NetworkSwitch::unavailable(int n, const std::string& why) {
    if (n < 0 || n >= nr::kNetworkChoices || reason_[n] == why) return;
    reason_[n] = why;
    if (!why.empty()) {
        log("[nr] %s is not available in this run: %s", nr::network_label(n), why.c_str());
        if (want_ == n) {
            want_ = fallback(n);
            log("[nr] running %s instead", nr::network_label(want_));
        }
    }
}

// One key of section `section_name` in the file, everything else as it was (the line rewritten in place, or added to the
// section; the section added at the end when the file has none).
void NetworkSwitch::write_key(const char* section_name, const char* key, const std::string& value) {
    if (ini_.empty()) return;
    std::string text;
    if (FILE* f = nr::u8::fopen(ini_.c_str(), "rb")) {
        char buf[4096]; size_t got;
        while ((got = std::fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, got);
        std::fclose(f);
    }
    const std::string lkey = lower(key), lsection = lower(section_name);
    std::string out, section;
    bool done = false;
    size_t at = 0;
    while (at < text.size()) {
        size_t eol = text.find('\n', at);
        std::string line = text.substr(at, eol == std::string::npos ? std::string::npos : eol - at + 1);
        at = eol == std::string::npos ? text.size() : eol + 1;
        std::string t = trim(line.substr(0, line.find_first_of(";#")));
        if (!t.empty() && t.front() == '[') {
            if (!done && lower(section) == lsection) { out += std::string(key) + " = " + value + "\n"; done = true; }
            const auto e = t.find(']');
            section = trim(t.substr(1, e == std::string::npos ? std::string::npos : e - 1));
        } else if (!done && lower(section) == lsection) {
            const auto eq = t.find('=');
            if (eq != std::string::npos && lower(trim(t.substr(0, eq))) == lkey) {
                out += std::string(key) + " = " + value + (line.size() && line.back() == '\n' ? "\n" : "");
                done = true;
                continue;
            }
        }
        out += line;
    }
    if (!done) out += (lower(section) == lsection ? "" : "\n[" + std::string(section_name) + "]\n") + std::string(key) + " = " + value + "\n";
    if (const DWORD e = nr::u8::write_whole(ini_, out))   // (the file as it was: the choice holds for this run only)
        log("[nr] dlssnr-amd.ini could not be saved (error %lu): [%s] %s = %s is not kept for the next start", e,
            section_name, key, value.c_str());
    stamp_ = stamp_of(ini_);
}

// Model in the file (and an optimized network's level: Layers in the section of its codename; a level that stands for
// two values - CC_SMALL_FP8_OPTIMIZED's Quality - leaves the key as it is when it already picks it).
void NetworkSwitch::write(int n) {
    write_key("Network", "Model", nr::network_codename(n));
    if (nr::network_levelled(n) && nr::network_with_levels(n, file_.silver_aardwold_layers, file_.small_fp8_layers) != n) {
        const bool small_fp8 = nr::network_small_fp8_optimized(n);
        write_key(nr::network_codename(n), "Layers", std::to_string(nr::network_layers(n)));
        (small_fp8 ? file_.small_fp8_layers : file_.silver_aardwold_layers) = nr::network_layers(n);
    }
    file_.model = n;
}

void NetworkSwitch::set(int n) {
    if (n < 0 || n >= nr::kNetworkChoices || !available(n)) return;
    write(n);
    if (want_ == n) return;
    want_ = n;
    log("[nr] network %s (menu)", nr::network_label(n));
    if (file_.sound) play_network_cue(n);
}

int NetworkSwitch::frame(const std::string& ini) {
    ini_ = ini;
    if (const uint64_t e = config_epoch(); e != epoch_) { epoch_ = e; checked_ms_ = 0; }
    const uint64_t now = GetTickCount64();
    // the ini is parsed again only when its write time changed (one attribute query a second, not a read)
    uint64_t stamp = 0;
    if (want_ < 0 || (now - checked_ms_ >= 1000 && (checked_ms_ = now, stamp = stamp_of(ini)) != stamp_)) {
        checked_ms_ = now;
        stamp_ = want_ < 0 ? stamp_of(ini) : stamp;
        Config c;
        bool legacy = false;
        parse(ini, c, legacy);
        const bool changed = c.network.model != file_.model;   // (the Layers keys included: they pick the optimized ones' levels)
        file_ = c.network;
        if (want_ < 0) {
            char e[48] = {};
            const unsigned long n = GetEnvironmentVariableA("DLSSNR_MODEL", e, sizeof e);
            const int env = n && n < sizeof e ? nr::network_with_levels(nr::network_choice(e), file_.silver_aardwold_layers, file_.small_fp8_layers) : -1;
            want_ = env >= 0 ? env : file_.model;
            if (!available(want_)) want_ = fallback(want_);
            log("[nr] network %s at start (%s)%s", nr::network_label(want_), env >= 0 ? "DLSSNR_MODEL" : "dlssnr-amd.ini",
                file_.hotkey.empty() ? "" : (", Hotkey " + file_.hotkey + " cycles through the networks").c_str());
        } else if (changed && file_.model != want_) {
            // Model changed in the file while the game runs (NR Control, or edited): switch as the hotkey does
            if (available(file_.model)) {
                want_ = file_.model;
                log("[nr] network %s (dlssnr-amd.ini)", nr::network_label(want_));
                if (file_.sound) play_network_cue(want_);
            } else {
                log("[nr] dlssnr-amd.ini asks for %s, not available in this run: %s", nr::network_label(file_.model),
                    reason_[file_.model].c_str());
            }
        }
        if (file_.hotkey != key_text_) {
            key_text_ = file_.hotkey;
            vk_ = 0;
            if (!key_text_.empty() && !parse_hotkey(key_text_, vk_, mods_)) {
                log("[nr] network Hotkey \"%s\" not understood; no hotkey", key_text_.c_str());
                vk_ = 0;
            }
        }
    }
    if (vk_) {
        const bool down = key_down(vk_) && ((mods_ & MOD_CONTROL) != 0) == key_down(VK_CONTROL) &&
                          ((mods_ & MOD_SHIFT) != 0) == key_down(VK_SHIFT) &&
                          ((mods_ & MOD_ALT) != 0) == key_down(VK_MENU);
        if (down && !down_ && focused()) {
            const int n = next_available(want_);
            if (n != want_) {
                want_ = n;
                write(n);
                log("[nr] network %s (hotkey)", nr::network_label(n));
                if (file_.sound) play_network_cue(n);
            }
        }
        down_ = down;
    }
    return want_;
}

double PreprocessSwitch::since_switch() const {
    return switched_ms_ ? double(GetTickCount64() - switched_ms_) / 1000.0 : 1e9;
}

void Config::resolve() {
    auto& k = controls;
    k.per_pass.assign(size_t(kMaxPasses) - 1, PassControls{});
    for (size_t i = 0; i < k.per_pass.size(); ++i) {
        const PassOverride& o = pass[i];
        PassControls& p = k.per_pass[i];
        p.used = true;
        p.style = o.style.value_or(k.style);
        p.intensity = o.intensity.value_or(k.intensity);
        p.local_structure = o.local_structure.value_or(k.local_structure);
        p.local_tone = o.local_tone.value_or(0.0f);
        p.skin_structure = o.skin_structure.value_or(k.skin_structure);
        p.automatic_mask = o.automatic_mask.value_or(k.automatic_mask);
    }
}

void Config::load(const std::string& path) {
    Config next{};
    bool legacy = false;
    if (!parse(path, next, legacy)) {
        *this = Config{};
        resolve();
        save(path, true);   // the installed file (make_ini.py dlssnr-amd-addon.ini) as it comes
        return;
    }
    *this = next;
    stamp_ = stamp_of(path);
    if (legacy) save(path);
}

bool Config::reload(const std::string& path) {
    const uint64_t stamp = stamp_of(path);
    if (!stamp || stamp == stamp_) return false;
    Config next{};
    bool legacy = false;
    if (!parse(path, next, legacy)) return false;
    *this = next;
    stamp_ = stamp;
    return true;
}

static const char* const kClassicScalers[] = {"bilinear", "catmullrom", "lanczos3", "fsr1"};

void Config::save(const std::string& path, bool whole) {
    FILE* f = nr::u8::fopen(path.c_str(), "w");
    if (!f) return;
    auto flag = [](bool b) { return b ? "true" : "false"; };
    const auto& k = controls;
    std::fprintf(f,
        "; DLSSNR-AMD-Vulkan ReShade add-on settings; edits take effect when saved, also in game.\n"
        "[DlssNr]\n"
        "Enabled=%s\n"
        "; 1..3; 1..30 with UnlockPasses=true\n"
        "Passes=%d\n"
        "UnlockPasses=%s\n"
        "; Model resolution, 0.25..2; above 1 is supersampling: the picture is enlarged for the network and the result made small again, slower the larger\n"
        "WorkingScale=%.3f\n"
        "; spatial compression (as OptiScaler DLSS-NR's SpatialCompression): true = the centre of the picture the network sees (SpatialCenterX/Y,\n"
        "; percent of the picture, default 80) keeps its density and the surround is compressed, into SpatialWorkX/Y (percent, default 90); faster,\n"
        "; less NR at the edges; SpatialOffsetX/Y move the centre, SpatialShiftX/Y share the compression between the sides (percent, default 0)\n"
        "SpatialCompression=%s\n"
        "SpatialCenterX=%.1f\n"
        "SpatialCenterY=%.1f\n"
        "SpatialWorkX=%.1f\n"
        "SpatialWorkY=%.1f\n"
        "SpatialOffsetX=%.1f\n"
        "SpatialOffsetY=%.1f\n"
        "SpatialShiftX=%.1f\n"
        "SpatialShiftY=%.1f\n"
        "; the filter with WorkingScale above 1 (as OptiScaler DLSS-NR's ScalingDownscaler): 0 = FSR 1 (bilinear);\n"
        "; otherwise bicubic up and down by: 1 = bicubic; 2 = Catmull-Rom; 3 = Lanczos 2; 4 = Lanczos 3 (default);\n"
        "; 5 = Kaiser 2; 6 = Kaiser 3; 7 = MAGIC\n"
        "ScalingDownscaler=%d\n"
        "; 0 Standard, 1 Natural, 2 Cinematic\n"
        "Style=%d\n"
        "Intensity=%.3f\n"
        "LocalStructure=%.3f\n"
        "LocalTone=%.3f\n"
        "; -1 follows LocalStructure\n"
        "SkinStructure=%.3f\n"
        "AutoMask=%s\n"
        "; Apply edit: Detail strength 0..2, Colour strength 0..4 (above 1 adds saturation),\n"
        "; Highlight guard 1..8\n"
        "TransferStrength=%.3f\n"
        "ColourStrength=%.3f\n"
        "MaxRatio=%.3f\n"
        "; Model resolution below 1: how the model's result is enlarged back to full resolution:\n"
        ";   0 Bilinear: the model's input and output are both enlarged bilinearly, then composed as at 100%%\n"
        ";   1 Matched residual (default): the model's change, enlarged, is added to the full-resolution picture\n"
        ";   2 Lighting + colour: the lighting and colour of the model's change as one enlarged edit applied to the full-resolution picture\n"
        ";   3 Edge-aware lighting + colour: lighting and colour of the change enlarged apart (weighted by the full-resolution picture's edges), then applied\n"
        ";   4 Classic: the model's output picture is enlarged directly, the way ClassicScaler says\n"
        "Transfer=%d\n"
        "; How Transfer=4 enlarges: bilinear, catmullrom, lanczos3, fsr1\n"
        "ClassicScaler=%s\n"
        "; the highlight curve of HDR pictures handed to the network (as OptiScaler DLSS-NR's ReversibleMode): 0 = soft knee (default); 1 = Neutwo;\n"
        "; 2 = Neutwo, the network's result replaces the composition; 3 = Hybrid; 4 = Hybrid, the network's result replaces the composition.\n"
        "; 2 and 4 use the network's result directly on SDR pictures too\n"
        "ReversibleMode=%d\n"
        "; ReversibleMode 2 or 4 with Model resolution below 1: the game picture's local contrast put back into the network's result, 0..2, 0 = off (default)\n"
        "ReplaceDetailStrength=%.3f\n"
        "; skin protection (as OptiScaler DLSS-NR's SkinProtection): true = by how skin-like a pixel is, NR's lighting change is kept by\n"
        "; SkinDetail (skin) / EnvironmentDetail (elsewhere) and its colour change by SkinColour / EnvironmentColour, 0..1,\n"
        "; 1 = all kept, 0 = the game's own; with false (default) these four do nothing\n"
        "SkinProtection=%s\n"
        "SkinDetail=%.3f\n"
        "SkinColour=%.3f\n"
        "EnvironmentDetail=%.3f\n"
        "EnvironmentColour=%.3f\n"
        "; from pass 2 on, own settings: Pass2Style, Pass2Intensity, Pass2LocalStructure,\n"
        "; Pass2LocalTone, Pass2SkinStructure, Pass2AutoMask, Pass3... the same.\n"
        "; what is not written follows pass 1, LocalTone defaulting to 0.\n",
        flag(k.enabled), k.passes, flag(unlock_passes), model_scale, flag(spatial.on),
        spatial.centre[0], spatial.centre[1], spatial.work[0], spatial.work[1], spatial.offset[0], spatial.offset[1],
        spatial.shift[0], spatial.shift[1], std::clamp(k.scaling_downscaler, 0, 7), k.style,
        k.intensity, k.local_structure, k.local_tone, k.skin_structure, flag(k.automatic_mask),
        k.detail_strength, k.colour_strength, k.max_ratio, kEnlargeToIni[std::clamp(k.transfer, 0, 4)],
        kClassicScalers[std::clamp(k.classic_scaler, 0, 3)], std::clamp(k.reversible_mode, 0, 4), k.replace_detail,
        flag(k.skin_protection), k.skin_detail, k.skin_colour,
        k.environment_detail, k.environment_colour);
    for (int n = 2; n <= kMaxPasses; ++n) {
        const PassOverride& o = pass[size_t(n) - 2];
        if (o.style) std::fprintf(f, "Pass%dStyle=%d\n", n, *o.style);
        if (o.intensity) std::fprintf(f, "Pass%dIntensity=%.3f\n", n, *o.intensity);
        if (o.local_structure) std::fprintf(f, "Pass%dLocalStructure=%.3f\n", n, *o.local_structure);
        if (o.local_tone) std::fprintf(f, "Pass%dLocalTone=%.3f\n", n, *o.local_tone);
        if (o.skin_structure) std::fprintf(f, "Pass%dSkinStructure=%.3f\n", n, *o.skin_structure);
        if (o.automatic_mask) std::fprintf(f, "Pass%dAutoMask=%s\n", n, flag(*o.automatic_mask));
    }
    std::fprintf(f,
        "\n; This project's own settings\n"
        "; 0..1: how much the network's output block blends its previous answer into this one; 1 = as NVIDIA's original (default), 0 = off\n"
        "PostHistory=%.3f\n"
        "; White point of linear-light input\n"
        "WhitePoint=%.3f\n"
        "; true (default): the network's noise seed changes every frame, as in NVIDIA's original; false: the same seed every frame\n"
        "NoiseEveryFrame=%s\n"
        "; true (default): the network's input block also reads its previous answer, moved along the motion vectors, as\n"
        "; NVIDIA's original; false: off. Without motion vectors there is no history either way\n"
        "PreHistory=%s\n"
        "; Where the ReShade routes' motion vectors come from: vort (in this package) or lumenite (LumeniteFX Kernel by\n"
        "; Afzaal, installed from its author's GitHub with install.bat (LumeniteFX: y); when it is missing or cannot be used,\n"
        "; vort runs and dlssnr-amd.log says why)\n"
        "MotionVectors=%s\n"
        "; DirectPresent (without DLSS5_Feed.fx): off, auto (default: run guide-less RenoDX directly if DLSS5_Feed is absent), always (fallback at Present)\n"
        "DirectPresent=%s\n",
        history, white_point, flag(k.noise_every_frame), flag(k.pre_history), motion_vectors == 1 ? "lumenite" : "vort",
        direct_present == 0 ? "off" : direct_present == 2 ? "always" : "auto");
    std::fputs("\n", f);
    write_network(f, network);
    write_preprocess(f, preprocess);
    write_renodx(f, renodx);
    if (whole) {
        write_inspect(f, InspectConfig{});
        HudFixConfig hud{};
        hud.mode = 0;   // HUD FIX off on the ReShade route
        write_hudfix(f, hud);
    }
    write_log(f, log_enabled, log_clear);
    std::fclose(f);
    stamp_ = stamp_of(path);
}

}  // namespace nr::pe

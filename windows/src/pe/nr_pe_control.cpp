// See nr_pe_control.hpp.
#include "nr_pe_control.hpp"
#include "nr_d3d12_passthrough.hpp"
#include "nr_path_win.hpp"
#include "nr_pe_events.hpp"
#include "nr_control_shared.hpp"
#include "nr_pe_config.hpp"
#include "nr_pe_log.hpp"
#include "nr_screenshot.hpp"
#include "nr_vram_ledger.hpp"

#include <windows.h>
#include <tlhelp32.h>
#include "MinHook.h"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace nr::pe::control {
namespace {
nr::control::Shared* shared();
}
nr::control::Shared* page() { return shared(); }
namespace {

nr::control::Shared* g_shared = nullptr;

// The menu is drawn by this DLL (nr_pe_menu.cpp), so the page is plain memory of the process.
nr::control::Shared* shared() {
    static nr::control::Shared* page = [] {
        auto* s = new nr::control::Shared{};
        s->version = nr::control::kVersion;
        s->magic = nr::control::kMagic;
        s->net_running = s->net_want = s->building_net = 3;   // none yet (nr::NetworkChoice)
        g_shared = s;
        return s;
    }();
    return page;
}

// ---- the game window's input for the menu ----
// The window the menu's input is read from: the one NR Control's swap chain presents to (menu_window), else the largest
// visible window of the process. The largest window alone was wrong where a game shows a launch splash while its own
// window is not yet visible or in front: the splash was taken and kept (it is hidden, not destroyed), the game's window
// was never the foreground one, End was never read.
std::atomic<HWND> g_window{nullptr};
std::atomic<HWND> g_wanted{nullptr};   // the swap chain's window, from the menu
std::atomic<bool> g_window_cross_process{false};
std::atomic<bool> g_hooks_engaged{false};
// Every window we subclassed keeps its own previous procedure: the window we read from can change while messages of the
// last one are still being dispatched on the game's thread.
struct Subclassed { std::atomic<HWND> window{nullptr}; std::atomic<WNDPROC> previous{nullptr}; };
Subclassed g_subclassed[8];
WNDPROC previous_of(HWND window) {
    for (const auto& s : g_subclassed)
        if (s.window.load() == window) return s.previous.load();
    return nullptr;
}

// While the menu is open the game gets none of the keyboard and mouse, as under ReShade's overlay: its window messages
// are dropped (window_proc), and what it would read directly is held still - the cursor position where it was when
// the menu opened, raw mouse and keyboard input empty, every key up. A game that hides the cursor and clips it (mouse
// look) keeps putting the cursor back in the middle of its window, so the clip is lifted and the game's ClipCursor /
// SetCursorPos wait; its last clip is put back when the menu closes.
// Our own input thread (watch) still reads the real state.
using ClipCursorFn = BOOL(WINAPI*)(const RECT*);
using SetCursorPosFn = BOOL(WINAPI*)(int, int);
using GetCursorPosFn = BOOL(WINAPI*)(POINT*);
using GetCursorInfoFn = BOOL(WINAPI*)(CURSORINFO*);
using KeyStateFn = SHORT(WINAPI*)(int);
using GetKeyboardStateFn = BOOL(WINAPI*)(BYTE*);
using GetRawInputDataFn = UINT(WINAPI*)(HRAWINPUT, UINT, void*, UINT*, UINT);
using GetRawInputBufferFn = UINT(WINAPI*)(RAWINPUT*, UINT*, UINT);
ClipCursorFn g_real_clip = nullptr;
SetCursorPosFn g_real_setpos = nullptr;
GetCursorPosFn g_real_getpos = nullptr, g_real_physpos = nullptr;
GetCursorInfoFn g_real_cursorinfo = nullptr;
KeyStateFn g_real_async = nullptr, g_real_keystate = nullptr;
GetKeyboardStateFn g_real_keyboard = nullptr;
GetRawInputDataFn g_real_rawdata = nullptr;
GetRawInputBufferFn g_real_rawbuffer = nullptr;
std::mutex g_clip_mutex;
bool g_game_clipped = false;
RECT g_game_clip{};
POINT g_frozen{};
std::atomic<bool> g_menu_open{false};
std::atomic<DWORD> g_watch_thread{0};

bool held() {
    return g_menu_open.load() && g_hooks_engaged.load(std::memory_order_acquire) &&
           !g_window_cross_process.load(std::memory_order_acquire) && GetCurrentThreadId() != g_watch_thread.load();
}
// [NRControl] PassOptiScalerKey = 1: OptiScaler's menu key (its OptiScaler.ini [Menu] ShortcutKey, Insert) still
// reaches the game's window and OptiScaler while NR Control is open, so OptiScaler's menu opens and closes over
// ours. 0 (default): NR Control keeps every key. The key, or 0 when off; watch() reads both files once a second.
std::atomic<int> g_pass_vk{0};
bool passed(int vk) { const int p = g_pass_vk.load(std::memory_order_relaxed); return p != 0 && vk == p; }

BOOL WINAPI clip_cursor(const RECT* r) {
    {
        std::lock_guard<std::mutex> lock(g_clip_mutex);
        g_game_clipped = r != nullptr;
        if (r) g_game_clip = *r;
    }
    return held() ? TRUE : g_real_clip(r);
}
BOOL WINAPI set_cursor_pos(int x, int y) { return held() ? TRUE : g_real_setpos(x, y); }
BOOL WINAPI get_cursor_pos(POINT* p) {
    if (!held() || !p) return g_real_getpos(p);
    *p = g_frozen;
    return TRUE;
}
BOOL WINAPI get_physical_cursor_pos(POINT* p) {
    if (!held() || !p) return g_real_physpos(p);
    *p = g_frozen;
    return TRUE;
}
BOOL WINAPI get_cursor_info(CURSORINFO* ci) {
    const BOOL ok = g_real_cursorinfo(ci);
    if (ok && ci && held()) ci->ptScreenPos = g_frozen;
    return ok;
}
SHORT WINAPI get_async_key_state(int vk) { return held() && !passed(vk) ? 0 : g_real_async(vk); }
SHORT WINAPI get_key_state(int vk) { return held() && !passed(vk) ? 0 : g_real_keystate(vk); }
BOOL WINAPI get_keyboard_state(BYTE* keys) {
    const BOOL ok = g_real_keyboard(keys);
    if (ok && keys && held()) {
        const int p = g_pass_vk.load(std::memory_order_relaxed);
        const BYTE kept = p > 0 && p < 256 ? keys[p] : 0;
        std::memset(keys, 0, 256);
        if (p > 0 && p < 256) keys[p] = kept;
    }
    return ok;
}
UINT WINAPI get_raw_input_data(HRAWINPUT h, UINT command, void* data, UINT* size, UINT header) {
    const UINT r = g_real_rawdata(h, command, data, size, header);
    if (held() && data && command == RID_INPUT && r != UINT(-1) && r >= sizeof(RAWINPUTHEADER)) {
        auto* in = static_cast<RAWINPUT*>(data);
        if (in->header.dwType == RIM_TYPEMOUSE) {
            in->data.mouse.lLastX = in->data.mouse.lLastY = 0;
            in->data.mouse.usButtonFlags = 0;
            in->data.mouse.usButtonData = 0;
        } else if (in->header.dwType == RIM_TYPEKEYBOARD && !passed(in->data.keyboard.VKey)) {
            in->data.keyboard.VKey = 0xFF;   // no key
            in->data.keyboard.MakeCode = 0;
            in->data.keyboard.Message = 0;
        }
    }
    return r;
}
UINT WINAPI get_raw_input_buffer(RAWINPUT* data, UINT* size, UINT header) {
    const UINT r = g_real_rawbuffer(data, size, header);   // read anyway: nothing held back is delivered later
    return data && held() && r != UINT(-1) ? 0u : r;
}

bool hook_input() {
    static bool tried = false, ok = false;
    if (tried) return ok;
    tried = true;
    HMODULE user32 = GetModuleHandleA("user32.dll");
    struct Hook { const char* name; void* detour; void** real; } hooks[] = {
        {"ClipCursor", reinterpret_cast<void*>(&clip_cursor), reinterpret_cast<void**>(&g_real_clip)},
        {"SetCursorPos", reinterpret_cast<void*>(&set_cursor_pos), reinterpret_cast<void**>(&g_real_setpos)},
        {"GetCursorPos", reinterpret_cast<void*>(&get_cursor_pos), reinterpret_cast<void**>(&g_real_getpos)},
        {"GetPhysicalCursorPos", reinterpret_cast<void*>(&get_physical_cursor_pos), reinterpret_cast<void**>(&g_real_physpos)},
        {"GetCursorInfo", reinterpret_cast<void*>(&get_cursor_info), reinterpret_cast<void**>(&g_real_cursorinfo)},
        {"GetAsyncKeyState", reinterpret_cast<void*>(&get_async_key_state), reinterpret_cast<void**>(&g_real_async)},
        {"GetKeyState", reinterpret_cast<void*>(&get_key_state), reinterpret_cast<void**>(&g_real_keystate)},
        {"GetKeyboardState", reinterpret_cast<void*>(&get_keyboard_state), reinterpret_cast<void**>(&g_real_keyboard)},
        {"GetRawInputData", reinterpret_cast<void*>(&get_raw_input_data), reinterpret_cast<void**>(&g_real_rawdata)},
        {"GetRawInputBuffer", reinterpret_cast<void*>(&get_raw_input_buffer), reinterpret_cast<void**>(&g_real_rawbuffer)},
    };
    const MH_STATUS init = MH_Initialize();
    ok = user32 && (init == MH_OK || init == MH_ERROR_ALREADY_INITIALIZED);
    // Each on its own: one that fails leaves the others. Windows exports some of these as one function (its
    // GetPhysicalCursorPos is GetCursorPos): hooked once, which serves both.
    std::vector<void*> done;
    for (const Hook& h : hooks) {
        void* at = ok ? reinterpret_cast<void*>(GetProcAddress(user32, h.name)) : nullptr;
        if (!at) continue;
        if (std::find(done.begin(), done.end(), at) != done.end()) continue;
        if (MH_CreateHook(at, h.detour, h.real) == MH_OK && MH_EnableHook(at) == MH_OK) done.push_back(at);
        else log("[nr] NR Control: %s could not be hooked; the game may still see it under the menu", h.name);
    }
    // the cursor's own three, which closing the menu needs (where the game's clip and cursor are put back)
    ok = ok && g_real_clip && g_real_setpos && g_real_getpos;
    if (!g_real_physpos) g_real_physpos = g_real_getpos;
    return ok;
}

// The menu opened or closed: hold the game's input and lift its clip, or give both back.
void menu_changed(bool open) {
    log("[nr] NR Control %s", open ? "opened" : "closed");
    if (open) {
        if (g_window_cross_process.load(std::memory_order_acquire)) {
            g_hooks_engaged.store(false, std::memory_order_release);
            g_menu_open.store(true);
            return;
        }
        if (!hook_input()) { g_hooks_engaged.store(false, std::memory_order_release); g_menu_open.store(open); return; }
        g_hooks_engaged.store(true, std::memory_order_release);
        g_real_getpos(&g_frozen);
        g_menu_open.store(true);
        g_real_clip(nullptr);
    } else {
        g_menu_open.store(false);
        if (!g_hooks_engaged.exchange(false, std::memory_order_acq_rel)) return;
        std::lock_guard<std::mutex> lock(g_clip_mutex);
        g_real_clip(g_game_clipped ? &g_game_clip : nullptr);
        g_real_setpos(g_frozen.x, g_frozen.y);   // the cursor back where the game left it
    }
}

LRESULT CALLBACK window_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    nr::control::Shared* s = g_shared;
    if (s && s->wayland && hwnd == g_window.load()) {   // (a window read before: its messages only pass through)
        if (msg == WM_MOUSEWHEEL) s->wheel += GET_WHEEL_DELTA_WPARAM(wp);
        if (msg == WM_CHAR && s->menu_open && wp >= 32) {
            s->chars[s->chars_written % 64] = uint32_t(wp);
            ++s->chars_written;
        }
        if (s->menu_open) {
            // The menu has the keyboard and mouse: the game's window gets none of it (but OptiScaler's menu key
            // with PassOptiScalerKey on).
            const bool pass = (msg == WM_KEYDOWN || msg == WM_KEYUP || msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP) &&
                              passed(int(wp));
            if (!pass) {
                if (msg == WM_INPUT) return DefWindowProcW(hwnd, msg, wp, lp);
                if ((msg >= WM_KEYFIRST && msg <= WM_KEYLAST) || (msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST)) return 0;
            }
        }
    }
    const WNDPROC previous = previous_of(hwnd);
    return previous ? CallWindowProcW(previous, hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
}

// Read the menu's input from `window` from now on: subclassed once (kept while the process lives - another hook may
// have subclassed it over ours, so ours is never taken out), its previous procedure its own.
void take_window(HWND window) {
    DWORD pid = 0, root_pid = 0;
    GetWindowThreadProcessId(window, &pid);
    const HWND root = GetAncestor(window, GA_ROOT);
    if (root) GetWindowThreadProcessId(root, &root_pid);
    const bool same_process = (pid == GetCurrentProcessId());
    const bool cross_process = !same_process || (root_pid != 0 && root_pid != GetCurrentProcessId());
    if (!cross_process && !previous_of(window)) {
        Subclassed* slot = nullptr;
        for (auto& s : g_subclassed)
            if (!s.window.load()) { slot = &s; break; }
        if (!slot) return;   // eight windows already: keep the one we have
        // (the previous procedure is in place before ours can be called)
        slot->previous.store(reinterpret_cast<WNDPROC>(GetWindowLongPtrW(window, GWLP_WNDPROC)));
        slot->window.store(window);
        const auto was = reinterpret_cast<WNDPROC>(
            SetWindowLongPtrW(window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&window_proc)));
        if (was && was != &window_proc) slot->previous.store(was);
    }
    g_window_cross_process.store(cross_process, std::memory_order_release);
    g_window.store(window);
    nr::pe::set_focus_window(cross_process ? window : nullptr);
    wchar_t cls[64] = {};
    GetClassNameW(window, cls, 64);
    RECT r{};
    GetClientRect(window, &r);
    char name[192] = {};
    WideCharToMultiByte(CP_UTF8, 0, cls, -1, name, sizeof name - 1, nullptr, nullptr);
    const char* origin = window == g_wanted.load()
        ? (cross_process ? ", its swap chain's, cross-process read-only" : ", its swap chain's")
        : (cross_process ? ", parent process fallback, cross-process read-only" : ", the largest of the process");
    log("[nr] NR Control: the menu's input comes from the game's window %p (%s, %ldx%ld%s)", static_cast<void*>(window),
        name, long(r.right), long(r.bottom), origin);
}

bool is_overlay_helper_window(HWND h) {
    const LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
    return (ex & (WS_EX_NOACTIVATE | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW)) != 0 || !IsWindowEnabled(h);
}

// The game's window: the largest visible activatable top-level window of this process (falling back to any visible
// window if all visible windows look like overlay helpers, e.g. RemixGuiInputSink).
HWND game_window() {
    struct Find {
        HWND best = nullptr;
        long area = 0;
        bool best_fg = false;
        bool best_unowned = false;
        HWND fallback = nullptr;
        long fallback_area = 0;
        HWND fg = nullptr;
    } f;
    f.fg = GetForegroundWindow();
    EnumWindows([](HWND h, LPARAM p) -> BOOL {
        auto& f = *reinterpret_cast<Find*>(p);
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        RECT r{};
        if (pid == GetCurrentProcessId() && IsWindowVisible(h) && GetClientRect(h, &r)) {
            const long area = long(r.right - r.left) * long(r.bottom - r.top);
            if (area <= 0) return TRUE;
            if (area > f.fallback_area) { f.fallback_area = area; f.fallback = h; }
            if (is_overlay_helper_window(h)) return TRUE;
            const bool is_fg = (h == f.fg);
            const bool unowned = (GetWindow(h, GW_OWNER) == nullptr);
            if (area > f.area ||
                (area == f.area && ((is_fg && !f.best_fg) || (is_fg == f.best_fg && unowned && !f.best_unowned)))) {
                f.area = area;
                f.best = h;
                f.best_fg = is_fg;
                f.best_unowned = unowned;
            }
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&f));
    return f.best ? f.best : f.fallback;
}

void read_pass_key() {   // [NRControl] PassOptiScalerKey and OptiScaler's [Menu] ShortcutKey, once a second
    static ULONGLONG last = 0;
    const ULONGLONG now = GetTickCount64();
    if (last && now - last < 1000) return;
    last = now;
    const std::string folder = module_folder();
    char v[32] = {};
    nr::u8::profile("NRControl", "PassOptiScalerKey", "0", v, sizeof v, nr::u8::ini_file(folder));
    int vk = 0;
    if (std::atoi(v) == 1 || !_stricmp(v, "true")) {
        char k[32] = {};
        nr::u8::profile("Menu", "ShortcutKey", "auto", k, sizeof k, folder + "\\OptiScaler.ini");
        const std::string t = k;
        vk = t.empty() || t == "auto" ? VK_INSERT : int(std::strtol(t.c_str(), nullptr, 0));
        if (vk <= 0 || vk >= 256) vk = 0;
    }
    if (vk != g_pass_vk.exchange(vk)) {
        if (vk) log("[nr] NR Control: OptiScaler's menu key (0x%02X) reaches OptiScaler while NR Control is open ([NRControl] PassOptiScalerKey)", vk);
        else if (last) log("[nr] NR Control: every key stays with NR Control while it is open");
    }
}

std::wstring process_image_path(DWORD pid) {
    using QueryNameFn = BOOL(WINAPI*)(HANDLE, DWORD, LPWSTR, PDWORD);
    static const QueryNameFn query_name = [] {
        const HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
        return k32 ? reinterpret_cast<QueryNameFn>(reinterpret_cast<void*>(GetProcAddress(k32, "QueryFullProcessImageNameW")))
                   : nullptr;
    }();
    if (!query_name || !pid) return {};
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return {};
    std::wstring path(32768, L'\0');
    DWORD len = DWORD(path.size());
    const BOOL ok = query_name(h, 0, path.data(), &len);
    CloseHandle(h);
    if (!ok || !len) return {};
    path.resize(len);
    return path;
}

DWORD same_exe_parent_pid() {
    static const DWORD cached = []() -> DWORD {
        const DWORD self = GetCurrentProcessId();
        DWORD ppid = 0;
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap != INVALID_HANDLE_VALUE) {
            PROCESSENTRY32W pe{};
            pe.dwSize = sizeof pe;
            for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
                if (pe.th32ProcessID == self) { ppid = pe.th32ParentProcessID; break; }
            }
            CloseHandle(snap);
        }
        if (!ppid || ppid == self) return 0;
        const std::wstring self_exe = process_image_path(self);
        const std::wstring parent_exe = process_image_path(ppid);
        if (self_exe.empty() || parent_exe.empty() || _wcsicmp(self_exe.c_str(), parent_exe.c_str()) != 0) return 0;
        return ppid;
    }();
    return cached;
}

HWND parent_foreground_window() {
    const DWORD ppid = same_exe_parent_pid();
    if (!ppid) return nullptr;
    const HWND fg = GetForegroundWindow();
    if (!fg || !IsWindowVisible(fg) || is_overlay_helper_window(fg)) return nullptr;
    DWORD fg_pid = 0;
    GetWindowThreadProcessId(fg, &fg_pid);
    if (fg_pid != ppid) return nullptr;
    RECT r{};
    if (!GetClientRect(fg, &r) || r.right < 320 || r.bottom < 200) return nullptr;
    return fg;
}

void watch() {
    g_watch_thread.store(GetCurrentThreadId());
    for (;;) {
        read_pass_key();
        nr::control::Shared* s = g_shared;
        const bool open = s && s->menu_open != 0;
        if (s && open != g_menu_open.load()) menu_changed(open);
        if (open && g_hooks_engaged.load(std::memory_order_acquire) && g_real_clip) {   // a clip set some other way while the menu is open
            RECT clip{}, screen{GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN), 0, 0};
            screen.right = screen.left + GetSystemMetrics(SM_CXVIRTUALSCREEN);
            screen.bottom = screen.top + GetSystemMetrics(SM_CYVIRTUALSCREEN);
            if (GetClipCursor(&clip) && !EqualRect(&clip, &screen)) g_real_clip(nullptr);
        }
        if (s) {   // for the X11 menu: its swap chain's X window need not be the one X gives the focus
            DWORD pid = 0;
            const HWND fg = GetForegroundWindow();
            if (fg) GetWindowThreadProcessId(fg, &pid);
            s->game_focused = fg && pid == GetCurrentProcessId() ? 1u : 0u;
        }
        if (s && s->wayland) {
            HWND window = g_window.load();
            HWND wanted = g_wanted.load();
            if (wanted && !IsWindow(wanted)) wanted = nullptr;
            if (wanted && wanted != window) take_window(wanted);
            else if (!wanted) {
                if (!window || !IsWindow(window) || is_overlay_helper_window(window)) {
                    if (HWND largest = game_window(); largest && largest != window) take_window(largest);
                    else if (!window || !IsWindow(window)) {
                        if (HWND parent_fg = parent_foreground_window()) take_window(parent_fg);
                    }
                } else {
                    const HWND fg = GetForegroundWindow();
                    DWORD fg_pid = 0;
                    if (fg) GetWindowThreadProcessId(fg, &fg_pid);
                    RECT fr{};
                    const DWORD ppid = g_window_cross_process.load(std::memory_order_acquire) ? same_exe_parent_pid() : 0;
                    const bool allow_pid = fg_pid == GetCurrentProcessId() || (ppid != 0 && fg_pid == ppid);
                    if (fg && allow_pid && fg != window && fg != GetAncestor(window, GA_ROOT) &&
                        IsWindowVisible(fg) && !is_overlay_helper_window(fg) && GetClientRect(fg, &fr) &&
                        fr.right >= 320 && fr.bottom >= 200)
                        take_window(fg);
                }
            }
            window = g_window.load();
            if (window && !IsWindow(window)) {
                window = nullptr;
                g_window.store(nullptr);
                g_window_cross_process.store(false, std::memory_order_release);
                nr::pe::set_focus_window(nullptr);
            }
            if (window) {
                CURSORINFO ci{};
                ci.cbSize = sizeof ci;
                s->cursor_shown = GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) && ci.hCursor ? 1u : 0u;
                uint32_t keys[8] = {};
                // (the swap chain's window can be a child of the one in front)
                const HWND front = GetForegroundWindow();
                const HWND root = GetAncestor(window, GA_ROOT);
                const HWND root_owner = GetAncestor(window, GA_ROOTOWNER);
                const bool focused = front && (front == window || front == root || front == root_owner);
                if (!focused && front) {
                    DWORD front_pid = 0;
                    if (GetWindowThreadProcessId(front, &front_pid) && front_pid == GetCurrentProcessId()) {
                        static HWND last_mismatch = nullptr;
                        if (front != last_mismatch) {
                            last_mismatch = front;
                            log("[nr] NR Control: input paused because foreground window %p (same PID) does not match "
                                "swap-chain window %p (root=%p, owner=%p)",
                                static_cast<void*>(front), static_cast<void*>(window),
                                static_cast<void*>(root), static_cast<void*>(root_owner));
                        }
                    }
                }
                for (int vk = 1; vk < 256; ++vk)
                    if (focused && (GetAsyncKeyState(vk) & 0x8000)) keys[vk / 32] |= 1u << (vk % 32);
                // the presses first (nr_control_shared.hpp `pressed`), then the keys: a key seen down has its press
                static uint32_t last[8] = {};
                for (int w = 0; w < 8; ++w) {
                    if (const uint32_t now_down = keys[w] & ~last[w])
                        InterlockedOr(reinterpret_cast<volatile LONG*>(&s->pressed[w]), LONG(now_down));
                    last[w] = keys[w];
                }
                std::memcpy(s->keys, keys, sizeof keys);
                POINT p{};
                RECT r{};
                if (GetCursorPos(&p) && ScreenToClient(window, &p)) { s->mouse_x = p.x; s->mouse_y = p.y; }
                if (GetClientRect(window, &r)) { s->client_w = uint32_t(r.right); s->client_h = uint32_t(r.bottom); }
                s->buttons = (keys[0] & (1u << VK_LBUTTON) ? 1u : 0u) | (keys[0] & (1u << VK_RBUTTON) ? 2u : 0u) |
                             (keys[0] & (1u << VK_MBUTTON) ? 4u : 0u);
                ++s->input_seq;
            }
        }
        Sleep(s && (s->wayland || open) ? 4 : 50);
    }
}

}  // namespace

namespace {
nr::control::LayerStatus* row_of(nr::control::Shared* s, int number, bool make) {
    if (!s || number <= 0) return nullptr;
    for (auto& r : s->layers)
        if (r.number == uint32_t(number)) return &r;
    if (!make) return nullptr;
    for (auto& r : s->layers)
        if (!r.number) { std::memset(&r, 0, sizeof r); r.number = uint32_t(number); r.net = nr::control::kNoNet; return &r; }
    return nullptr;   // more layers than rows: the rest are not shown
}
}  // namespace

// The .asi's chain as chain_layers last had it (g_chain_known: it was ever told): report() makes rows for these only,
// so a run of a layer just taken out cannot bring its row back.
std::mutex g_chain_lock;
std::vector<int> g_chain;
bool g_chain_known = false;
std::vector<int> g_frame_layers;
std::vector<int> g_present_frame_layers;
std::unordered_map<int, uint64_t> g_layer_report_seq;
unsigned g_active_evaluations = 0;
bool g_evaluated = false;
ULONGLONG g_evaluated_ms = 0;
unsigned g_present_active = 0;
bool g_present_evaluated = false;
ULONGLONG g_present_evaluated_ms = 0;
thread_local unsigned t_present_eval_depth = 0;
LayerEvaluation::LayerEvaluation() {
    std::lock_guard<std::mutex> g(g_chain_lock);
    ++g_active_evaluations;
}
LayerEvaluation::~LayerEvaluation() {
    std::lock_guard<std::mutex> g(g_chain_lock);
    --g_active_evaluations;
    g_evaluated = true;
    g_evaluated_ms = GetTickCount64();
}
PresentEvaluation::PresentEvaluation() {
    ++t_present_eval_depth;
    std::lock_guard<std::mutex> g(g_chain_lock);
    ++g_present_active;
}
PresentEvaluation::~PresentEvaluation() {
    --t_present_eval_depth;
    std::lock_guard<std::mutex> g(g_chain_lock);
    --g_present_active;
    g_present_evaluated = true;
    g_present_evaluated_ms = GetTickCount64();
}
void present_layers() {
    nr::control::Shared* s = shared(); if (!s) s = page();
    std::lock_guard<std::mutex> g(g_chain_lock);
    const auto now = GetTickCount64();
    const bool recent_upscale = g_evaluated_ms && (now <= g_evaluated_ms || now - g_evaluated_ms < 1000);
    const bool consume_upscale = !g_active_evaluations && (g_evaluated || !recent_upscale);
    const bool recent_present = g_present_evaluated_ms && (now <= g_present_evaluated_ms || now - g_present_evaluated_ms < 1000);
    const bool consume_present = !g_present_active && (g_present_evaluated || !recent_present);
    for (auto& r : s->layers) {
        if (!r.number) continue;
        const bool is_present = r.placement == 2;
        if (is_present ? !consume_present : !consume_upscale) continue;
        auto& seen = is_present ? g_present_frame_layers : g_frame_layers;
        const auto it = std::find(seen.begin(), seen.end(), int(r.number));
        if (it != seen.end()) seen.erase(it);
        else if (r.state == 1) {
            r.state = 3; r.gpu_ms = r.network_ms = 0.f;
            std::snprintf(r.note, sizeof r.note, "not run on this presented frame");
        }
    }
    if (consume_upscale) {
        g_frame_layers.clear();
        g_evaluated = false;
    }
    if (consume_present) {
        g_present_frame_layers.clear();
        g_present_evaluated = false;
    }
}

void chain_layers(const std::vector<int>& numbers) {
    nr::control::Shared* s = shared();
    if (!s) s = page();
    {
        std::lock_guard<std::mutex> g(g_chain_lock);
        g_chain = numbers;
        g_chain_known = true;
    }
    for (auto& r : s->layers)
        if (r.number && std::find(numbers.begin(), numbers.end(), int(r.number)) == numbers.end()) std::memset(&r, 0, sizeof r);
    for (int n : numbers) row_of(s, n, true);
    if (numbers.empty()) {   // no layer runs: nothing of the last run's stays on the page (no report() comes now)
        s->gpu_ms = s->network_ms = 0.f;
        s->width = s->height = s->nr_width = s->nr_height = 0;
        s->render_width = s->render_height = s->output_width = s->output_height = 0;
        s->passes = 0;
        s->net_running = nr::control::kNoNet;
        s->building = 0;
        s->building_net = nr::control::kNoNet;
        s->panel_lines = 0;
        ++s->status_seq;
    }
}

void layer_reuse_group(int number,bool ready,float share,const char* reason) {
    auto* page=shared();
    if (auto* row=row_of(page,number,false)) {
        if (!ready && (!reason || !*reason) && row->reuse==2 && row->reuse_note[0]) return;
        row->state=ready?1u:3u; row->reuse=ready?1u:2u; row->reuse_share=ready?share:-1.f;
        std::snprintf(row->reuse_note,sizeof row->reuse_note,"%s",ready?"":reason && *reason?reason:NR_N("Waiting for the other frame reuse layers"));
        std::snprintf(row->note,sizeof row->note,"%s",row->reuse_note);
        row->updated=uint32_t(GetTickCount64());
    }
}

static void layer_reuse_status(int number, const char* reason, uint32_t state) {
    nr::control::Shared* s = shared();
    if (!s) s = page();
    if (auto* r = row_of(s, number, false)) {
        const bool changed=r->reuse!=2 || r->state!=state || std::strcmp(r->reuse_note,reason)!=0;
        r->state = state;
        r->reuse = 2; r->reuse_share = -1.f;
        r->passes = 0; r->network_ms = r->gpu_ms = 0.f;
        std::snprintf(r->reuse_note, sizeof r->reuse_note, "%s", reason);
        std::snprintf(r->note, sizeof r->note, "%s", reason);
        r->updated = uint32_t(GetTickCount64());
        if (changed) log("[nr] NR Control frame reuse: layer=%u state=%u reuse=%u passes=%u reason=%s",
                         r->number,r->state,r->reuse,r->passes,r->reuse_note);
        nr::pe::events::layer_state(number, state, reason);
    }
}

void layer_reuse_waiting(int number, const char* reason) { layer_reuse_status(number, reason, 2); }
void layer_reuse_failed(int number, const char* reason) { layer_reuse_status(number, reason, 3); }

void layer_changed(int number) {
    nr::control::Shared* s = shared();
    if (!s) s = page();
    nr::control::LayerStatus* r = row_of(s, number, false);
    if (!r) return;
    // A new report may refresh the timestamp before the new network has run.
    // Keep the row identity and placement, invalidate all measurements together.
    r->updated = 0;
    r->state = 0;
    r->note[0] = 0;
    r->net = nr::control::kNoNet;
    r->width = r->height = r->nr_width = r->nr_height = 0;
    r->passes = r->motion = r->reuse = 0;
    r->fast_passes = r->gpu_ms = r->network_ms = 0.f;
    r->reuse_share = -1.f;
    r->reuse_note[0] = 0;
    r->panel_lines = r->panel_at = 0;
}

void asi_facts(const char* build, const char* frame_gen) {
    nr::control::Shared* s = shared();
    if (!s) s = page();
    if (build) std::snprintf(s->asi_build, sizeof s->asi_build, "%s", build);
    if (frame_gen) std::snprintf(s->frame_gen, sizeof s->frame_gen, "%s", frame_gen);
}

void route_state(const char* text) {
    nr::control::Shared* s = shared();
    if (!s) s = page();
    std::snprintf(s->state, sizeof s->state, "%s", text ? text : "");
    ++s->status_seq;
}

void hud_facts(const char* now, const char* why_game, const char* why_captured, const char* why_estimated) {
    nr::control::Shared* s = shared();
    if (!s) s = page();
    if (now) std::snprintf(s->hud_now, sizeof s->hud_now, "%s", now);
    const char* why[3] = {why_game, why_captured, why_estimated};
    for (int i = 0; i < 3; ++i)
        if (why[i]) std::snprintf(s->hud_why[i], sizeof s->hud_why[i], "%s", why[i]);
}

void latency_facts(uint32_t al_state, float period_ms, float latency_ms, uint32_t pace_state, float hold_ms, float hold_frames,
                   uint32_t presents_per_frame) {
    nr::control::Shared* s = shared();
    if (!s) s = page();
    s->al_state = al_state; s->al_period_ms = period_ms; s->al_latency_ms = latency_ms;
    s->pace_state = pace_state; s->pace_hold_ms = hold_ms; s->pace_hold_frames = hold_frames; s->pace_presents = presents_per_frame;
    s->latency_updated = uint32_t(GetTickCount64());
}

void layer_ran(int number, uint32_t processing, uint32_t placement, uint32_t state, const char* note) {
    {   // a layer the chain no longer has (a Present that waited for its slot while the chain changed): no row again
        std::lock_guard<std::mutex> g(g_chain_lock);
        if (g_chain_known && std::find(g_chain.begin(), g_chain.end(), number) == g_chain.end()) return;
        auto& seen = placement == 2u ? g_present_frame_layers : g_frame_layers;
        if (std::find(seen.begin(), seen.end(), number) == seen.end()) seen.push_back(number);
    }
    nr::control::Shared* s = shared();
    if (!s) s = page();
    nr::control::LayerStatus* r = row_of(s, number, true);
    if (!r) return;
    if (r->processing != processing || r->placement != placement) {   // another processing / place: the old readings go
        const uint32_t n = r->number;
        std::memset(r, 0, sizeof *r);
        r->number = n;
        r->net = nr::control::kNoNet;
    }
    r->processing = processing;
    r->placement = placement;
    r->state = state;
    if (state != 1u) r->gpu_ms = r->network_ms = 0.f;
    std::snprintf(r->note, sizeof r->note, "%s", note ? note : "");
    r->updated = uint32_t(GetTickCount64());
    // a skip with no run after it is a state (the run's own result comes through report()); the place noted before a
    // run (state 1, "not recorded yet") is not
    if (state == 3u && std::strcmp(r->note, "not recorded yet") != 0) nr::pe::events::layer_state(number, state, r->note);
}

uint64_t layer_begin(int number, uint32_t processing, uint32_t placement) {
    uint64_t seq = 0;
    {
        std::lock_guard<std::mutex> g(g_chain_lock);
        if (g_chain_known && std::find(g_chain.begin(), g_chain.end(), number) == g_chain.end()) return 0;
        if (const auto it = g_layer_report_seq.find(number); it != g_layer_report_seq.end()) seq = it->second;
    }
    nr::control::Shared* s = shared();
    if (!s) s = page();
    nr::control::LayerStatus* r = row_of(s, number, true);
    if (!r) return seq;
    if (r->processing != processing || r->placement != placement) {
        const uint32_t n = r->number;
        std::memset(r, 0, sizeof *r);
        r->number = n;
        r->net = nr::control::kNoNet;
        r->processing = processing;
        r->placement = placement;
    }
    return seq;
}

void layer_end_unrecorded(int number, uint32_t processing, uint32_t placement, uint64_t seq_before, const char* note) {
    {
        std::lock_guard<std::mutex> g(g_chain_lock);
        if (const auto it = g_layer_report_seq.find(number); it != g_layer_report_seq.end() && it->second != seq_before)
            return;
    }
    layer_ran(number, processing, placement, 3u, note);
}

void layer_keep(int number, uint32_t placement) {
    std::lock_guard<std::mutex> g(g_chain_lock);
    if (g_chain_known && std::find(g_chain.begin(), g_chain.end(), number) == g_chain.end()) return;
    auto& seen = placement == 2u ? g_present_frame_layers : g_frame_layers;
    if (std::find(seen.begin(), seen.end(), number) == seen.end()) seen.push_back(number);
}

namespace {
std::once_flag g_watch_started;
uint32_t g_screenshot_seen = 0;
void start_watch_on(nr::control::Shared* s) {
    std::call_once(g_watch_started, [s] {
        g_screenshot_seen = s->screenshot_request;   // a press from before this run is not a request
        std::thread(watch).detach();
    });
}
}  // namespace

void start_input() {
    if (nr::control::Shared* s = shared()) start_watch_on(s);
}

void menu_window(void* window) {
    if (window) g_wanted.store(static_cast<HWND>(window));   // (the input watcher takes it over on its next look)
}

void report(const Status& st) {
    static uint64_t last = 0;
    uint32_t& screenshot_seen = g_screenshot_seen;
    nr::control::Shared* s = shared();
    if (!s) return;
    start_watch_on(s);
    if (s->screenshot_request != screenshot_seen) {
        screenshot_seen = s->screenshot_request;
        nr::pe::screenshot::request();
    }
    const uint64_t now = GetTickCount64();
    const nr::control::LayerStatus* const existing = row_of(s, st.layer, false);
    const bool is_present = t_present_eval_depth > 0 || (existing && existing->placement == 2u);
    {   // a run of a layer the chain no longer has (a frame in flight at the change): dropped, its row stays emptied
        std::lock_guard<std::mutex> g(g_chain_lock);
        if (g_chain_known && st.layer > 0 && std::find(g_chain.begin(), g_chain.end(), st.layer) == g_chain.end()) return;
        auto& seen = is_present ? g_present_frame_layers : g_frame_layers;
        if (std::find(seen.begin(), seen.end(), st.layer) == seen.end()) seen.push_back(st.layer);
        if (st.layer > 0) ++g_layer_report_seq[st.layer];
    }
    if (nr::control::LayerStatus* r = row_of(s, st.layer, true)) {   // a layer's row: every run
        r->state = !st.nr_on ? 3u : st.building && !st.ran ? 2u : st.waiting ? 3u : 1u;
        if (!st.nr_on) std::snprintf(r->note, sizeof r->note, "%s", NR_N("NR is off (toggle key)"));
        else if (st.waiting) std::snprintf(r->note, sizeof r->note, "%s", st.waiting_why.c_str());
        else r->note[0] = 0;
        r->net = st.net_running < 0 ? nr::control::kNoNet : uint32_t(st.net_running);
        r->width = st.width; r->height = st.height;
        r->nr_width = st.nr_width; r->nr_height = st.nr_height;
        r->passes = st.passes;
        r->fast_passes = st.fast_passes; r->motion = st.motion;
        if (r->state == 1u && st.spatial_missing)
            std::snprintf(r->note, sizeof r->note, "%s", nr::control::kSpatialMissingNote);
        else if (r->state == 1u && st.il_missing)
            std::snprintf(r->note, sizeof r->note, "%s", nr::control::il_missing_note(st.il_missing));
        else if (r->state == 1u && st.fast_fallback)
            std::snprintf(r->note, sizeof r->note, "%s", nr::control::fast_fallback_note(st.fast_fallback_spatial));
        r->gpu_ms = st.gpu_ms; r->network_ms = st.network_ms;
        if (st.reuse == 2u) {
            r->state = 3u;
            r->passes = 0;
            r->network_ms = 0.f;
            std::snprintf(r->note, sizeof r->note, "%s", st.reuse_note.c_str());
        }
        r->reuse = st.reuse; r->reuse_share = st.reuse_share;
        std::snprintf(r->reuse_note, sizeof r->reuse_note, "%s", st.reuse_note.c_str());
        r->updated = uint32_t(now);
        nr::pe::events::layer_state(st.layer, r->state, r->note);
        if (uint32_t(now) - r->panel_at >= 250u) {   // its engine data, four times a second
            r->panel_at = uint32_t(now);
            const size_t lines = std::min<size_t>(st.panel.size(), nr::control::kPanelLines);
            for (size_t i = 0; i < lines; ++i) std::snprintf(r->panel[i], sizeof r->panel[i], "%s", st.panel[i].c_str());
            r->panel_lines = uint32_t(lines);
        }
    }
    if (st.vram_known) {
        s->vram_process_kib = uint32_t(st.vram_usage >> 10);
        s->vram_budget_kib = uint32_t(st.vram_budget >> 10);
        s->vram_heap_kib = uint32_t(st.vram_heap >> 10);
    }
    if (now - last < 250) return;
    last = now;
    {   // NR's own video memory, by network and kind
        nr::vram::install_vulkan();   // again, should the entry points have been loaded anew
        uint64_t by[nr::vram::kOwners][nr::vram::kKinds];
        nr::vram::totals(by);
        for (int o = 0; o < nr::vram::kOwners; ++o)
            for (int k = 0; k < nr::vram::kKinds; ++k) s->vram_kib[o][k] = uint32_t(by[o][k] >> 10);
        s->vram_known = 1;
    }
    std::snprintf(s->screenshot, sizeof s->screenshot, "%s", nr::pe::screenshot::status());
    s->route = st.route;
    if (st.route && s->state[0]) s->state[0] = 0;
    s->renodx = st.renodx;
    s->nr_on = st.nr_on;
    s->gpu_ms = st.gpu_ms;
    s->network_ms = st.network_ms;
    s->width = st.width; s->height = st.height;
    s->nr_width = st.nr_width; s->nr_height = st.nr_height;
    s->render_width = st.render_width; s->render_height = st.render_height;
    s->placement = st.placement;
    s->output_width = st.output_width; s->output_height = st.output_height;
    s->passes = st.passes;
    s->net_running = st.net_running < 0 ? nr::control::kNoNet : uint32_t(st.net_running);
    s->net_want = st.net_want < 0 ? nr::control::kNoNet : uint32_t(st.net_want);
    for (int n = 0; n < nr::kNetworkChoices; ++n)
        std::snprintf(s->net_why[n], sizeof s->net_why[n], "%s", st.net_why[n].c_str());
    s->aco_state = uint32_t(st.aco); s->aco_rdna3 = st.aco_rdna3 ? 1u : 0u;
    std::snprintf(s->aco_why, sizeof s->aco_why, "%s", st.aco_why.c_str());
    // The D3D12 passthrough is on but frames went through the bridge within the last 2 s: Path "Bridge (fallback)"
    // (4), whatever this report's own path - the bridge is never shown as the passthrough.
    s->device_path = uint32_t((st.device_path == 1 || st.device_path == 3) &&
                              nr::pe::d3d12_passthrough::fell_back_recently() ? 4 : st.device_path);
    s->net_known = st.net_want >= 0;
    s->preprocess = st.preprocess;
    s->building = st.building;
    s->building_net = st.building && st.building_net >= 0 ? uint32_t(st.building_net) : nr::control::kNoNet;
    s->build_progress = st.build_progress;
    std::snprintf(s->build_phase, sizeof s->build_phase, "%s", st.build_phase.c_str());
    const size_t lines = std::min<size_t>(st.panel.size(), nr::control::kPanelLines);
    for (size_t i = 0; i < lines; ++i) std::snprintf(s->panel[i], sizeof s->panel[i], "%s", st.panel[i].c_str());
    s->panel_lines = uint32_t(lines);
    ++s->status_seq;
}

}  // namespace nr::pe::control

#include "nr_path_win.hpp"
#include "nr_pe_crash.hpp"

#include "nr_pe_log.hpp"

#include <windows.h>
#include <dbghelp.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>

namespace nr::pe {
namespace {

PVOID handler = nullptr;
LPTOP_LEVEL_EXCEPTION_FILTER prev_uef = nullptr;
HMODULE dbghelp = nullptr;
uintptr_t g_self_begin = 0;
uintptr_t g_self_end = 0;
uintptr_t g_host_begin = 0;
uintptr_t g_host_end = 0;
std::atomic<int> veh_reports{0};
std::atomic<int> uef_reports{0};
std::atomic<int> dump_state{0};   // 0 = idle/retryable, 1 = writing, 2 = written
std::atomic<DWORD> g_diag_tid{0};
std::atomic<const char*> g_diag_stage{nullptr};
std::atomic<DWORD> g_reporting_tid{0};
constexpr DWORD kDelayLoadModNotFound = 0xC06D007Eu;
constexpr DWORD kDelayLoadProcNotFound = 0xC06D007Fu;
std::atomic<int> delayload_reports{0};

struct DelayLoadInfoProbe {
    DWORD cb;
    const void* pidd;
    void** ppfn;
    const char* szDll;
    BOOL fImportByName;
    union {
        const char* szProcName;
        DWORD dwOrdinal;
    } dlp;
    HMODULE hmodCur;
    void* pfnCur;
    DWORD dwLastError;
};

void read_cstr_safe(const char* src, char* dst, size_t cap) {
    if (!cap) return;
    dst[0] = '\0';
    if (!src) return;
    size_t i = 0;
    for (; i + 1 < cap; ++i) {
        char ch = '\0';
        SIZE_T got = 0;
        if (!ReadProcessMemory(GetCurrentProcess(), src + i, &ch, 1, &got) || got != 1 || ch == '\0') break;
        dst[i] = ch;
    }
    dst[i] = '\0';
}

bool format_delay_load(const EXCEPTION_RECORD* rec, char* out, size_t out_sz) {
    if (!rec || !out || !out_sz) return false;
    if ((rec->ExceptionCode != kDelayLoadModNotFound && rec->ExceptionCode != kDelayLoadProcNotFound) ||
        rec->NumberParameters < 1 || !rec->ExceptionInformation[0])
        return false;
    DelayLoadInfoProbe info{};
    SIZE_T got = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(rec->ExceptionInformation[0]), &info,
                           sizeof info, &got) ||
        got != sizeof info || info.cb < sizeof info)
        return false;
    char dll[128] = {};
    read_cstr_safe(info.szDll, dll, sizeof dll);
    if (!dll[0]) std::strcpy(dll, "?");
    char proc[128] = {};
    if (info.fImportByName) {
        read_cstr_safe(info.dlp.szProcName, proc, sizeof proc);
        if (!proc[0]) std::strcpy(proc, "?");
    } else {
        std::snprintf(proc, sizeof proc, "#%lu", static_cast<unsigned long>(info.dlp.dwOrdinal));
    }
    if (rec->ExceptionCode == kDelayLoadModNotFound)
        std::snprintf(out, out_sz, "delay-load missing DLL '%s' (proc=%s, err=%lu)", dll, proc,
                      static_cast<unsigned long>(info.dwLastError));
    else
        std::snprintf(out, out_sz, "delay-load missing proc '%s' in '%s' (err=%lu)", proc, dll,
                      static_cast<unsigned long>(info.dwLastError));
    return true;
}
// The dump's file when the game's folder cannot be written (nr::u8::writable_folder: Documents\DLSSNR-AMD\<game>),
// made at install_crash_watch - no heap use at the crash; empty: beside the game's exe, as always.
wchar_t moved_dump[MAX_PATH * 2] = {};

struct LastErrorGuard {
    DWORD err = GetLastError();
    ~LastErrorGuard() { SetLastError(err); }
};

void module_bounds(HMODULE m, uintptr_t& begin, uintptr_t& end) {
    begin = 0;
    end = 0;
    if (!m) return;
    const auto base = reinterpret_cast<uintptr_t>(m);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + static_cast<uintptr_t>(dos->e_lfanew));
    if (nt->Signature != IMAGE_NT_SIGNATURE || !nt->OptionalHeader.SizeOfImage) return;
    begin = base;
    end = base + static_cast<uintptr_t>(nt->OptionalHeader.SizeOfImage);
}

bool in_our_modules(uintptr_t addr) {
    return (addr >= g_self_begin && addr < g_self_end) || (addr >= g_host_begin && addr < g_host_end);
}

bool is_our_context(const EXCEPTION_RECORD* rec, const CONTEXT* ctx, bool is_fatal) {
    if (is_fatal) {
        const DWORD diag_tid = g_diag_tid.load(std::memory_order_acquire);
        if (diag_tid && diag_tid == GetCurrentThreadId()) return true;
    }
    if (rec && in_our_modules(reinterpret_cast<uintptr_t>(rec->ExceptionAddress))) return true;
#if defined(_M_X64) || defined(__x86_64__)
    if (ctx) {
        if (in_our_modules(static_cast<uintptr_t>(ctx->Rip))) return true;
        const auto* tib = reinterpret_cast<const NT_TIB*>(NtCurrentTeb());
        if (tib) {
            const auto lo = reinterpret_cast<uintptr_t>(tib->StackLimit);
            const auto hi = reinterpret_cast<uintptr_t>(tib->StackBase);
            uintptr_t sp = static_cast<uintptr_t>(ctx->Rsp) & ~uintptr_t(7);
            if (sp >= lo && sp < hi) {
                for (int i = 0; i < 32 && sp + 8 <= hi; ++i, sp += 8) {
                    if (in_our_modules(*reinterpret_cast<const uintptr_t*>(sp))) return true;
                }
            }
        }
    }
#endif
    return false;
}

bool fatal(DWORD code) {
    switch (code) {
        case EXCEPTION_ACCESS_VIOLATION: case EXCEPTION_ILLEGAL_INSTRUCTION: case EXCEPTION_STACK_OVERFLOW:
        case EXCEPTION_INT_DIVIDE_BY_ZERO: case EXCEPTION_PRIV_INSTRUCTION: case EXCEPTION_IN_PAGE_ERROR:
        case 0xC0000374:   // heap corruption
            return true;
        default:
            return false;
    }
}

// "module+0xoffset", or the bare address when it is in no module.
std::string where(DWORD64 at) {
    HMODULE m = nullptr;
    char path[MAX_PATH * 4] = {};
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCSTR>(at), &m) || !m || !nr::u8::module_file(m, path, sizeof path)) {
        char b[32];
        std::snprintf(b, sizeof b, "0x%llx", static_cast<unsigned long long>(at));
        return b;
    }
    const char* name = std::strrchr(path, '\\');
    char b[MAX_PATH * 4 + 32];
    std::snprintf(b, sizeof b, "%s+0x%llx", name ? name + 1 : path,
                  static_cast<unsigned long long>(at - reinterpret_cast<DWORD64>(m)));
    return b;
}

void write_dump(EXCEPTION_POINTERS* ep) {
    int expected = 0;
    if (!dump_state.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) return;
    HMODULE mod = dbghelp ? dbghelp : GetModuleHandleW(L"dbghelp.dll");
    if (!mod) {
        dump_state.store(0, std::memory_order_release);
        return;
    }
    using Fn = BOOL(WINAPI*)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE, PMINIDUMP_EXCEPTION_INFORMATION,
                             PMINIDUMP_USER_STREAM_INFORMATION, PMINIDUMP_CALLBACK_INFORMATION);
    auto fn = reinterpret_cast<Fn>(GetProcAddress(mod, "MiniDumpWriteDump"));
    if (!fn) {
        dump_state.store(0, std::memory_order_release);
        return;
    }
    // (the wide path on the stack: no heap use here, the heap may be what broke)
    wchar_t path[MAX_PATH * 2] = {};
    if (moved_dump[0]) {
        std::wcscpy(path, moved_dump);
    } else {
        const DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH * 2);
        if (!n || n >= MAX_PATH * 2 - 24) {
            dump_state.store(0, std::memory_order_release);
            return;
        }
        if (wchar_t* s = std::wcsrchr(path, L'\\')) std::wcscpy(s + 1, L"dlssnr-amd-crash.dmp");
    }
    HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        dump_state.store(0, std::memory_order_release);
        return;
    }
    MINIDUMP_EXCEPTION_INFORMATION info{GetCurrentThreadId(), ep, FALSE};
    const BOOL ok = fn(GetCurrentProcess(), GetCurrentProcessId(), f,
                       MINIDUMP_TYPE(MiniDumpWithIndirectlyReferencedMemory | MiniDumpWithThreadInfo |
                                     MiniDumpWithUnloadedModules),
                       &info, nullptr, nullptr);
    const DWORD dump_err = ok ? 0 : GetLastError();
    CloseHandle(f);
    if (!ok) {
        DeleteFileW(path);
        dump_state.store(0, std::memory_order_release);
    } else {
        dump_state.store(2, std::memory_order_release);
    }
    // the path in UTF-8 for the log (%ls would go through the C runtime's locale: a CJK user or folder name garbled or
    // cut); into a buffer of the module's own, not the stack (written once: `dumped` / dump_state)
    static char shown[MAX_PATH * 6];
    if (!WideCharToMultiByte(CP_UTF8, 0, path, -1, shown, int(sizeof shown), nullptr, nullptr)) std::strcpy(shown, "?");
    if (ok) log("[nr]   minidump %s: written", shown);
    else log("[nr]   minidump %s: FAILED (err=%lu)", shown, static_cast<unsigned long>(dump_err));
}

void report_exception(const char* label, EXCEPTION_POINTERS* ep, std::atomic<int>& quota) {
    const DWORD me = GetCurrentThreadId();
    DWORD expected = 0;
    if (!g_reporting_tid.compare_exchange_strong(expected, me, std::memory_order_acq_rel)) return;
    struct ReportTidGuard {
        ~ReportTidGuard() { g_reporting_tid.store(0, std::memory_order_release); }
    } tid_guard;
    const EXCEPTION_RECORD* rec = ep ? ep->ExceptionRecord : nullptr;
    if (!rec) return;
    if (quota.fetch_add(1) >= 3) return;
    const DWORD64 at = reinterpret_cast<DWORD64>(rec->ExceptionAddress);
    char dl_detail[320] = {};
    if (rec->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && rec->NumberParameters >= 2)
        log("[nr] %s 0x%08lX (%s 0x%llx) at %s, thread %lu", label, rec->ExceptionCode,
            rec->ExceptionInformation[0] == 1 ? "write" : rec->ExceptionInformation[0] == 8 ? "execute" : "read",
            static_cast<unsigned long long>(rec->ExceptionInformation[1]), where(at).c_str(), GetCurrentThreadId());
    else if (format_delay_load(rec, dl_detail, sizeof dl_detail))
        log("[nr] %s 0x%08lX (%s) at %s, thread %lu", label, rec->ExceptionCode, dl_detail, where(at).c_str(),
            GetCurrentThreadId());
    else
        log("[nr] %s 0x%08lX at %s, thread %lu", label, rec->ExceptionCode, where(at).c_str(), GetCurrentThreadId());
    if (const char* st = diag_stage(); st && st[0])
        log("[nr]   init stage: %s", st);
#if defined(_M_X64) || defined(__x86_64__)
    if (ep->ContextRecord) {
        CONTEXT c = *ep->ContextRecord;
        if (!c.Rip) {
            log("[nr]   regs: rsp=0x%llx rbp=0x%llx rax=0x%llx rcx=0x%llx rdx=0x%llx r8=0x%llx r9=0x%llx",
                static_cast<unsigned long long>(c.Rsp), static_cast<unsigned long long>(c.Rbp),
                static_cast<unsigned long long>(c.Rax), static_cast<unsigned long long>(c.Rcx),
                static_cast<unsigned long long>(c.Rdx), static_cast<unsigned long long>(c.R8),
                static_cast<unsigned long long>(c.R9));
            DWORD64 ret = 0;
            SIZE_T got = 0;
            if (ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(c.Rsp), &ret, sizeof ret, &got) &&
                got == sizeof ret && ret) {
                c.Rip = ret;
                c.Rsp += 8;
                log("[nr]   from %s (top of stack)", where(c.Rip).c_str());
            }
        }
        for (int i = 0; i < 20 && c.Rip; ++i) {
            DWORD64 base = 0;
            if (PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(c.Rip, &base, nullptr)) {
                PVOID data = nullptr;
                DWORD64 frame = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Rip, fe, &c, &data, &frame, nullptr);
            } else {
                DWORD64 ret = 0;
                SIZE_T got = 0;
                if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(c.Rsp), &ret, sizeof ret, &got) ||
                    got != sizeof ret)
                    break;
                c.Rip = ret;
                c.Rsp += 8;
            }
            if (!c.Rip) break;
            log("[nr]   from %s", where(c.Rip).c_str());
        }
    }
#endif
    write_dump(ep);
}

LONG CALLBACK on_exception(EXCEPTION_POINTERS* ep) {
    LastErrorGuard guard;
    const EXCEPTION_RECORD* rec = ep ? ep->ExceptionRecord : nullptr;
    if (!rec) return EXCEPTION_CONTINUE_SEARCH;
    if (rec->ExceptionCode == kDelayLoadModNotFound || rec->ExceptionCode == kDelayLoadProcNotFound) {
        if (delayload_reports.fetch_add(1, std::memory_order_relaxed) < 4) {
            char detail[320] = {};
            const DWORD64 at = reinterpret_cast<DWORD64>(rec->ExceptionAddress);
            if (format_delay_load(rec, detail, sizeof detail))
                log("[nr] delay-load exception 0x%08lX (%s) at %s, thread %lu", rec->ExceptionCode, detail,
                    where(at).c_str(), GetCurrentThreadId());
            else
                log("[nr] delay-load exception 0x%08lX at %s, thread %lu", rec->ExceptionCode,
                    where(at).c_str(), GetCurrentThreadId());
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const bool is_fatal = fatal(rec->ExceptionCode);
    if (!is_our_context(rec, ep->ContextRecord, is_fatal)) return EXCEPTION_CONTINUE_SEARCH;
    if (!is_fatal) {
        // After the first evaluate (trace_arm): the first exceptions of any kind but the usual notices (thread names,
        // debug output, breakpoints), first-chance - a C++ exception nobody catches ends the game in abort's fast fail,
        // which no handler sees (PBZ: a game that ended with nothing logged)
        const DWORD code = rec->ExceptionCode;
        if (code != 0x406D1388 && code != 0x40010006 && code != 0x4001000A && code != 0x80000003) {
            if (const int n = trace_exception())
                log("[nr] trace e%d: exception 0x%08lX (first chance) at %s, thread %lu", n, code,
                    where(reinterpret_cast<DWORD64>(rec->ExceptionAddress)).c_str(), GetCurrentThreadId());
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }
    report_exception("exception", ep, veh_reports);
    return EXCEPTION_CONTINUE_SEARCH;
}

LONG WINAPI on_unhandled_exception(EXCEPTION_POINTERS* ep) {
    {
        LastErrorGuard guard;
        report_exception("unhandled exception", ep, uef_reports);
    }
    return prev_uef ? prev_uef(ep) : EXCEPTION_CONTINUE_SEARCH;
}

}  // namespace

void set_diag_thread(unsigned long tid) {
    g_diag_tid.store(static_cast<DWORD>(tid), std::memory_order_release);
}

void set_diag_stage(const char* stage) {
    g_diag_stage.store(stage, std::memory_order_release);
}

const char* diag_stage() {
    return g_diag_stage.load(std::memory_order_acquire);
}

std::string where_address(const void* at) { return where(reinterpret_cast<DWORD64>(at)); }

void install_crash_watch(void* host_addr) {
    if (handler) return;
    HMODULE self_mod = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&install_crash_watch), &self_mod))
        module_bounds(self_mod, g_self_begin, g_self_end);
    HMODULE host_mod = nullptr;
    const void* probe = host_addr ? host_addr : __builtin_return_address(0);
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(probe), &host_mod) &&
        host_mod && host_mod != self_mod)
        module_bounds(host_mod, g_host_begin, g_host_end);
    // Do not call LoadLibraryW under loader lock in InitializeASI; inspect already-loaded dbghelp only.
    dbghelp = GetModuleHandleW(L"dbghelp.dll");
    {   // the game's folder cannot be written: the dump goes beside NR's other files in Documents (the folder they are
        // decided for: the module's, else the exe's)
        std::string exe = nr::pe::module_folder();
        if (exe.empty()) {
            exe = nr::u8::module_file(nullptr);
            if (const size_t cut = exe.find_last_of("\\/"); cut != std::string::npos) exe.resize(cut);
        }
        bool moved = false;
        const std::string folder = nr::u8::writable_folder(exe, &moved);
        const std::wstring w = nr::u8::wide(folder + "\\dlssnr-amd-crash.dmp");
        if (moved && w.size() < MAX_PATH * 2) std::wcscpy(moved_dump, w.c_str());
    }
    // First in line: a game's or another hook's own handler may end the process before a later one is asked (PBZ:
    // games ended with nothing logged). Filtered to our own modules and stack so benign host SEH is untouched.
    handler = AddVectoredExceptionHandler(1, &on_exception);
    prev_uef = SetUnhandledExceptionFilter(&on_unhandled_exception);
}

void remove_crash_watch() {
    if (handler) RemoveVectoredExceptionHandler(handler);
    handler = nullptr;
    auto cur = SetUnhandledExceptionFilter(prev_uef);
    if (cur != &on_unhandled_exception) SetUnhandledExceptionFilter(cur);
    prev_uef = nullptr;
    g_self_begin = g_self_end = 0;
    g_host_begin = g_host_end = 0;
}

}  // namespace nr::pe

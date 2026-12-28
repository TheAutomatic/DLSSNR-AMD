// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once
// Cold-path stack headroom guard for tight caller stacks (e.g. engine 192 KiB fibers).
// On Windows, if remaining stack headroom is below `min_bytes`, runs `fn` synchronously
// on a dedicated worker thread with a 2 MiB stack reservation. Fast path checks stack
// limits in-place with zero allocation.
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <type_traits>
#include <utility>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace nr::stack_guard {

inline constexpr size_t kDefaultHeadroom = 256u * 1024u;
inline constexpr size_t kWorkerStackBytes = 2u * 1024u * 1024u;

inline bool has_headroom(size_t min_bytes = kDefaultHeadroom) noexcept {
#ifdef _WIN32
    using Fn = VOID(WINAPI*)(PULONG_PTR, PULONG_PTR);
    static const Fn fn = []() -> Fn {
        HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
        return k32 ? reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(k32, "GetCurrentThreadStackLimits")))
                   : nullptr;
    }();
    if (!fn) return true;
    ULONG_PTR low = 0, high = 0;
    fn(&low, &high);
    const uintptr_t sp = reinterpret_cast<uintptr_t>(&low);
    return sp > low && (sp - low) >= min_bytes;
#else
    (void)min_bytes;
    return true;
#endif
}

template <class Fn>
auto run(Fn&& fn, size_t min_bytes = kDefaultHeadroom) -> decltype(fn()) {
#ifndef _WIN32
    (void)min_bytes;
    return fn();
#else
    if (has_headroom(min_bytes)) return fn();
    using Ret = decltype(fn());
    if constexpr (std::is_void_v<Ret>) {
        struct Job {
            Fn* fn;
            std::exception_ptr err;
            static DWORD WINAPI proc(LPVOID p) {
                auto* j = static_cast<Job*>(p);
                try {
                    (*j->fn)();
                } catch (...) {
                    j->err = std::current_exception();
                }
                return 0;
            }
        };
        Job job{&fn, nullptr};
        HANDLE t = CreateThread(nullptr, kWorkerStackBytes, &Job::proc, &job,
                                STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
        if (!t) {
            fn();
            return;
        }
        WaitForSingleObject(t, INFINITE);
        CloseHandle(t);
        if (job.err) std::rethrow_exception(job.err);
    } else {
        struct Job {
            Fn* fn;
            std::optional<Ret> ret;
            std::exception_ptr err;
            static DWORD WINAPI proc(LPVOID p) {
                auto* j = static_cast<Job*>(p);
                try {
                    j->ret.emplace((*j->fn)());
                } catch (...) {
                    j->err = std::current_exception();
                }
                return 0;
            }
        };
        Job job{&fn, std::nullopt, nullptr};
        HANDLE t = CreateThread(nullptr, kWorkerStackBytes, &Job::proc, &job,
                                STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
        if (!t) return fn();
        WaitForSingleObject(t, INFINITE);
        CloseHandle(t);
        if (job.err) std::rethrow_exception(job.err);
        return std::move(*job.ret);
    }
#endif
}

}  // namespace nr::stack_guard

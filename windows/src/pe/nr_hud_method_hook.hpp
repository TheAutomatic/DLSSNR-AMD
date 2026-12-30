#pragma once
#include <MinHook.h>
#include <array>
#include <atomic>
#include <mutex>
#include <utility>

namespace nr::hudcap {
// One immutable original per implementation address, with up to kMaxStages chained detours per slot.
// No map lookup, allocation or lock on the intercepted call's hot path.
template<class F> struct MethodHook;
template<class R, class... A> struct MethodHook<R(STDMETHODCALLTYPE*)(A...)> {
    using Fn = R(STDMETHODCALLTYPE*)(A...);
    using Handler = R(STDMETHODCALLTYPE*)(Fn, A...);
    static constexpr size_t kMaxSlots = 16;
    static constexpr size_t kMaxStages = 4;

    struct Stage {
        std::atomic<Handler> handler{nullptr};
        std::atomic<Fn> raw{nullptr};
    };
    struct Slot {
        void* target = nullptr;
        std::atomic<Fn> original{nullptr};
        std::atomic<size_t> depth{0};
        std::array<Stage, kMaxStages> stages{};
    };

    inline static std::array<Slot, kMaxSlots> slots{};
    inline static std::mutex mutex;

    template<size_t I, size_t D> static Fn next_fn_of() {
        if constexpr (D == 0) return slots[I].original.load(std::memory_order_acquire);
        else return &stage_thunk<I, D - 1>;
    }

    template<size_t I, size_t D> static R STDMETHODCALLTYPE stage_thunk(A... args) {
        const auto& st = slots[I].stages[D];
        if (const Handler h = st.handler.load(std::memory_order_acquire))
            return h(next_fn_of<I, D>(), std::forward<A>(args)...);
        if (const Fn raw = st.raw.load(std::memory_order_acquire))
            return raw(std::forward<A>(args)...);
        return next_fn_of<I, D>()(std::forward<A>(args)...);
    }

    template<size_t I> static R STDMETHODCALLTYPE call(A... args) {
        switch (slots[I].depth.load(std::memory_order_acquire)) {
        case 4: return stage_thunk<I, 3>(std::forward<A>(args)...);
        case 3: return stage_thunk<I, 2>(std::forward<A>(args)...);
        case 2: return stage_thunk<I, 1>(std::forward<A>(args)...);
        case 1: return stage_thunk<I, 0>(std::forward<A>(args)...);
        default: return slots[I].original.load(std::memory_order_acquire)(std::forward<A>(args)...);
        }
    }

    template<size_t... I> static constexpr auto entry_detours(std::index_sequence<I...>) {
        return std::array<Fn, sizeof...(I)>{&call<I>...};
    }
    template<size_t I> static constexpr std::array<Fn, kMaxStages> stage_fns() {
        return {&stage_thunk<I, 0>, &stage_thunk<I, 1>, &stage_thunk<I, 2>, &stage_thunk<I, 3>};
    }
    template<size_t... I> static constexpr auto all_stage_fns(std::index_sequence<I...>) {
        return std::array<std::array<Fn, kMaxStages>, sizeof...(I)>{stage_fns<I>()...};
    }

    static MH_STATUS ensure_init() {
        const MH_STATUS st = MH_Initialize();
        return (st == MH_OK || st == MH_ERROR_ALREADY_INITIALIZED) ? MH_OK : st;
    }

    static MH_STATUS install(void* object, int index, Handler handler) {
        if (!object) return MH_ERROR_NOT_CREATED;
        void* target = (*reinterpret_cast<void***>(object))[index];
        return install_at(target, handler, nullptr, nullptr);
    }

    static MH_STATUS install_raw(void* target, Fn detour, Fn* out_next) {
        return install_at(target, nullptr, detour, out_next);
    }

    static MH_STATUS install_raw_method(void* object, int index, Fn detour, Fn* out_next) {
        if (!object) return MH_ERROR_NOT_CREATED;
        void* target = (*reinterpret_cast<void***>(object))[index];
        return install_at(target, nullptr, detour, out_next);
    }

    static MH_STATUS remove_raw(void* target, Fn detour, Fn* /*out_next*/) {
        if (!target || !detour) return MH_OK;
        std::lock_guard<std::mutex> lock(mutex);
        for (Slot& s : slots) {
            if (s.target != target) continue;
            const size_t d = s.depth.load(std::memory_order_relaxed);
            for (size_t k = 0; k < d; ++k) {
                if (s.stages[k].raw.load(std::memory_order_relaxed) != detour) continue;
                // Tombstone stage k without shifting higher stages: any upper stage's saved
                // *out_next pointing to stage_thunk<I, k> falls straight through to next_fn_of
                // instead of recursing or calling nullptr.
                s.stages[k].raw.store(nullptr, std::memory_order_release);
                size_t new_d = d;
                while (new_d > 0 &&
                       s.stages[new_d - 1].handler.load(std::memory_order_relaxed) == nullptr &&
                       s.stages[new_d - 1].raw.load(std::memory_order_relaxed) == nullptr) {
                    --new_d;
                }
                if (new_d != d) s.depth.store(new_d, std::memory_order_release);
                if (new_d == 0) {
                    // Disable after depth=0 and tombstone are visible so in-flight callers pass
                    // directly to s.original; keep s.target, s.original, trampoline, and *out_next.
                    MH_DisableHook(target);
                }
                return MH_OK;
            }
        }
        return MH_OK;
    }

    struct QueuedRaw {
        void* target = nullptr;
        size_t slot_index = kMaxSlots;
        Fn detour = nullptr;
        Fn* out_next = nullptr;
        bool queued_mh = false;
        bool needs_commit = false;
    };

    static MH_STATUS queue_raw(void* target, Fn detour, Fn* out_next, QueuedRaw* out) {
        if (out) *out = QueuedRaw{};
        if (!target || !detour || !out) return MH_ERROR_NOT_CREATED;
        const MH_STATUS init = ensure_init();
        if (init != MH_OK) return init;

        std::lock_guard<std::mutex> lock(mutex);
        constexpr auto entries = entry_detours(std::make_index_sequence<kMaxSlots>{});
        constexpr auto stages_tbl = all_stage_fns(std::make_index_sequence<kMaxSlots>{});

        for (size_t i = 0; i < slots.size(); ++i) {
            Slot& s = slots[i];
            if (s.target != target) continue;
            const size_t d = s.depth.load(std::memory_order_relaxed);
            const Fn orig = s.original.load(std::memory_order_acquire);
            for (size_t k = 0; k < d; ++k) {
                if (s.stages[k].raw.load(std::memory_order_relaxed) == detour) {
                    if (out_next && !load_next(out_next))
                        store_next(out_next, (k == 0) ? orig : stages_tbl[i][k - 1]);
                    return MH_OK;
                }
            }
            if (d == 0) {
                const MH_STATUS st = MH_QueueEnableHook(target);
                if (st != MH_OK) return st;
                *out = QueuedRaw{target, i, detour, out_next, true, true};
                return MH_OK;
            }
            bool has_room = d < kMaxStages;
            if (!has_room) {
                for (size_t k = 0; k < kMaxStages; ++k) {
                    if (s.stages[k].handler.load(std::memory_order_relaxed) == nullptr &&
                        s.stages[k].raw.load(std::memory_order_relaxed) == nullptr) {
                        has_room = true;
                        break;
                    }
                }
            }
            if (!has_room) return MH_ERROR_MEMORY_ALLOC;
            *out = QueuedRaw{target, i, detour, out_next, false, true};
            return MH_OK;
        }

        for (size_t i = 0; i < slots.size(); ++i) {
            Slot& s = slots[i];
            if (s.target) continue;
            void* orig_tmp = nullptr;
            MH_STATUS status = MH_CreateHook(target, reinterpret_cast<void*>(entries[i]), &orig_tmp);
            if (status != MH_OK || !orig_tmp) {
                if (status == MH_OK) {
                    MH_RemoveHook(target);
                    status = MH_ERROR_NOT_CREATED;
                }
                return status;
            }
            const Fn orig = reinterpret_cast<Fn>(orig_tmp);
            s.original.store(orig, std::memory_order_release);
            s.depth.store(0, std::memory_order_release);
            s.target = target;
            status = MH_QueueEnableHook(target);
            if (status != MH_OK) return status;
            *out = QueuedRaw{target, i, detour, out_next, true, true};
            return MH_OK;
        }
        return MH_ERROR_MEMORY_ALLOC;
    }

    static MH_STATUS commit_raw(const QueuedRaw& q) {
        if (!q.needs_commit || !q.target || !q.detour || q.slot_index >= slots.size()) return MH_OK;
        std::lock_guard<std::mutex> lock(mutex);
        constexpr auto stages_tbl = all_stage_fns(std::make_index_sequence<kMaxSlots>{});
        Slot& s = slots[q.slot_index];
        if (s.target != q.target) return MH_ERROR_NOT_CREATED;
        const size_t d = s.depth.load(std::memory_order_relaxed);
        const Fn orig = s.original.load(std::memory_order_acquire);
        for (size_t k = 0; k < d; ++k) {
            if (s.stages[k].raw.load(std::memory_order_relaxed) == q.detour) {
                if (q.out_next && !load_next(q.out_next))
                    store_next(q.out_next, (k == 0) ? orig : stages_tbl[q.slot_index][k - 1]);
                return MH_OK;
            }
        }
        size_t idx = d;
        if (idx >= kMaxStages) {
            idx = kMaxStages;
            for (size_t k = 0; k < kMaxStages; ++k) {
                if (s.stages[k].handler.load(std::memory_order_relaxed) == nullptr &&
                    s.stages[k].raw.load(std::memory_order_relaxed) == nullptr) {
                    idx = k;
                    break;
                }
            }
            if (idx >= kMaxStages) return MH_ERROR_MEMORY_ALLOC;
        }
        const Fn next_fn = (idx == 0) ? orig : stages_tbl[q.slot_index][idx - 1];
        if (q.out_next) store_next(q.out_next, next_fn);
        publish_stage(s.stages[idx], nullptr, q.detour);
        if (idx == d) s.depth.store(d + 1, std::memory_order_release);
        return MH_OK;
    }

    static void cancel_raw(const QueuedRaw& q) {
        if (!q.queued_mh || !q.target || q.slot_index >= slots.size()) return;
        std::lock_guard<std::mutex> lock(mutex);
        Slot& s = slots[q.slot_index];
        if (s.target == q.target && s.depth.load(std::memory_order_relaxed) == 0)
            MH_QueueDisableHook(q.target);
    }

private:
    static void store_next(Fn* out_next, Fn value) {
#if defined(__GNUC__) || defined(__clang__)
        __atomic_store_n(out_next, value, __ATOMIC_RELEASE);
#else
        *out_next = value;
        std::atomic_thread_fence(std::memory_order_release);
#endif
    }

    static Fn load_next(const Fn* out_next) {
#if defined(__GNUC__) || defined(__clang__)
        return __atomic_load_n(out_next, __ATOMIC_ACQUIRE);
#else
        return *out_next;
#endif
    }

    static void publish_stage(Stage& st, Handler handler, Fn detour) {
        if (handler) {
            st.raw.store(nullptr, std::memory_order_relaxed);
            st.handler.store(handler, std::memory_order_release);
        } else {
            st.handler.store(nullptr, std::memory_order_relaxed);
            st.raw.store(detour, std::memory_order_release);
        }
    }

    static MH_STATUS install_at(void* target, Handler handler, Fn detour, Fn* out_next) {
        if (!target || (!handler && !detour)) return MH_ERROR_NOT_CREATED;
        const MH_STATUS init = ensure_init();
        if (init != MH_OK) return init;

        std::lock_guard<std::mutex> lock(mutex);
        constexpr auto entries = entry_detours(std::make_index_sequence<kMaxSlots>{});
        constexpr auto stages_tbl = all_stage_fns(std::make_index_sequence<kMaxSlots>{});

        for (size_t i = 0; i < slots.size(); ++i) {
            Slot& s = slots[i];
            if (s.target != target) continue;
            const size_t d = s.depth.load(std::memory_order_relaxed);
            const Fn orig = s.original.load(std::memory_order_acquire);
            for (size_t k = 0; k < d; ++k) {
                if (handler && s.stages[k].handler.load(std::memory_order_relaxed) == handler) return MH_OK;
                if (detour && s.stages[k].raw.load(std::memory_order_relaxed) == detour) {
                    if (out_next && !load_next(out_next))
                        store_next(out_next, (k == 0) ? orig : stages_tbl[i][k - 1]);
                    return MH_OK;
                }
            }
            if (d == 0) {
                // Enable while depth == 0 so any thread entering call<I> passes straight through
                // to s.original; only publish *out_next and stage 0 once MH_EnableHook succeeds.
                const MH_STATUS st = MH_EnableHook(target);
                if (st != MH_OK && st != MH_ERROR_ENABLED) return st;
                if (out_next) store_next(out_next, orig);
                publish_stage(s.stages[0], handler, detour);
                s.depth.store(1, std::memory_order_release);
                return MH_OK;
            }
            size_t idx = d;
            if (idx >= kMaxStages) {
                idx = kMaxStages;
                for (size_t k = 0; k < kMaxStages; ++k) {
                    if (s.stages[k].handler.load(std::memory_order_relaxed) == nullptr &&
                        s.stages[k].raw.load(std::memory_order_relaxed) == nullptr) {
                        idx = k;
                        break;
                    }
                }
                if (idx >= kMaxStages) return MH_ERROR_MEMORY_ALLOC;
            }
            const Fn next_fn = (idx == 0) ? orig : stages_tbl[i][idx - 1];
            if (out_next) store_next(out_next, next_fn);
            publish_stage(s.stages[idx], handler, detour);
            if (idx == d) s.depth.store(d + 1, std::memory_order_release);
            return MH_OK;
        }

        for (size_t i = 0; i < slots.size(); ++i) {
            Slot& s = slots[i];
            if (s.target) continue;
            void* orig_tmp = nullptr;
            MH_STATUS status = MH_CreateHook(target, reinterpret_cast<void*>(entries[i]), &orig_tmp);
            if (status != MH_OK || !orig_tmp) {
                if (status == MH_OK) {
                    MH_RemoveHook(target);
                    status = MH_ERROR_NOT_CREATED;
                }
                return status;
            }
            const Fn orig = reinterpret_cast<Fn>(orig_tmp);
            s.original.store(orig, std::memory_order_release);
            s.depth.store(0, std::memory_order_release);
            // Keep s.target, s.original, and the MinHook trampoline intact even if MH_EnableHook
            // fails (never MH_RemoveHook on enable failure: MinHook relocates suspended threads
            // into the trampoline before VirtualProtect). While depth == 0, any thread entering
            // call<I> passes straight through to s.original without touching stages[0] or *out_next.
            s.target = target;
            status = MH_EnableHook(target);
            if (status != MH_OK) return status;
            if (out_next) store_next(out_next, orig);
            publish_stage(s.stages[0], handler, detour);
            s.depth.store(1, std::memory_order_release);
            return MH_OK;
        }
        return MH_ERROR_MEMORY_ALLOC;
    }
};
}

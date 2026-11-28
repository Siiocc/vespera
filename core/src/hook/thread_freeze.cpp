#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <tlhelp32.h>

#include "thread_freeze.hpp"

#include <vector>

namespace vespera::hook::detail {
namespace {

constexpr int kMaxAttempts = 400; // ~0.4-1 s worst case before giving up

struct FrozenSet {
    std::vector<HANDLE> threads; // suspended threads (owned handles)

    FrozenSet() = default;
    FrozenSet(const FrozenSet&) = delete;
    FrozenSet& operator=(const FrozenSet&) = delete;
    ~FrozenSet() { thaw(); }

    void thaw() noexcept {
        for (HANDLE h : threads) {
            ::ResumeThread(h);
            ::CloseHandle(h);
        }
        threads.clear();
    }
};

// Collects handles of all other threads of this process (allocates; must run
// before anything is suspended).
bool open_other_threads(std::vector<HANDLE>& out) noexcept {
    out.clear();
    const DWORD pid = ::GetCurrentProcessId();
    const DWORD self = ::GetCurrentThreadId();
    HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return false;
    }
    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    bool ok = true;
    try {
        for (BOOL more = ::Thread32First(snap, &te); more != FALSE; more = ::Thread32Next(snap, &te)) {
            if (te.th32OwnerProcessID != pid || te.th32ThreadID == self) {
                continue;
            }
            HANDLE h = ::OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION,
                                    FALSE, te.th32ThreadID);
            if (h != nullptr) {
                out.push_back(h);
            }
        }
    } catch (...) {
        ok = false;
    }
    ::CloseHandle(snap);
    if (!ok) {
        for (HANDLE h : out) ::CloseHandle(h);
        out.clear();
    }
    return ok;
}

} // namespace

FreezeStatus run_with_threads_frozen(std::uintptr_t danger_begin, std::size_t danger_len, PatchFn patch,
                                     void* context, bool& patch_result) noexcept {
    patch_result = false;
    std::vector<HANDLE> candidates;
    for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
        if (!open_other_threads(candidates)) {
            return FreezeStatus::SnapshotFailed;
        }
        FrozenSet frozen;
        try {
            frozen.threads.reserve(candidates.size());
        } catch (...) {
            for (HANDLE h : candidates) ::CloseHandle(h);
            return FreezeStatus::SnapshotFailed;
        }

        // ---- from here until thaw(): no allocation, no locks ----
        bool safe = true;
        std::size_t i = 0;
        for (; i < candidates.size(); ++i) {
            HANDLE h = candidates[i];
            if (::SuspendThread(h) == static_cast<DWORD>(-1)) {
                ::CloseHandle(h); // thread exited meanwhile
                continue;
            }
            frozen.threads.push_back(h); // capacity reserved: cannot allocate
            // GetThreadContext also waits until the suspension has taken effect.
            alignas(16) CONTEXT ctx{};
            ctx.ContextFlags = CONTEXT_CONTROL;
            if (::GetThreadContext(h, &ctx) == FALSE) {
                safe = false; // cannot prove where it stopped: retry
                ++i;
                break;
            }
            const std::uintptr_t ip = static_cast<std::uintptr_t>(ctx.Rip);
            if (ip > danger_begin && ip < danger_begin + danger_len) {
                safe = false;
                ++i;
                break;
            }
        }
        if (safe) {
            patch_result = patch(context);
            frozen.thaw();
            return FreezeStatus::Ok;
        }
        for (; i < candidates.size(); ++i) {
            ::CloseHandle(candidates[i]); // never suspended
        }
        frozen.thaw();
        ::Sleep(attempt < 16 ? 0 : 1); // let the thread leave the prologue
    }
    return FreezeStatus::Busy;
}

} // namespace vespera::hook::detail

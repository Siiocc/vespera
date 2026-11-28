// vespera_injector.exe - inject / Clean-Unload / check vespera_runtime.dll.
//
//   vespera_injector --pid <pid> --dll <path> [--timeout-ms 5000]
//       OpenProcess -> VirtualAllocEx -> WriteProcessMemory (full UTF-16 path)
//       -> CreateRemoteThread(LoadLibraryW) -> wait, check the returned module
//       handle is non-zero and confirm the module with a TH32CS_SNAPMODULE
//       snapshot.
//   vespera_injector --pid <pid> --unload [--module vespera_runtime.dll] [--timeout-ms 5000]
//       signals Local\VesperaShutdown_<pid>, polls the module list until the
//       module is gone (prints the time it took) and checks the target is
//       still alive.
//   vespera_injector --pid <pid> --check-loaded --module <name>
//       exit code 0 when the module is loaded, 1 when it is not.
//
// Exit codes: 0 success, 1 module not loaded (check / unload precondition),
// 2 timeout, 3 target process died, 4 usage / Win32 error.
// A machine-readable "RESULT key=value ..." line is printed on success paths.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <tlhelp32.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <optional>
#include <string>
#include <vector>

namespace {

constexpr int kExitOk = 0;
constexpr int kExitNotLoaded = 1;
constexpr int kExitTimeout = 2;
constexpr int kExitTargetDied = 3;
constexpr int kExitError = 4;

struct Options {
    DWORD pid{0};
    std::wstring dll;
    std::wstring module{L"vespera_runtime.dll"};
    bool unload{false};
    bool check_loaded{false};
    DWORD timeout_ms{5000};
};

class Handle {
public:
    Handle() = default;
    explicit Handle(HANDLE h) noexcept : h_(h) {}
    ~Handle() { reset(); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    void reset(HANDLE h = nullptr) noexcept {
        if (h_ != nullptr && h_ != INVALID_HANDLE_VALUE) ::CloseHandle(h_);
        h_ = h;
    }
    [[nodiscard]] HANDLE get() const noexcept { return h_; }
    [[nodiscard]] explicit operator bool() const noexcept { return h_ != nullptr && h_ != INVALID_HANDLE_VALUE; }

private:
    HANDLE h_{nullptr};
};

double elapsed_ms(std::chrono::steady_clock::time_point since) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - since).count();
}

void usage() {
    std::fwprintf(stderr,
                  L"usage:\n"
                  L"  vespera_injector --pid <pid> --dll <path> [--timeout-ms 5000]\n"
                  L"  vespera_injector --pid <pid> --unload [--module vespera_runtime.dll] [--timeout-ms 5000]\n"
                  L"  vespera_injector --pid <pid> --check-loaded --module <name>\n");
}

std::optional<Options> parse(int argc, wchar_t** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        auto next = [&]() -> const wchar_t* { return i + 1 < argc ? argv[++i] : nullptr; };
        if (a == L"--pid") {
            const wchar_t* v = next();
            if (!v) return std::nullopt;
            o.pid = static_cast<DWORD>(std::wcstoul(v, nullptr, 10));
        } else if (a == L"--dll") {
            const wchar_t* v = next();
            if (!v) return std::nullopt;
            o.dll = v;
        } else if (a == L"--module") {
            const wchar_t* v = next();
            if (!v) return std::nullopt;
            o.module = v;
        } else if (a == L"--timeout-ms") {
            const wchar_t* v = next();
            if (!v) return std::nullopt;
            o.timeout_ms = static_cast<DWORD>(std::wcstoul(v, nullptr, 10));
        } else if (a == L"--unload") {
            o.unload = true;
        } else if (a == L"--check-loaded") {
            o.check_loaded = true;
        } else {
            std::fwprintf(stderr, L"unknown argument: %ls\n", a.c_str());
            return std::nullopt;
        }
    }
    const int modes = (o.dll.empty() ? 0 : 1) + (o.unload ? 1 : 0) + (o.check_loaded ? 1 : 0);
    if (o.pid == 0 || modes != 1) return std::nullopt;
    return o;
}

// Case-insensitive match on the file name (or the full path if `name` has one).
bool name_matches(const MODULEENTRY32W& me, const std::wstring& name) {
    const bool has_dir = name.find_first_of(L"\\/") != std::wstring::npos;
    return ::_wcsicmp(has_dir ? me.szExePath : me.szModule, name.c_str()) == 0;
}

// nullopt: snapshot failed (e.g. process gone). Retries ERROR_BAD_LENGTH.
std::optional<bool> module_loaded(DWORD pid, const std::wstring& name) {
    for (int attempt = 0; attempt < 50; ++attempt) {
        Handle snap(::CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, pid));
        if (!snap) {
            if (::GetLastError() == ERROR_BAD_LENGTH) {
                ::Sleep(1);
                continue;
            }
            return std::nullopt;
        }
        MODULEENTRY32W me{};
        me.dwSize = sizeof(me);
        for (BOOL ok = ::Module32FirstW(snap.get(), &me); ok; ok = ::Module32NextW(snap.get(), &me)) {
            if (name_matches(me, name)) return true;
        }
        return false;
    }
    return std::nullopt;
}

bool process_alive(HANDLE process) {
    DWORD code = 0;
    return ::WaitForSingleObject(process, 0) == WAIT_TIMEOUT && ::GetExitCodeProcess(process, &code) &&
           code == STILL_ACTIVE;
}

int inject(const Options& o) {
    wchar_t full[32768];
    const DWORD n = ::GetFullPathNameW(o.dll.c_str(), static_cast<DWORD>(std::size(full)), full, nullptr);
    if (n == 0 || n >= std::size(full)) {
        std::fwprintf(stderr, L"cannot resolve path %ls\n", o.dll.c_str());
        return kExitError;
    }
    if (::GetFileAttributesW(full) == INVALID_FILE_ATTRIBUTES) {
        std::fwprintf(stderr, L"dll not found: %ls\n", full);
        return kExitError;
    }
    const std::wstring path(full, n);
    const wchar_t* file_name = std::wcsrchr(full, L'\\');
    const std::wstring module_name = file_name ? file_name + 1 : path;

    if (module_loaded(o.pid, module_name).value_or(false)) {
        std::fwprintf(stderr, L"%ls is already loaded in pid %lu\n", module_name.c_str(), o.pid);
        return kExitError;
    }

    const auto t0 = std::chrono::steady_clock::now();
    Handle process(::OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION |
                                     PROCESS_VM_WRITE | PROCESS_VM_READ | SYNCHRONIZE,
                                 FALSE, o.pid));
    if (!process) {
        std::fwprintf(stderr, L"OpenProcess(%lu) failed: %lu\n", o.pid, ::GetLastError());
        return kExitError;
    }
    const SIZE_T bytes = (path.size() + 1) * sizeof(wchar_t);
    void* remote = ::VirtualAllocEx(process.get(), nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (remote == nullptr) {
        std::fwprintf(stderr, L"VirtualAllocEx failed: %lu\n", ::GetLastError());
        return kExitError;
    }
    auto free_remote = [&] { ::VirtualFreeEx(process.get(), remote, 0, MEM_RELEASE); };
    SIZE_T written = 0;
    if (!::WriteProcessMemory(process.get(), remote, path.c_str(), bytes, &written) || written != bytes) {
        std::fwprintf(stderr, L"WriteProcessMemory failed: %lu\n", ::GetLastError());
        free_remote();
        return kExitError;
    }
    // kernel32 is mapped at the same address in every process of a session.
    const auto load_library = reinterpret_cast<LPTHREAD_START_ROUTINE>(
        reinterpret_cast<void*>(::GetProcAddress(::GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW")));
    Handle thread(::CreateRemoteThread(process.get(), nullptr, 0, load_library, remote, 0, nullptr));
    if (!thread) {
        std::fwprintf(stderr, L"CreateRemoteThread failed: %lu\n", ::GetLastError());
        free_remote();
        return kExitError;
    }
    if (::WaitForSingleObject(thread.get(), o.timeout_ms) != WAIT_OBJECT_0) {
        // The thread still reads the path buffer: do not free it.
        std::fwprintf(stderr, L"LoadLibraryW did not return within %lu ms\n", o.timeout_ms);
        return kExitTimeout;
    }
    DWORD module_low = 0; // low 32 bits of the remote HMODULE
    ::GetExitCodeThread(thread.get(), &module_low);
    free_remote();
    if (module_low == 0) {
        std::fwprintf(stderr, L"LoadLibraryW returned NULL in the target (missing dependency or DllMain failure)\n");
        return kExitError;
    }
    const auto loaded = module_loaded(o.pid, module_name);
    if (!loaded.has_value() || !*loaded) {
        std::fwprintf(stderr, L"module %ls not found in the target's module list after injection\n",
                      module_name.c_str());
        return process_alive(process.get()) ? kExitError : kExitTargetDied;
    }
    const double ms = elapsed_ms(t0);
    std::wprintf(L"injected %ls into pid %lu (module low32=0x%08lX) in %.2f ms\n", path.c_str(), o.pid, module_low, ms);
    std::wprintf(L"RESULT inject_ok=1 inject_ms=%.3f\n", ms);
    return kExitOk;
}

int unload(const Options& o) {
    Handle process(::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, o.pid));
    if (!process) {
        std::fwprintf(stderr, L"OpenProcess(%lu) failed: %lu\n", o.pid, ::GetLastError());
        return kExitError;
    }
    const auto before = module_loaded(o.pid, o.module);
    if (!before.has_value()) {
        std::fwprintf(stderr, L"cannot enumerate modules of pid %lu\n", o.pid);
        return process_alive(process.get()) ? kExitError : kExitTargetDied;
    }
    if (!*before) {
        std::fwprintf(stderr, L"%ls is not loaded in pid %lu\n", o.module.c_str(), o.pid);
        return kExitNotLoaded;
    }
    const std::wstring event_name = L"Local\\VesperaShutdown_" + std::to_wstring(o.pid);
    Handle ev(::CreateEventW(nullptr, TRUE, FALSE, event_name.c_str())); // create-or-open
    if (!ev) {
        std::fwprintf(stderr, L"CreateEventW(%ls) failed: %lu\n", event_name.c_str(), ::GetLastError());
        return kExitError;
    }
    const auto t0 = std::chrono::steady_clock::now();
    ::SetEvent(ev.get());
    for (;;) {
        const auto loaded = module_loaded(o.pid, o.module);
        if (!process_alive(process.get())) {
            std::fwprintf(stderr, L"target pid %lu exited during unload\n", o.pid);
            std::wprintf(L"RESULT unload_ok=0 module_unloaded=0 target_alive=0 unload_ms=%.3f\n", elapsed_ms(t0));
            return kExitTargetDied;
        }
        if (loaded.has_value() && !*loaded) break;
        if (elapsed_ms(t0) > o.timeout_ms) {
            std::fwprintf(stderr, L"%ls still loaded after %lu ms\n", o.module.c_str(), o.timeout_ms);
            std::wprintf(L"RESULT unload_ok=0 module_unloaded=0 target_alive=1 unload_ms=%.3f\n", elapsed_ms(t0));
            return kExitTimeout;
        }
        ::Sleep(2);
    }
    const double ms = elapsed_ms(t0);
    ::Sleep(100); // the target must survive past the unmap
    const bool alive = process_alive(process.get());
    std::wprintf(L"unloaded %ls from pid %lu in %.2f ms; target %ls\n", o.module.c_str(), o.pid, ms,
                 alive ? L"alive" : L"DIED");
    std::wprintf(L"RESULT unload_ok=%d module_unloaded=1 target_alive=%d unload_ms=%.3f\n", alive ? 1 : 0,
                 alive ? 1 : 0, ms);
    return alive ? kExitOk : kExitTargetDied;
}

int check_loaded(const Options& o) {
    const auto loaded = module_loaded(o.pid, o.module);
    if (!loaded.has_value()) {
        std::fwprintf(stderr, L"cannot enumerate modules of pid %lu\n", o.pid);
        return kExitError;
    }
    std::wprintf(L"%ls %ls loaded in pid %lu\n", o.module.c_str(), *loaded ? L"is" : L"is NOT", o.pid);
    return *loaded ? kExitOk : kExitNotLoaded;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    const auto opts = parse(argc, argv);
    if (!opts) {
        usage();
        return kExitError;
    }
    if (opts->check_loaded) return check_loaded(*opts);
    if (opts->unload) return unload(*opts);
    return inject(*opts);
}

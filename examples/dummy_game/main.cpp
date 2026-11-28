// dummy_game.exe - 60 Hz co-op test target for Vespera (M4).
//
// Memory layout (what an adapter has to find without hard-coded addresses):
//
//   static GameAnchor g_anchor          16-byte signature + World*      (.data)
//     World          (heap)  +0x18 -> SceneContainer*
//     SceneContainer (heap)  +0x10 -> EntitySlots*        (re-allocated on every scene load)
//     EntitySlots    (heap)  +0x08    PlayerState local_player
//                            +0x1C    PlayerState remote_player
//   PlayerState { float x, y, z; uint32_t scene_id; uint32_t seq; }   (20 bytes)
//
// Adapters scan for the signature, take anchor + 0x10 as the chain base and
// resolve [[[base] + 0x18] + 0x10] + 0x08 / + 0x1C (3 heap levels).
//
// dummy_game_tick() (exported, noinline) runs one logic frame; the main loop
// calls it at 60 Hz and measures its cost. A scene change - from input, or
// written into local_player.scene_id from outside (the co-op adapter) - is a
// "scene load": SceneContainer and EntitySlots are re-allocated, so stale
// pointers become invalid exactly like in a real game.
//
// Modes
//   interactive (default): W/A/S/D move, N next scene, Q quit.
//   --headless --role host|client [--script-input] [--duration-sec N]
//              [--log <file>] [--metrics-csv <file>]
//              [--metrics-start-sec S] [--metrics-stop-sec E]
//     --script-input  host: waits for the remote player (or a deadline),
//                     moves 1.5 s, switches scene 1 -> 2, moves 1.5 s, logs
//                     "script_done"; client: drifts continuously.
//     Stops after --duration-sec, on Q (interactive) or when the named event
//     Local\DummyGameStop_<pid> is signalled.
//   Log lines: heartbeat (every 250 ms), local_move, remote_seen (remote seq
//   change, sampled every ~1 ms between frames), scene_change, script_*.
//   Timestamps (t_us) are QueryPerformanceCounter microseconds, comparable
//   across processes on the same machine.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <conio.h>
#include <mmsystem.h>
#include <share.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Game memory model
// ---------------------------------------------------------------------------
struct PlayerState {
    float x, y, z;
    uint32_t scene_id;
    uint32_t seq;
};
static_assert(sizeof(PlayerState) == 20);

constexpr int kParticleCount = 256;

struct EntitySlots {
    uint32_t magic;
    uint32_t count;
    PlayerState local_player;
    PlayerState remote_player;
    float particles[kParticleCount * 4]; // x, y, vx, vy
};
static_assert(offsetof(EntitySlots, local_player) == 0x08);
static_assert(offsetof(EntitySlots, remote_player) == 0x1C);

struct SceneContainer {
    uint32_t scene_id;
    uint32_t generation;
    uint64_t load_frame;
    EntitySlots* slots;
};
static_assert(offsetof(SceneContainer, slots) == 0x10);

struct World {
    uint64_t frame;
    double sim_time;
    uint32_t flags;
    uint32_t last_scene;
    SceneContainer* scene;
};
static_assert(offsetof(World, scene) == 0x18);

struct GameAnchor {
    uint8_t signature[16];
    World* world;
};
static_assert(offsetof(GameAnchor, world) == 0x10);

// "VSP-DUMMY-ANCH" A5 5A - scanned for by dummy_coop (dll + lua).
static GameAnchor g_anchor = {
    {0x56, 0x53, 0x50, 0x2D, 0x44, 0x55, 0x4D, 0x4D, 0x59, 0x2D, 0x41, 0x4E, 0x43, 0x48, 0xA5, 0x5A}, nullptr};

// ---------------------------------------------------------------------------
// Per-frame input / output exchanged between the main loop and the tick.
// ---------------------------------------------------------------------------
struct TickInput {
    float dx{0}, dy{0}, dz{0};
    bool absolute{false}; // set position to (dx, dy, dz)
    uint32_t scene_request{0};
    uint64_t now_us{0};
};

enum class EventKind : uint8_t { LocalMove, SceneChange };
struct GameEvent {
    EventKind kind;
    uint64_t t_us;
    PlayerState state;
    uint32_t from_scene;
    bool external;
};

struct TickIo {
    TickInput input;
    std::vector<GameEvent> events;
    uint32_t generation{0};
};

static TickIo g_io;
static volatile float g_sink = 0.0f;

static void load_scene(World* w, uint32_t scene_id) {
    SceneContainer* old_sc = w->scene;
    auto* sc = new SceneContainer{};
    auto* es = new EntitySlots{};
    es->magic = 0x534C4F54; // 'SLOT'
    es->count = 2;
    if (old_sc != nullptr) {
        std::memcpy(es, old_sc->slots, sizeof(EntitySlots));
        delete old_sc->slots;
        delete old_sc;
    } else {
        for (int i = 0; i < kParticleCount; ++i) {
            es->particles[i * 4 + 0] = static_cast<float>(i % 16);
            es->particles[i * 4 + 1] = static_cast<float>(i / 16);
            es->particles[i * 4 + 2] = 0.5f + 0.01f * static_cast<float>(i);
            es->particles[i * 4 + 3] = 0.25f - 0.002f * static_cast<float>(i);
        }
    }
    es->local_player.scene_id = scene_id;
    sc->scene_id = scene_id;
    sc->generation = ++g_io.generation;
    sc->load_frame = w->frame;
    sc->slots = es;
    w->scene = sc;
    w->last_scene = scene_id;
}

extern "C" __declspec(dllexport) __declspec(noinline) void dummy_game_tick() {
    World* w = g_anchor.world;
    if (w == nullptr) return;
    w->frame += 1;
    w->sim_time += 1.0 / 60.0;
    TickInput& in = g_io.input;

    // Scene written from outside (co-op adapter after a remote transition).
    EntitySlots* es = w->scene->slots;
    if (es->local_player.scene_id != w->last_scene) {
        const uint32_t from = w->last_scene;
        load_scene(w, es->local_player.scene_id);
        es = w->scene->slots;
        g_io.events.push_back({EventKind::SceneChange, in.now_us, es->local_player, from, true});
    }
    if (in.scene_request != 0 && in.scene_request != w->last_scene) {
        const uint32_t from = w->last_scene;
        load_scene(w, in.scene_request);
        es = w->scene->slots;
        g_io.events.push_back({EventKind::SceneChange, in.now_us, es->local_player, from, false});
    }
    PlayerState& p = es->local_player;
    if (in.absolute || in.dx != 0.0f || in.dy != 0.0f || in.dz != 0.0f) {
        if (in.absolute) {
            p.x = in.dx;
            p.y = in.dy;
            p.z = in.dz;
        } else {
            p.x += in.dx;
            p.y += in.dy;
            p.z += in.dz;
        }
        p.seq += 1;
        g_io.events.push_back({EventKind::LocalMove, in.now_us, p, 0, false});
    }
    // Some per-frame work so the tick has a realistic, non-zero cost.
    float acc = 0.0f;
    for (int i = 0; i < kParticleCount; ++i) {
        float* q = &es->particles[i * 4];
        q[0] += q[2] * (1.0f / 60.0f);
        q[1] += q[3] * (1.0f / 60.0f);
        if (q[0] < 0.0f || q[0] > 64.0f) q[2] = -q[2];
        if (q[1] < 0.0f || q[1] > 64.0f) q[3] = -q[3];
        acc += q[0] * 0.5f + q[1];
    }
    g_sink = g_sink * 0.5f + acc * 1e-6f + es->remote_player.x * 1e-6f;
    in = TickInput{};
}

// ---------------------------------------------------------------------------
// Host program
// ---------------------------------------------------------------------------
namespace {

struct Options {
    bool headless{false};
    std::string role{"host"};
    bool script_input{false};
    double duration_sec{0.0}; // 0 = unlimited
    std::wstring log_path;
    std::wstring metrics_path;
    double metrics_start_sec{0.0};
    double metrics_stop_sec{0.0}; // 0 = until exit
};

int64_t g_qpc_freq = 1;

uint64_t now_us() {
    LARGE_INTEGER c{};
    ::QueryPerformanceCounter(&c);
    return static_cast<uint64_t>(c.QuadPart / g_qpc_freq * 1'000'000 + (c.QuadPart % g_qpc_freq) * 1'000'000 / g_qpc_freq);
}

double percentile(const std::vector<double>& sorted, double p) {
    if (sorted.empty()) return 0.0;
    std::size_t rank = static_cast<std::size_t>(std::ceil(p / 100.0 * static_cast<double>(sorted.size())));
    rank = std::clamp<std::size_t>(rank, 1, sorted.size());
    return sorted[rank - 1];
}

bool parse(int argc, wchar_t** argv, Options& o) {
    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        auto next = [&]() -> const wchar_t* { return i + 1 < argc ? argv[++i] : nullptr; };
        if (a == L"--headless") {
            o.headless = true;
        } else if (a == L"--script-input") {
            o.script_input = true;
        } else if (a == L"--role") {
            const wchar_t* v = next();
            if (!v) return false;
            const std::wstring r = v;
            if (r != L"host" && r != L"client") return false;
            o.role = r == L"host" ? "host" : "client";
        } else if (a == L"--duration-sec") {
            const wchar_t* v = next();
            if (!v) return false;
            o.duration_sec = std::wcstod(v, nullptr);
        } else if (a == L"--log") {
            const wchar_t* v = next();
            if (!v) return false;
            o.log_path = v;
        } else if (a == L"--metrics-csv") {
            const wchar_t* v = next();
            if (!v) return false;
            o.metrics_path = v;
        } else if (a == L"--metrics-start-sec") {
            const wchar_t* v = next();
            if (!v) return false;
            o.metrics_start_sec = std::wcstod(v, nullptr);
        } else if (a == L"--metrics-stop-sec") {
            const wchar_t* v = next();
            if (!v) return false;
            o.metrics_stop_sec = std::wcstod(v, nullptr);
        } else {
            std::fwprintf(stderr, L"unknown argument: %ls\n", a.c_str());
            return false;
        }
    }
    return true;
}

class GameLog {
public:
    explicit GameLog(const std::wstring& path) {
        if (!path.empty()) file_ = ::_wfsopen(path.c_str(), L"w", _SH_DENYNO);
    }
    ~GameLog() {
        if (file_) std::fclose(file_);
    }
    GameLog(const GameLog&) = delete;
    GameLog& operator=(const GameLog&) = delete;
    template <typename... Args>
    void line(const char* fmt, Args... args) {
        if (!file_) return;
        std::fprintf(file_, fmt, args...);
        std::fputc('\n', file_);
    }
    void flush() {
        if (file_) std::fflush(file_);
    }

private:
    FILE* file_{nullptr};
};

// Deterministic host script.
struct HostScript {
    enum class Phase { WaitRemote, Move1, Move2, Done } phase{Phase::WaitRemote};
    uint64_t phase_start_frame{0};
    uint64_t frame{0};
};

} // namespace

int wmain(int argc, wchar_t** argv) {
    Options opt;
    if (!parse(argc, argv, opt)) {
        std::fwprintf(stderr,
                      L"usage: dummy_game [--headless --role host|client [--script-input] [--duration-sec N]\n"
                      L"                  [--log <file>] [--metrics-csv <file>] [--metrics-start-sec S]\n"
                      L"                  [--metrics-stop-sec E]]\n");
        return 2;
    }
    LARGE_INTEGER f{};
    ::QueryPerformanceFrequency(&f);
    g_qpc_freq = f.QuadPart;
    ::timeBeginPeriod(1);

    const DWORD pid = ::GetCurrentProcessId();
    const std::wstring stop_name = L"Local\\DummyGameStop_" + std::to_wstring(pid);
    HANDLE stop_event = ::CreateEventW(nullptr, TRUE, FALSE, stop_name.c_str());

    auto* world = new World{};
    g_anchor.world = world;
    load_scene(world, 1);

    GameLog log(opt.log_path);
    log.line("start pid=%lu role=%s headless=%d script_input=%d t_us=%llu", pid, opt.role.c_str(), opt.headless ? 1 : 0,
             opt.script_input ? 1 : 0, static_cast<unsigned long long>(now_us()));
    log.flush();
    std::printf("dummy_game pid=%lu role=%s %s - stop event %ls\n", pid, opt.role.c_str(),
                opt.headless ? "headless" : "interactive (WASD move, N next scene, Q quit)", stop_name.c_str());
    std::fflush(stdout);

    const uint64_t start_us = now_us();
    const uint64_t frame_us = 1'000'000 / 60;
    uint64_t next_frame = start_us;
    uint64_t last_heartbeat = 0;
    uint64_t last_status = 0;
    uint32_t last_remote_seq = 0;
    std::vector<double> tick_samples;
    tick_samples.reserve(60 * 600);
    HostScript script;
    const bool is_host = opt.role == "host";
    const double wait_deadline_sec = std::min(10.0, std::max(2.0, opt.duration_sec * 0.4));

    auto slots = [&]() -> EntitySlots* { return world->scene->slots; };
    auto check_remote = [&](uint64_t t) {
        const PlayerState r = slots()->remote_player;
        if (r.seq != last_remote_seq) {
            last_remote_seq = r.seq;
            log.line("remote_seen seq=%u t_us=%llu x=%.4f y=%.4f z=%.4f scene=%u", r.seq,
                     static_cast<unsigned long long>(t), r.x, r.y, r.z, r.scene_id);
        }
    };

    bool running = true;
    while (running) {
        const uint64_t t = now_us();
        const double elapsed = static_cast<double>(t - start_us) / 1e6;
        if (opt.duration_sec > 0.0 && elapsed >= opt.duration_sec) break;
        if (stop_event && ::WaitForSingleObject(stop_event, 0) == WAIT_OBJECT_0) {
            log.line("stop_event t_us=%llu", static_cast<unsigned long long>(t));
            break;
        }

        // ---- input --------------------------------------------------------
        TickInput& in = g_io.input;
        in = TickInput{};
        in.now_us = t;
        if (!opt.headless) {
            while (::_kbhit()) {
                const int c = ::_getch();
                switch (c) {
                case 'w': case 'W': in.dz += 0.5f; break;
                case 's': case 'S': in.dz -= 0.5f; break;
                case 'a': case 'A': in.dx -= 0.5f; break;
                case 'd': case 'D': in.dx += 0.5f; break;
                case 'n': case 'N': in.scene_request = world->last_scene + 1; break;
                case 'q': case 'Q': running = false; break;
                default: break;
                }
            }
        }
        if (opt.script_input && is_host) {
            ++script.frame;
            const PlayerState r = slots()->remote_player;
            switch (script.phase) {
            case HostScript::Phase::WaitRemote:
                if (r.scene_id != 0 || elapsed >= wait_deadline_sec) {
                    log.line("script_begin remote_present=%d t_us=%llu", r.scene_id != 0 ? 1 : 0,
                             static_cast<unsigned long long>(t));
                    script.phase = HostScript::Phase::Move1;
                    script.phase_start_frame = script.frame;
                }
                break;
            case HostScript::Phase::Move1:
            case HostScript::Phase::Move2: {
                const uint64_t k = script.frame;
                in.absolute = true;
                in.dx = 0.05f * static_cast<float>(k % 1000);
                in.dy = std::sin(static_cast<float>(k) * 0.1f);
                in.dz = 0.02f * static_cast<float>(k % 1000);
                if (script.frame - script.phase_start_frame >= 90) {
                    if (script.phase == HostScript::Phase::Move1) {
                        in.scene_request = 2;
                        log.line("script_scene_request from=%u to=2 t_us=%llu", world->last_scene,
                                 static_cast<unsigned long long>(t));
                        script.phase = HostScript::Phase::Move2;
                    } else {
                        script.phase = HostScript::Phase::Done;
                    }
                    script.phase_start_frame = script.frame;
                }
                break;
            }
            case HostScript::Phase::Done:
                if (script.frame == script.phase_start_frame + 1) {
                    const PlayerState p = slots()->local_player;
                    log.line("script_done x=%.4f y=%.4f z=%.4f scene=%u seq=%u t_us=%llu", p.x, p.y, p.z, p.scene_id,
                             p.seq, static_cast<unsigned long long>(t));
                }
                break;
            }
        } else if (opt.script_input && !is_host) {
            const float k = static_cast<float>(world->frame);
            in.absolute = true;
            in.dx = -3.0f + std::cos(k * 0.05f);
            in.dy = 1.0f;
            in.dz = std::sin(k * 0.05f);
        }

        // ---- tick ---------------------------------------------------------
        LARGE_INTEGER t0{}, t1{};
        ::QueryPerformanceCounter(&t0);
        dummy_game_tick();
        ::QueryPerformanceCounter(&t1);
        const double tick_us = static_cast<double>(t1.QuadPart - t0.QuadPart) * 1e6 / static_cast<double>(g_qpc_freq);
        if (elapsed >= opt.metrics_start_sec && (opt.metrics_stop_sec <= 0.0 || elapsed < opt.metrics_stop_sec)) {
            tick_samples.push_back(tick_us);
        }

        // ---- output -------------------------------------------------------
        for (const GameEvent& e : g_io.events) {
            if (e.kind == EventKind::LocalMove) {
                log.line("local_move seq=%u t_us=%llu x=%.4f y=%.4f z=%.4f", e.state.seq,
                         static_cast<unsigned long long>(e.t_us), e.state.x, e.state.y, e.state.z);
            } else {
                log.line("scene_change from=%u to=%u cause=%s t_us=%llu", e.from_scene, e.state.scene_id,
                         e.external ? "external" : "input", static_cast<unsigned long long>(e.t_us));
                if (!opt.headless) std::printf("\nscene %u -> %u (%s)\n", e.from_scene, e.state.scene_id,
                                               e.external ? "remote" : "local");
            }
        }
        g_io.events.clear();
        check_remote(now_us());

        const uint64_t t_after = now_us();
        if (t_after - last_heartbeat >= 250'000) {
            last_heartbeat = t_after;
            const PlayerState l = slots()->local_player;
            const PlayerState r = slots()->remote_player;
            log.line("heartbeat frame=%llu t_us=%llu scene=%u local=(%.4f,%.4f,%.4f) seq=%u remote=(%.4f,%.4f,%.4f) "
                     "remote_scene=%u remote_seq=%u",
                     static_cast<unsigned long long>(world->frame), static_cast<unsigned long long>(t_after),
                     l.scene_id, l.x, l.y, l.z, l.seq, r.x, r.y, r.z, r.scene_id, r.seq);
            log.flush();
        }
        if (!opt.headless && t_after - last_status >= 100'000) {
            last_status = t_after;
            const PlayerState l = slots()->local_player;
            const PlayerState r = slots()->remote_player;
            std::printf("\r[scene %u] local (%6.2f %6.2f %6.2f)  remote (%6.2f %6.2f %6.2f) scene %u   ", l.scene_id,
                        l.x, l.y, l.z, r.x, r.y, r.z, r.scene_id);
            std::fflush(stdout);
        }

        // ---- frame pacing (sample the remote slot every ~1 ms) ------------
        next_frame += frame_us;
        uint64_t now = now_us();
        if (now > next_frame + 5 * frame_us) next_frame = now; // fell behind: resync
        while (now < next_frame) {
            ::Sleep(1);
            now = now_us();
            check_remote(now);
        }
    }

    const PlayerState l = slots()->local_player;
    const PlayerState r = slots()->remote_player;
    log.line("exit frame=%llu scene=%u local=(%.4f,%.4f,%.4f) remote=(%.4f,%.4f,%.4f) remote_scene=%u",
             static_cast<unsigned long long>(world->frame), l.scene_id, l.x, l.y, l.z, r.x, r.y, r.z, r.scene_id);
    log.flush();

    if (!opt.metrics_path.empty()) {
        std::vector<double> sorted = tick_samples;
        std::sort(sorted.begin(), sorted.end());
        double sum = 0.0;
        for (double v : sorted) sum += v;
        FILE* csv = ::_wfsopen(opt.metrics_path.c_str(), L"w", _SH_DENYNO);
        if (csv) {
            std::fprintf(csv, "frames,tick_p50_us,tick_p95_us,tick_p99_us,tick_max_us,tick_mean_us\n");
            std::fprintf(csv, "%zu,%.3f,%.3f,%.3f,%.3f,%.3f\n", sorted.size(), percentile(sorted, 50),
                         percentile(sorted, 95), percentile(sorted, 99), sorted.empty() ? 0.0 : sorted.back(),
                         sorted.empty() ? 0.0 : sum / static_cast<double>(sorted.size()));
            std::fclose(csv);
        }
    }
    if (!opt.headless) std::printf("\nbye\n");
    if (stop_event) ::CloseHandle(stop_event);
    ::timeEndPeriod(1);
    // The world is intentionally not freed: an injected runtime that was not
    // unloaded may still read it during process exit.
    return 0;
}

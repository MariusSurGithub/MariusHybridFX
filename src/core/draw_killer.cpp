// draw_killer.cpp -- see header for design rationale.

#include "draw_killer.hpp"
#include "logger.hpp"

#include <windows.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <mutex>
#include <vector>
#include <string>

namespace mhfx::core::draw_killer {

namespace {

// Mirror of encode_rt() from hooks.cpp. Kept as a constexpr helper so the
// kill-target table can be built at compile time (zero runtime cost). DO NOT
// change the encoding without updating both sides.
constexpr uint64_t enc_rt(unsigned w, unsigned h, unsigned fmt,
                          unsigned num_rtvs, bool has_dsv)
{
    return  (static_cast<uint64_t>(w & 0xFFFFu))
          | (static_cast<uint64_t>(h & 0xFFFFu) << 16)
          | (static_cast<uint64_t>(fmt & 0xFFu) << 32)
          | (static_cast<uint64_t>(num_rtvs & 0xFu) << 40)
          | (has_dsv ? (uint64_t{1} << 44) : 0);
}

// DXGI_FORMAT enums we care about (avoiding including d3d11.h here).
constexpr unsigned kFmtBGRA8 = 87;  // DXGI_FORMAT_B8G8R8A8_UNORM

struct KillTarget {
    const char* name;
    uint64_t    vs_hash;       // 0 = wildcard
    uint64_t    ps_hash;       // 0 = wildcard
    uint64_t    rt_sig;        // 0 = wildcard
    // safe_for_all=false targets are EXCLUDED from F11 master mode but still
    // reachable via F9/F12 single-target cycling. Use for broad/risky filters.
    bool        safe_for_all;
};

// Kill targets. Each entry matches a Draw* call when ALL non-wildcard fields
// match (0 in any field = wildcard for that dimension). A target needs at
// least one non-zero field to actually match anything.
//
// === HOW THIS LIST WAS DERIVED (session 2026-05-12 23:34) ===
// User pressed F12 in-game cycling targets one by one. Target #1 (session VS
// pointer-hash 0xd3c455cfe6f7ac8c) was confirmed visually to remove RAGE UI.
// Frame dumps showed that VS uses 2 distinct PS bytecode hashes and 2 RT
// signatures consistently:
//
//   PS  ba41eb5b83fbdedd            <- stable bytecode FNV-1a, cross-session
//   PS  174fd1e7e23b8dba            <- stable bytecode FNV-1a, cross-session
//   RT  1920x1080 BGRA8 N=1 D=0     <- backbuffer-sized blit
//   RT  1280x720  BGRA8 N=1 D=0     <- CEF intermediate texture
//
// PS hashes are the BEST identifier (stable across sessions, narrow).
// RT signatures are a fallback (could overlap with other 1-RT BGRA passes).
// Built-in defaults. These are baked-in fallbacks used when no
// `mhfx_killer.targets.txt` is found in the plugins folder. The runtime list
// (g_targets) is initialised from this array but can be hot-reloaded from
// disk via F7.
constexpr KillTarget kBuiltInTargets[] = {
    // [#0] PRIMARY: PS-hash filter, the safest stable identifier.
    { "RAGE UI compositor (PS ba41eb5b83fbdedd) [STABLE]",
      /*vs_hash*/ 0, /*ps_hash*/ 0xba41eb5b83fbdeddULL, /*rt_sig*/ 0,
      /*safe_for_all*/ true },

    // [#1] PRIMARY: second PS variant of the same compositor.
    { "RAGE UI compositor (PS 174fd1e7e23b8dba) [STABLE]",
      /*vs_hash*/ 0, /*ps_hash*/ 0x174fd1e7e23b8dbaULL, /*rt_sig*/ 0,
      /*safe_for_all*/ true },

    // [#2] RT-based fallback for the CEF intermediate texture. Should ONLY
    // match the NUI blit but kept separate in case other 1280x720 passes
    // exist on other resolutions / window setups.
    { "RAGE UI compositor (RT=1280x720 BGRA8 N=1 D=0)",
      /*vs_hash*/ 0, /*ps_hash*/ 0,
      /*rt_sig*/ enc_rt(1280, 720, kFmtBGRA8, 1, false),
      /*safe_for_all*/ false },

    // [#3] BROAD: kills final blit to backbuffer. Will freeze visible image
    // because the same RT signature is used for the very last present blit.
    // Excluded from master F11 to prevent freeze; reachable via F12/F9.
    { "RAGE UI compositor (RT=1920x1080 BGRA8 N=1 D=0) [BROAD/UNSAFE]",
      /*vs_hash*/ 0, /*ps_hash*/ 0,
      /*rt_sig*/ enc_rt(1920, 1080, kFmtBGRA8, 1, false),
      /*safe_for_all*/ false },
};
constexpr size_t kNumBuiltIn = sizeof(kBuiltInTargets) / sizeof(kBuiltInTargets[0]);

// Runtime-mutable target list. Stored as POD copies (so c-strings have to be
// heap-owned by g_target_names below). Hot-reloadable from disk.
struct RtTarget {
    std::string name;
    uint64_t    vs_hash;
    uint64_t    ps_hash;
    uint64_t    rt_sig;
    bool        safe_for_all;
};

std::mutex             g_targets_mtx;
std::vector<RtTarget>  g_targets;       // protected by g_targets_mtx
FILETIME               g_targets_file_mtime{};   // last seen mtime

std::string targets_file_path()
{
    char p[MAX_PATH];
    if (GetEnvironmentVariableA("LOCALAPPDATA", p, MAX_PATH) == 0) return "";
    std::string s = p;
    s += "\\FiveM\\FiveM.app\\plugins\\mhfx_killer.targets.txt";
    return s;
}

// Parse one line of the targets file.
// Format (whitespace-tolerant, '#' starts a comment, blank lines ignored):
//
//     name | vs=<hex> | ps=<hex> | rt=<hex> | safe=<0|1>
//
// Any field can be omitted; missing numeric fields default to 0 (wildcard),
// missing safe defaults to 1.
bool parse_target_line(const std::string& line, RtTarget& out)
{
    auto trim = [](std::string s) {
        size_t a = s.find_first_not_of(" \t\r\n");
        if (a == std::string::npos) return std::string();
        size_t b = s.find_last_not_of(" \t\r\n");
        return s.substr(a, b - a + 1);
    };
    std::string l = trim(line);
    if (l.empty() || l[0] == '#') return false;

    out = {};
    out.safe_for_all = true;

    // Split on '|'.
    std::vector<std::string> parts;
    size_t pos = 0;
    while (pos <= l.size()) {
        size_t next = l.find('|', pos);
        if (next == std::string::npos) next = l.size();
        parts.push_back(trim(l.substr(pos, next - pos)));
        pos = next + 1;
    }
    if (parts.empty()) return false;

    out.name = parts[0];
    if (out.name.empty()) return false;

    for (size_t i = 1; i < parts.size(); ++i) {
        const std::string& kv = parts[i];
        size_t eq = kv.find('=');
        if (eq == std::string::npos) continue;
        std::string key = trim(kv.substr(0, eq));
        std::string val = trim(kv.substr(eq + 1));
        if (val.empty()) continue;
        char* end = nullptr;
        if (key == "vs")        out.vs_hash = std::strtoull(val.c_str(), &end, 16);
        else if (key == "ps")   out.ps_hash = std::strtoull(val.c_str(), &end, 16);
        else if (key == "rt")   out.rt_sig  = std::strtoull(val.c_str(), &end, 16);
        else if (key == "safe") out.safe_for_all = (val != "0" && val != "false");
    }
    return true;
}

// Load defaults into the runtime list. Caller must hold g_targets_mtx.
void load_builtin_defaults_locked()
{
    g_targets.clear();
    g_targets.reserve(kNumBuiltIn);
    for (size_t i = 0; i < kNumBuiltIn; ++i) {
        const KillTarget& t = kBuiltInTargets[i];
        g_targets.push_back({ std::string(t.name), t.vs_hash, t.ps_hash,
                              t.rt_sig, t.safe_for_all });
    }
}

// Try to load targets from disk. Returns true if a file was successfully read
// and parsed (even if it contained zero valid lines, which gives an empty
// list — i.e. the user can disable all kills via an empty file).
bool try_reload_from_disk_locked(bool log_outcome)
{
    std::string path = targets_file_path();
    if (path.empty()) return false;

    HANDLE h = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        if (log_outcome) {
            mhfx::log::info("[DRAW_KILLER] no targets file at %s -- using built-in defaults", path.c_str());
        }
        return false;
    }

    FILETIME ft{};
    GetFileTime(h, nullptr, nullptr, &ft);

    LARGE_INTEGER sz{};
    GetFileSizeEx(h, &sz);
    if (sz.QuadPart > 64 * 1024) {
        // Refuse pathological files.
        CloseHandle(h);
        return false;
    }
    std::string buf;
    buf.resize((size_t)sz.QuadPart);
    DWORD got = 0;
    if (sz.QuadPart > 0) {
        ReadFile(h, buf.data(), (DWORD)sz.QuadPart, &got, nullptr);
        buf.resize(got);
    }
    CloseHandle(h);

    std::vector<RtTarget> next;
    size_t pos = 0;
    int parsed = 0, rejected = 0;
    while (pos <= buf.size()) {
        size_t nl = buf.find('\n', pos);
        if (nl == std::string::npos) nl = buf.size();
        std::string line = buf.substr(pos, nl - pos);
        RtTarget t;
        if (parse_target_line(line, t)) {
            // Reject all-wildcard target -- would match every draw.
            if (t.vs_hash == 0 && t.ps_hash == 0 && t.rt_sig == 0) {
                ++rejected;
            } else {
                next.push_back(std::move(t));
                ++parsed;
            }
        }
        pos = nl + 1;
    }
    g_targets = std::move(next);
    g_targets_file_mtime = ft;

    if (log_outcome) {
        mhfx::log::info("[DRAW_KILLER] reloaded targets from %s: %d ok, %d rejected (all-wildcard)",
                        path.c_str(), parsed, rejected);
        for (size_t i = 0; i < g_targets.size(); ++i) {
            const auto& t = g_targets[i];
            mhfx::log::info("[DRAW_KILLER]   [#%zu] %s  vs=%016llx ps=%016llx rt=%016llx  safe=%d",
                            i, t.name.c_str(),
                            (unsigned long long)t.vs_hash,
                            (unsigned long long)t.ps_hash,
                            (unsigned long long)t.rt_sig,
                            t.safe_for_all ? 1 : 0);
        }
    }
    return true;
}

// Public-ish helper: reload (force-from-disk if file present, else defaults).
void reload_targets(bool log_outcome)
{
    std::lock_guard<std::mutex> lk(g_targets_mtx);
    if (!try_reload_from_disk_locked(log_outcome)) {
        load_builtin_defaults_locked();
        if (log_outcome) {
            mhfx::log::info("[DRAW_KILLER] using %zu built-in default targets", g_targets.size());
        }
    }
}

enum class Mode : int { Off = 0, AllTargets = 1, SingleTarget = 2 };

std::atomic<int>    g_mode { (int)Mode::Off };
std::atomic<int>    g_single_idx { 0 };  // valid only in SingleTarget mode

// Hotkey edge-detect state. We use Shift+<digit> instead of F-keys because
// FiveM / GTA bind virtually every F-key (F1=phone, F8=console, F10=screenshot,
// F11=fullscreen toggle, ...). Shift+digit is essentially never bound.
bool g_k1_was_down = false;   // Shift+1 = master toggle
bool g_k2_was_down = false;   // Shift+2 = next single target
bool g_k3_was_down = false;   // Shift+3 = prev single target
bool g_k4_was_down = false;   // Shift+4 = reset to AllTargets mode
bool g_k5_was_down = false;   // Shift+5 = hot-reload targets from file
bool g_first_poll  = true;

std::atomic<uint64_t> g_skipped_draws{0};

// Write the current killer state to a small text file in the plugins folder.
// The user can `Get-Content -Wait mhfx_killer.state.txt` in a side terminal
// to see in real time which target is active without alt-tabbing.
void write_state_file(int mode, int idx, uint64_t skipped_prev)
{
    char path[MAX_PATH];
    if (GetEnvironmentVariableA("LOCALAPPDATA", path, MAX_PATH) == 0) return;
    std::strcat(path, "\\FiveM\\FiveM.app\\plugins\\mhfx_killer.state.txt");

    HANDLE h = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;

    char buf[2048];
    int  n = 0;
    if (mode == (int)Mode::Off) {
        n = std::snprintf(buf, sizeof(buf),
            "=== DRAW_KILLER ===\r\nSTATE: OFF\r\nskipped(prev) = %llu\r\n\r\n"
            "hotkeys:\r\n  Shift+1 = master toggle (OFF <-> ALL safe targets ON)\r\n"
            "  Shift+2 = cycle NEXT single target\r\n  Shift+3 = cycle PREV single target\r\n"
            "  Shift+4 = reset to ALL targets\r\n  Shift+5 = hot-reload targets from file\r\n",

            static_cast<unsigned long long>(skipped_prev));
    } else if (mode == (int)Mode::AllTargets) {
        n = std::snprintf(buf, sizeof(buf),
            "=== DRAW_KILLER ===\r\nSTATE: ALL safe targets ON\r\nskipped(prev) = %llu\r\n\r\n",
            static_cast<unsigned long long>(skipped_prev));
        std::lock_guard<std::mutex> lk(g_targets_mtx);
        for (size_t i = 0; i < g_targets.size() && n < (int)sizeof(buf) - 256; ++i) {
            n += std::snprintf(buf + n, sizeof(buf) - n,
                "  [#%zu] %s  %s\r\n",
                i, g_targets[i].safe_for_all ? "[ON ]" : "[off]",
                g_targets[i].name.c_str());
        }
        n += std::snprintf(buf + n, sizeof(buf) - n,
            "\r\nhotkeys: Shift+1=master  Shift+2=next  Shift+3=prev  Shift+4=reset-to-all  Shift+5=reload-file\r\n"
            "file: %%LOCALAPPDATA%%\\FiveM\\FiveM.app\\plugins\\mhfx_killer.targets.txt\r\n");
    } else {
        std::lock_guard<std::mutex> lk(g_targets_mtx);
        n = std::snprintf(buf, sizeof(buf),
            "=== DRAW_KILLER ===\r\nSTATE: SINGLE target #%d ACTIVE\r\nskipped(prev) = %llu\r\n\r\n",
            idx, static_cast<unsigned long long>(skipped_prev));
        for (size_t i = 0; i < g_targets.size() && n < (int)sizeof(buf) - 256; ++i) {
            const char* mark = ((int)i == idx) ? ">>> [ON ]" : "    [off]";
            n += std::snprintf(buf + n, sizeof(buf) - n,
                "%s [#%zu] %s\r\n", mark, i, g_targets[i].name.c_str());
        }
        if (idx >= 0 && idx < (int)g_targets.size()) {
            n += std::snprintf(buf + n, sizeof(buf) - n,
                "\r\nfilter vs=%016llx ps=%016llx rt=%016llx\r\n\r\n"
                "hotkeys: Shift+1=master  Shift+2=next  Shift+3=prev  Shift+4=reset-to-all  Shift+5=reload-file\r\n",
                static_cast<unsigned long long>(g_targets[idx].vs_hash),
                static_cast<unsigned long long>(g_targets[idx].ps_hash),
                static_cast<unsigned long long>(g_targets[idx].rt_sig));
        }
    }

    DWORD written = 0;
    WriteFile(h, buf, (DWORD)n, &written, nullptr);
    CloseHandle(h);
}

void log_state(const char* trigger)
{
    int  m   = g_mode.load(std::memory_order_acquire);
    int  idx = g_single_idx.load(std::memory_order_acquire);
    uint64_t skipped = g_skipped_draws.exchange(0, std::memory_order_acq_rel);

    if (m == (int)Mode::Off) {
        mhfx::log::info("[DRAW_KILLER] %s -> OFF  (%llu draws skipped since last change)",
                        trigger, static_cast<unsigned long long>(skipped));
    } else if (m == (int)Mode::AllTargets) {
        mhfx::log::info("[DRAW_KILLER] %s -> ALL safe targets ON  (%llu skipped prev)",
                        trigger, static_cast<unsigned long long>(skipped));
        std::lock_guard<std::mutex> lk(g_targets_mtx);
        for (size_t i = 0; i < g_targets.size(); ++i) {
            const auto& t = g_targets[i];
            mhfx::log::info("[DRAW_KILLER]   [#%zu] %s  %s  vs=%016llx ps=%016llx rt=%016llx",
                            i, t.safe_for_all ? "[ON ]" : "[off]",
                            t.name.c_str(),
                            (unsigned long long)t.vs_hash,
                            (unsigned long long)t.ps_hash,
                            (unsigned long long)t.rt_sig);
        }
    } else {
        std::lock_guard<std::mutex> lk(g_targets_mtx);
        if (idx >= 0 && idx < (int)g_targets.size()) {
            mhfx::log::info("[DRAW_KILLER] %s -> SINGLE target #%d ACTIVE: %s  (%llu skipped prev)",
                            trigger, idx, g_targets[idx].name.c_str(),
                            static_cast<unsigned long long>(skipped));
            mhfx::log::info("[DRAW_KILLER]   filter vs=%016llx ps=%016llx rt=%016llx",
                            (unsigned long long)g_targets[idx].vs_hash,
                            (unsigned long long)g_targets[idx].ps_hash,
                            (unsigned long long)g_targets[idx].rt_sig);
        } else {
            mhfx::log::info("[DRAW_KILLER] %s -> SINGLE target #%d (out of range, %zu loaded)",
                            trigger, idx, g_targets.size());
        }
    }

    write_state_file(m, idx, skipped);
}

} // namespace

void poll_hotkeys()
{
    // First-time init: load defaults / from disk before any hotkey processing.
    if (g_first_poll) {
        reload_targets(/*log*/ true);
        g_first_poll = false;
    }

    // Shift must be held alongside the digit. We accept either Shift key.
    bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
    auto digit = [&](int vk) {
        // VK codes for top-row digits are '1'..'9' = 0x31..0x39.
        return shift && ((GetAsyncKeyState(vk) & 0x8000) != 0);
    };
    bool k1 = digit('1');   // master toggle
    bool k2 = digit('2');   // next
    bool k3 = digit('3');   // prev
    bool k4 = digit('4');   // reset to AllTargets
    bool k5 = digit('5');   // hot-reload from file

    // Snapshot current target count once for cycling math.
    size_t n_targets;
    {
        std::lock_guard<std::mutex> lk(g_targets_mtx);
        n_targets = g_targets.size();
    }
    if (n_targets == 0) n_targets = 1;  // avoid mod-by-zero; cycling will no-op

    if (k5 && !g_k5_was_down) {
        // Hot-reload targets from disk. Resets cycling index to 0.
        reload_targets(/*log*/ true);
        g_single_idx.store(0, std::memory_order_release);
        log_state("Shift+5 hot-reload");
    }
    if (k1 && !g_k1_was_down) {
        int m = g_mode.load(std::memory_order_acquire);
        g_mode.store(m == (int)Mode::Off ? (int)Mode::AllTargets : (int)Mode::Off,
                     std::memory_order_release);
        log_state("Shift+1 master toggle");
    }
    if (k3 && !g_k3_was_down) {
        int idx = g_single_idx.load(std::memory_order_acquire);
        idx = (idx + (int)n_targets - 1) % (int)n_targets;
        g_single_idx.store(idx, std::memory_order_release);
        g_mode.store((int)Mode::SingleTarget, std::memory_order_release);
        log_state("Shift+3 prev-target");
    }
    if (k2 && !g_k2_was_down) {
        int idx = g_single_idx.load(std::memory_order_acquire);
        idx = (idx + 1) % (int)n_targets;
        g_single_idx.store(idx, std::memory_order_release);
        g_mode.store((int)Mode::SingleTarget, std::memory_order_release);
        log_state("Shift+2 next-target");
    }
    if (k4 && !g_k4_was_down) {
        g_mode.store((int)Mode::AllTargets, std::memory_order_release);
        log_state("Shift+4 reset-to-all");
    }

    g_k1_was_down = k1;
    g_k2_was_down = k2;
    g_k3_was_down = k3;
    g_k4_was_down = k4;
    g_k5_was_down = k5;
}

bool should_skip(uint64_t vs_hash, uint64_t ps_hash, uint64_t rt_sig)
{
    int m = g_mode.load(std::memory_order_acquire);
    if (m == (int)Mode::Off) return false;

    auto match_one = [&](const RtTarget& t) -> bool {
        bool vs_ok = (t.vs_hash == 0) || (t.vs_hash == vs_hash);
        bool ps_ok = (t.ps_hash == 0) || (t.ps_hash == ps_hash);
        bool rt_ok = (t.rt_sig  == 0) || (t.rt_sig  == rt_sig);
        bool any_real_match = ((t.vs_hash != 0) && (t.vs_hash == vs_hash))
                            || ((t.ps_hash != 0) && (t.ps_hash == ps_hash))
                            || ((t.rt_sig  != 0) && (t.rt_sig  == rt_sig));
        return vs_ok && ps_ok && rt_ok && any_real_match;
    };

    bool hit = false;
    {
        std::lock_guard<std::mutex> lk(g_targets_mtx);
        if (m == (int)Mode::SingleTarget) {
            int idx = g_single_idx.load(std::memory_order_acquire);
            if (idx >= 0 && idx < (int)g_targets.size()) {
                hit = match_one(g_targets[idx]);
            }
        } else {
            for (const auto& t : g_targets) {
                if (!t.safe_for_all) continue;
                if (match_one(t)) { hit = true; break; }
            }
        }
    }

    if (hit) {
        g_skipped_draws.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    return false;
}

} // namespace mhfx::core::draw_killer

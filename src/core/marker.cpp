// marker.cpp — see marker.hpp for design rationale.

#include "marker.hpp"
#include "logger.hpp"

#include <windows.h>
#include <cstdio>
#include <cstring>
#include <atomic>
#include <mutex>

namespace mhfx::core::marker {

namespace {

// Path is hard-coded to the deployed plugin directory. We resolve the
// %LOCALAPPDATA% prefix on first call so we don't depend on the user's
// environment at DLL load time (which can be flaky).
//
// This buffer is filled once on first poll() and reused after that.
char g_path[MAX_PATH] = {0};

// Active marker state. The label buffer is protected by g_mu; the remaining
// counter is atomic to avoid locking on the FrameTracker hot path.
std::mutex          g_mu;
char                g_label[64]    = {0};
std::atomic<int>    g_remaining    {0};

// How many subsequent FrameTracker dumps inherit the marker label after one
// marker file is consumed. 5 dumps × 600 frames @ ~95 fps ≈ ~30 s of tagged
// data, plenty for one test state.
constexpr int       kTagDumps      = 5;

// Rate-limit polling: once every kPollEveryNFrames Present calls. At 95 fps
// that's roughly 0.6 s, fast enough for interactive testing without thrashing
// the disk.
constexpr unsigned  kPollEveryNFrames = 60;

bool resolve_path()
{
    if (g_path[0] != 0) return true;

    char base[MAX_PATH];
    DWORD n = ExpandEnvironmentStringsA(
        "%LOCALAPPDATA%\\FiveM\\FiveM.app\\plugins\\mhfx_marker.txt",
        base, sizeof(base));
    if (n == 0 || n >= sizeof(base)) {
        mhfx::log::warn("marker: could not resolve %%LOCALAPPDATA%% path");
        return false;
    }
    std::strncpy(g_path, base, sizeof(g_path) - 1);
    return true;
}

void rstrip(char* s, size_t& len)
{
    while (len > 0) {
        char c = s[len - 1];
        if (c == '\r' || c == '\n' || c == ' ' || c == '\t') {
            s[--len] = 0;
        } else {
            break;
        }
    }
}

} // namespace

void poll()
{
    static unsigned counter = 0;
    if ((++counter % kPollEveryNFrames) != 0) return;
    if (!resolve_path()) return;

    // GetFileAttributes is cheap and avoids opening the file when it's absent
    // (the common case). Skip-fast path: ~hundreds of ns.
    DWORD attrs = GetFileAttributesA(g_path);
    if (attrs == INVALID_FILE_ATTRIBUTES) return;
    if (attrs & FILE_ATTRIBUTE_DIRECTORY) return;

    FILE* f = nullptr;
    if (fopen_s(&f, g_path, "rb") != 0 || !f) return;

    char buf[64] = {0};
    size_t r = std::fread(buf, 1, sizeof(buf) - 1, f);
    std::fclose(f);
    rstrip(buf, r);

    // Always delete the file so a stale marker doesn't tag every subsequent
    // session. Failure here is non-fatal — worst case we re-emit on the next
    // poll, which is harmless.
    ::DeleteFileA(g_path);

    if (r == 0) return;

    {
        std::lock_guard<std::mutex> lk(g_mu);
        std::strncpy(g_label, buf, sizeof(g_label) - 1);
        g_label[sizeof(g_label) - 1] = 0;
    }
    g_remaining.store(kTagDumps, std::memory_order_release);

    mhfx::log::info("MARKER: \"%s\" (will tag next %d dumps)", buf, kTagDumps);
}

bool consume_for_dump(char* out, size_t out_size)
{
    if (out_size == 0) return false;

    // Cheap rejection without locking.
    int rem = g_remaining.load(std::memory_order_acquire);
    if (rem <= 0) return false;

    {
        std::lock_guard<std::mutex> lk(g_mu);
        std::strncpy(out, g_label, out_size - 1);
        out[out_size - 1] = 0;
    }
    g_remaining.fetch_sub(1, std::memory_order_acq_rel);
    return true;
}

} // namespace mhfx::core::marker

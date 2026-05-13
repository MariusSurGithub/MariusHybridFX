// logger.cpp — minimal file logger; flushes after every line so a hard crash
// still leaves a tail. Intended for low-frequency use (~50 lines / second max).

#include "logger.hpp"

#include <windows.h>
#include <shlobj.h>
#include <share.h>
#include <cstdio>
#include <cstdarg>
#include <mutex>
#include <chrono>

#pragma comment(lib, "shell32.lib")

namespace mhfx::log {

namespace {

std::mutex   g_mu;
FILE*        g_fp   = nullptr;
std::string  g_path;

std::string make_path()
{
    // Resolve %LOCALAPPDATA%
    PWSTR wpath = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &wpath)))
    {
        char narrow[MAX_PATH] = {};
        WideCharToMultiByte(CP_UTF8, 0, wpath, -1, narrow, MAX_PATH, nullptr, nullptr);
        CoTaskMemFree(wpath);
        std::string p = narrow;
        p += "\\FiveM\\FiveM.app\\plugins\\MariusHybridFX.log";
        return p;
    }
    return "MariusHybridFX.log";
}

void vwrite(const char* level, const char* fmt, va_list ap)
{
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_fp) return;

    auto now = std::chrono::system_clock::now();
    auto t   = std::chrono::system_clock::to_time_t(now);
    auto ms  = std::chrono::duration_cast<std::chrono::milliseconds>(
                   now.time_since_epoch()).count() % 1000;
    std::tm tm{};
    localtime_s(&tm, &t);

    std::fprintf(g_fp, "[%02d:%02d:%02d.%03lld] [%-5s] [tid=%5lu] ",
                 tm.tm_hour, tm.tm_min, tm.tm_sec,
                 static_cast<long long>(ms),
                 level, GetCurrentThreadId());
    std::vfprintf(g_fp, fmt, ap);
    std::fputc('\n', g_fp);
    std::fflush(g_fp);
}

} // namespace

bool init()
{
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_fp) return true;
    g_path = make_path();
    // _fsopen with _SH_DENYWR lets us write while letting anybody else (a
    // tail process, PowerShell, the user's text editor) read the log live.
    // Plain fopen("w") on MSVC uses _SH_DENYNO on paper but in practice the
    // file ends up effectively read-locked from other processes on Windows.
    g_fp = _fsopen(g_path.c_str(), "w", _SH_DENYWR);
    if (!g_fp) return false;
    std::fprintf(g_fp, "=== MariusHybridFX log opened ===\n");
    std::fflush(g_fp);
    return true;
}

void shutdown()
{
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_fp) { std::fprintf(g_fp, "=== log closed ===\n"); std::fclose(g_fp); g_fp = nullptr; }
}

void info (const char* fmt, ...) { va_list ap; va_start(ap, fmt); vwrite("info",  fmt, ap); va_end(ap); }
void warn (const char* fmt, ...) { va_list ap; va_start(ap, fmt); vwrite("warn",  fmt, ap); va_end(ap); }
void error(const char* fmt, ...) { va_list ap; va_start(ap, fmt); vwrite("error", fmt, ap); va_end(ap); }

const std::string& path() { return g_path; }

} // namespace mhfx::log

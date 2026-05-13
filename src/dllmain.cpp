// dllmain.cpp — DLL entry point.
//
// FiveM's plugin loader LoadLibrary's every *.dll in the plugins folder
// shortly after process start. We attach on DLL_PROCESS_ATTACH, install hooks,
// and stay resident until process exit.
//
// We DO NOT call DisableThreadLibraryCalls because some phases (vtable probe)
// might spawn worker threads; the overhead is negligible.

#include <windows.h>
#include <shlobj.h>
#include "core/logger.hpp"
#include "core/hooks.hpp"
#include "core/dxgi_proxy.hpp"

#pragma comment(lib, "shell32.lib")

namespace {
HMODULE g_self = nullptr;

// Ultra-early diagnostic marker: if this file ever exists, DllMain was called.
// Written with plain Win32 (no CRT) so it runs safely under the loader lock.
void write_boot_marker(DWORD reason)
{
    PWSTR local_appdata = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local_appdata)))
        return;

    wchar_t path[MAX_PATH];
    const int n = swprintf_s(path, L"%s\\FiveM\\FiveM.app\\plugins\\MariusHybridFX.boot.txt", local_appdata);
    CoTaskMemFree(local_appdata);
    if (n <= 0) return;

    HANDLE h = CreateFileW(path,
        FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;

    SetFilePointer(h, 0, nullptr, FILE_END);

    SYSTEMTIME st; GetLocalTime(&st);
    char line[128];
    const int m = _snprintf_s(line, _TRUNCATE,
        "%04u-%02u-%02u %02u:%02u:%02u.%03u  DllMain reason=%lu pid=%lu tid=%lu\r\n",
        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
        reason, GetCurrentProcessId(), GetCurrentThreadId());
    if (m > 0) {
        DWORD written = 0;
        WriteFile(h, line, static_cast<DWORD>(m), &written, nullptr);
    }
    CloseHandle(h);
}

DWORD WINAPI bootstrap(LPVOID)
{
    // Don't do heavy work in DllMain itself; defer to this thread.
    mhfx::log::init();
    mhfx::log::info("MariusHybridFX v0.1 — bootstrap thread starting");

    if (!mhfx::core::hooks::install())
        mhfx::log::error("hook install failed");

    mhfx::log::info("bootstrap complete");
    return 0;
}
} // namespace

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID /*reserved*/)
{
    switch (reason)
    {
    case DLL_PROCESS_ATTACH:
        g_self = hModule;
        write_boot_marker(reason);
        // MUST initialise the dxgi proxy under the loader lock, BEFORE any
        // game code gets a chance to call CreateDXGIFactory(). LoadLibraryW
        // on a system DLL is loader-lock-safe.
        mhfx::core::dxgi_proxy::initialize();
        // Spawn a worker so hook install + logger init don't block the loader.
        if (HANDLE h = CreateThread(nullptr, 0, bootstrap, nullptr, 0, nullptr))
            CloseHandle(h);
        break;

    case DLL_PROCESS_DETACH:
        mhfx::core::hooks::uninstall();
        mhfx::core::dxgi_proxy::shutdown();
        mhfx::log::info("DLL_PROCESS_DETACH");
        mhfx::log::shutdown();
        break;
    }
    return TRUE;
}

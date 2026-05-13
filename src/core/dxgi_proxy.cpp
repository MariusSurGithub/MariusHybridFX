// dxgi_proxy.cpp — transparent forwarder for dxgi.dll.
//
// Strategy: in initialize() we LoadLibraryW on the absolute path of the system
// dxgi.dll. The Windows loader tracks modules by full path, so even though our
// own DLL is also named "dxgi.dll", we get a distinct HMODULE for the system
// one. We then GetProcAddress every export we need and store the pointers.
// The exported C stubs in this file are the ABI-compatible trampolines the
// game actually calls.
//
// Only the publicly-documented DXGI 1.0/1.1/1.2/1.3/1.6 entry points are
// forwarded. GTA V / FiveM use CreateDXGIFactory1 / CreateDXGIFactory2 in
// practice; the others are included for future-proofing.

#include <windows.h>
#include <dxgi.h>
#include <cstdio>

#include "dxgi_proxy.hpp"

// Force our C definitions below to be re-exported from dxgi.dll. We use
// linker pragmas instead of __declspec(dllexport) because the Windows SDK's
// dxgi.h already forward-declares these with extern "C" HRESULT WINAPI,
// so adding dllexport at definition site triggers C2375 (different linkage).
#pragma comment(linker, "/export:CreateDXGIFactory")
#pragma comment(linker, "/export:CreateDXGIFactory1")
#pragma comment(linker, "/export:CreateDXGIFactory2")
#pragma comment(linker, "/export:DXGIDeclareAdapterRemovalSupport")
#pragma comment(linker, "/export:DXGIGetDebugInterface1")

namespace {

HMODULE g_real = nullptr;

using pfn_CreateDXGIFactory                = HRESULT (WINAPI*)(REFIID, void**);
using pfn_CreateDXGIFactory1               = HRESULT (WINAPI*)(REFIID, void**);
using pfn_CreateDXGIFactory2               = HRESULT (WINAPI*)(UINT, REFIID, void**);
using pfn_DXGIDeclareAdapterRemovalSupport = HRESULT (WINAPI*)(void);
using pfn_DXGIGetDebugInterface1           = HRESULT (WINAPI*)(UINT, REFIID, void**);

pfn_CreateDXGIFactory                p_CreateDXGIFactory                = nullptr;
pfn_CreateDXGIFactory1               p_CreateDXGIFactory1               = nullptr;
pfn_CreateDXGIFactory2               p_CreateDXGIFactory2               = nullptr;
pfn_DXGIDeclareAdapterRemovalSupport p_DXGIDeclareAdapterRemovalSupport = nullptr;
pfn_DXGIGetDebugInterface1           p_DXGIGetDebugInterface1           = nullptr;

// OutputDebugString-based logger for DllMain-time diagnostics: our file
// logger uses the CRT and isn't safe to touch under the loader lock.
void dbg(const char* fmt, ...)
{
    char buf[512];
    va_list ap; va_start(ap, fmt);
    int n = _vsnprintf_s(buf, _TRUNCATE, fmt, ap);
    va_end(ap);
    if (n > 0) OutputDebugStringA(buf);
}

} // namespace

namespace mhfx::core::dxgi_proxy {

bool initialize()
{
    wchar_t path[MAX_PATH];
    UINT    n = GetSystemDirectoryW(path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH - 10) return false;
    wcscat_s(path, L"\\dxgi.dll");

    g_real = LoadLibraryW(path);
    if (!g_real) {
        dbg("[MariusHybridFX] dxgi_proxy: LoadLibraryW(system dxgi) failed err=%lu\n", GetLastError());
        return false;
    }

    p_CreateDXGIFactory                = reinterpret_cast<pfn_CreateDXGIFactory>               (GetProcAddress(g_real, "CreateDXGIFactory"));
    p_CreateDXGIFactory1               = reinterpret_cast<pfn_CreateDXGIFactory1>              (GetProcAddress(g_real, "CreateDXGIFactory1"));
    p_CreateDXGIFactory2               = reinterpret_cast<pfn_CreateDXGIFactory2>              (GetProcAddress(g_real, "CreateDXGIFactory2"));
    p_DXGIDeclareAdapterRemovalSupport = reinterpret_cast<pfn_DXGIDeclareAdapterRemovalSupport>(GetProcAddress(g_real, "DXGIDeclareAdapterRemovalSupport"));
    p_DXGIGetDebugInterface1           = reinterpret_cast<pfn_DXGIGetDebugInterface1>          (GetProcAddress(g_real, "DXGIGetDebugInterface1"));

    dbg("[MariusHybridFX] dxgi_proxy: real=%p F=%p F1=%p F2=%p\n",
        g_real, p_CreateDXGIFactory, p_CreateDXGIFactory1, p_CreateDXGIFactory2);
    return p_CreateDXGIFactory1 != nullptr; // minimum we care about
}

void shutdown()
{
    // Intentional no-op: during DLL_PROCESS_DETACH the loader is already
    // unwinding module dependencies and FreeLibrary is unsafe.
    g_real = nullptr;
}

} // namespace mhfx::core::dxgi_proxy

// ── Exported stubs ──────────────────────────────────────────────────────────
//
// WARNING: if these pointers are null (because the system dxgi.dll failed to
// load, or we were loaded before the proxy init), we return DXGI_ERROR_UNSUPPORTED.
// Returning a clean error code is much kinder than crashing the caller.

extern "C" HRESULT WINAPI CreateDXGIFactory(REFIID riid, void** ppFactory)
{
    if (!p_CreateDXGIFactory) return DXGI_ERROR_UNSUPPORTED;
    return p_CreateDXGIFactory(riid, ppFactory);
}

extern "C" HRESULT WINAPI CreateDXGIFactory1(REFIID riid, void** ppFactory)
{
    if (!p_CreateDXGIFactory1) return DXGI_ERROR_UNSUPPORTED;
    return p_CreateDXGIFactory1(riid, ppFactory);
}

extern "C" HRESULT WINAPI CreateDXGIFactory2(UINT Flags, REFIID riid, void** ppFactory)
{
    if (!p_CreateDXGIFactory2) return DXGI_ERROR_UNSUPPORTED;
    return p_CreateDXGIFactory2(Flags, riid, ppFactory);
}

extern "C" HRESULT WINAPI DXGIDeclareAdapterRemovalSupport()
{
    if (!p_DXGIDeclareAdapterRemovalSupport) return DXGI_ERROR_UNSUPPORTED;
    return p_DXGIDeclareAdapterRemovalSupport();
}

extern "C" HRESULT WINAPI DXGIGetDebugInterface1(UINT Flags, REFIID riid, void** pDebug)
{
    if (!p_DXGIGetDebugInterface1) return DXGI_ERROR_UNSUPPORTED;
    return p_DXGIGetDebugInterface1(Flags, riid, pDebug);
}

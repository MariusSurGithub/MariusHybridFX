// vtable_probe.cpp — Spin up a hidden 1x1 IDXGISwapChain just long enough to
// read vtable entries. Because vtable pointers are per-module (d3d11.dll /
// dxgi.dll), the addresses we extract are the same ones every real game
// swapchain / device / context uses. Patching them with MinHook hooks every
// instance in the process — including ones created later.
//
// Vtable indices (verified against d3d11.h, Windows SDK 10.0.26100):
//   IDXGISwapChain:
//        8  Present
//       13  ResizeBuffers
//   ID3D11DeviceContext:
//       11  VSSetShader
//       12  DrawIndexed
//       13  Draw
//       20  DrawIndexedInstanced
//       21  DrawInstanced
//       33  OMSetRenderTargets
//   ID3D11Device:
//       12  CreateVertexShader

#include "vtable_probe.hpp"
#include "logger.hpp"

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <dxgi1_2.h>

#pragma comment(lib, "d3d11.lib")
// Intentionally NOT linking dxgi.lib: our DLL is itself named dxgi.dll, so
// we must not import symbols from the Windows SDK's dxgi.lib — that import
// would collide at load-time with our own exported forwarder stubs.
// D3D11CreateDeviceAndSwapChain (in d3d11.dll) internally calls into dxgi
// without forcing us to link dxgi.lib ourselves.

namespace mhfx::core::vtable_probe {

namespace {

constexpr wchar_t kProbeClassName[] = L"MariusHybridFX_VtableProbe";

HWND create_hidden_window()
{
    WNDCLASSEXW wc = {};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = DefWindowProcW;
    wc.hInstance     = GetModuleHandleW(nullptr);
    wc.lpszClassName = kProbeClassName;
    // RegisterClass returns 0 if class already registered with same name; that's
    // fine — we just want a class atom to use for CreateWindow.
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        return nullptr;

    return CreateWindowExW(
        WS_EX_NOACTIVATE,
        kProbeClassName,
        L"hfxprobe",
        WS_POPUP,                       // no decoration, no taskbar entry
        0, 0, 1, 1,
        nullptr, nullptr,
        wc.hInstance,
        nullptr);
}

} // namespace

bool extract_swapchain_vtable(SwapchainVtable&     out_sc,
                              DeviceContextVtable& out_ctx,
                              DeviceVtable&        out_dev)
{
    out_sc  = {};
    out_ctx = {};
    out_dev = {};

    HWND hwnd = create_hidden_window();
    if (!hwnd) {
        mhfx::log::error("vtable_probe: CreateWindowExW failed (err=%lu)", GetLastError());
        return false;
    }

    DXGI_SWAP_CHAIN_DESC scd = {};
    scd.BufferDesc.Width                   = 1;
    scd.BufferDesc.Height                  = 1;
    scd.BufferDesc.Format                  = DXGI_FORMAT_R8G8B8A8_UNORM;
    scd.BufferDesc.RefreshRate.Numerator   = 60;
    scd.BufferDesc.RefreshRate.Denominator = 1;
    scd.SampleDesc.Count                   = 1;
    scd.SampleDesc.Quality                 = 0;
    scd.BufferUsage                        = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount                        = 1;
    scd.OutputWindow                       = hwnd;
    scd.Windowed                           = TRUE;
    scd.SwapEffect                         = DXGI_SWAP_EFFECT_DISCARD;
    scd.Flags                              = 0;

    D3D_FEATURE_LEVEL fl_req[]  = { D3D_FEATURE_LEVEL_11_0 };
    D3D_FEATURE_LEVEL fl_got    = D3D_FEATURE_LEVEL_11_0;
    ID3D11Device*        dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    IDXGISwapChain*      sc  = nullptr;

    HRESULT hr = D3D11CreateDeviceAndSwapChain(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        0,
        fl_req, ARRAYSIZE(fl_req),
        D3D11_SDK_VERSION,
        &scd,
        &sc, &dev, &fl_got, &ctx);

    if (FAILED(hr) || !sc || !dev || !ctx) {
        mhfx::log::error("vtable_probe: D3D11CreateDeviceAndSwapChain hr=0x%08lX", hr);
        if (sc)  sc->Release();
        if (ctx) ctx->Release();
        if (dev) dev->Release();
        DestroyWindow(hwnd);
        return false;
    }

    // Read vtable entries. A COM object's first qword is the vtable pointer.
    void** sc_vt  = *reinterpret_cast<void***>(sc);
    void** ctx_vt = *reinterpret_cast<void***>(ctx);
    void** dev_vt = *reinterpret_cast<void***>(dev);

    out_sc.Present       = sc_vt[8];
    out_sc.ResizeBuffers = sc_vt[13];

    // Try to upgrade the swapchain to IDXGISwapChain1 to grab Present1. Modern
    // flip-model swapchains (which GTA V/FiveM use) call Present1 instead of
    // Present for every frame, so we MUST hook this too.
    IDXGISwapChain1* sc1 = nullptr;
    if (SUCCEEDED(sc->QueryInterface(__uuidof(IDXGISwapChain1), reinterpret_cast<void**>(&sc1))) && sc1) {
        void** sc1_vt   = *reinterpret_cast<void***>(sc1);
        out_sc.Present1 = sc1_vt[22];
        sc1->Release();
    }

    out_ctx.VSSetShader            = ctx_vt[11];
    out_ctx.DrawIndexed            = ctx_vt[12];
    out_ctx.Draw                   = ctx_vt[13];
    out_ctx.DrawIndexedInstanced   = ctx_vt[20];
    out_ctx.DrawInstanced          = ctx_vt[21];
    out_ctx.OMSetRenderTargets     = ctx_vt[33];

    out_dev.CreateVertexShader = dev_vt[12];

    mhfx::log::info("vtable_probe ok: Present=%p ResizeBuffers=%p Present1=%p",
                    out_sc.Present, out_sc.ResizeBuffers, out_sc.Present1);
    mhfx::log::info("vtable_probe ok: Draw=%p DrawIndexed=%p OMSetRT=%p VSSetShader=%p",
                    out_ctx.Draw, out_ctx.DrawIndexed, out_ctx.OMSetRenderTargets, out_ctx.VSSetShader);
    mhfx::log::info("vtable_probe ok: CreateVertexShader=%p", out_dev.CreateVertexShader);

    sc->Release();
    ctx->Release();
    dev->Release();
    DestroyWindow(hwnd);
    return true;
}

} // namespace mhfx::core::vtable_probe

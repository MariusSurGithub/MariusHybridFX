// vtable_probe.hpp — create a dummy IDXGISwapChain on a hidden HWND to extract
// the addresses of the Present / ResizeBuffers methods. The vtable pointer is
// stable across all instances within the same dxgi.dll module, so hooking
// vtable[idx] hooks every swapchain in the process.

#pragma once

#include <cstdint>

namespace mhfx::core::vtable_probe {

struct SwapchainVtable
{
    void* Present         = nullptr;   // IDXGISwapChain  vtable index  8
    void* ResizeBuffers   = nullptr;   // IDXGISwapChain  vtable index 13
    void* Present1        = nullptr;   // IDXGISwapChain1 vtable index 22 (flip-model)
};

struct DeviceContextVtable
{
    void* Draw                    = nullptr;
    void* DrawIndexed             = nullptr;
    void* DrawInstanced           = nullptr;
    void* DrawIndexedInstanced    = nullptr;
    void* OMSetRenderTargets      = nullptr;
    void* VSSetShader             = nullptr;
};

struct DeviceVtable
{
    void* CreateVertexShader      = nullptr;
};

// Spin up a 1x1 hidden swapchain just long enough to read its vtable.
// On success returns true and fills `out`.
bool extract_swapchain_vtable(SwapchainVtable&     out_sc,
                              DeviceContextVtable& out_ctx,
                              DeviceVtable&        out_dev);

} // namespace mhfx::core::vtable_probe

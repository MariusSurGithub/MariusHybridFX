// device_state.hpp — global handles to the D3D11 device/context/swapchain,
// populated by hooks.cpp the first time we see them in a real Present() call.
//
// Anything that needs to issue D3D11 commands from a callback (effect runner,
// stencil mask init, GBuffer tap) reads from here.

#pragma once

#include <d3d11.h>
#include <dxgi.h>
#include <atomic>

namespace mhfx::core {

struct DeviceState
{
    // Owning-but-not-AddRef'd pointers: these are the game's own objects, we
    // don't increment their refcount (would cause cycles + lifetime headaches).
    ID3D11Device*           device          = nullptr;
    ID3D11DeviceContext*    immediate_ctx   = nullptr;
    IDXGISwapChain*         swapchain       = nullptr;

    // Backbuffer metadata (refreshed on ResizeBuffers).
    UINT                    width           = 0;
    UINT                    height          = 0;
    DXGI_FORMAT             bb_format       = DXGI_FORMAT_UNKNOWN;

    // Frame counter, incremented in the Present hook.
    std::atomic<uint64_t>   frame           {0};

    bool is_ready() const { return device && immediate_ctx && swapchain; }
};

DeviceState& state();

} // namespace mhfx::core

// hooks.hpp — install/uninstall MinHook patches on the D3D11 / DXGI vtables.
//
// Phase 1 only hooks Present + ResizeBuffers (sanity check).
// Later phases add Draw / DrawIndexed / OMSetRenderTargets / VSSetShader /
// CreateVertexShader.

#pragma once

namespace mhfx::core::hooks {

// Returns true on success. Logs every step.
bool install();

// Reverts every hook and uninitialises MinHook. Safe to call multiple times.
void uninstall();

} // namespace mhfx::core::hooks

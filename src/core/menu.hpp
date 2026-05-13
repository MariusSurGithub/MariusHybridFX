// menu.hpp — In-game overlay menu (Dear ImGui) for toggling effects, tweaking
// sliders and inspecting stats. Toggle visibility with INSERT.
//
// Lifetime:
//   - ensure_init(...) is called from the Present hook on the first frame
//     where the device + swapchain are known. Idempotent.
//   - render(...) is called from the Present hook AFTER all our effects /
//     visualizer have run, so the menu is always on top.
//   - shutdown() is invoked from DllMain DLL_PROCESS_DETACH (best-effort).
//
// Input handling:
//   - We hook the swapchain's window WndProc via SetWindowLongPtrW.
//   - When the menu is visible AND ImGui wants capture, we swallow mouse
//     and keyboard messages so the game doesn't see them. Otherwise the
//     messages flow through to the original WndProc unchanged.

#pragma once

#include <d3d11.h>
#include <dxgi.h>

namespace mhfx::core::menu {

bool ensure_init(ID3D11Device* dev, ID3D11DeviceContext* ctx, IDXGISwapChain* sc);

// Edge-detected INSERT-key toggle. Call from on_frame().
void poll_hotkeys();

bool visible();

// Drop and recreate the cached BB RTV at the new resolution.
void on_resize(UINT width, UINT height);

// Build the UI and submit ImGui draw data. No-op when not visible / not init.
void render(ID3D11DeviceContext* ctx, IDXGISwapChain* sc,
            UINT bb_width, UINT bb_height);

void shutdown();

} // namespace mhfx::core::menu

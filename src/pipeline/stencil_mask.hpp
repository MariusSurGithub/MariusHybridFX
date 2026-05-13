// stencil_mask.hpp — UI mask system (Phase 3a).
//
// Despite the historical name "stencil_mask", we DON'T touch the game's
// stencil buffer. Instead we maintain a separate R8 fullscreen texture
// `g_ui_mask_tex` that is set to 1 wherever a UI/NUI draw covers a pixel,
// and 0 elsewhere. This is robust because:
//   - UI passes typically bind no DSV (numRT=1, DSV=0), so we couldn't write
//     into a stencil even if we wanted to without forcing extra DSV binds.
//   - Cost is bounded: each tagged draw is re-issued with a trivial PS that
//     writes constant 1.0, on a single-channel R8 RT. ~5-10 µs/draw.
//
// Tagged PS hashes (the "UI set"):
//   174fd1e7e23b8dba — FiveM NUI compositor (CEF/Chromium)
//   ba41eb5b83fbdedd — RAGE UI native (HUD, text)
//   cd6646935992c6e7 — RAGE UI letterbox / background fullscreen
//
// Usage from MHHooked_Draw* :
//   if (is_ui_ps(tl_current_ps_hash) && begin_tag(ctx)) {
//       g_mh_orig_draw(...);   // re-issue → fills the mask
//       end_tag(ctx);
//   }
//   g_mh_orig_draw(...);       // original draw to backbuffer
//
// The mask is cleared once per Present (start of next frame). Any post-
// process injected before the UI pass can sample mask_srv() to skip pixels.

#pragma once

#include <d3d11.h>
#include <cstdint>

namespace mhfx::pipeline::stencil {

// True when ensure_resources() has succeeded. Cheap atomic read.
bool ready();

// Returns true if the given PS hash belongs to the tagged UI/NUI set above
// AND its corresponding bit is enabled in the runtime tag mask (see flags).
bool is_ui_ps(uint64_t ps_hash);

// Static: returns true for ANY of the 3 known UI/NUI hashes regardless of
// the runtime mask. Used by callers (e.g. the BB-diff snapshot trigger in
// effect_runner) that need a stable boundary detector independent of the
// stencil-mask debug toggles.
bool is_known_ui_ps_hash(uint64_t ps_hash);

// Runtime-toggleable tag sources. The default (TagSource::All) matches the
// pre-existing static behaviour. Toggle individual bits from the overlay
// menu to live-debug which UI shader is responsible for over-tagging.
enum TagSource : uint32_t
{
    TAG_NONE         = 0,
    TAG_NUI_CEF      = 1u << 0,
    TAG_RAGE_NATIVE  = 1u << 1,
    TAG_RAGE_BG      = 1u << 2,
    TAG_ALL          = TAG_NUI_CEF | TAG_RAGE_NATIVE | TAG_RAGE_BG,
};

uint32_t tag_sources_mask();
void     set_tag_sources_mask(uint32_t mask);

// Per-source draw counters for the LAST completed frame. Reset each
// clear_for_new_frame(). Useful to see which UI shader dominates.
struct TagFrameStats
{
    uint32_t nui_cef       = 0;
    uint32_t rage_native   = 0;
    uint32_t rage_bg       = 0;
    uint32_t total_this_frame = 0;
};
TagFrameStats last_frame_stats();

// Lazy init from first Present. Idempotent. Compiles PSWriteOne, creates
// R8 mask texture + RTV + SRV, and the swap-state objects (blend, DSS).
// Returns true if everything is ready after the call.
bool ensure_resources(ID3D11Device* dev, UINT width, UINT height);

// Recreate mask at new resolution. Call from ResizeBuffers hook.
void on_resize(ID3D11Device* dev, UINT width, UINT height);

void release_resources();

// Hot path. Call begin_tag → real Draw → end_tag to also fill the mask.
// begin_tag returns false if not ready (skip the tag pass).
// State saved+restored: PS slot, RTV[0..N]+DSV, BlendState, DepthStencilState.
bool begin_tag(ID3D11DeviceContext* ctx);
void end_tag  (ID3D11DeviceContext* ctx);

// Wipe the mask to 0. Called once per Present.
void clear_for_new_frame(ID3D11DeviceContext* ctx);

// SRV for sampling the mask in custom post-process (Phase 3b).
ID3D11ShaderResourceView* mask_srv();

// Stats.
uint64_t tagged_draws_total();

// ── Phase 3a debug visualizer (Shift+6) ─────────────────────────────────────
//
// Draws a 1/4-size grayscale preview of the UI mask into the bottom-right of
// the backbuffer, with a magenta border so the preview rectangle is visible
// even when the mask is empty.
//
// Toggled by polling Shift+6 once per frame (edge-detected). Disabled by
// default. Self-contained: compiles its own VS+PS at first toggle-on.

void poll_hotkeys();
bool visualizer_enabled();
void set_visualizer_enabled(bool on);

// Render the visualizer onto the swapchain's current backbuffer. Must be
// called BEFORE clear_for_new_frame() so the mask still holds this frame's
// tags. Backbuffer RTV is fetched on demand via IDXGISwapChain::GetBuffer.
void render_visualizer(ID3D11DeviceContext* ctx, IDXGISwapChain* sc,
                       UINT bb_width, UINT bb_height);

} // namespace mhfx::pipeline::stencil

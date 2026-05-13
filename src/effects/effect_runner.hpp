// effect_runner.hpp — Phase 3b post-process pipeline.
//
// Architecture:
//   - We run AT PRESENT TIME, after the game has finished drawing scene+UI.
//   - The backbuffer holds (scene + UI baked on top); the UI mask (R8) holds
//     1.0 where UI/NUI pixels live.
//   - Each pass: copy backbuffer → shadow_tex, sample (shadow_tex, mask),
//     write effect-applied or pass-through pixels back to the backbuffer.
//
// Why this works for "ReShade-like effects that don't affect UI":
//   - We only re-touch pixels whose mask < threshold.
//   - UI pixels are bit-exact preserved because we never write to them.
//   - Effects like color grading, vignette, sharpen, sepia, gamma ramp work
//     out of the box. Effects that need depth (SSAO, DoF, motion blur) need
//     a depth tap done earlier in the frame (Phase 4).
//
// Current effects (proof-of-concept):
//   - SEPIA tint, gated by Shift+7 toggle.
//
// Performance: one fullscreen pass + one CopyResource per enabled effect.
// At 1920x1080, ~0.3 ms/effect on a mid-range GPU.

#pragma once

#include <d3d11.h>
#include <dxgi.h>

#include <cstdint>
#include <string>

namespace mhfx::effects {

// Edge-detected hotkey poller. Call once per frame from on_frame().
//   Shift+7 → toggle sepia tint.
void poll_hotkeys();

bool  enabled();
void  set_enabled(bool on);

// Sepia intensity in [0, 1]. 0 = no effect, 1 = full sepia. Default 1.
float intensity();
void  set_intensity(float v);

// Diagnostic shader override:
//   0 = normal sepia
//   1 = force pure red (proves the fullscreen pass is being applied)
//   2 = greyscale mask preview (1 = UI tagged, 0 = scene)
//   3 = mask overlay (red = tagged, blue = untagged, green = scene tint)
int  debug_mode();
void set_debug_mode(int mode);

// ── Hot-reload (no FiveM restart needed for shader edits) ────────────────────

// Recompile the sepia PS from its on-disk source (or fallback inline) and
// atomically swap the live shader. Returns true on success. The error log
// (D3DCompile messages) is written into `out_error` so the menu can show it.
// Safe to call from the render thread.
bool reload_sepia_ps(std::string* out_error = nullptr);

// Per-frame poll: if auto-reload is enabled, checks the file mtime and
// triggers reload_sepia_ps() when the .hlsl file has been re-saved on disk.
// Cheap (one stat() call) — call once per frame from render().
void poll_auto_reload();

bool auto_reload_enabled();
void set_auto_reload_enabled(bool on);

// Last reload sequence number — bumped on every successful reload. The menu
// uses this to refresh its "last reload" timestamp display.
uint32_t reload_seq();

// ── BB-diff masking (no-tag UI preservation) ────────────────────────────────
//
// Strategy: keep a snapshot of the backbuffer captured *just before* the
// first UI draw of a frame fires. The sepia PS then samples both the live
// BB and the snapshot; pixels that differ between the two are UI-overlaid
// pixels and are kept verbatim, pixels that match are pure scene and get
// the sepia tint applied. This avoids fragile per-draw tagging entirely.
//
// `capture_scene_clean()` is idempotent for the current frame: only the
// first call per frame actually performs the CopyResource. Subsequent
// calls are cheap (one atomic load + early return).
void capture_scene_clean(ID3D11DeviceContext* ctx, IDXGISwapChain* sc);

// ── BB-resource tracking (used by the hooks layer for boundary detection) ──
//
// effect_runner owns the BB texture pointer because it already grabs it
// via swapchain->GetBuffer in ensure_per_res. The hooks layer compares
// rt0 resource pointers to this in the Draw* hot path to know when the
// game is rendering directly to the BB.
void           set_bb_resource_ptr(ID3D11Resource* ptr);
bool           is_bb_resource(ID3D11Resource* ptr);

// Notify the runner that a Draw call just completed with the BB as RT0.
// On the FIRST such call per frame the runner takes the scene-clean
// snapshot (the first BB draw is the post-FX composite blit, which is
// our most reliable "scene done, UI about to start" boundary).
void notify_bb_draw(ID3D11DeviceContext* ctx, IDXGISwapChain* sc);

// Reset the per-frame "snapshot already taken" flag. Call once at the END
// of every Present so the next frame starts clean.
void clear_for_new_frame();

// Drop the cached backbuffer RTV + shadow texture so they're recreated at
// the new resolution. Call from the ResizeBuffers hook.
void on_resize(UINT width, UINT height);

void release_resources();

// Render the active effect to the swapchain's backbuffer, sampling the UI
// mask exposed by mhfx::pipeline::stencil to leave UI pixels untouched.
// No-op when nothing is enabled.
void render(ID3D11DeviceContext* ctx, IDXGISwapChain* sc,
            UINT bb_width, UINT bb_height);

} // namespace mhfx::effects

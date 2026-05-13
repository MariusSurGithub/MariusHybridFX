// draw_killer.hpp -- experimental Draw-rejection toggle.
//
// Lets us *temporarily* drop every Draw* call whose currently-bound VS hash
// OR render-target signature matches one of a hard-coded "kill list". Used
// to validate hypotheses about which shaders produce which visual element.
//
// Hotkeys (polled with edge detection in vtPresent). All hotkeys require
// Shift to be held -- F-keys clash with FiveM/GTA bindings, so we use
// Shift+digit combos instead:
//   Shift+1 -- master toggle (OFF <-> all safe targets at once)
//   Shift+2 -- cycle to the NEXT single target (others temporarily off)
//   Shift+3 -- cycle to PREV single target
//   Shift+4 -- restore "all targets" mode
//   Shift+5 -- hot-reload targets from mhfx_killer.targets.txt
//
// Single-target cycling is essential because some hypotheses overlap: when
// killing several at once gets too aggressive we can pin one at a time and
// see exactly what disappears.
//
// IMPORTANT: this is a DIAGNOSTIC tool. Dropping Draw calls is destructive
// (engine state side-effects, depth writes etc.). Production masking will
// use the stencil pipeline instead. Here we want a *binary visual signal*:
// "did the NUI go away when I toggled this target?"

#pragma once

#include <cstdint>

namespace mhfx::core::draw_killer {

// Called from vtPresent each frame. Cost: a few GetAsyncKeyState calls and
// edge-detection state updates ~ 200 ns/frame.
void poll_hotkeys();

// Hot path: returns true if the (vs_hash, ps_hash, rt_sig) tuple is currently
// flagged for rejection. Caller (MHHooked_Draw*) should skip the real Draw if
// true.
//
// Each parameter is matched against the active target's filters; a zero in a
// filter field means "wildcard / don't care". A target needs at least one
// non-wildcard filter to actually match (otherwise it would kill every draw).
bool should_skip(uint64_t vs_hash, uint64_t ps_hash, uint64_t rt_sig);

} // namespace mhfx::core::draw_killer

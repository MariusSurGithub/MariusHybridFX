// frame_tracker.hpp — Phase 2: per-frame draw accumulator + phase state machine.
//
// Phase 2 surface:
//   - on_draw(vs_hash, kind): called from each VTHooked_Draw* detour. Records
//     a draw against its currently-bound VS hash, accumulating to per-hash
//     and per-kind counters in a hot map.
//   - on_present(): emits a top-N summary every N frames (1 s @60 fps), then
//     clears the accumulator. Called from VTHooked_Present.
//
// Phase enum is preserved for Phase 3 (phase classification heuristics will
// transition GBuffer → Lighting → PostFX → UI based on RT bindings).
//
// Threading: assumed render-thread-only (immediate context). If a deferred
// context starts feeding draws here in the future, we'll shard per-thread.

#pragma once

#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace mhfx::pipeline {

enum class Phase : uint8_t
{
    Unknown,
    GBuffer,
    Lighting,
    PostFX,
    UI,
    Present,
};

enum class DrawKind : uint8_t
{
    Draw                  = 0,
    DrawIndexed           = 1,
    DrawInstanced         = 2,
    DrawIndexedInstanced  = 3,
    Count                 = 4,
};

struct PerHashStats
{
    uint32_t total       = 0;
    uint32_t per_kind[static_cast<size_t>(DrawKind::Count)] = {};

    // Phase 2c: track every distinct render-target signature this VS was
    // bound to during the frame. Lets us auto-classify a hash as GBuffer /
    // Lighting / PostFX / UI based on the RTV dimensions+format it writes.
    // Encoded as: bits[0..15]=W bits[16..31]=H bits[32..39]=DXGI_FORMAT
    // bits[40..43]=numRTVs bit[44]=hasDSV  (see encode_rt in hooks.cpp).
    std::unordered_set<uint64_t> rt_sigs;

    // Phase 2d: every distinct pixel shader hash paired with this VS during
    // the frame. (VS, PS) combos are the strongest disambiguator for cases
    // where a generic full-screen-quad VS is reused by tonemap, FXAA, NUI...
    std::unordered_set<uint64_t> ps_hashes;
};

class FrameTracker
{
public:
    void on_present();                                      // dump+reset, then phase=Unknown
    void set_phase(Phase p)             { m_phase = p; }
    Phase phase() const                 { return m_phase; }

    // Hot path: record one draw against the currently-bound VS hash, PS
    // hash, and RT signature (encoded uint64). All three come from thread-
    // local state populated by VSSetShader / PSSetShader / OMSetRenderTargets
    // hooks. ps_hash may be 0 if no PS is bound (pre-rasterizer pass).
    void on_draw(uint64_t vs_hash, uint64_t ps_hash, uint64_t rt_sig, DrawKind kind);

    // Diagnostic snapshot.
    uint32_t total_draws_this_frame() const { return m_total_draws; }
    size_t   unique_hashes_this_frame() const { return m_per_hash.size(); }

private:
    // GTA V's renderer is multi-threaded: shadow pass, water pass, main pass,
    // post-FX etc. can each own their own thread. d3d11!Draw* is hooked at the
    // function prologue, so our detour fires on ALL of them concurrently.
    // A mutex around on_draw keeps the map consistent. Typical uncontended
    // lock is ~25 ns; at ~4 k draws/frame this costs ~0.1 ms/frame.
    mutable std::mutex                          m_mu;
    Phase                                       m_phase = Phase::Unknown;
    uint32_t                                    m_total_draws = 0;
    std::unordered_map<uint64_t, PerHashStats>  m_per_hash;
};

FrameTracker& tracker();

} // namespace mhfx::pipeline

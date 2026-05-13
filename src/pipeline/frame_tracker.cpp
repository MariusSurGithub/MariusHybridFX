#include "frame_tracker.hpp"
#include "vs_registry.hpp"
#include "ps_registry.hpp"
#include "../core/logger.hpp"
#include "../core/marker.hpp"

#include <algorithm>
#include <vector>

namespace mhfx::pipeline {

namespace {

// Dump a top-N summary every kDumpEveryNFrames presents (~5 s at 120 fps).
// Lower if you want denser data, higher if log size is a concern.
constexpr uint64_t kDumpEveryNFrames = 600;

// Used to skip the very first frame (state still settling, draw set is partial).
uint64_t g_present_count = 0;

const char* kind_short(DrawKind k)
{
    switch (k) {
        case DrawKind::Draw:                 return "D";
        case DrawKind::DrawIndexed:          return "DI";
        case DrawKind::DrawInstanced:        return "DInst";
        case DrawKind::DrawIndexedInstanced: return "DIInst";
        default:                             return "?";
    }
}

// Decoder for the RT signature encoded in hooks.cpp::encode_rt.
// Layout: bits[0..15]=W bits[16..31]=H bits[32..39]=DXGI_FORMAT
//         bits[40..43]=numRTVs bit[44]=hasDSV.
struct RTDecoded { uint32_t w, h, fmt, num; bool dsv; };
RTDecoded decode_rt(uint64_t s)
{
    return {
        static_cast<uint32_t>( s        & 0xFFFFu),
        static_cast<uint32_t>((s >> 16) & 0xFFFFu),
        static_cast<uint32_t>((s >> 32) & 0xFFu),
        static_cast<uint32_t>((s >> 40) & 0xFu),
        ((s >> 44) & 1u) != 0
    };
}

// Friendly name for the most common DXGI_FORMAT values we expect to see in
// GTA V's render pipeline. Anything else falls through to the numeric form.
const char* fmt_name(uint32_t f)
{
    switch (f) {
        case 10: return "R16G16B16A16F";   // HDR scene / GBuffer normals
        case 11: return "R16G16B16A16U";
        case 24: return "R10G10B10A2";
        case 26: return "R11G11B10F";      // HDR compact
        case 28: return "RGBA8";
        case 29: return "RGBA8_sRGB";
        case 41: return "R8";
        case 49: return "R32_TL";
        case 56: return "R32F";            // shadow maps
        case 87: return "BGRA8";           // back buffer
        case 91: return "BGRA8_sRGB";
        default: return nullptr;
    }
}

} // namespace

void FrameTracker::on_draw(uint64_t vs_hash, uint64_t ps_hash, uint64_t rt_sig, DrawKind kind)
{
    std::lock_guard<std::mutex> lk(m_mu);
    auto& s = m_per_hash[vs_hash];
    s.total++;
    s.per_kind[static_cast<size_t>(kind)]++;
    if (rt_sig  != 0) s.rt_sigs.insert(rt_sig);
    if (ps_hash != 0) s.ps_hashes.insert(ps_hash);
    m_total_draws++;
}

void FrameTracker::on_present()
{
    ++g_present_count;
    const bool is_dump_frame = (g_present_count % kDumpEveryNFrames == 0);

    // Only snapshot+clear on dump frames. Between dumps we keep accumulating
    // into m_per_hash so a single dump line reflects ~kDumpEveryNFrames worth
    // of rendering activity (otherwise we'd only see draws from the very
    // last present, which is 1/600 of the data — useless for NUI detection).
    if (!is_dump_frame) {
        // Phase is still useful per-frame even if we don't dump.
        std::lock_guard<std::mutex> lk(m_mu);
        m_phase = Phase::Unknown;
        return;
    }

    // Dump path: atomically move the accumulated state out, then format.
    uint32_t                                   total_draws = 0;
    std::unordered_map<uint64_t, PerHashStats> snapshot;
    {
        std::lock_guard<std::mutex> lk(m_mu);
        total_draws = m_total_draws;
        snapshot.swap(m_per_hash);
        m_total_draws = 0;
        m_phase = Phase::Unknown;
    }

    if (!snapshot.empty())
    {
        // Snapshot registry stats too — handy to see how many shaders we
        // have hashed via bytecode (post-hook) vs synthesised via pointer
        // fallback (pre-hook). High fallback count is normal for FiveM.
        vs::dump_to_file();

        // Pull active marker label, if any. Marker tags up to 5 dumps so the
        // post-hoc analyser can group them under the same scenario name.
        char marker_label[64] = {0};
        bool has_marker = mhfx::core::marker::consume_for_dump(marker_label, sizeof(marker_label));

        // Sort hashes by total draws, descending.
        std::vector<std::pair<uint64_t, PerHashStats>> v(snapshot.begin(), snapshot.end());
        std::sort(v.begin(), v.end(),
                  [](auto& a, auto& b) { return a.second.total > b.second.total; });

        if (has_marker) {
            mhfx::log::info("frame draw stats [MARK=%s]: total=%u uniqueVS=%zu",
                            marker_label, total_draws, v.size());
        } else {
            mhfx::log::info("frame draw stats: total=%u uniqueVS=%zu",
                            total_draws, v.size());
        }

        // Dump up to 64 hashes — with PS+RT pairs we get long-tail UI/NUI
        // shaders that previously fell off the list. Cost is cheap (~10 us).
        const size_t topN = (v.size() < 64) ? v.size() : 64;
        for (size_t i = 0; i < topN; ++i) {
            const auto& [hash, st] = v[i];
            mhfx::log::info("  #%zu  %016llx  total=%u  D=%u DI=%u DInst=%u DIInst=%u  RT=%zu PS=%zu",
                            i, static_cast<unsigned long long>(hash),
                            st.total,
                            st.per_kind[(size_t)DrawKind::Draw],
                            st.per_kind[(size_t)DrawKind::DrawIndexed],
                            st.per_kind[(size_t)DrawKind::DrawInstanced],
                            st.per_kind[(size_t)DrawKind::DrawIndexedInstanced],
                            st.rt_sigs.size(),
                            st.ps_hashes.size());
            // Spell out each unique RT this VS wrote to. At most ~5 lines per
            // hash; if a shader is reused across many passes (e.g. shadow VS)
            // we cap to the first 6 to keep logs readable.
            size_t rt_printed = 0;
            for (uint64_t rs : st.rt_sigs) {
                if (rt_printed++ >= 6) {
                    mhfx::log::info("      ... +%zu more RTs", st.rt_sigs.size() - 6);
                    break;
                }
                auto d = decode_rt(rs);
                const char* fn = fmt_name(d.fmt);
                if (fn) {
                    mhfx::log::info("      RT %ux%u %s  numRT=%u DSV=%d",
                                    d.w, d.h, fn, d.num, d.dsv ? 1 : 0);
                } else {
                    mhfx::log::info("      RT %ux%u fmt=%u  numRT=%u DSV=%d",
                                    d.w, d.h, d.fmt, d.num, d.dsv ? 1 : 0);
                }
            }
            // Up to 4 paired pixel shaders. (VS,PS) combos disambiguate
            // generic full-screen-quad VS from tonemap/FXAA/NUI sharers.
            size_t ps_printed = 0;
            for (uint64_t ph : st.ps_hashes) {
                if (ps_printed++ >= 4) {
                    mhfx::log::info("      ... +%zu more PS", st.ps_hashes.size() - 4);
                    break;
                }
                mhfx::log::info("      PS %016llx",
                                static_cast<unsigned long long>(ph));
            }
        }
    }
}

FrameTracker& tracker()
{
    // Single global instance. Phase 3 may shard per-thread if deferred contexts
    // become a real concern; for now GTA V hits the immediate context only.
    static FrameTracker t;
    return t;
}

} // namespace mhfx::pipeline

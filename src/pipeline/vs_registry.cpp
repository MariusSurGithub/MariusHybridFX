// vs_registry.cpp — Phase 2: hash every vertex shader the game ever creates.
//
// Why FNV-1a / why 64 bits:
//   - FNV-1a is branch-free, ~1 cycle per byte, no tables, ideal for ~1-5 KB
//     DXBC bytecode. Per-shader cost ~1-5 µs, run once at compile time.
//   - 64 bits is plenty: GTA V has ~10³-10⁴ unique VS bytecodes; collision
//     probability ~ 2.7×10⁻¹⁶ — effectively zero.
//
// Threading model:
//   - on_create runs on whichever thread calls ID3D11Device::CreateVertexShader
//     (typically the loader/streaming thread). Lock for write.
//   - hash_of runs on the render thread, called once per VSSetShader. Hot path,
//     so a shared_lock (read) makes contention near zero in practice.
//   - on_release runs from a release hook (not implemented yet) or never.
//     Leaking entries here is fine: ~10⁴ × 16 B = 160 KB, negligible.

#include "vs_registry.hpp"
#include "../core/logger.hpp"

#include <unordered_map>
#include <shared_mutex>
#include <atomic>
#include <cstdint>

namespace mhfx::pipeline::vs {

namespace {

constexpr uint64_t kFNV_OFFSET = 0xcbf29ce484222325ULL;
constexpr uint64_t kFNV_PRIME  = 0x100000001b3ULL;

uint64_t fnv1a64(const void* data, size_t len) noexcept
{
    const uint8_t* p = static_cast<const uint8_t*>(data);
    uint64_t h = kFNV_OFFSET;
    for (size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= kFNV_PRIME;
    }
    return h;
}

std::shared_mutex                                   g_mu;
std::unordered_map<ID3D11VertexShader*, uint64_t>   g_map;
std::atomic<uint64_t>                               g_compiled_count { 0 };
std::atomic<uint64_t>                               g_ptr_fallback_count { 0 };

// Hashes synthesised from raw pointer values get bit 63 set, so dumps can
// distinguish a real bytecode hash from a pre-hook fallback at a glance.
constexpr uint64_t kPtrFallbackBit = 0x8000000000000000ULL;

} // namespace

void on_create(ID3D11VertexShader* shader, const void* bytecode, size_t length)
{
    if (!shader || !bytecode || length == 0) return;

    const uint64_t h = fnv1a64(bytecode, length);
    {
        std::unique_lock lk(g_mu);
        g_map[shader] = h;
    }

    const uint64_t n = g_compiled_count.fetch_add(1, std::memory_order_relaxed) + 1;
    // Verbose for the first few shaders, then sparse heartbeat. Avoids log spam
    // during streaming-heavy moments (entering a new district = ~50 new VS).
    if (n <= 8 || (n % 256) == 0) {
        mhfx::log::info("VS compiled #%llu: shader=%p hash=%016llx len=%zu",
                        static_cast<unsigned long long>(n), shader,
                        static_cast<unsigned long long>(h), length);
    }
}

void on_release(ID3D11VertexShader* shader)
{
    if (!shader) return;
    std::unique_lock lk(g_mu);
    g_map.erase(shader);
}

uint64_t hash_of(ID3D11VertexShader* shader)
{
    if (!shader) return 0;

    // Fast path: shader is in the registry (compiled with our hook attached).
    {
        std::shared_lock lk(g_mu);
        auto it = g_map.find(shader);
        if (it != g_map.end()) return it->second;
    }

    // Slow path: pointer-fallback. The shader was compiled BEFORE our hook
    // attached (FiveM core / NUI shaders are typically loaded at process
    // startup, before our DLL bootstrap finishes). We synthesise a stable
    // 64-bit hash from the pointer value so that each pre-hook shader gets
    // its OWN bucket in the tracker dump instead of all collapsing to
    // hash=0. Bit 63 is forced to 1 to flag it visually as fallback.
    //
    // Quality note: the pointer is process-stable (D3D11 doesn't relocate
    // shader objects), so the hash is deterministic for the lifetime of
    // this run. Across runs the address differs, but that's fine — we use
    // these only for diagnostics, not for cross-run identification.
    const uint64_t h = fnv1a64(&shader, sizeof(shader)) | kPtrFallbackBit;
    {
        std::unique_lock lk(g_mu);
        // Re-check: another thread may have inserted while we waited.
        auto it = g_map.find(shader);
        if (it != g_map.end()) return it->second;
        g_map[shader] = h;
    }
    g_ptr_fallback_count.fetch_add(1, std::memory_order_relaxed);
    return h;
}

void dump_to_file()
{
    // Full F10-triggered dump lands in Phase 3 (with a separate textfile per
    // run). For now, we just log the registry size as a sanity check.
    std::shared_lock lk(g_mu);
    mhfx::log::info("vs::dump_to_file: %zu shaders registered, %llu compiled, %llu ptr-fallback",
                    g_map.size(),
                    static_cast<unsigned long long>(g_compiled_count.load()),
                    static_cast<unsigned long long>(g_ptr_fallback_count.load()));
}

uint64_t registered_count()
{
    std::shared_lock lk(g_mu);
    return static_cast<uint64_t>(g_map.size());
}

} // namespace mhfx::pipeline::vs

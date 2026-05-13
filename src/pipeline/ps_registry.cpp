// ps_registry.cpp — pixel shader hash registry, mirror of vs_registry.cpp.
// See vs_registry.cpp for the threading model and FNV-1a rationale, both of
// which apply identically here.

#include "ps_registry.hpp"
#include "../core/logger.hpp"

#include <unordered_map>
#include <shared_mutex>
#include <atomic>
#include <cstdint>

namespace mhfx::pipeline::ps {

namespace {

constexpr uint64_t kFNV_OFFSET     = 0xcbf29ce484222325ULL;
constexpr uint64_t kFNV_PRIME      = 0x100000001b3ULL;
constexpr uint64_t kPtrFallbackBit = 0x8000000000000000ULL;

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
std::unordered_map<ID3D11PixelShader*, uint64_t>    g_map;
std::atomic<uint64_t>                               g_compiled_count     { 0 };
std::atomic<uint64_t>                               g_ptr_fallback_count { 0 };

} // namespace

void on_create(ID3D11PixelShader* shader, const void* bytecode, size_t length)
{
    if (!shader || !bytecode || length == 0) return;

    const uint64_t h = fnv1a64(bytecode, length);
    {
        std::unique_lock lk(g_mu);
        g_map[shader] = h;
    }

    const uint64_t n = g_compiled_count.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 8 || (n % 256) == 0) {
        mhfx::log::info("PS compiled #%llu: shader=%p hash=%016llx len=%zu",
                        static_cast<unsigned long long>(n), shader,
                        static_cast<unsigned long long>(h), length);
    }
}

void on_release(ID3D11PixelShader* shader)
{
    if (!shader) return;
    std::unique_lock lk(g_mu);
    g_map.erase(shader);
}

uint64_t hash_of(ID3D11PixelShader* shader)
{
    if (!shader) return 0;

    {
        std::shared_lock lk(g_mu);
        auto it = g_map.find(shader);
        if (it != g_map.end()) return it->second;
    }

    // Pointer-fallback for pre-hook shaders. Same rationale as vs_registry.
    const uint64_t h = fnv1a64(&shader, sizeof(shader)) | kPtrFallbackBit;
    {
        std::unique_lock lk(g_mu);
        auto it = g_map.find(shader);
        if (it != g_map.end()) return it->second;
        g_map[shader] = h;
    }
    g_ptr_fallback_count.fetch_add(1, std::memory_order_relaxed);
    return h;
}

uint64_t registered_count()
{
    std::shared_lock lk(g_mu);
    return static_cast<uint64_t>(g_map.size());
}

} // namespace mhfx::pipeline::ps

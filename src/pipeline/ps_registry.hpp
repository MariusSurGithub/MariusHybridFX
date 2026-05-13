// ps_registry.hpp — symmetric to vs_registry.hpp but for pixel shaders.
// Pairing (VS hash, PS hash) gives a far stronger draw signature than VS
// alone, which is essential when a single VS is reused across very
// different visual passes (e.g. a generic full-screen-quad VS shared by
// tonemap, FXAA, and NUI compositing).

#pragma once

#include <d3d11.h>
#include <cstdint>

namespace mhfx::pipeline::ps {

// Record the (pShader, bytecode, length) tuple from CreatePixelShader.
void on_create(ID3D11PixelShader* shader, const void* bytecode, size_t length);

// Forget the entry on Release (not currently wired; intentionally leak-safe).
void on_release(ID3D11PixelShader* shader);

// Look up the hash. Falls back to a pointer-derived hash for shaders
// compiled before our hook attached, with bit 63 set so the dump can tell
// which path produced it.
uint64_t hash_of(ID3D11PixelShader* shader);

// Diagnostic counters.
uint64_t registered_count();

} // namespace mhfx::pipeline::ps

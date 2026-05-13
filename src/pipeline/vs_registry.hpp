// vs_registry.hpp — maps every ID3D11VertexShader* the game ever creates to
// a 64-bit hash of its DXBC bytecode, captured in the CreateVertexShader hook.
// Used by frame_tracker to classify draws (UI shaders ⇒ stencil tag).

#pragma once

#include <d3d11.h>
#include <cstdint>

namespace mhfx::pipeline::vs {

// Record a (pShader, bytecode, bytecode_len) tuple. Called from CreateVertexShader hook.
void on_create(ID3D11VertexShader* shader, const void* bytecode, size_t length);

// Forget the entry when the game releases the shader.
void on_release(ID3D11VertexShader* shader);

// Look up a hash. Returns 0 if unknown.
uint64_t hash_of(ID3D11VertexShader* shader);

// Dump every (hash → ptr) pair to %LOCALAPPDATA%\FiveM\FiveM.app\plugins\hfx_vs_dump.txt.
// Triggered by F10 in learn mode.
void dump_to_file();

// How many shaders are currently registered (live).
uint64_t registered_count();

} // namespace mhfx::pipeline::vs

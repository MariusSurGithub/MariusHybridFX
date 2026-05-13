// dxgi_proxy.hpp — our DLL is deployed as "dxgi.dll" into FiveM's plugins
// folder; FiveM's loader imports it in place of the system one. We therefore
// must re-export every dxgi.dll symbol the game might import and forward it
// to the real system dxgi.dll.
//
// The exported stubs themselves live at file scope in dxgi_proxy.cpp; this
// header only exposes the init/shutdown entrypoints used by dllmain.

#pragma once

namespace mhfx::core::dxgi_proxy {

// Load C:\Windows\System32\dxgi.dll (bypassing our own module because we
// LoadLibrary with a fully-qualified path) and resolve every forwarded export.
// Must be called from DllMain BEFORE the bootstrap thread, because the game
// may call CreateDXGIFactory* before our hook code has had a chance to run.
bool initialize();

// Called from DLL_PROCESS_DETACH; intentionally does NOT FreeLibrary because
// at detach time Windows is already tearing modules down.
void shutdown();

} // namespace mhfx::core::dxgi_proxy

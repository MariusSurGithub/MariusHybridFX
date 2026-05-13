// hooks.cpp — Phase 1: hook IDXGISwapChain::Present and ResizeBuffers via MinHook.
//
// First-call init: from inside the Present detour we lazily extract the
// ID3D11Device + immediate context from the actual game swapchain (more
// reliable than relying on the dummy device we created during probing).
// We then refresh the cached backbuffer size/format on every ResizeBuffers.

#include "hooks.hpp"
#include "logger.hpp"
#include "device_state.hpp"
#include "vtable_probe.hpp"
#include "../pipeline/vs_registry.hpp"
#include "../pipeline/ps_registry.hpp"
#include "../pipeline/frame_tracker.hpp"
#include "../pipeline/stencil_mask.hpp"
#include "../effects/effect_runner.hpp"
#include "marker.hpp"
#include "draw_killer.hpp"
#include "menu.hpp"

#include <windows.h>
#include <d3d11.h>
#include <d3d11_1.h>     // ID3D11DeviceContext1 for extended vtable hook
#include <dxgi.h>
#include <dxgi1_2.h>     // IDXGISwapChain1 for vtable hook
#include <MinHook.h>

#include <atomic>
#include <mutex>

namespace mhfx::core::hooks {

namespace {

// ── Function-pointer typedefs for our hook targets ──────────────────────────

using Present_t = HRESULT (STDMETHODCALLTYPE*)(
    IDXGISwapChain* self, UINT SyncInterval, UINT Flags);

using ResizeBuffers_t = HRESULT (STDMETHODCALLTYPE*)(
    IDXGISwapChain* self, UINT BufferCount, UINT Width, UINT Height,
    DXGI_FORMAT NewFormat, UINT SwapChainFlags);

// IDXGISwapChain1::Present1 — same shape as Present plus a presentation
// parameters pointer. We only forward the call, never read the parameters.
struct DXGI_PRESENT_PARAMETERS_fwd; // opaque to us
using Present1_t = HRESULT (STDMETHODCALLTYPE*)(
    IDXGISwapChain* self, UINT SyncInterval, UINT PresentFlags,
    const DXGI_PRESENT_PARAMETERS_fwd* pPresentParameters);

// Phase 2 — Device + Context typedefs.
using CreateVertexShader_t = HRESULT (STDMETHODCALLTYPE*)(
    ID3D11Device* self, const void* pShaderBytecode, SIZE_T BytecodeLength,
    ID3D11ClassLinkage* pClassLinkage, ID3D11VertexShader** ppVertexShader);

using VSSetShader_t = void (STDMETHODCALLTYPE*)(
    ID3D11DeviceContext* self, ID3D11VertexShader* pVertexShader,
    ID3D11ClassLinkage* const* ppClassInstances, UINT NumClassInstances);

using Draw_t = void (STDMETHODCALLTYPE*)(
    ID3D11DeviceContext* self, UINT VertexCount, UINT StartVertexLocation);

using DrawIndexed_t = void (STDMETHODCALLTYPE*)(
    ID3D11DeviceContext* self, UINT IndexCount, UINT StartIndexLocation, INT BaseVertexLocation);

using DrawInstanced_t = void (STDMETHODCALLTYPE*)(
    ID3D11DeviceContext* self, UINT VertexCountPerInstance, UINT InstanceCount,
    UINT StartVertexLocation, UINT StartInstanceLocation);

using DrawIndexedInstanced_t = void (STDMETHODCALLTYPE*)(
    ID3D11DeviceContext* self, UINT IndexCountPerInstance, UINT InstanceCount,
    UINT StartIndexLocation, INT BaseVertexLocation, UINT StartInstanceLocation);

// Phase 2c — render-target binding observer.
using OMSetRenderTargets_t = void (STDMETHODCALLTYPE*)(
    ID3D11DeviceContext* self, UINT NumViews,
    ID3D11RenderTargetView* const* ppRenderTargetViews,
    ID3D11DepthStencilView* pDepthStencilView);

// OMSetRenderTargetsAndUnorderedAccessViews — same observation but covers
// the UAV path some engines use for compute-blended UI.
using OMSetRTAndUAVs_t = void (STDMETHODCALLTYPE*)(
    ID3D11DeviceContext* self, UINT NumRTVs,
    ID3D11RenderTargetView* const* ppRTVs,
    ID3D11DepthStencilView* pDSV,
    UINT UAVStartSlot, UINT NumUAVs,
    ID3D11UnorderedAccessView* const* ppUAVs,
    const UINT* pUAVInitialCounts);

// Phase 2d — pixel shader registry hooks (mirror VS path).
using CreatePixelShader_t = HRESULT (STDMETHODCALLTYPE*)(
    ID3D11Device* self, const void* pShaderBytecode, SIZE_T BytecodeLength,
    ID3D11ClassLinkage* pClassLinkage, ID3D11PixelShader** ppPixelShader);

using PSSetShader_t = void (STDMETHODCALLTYPE*)(
    ID3D11DeviceContext* self, ID3D11PixelShader* pPixelShader,
    ID3D11ClassLinkage* const* ppClassInstances, UINT NumClassInstances);

// ── Trampolines populated by MinHook (prologue hook) ────────────────────────

Present_t       g_orig_present       = nullptr;
Present1_t      g_orig_present1      = nullptr;
ResizeBuffers_t g_orig_resize        = nullptr;

// ── Trampolines populated by VTable hook (defends against FiveM/NUI hooks) ──
//
// FiveM patches IDXGISwapChain::Present during its renderer init to inject
// the CEF/NUI overlay. That patch happens AFTER ours and clobbers our JMP,
// leaving us with a dangling trampoline. The vtable swap bypasses any
// prologue patching because we substitute the function pointer the COM
// dispatcher loads, not the bytes inside the function.

Present_t       g_vt_orig_present    = nullptr;
Present1_t      g_vt_orig_present1   = nullptr;
ResizeBuffers_t g_vt_orig_resize     = nullptr;
IDXGISwapChain* g_hooked_swapchain   = nullptr;
std::once_flag  g_vt_install_flag;

// ── Phase 2 trampolines (Device + Context vtable hooks) ─────────────────────

CreateVertexShader_t    g_vt_orig_create_vs       = nullptr;
VSSetShader_t           g_vt_orig_vs_set          = nullptr;
Draw_t                  g_vt_orig_draw            = nullptr;
DrawIndexed_t           g_vt_orig_draw_indexed    = nullptr;
DrawInstanced_t         g_vt_orig_draw_inst       = nullptr;
DrawIndexedInstanced_t  g_vt_orig_draw_idx_inst   = nullptr;

// ── Phase 2b trampolines (MinHook prologue hooks on d3d11!Draw*) ────────────
//
// FiveM wins the vtable race for slots [12/13/20/21] on every frame, so we
// abandon the vtable race for Draw*. Instead we hook the PROLOGUE of the
// real d3d11.dll Draw functions — those addresses never change and every
// dispatch ultimately lands there, regardless of which vtable slot was used.
// VSSetShader stays on the vtable path (slot 11 survives fine).

Draw_t                  g_mh_orig_draw            = nullptr;
DrawIndexed_t           g_mh_orig_draw_indexed    = nullptr;
DrawInstanced_t         g_mh_orig_draw_inst       = nullptr;
DrawIndexedInstanced_t  g_mh_orig_draw_idx_inst   = nullptr;
OMSetRenderTargets_t    g_vt_orig_omset_rt        = nullptr;  // captured from vt[33]
OMSetRenderTargets_t    g_mh_orig_omset_rt        = nullptr;  // MinHook trampoline
OMSetRTAndUAVs_t        g_vt_orig_omset_rt_uav    = nullptr;  // captured from vt[34]
OMSetRTAndUAVs_t        g_mh_orig_omset_rt_uav    = nullptr;

// Phase 2d — PS path. Hooked via vtable swap; not currently observed to be
// clobbered by FiveM (only Draw* slots are). If we see clobbering later we'll
// extend the self-heal watcher to slot 9.
CreatePixelShader_t     g_vt_orig_create_ps       = nullptr;  // device vt[15]
PSSetShader_t           g_vt_orig_ps_set          = nullptr;  // ctx vt[9]

// Pack RT info into a 64-bit signature for cheap deduplication in the tracker.
// Layout (must mirror frame_tracker.cpp::decode_rt):
//   bits[0..15]  = width  (px)
//   bits[16..31] = height (px)
//   bits[32..39] = DXGI_FORMAT (low 8 bits)
//   bits[40..43] = numRTVs
//   bit [44]     = hasDSV
inline uint64_t encode_rt(UINT w, UINT h, UINT fmt, UINT num_rtvs, bool has_dsv) {
    return  (static_cast<uint64_t>(w & 0xFFFFu))
         | (static_cast<uint64_t>(h & 0xFFFFu) << 16)
         | (static_cast<uint64_t>(fmt & 0xFFu) << 32)
         | (static_cast<uint64_t>(num_rtvs & 0xFu) << 40)
         | (static_cast<uint64_t>(has_dsv ? 1u : 0u) << 44);
}

// Currently-bound VS hash for the calling thread. Each deferred context (if
// the game uses any) keeps its own copy thanks to thread_local.
thread_local uint64_t   tl_current_vs_hash = 0;

// Currently-bound RT signature for the calling thread. Updated by
// MHHooked_OMSetRenderTargets, read by every Draw* detour. Encoded uint64
// (see encode_rt above). 0 = unknown / no RT bound.
thread_local uint64_t   tl_current_rt_sig  = 0;
// True when the most recent OMSetRenderTargets bound the swapchain BB as
// RT slot 0. Used by the BB-diff snapshot trigger in the Draw* hot path.
thread_local bool       tl_current_rt0_is_bb = false;

// Currently-bound PS hash for the calling thread (Phase 2d).
thread_local uint64_t   tl_current_ps_hash = 0;

// ── Phase 2 diagnostic counters ─────────────────────────────────────────────
// These tell us whether our context vtable detours are actually being called.
// If they stay at zero, the game is dispatching through a different vtable
// (typically ID3D11DeviceContext1's, which Microsoft's runtime gives its own
// dedicated vtable to despite the interface being a simple subclass).

std::atomic<uint64_t>   g_dbg_vssetshader_calls  { 0 };
std::atomic<uint64_t>   g_dbg_draw_calls         { 0 };
std::atomic<uint64_t>   g_dbg_draw_indexed_calls { 0 };
std::atomic<uint64_t>   g_dbg_draw_inst_calls    { 0 };
std::atomic<uint64_t>   g_dbg_draw_idx_inst_calls{ 0 };
std::atomic<uint64_t>   g_dbg_omset_rt_calls     { 0 };
std::atomic<uint64_t>   g_dbg_omset_rt_uav_calls { 0 };
std::atomic<uint64_t>   g_dbg_pssetshader_calls  { 0 };

bool            g_initialised        = false;
std::once_flag  g_state_init_flag;

// ── Lazy state init, runs once on the first Present call we intercept ───────

void initialise_state_from_swapchain(IDXGISwapChain* sc)
{
    auto& s = mhfx::core::state();

    ID3D11Device* dev = nullptr;
    HRESULT hr = sc->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&dev));
    if (FAILED(hr) || !dev) {
        mhfx::log::error("Present(first): GetDevice hr=0x%08lX", hr);
        return;
    }

    ID3D11DeviceContext* ctx = nullptr;
    dev->GetImmediateContext(&ctx);
    if (!ctx) {
        mhfx::log::error("Present(first): GetImmediateContext returned null");
        dev->Release();
        return;
    }

    DXGI_SWAP_CHAIN_DESC d = {};
    sc->GetDesc(&d);

    s.device         = dev;          // raw ptr; we Release() the AddRef below
    s.immediate_ctx  = ctx;
    s.swapchain      = sc;
    s.width          = d.BufferDesc.Width;
    s.height         = d.BufferDesc.Height;
    s.bb_format      = d.BufferDesc.Format;

    // We don't want to own a refcount on the game's objects (lifetime cycles).
    // The game keeps them alive far past our DLL, so releasing the extra
    // AddRef from GetDevice/GetImmediateContext is safe.
    dev->Release();
    ctx->Release();

    mhfx::log::info("first Present: device=%p ctx=%p sc=%p %ux%u fmt=%u hwnd=%p",
                    s.device, s.immediate_ctx, s.swapchain,
                    s.width, s.height, static_cast<unsigned>(s.bb_format),
                    d.OutputWindow);
}

// ── Detours ──────────────────────────────────────────────────────────────────

// Track which entry point the game actually uses, so we can stop spamming
// after enough samples. Diagnostic only — removed in later phases.
std::atomic<uint64_t> g_present_calls  { 0 };
std::atomic<uint64_t> g_present1_calls { 0 };

void on_frame(IDXGISwapChain* self, const char* via)
{
    std::call_once(g_state_init_flag, initialise_state_from_swapchain, self);

    auto& s = mhfx::core::state();
    uint64_t f = s.frame.fetch_add(1, std::memory_order_relaxed) + 1;

    // Verbose for the first 5 frames so we can see which path the game actually
    // takes; afterwards switch to one heartbeat every 600 frames (~10 s).
    if (f <= 5 || (f % 600) == 0) {
        mhfx::log::info("frame #%llu via %s (%ux%u, fmt=%u) | P=%llu P1=%llu | "
                        "VSSet=%llu PSSet=%llu Draw=%llu DI=%llu DInst=%llu DIInst=%llu "
                        "OMRT=%llu OMRTU=%llu | uiTag=%llu mask=%s",
                        static_cast<unsigned long long>(f), via,
                        s.width, s.height, static_cast<unsigned>(s.bb_format),
                        static_cast<unsigned long long>(g_present_calls.load()),
                        static_cast<unsigned long long>(g_present1_calls.load()),
                        static_cast<unsigned long long>(g_dbg_vssetshader_calls.load()),
                        static_cast<unsigned long long>(g_dbg_pssetshader_calls.load()),
                        static_cast<unsigned long long>(g_dbg_draw_calls.load()),
                        static_cast<unsigned long long>(g_dbg_draw_indexed_calls.load()),
                        static_cast<unsigned long long>(g_dbg_draw_inst_calls.load()),
                        static_cast<unsigned long long>(g_dbg_draw_idx_inst_calls.load()),
                        static_cast<unsigned long long>(g_dbg_omset_rt_calls.load()),
                        static_cast<unsigned long long>(g_dbg_omset_rt_uav_calls.load()),
                        static_cast<unsigned long long>(mhfx::pipeline::stencil::tagged_draws_total()),
                        mhfx::pipeline::stencil::ready() ? "ready" : "off");
    }

    // Drain any pending test-state marker the user dropped in plugins\mhfx_marker.txt.
    // Internally rate-limited (one stat() per ~60 frames) so this is essentially free.
    mhfx::core::marker::poll();

    // Poll F11 with edge detection so the user can toggle the draw-killer
    // experiment without leaving the game. ~100 ns/frame.
    mhfx::core::draw_killer::poll_hotkeys();

    // Shift+6 toggles the UI-mask visualizer (debug preview in BR corner).
    mhfx::pipeline::stencil::poll_hotkeys();

    // Shift+7 toggles the sepia-tint post-process (UI-masked).
    mhfx::effects::poll_hotkeys();

    // Watch the sepia .hlsl file for on-disk edits (no FiveM restart needed).
    mhfx::effects::poll_auto_reload();

    // INSERT toggles the in-game overlay menu (ImGui).
    mhfx::core::menu::poll_hotkeys();

    // Phase 3a: ensure UI mask resources are ready. Cleared after the
    // visualizer has drawn this frame's mask in VTHooked_Present below.
    if (s.is_ready()) {
        mhfx::pipeline::stencil::ensure_resources(s.device, s.width, s.height);
        // Phase 3c: lazy-init the ImGui overlay (idempotent, ~once).
        mhfx::core::menu::ensure_init(s.device, s.immediate_ctx, s.swapchain);
    }
}

// ── VTable detours (entered via vtable[8/13/22] slot swap, see below) ───────

void install_vtable_hooks(IDXGISwapChain* sc);
void heal_ctx_vtable_if_clobbered(ID3D11DeviceContext* ctx);

HRESULT STDMETHODCALLTYPE VTHooked_Present(IDXGISwapChain* self, UINT SyncInterval, UINT Flags)
{
    g_present_calls.fetch_add(1, std::memory_order_relaxed);
    on_frame(self, "vtPresent");
    // Cheap per-frame self-heal: FiveM's overlay periodically restores ctx
    // vtable slots (Draw in particular) to their original d3d11.dll values.
    // We re-install our detours without disturbing the captured trampoline.
    heal_ctx_vtable_if_clobbered(mhfx::core::state().immediate_ctx);
    // Frame-end hook: dump stats periodically and reset accumulator. Must
    // run BEFORE the real Present so its stats reflect the frame we just built.
    mhfx::pipeline::tracker().on_present();
    // Phase 3b: post-process effect (samples mask, skips UI pixels).
    // Phase 3a: visualizer (debug preview).
    // Phase 3c: overlay menu (always on top).
    // Then clear the mask so next frame starts blank.
    {
        auto& s = mhfx::core::state();
        if (s.is_ready()) {
            mhfx::effects::render(s.immediate_ctx, self, s.width, s.height);
            mhfx::pipeline::stencil::render_visualizer(
                s.immediate_ctx, self, s.width, s.height);
            mhfx::core::menu::render(s.immediate_ctx, self, s.width, s.height);
            mhfx::pipeline::stencil::clear_for_new_frame(s.immediate_ctx);
            mhfx::effects::clear_for_new_frame();
        }
    }
    return g_vt_orig_present(self, SyncInterval, Flags);
}

HRESULT STDMETHODCALLTYPE VTHooked_Present1(IDXGISwapChain* self, UINT SyncInterval, UINT PresentFlags,
                                            const DXGI_PRESENT_PARAMETERS_fwd* pPresentParameters)
{
    g_present1_calls.fetch_add(1, std::memory_order_relaxed);
    on_frame(self, "vtPresent1");
    heal_ctx_vtable_if_clobbered(mhfx::core::state().immediate_ctx);
    mhfx::pipeline::tracker().on_present();
    {
        auto& s = mhfx::core::state();
        if (s.is_ready()) {
            mhfx::effects::render(s.immediate_ctx, self, s.width, s.height);
            mhfx::pipeline::stencil::render_visualizer(
                s.immediate_ctx, self, s.width, s.height);
            mhfx::core::menu::render(s.immediate_ctx, self, s.width, s.height);
            mhfx::pipeline::stencil::clear_for_new_frame(s.immediate_ctx);
            mhfx::effects::clear_for_new_frame();
        }
    }
    return g_vt_orig_present1(self, SyncInterval, PresentFlags, pPresentParameters);
}

HRESULT STDMETHODCALLTYPE VTHooked_ResizeBuffers(IDXGISwapChain* self,
                                                 UINT BufferCount, UINT Width, UINT Height,
                                                 DXGI_FORMAT NewFormat, UINT SwapChainFlags)
{
    HRESULT hr = g_vt_orig_resize(self, BufferCount, Width, Height, NewFormat, SwapChainFlags);
    if (SUCCEEDED(hr)) {
        DXGI_SWAP_CHAIN_DESC d = {};
        if (SUCCEEDED(self->GetDesc(&d))) {
            auto& s = mhfx::core::state();
            s.width     = d.BufferDesc.Width;
            s.height    = d.BufferDesc.Height;
            s.bb_format = d.BufferDesc.Format;
            mhfx::log::info("vtResizeBuffers: %ux%u fmt=%u",
                            s.width, s.height, static_cast<unsigned>(s.bb_format));
            // Phase 3a: re-create UI mask at new resolution.
            if (s.device) {
                mhfx::pipeline::stencil::on_resize(s.device, s.width, s.height);
            }
            // Phase 3b: drop cached BB RTV + shadow tex; recreated next render().
            mhfx::effects::on_resize(s.width, s.height);
            // Phase 3c: drop the menu's cached BB RTV.
            mhfx::core::menu::on_resize(s.width, s.height);
        }
    }
    return hr;
}

// ── Phase 2: Device + Context vtable detours ────────────────────────────────
//
// All ID3D11Device instances in a process share a single static vtable; same
// for ID3D11DeviceContext. So one VirtualProtect+swap covers the immediate
// context AND every deferred context the game might create later.

HRESULT STDMETHODCALLTYPE VTHooked_CreateVertexShader(
    ID3D11Device* self, const void* pShaderBytecode, SIZE_T BytecodeLength,
    ID3D11ClassLinkage* pClassLinkage, ID3D11VertexShader** ppVertexShader)
{
    HRESULT hr = g_vt_orig_create_vs(self, pShaderBytecode, BytecodeLength,
                                     pClassLinkage, ppVertexShader);
    if (SUCCEEDED(hr) && ppVertexShader && *ppVertexShader) {
        mhfx::pipeline::vs::on_create(*ppVertexShader, pShaderBytecode,
                                      static_cast<size_t>(BytecodeLength));
    }
    return hr;
}

void STDMETHODCALLTYPE VTHooked_VSSetShader(
    ID3D11DeviceContext* self, ID3D11VertexShader* pVertexShader,
    ID3D11ClassLinkage* const* ppClassInstances, UINT NumClassInstances)
{
    g_dbg_vssetshader_calls.fetch_add(1, std::memory_order_relaxed);
    // Lookup is a single shared_lock + map read; ~30 ns. Fits well under our
    // 0.2 ms/frame budget even at 3000 VSSetShader calls per frame.
    tl_current_vs_hash = mhfx::pipeline::vs::hash_of(pVertexShader);
    g_vt_orig_vs_set(self, pVertexShader, ppClassInstances, NumClassInstances);
}

HRESULT STDMETHODCALLTYPE VTHooked_CreatePixelShader(
    ID3D11Device* self, const void* pShaderBytecode, SIZE_T BytecodeLength,
    ID3D11ClassLinkage* pClassLinkage, ID3D11PixelShader** ppPixelShader)
{
    HRESULT hr = g_vt_orig_create_ps(self, pShaderBytecode, BytecodeLength,
                                     pClassLinkage, ppPixelShader);
    if (SUCCEEDED(hr) && ppPixelShader && *ppPixelShader) {
        mhfx::pipeline::ps::on_create(*ppPixelShader, pShaderBytecode,
                                      static_cast<size_t>(BytecodeLength));
    }
    return hr;
}

void STDMETHODCALLTYPE VTHooked_PSSetShader(
    ID3D11DeviceContext* self, ID3D11PixelShader* pPixelShader,
    ID3D11ClassLinkage* const* ppClassInstances, UINT NumClassInstances)
{
    g_dbg_pssetshader_calls.fetch_add(1, std::memory_order_relaxed);
    tl_current_ps_hash = mhfx::pipeline::ps::hash_of(pPixelShader);
    g_vt_orig_ps_set(self, pPixelShader, ppClassInstances, NumClassInstances);
}

// ── MinHook prologue detours (bypass-proof against FiveM vtable clobber) ────

void STDMETHODCALLTYPE MHHooked_Draw(
    ID3D11DeviceContext* self, UINT VertexCount, UINT StartVertexLocation)
{
    g_dbg_draw_calls.fetch_add(1, std::memory_order_relaxed);
    mhfx::pipeline::tracker().on_draw(tl_current_vs_hash, tl_current_ps_hash,
                                       tl_current_rt_sig,
                                       mhfx::pipeline::DrawKind::Draw);
    // Experimental: drop draws whose VS matches the kill list (F11 toggle).
    if (mhfx::core::draw_killer::should_skip(tl_current_vs_hash, tl_current_ps_hash, tl_current_rt_sig)) return;
    // Phase 3a: tag this draw into the UI mask if its PS is in the UI set.
    if (mhfx::pipeline::stencil::is_ui_ps(tl_current_ps_hash)
        && mhfx::pipeline::stencil::begin_tag(self)) {
        g_mh_orig_draw(self, VertexCount, StartVertexLocation);
        mhfx::pipeline::stencil::end_tag(self);
    }
    g_mh_orig_draw(self, VertexCount, StartVertexLocation);
    // BB-diff snapshot trigger (Phase 3b): when this draw targeted the
    // swapchain BB, notify_bb_draw increments a per-frame counter; the
    // FIRST BB-targeted draw is the post-FX composite blit → snapshot.
    if (tl_current_rt0_is_bb) {
        auto& st = mhfx::core::state();
        if (st.swapchain) mhfx::effects::notify_bb_draw(self, st.swapchain);
    }
}

void STDMETHODCALLTYPE MHHooked_DrawIndexed(
    ID3D11DeviceContext* self, UINT IndexCount, UINT StartIndexLocation, INT BaseVertexLocation)
{
    g_dbg_draw_indexed_calls.fetch_add(1, std::memory_order_relaxed);
    mhfx::pipeline::tracker().on_draw(tl_current_vs_hash, tl_current_ps_hash,
                                       tl_current_rt_sig,
                                       mhfx::pipeline::DrawKind::DrawIndexed);
    if (mhfx::core::draw_killer::should_skip(tl_current_vs_hash, tl_current_ps_hash, tl_current_rt_sig)) return;
    if (mhfx::pipeline::stencil::is_ui_ps(tl_current_ps_hash)
        && mhfx::pipeline::stencil::begin_tag(self)) {
        g_mh_orig_draw_indexed(self, IndexCount, StartIndexLocation, BaseVertexLocation);
        mhfx::pipeline::stencil::end_tag(self);
    }
    g_mh_orig_draw_indexed(self, IndexCount, StartIndexLocation, BaseVertexLocation);
    if (tl_current_rt0_is_bb) {
        auto& st = mhfx::core::state();
        if (st.swapchain) mhfx::effects::notify_bb_draw(self, st.swapchain);
    }
}

void STDMETHODCALLTYPE MHHooked_DrawInstanced(
    ID3D11DeviceContext* self, UINT VertexCountPerInstance, UINT InstanceCount,
    UINT StartVertexLocation, UINT StartInstanceLocation)
{
    g_dbg_draw_inst_calls.fetch_add(1, std::memory_order_relaxed);
    mhfx::pipeline::tracker().on_draw(tl_current_vs_hash, tl_current_ps_hash,
                                       tl_current_rt_sig,
                                       mhfx::pipeline::DrawKind::DrawInstanced);
    if (mhfx::core::draw_killer::should_skip(tl_current_vs_hash, tl_current_ps_hash, tl_current_rt_sig)) return;
    if (mhfx::pipeline::stencil::is_ui_ps(tl_current_ps_hash)
        && mhfx::pipeline::stencil::begin_tag(self)) {
        g_mh_orig_draw_inst(self, VertexCountPerInstance, InstanceCount,
                            StartVertexLocation, StartInstanceLocation);
        mhfx::pipeline::stencil::end_tag(self);
    }
    g_mh_orig_draw_inst(self, VertexCountPerInstance, InstanceCount,
                        StartVertexLocation, StartInstanceLocation);
    if (tl_current_rt0_is_bb) {
        auto& st = mhfx::core::state();
        if (st.swapchain) mhfx::effects::notify_bb_draw(self, st.swapchain);
    }
}

void STDMETHODCALLTYPE MHHooked_DrawIndexedInstanced(
    ID3D11DeviceContext* self, UINT IndexCountPerInstance, UINT InstanceCount,
    UINT StartIndexLocation, INT BaseVertexLocation, UINT StartInstanceLocation)
{
    g_dbg_draw_idx_inst_calls.fetch_add(1, std::memory_order_relaxed);
    mhfx::pipeline::tracker().on_draw(tl_current_vs_hash, tl_current_ps_hash,
                                       tl_current_rt_sig,
                                       mhfx::pipeline::DrawKind::DrawIndexedInstanced);
    if (mhfx::core::draw_killer::should_skip(tl_current_vs_hash, tl_current_ps_hash, tl_current_rt_sig)) return;
    if (mhfx::pipeline::stencil::is_ui_ps(tl_current_ps_hash)
        && mhfx::pipeline::stencil::begin_tag(self)) {
        g_mh_orig_draw_idx_inst(self, IndexCountPerInstance, InstanceCount,
                                StartIndexLocation, BaseVertexLocation, StartInstanceLocation);
        mhfx::pipeline::stencil::end_tag(self);
    }
    g_mh_orig_draw_idx_inst(self, IndexCountPerInstance, InstanceCount,
                            StartIndexLocation, BaseVertexLocation, StartInstanceLocation);
    if (tl_current_rt0_is_bb) {
        auto& st = mhfx::core::state();
        if (st.swapchain) mhfx::effects::notify_bb_draw(self, st.swapchain);
    }
}

// Phase 2c — RT binding observer. Called whenever the game switches render
// targets (between passes). We extract the dimensions+format of slot 0 and
// stash them in tl_current_rt_sig for subsequent Draw* detours to read.
//
// Cost: one virtual call to GetResource + one QI + one GetDesc per RT change.
// At ~50 OMSetRT/frame this is < 50 us/frame. Pure read, no extra writes,
// no Texture2D refcount leaks (we Release() what we AddRef'd).
void STDMETHODCALLTYPE MHHooked_OMSetRenderTargets(
    ID3D11DeviceContext* self, UINT NumViews,
    ID3D11RenderTargetView* const* ppRTVs,
    ID3D11DepthStencilView* pDSV)
{
    g_dbg_omset_rt_calls.fetch_add(1, std::memory_order_relaxed);

    // Forward FIRST so the game state is consistent for any other observer.
    g_mh_orig_omset_rt(self, NumViews, ppRTVs, pDSV);

    UINT w = 0, h = 0, fmt = 0;
    bool rt0_is_bb = false;
    if (NumViews > 0 && ppRTVs && ppRTVs[0]) {
        ID3D11Resource* res = nullptr;
        ppRTVs[0]->GetResource(&res);
        if (res) {
            // Pointer-equality check against the swapchain BB resource
            // (effect_runner stashes it during ensure_per_res_locked).
            rt0_is_bb = mhfx::effects::is_bb_resource(res);

            ID3D11Texture2D* tex = nullptr;
            if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D),
                                              reinterpret_cast<void**>(&tex))) && tex) {
                D3D11_TEXTURE2D_DESC desc;
                tex->GetDesc(&desc);
                w   = desc.Width;
                h   = desc.Height;
                fmt = static_cast<UINT>(desc.Format);
                tex->Release();
            }
            res->Release();
        }
    }
    tl_current_rt_sig    = encode_rt(w, h, fmt, NumViews, pDSV != nullptr);
    tl_current_rt0_is_bb = rt0_is_bb;
}

// Variant covering OMSetRenderTargetsAndUnorderedAccessViews. Same RT extraction
// logic, just an extended argument list. Cheap to keep both even if FiveM
// rarely uses this path.
void STDMETHODCALLTYPE MHHooked_OMSetRTAndUAVs(
    ID3D11DeviceContext* self, UINT NumRTVs,
    ID3D11RenderTargetView* const* ppRTVs,
    ID3D11DepthStencilView* pDSV,
    UINT UAVStartSlot, UINT NumUAVs,
    ID3D11UnorderedAccessView* const* ppUAVs,
    const UINT* pUAVInitialCounts)
{
    g_dbg_omset_rt_uav_calls.fetch_add(1, std::memory_order_relaxed);
    g_mh_orig_omset_rt_uav(self, NumRTVs, ppRTVs, pDSV, UAVStartSlot, NumUAVs,
                            ppUAVs, pUAVInitialCounts);

    UINT w = 0, h = 0, fmt = 0;
    bool rt0_is_bb = false;
    // D3D11 uses NumRTVs == D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL (~0u)
    // to mean "don't change RTs, just bind UAVs" — don't probe in that case.
    if (NumRTVs != ~0u && NumRTVs > 0 && ppRTVs && ppRTVs[0]) {
        ID3D11Resource* res = nullptr;
        ppRTVs[0]->GetResource(&res);
        if (res) {
            rt0_is_bb = mhfx::effects::is_bb_resource(res);
            ID3D11Texture2D* tex = nullptr;
            if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D),
                                              reinterpret_cast<void**>(&tex))) && tex) {
                D3D11_TEXTURE2D_DESC desc;
                tex->GetDesc(&desc);
                w = desc.Width; h = desc.Height; fmt = static_cast<UINT>(desc.Format);
                tex->Release();
            }
            res->Release();
        }
        tl_current_rt_sig    = encode_rt(w, h, fmt, NumRTVs, pDSV != nullptr);
        tl_current_rt0_is_bb = rt0_is_bb;
    }
}

// Installs MinHook prologue hooks on the real d3d11.dll Draw* functions
// (addresses captured earlier via vtable probe). Called once per process.
void install_d3d11_draw_prologue_hooks()
{
    auto arm = [](void* target, void* detour, void** tramp, const char* name) -> bool {
        if (!target) {
            mhfx::log::warn("MH prologue hook %s: target is null, skipping", name);
            return false;
        }
        if (MH_STATUS s = MH_CreateHook(target, detour, tramp); s != MH_OK) {
            mhfx::log::error("MH_CreateHook(%s @ %p) failed: %d", name, target, static_cast<int>(s));
            return false;
        }
        if (MH_STATUS s = MH_EnableHook(target); s != MH_OK) {
            mhfx::log::error("MH_EnableHook(%s) failed: %d", name, static_cast<int>(s));
            return false;
        }
        mhfx::log::info("MH prologue hook armed: %s @ %p -> %p (tramp=%p)",
                        name, target, detour, *tramp);
        return true;
    };

    // Dump the first 8 prologue bytes to verify no pre-existing hook.
    auto dump_bytes = [](void* fn, const char* name) {
        auto* p = static_cast<uint8_t*>(fn);
        mhfx::log::info("%s prologue bytes: %02X %02X %02X %02X %02X %02X %02X %02X",
                        name, p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7]);
    };
    dump_bytes(reinterpret_cast<void*>(g_vt_orig_draw),          "d3d11!Draw");
    dump_bytes(reinterpret_cast<void*>(g_vt_orig_draw_indexed),  "d3d11!DrawIndexed");
    dump_bytes(reinterpret_cast<void*>(g_vt_orig_draw_inst),     "d3d11!DrawInstanced");
    dump_bytes(reinterpret_cast<void*>(g_vt_orig_draw_idx_inst), "d3d11!DrawIndexedInstanced");

    arm(reinterpret_cast<void*>(g_vt_orig_draw),
        reinterpret_cast<void*>(&MHHooked_Draw),
        reinterpret_cast<void**>(&g_mh_orig_draw),
        "d3d11!Draw");
    arm(reinterpret_cast<void*>(g_vt_orig_draw_indexed),
        reinterpret_cast<void*>(&MHHooked_DrawIndexed),
        reinterpret_cast<void**>(&g_mh_orig_draw_indexed),
        "d3d11!DrawIndexed");
    arm(reinterpret_cast<void*>(g_vt_orig_draw_inst),
        reinterpret_cast<void*>(&MHHooked_DrawInstanced),
        reinterpret_cast<void**>(&g_mh_orig_draw_inst),
        "d3d11!DrawInstanced");
    arm(reinterpret_cast<void*>(g_vt_orig_draw_idx_inst),
        reinterpret_cast<void*>(&MHHooked_DrawIndexedInstanced),
        reinterpret_cast<void**>(&g_mh_orig_draw_idx_inst),
        "d3d11!DrawIndexedInstanced");

    // Phase 2c — OMSetRenderTargets observer.
    if (g_vt_orig_omset_rt) {
        dump_bytes(reinterpret_cast<void*>(g_vt_orig_omset_rt), "d3d11!OMSetRenderTargets");
        arm(reinterpret_cast<void*>(g_vt_orig_omset_rt),
            reinterpret_cast<void*>(&MHHooked_OMSetRenderTargets),
            reinterpret_cast<void**>(&g_mh_orig_omset_rt),
            "d3d11!OMSetRenderTargets");
    } else {
        mhfx::log::warn("OMSetRenderTargets: vt[33] not captured, RT classification disabled");
    }

    // Phase 2d — OMSetRenderTargetsAndUnorderedAccessViews observer.
    if (g_vt_orig_omset_rt_uav) {
        dump_bytes(reinterpret_cast<void*>(g_vt_orig_omset_rt_uav),
                   "d3d11!OMSetRenderTargetsAndUnorderedAccessViews");
        arm(reinterpret_cast<void*>(g_vt_orig_omset_rt_uav),
            reinterpret_cast<void*>(&MHHooked_OMSetRTAndUAVs),
            reinterpret_cast<void**>(&g_mh_orig_omset_rt_uav),
            "d3d11!OMSetRenderTargetsAndUnorderedAccessViews");
    }
}

// Re-installs the {VS,PS}SetShader vtable detours if they were clobbered. We
// used to heal slots 12/13/20/21 too, but those are now handled by MinHook
// prologue hooks on d3d11.dll directly (survive any vtable tampering), so
// this watcher only guards slots 9 (PSSetShader) and 11 (VSSetShader).
//
// Empirically FiveM only clobbers Draw* slots, leaving VS/PS Set alone. We
// keep this watcher anyway because the cost is one read per slot (~2 ns) on
// the no-op fast path.
void heal_ctx_vtable_if_clobbered(ID3D11DeviceContext* ctx)
{
    if (!ctx) return;

    void** vt = *reinterpret_cast<void***>(ctx);
    void* expected_vs = reinterpret_cast<void*>(&VTHooked_VSSetShader);
    void* expected_ps = reinterpret_cast<void*>(&VTHooked_PSSetShader);
    if (vt[11] == expected_vs && vt[9] == expected_ps) return;  // fast path

    constexpr SIZE_T kSpan = sizeof(void*) * 50;
    DWORD old = 0;
    if (!VirtualProtect(vt, kSpan, PAGE_READWRITE, &old)) return;

    if (vt[11] != expected_vs) {
        mhfx::log::warn("ctx vtable self-heal: VSSetShader(11) clobbered to %p, re-arming", vt[11]);
        vt[11] = expected_vs;
    }
    if (vt[9] != expected_ps) {
        mhfx::log::warn("ctx vtable self-heal: PSSetShader(9) clobbered to %p, re-arming", vt[9]);
        vt[9] = expected_ps;
    }

    DWORD dummy = 0;
    VirtualProtect(vt, kSpan, old, &dummy);
}

// Patches the shared device + context vtables. Slot indices come from the
// vtable_probe we ran during bootstrap.
//
//   ID3D11Device:
//     [12] CreateVertexShader
//   ID3D11DeviceContext:
//     [11] VSSetShader
//     [12] DrawIndexed
//     [13] Draw
//     [20] DrawIndexedInstanced
//     [21] DrawInstanced
void install_device_context_vtable_hooks(ID3D11Device* dev, ID3D11DeviceContext* ctx)
{
    if (!dev || !ctx) {
        mhfx::log::warn("install_device_context_vtable_hooks: null dev=%p ctx=%p", dev, ctx);
        return;
    }

    // ── Device vtable ────────────────────────────────────────────────────────
    {
        void** vt = *reinterpret_cast<void***>(dev);
        // ID3D11Device has 43 slots; 50 gives us some safety.
        constexpr SIZE_T kSpan = sizeof(void*) * 50;
        DWORD old = 0;
        if (!VirtualProtect(vt, kSpan, PAGE_READWRITE, &old)) {
            mhfx::log::error("device vtable: VirtualProtect failed err=%lu", GetLastError());
        } else {
            g_vt_orig_create_vs = reinterpret_cast<CreateVertexShader_t>(vt[12]);
            g_vt_orig_create_ps = reinterpret_cast<CreatePixelShader_t> (vt[15]);
            vt[12] = reinterpret_cast<void*>(&VTHooked_CreateVertexShader);
            vt[15] = reinterpret_cast<void*>(&VTHooked_CreatePixelShader);
            DWORD dummy = 0;
            VirtualProtect(vt, kSpan, old, &dummy);
            mhfx::log::info("device vtable hook: CreateVertexShader(12)=%p->%p  CreatePixelShader(15)=%p->%p",
                            g_vt_orig_create_vs, &VTHooked_CreateVertexShader,
                            g_vt_orig_create_ps, &VTHooked_CreatePixelShader);
        }
    }

    // ── Context vtable patch — VSSetShader ONLY (slot 11) ───────────────────
    //
    // Draw/DrawIndexed/DrawInstanced/DrawIndexedInstanced used to be vtable-
    // hooked here, but FiveM aggressively restores slots 12/13/20/21 to the
    // original d3d11.dll pointers every frame. We lost that race. Draw*
    // tracking now lives in MinHook prologue hooks (see below), which are
    // immune to vtable tampering.
    //
    // Slot 11 (VSSetShader) stays on the vtable path because FiveM leaves it
    // alone and this is our source of tl_current_vs_hash (per-draw shader id).
    {
        void** vt = *reinterpret_cast<void***>(ctx);

        // Capture ALL d3d11.dll function pointers BEFORE any patching —
        // MinHook prologue install below needs the addresses of Draw*.
        g_vt_orig_ps_set         = reinterpret_cast<PSSetShader_t>         (vt[ 9]);
        g_vt_orig_vs_set         = reinterpret_cast<VSSetShader_t>         (vt[11]);
        g_vt_orig_draw_indexed   = reinterpret_cast<DrawIndexed_t>         (vt[12]);
        g_vt_orig_draw           = reinterpret_cast<Draw_t>                (vt[13]);
        g_vt_orig_draw_idx_inst  = reinterpret_cast<DrawIndexedInstanced_t>(vt[20]);
        g_vt_orig_draw_inst      = reinterpret_cast<DrawInstanced_t>       (vt[21]);
        g_vt_orig_omset_rt       = reinterpret_cast<OMSetRenderTargets_t>  (vt[33]);
        g_vt_orig_omset_rt_uav   = reinterpret_cast<OMSetRTAndUAVs_t>      (vt[34]);

        constexpr SIZE_T kSpan = sizeof(void*) * 50;
        DWORD old = 0;
        if (!VirtualProtect(vt, kSpan, PAGE_READWRITE, &old)) {
            mhfx::log::error("ctx vtable: VirtualProtect failed err=%lu", GetLastError());
            return;
        }
        vt[ 9] = reinterpret_cast<void*>(&VTHooked_PSSetShader);
        vt[11] = reinterpret_cast<void*>(&VTHooked_VSSetShader);
        DWORD dummy = 0;
        VirtualProtect(vt, kSpan, old, &dummy);

        mhfx::log::info("ctx vtable hook: vt=%p  orig_draw=%p orig_drawIdx=%p orig_vsset=%p orig_psset=%p",
                        vt, g_vt_orig_draw, g_vt_orig_draw_indexed,
                        g_vt_orig_vs_set, g_vt_orig_ps_set);
        mhfx::log::info("ctx vtable hook: PSSetShader(9)=%p VSSetShader(11)=%p  [Draw*/OMSetRT* via MinHook prologue]",
                        &VTHooked_PSSetShader, &VTHooked_VSSetShader);
    }

    // ── MinHook prologue hooks on real d3d11!Draw* ──────────────────────────
    // Survive FiveM's vtable clobbering because they hook the function's
    // byte prologue, not the dispatch table. Every call to these functions
    // (from game code, from FiveM's own compositing, from anything) lands
    // on our detours.
    install_d3d11_draw_prologue_hooks();
}

// Installs vtable hooks on the LIVE game swapchain (called once from the
// first Hooked_Present invocation we manage to intercept). Bypasses any
// prologue-byte hook a third party (FiveM/NUI) may have installed on the
// underlying functions afterwards.
void install_vtable_hooks(IDXGISwapChain* sc)
{
    if (!sc) return;

    void** vtable = *reinterpret_cast<void***>(sc);
    // Cover up to IDXGISwapChain1 (slot 28 = GetRotation). 30 slots is safe.
    constexpr SIZE_T kSpan = sizeof(void*) * 30;

    DWORD old = 0;
    if (!VirtualProtect(vtable, kSpan, PAGE_READWRITE, &old)) {
        mhfx::log::error("vtable hook: VirtualProtect RW failed err=%lu", GetLastError());
        return;
    }

    g_vt_orig_present = reinterpret_cast<Present_t>      (vtable[8]);
    g_vt_orig_resize  = reinterpret_cast<ResizeBuffers_t>(vtable[13]);
    vtable[8]  = reinterpret_cast<void*>(&VTHooked_Present);
    vtable[13] = reinterpret_cast<void*>(&VTHooked_ResizeBuffers);

    // Patch Present1 only if this vtable is actually for an IDXGISwapChain1.
    IDXGISwapChain1* sc1 = nullptr;
    if (SUCCEEDED(sc->QueryInterface(__uuidof(IDXGISwapChain1),
                                     reinterpret_cast<void**>(&sc1))) && sc1) {
        g_vt_orig_present1 = reinterpret_cast<Present1_t>(vtable[22]);
        vtable[22] = reinterpret_cast<void*>(&VTHooked_Present1);
        sc1->Release();
    }

    DWORD dummy = 0;
    VirtualProtect(vtable, kSpan, old, &dummy);

    g_hooked_swapchain = sc;
    mhfx::log::info("vtable hook installed: sc=%p vt=%p  Present orig=%p detour=%p",
                    sc, vtable, g_vt_orig_present, &VTHooked_Present);
    mhfx::log::info("vtable hook installed: Present1 orig=%p detour=%p  Resize orig=%p detour=%p",
                    g_vt_orig_present1, &VTHooked_Present1,
                    g_vt_orig_resize, &VTHooked_ResizeBuffers);

    // Phase 2 — Device + Context vtable hooks. These rely on state init having
    // already populated s.device / s.immediate_ctx (which on_frame guarantees
    // by call_once before us).
    auto& s = mhfx::core::state();
    install_device_context_vtable_hooks(s.device, s.immediate_ctx);
}

// ── MinHook prologue detours ─────────────────────────────────────────────────

HRESULT STDMETHODCALLTYPE Hooked_Present(IDXGISwapChain* self, UINT SyncInterval, UINT Flags)
{
    g_present_calls.fetch_add(1, std::memory_order_relaxed);
    on_frame(self, "Present");
    // On the very first Present we manage to intercept, install a vtable
    // hook too — that one survives anything FiveM may do to our JMP later.
    std::call_once(g_vt_install_flag, install_vtable_hooks, self);
    return g_orig_present(self, SyncInterval, Flags);
}

HRESULT STDMETHODCALLTYPE Hooked_Present1(IDXGISwapChain* self, UINT SyncInterval, UINT PresentFlags,
                                          const DXGI_PRESENT_PARAMETERS_fwd* pPresentParameters)
{
    g_present1_calls.fetch_add(1, std::memory_order_relaxed);
    on_frame(self, "Present1");
    std::call_once(g_vt_install_flag, install_vtable_hooks, self);
    return g_orig_present1(self, SyncInterval, PresentFlags, pPresentParameters);
}

HRESULT STDMETHODCALLTYPE Hooked_ResizeBuffers(IDXGISwapChain* self,
                                               UINT BufferCount, UINT Width, UINT Height,
                                               DXGI_FORMAT NewFormat, UINT SwapChainFlags)
{
    HRESULT hr = g_orig_resize(self, BufferCount, Width, Height, NewFormat, SwapChainFlags);

    if (SUCCEEDED(hr)) {
        // Re-read the real values from the swap chain (NewFormat may be UNKNOWN
        // when the app wants to keep the existing one).
        DXGI_SWAP_CHAIN_DESC d = {};
        self->GetDesc(&d);

        auto& s = mhfx::core::state();
        s.width     = d.BufferDesc.Width;
        s.height    = d.BufferDesc.Height;
        s.bb_format = d.BufferDesc.Format;

        mhfx::log::info("ResizeBuffers -> %ux%u fmt=%u",
                        s.width, s.height, static_cast<unsigned>(s.bb_format));
    } else {
        mhfx::log::warn("ResizeBuffers hr=0x%08lX", hr);
    }
    return hr;
}

} // namespace

// ── Public API ───────────────────────────────────────────────────────────────

bool install()
{
    if (g_initialised) {
        mhfx::log::warn("hooks::install() called twice");
        return true;
    }

    mhfx::core::vtable_probe::SwapchainVtable     sc_vt;
    mhfx::core::vtable_probe::DeviceContextVtable ctx_vt;
    mhfx::core::vtable_probe::DeviceVtable        dev_vt;
    if (!mhfx::core::vtable_probe::extract_swapchain_vtable(sc_vt, ctx_vt, dev_vt))
        return false;

    if (MH_STATUS s = MH_Initialize(); s != MH_OK && s != MH_ERROR_ALREADY_INITIALIZED) {
        mhfx::log::error("MH_Initialize failed: %d", static_cast<int>(s));
        return false;
    }

    auto arm = [](void* target, void* detour, void** trampoline, const char* name) -> bool {
        if (MH_STATUS s = MH_CreateHook(target, detour, trampoline); s != MH_OK) {
            mhfx::log::error("MH_CreateHook(%s) failed: %d", name, static_cast<int>(s));
            return false;
        }
        if (MH_STATUS s = MH_EnableHook(target); s != MH_OK) {
            mhfx::log::error("MH_EnableHook(%s) failed: %d", name, static_cast<int>(s));
            return false;
        }
        mhfx::log::info("hook armed: %s @ %p -> %p", name, target, detour);
        return true;
    };

    if (!arm(sc_vt.Present, reinterpret_cast<void*>(&Hooked_Present),
             reinterpret_cast<void**>(&g_orig_present), "IDXGISwapChain::Present"))
        return false;

    if (!arm(sc_vt.ResizeBuffers, reinterpret_cast<void*>(&Hooked_ResizeBuffers),
             reinterpret_cast<void**>(&g_orig_resize), "IDXGISwapChain::ResizeBuffers"))
        return false;

    // Present1 is only present on DXGI 1.2+. If the probe didn't find it
    // (very old Windows), we skip rather than fail — the Present hook still
    // covers blit-model swapchains.
    if (sc_vt.Present1) {
        if (!arm(sc_vt.Present1, reinterpret_cast<void*>(&Hooked_Present1),
                 reinterpret_cast<void**>(&g_orig_present1), "IDXGISwapChain1::Present1"))
            return false;
    } else {
        mhfx::log::warn("Present1 not available — flip-model swapchains will bypass our hook");
    }

    g_initialised = true;
    mhfx::log::info("hooks::install OK (phase 1+2: swap chain + device/ctx vtable hooks lazy-armed)");
    return true;
}

void uninstall()
{
    if (!g_initialised) return;
    MH_DisableHook(MH_ALL_HOOKS);
    MH_Uninitialize();
    g_initialised = false;
    mhfx::log::info("hooks::uninstall done");
}

} // namespace mhfx::core::hooks

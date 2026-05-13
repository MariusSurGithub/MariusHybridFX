// stencil_mask.cpp — UI mask system, phase 3a implementation.
// See stencil_mask.hpp for design rationale.

#include "stencil_mask.hpp"
#include "../core/logger.hpp"
#include "../runtime/shader_compiler.hpp"

#include <windows.h>
#include <dxgi.h>
#include <atomic>
#include <cstring>
#include <mutex>

namespace mhfx::pipeline::stencil {

namespace {

// ── UI PS hash set ──────────────────────────────────────────────────────────
//
// Confirmed identifications (see memory entry of 2026-05-13). Kept as a flat
// switch instead of an unordered_set: 3 comparisons is faster than a hash.
constexpr uint64_t kUiPS_NuiCEF        = 0x174fd1e7e23b8dbaULL;
constexpr uint64_t kUiPS_RageUiNative  = 0xba41eb5b83fbdeddULL;
constexpr uint64_t kUiPS_RageUiBg      = 0xcd6646935992c6e7ULL;

// ── Resources owned for the lifetime of the device ──────────────────────────

std::atomic<bool>           g_ready { false };
std::mutex                  g_resource_mtx;   // guards (re)creation only

ID3D11Texture2D*            g_mask_tex     = nullptr;
ID3D11RenderTargetView*     g_mask_rtv     = nullptr;
ID3D11ShaderResourceView*   g_mask_srv     = nullptr;
ID3D11PixelShader*          g_write_one_ps = nullptr;
ID3D11BlendState*           g_blend_overwrite = nullptr;
ID3D11DepthStencilState*    g_dss_no_test  = nullptr;

UINT                        g_mask_width   = 0;
UINT                        g_mask_height  = 0;

std::atomic<uint64_t>       g_tagged_draws_total { 0 };

// Runtime toggle bitmask. Default = all sources active (matches pre-3c behavior).
std::atomic<uint32_t>       g_tag_sources_mask { TAG_ALL };

// Counters for the in-flight frame; snapshotted into g_last_stats when
// clear_for_new_frame() runs.
std::atomic<uint32_t>       g_curr_nui_cef     { 0 };
std::atomic<uint32_t>       g_curr_rage_native { 0 };
std::atomic<uint32_t>       g_curr_rage_bg     { 0 };
std::atomic<uint32_t>       g_curr_total       { 0 };

TagFrameStats               g_last_stats {};
std::mutex                  g_stats_mtx;

// ── Visualizer resources (lazy, created on first toggle-on) ─────────────────

std::atomic<bool>           g_viz_enabled         { false };
std::atomic<bool>           g_viz_ready           { false };
std::mutex                  g_viz_mtx;

ID3D11VertexShader*         g_viz_vs              = nullptr;
ID3D11PixelShader*          g_viz_ps              = nullptr;
ID3D11SamplerState*         g_viz_sampler         = nullptr;
ID3D11RasterizerState*      g_viz_raster          = nullptr;
// Reuse g_blend_overwrite and g_dss_no_test from the tag-pass pipeline state.

// Cached backbuffer RTV; rebuilt on resize via on_resize_drop_bb_rtv_locked().
ID3D11RenderTargetView*     g_viz_bb_rtv          = nullptr;
ID3D11Texture2D*            g_viz_bb_tex_cached   = nullptr;   // identity check

// Edge-detect storage for Shift+6 hotkey.
bool                        g_viz_prev_key_down   = false;

// ── Saved state during a tag pass (per-thread, hooks are immediate-context  ─
//    bound but a deferred context could reuse the same code path safely). ──
struct SavedState {
    bool                          valid = false;
    // Render targets (D3D11 max 8 RTVs simultaneously).
    UINT                          num_rtvs = 0;
    ID3D11RenderTargetView*       rtvs[8]  = {};
    ID3D11DepthStencilView*       dsv      = nullptr;
    // Pixel shader.
    ID3D11PixelShader*            ps       = nullptr;
    // Blend state.
    ID3D11BlendState*             blend    = nullptr;
    FLOAT                         blend_factor[4] = {0,0,0,0};
    UINT                          sample_mask = 0xffffffffu;
    // Depth-stencil state.
    ID3D11DepthStencilState*      dss      = nullptr;
    UINT                          stencil_ref = 0;
};
thread_local SavedState         tl_saved;

// ── Helpers ─────────────────────────────────────────────────────────────────

template <class T> void safe_release(T*& p) { if (p) { p->Release(); p = nullptr; } }

void release_mask_only()
{
    safe_release(g_mask_srv);
    safe_release(g_mask_rtv);
    safe_release(g_mask_tex);
}

void release_pipeline_state()
{
    safe_release(g_dss_no_test);
    safe_release(g_blend_overwrite);
    safe_release(g_write_one_ps);
}

void release_visualizer_state_locked()
{
    g_viz_ready.store(false, std::memory_order_release);
    safe_release(g_viz_bb_rtv);
    g_viz_bb_tex_cached = nullptr;     // not owned (no AddRef'd here)
    safe_release(g_viz_raster);
    safe_release(g_viz_sampler);
    safe_release(g_viz_ps);
    safe_release(g_viz_vs);
}

void drop_cached_bb_rtv_locked()
{
    safe_release(g_viz_bb_rtv);
    g_viz_bb_tex_cached = nullptr;
}

// HLSL for the trivial "write 1 to R" pixel shader. SV_Position is the only
// VS output we read (its presence is mandatory after the rasteriser anyway).
constexpr const char* kPSWriteOneSrc =
    "float4 PSMain(float4 pos : SV_Position) : SV_Target { return 1; }";

bool create_pipeline_state_locked(ID3D11Device* dev)
{
    auto blob = mhfx::runtime::compile_from_source(
        kPSWriteOneSrc, "PSMain", "ps_5_0");
    if (!blob.ok()) {
        mhfx::log::error("stencil: PSWriteOne compile failed: %s",
                         blob.error_log.c_str());
        return false;
    }

    HRESULT hr = dev->CreatePixelShader(
        blob.bytecode.data(), blob.bytecode.size(),
        nullptr, &g_write_one_ps);
    if (FAILED(hr) || !g_write_one_ps) {
        mhfx::log::error("stencil: CreatePixelShader hr=0x%08lX", hr);
        return false;
    }

    // Blend state: opaque overwrite. R channel only (mask is single-channel).
    D3D11_BLEND_DESC bd = {};
    bd.RenderTarget[0].BlendEnable           = FALSE;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED;
    hr = dev->CreateBlendState(&bd, &g_blend_overwrite);
    if (FAILED(hr) || !g_blend_overwrite) {
        mhfx::log::error("stencil: CreateBlendState hr=0x%08lX", hr);
        return false;
    }

    // DSS: depth disabled, stencil disabled. We don't care about depth here;
    // the original UI draws likely don't either, but force it deterministic.
    D3D11_DEPTH_STENCIL_DESC dsd = {};
    dsd.DepthEnable    = FALSE;
    dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    dsd.StencilEnable  = FALSE;
    hr = dev->CreateDepthStencilState(&dsd, &g_dss_no_test);
    if (FAILED(hr) || !g_dss_no_test) {
        mhfx::log::error("stencil: CreateDepthStencilState hr=0x%08lX", hr);
        return false;
    }

    return true;
}

bool create_mask_texture_locked(ID3D11Device* dev, UINT w, UINT h)
{
    D3D11_TEXTURE2D_DESC td = {};
    td.Width            = w;
    td.Height           = h;
    td.MipLevels        = 1;
    td.ArraySize        = 1;
    td.Format           = DXGI_FORMAT_R8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage            = D3D11_USAGE_DEFAULT;
    td.BindFlags        = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    HRESULT hr = dev->CreateTexture2D(&td, nullptr, &g_mask_tex);
    if (FAILED(hr) || !g_mask_tex) {
        mhfx::log::error("stencil: CreateTexture2D %ux%u R8 hr=0x%08lX", w, h, hr);
        return false;
    }

    hr = dev->CreateRenderTargetView(g_mask_tex, nullptr, &g_mask_rtv);
    if (FAILED(hr) || !g_mask_rtv) {
        mhfx::log::error("stencil: CreateRenderTargetView hr=0x%08lX", hr);
        return false;
    }

    hr = dev->CreateShaderResourceView(g_mask_tex, nullptr, &g_mask_srv);
    if (FAILED(hr) || !g_mask_srv) {
        mhfx::log::error("stencil: CreateShaderResourceView hr=0x%08lX", hr);
        return false;
    }

    g_mask_width  = w;
    g_mask_height = h;
    return true;
}

} // namespace

// ── Public API ──────────────────────────────────────────────────────────────

bool ready()
{
    return g_ready.load(std::memory_order_acquire);
}

bool is_known_ui_ps_hash(uint64_t h)
{
    return h == kUiPS_NuiCEF
        || h == kUiPS_RageUiNative
        || h == kUiPS_RageUiBg;
}

bool is_ui_ps(uint64_t h)
{
    const uint32_t mask = g_tag_sources_mask.load(std::memory_order_acquire);
    if ((mask & TAG_NUI_CEF)     && h == kUiPS_NuiCEF) {
        g_curr_nui_cef.fetch_add(1,     std::memory_order_relaxed);
        g_curr_total.fetch_add  (1,     std::memory_order_relaxed);
        return true;
    }
    if ((mask & TAG_RAGE_NATIVE) && h == kUiPS_RageUiNative) {
        g_curr_rage_native.fetch_add(1, std::memory_order_relaxed);
        g_curr_total.fetch_add      (1, std::memory_order_relaxed);
        return true;
    }
    if ((mask & TAG_RAGE_BG)     && h == kUiPS_RageUiBg) {
        g_curr_rage_bg.fetch_add(1,     std::memory_order_relaxed);
        g_curr_total.fetch_add  (1,     std::memory_order_relaxed);
        return true;
    }
    return false;
}

uint32_t tag_sources_mask()
{
    return g_tag_sources_mask.load(std::memory_order_acquire);
}

void set_tag_sources_mask(uint32_t mask)
{
    g_tag_sources_mask.store(mask & TAG_ALL, std::memory_order_release);
}

TagFrameStats last_frame_stats()
{
    std::lock_guard<std::mutex> lk(g_stats_mtx);
    return g_last_stats;
}

bool ensure_resources(ID3D11Device* dev, UINT width, UINT height)
{
    if (g_ready.load(std::memory_order_acquire)) return true;
    if (!dev || width == 0 || height == 0)      return false;

    std::lock_guard<std::mutex> lk(g_resource_mtx);
    if (g_ready.load(std::memory_order_relaxed)) return true;   // double-check

    if (!create_pipeline_state_locked(dev)) {
        release_pipeline_state();
        return false;
    }
    if (!create_mask_texture_locked(dev, width, height)) {
        release_mask_only();
        release_pipeline_state();
        return false;
    }

    g_ready.store(true, std::memory_order_release);
    mhfx::log::info("stencil: UI mask ready (%ux%u R8, PSWriteOne compiled)",
                    width, height);
    return true;
}

void on_resize(ID3D11Device* dev, UINT width, UINT height)
{
    if (!dev || width == 0 || height == 0) return;
    std::lock_guard<std::mutex> lk(g_resource_mtx);
    if (g_mask_width == width && g_mask_height == height) return;

    release_mask_only();
    g_ready.store(false, std::memory_order_release);

    // Drop the cached backbuffer RTV — the underlying texture changed.
    {
        std::lock_guard<std::mutex> vlk(g_viz_mtx);
        drop_cached_bb_rtv_locked();
    }

    if (!g_write_one_ps) {
        // First time, also create pipeline state.
        if (!create_pipeline_state_locked(dev)) {
            release_pipeline_state();
            return;
        }
    }
    if (!create_mask_texture_locked(dev, width, height)) {
        release_mask_only();
        return;
    }
    g_ready.store(true, std::memory_order_release);
    mhfx::log::info("stencil: UI mask resized to %ux%u", width, height);
}

void release_resources()
{
    std::lock_guard<std::mutex> lk(g_resource_mtx);
    g_ready.store(false, std::memory_order_release);
    release_mask_only();
    release_pipeline_state();
    std::lock_guard<std::mutex> vlk(g_viz_mtx);
    release_visualizer_state_locked();
}

bool begin_tag(ID3D11DeviceContext* ctx)
{
    if (!ctx || !g_ready.load(std::memory_order_acquire)) return false;

    SavedState& s = tl_saved;
    if (s.valid) {
        // begin_tag/end_tag are not nestable. If somehow we re-enter, bail.
        return false;
    }

    // Save RTV/DSV (up to 8 RTVs).
    s.num_rtvs = D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT;
    if (s.num_rtvs > 8) s.num_rtvs = 8;
    ctx->OMGetRenderTargets(8, s.rtvs, &s.dsv);
    s.num_rtvs = 8;  // semantic: how many slots we restore

    // Save PS (no class instances — see header note).
    UINT num_ci = 0;
    ctx->PSGetShader(&s.ps, nullptr, &num_ci);

    // Save blend state.
    ctx->OMGetBlendState(&s.blend, s.blend_factor, &s.sample_mask);

    // Save depth-stencil state.
    ctx->OMGetDepthStencilState(&s.dss, &s.stencil_ref);

    s.valid = true;

    // Now bind OUR state for the tag pass.
    ctx->OMSetRenderTargets(1, &g_mask_rtv, nullptr);
    ctx->PSSetShader(g_write_one_ps, nullptr, 0);
    const FLOAT one[4] = {1, 1, 1, 1};
    ctx->OMSetBlendState(g_blend_overwrite, one, 0xffffffffu);
    ctx->OMSetDepthStencilState(g_dss_no_test, 0);

    g_tagged_draws_total.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void end_tag(ID3D11DeviceContext* ctx)
{
    if (!ctx) return;
    SavedState& s = tl_saved;
    if (!s.valid) return;

    // Restore in reverse order. ctx->OMSet* swallow nullptr safely.
    ctx->OMSetDepthStencilState(s.dss, s.stencil_ref);
    ctx->OMSetBlendState(s.blend, s.blend_factor, s.sample_mask);
    ctx->PSSetShader(s.ps, nullptr, 0);
    // Re-bind game RTVs as captured. Pointers may be null in unused slots,
    // which OMSetRenderTargets accepts.
    ctx->OMSetRenderTargets(s.num_rtvs, s.rtvs, s.dsv);

    // Drop refs that the *Get* methods AddRef'd.
    if (s.dss)   { s.dss->Release();   s.dss   = nullptr; }
    if (s.blend) { s.blend->Release(); s.blend = nullptr; }
    if (s.ps)    { s.ps->Release();    s.ps    = nullptr; }
    if (s.dsv)   { s.dsv->Release();   s.dsv   = nullptr; }
    for (UINT i = 0; i < 8; ++i) {
        if (s.rtvs[i]) { s.rtvs[i]->Release(); s.rtvs[i] = nullptr; }
    }

    s.num_rtvs    = 0;
    s.stencil_ref = 0;
    s.sample_mask = 0xffffffffu;
    std::memset(s.blend_factor, 0, sizeof(s.blend_factor));
    s.valid = false;
}

void clear_for_new_frame(ID3D11DeviceContext* ctx)
{
    if (!ctx || !g_ready.load(std::memory_order_acquire)) return;
    const FLOAT zero[4] = {0, 0, 0, 0};
    ctx->ClearRenderTargetView(g_mask_rtv, zero);

    // Snapshot per-source counters from the frame we just rendered, then
    // reset for the next frame. Cheap (4 exchange + 1 mutex per Present).
    TagFrameStats snap;
    snap.nui_cef          = g_curr_nui_cef.exchange    (0, std::memory_order_acq_rel);
    snap.rage_native      = g_curr_rage_native.exchange(0, std::memory_order_acq_rel);
    snap.rage_bg          = g_curr_rage_bg.exchange    (0, std::memory_order_acq_rel);
    snap.total_this_frame = g_curr_total.exchange      (0, std::memory_order_acq_rel);
    {
        std::lock_guard<std::mutex> lk(g_stats_mtx);
        g_last_stats = snap;
    }
}

ID3D11ShaderResourceView* mask_srv()
{
    return g_ready.load(std::memory_order_acquire) ? g_mask_srv : nullptr;
}

uint64_t tagged_draws_total()
{
    return g_tagged_draws_total.load(std::memory_order_relaxed);
}

// ── Visualizer implementation ───────────────────────────────────────────────

namespace {

// Fullscreen-triangle VS — generates an oversized triangle covering the
// viewport from a single Draw(3, 0) call. No IA / no VB needed.
constexpr const char* kVizVSSrc =
    "struct VS_OUT { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "VS_OUT VSMain(uint id : SV_VertexID) {\n"
    "    VS_OUT o;\n"
    "    o.uv  = float2((id << 1) & 2, id & 2);\n"
    "    o.pos = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);\n"
    "    return o;\n"
    "}\n";

// PS — samples R8 mask, outputs grayscale with a magenta border so the
// preview rectangle is visible even when the mask is empty.
constexpr const char* kVizPSSrc =
    "Texture2D<float> mask : register(t0);\n"
    "SamplerState     samp : register(s0);\n"
    "float4 PSMain(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {\n"
    "    if (uv.x < 0.006 || uv.x > 0.994 || uv.y < 0.012 || uv.y > 0.988)\n"
    "        return float4(1, 0, 1, 1);\n"
    "    float m = mask.Sample(samp, uv).r;\n"
    "    return float4(m, m, m, 1);\n"
    "}\n";

bool create_visualizer_state_locked(ID3D11Device* dev)
{
    auto vsblob = mhfx::runtime::compile_from_source(kVizVSSrc, "VSMain", "vs_5_0");
    if (!vsblob.ok()) {
        mhfx::log::error("stencil-viz: VS compile failed: %s", vsblob.error_log.c_str());
        return false;
    }
    HRESULT hr = dev->CreateVertexShader(vsblob.bytecode.data(), vsblob.bytecode.size(),
                                         nullptr, &g_viz_vs);
    if (FAILED(hr) || !g_viz_vs) {
        mhfx::log::error("stencil-viz: CreateVertexShader hr=0x%08lX", hr);
        return false;
    }

    auto psblob = mhfx::runtime::compile_from_source(kVizPSSrc, "PSMain", "ps_5_0");
    if (!psblob.ok()) {
        mhfx::log::error("stencil-viz: PS compile failed: %s", psblob.error_log.c_str());
        return false;
    }
    hr = dev->CreatePixelShader(psblob.bytecode.data(), psblob.bytecode.size(),
                                nullptr, &g_viz_ps);
    if (FAILED(hr) || !g_viz_ps) {
        mhfx::log::error("stencil-viz: CreatePixelShader hr=0x%08lX", hr);
        return false;
    }

    D3D11_SAMPLER_DESC sd = {};
    sd.Filter         = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU       = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV       = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW       = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sd.MaxLOD         = D3D11_FLOAT32_MAX;
    hr = dev->CreateSamplerState(&sd, &g_viz_sampler);
    if (FAILED(hr) || !g_viz_sampler) {
        mhfx::log::error("stencil-viz: CreateSamplerState hr=0x%08lX", hr);
        return false;
    }

    // Cull NONE because the fullscreen big triangle would otherwise be
    // back-face culled with the game's default state.
    D3D11_RASTERIZER_DESC rd = {};
    rd.FillMode              = D3D11_FILL_SOLID;
    rd.CullMode              = D3D11_CULL_NONE;
    rd.FrontCounterClockwise = FALSE;
    rd.DepthClipEnable       = TRUE;
    hr = dev->CreateRasterizerState(&rd, &g_viz_raster);
    if (FAILED(hr) || !g_viz_raster) {
        mhfx::log::error("stencil-viz: CreateRasterizerState hr=0x%08lX", hr);
        return false;
    }

    return true;
}

// Acquire (or reuse) the backbuffer RTV. Returns nullptr on failure.
ID3D11RenderTargetView* ensure_bb_rtv_locked(ID3D11Device* dev, IDXGISwapChain* sc)
{
    if (g_viz_bb_rtv) return g_viz_bb_rtv;
    if (!dev || !sc) return nullptr;

    ID3D11Texture2D* bb = nullptr;
    HRESULT hr = sc->GetBuffer(0, __uuidof(ID3D11Texture2D),
                               reinterpret_cast<void**>(&bb));
    if (FAILED(hr) || !bb) {
        mhfx::log::error("stencil-viz: GetBuffer(0) hr=0x%08lX", hr);
        return nullptr;
    }

    // For a swapchain with sRGB backbuffer (B8G8R8A8_UNORM_SRGB) Win10 often
    // exposes the typeless form; passing nullptr lets D3D11 pick a matching
    // view format. If the backbuffer is *_UNORM_SRGB we get sRGB writes which
    // is fine — we output (m,m,m,1) so the gamma curve is benign.
    hr = dev->CreateRenderTargetView(bb, nullptr, &g_viz_bb_rtv);
    bb->Release();
    if (FAILED(hr) || !g_viz_bb_rtv) {
        mhfx::log::error("stencil-viz: CreateRenderTargetView hr=0x%08lX", hr);
        return nullptr;
    }
    return g_viz_bb_rtv;
}

// All state we trample over during render_visualizer. Restored in reverse
// order. AddRef'd interfaces are Released here after the OMSet call.
struct VizSavedState {
    ID3D11RenderTargetView*       rtvs[8]  = {};
    ID3D11DepthStencilView*       dsv      = nullptr;
    D3D11_VIEWPORT                vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    UINT                          num_vps  = 0;
    D3D11_PRIMITIVE_TOPOLOGY      topo     = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D11InputLayout*            layout   = nullptr;
    ID3D11Buffer*                 vb0      = nullptr;
    UINT                          vb0_stride = 0;
    UINT                          vb0_offset = 0;
    ID3D11Buffer*                 ib       = nullptr;
    DXGI_FORMAT                   ib_fmt   = DXGI_FORMAT_UNKNOWN;
    UINT                          ib_offset = 0;
    ID3D11VertexShader*           vs       = nullptr;
    ID3D11PixelShader*            ps       = nullptr;
    ID3D11ShaderResourceView*     ps_srv0  = nullptr;
    ID3D11SamplerState*           ps_samp0 = nullptr;
    ID3D11BlendState*             blend    = nullptr;
    FLOAT                         blend_factor[4] = {0,0,0,0};
    UINT                          sample_mask = 0xffffffffu;
    ID3D11DepthStencilState*      dss      = nullptr;
    UINT                          stencil_ref = 0;
    ID3D11RasterizerState*        raster   = nullptr;
};

void viz_save(ID3D11DeviceContext* ctx, VizSavedState& s)
{
    ctx->OMGetRenderTargets(8, s.rtvs, &s.dsv);

    s.num_vps = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    ctx->RSGetViewports(&s.num_vps, s.vps);

    ctx->IAGetPrimitiveTopology(&s.topo);
    ctx->IAGetInputLayout(&s.layout);
    ctx->IAGetVertexBuffers(0, 1, &s.vb0, &s.vb0_stride, &s.vb0_offset);
    ctx->IAGetIndexBuffer(&s.ib, &s.ib_fmt, &s.ib_offset);

    ctx->VSGetShader(&s.vs, nullptr, nullptr);
    ctx->PSGetShader(&s.ps, nullptr, nullptr);
    ctx->PSGetShaderResources(0, 1, &s.ps_srv0);
    ctx->PSGetSamplers(0, 1, &s.ps_samp0);

    ctx->OMGetBlendState(&s.blend, s.blend_factor, &s.sample_mask);
    ctx->OMGetDepthStencilState(&s.dss, &s.stencil_ref);
    ctx->RSGetState(&s.raster);
}

void viz_restore(ID3D11DeviceContext* ctx, VizSavedState& s)
{
    ctx->RSSetState(s.raster);
    ctx->OMSetDepthStencilState(s.dss, s.stencil_ref);
    ctx->OMSetBlendState(s.blend, s.blend_factor, s.sample_mask);

    ctx->PSSetSamplers(0, 1, &s.ps_samp0);
    ctx->PSSetShaderResources(0, 1, &s.ps_srv0);
    ctx->PSSetShader(s.ps, nullptr, 0);
    ctx->VSSetShader(s.vs, nullptr, 0);

    ctx->IASetIndexBuffer(s.ib, s.ib_fmt, s.ib_offset);
    ID3D11Buffer* vbufs[1] = { s.vb0 };
    UINT          strides[1] = { s.vb0_stride };
    UINT          offsets[1] = { s.vb0_offset };
    ctx->IASetVertexBuffers(0, 1, vbufs, strides, offsets);
    ctx->IASetInputLayout(s.layout);
    ctx->IASetPrimitiveTopology(s.topo);

    ctx->RSSetViewports(s.num_vps, s.vps);
    ctx->OMSetRenderTargets(8, s.rtvs, s.dsv);

    if (s.raster)   s.raster->Release();
    if (s.dss)      s.dss->Release();
    if (s.blend)    s.blend->Release();
    if (s.ps_samp0) s.ps_samp0->Release();
    if (s.ps_srv0)  s.ps_srv0->Release();
    if (s.ps)       s.ps->Release();
    if (s.vs)       s.vs->Release();
    if (s.ib)       s.ib->Release();
    if (s.vb0)      s.vb0->Release();
    if (s.layout)   s.layout->Release();
    if (s.dsv)      s.dsv->Release();
    for (UINT i = 0; i < 8; ++i) if (s.rtvs[i]) s.rtvs[i]->Release();
}

} // namespace

void poll_hotkeys()
{
    // Shift+6 with edge detection. GetAsyncKeyState's high bit = currently down.
    const bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
    const bool six   = (GetAsyncKeyState('6')     & 0x8000) != 0;
    const bool down  = shift && six;
    if (down && !g_viz_prev_key_down) {
        const bool now = !g_viz_enabled.load(std::memory_order_acquire);
        g_viz_enabled.store(now, std::memory_order_release);
        mhfx::log::info("stencil-viz: %s", now ? "ENABLED" : "disabled");
    }
    g_viz_prev_key_down = down;
}

bool visualizer_enabled()
{
    return g_viz_enabled.load(std::memory_order_acquire);
}

void set_visualizer_enabled(bool on)
{
    g_viz_enabled.store(on, std::memory_order_release);
}

void render_visualizer(ID3D11DeviceContext* ctx, IDXGISwapChain* sc,
                       UINT bb_width, UINT bb_height)
{
    if (!g_viz_enabled.load(std::memory_order_acquire)) return;
    if (!ctx || !sc) return;
    if (!g_ready.load(std::memory_order_acquire))       return;     // need mask SRV
    if (bb_width == 0 || bb_height == 0)                return;

    // Lazy-create visualizer pipeline state on first enable.
    if (!g_viz_ready.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lk(g_viz_mtx);
        if (!g_viz_ready.load(std::memory_order_relaxed)) {
            ID3D11Device* dev = nullptr;
            ctx->GetDevice(&dev);
            if (!dev) return;
            const bool ok = create_visualizer_state_locked(dev);
            dev->Release();
            if (!ok) {
                release_visualizer_state_locked();
                return;
            }
            g_viz_ready.store(true, std::memory_order_release);
            mhfx::log::info("stencil-viz: pipeline state ready");
        }
    }

    ID3D11RenderTargetView* bb_rtv = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_viz_mtx);
        ID3D11Device* dev = nullptr;
        ctx->GetDevice(&dev);
        bb_rtv = ensure_bb_rtv_locked(dev, sc);
        if (dev) dev->Release();
    }
    if (!bb_rtv) return;

    // Preview rectangle: bottom-right corner, 1/4 size of backbuffer.
    const FLOAT prev_w = static_cast<FLOAT>(bb_width)  * 0.25f;
    const FLOAT prev_h = static_cast<FLOAT>(bb_height) * 0.25f;
    const FLOAT prev_x = static_cast<FLOAT>(bb_width)  - prev_w - 10.f;
    const FLOAT prev_y = static_cast<FLOAT>(bb_height) - prev_h - 10.f;

    VizSavedState s;
    viz_save(ctx, s);

    // Bind our pipeline.
    ctx->OMSetRenderTargets(1, &bb_rtv, nullptr);

    D3D11_VIEWPORT vp = {};
    vp.TopLeftX = prev_x;
    vp.TopLeftY = prev_y;
    vp.Width    = prev_w;
    vp.Height   = prev_h;
    vp.MinDepth = 0.f;
    vp.MaxDepth = 1.f;
    ctx->RSSetViewports(1, &vp);

    ctx->IASetInputLayout(nullptr);
    ID3D11Buffer* nullbuf  = nullptr;
    UINT          zero_u32 = 0;
    ctx->IASetVertexBuffers(0, 1, &nullbuf, &zero_u32, &zero_u32);
    ctx->IASetIndexBuffer(nullptr, DXGI_FORMAT_UNKNOWN, 0);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    ctx->VSSetShader(g_viz_vs, nullptr, 0);
    ctx->PSSetShader(g_viz_ps, nullptr, 0);

    ID3D11ShaderResourceView* srv = g_mask_srv;
    ctx->PSSetShaderResources(0, 1, &srv);
    ctx->PSSetSamplers(0, 1, &g_viz_sampler);

    const FLOAT one[4] = {1, 1, 1, 1};
    ctx->OMSetBlendState(g_blend_overwrite, one, 0xffffffffu);
    ctx->OMSetDepthStencilState(g_dss_no_test, 0);
    ctx->RSSetState(g_viz_raster);

    ctx->Draw(3, 0);

    // Unbind our SRV before restoring (avoid a hazard warning if the game
    // re-uses slot 0 with a binding that aliases the mask).
    ID3D11ShaderResourceView* null_srv = nullptr;
    ctx->PSSetShaderResources(0, 1, &null_srv);

    viz_restore(ctx, s);
}

} // namespace mhfx::pipeline::stencil

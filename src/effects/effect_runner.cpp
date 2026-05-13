// effect_runner.cpp — Phase 3b post-process pipeline implementation.
// See effect_runner.hpp for design rationale.

#include "effect_runner.hpp"
#include "../core/logger.hpp"
#include "../pipeline/stencil_mask.hpp"
#include "../runtime/shader_compiler.hpp"

#include <windows.h>
#include <atomic>
#include <cstring>
#include <mutex>

namespace mhfx::effects {

namespace {

// ── State ───────────────────────────────────────────────────────────────────

std::atomic<bool>           g_sepia_enabled       { false };
bool                        g_sepia_prev_key_down = false;
std::atomic<float>          g_intensity_atomic    { 1.0f };  // [0,1]
std::atomic<int>            g_debug_mode_atomic   { 0 };      // 0=normal, 1=red, 2=mask, 3=tag-overlay

std::atomic<bool>           g_pipeline_ready      { false };
std::mutex                  g_mtx;

// ── Hot-reload state ─────────────────────────────────────────────────────────
//
// Try the dev source path first so editing the .hlsl file in the repo Just
// Works without a copy step. If that's not present (e.g. on someone else's
// machine), fall back to a sibling of the deployed dxgi.dll, then finally to
// the built-in inline shader (kPSSepia, defined below).
constexpr const char* kSepiaShaderDevPath =
    "C:\\Users\\Marius\\Dev\\MariusHybridFX\\shaders\\sepia.ps.hlsl";

std::atomic<bool>     g_auto_reload  { false };
std::atomic<uint64_t> g_last_mtime   { 0 };
std::atomic<uint32_t> g_reload_seq   { 0 };  // incremented on every successful reload

// Pipeline objects (compiled lazily on first toggle-on).
ID3D11VertexShader*         g_vs            = nullptr;
ID3D11PixelShader*          g_ps_sepia      = nullptr;
ID3D11SamplerState*         g_sampler       = nullptr;
ID3D11BlendState*           g_blend         = nullptr;
ID3D11DepthStencilState*    g_dss           = nullptr;
ID3D11RasterizerState*      g_raster        = nullptr;
ID3D11Buffer*               g_cb_params     = nullptr;   // 16-byte CB

// Per-resolution resources.
ID3D11Texture2D*            g_shadow_tex    = nullptr;
ID3D11ShaderResourceView*   g_shadow_srv    = nullptr;

// Scene-clean snapshot: a copy of the BB taken just BEFORE the first UI
// draw of the frame fires. Lets the sepia PS recover the pristine scene
// (without UI bleed) and lerp back to the live BB where pixels differ.
ID3D11Texture2D*            g_scene_clean_tex = nullptr;
ID3D11ShaderResourceView*   g_scene_clean_srv = nullptr;
std::atomic<bool>           g_scene_clean_captured { false };

// Raw BB resource pointer (kept for pointer-equality only — never
// dereferenced from this storage). Updated when ensure_per_res grabs the
// BB and on every resize. The hooks layer uses is_bb_resource() in the
// Draw* hot path to decide when the game is rendering on the BB.
std::atomic<ID3D11Resource*> g_bb_resource_ptr { nullptr };

// Counter of Draw* calls observed with the BB as RT0 this frame. Reset
// from clear_for_new_frame(). The first such call (prev == 0) is the
// post-FX composite; we snapshot AFTER it completes — see notify_bb_draw.
std::atomic<uint32_t>       g_bb_draw_count { 0 };
DXGI_FORMAT                 g_shadow_fmt    = DXGI_FORMAT_UNKNOWN;
UINT                        g_shadow_w      = 0;
UINT                        g_shadow_h      = 0;

ID3D11RenderTargetView*     g_bb_rtv        = nullptr;

// ── Helpers ─────────────────────────────────────────────────────────────────

template <class T> void safe_release(T*& p) { if (p) { p->Release(); p = nullptr; } }

void release_pipeline_locked()
{
    g_pipeline_ready.store(false, std::memory_order_release);
    safe_release(g_cb_params);
    safe_release(g_raster);
    safe_release(g_dss);
    safe_release(g_blend);
    safe_release(g_sampler);
    safe_release(g_ps_sepia);
    safe_release(g_vs);
}

void release_per_res_locked()
{
    safe_release(g_bb_rtv);
    safe_release(g_shadow_srv);
    safe_release(g_shadow_tex);
    safe_release(g_scene_clean_srv);
    safe_release(g_scene_clean_tex);
    g_shadow_w = g_shadow_h = 0;
    g_scene_clean_captured.store(false, std::memory_order_release);
    g_bb_resource_ptr.store(nullptr, std::memory_order_release);
    g_bb_draw_count.store(0, std::memory_order_release);
    g_shadow_fmt = DXGI_FORMAT_UNKNOWN;
}

// Same fullscreen-triangle VS as the stencil visualizer; duplicated so this
// module is self-contained.
constexpr const char* kFullscreenVS =
    "struct VS_OUT { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "VS_OUT VSMain(uint id : SV_VertexID) {\n"
    "    VS_OUT o;\n"
    "    o.uv  = float2((id << 1) & 2, id & 2);\n"
    "    o.pos = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);\n"
    "    return o;\n"
    "}\n";

// BB-diff sepia (inline fallback used only when the on-disk .hlsl is missing).
// Mirrors shaders/sepia.ps.hlsl — see that file for full doc comments.
constexpr const char* kPSSepia =
    "Texture2D       scene_with_ui : register(t0);\n"
    "Texture2D<float> mask         : register(t1);\n"
    "Texture2D       scene_clean   : register(t2);\n"
    "SamplerState     samp         : register(s0);\n"
    "cbuffer Params : register(b0) { float4 params; };  // x=intensity y=dbg\n"
    "float4 PSMain(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {\n"
    "    float4 cur  = scene_with_ui.Sample(samp, uv);\n"
    "    float4 snap = scene_clean.Sample  (samp, uv);\n"
    "    float diff      = length(cur.rgb - snap.rgb);\n"
    "    float ui_amount = smoothstep(0.005, 0.05, diff);\n"
    "    int dbg = (int)params.y;\n"
    "    if (dbg == 1) return float4(1, 0, 0, 1);\n"
    "    if (dbg == 2) return float4(ui_amount, ui_amount, ui_amount, 1);\n"
    "    if (dbg == 3) return uv.x < 0.5 ? snap : cur;\n"
    "    float3 sp = float3(\n"
    "        dot(snap.rgb, float3(0.393, 0.769, 0.189)),\n"
    "        dot(snap.rgb, float3(0.349, 0.686, 0.168)),\n"
    "        dot(snap.rgb, float3(0.272, 0.534, 0.131)));\n"
    "    float3 scene_out = lerp(snap.rgb, sp, saturate(params.x));\n"
    "    float3 col       = lerp(scene_out, cur.rgb, ui_amount);\n"
    "    return float4(col, cur.a);\n"
    "}\n";

// Compile the sepia PS preferring the on-disk dev path, falling back to the
// inline kPSSepia. Returns the bytecode + a flag telling the caller which
// source was used (so it can log appropriately).
struct PsCompileResult
{
    mhfx::runtime::CompiledBlob blob;
    bool                        from_file = false;
    uint64_t                    mtime     = 0;
};

PsCompileResult compile_sepia_ps()
{
    PsCompileResult out;
    const uint64_t mt = mhfx::runtime::file_mtime(kSepiaShaderDevPath);
    if (mt != 0) {
        out.blob = mhfx::runtime::compile_from_file(
            kSepiaShaderDevPath, "PSMain", "ps_5_0");
        if (out.blob.ok()) {
            out.from_file = true;
            out.mtime     = mt;
            return out;
        }
        // File present but compile failed -> log and fall back to inline.
        mhfx::log::error("fx: sepia file compile failed: %s",
                         out.blob.error_log.c_str());
    }
    out.blob = mhfx::runtime::compile_from_source(kPSSepia, "PSMain", "ps_5_0");
    return out;
}

bool create_pipeline_locked(ID3D11Device* dev)
{
    auto vs = mhfx::runtime::compile_from_source(kFullscreenVS, "VSMain", "vs_5_0");
    if (!vs.ok()) {
        mhfx::log::error("fx: VS compile failed: %s", vs.error_log.c_str());
        return false;
    }
    HRESULT hr = dev->CreateVertexShader(vs.bytecode.data(), vs.bytecode.size(),
                                         nullptr, &g_vs);
    if (FAILED(hr) || !g_vs) {
        mhfx::log::error("fx: CreateVertexShader hr=0x%08lX", hr);
        return false;
    }

    PsCompileResult ps = compile_sepia_ps();
    if (!ps.blob.ok()) {
        mhfx::log::error("fx: PS sepia compile failed: %s",
                         ps.blob.error_log.c_str());
        return false;
    }
    hr = dev->CreatePixelShader(ps.blob.bytecode.data(), ps.blob.bytecode.size(),
                                nullptr, &g_ps_sepia);
    if (FAILED(hr) || !g_ps_sepia) {
        mhfx::log::error("fx: CreatePixelShader hr=0x%08lX", hr);
        return false;
    }
    g_last_mtime.store(ps.mtime, std::memory_order_release);
    mhfx::log::info("fx: sepia PS source=%s",
                    ps.from_file ? kSepiaShaderDevPath : "<inline>");

    D3D11_SAMPLER_DESC sd = {};
    sd.Filter         = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU       = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV       = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW       = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sd.MaxLOD         = D3D11_FLOAT32_MAX;
    hr = dev->CreateSamplerState(&sd, &g_sampler);
    if (FAILED(hr) || !g_sampler) return false;

    D3D11_BLEND_DESC bd = {};
    bd.RenderTarget[0].BlendEnable           = FALSE;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    hr = dev->CreateBlendState(&bd, &g_blend);
    if (FAILED(hr) || !g_blend) return false;

    D3D11_DEPTH_STENCIL_DESC dsd = {};
    dsd.DepthEnable    = FALSE;
    dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    dsd.StencilEnable  = FALSE;
    hr = dev->CreateDepthStencilState(&dsd, &g_dss);
    if (FAILED(hr) || !g_dss) return false;

    D3D11_RASTERIZER_DESC rd = {};
    rd.FillMode              = D3D11_FILL_SOLID;
    rd.CullMode              = D3D11_CULL_NONE;
    rd.FrontCounterClockwise = FALSE;
    rd.DepthClipEnable       = TRUE;
    hr = dev->CreateRasterizerState(&rd, &g_raster);
    if (FAILED(hr) || !g_raster) return false;

    // 16-byte dynamic CB for the intensity float (HLSL aligns float to 16).
    D3D11_BUFFER_DESC cbd = {};
    cbd.ByteWidth      = 16;
    cbd.Usage          = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags      = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    hr = dev->CreateBuffer(&cbd, nullptr, &g_cb_params);
    if (FAILED(hr) || !g_cb_params) return false;

    g_pipeline_ready.store(true, std::memory_order_release);
    return true;
}

bool ensure_per_res_locked(ID3D11Device* dev, IDXGISwapChain* sc,
                           UINT w, UINT h)
{
    if (g_bb_rtv && g_shadow_tex && g_shadow_w == w && g_shadow_h == h) {
        return true;
    }

    release_per_res_locked();

    // Backbuffer RTV.
    ID3D11Texture2D* bb = nullptr;
    HRESULT hr = sc->GetBuffer(0, __uuidof(ID3D11Texture2D),
                               reinterpret_cast<void**>(&bb));
    if (FAILED(hr) || !bb) {
        mhfx::log::error("fx: GetBuffer(0) hr=0x%08lX", hr);
        return false;
    }

    D3D11_TEXTURE2D_DESC bbd = {};
    bb->GetDesc(&bbd);

    // Stash the raw resource pointer for pointer-equality checks in the
    // Draw* hot path. We keep just the value, not an extra refcount —
    // the swapchain owns the BB until ResizeBuffers / device teardown.
    g_bb_resource_ptr.store(static_cast<ID3D11Resource*>(bb),
                            std::memory_order_release);

    hr = dev->CreateRenderTargetView(bb, nullptr, &g_bb_rtv);
    bb->Release();
    if (FAILED(hr) || !g_bb_rtv) {
        mhfx::log::error("fx: CreateRenderTargetView hr=0x%08lX", hr);
        return false;
    }

    // Shadow texture: same format/size, used as the source of the post-pass.
    // BIND_SHADER_RESOURCE so we can sample it. No render-target bind here —
    // we only ever copy INTO it, never draw INTO it.
    D3D11_TEXTURE2D_DESC sd = {};
    sd.Width            = w;
    sd.Height           = h;
    sd.MipLevels        = 1;
    sd.ArraySize        = 1;
    sd.Format           = bbd.Format;
    sd.SampleDesc.Count = 1;
    sd.Usage            = D3D11_USAGE_DEFAULT;
    sd.BindFlags        = D3D11_BIND_SHADER_RESOURCE;
    hr = dev->CreateTexture2D(&sd, nullptr, &g_shadow_tex);
    if (FAILED(hr) || !g_shadow_tex) {
        mhfx::log::error("fx: shadow CreateTexture2D %ux%u fmt=%u hr=0x%08lX",
                         w, h, static_cast<unsigned>(bbd.Format), hr);
        release_per_res_locked();
        return false;
    }

    hr = dev->CreateShaderResourceView(g_shadow_tex, nullptr, &g_shadow_srv);
    if (FAILED(hr) || !g_shadow_srv) {
        mhfx::log::error("fx: shadow CreateSRV hr=0x%08lX", hr);
        release_per_res_locked();
        return false;
    }

    // Scene-clean texture: identical layout to shadow_tex.
    hr = dev->CreateTexture2D(&sd, nullptr, &g_scene_clean_tex);
    if (FAILED(hr) || !g_scene_clean_tex) {
        mhfx::log::error("fx: scene_clean CreateTexture2D hr=0x%08lX", hr);
        release_per_res_locked();
        return false;
    }
    hr = dev->CreateShaderResourceView(g_scene_clean_tex, nullptr, &g_scene_clean_srv);
    if (FAILED(hr) || !g_scene_clean_srv) {
        mhfx::log::error("fx: scene_clean CreateSRV hr=0x%08lX", hr);
        release_per_res_locked();
        return false;
    }
    g_scene_clean_captured.store(false, std::memory_order_release);

    g_shadow_w   = w;
    g_shadow_h   = h;
    g_shadow_fmt = bbd.Format;
    mhfx::log::info("fx: per-res ready (%ux%u fmt=%u)", w, h,
                    static_cast<unsigned>(bbd.Format));
    return true;
}

// State we trample over during render(). Restored in reverse order.
struct SavedState {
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
    ID3D11ShaderResourceView*     ps_srv[2] = {};
    ID3D11SamplerState*           ps_samp0 = nullptr;
    ID3D11Buffer*                 ps_cb0   = nullptr;
    ID3D11BlendState*             blend    = nullptr;
    FLOAT                         blend_factor[4] = {0,0,0,0};
    UINT                          sample_mask = 0xffffffffu;
    ID3D11DepthStencilState*      dss      = nullptr;
    UINT                          stencil_ref = 0;
    ID3D11RasterizerState*        raster   = nullptr;
};

void state_save(ID3D11DeviceContext* ctx, SavedState& s)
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
    ctx->PSGetShaderResources(0, 2, s.ps_srv);
    ctx->PSGetSamplers(0, 1, &s.ps_samp0);
    ctx->PSGetConstantBuffers(0, 1, &s.ps_cb0);
    ctx->OMGetBlendState(&s.blend, s.blend_factor, &s.sample_mask);
    ctx->OMGetDepthStencilState(&s.dss, &s.stencil_ref);
    ctx->RSGetState(&s.raster);
}

void state_restore(ID3D11DeviceContext* ctx, SavedState& s)
{
    ctx->RSSetState(s.raster);
    ctx->OMSetDepthStencilState(s.dss, s.stencil_ref);
    ctx->OMSetBlendState(s.blend, s.blend_factor, s.sample_mask);
    ctx->PSSetConstantBuffers(0, 1, &s.ps_cb0);
    ctx->PSSetSamplers(0, 1, &s.ps_samp0);
    ctx->PSSetShaderResources(0, 2, s.ps_srv);
    ctx->PSSetShader(s.ps, nullptr, 0);
    ctx->VSSetShader(s.vs, nullptr, 0);
    ctx->IASetIndexBuffer(s.ib, s.ib_fmt, s.ib_offset);
    ID3D11Buffer* vbufs[1] = { s.vb0 };
    UINT stride[1]  = { s.vb0_stride };
    UINT offsets[1] = { s.vb0_offset };
    ctx->IASetVertexBuffers(0, 1, vbufs, stride, offsets);
    ctx->IASetInputLayout(s.layout);
    ctx->IASetPrimitiveTopology(s.topo);
    ctx->RSSetViewports(s.num_vps, s.vps);
    ctx->OMSetRenderTargets(8, s.rtvs, s.dsv);

    if (s.raster)   s.raster->Release();
    if (s.dss)      s.dss->Release();
    if (s.blend)    s.blend->Release();
    if (s.ps_cb0)   s.ps_cb0->Release();
    if (s.ps_samp0) s.ps_samp0->Release();
    for (int i = 0; i < 2; ++i) if (s.ps_srv[i]) s.ps_srv[i]->Release();
    if (s.ps)       s.ps->Release();
    if (s.vs)       s.vs->Release();
    if (s.ib)       s.ib->Release();
    if (s.vb0)      s.vb0->Release();
    if (s.layout)   s.layout->Release();
    if (s.dsv)      s.dsv->Release();
    for (UINT i = 0; i < 8; ++i) if (s.rtvs[i]) s.rtvs[i]->Release();
}

} // namespace

// ── Public API ──────────────────────────────────────────────────────────────

void poll_hotkeys()
{
    const bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
    const bool key   = (GetAsyncKeyState('7')     & 0x8000) != 0;
    const bool down  = shift && key;
    if (down && !g_sepia_prev_key_down) {
        const bool now = !g_sepia_enabled.load(std::memory_order_acquire);
        g_sepia_enabled.store(now, std::memory_order_release);
        mhfx::log::info("fx-sepia: %s", now ? "ENABLED" : "disabled");
    }
    g_sepia_prev_key_down = down;
}

bool enabled()
{
    return g_sepia_enabled.load(std::memory_order_acquire);
}

void set_enabled(bool on)
{
    g_sepia_enabled.store(on, std::memory_order_release);
}

float intensity()
{
    return g_intensity_atomic.load(std::memory_order_acquire);
}

void set_intensity(float v)
{
    if (v < 0.f) v = 0.f;
    if (v > 1.f) v = 1.f;
    g_intensity_atomic.store(v, std::memory_order_release);
}

int  debug_mode()         { return g_debug_mode_atomic.load(std::memory_order_acquire); }
void set_debug_mode(int m){ g_debug_mode_atomic.store(m, std::memory_order_release);   }

// ── Hot-reload ──────────────────────────────────────────────────────────────

bool reload_sepia_ps(std::string* out_error)
{
    if (!g_pipeline_ready.load(std::memory_order_acquire)) {
        if (out_error) *out_error = "fx pipeline not initialised yet";
        return false;
    }

    PsCompileResult ps = compile_sepia_ps();
    if (!ps.blob.ok()) {
        if (out_error) *out_error = ps.blob.error_log;
        mhfx::log::error("fx-reload: compile failed: %s",
                         ps.blob.error_log.c_str());
        return false;
    }

    ID3D11Device* dev = nullptr;
    {
        // Borrow the device from any currently held PS — robust across
        // toggles. ID3D11DeviceChild::GetDevice is always available.
        ID3D11PixelShader* probe = nullptr;
        {
            std::lock_guard<std::mutex> lk(g_mtx);
            probe = g_ps_sepia;
            if (probe) probe->AddRef();
        }
        if (!probe) {
            if (out_error) *out_error = "no live PS to clone device from";
            return false;
        }
        probe->GetDevice(&dev);
        probe->Release();
    }
    if (!dev) {
        if (out_error) *out_error = "GetDevice returned null";
        return false;
    }

    ID3D11PixelShader* fresh = nullptr;
    HRESULT hr = dev->CreatePixelShader(ps.blob.bytecode.data(),
                                        ps.blob.bytecode.size(),
                                        nullptr, &fresh);
    dev->Release();
    if (FAILED(hr) || !fresh) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "CreatePixelShader hr=0x%08lX", hr);
        if (out_error) *out_error = buf;
        mhfx::log::error("fx-reload: %s", buf);
        return false;
    }

    // Atomic swap.
    ID3D11PixelShader* old = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        old = g_ps_sepia;
        g_ps_sepia = fresh;
    }
    if (old) old->Release();

    g_last_mtime.store(ps.mtime, std::memory_order_release);
    g_reload_seq.fetch_add(1, std::memory_order_acq_rel);
    if (out_error) out_error->clear();
    mhfx::log::info("fx-reload: sepia PS swapped (source=%s, %u bytes)",
                    ps.from_file ? "file" : "<inline>",
                    static_cast<unsigned>(ps.blob.bytecode.size()));
    return true;
}

void poll_auto_reload()
{
    if (!g_auto_reload.load(std::memory_order_acquire)) return;
    if (!g_pipeline_ready.load(std::memory_order_acquire)) return;

    const uint64_t mt = mhfx::runtime::file_mtime(kSepiaShaderDevPath);
    if (mt == 0) return;   // file not present, nothing to watch
    const uint64_t prev = g_last_mtime.load(std::memory_order_acquire);
    if (mt == prev) return;

    // Pre-store mtime BEFORE reload so a failed reload (compile error)
    // doesn't loop trying to recompile every frame. The user must save the
    // file again to trigger another attempt.
    g_last_mtime.store(mt, std::memory_order_release);
    std::string err;
    reload_sepia_ps(&err);
}

bool     auto_reload_enabled()        { return g_auto_reload.load(std::memory_order_acquire); }
void     set_auto_reload_enabled(bool on) { g_auto_reload.store(on, std::memory_order_release); }
uint32_t reload_seq()                 { return g_reload_seq.load(std::memory_order_acquire); }

// ── BB-diff masking ─────────────────────────────────────────────────────────

void capture_scene_clean(ID3D11DeviceContext* ctx, IDXGISwapChain* sc)
{
    if (!ctx || !sc) return;
    if (g_scene_clean_captured.load(std::memory_order_acquire)) return;
    if (!g_pipeline_ready.load(std::memory_order_acquire))      return;

    // Lock to avoid racing with on_resize() which can release the texture.
    std::lock_guard<std::mutex> lk(g_mtx);
    if (!g_scene_clean_tex) return;
    if (g_scene_clean_captured.load(std::memory_order_relaxed)) return;

    ID3D11Texture2D* bb = nullptr;
    HRESULT hr = sc->GetBuffer(0, __uuidof(ID3D11Texture2D),
                               reinterpret_cast<void**>(&bb));
    if (FAILED(hr) || !bb) return;
    ctx->CopyResource(g_scene_clean_tex, bb);
    bb->Release();

    g_scene_clean_captured.store(true, std::memory_order_release);
}

void clear_for_new_frame()
{
    g_scene_clean_captured.store(false, std::memory_order_release);
    g_bb_draw_count.store(0,           std::memory_order_release);
}

void set_bb_resource_ptr(ID3D11Resource* ptr)
{
    g_bb_resource_ptr.store(ptr, std::memory_order_release);
}

bool is_bb_resource(ID3D11Resource* ptr)
{
    return ptr != nullptr
        && ptr == g_bb_resource_ptr.load(std::memory_order_acquire);
}

void notify_bb_draw(ID3D11DeviceContext* ctx, IDXGISwapChain* sc)
{
    // Cheap fast-path when the snapshot is already done.
    if (g_scene_clean_captured.load(std::memory_order_acquire)) return;

    const uint32_t prev = g_bb_draw_count.fetch_add(1, std::memory_order_acq_rel);

    // After the FIRST BB draw of the frame: that draw is almost certainly
    // the post-FX composite blit (a single fullscreen triangle that copies
    // the post-processed image onto the swapchain BB). Everything after
    // that is UI/HUD/NUI and must be preserved by the BB-diff in the
    // sepia PS. We do not snapshot before further BB draws because each
    // subsequent BB draw deposits UI pixels.
    if (prev == 0) {
        capture_scene_clean(ctx, sc);
    }
}

void on_resize(UINT /*width*/, UINT /*height*/)
{
    std::lock_guard<std::mutex> lk(g_mtx);
    release_per_res_locked();   // recreated next render() with new bb size
}

void release_resources()
{
    std::lock_guard<std::mutex> lk(g_mtx);
    release_per_res_locked();
    release_pipeline_locked();
}

void render(ID3D11DeviceContext* ctx, IDXGISwapChain* sc,
            UINT bb_width, UINT bb_height)
{
    if (!enabled())                                  return;
    if (!ctx || !sc || bb_width == 0 || bb_height == 0) return;

    ID3D11ShaderResourceView* mask = mhfx::pipeline::stencil::mask_srv();
    if (!mask) return;   // mask not ready yet

    // Lazy-init pipeline + per-resolution resources (single-threaded but
    // we still hold the mutex for safety against on_resize racing).
    {
        std::lock_guard<std::mutex> lk(g_mtx);

        if (!g_pipeline_ready.load(std::memory_order_relaxed)) {
            ID3D11Device* dev = nullptr;
            ctx->GetDevice(&dev);
            if (!dev) return;
            const bool ok = create_pipeline_locked(dev);
            dev->Release();
            if (!ok) {
                release_pipeline_locked();
                return;
            }
            mhfx::log::info("fx: pipeline ready (sepia tint)");
        }

        ID3D11Device* dev2 = nullptr;
        ctx->GetDevice(&dev2);
        const bool per_res_ok = ensure_per_res_locked(dev2, sc, bb_width, bb_height);
        if (dev2) dev2->Release();
        if (!per_res_ok) return;
    }

    // Snapshot the backbuffer into the shadow texture so we can sample it.
    // The destination is non-MSAA same-format → ResolveSubresource not needed.
    ID3D11Resource* bb_res = nullptr;
    {
        ID3D11Texture2D* bb_tex = nullptr;
        HRESULT hr = sc->GetBuffer(0, __uuidof(ID3D11Texture2D),
                                   reinterpret_cast<void**>(&bb_tex));
        if (FAILED(hr) || !bb_tex) return;
        bb_res = bb_tex;   // keep as Resource* for CopyResource
    }

    // BB-diff masking fallback: if we never saw a UI draw this frame (no
    // boundary triggered), assume the entire BB is "scene only" so the
    // diff in the PS evaluates to 0 everywhere → sepia applies fully.
    // This also avoids reading stale snapshot data from a previous frame.
    if (!g_scene_clean_captured.load(std::memory_order_acquire)) {
        ctx->CopyResource(g_scene_clean_tex, bb_res);
        // We deliberately do NOT set g_scene_clean_captured here — the next
        // frame's UI tracker should still snapshot at the proper boundary.
    }

    ctx->CopyResource(g_shadow_tex, bb_res);
    bb_res->Release();

    SavedState s;
    state_save(ctx, s);

    // Bind our pipeline.
    ctx->OMSetRenderTargets(1, &g_bb_rtv, nullptr);

    D3D11_VIEWPORT vp = {};
    vp.Width    = static_cast<FLOAT>(bb_width);
    vp.Height   = static_cast<FLOAT>(bb_height);
    vp.MaxDepth = 1.f;
    ctx->RSSetViewports(1, &vp);

    ctx->IASetInputLayout(nullptr);
    ID3D11Buffer* nullbuf  = nullptr;
    UINT          zero_u32 = 0;
    ctx->IASetVertexBuffers(0, 1, &nullbuf, &zero_u32, &zero_u32);
    ctx->IASetIndexBuffer(nullptr, DXGI_FORMAT_UNKNOWN, 0);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    ctx->VSSetShader(g_vs, nullptr, 0);
    ctx->PSSetShader(g_ps_sepia, nullptr, 0);

    // Upload current intensity + debug mode into the dynamic CB.
    D3D11_MAPPED_SUBRESOURCE mp = {};
    if (SUCCEEDED(ctx->Map(g_cb_params, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp)) && mp.pData) {
        const float intensity = g_intensity_atomic.load(std::memory_order_acquire);
        const float dbg_mode  = static_cast<float>(
            g_debug_mode_atomic.load(std::memory_order_acquire));
        float buf[4] = { intensity, dbg_mode, 0.f, 0.f };
        std::memcpy(mp.pData, buf, sizeof(buf));
        ctx->Unmap(g_cb_params, 0);
    }
    ctx->PSSetConstantBuffers(0, 1, &g_cb_params);

    // t0=BB-with-UI snapshot, t1=stencil UI mask (legacy), t2=BB-without-UI snapshot.
    // The sepia PS uses t0 vs t2 diff to derive a pixel-perfect UI mask.
    ID3D11ShaderResourceView* srvs[3] = { g_shadow_srv, mask, g_scene_clean_srv };
    ctx->PSSetShaderResources(0, 3, srvs);
    ctx->PSSetSamplers(0, 1, &g_sampler);

    const FLOAT one[4] = {1, 1, 1, 1};
    ctx->OMSetBlendState(g_blend, one, 0xffffffffu);
    ctx->OMSetDepthStencilState(g_dss, 0);
    ctx->RSSetState(g_raster);

    ctx->Draw(3, 0);

    // Heartbeat: log once every ~120 frames so we know render() actually
    // submits the draw (rather than silently bailing on some null check).
    {
        static std::atomic<uint64_t> hb_counter{0};
        const uint64_t n = hb_counter.fetch_add(1, std::memory_order_relaxed);
        if ((n % 120) == 0) {
            const float v = g_intensity_atomic.load(std::memory_order_acquire);
            mhfx::log::info("fx-sepia: drew #%llu intensity=%.2f bb=%ux%u",
                            static_cast<unsigned long long>(n), v,
                            g_shadow_w, g_shadow_h);
        }
    }

    // Unbind our SRVs to avoid hazard warnings in the next pass.
    ID3D11ShaderResourceView* null_srvs[3] = { nullptr, nullptr, nullptr };
    ctx->PSSetShaderResources(0, 3, null_srvs);

    state_restore(ctx, s);
}

} // namespace mhfx::effects

// sepia.ps.hlsl — BB-diff sepia post-process pixel shader.
//
// Hot-reload: edit this file and click "Reload sepia shader" in the menu
// (or enable "Auto-reload"). The plugin DLL never needs to be rebuilt.
//
// === Strategy ===
// Instead of fragile per-draw UI tagging, we keep two snapshots of the
// backbuffer and detect UI pixels by **comparing them**:
//
//   t0  scene_with_ui  : BB at the moment of post-process (game frame, full)
//   t2  scene_clean    : BB captured *just before the FIRST UI draw* fires
//                        → contains the scene only, no UI overlay
//
// Pixels where the two match are pure scene (sepia them). Pixels that have
// changed between the two snapshots are UI overlay (preserve verbatim).
//
// t1 (mask) is the legacy stencil_mask SRV; still bound for the visualizer
// debug mode but unused by the normal sepia path.
//
// Debug modes (params.y):
//   0  normal sepia (BB-diff masked)
//   1  force pure red on EVERY pixel  (proves the pass is being submitted)
//   2  greyscale UI mask derived from BB diff
//   3  side-by-side: left half = scene_clean, right half = scene_with_ui

Texture2D        scene_with_ui : register(t0);
Texture2D<float> mask          : register(t1);
Texture2D        scene_clean   : register(t2);
SamplerState     samp          : register(s0);

cbuffer Params : register(b0)
{
    float4 params;   // x = intensity, y = debug_mode, z, w reserved
};

float4 PSMain(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    float4 cur  = scene_with_ui.Sample(samp, uv);
    float4 snap = scene_clean.Sample  (samp, uv);

    // Per-pixel UI amount in [0..1]: 0 = identical to scene, 1 = UI overlay.
    // smoothstep gives a soft edge for sub-pixel anti-aliased UI.
    float diff      = length(cur.rgb - snap.rgb);
    float ui_amount = smoothstep(0.005, 0.05, diff);

    int dbg = (int)params.y;
    if (dbg == 1) return float4(1, 0, 0, 1);
    if (dbg == 2) return float4(ui_amount, ui_amount, ui_amount, 1);
    if (dbg == 3) return uv.x < 0.5 ? snap : cur;

    // Sepia of the *clean* scene so UI pixels never bleed into the tint.
    float3 sepia = float3(
        dot(snap.rgb, float3(0.393, 0.769, 0.189)),
        dot(snap.rgb, float3(0.349, 0.686, 0.168)),
        dot(snap.rgb, float3(0.272, 0.534, 0.131)));

    // Blend: where ui_amount = 1, output the live BB (UI preserved).
    //        where ui_amount = 0, output sepia(snap) scaled by intensity.
    float3 scene_out = lerp(snap.rgb, sepia, saturate(params.x));
    float3 col       = lerp(scene_out, cur.rgb, ui_amount);

    return float4(col, cur.a);
}

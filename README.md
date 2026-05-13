# MariusHybridFX

Hybrid ENB/ReShade-style D3D11 plugin for FiveM (GTA V / RAGE).

Standalone ASI; no ReShade dependency. Hooks DXGI + D3D11 directly to gain
access to the RAGE GBuffer (HDR, Albedo, Normal, Specular, Depth) and place a
stencil mask on every UI/NUI pixel, so screen-space effects (SSAO, Bloom HDR,
SSR) never bleed onto the phone, inventory, HUD or map.

## Architecture

```
plugins/MariusHybridFX.asi
        |
        +-- core/        DllMain, MinHook plumbing, vtable probing, logger
        +-- pipeline/    frame phase tracking, VS hash registry, stencil mask
        +-- runtime/     HLSL compiler wrapper + cache
        +-- effects/     SSAO, Bloom HDR, SSR
```

## Build

Requires Visual Studio 2022 + CMake >= 3.20.

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
powershell -File .\deploy.ps1            # copy to FiveM/plugins
powershell -File .\deploy.ps1 -Watch     # keep deploying on every rebuild
```

## Roadmap

| Phase | Status   | Goal                                                          |
|-------|----------|---------------------------------------------------------------|
| 0     | ✅ done   | Scaffold + CMake + MinHook vendored                           |
| 1     | pending  | DXGI Present hook (sanity log)                                |
| 2     | pending  | VS bytecode hash registry + F10 dump                          |
| 3     | pending  | Stencil mask (DSV + DSS, debug magenta overlay)               |
| 4     | pending  | GBuffer tap (capture SRVs in OMSetRenderTargets)              |
| 5     | pending  | SSAO (first real effect)                                      |
| 6     | pending  | Bloom HDR (pre-tonemap, on RAGEGBufferHDR)                    |
| 7     | pending  | SSR (screen-space reflections)                                |

## Log file

Runtime log goes to:
`%LOCALAPPDATA%\FiveM\FiveM.app\plugins\MariusHybridFX.log`

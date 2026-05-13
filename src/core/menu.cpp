// menu.cpp — Dear ImGui overlay menu. See menu.hpp for design.

#include "menu.hpp"
#include "logger.hpp"
#include "device_state.hpp"
#include "../effects/effect_runner.hpp"
#include "../pipeline/stencil_mask.hpp"

#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>

#include <windows.h>
#include <MinHook.h>
#include <atomic>
#include <cstring>
#include <mutex>
#include <string>

// Provided by imgui_impl_win32.cpp (forward declared as in the official samples).
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(
    HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace mhfx::core::menu {

namespace {

std::atomic<bool>           g_initialized   { false };
std::atomic<bool>           g_visible       { false };
bool                        g_prev_key_down = false;

HWND                        g_hwnd          = nullptr;
WNDPROC                     g_orig_wndproc  = nullptr;

ID3D11RenderTargetView*     g_bb_rtv        = nullptr;

std::mutex                  g_mtx;

// ── Raw Input gate (blocks GTA camera from seeing mouse deltas) ──────────────
//
// GTA V reads the mouse via Raw Input (WM_INPUT → GetRawInputData), not via
// WM_MOUSEMOVE. Swallowing WM_MOUSE* in WndProc is therefore not enough to
// stop the camera from moving while ImGui is focused. We install a MinHook
// on user32!GetRawInputData and zero the mouse deltas + buttons when the
// menu is visible and io.WantCaptureMouse.
typedef UINT (WINAPI* PFN_GetRawInputData)(
    HRAWINPUT hRawInput, UINT uiCommand, LPVOID pData, PUINT pcbSize, UINT cbSizeHeader);
PFN_GetRawInputData         g_orig_get_raw_input_data = nullptr;

UINT WINAPI Hooked_GetRawInputData(
    HRAWINPUT hRI, UINT uiCommand, LPVOID pData, PUINT pcbSize, UINT cbSizeHeader)
{
    const UINT ret = g_orig_get_raw_input_data(hRI, uiCommand, pData, pcbSize, cbSizeHeader);
    if (!g_visible.load(std::memory_order_acquire)) return ret;
    if (uiCommand != RID_INPUT || !pData) return ret;
    if (ret == (UINT)-1) return ret;

    auto* ri = static_cast<RAWINPUT*>(pData);
    ImGuiIO& io = ImGui::GetIO();

    if (ri->header.dwType == RIM_TYPEMOUSE && io.WantCaptureMouse) {
        ri->data.mouse.lLastX        = 0;
        ri->data.mouse.lLastY        = 0;
        ri->data.mouse.usButtonFlags = 0;
        ri->data.mouse.usButtonData  = 0;
    }
    else if (ri->header.dwType == RIM_TYPEKEYBOARD && io.WantCaptureKeyboard) {
        // Mark as a make/break of a key that the game won't react to (0)
        // so the input pipeline still consumes the event but no game
        // action fires. We don't simply zero VKey because some engines
        // crash on VK=0; instead force a release of a harmless scroll lock.
        ri->data.keyboard.VKey      = 0;
        ri->data.keyboard.Flags     = RI_KEY_BREAK;
        ri->data.keyboard.MakeCode  = 0;
        ri->data.keyboard.Message   = WM_KEYUP;
    }
    return ret;
}

bool install_raw_input_hook()
{
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (!user32) return false;
    FARPROC addr = GetProcAddress(user32, "GetRawInputData");
    if (!addr) return false;
    MH_STATUS s = MH_CreateHook(reinterpret_cast<LPVOID>(addr),
                                reinterpret_cast<LPVOID>(&Hooked_GetRawInputData),
                                reinterpret_cast<LPVOID*>(&g_orig_get_raw_input_data));
    if (s != MH_OK && s != MH_ERROR_ALREADY_CREATED) {
        mhfx::log::error("menu: MH_CreateHook(GetRawInputData) status=%d", s);
        return false;
    }
    if (MH_EnableHook(reinterpret_cast<LPVOID>(addr)) != MH_OK) {
        mhfx::log::error("menu: MH_EnableHook(GetRawInputData) failed");
        return false;
    }
    mhfx::log::info("menu: GetRawInputData hooked at %p", addr);
    return true;
}

template <class T> void safe_release(T*& p) { if (p) { p->Release(); p = nullptr; } }

LRESULT CALLBACK MenuWndProc(HWND h, UINT msg, WPARAM w, LPARAM l)
{
    if (g_initialized.load(std::memory_order_acquire)) {
        // Always forward to ImGui so it can update its IO state. Returning
        // value of the handler is best-ignored here; we decide swallow vs
        // forward based on io.WantCapture* below.
        ImGui_ImplWin32_WndProcHandler(h, msg, w, l);

        if (g_visible.load(std::memory_order_acquire)) {
            ImGuiIO& io = ImGui::GetIO();
            const bool is_mouse =  msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST;
            const bool is_kbd   =  msg == WM_KEYDOWN    || msg == WM_KEYUP
                                || msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP
                                || msg == WM_CHAR;
            if (is_mouse && io.WantCaptureMouse)    return 0;
            if (is_kbd   && io.WantCaptureKeyboard) return 0;
        }
    }
    // Fall through: original game WndProc handles the message.
    return CallWindowProcW(g_orig_wndproc, h, msg, w, l);
}

bool ensure_bb_rtv_locked(ID3D11Device* dev, IDXGISwapChain* sc)
{
    if (g_bb_rtv) return true;
    if (!dev || !sc) return false;

    ID3D11Texture2D* bb = nullptr;
    HRESULT hr = sc->GetBuffer(0, __uuidof(ID3D11Texture2D),
                               reinterpret_cast<void**>(&bb));
    if (FAILED(hr) || !bb) {
        mhfx::log::error("menu: GetBuffer(0) hr=0x%08lX", hr);
        return false;
    }
    hr = dev->CreateRenderTargetView(bb, nullptr, &g_bb_rtv);
    bb->Release();
    if (FAILED(hr) || !g_bb_rtv) {
        mhfx::log::error("menu: CreateRenderTargetView hr=0x%08lX", hr);
        return false;
    }
    return true;
}

} // namespace

bool ensure_init(ID3D11Device* dev, ID3D11DeviceContext* ctx, IDXGISwapChain* sc)
{
    if (g_initialized.load(std::memory_order_acquire)) return true;
    if (!dev || !ctx || !sc) return false;

    std::lock_guard<std::mutex> lk(g_mtx);
    if (g_initialized.load(std::memory_order_relaxed)) return true;

    DXGI_SWAP_CHAIN_DESC d = {};
    if (FAILED(sc->GetDesc(&d)) || !d.OutputWindow) {
        mhfx::log::error("menu: no HWND from swapchain");
        return false;
    }
    HWND hwnd = d.OutputWindow;

    IMGUI_CHECKVERSION();
    if (!ImGui::CreateContext()) {
        mhfx::log::error("menu: ImGui::CreateContext failed");
        return false;
    }
    ImGuiIO& io = ImGui::GetIO();
    // We don't want ImGui to write imgui.ini in the FiveM/plugins directory.
    io.IniFilename = nullptr;
    // The game keeps the OS cursor hidden in-flight; we draw our own software
    // cursor whenever the menu is visible (toggled in render()).
    io.MouseDrawCursor = false;

    ImGui::StyleColorsDark();
    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 4.f;
    style.FrameRounding  = 3.f;
    style.GrabRounding   = 3.f;
    style.Alpha          = 0.95f;

    if (!ImGui_ImplWin32_Init(hwnd)) {
        mhfx::log::error("menu: ImGui_ImplWin32_Init failed");
        ImGui::DestroyContext();
        return false;
    }
    if (!ImGui_ImplDX11_Init(dev, ctx)) {
        mhfx::log::error("menu: ImGui_ImplDX11_Init failed");
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        return false;
    }

    if (!ensure_bb_rtv_locked(dev, sc)) {
        mhfx::log::error("menu: BB RTV creation failed");
        ImGui_ImplDX11_Shutdown();
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        return false;
    }

    g_hwnd          = hwnd;
    g_orig_wndproc  = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(hwnd, GWLP_WNDPROC,
                          reinterpret_cast<LONG_PTR>(MenuWndProc)));
    if (!g_orig_wndproc) {
        mhfx::log::error("menu: SetWindowLongPtrW failed: 0x%08lX", GetLastError());
        // Continue anyway — ImGui will still render but mouse/keyboard input
        // won't reach it. User-visible side: menu shows but is read-only.
    }

    // Block GTA's Raw Input mouse deltas while the menu is open. Failure is
    // non-fatal: the menu still shows, but the camera will wobble.
    install_raw_input_hook();

    g_initialized.store(true, std::memory_order_release);
    mhfx::log::info("menu: initialized (hwnd=%p, prev_wndproc=%p)",
                    hwnd, g_orig_wndproc);
    return true;
}

void poll_hotkeys()
{
    const bool down = (GetAsyncKeyState(VK_INSERT) & 0x8000) != 0;
    if (down && !g_prev_key_down) {
        const bool now = !g_visible.load(std::memory_order_acquire);
        g_visible.store(now, std::memory_order_release);
        mhfx::log::info("menu: %s", now ? "VISIBLE" : "hidden");
    }
    g_prev_key_down = down;
}

bool visible()
{
    return g_visible.load(std::memory_order_acquire);
}

void on_resize(UINT /*width*/, UINT /*height*/)
{
    std::lock_guard<std::mutex> lk(g_mtx);
    safe_release(g_bb_rtv);   // recreated lazily next render()
}

void render(ID3D11DeviceContext* ctx, IDXGISwapChain* sc,
            UINT bb_width, UINT bb_height)
{
    if (!g_initialized.load(std::memory_order_acquire)) return;
    if (!g_visible.load(std::memory_order_acquire))     return;
    if (!ctx || !sc || bb_width == 0 || bb_height == 0) return;

    // Make sure we have a backbuffer RTV to draw into.
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        if (!g_bb_rtv) {
            ID3D11Device* dev = nullptr;
            ctx->GetDevice(&dev);
            const bool ok = ensure_bb_rtv_locked(dev, sc);
            if (dev) dev->Release();
            if (!ok) return;
        }
    }

    // Software cursor: ImGui draws its own arrow whenever the menu is up.
    // Sync this every frame because Begin()/End() doesn't toggle it for us.
    ImGui::GetIO().MouseDrawCursor = true;

    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();

    ImGui::SetNextWindowPos(ImVec2(20, 20), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(420, 460), ImGuiCond_FirstUseEver);
    if (ImGui::Begin("MariusHybridFX")) {
        ImGui::TextColored(ImVec4(0.4f, 1.f, 0.6f, 1.f),
                           "UI-masked post-process");
        ImGui::TextDisabled("Press INSERT to toggle this menu");
        ImGui::Separator();

        if (ImGui::CollapsingHeader("Effects", ImGuiTreeNodeFlags_DefaultOpen)) {
            bool sepia = mhfx::effects::enabled();
            if (ImGui::Checkbox("Sepia tint  (Shift+7)", &sepia)) {
                mhfx::effects::set_enabled(sepia);
            }
            float intensity = mhfx::effects::intensity();
            if (ImGui::SliderFloat("Intensity", &intensity, 0.f, 1.f, "%.2f")) {
                mhfx::effects::set_intensity(intensity);
            }
            ImGui::TextDisabled("UI/NUI pixels are preserved automatically.");

            const char* modes[] = {
                "Normal sepia",
                "DEBUG: force red",
                "DEBUG: mask greyscale",
                "DEBUG: mask overlay (R=UI, B=scene)",
            };
            int dbg = mhfx::effects::debug_mode();
            if (ImGui::Combo("Shader debug", &dbg, modes,
                             IM_ARRAYSIZE(modes))) {
                mhfx::effects::set_debug_mode(dbg);
            }

            ImGui::Spacing();
            ImGui::Separator();
            ImGui::TextColored(ImVec4(1.f, 0.85f, 0.4f, 1.f),
                               "Hot-reload (no FiveM restart)");

            static std::string s_last_error;
            if (ImGui::Button("Reload sepia shader")) {
                if (!mhfx::effects::reload_sepia_ps(&s_last_error)) {
                    // Error already populated in s_last_error.
                }
            }
            ImGui::SameLine();
            bool auto_reload = mhfx::effects::auto_reload_enabled();
            if (ImGui::Checkbox("Auto on file save", &auto_reload)) {
                mhfx::effects::set_auto_reload_enabled(auto_reload);
            }
            ImGui::Text("Reloads since boot: %u",
                        mhfx::effects::reload_seq());
            if (!s_last_error.empty()) {
                ImGui::TextWrapped("Last error: %s", s_last_error.c_str());
                if (ImGui::SmallButton("Clear error")) s_last_error.clear();
            }
        }

        if (ImGui::CollapsingHeader("Debug", ImGuiTreeNodeFlags_DefaultOpen)) {
            bool viz = mhfx::pipeline::stencil::visualizer_enabled();
            if (ImGui::Checkbox("UI mask visualizer  (Shift+6)", &viz)) {
                mhfx::pipeline::stencil::set_visualizer_enabled(viz);
            }
            ImGui::Text("Mask state: %s",
                        mhfx::pipeline::stencil::ready() ? "ready" : "off");

            // Live tag-source toggles: untick to see which UI shader is
            // responsible for a fullscreen mask (typically NUI/CEF).
            ImGui::Separator();
            ImGui::TextColored(ImVec4(1.f, 0.7f, 0.7f, 1.f),
                               "UI mask sources (live)");
            uint32_t flags = mhfx::pipeline::stencil::tag_sources_mask();
            const auto stats = mhfx::pipeline::stencil::last_frame_stats();

            auto src_checkbox = [&flags, &stats](const char* label,
                                                 uint32_t bit,
                                                 uint32_t count) {
                bool on = (flags & bit) != 0;
                if (ImGui::Checkbox(label, &on)) {
                    if (on) flags |=  bit;
                    else    flags &= ~bit;
                    mhfx::pipeline::stencil::set_tag_sources_mask(flags);
                }
                ImGui::SameLine();
                ImGui::TextDisabled("(%u/frame)", count);
            };
            src_checkbox("NUI / CEF",
                         mhfx::pipeline::stencil::TAG_NUI_CEF,
                         stats.nui_cef);
            src_checkbox("RageUI native",
                         mhfx::pipeline::stencil::TAG_RAGE_NATIVE,
                         stats.rage_native);
            src_checkbox("RageUI background",
                         mhfx::pipeline::stencil::TAG_RAGE_BG,
                         stats.rage_bg);

            ImGui::Text("Tagged draws total: %llu  (%u this frame)",
                        static_cast<unsigned long long>(
                            mhfx::pipeline::stencil::tagged_draws_total()),
                        stats.total_this_frame);
        }

        if (ImGui::CollapsingHeader("Stats", ImGuiTreeNodeFlags_DefaultOpen)) {
            auto& s = mhfx::core::state();
            ImGui::Text("Frame:      %llu",
                        static_cast<unsigned long long>(
                            s.frame.load(std::memory_order_relaxed)));
            ImGui::Text("Resolution: %u x %u  (fmt=%u)",
                        s.width, s.height,
                        static_cast<unsigned>(s.bb_format));
            ImGuiIO& io = ImGui::GetIO();
            ImGui::Text("ImGui FPS:  %.1f", io.Framerate);
        }

        if (ImGui::CollapsingHeader("Hotkeys")) {
            ImGui::BulletText("Insert      toggle this menu");
            ImGui::BulletText("Shift+6     UI-mask visualizer");
            ImGui::BulletText("Shift+7     sepia tint");
            ImGui::BulletText("Shift+1..5  draw-killer (debug)");
        }
    }
    ImGui::End();

    ImGui::Render();

    // Bind the backbuffer RTV before submitting ImGui draw data.
    ctx->OMSetRenderTargets(1, &g_bb_rtv, nullptr);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
}

void shutdown()
{
    if (!g_initialized.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lk(g_mtx);
    if (!g_initialized.load(std::memory_order_relaxed)) return;

    if (g_hwnd && g_orig_wndproc) {
        SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC,
                          reinterpret_cast<LONG_PTR>(g_orig_wndproc));
    }

    safe_release(g_bb_rtv);
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();

    g_initialized.store(false, std::memory_order_release);
    g_hwnd         = nullptr;
    g_orig_wndproc = nullptr;
}

} // namespace mhfx::core::menu

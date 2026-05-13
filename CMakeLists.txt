cmake_minimum_required(VERSION 3.20)
project(MariusHybridFX
    LANGUAGES C CXX
    VERSION   0.1.0
    DESCRIPTION "Hybrid ENB/ReShade plugin for FiveM (RAGE/D3D11)")

# --- Global -------------------------------------------------------------------
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
    add_compile_options(/W4 /permissive- /Zc:__cplusplus /MP)
    add_compile_definitions(WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
    # Static CRT so the .asi is single-file deployable.
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# --- Third-party : MinHook ----------------------------------------------------
# MinHook ships its own CMakeLists; build it as a static lib subproject.
set(MINHOOK_BUILD_TESTS  OFF CACHE BOOL "" FORCE)
set(MINHOOK_BUILD_SHARED OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/minhook EXCLUDE_FROM_ALL)

# --- Third-party : Dear ImGui (vendored, v1.91.5) ----------------------------
# Used for the in-game overlay menu (effect toggles, sliders, stats).
# Compiled directly into the plugin DLL — no separate static lib because
# we want control over the warning level (W1 to silence ImGui internals).
set(IMGUI_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/imgui)
set(IMGUI_SOURCES
    ${IMGUI_DIR}/imgui.cpp
    ${IMGUI_DIR}/imgui_draw.cpp
    ${IMGUI_DIR}/imgui_tables.cpp
    ${IMGUI_DIR}/imgui_widgets.cpp
    ${IMGUI_DIR}/backends/imgui_impl_dx11.cpp
    ${IMGUI_DIR}/backends/imgui_impl_win32.cpp
)
# ImGui has a few harmless C26819 / C4456 warnings at /W4. Drop to /W1 so
# our own /W4 still applies to mhfx code only.
if(MSVC)
    set_source_files_properties(${IMGUI_SOURCES} PROPERTIES COMPILE_FLAGS "/W1")
endif()

# --- MariusHybridFX (the .asi plugin) -----------------------------------------
set(HFX_SOURCES
    src/dllmain.cpp

    src/core/logger.hpp
    src/core/logger.cpp
    src/core/device_state.hpp
    src/core/device_state.cpp
    src/core/hooks.hpp
    src/core/hooks.cpp
    src/core/vtable_probe.hpp
    src/core/vtable_probe.cpp
    src/core/dxgi_proxy.hpp
    src/core/dxgi_proxy.cpp
    src/core/marker.hpp
    src/core/marker.cpp
    src/core/draw_killer.hpp
    src/core/draw_killer.cpp
    src/core/menu.hpp
    src/core/menu.cpp

    src/pipeline/frame_tracker.hpp
    src/pipeline/frame_tracker.cpp
    src/pipeline/vs_registry.hpp
    src/pipeline/vs_registry.cpp
    src/pipeline/ps_registry.hpp
    src/pipeline/ps_registry.cpp
    src/pipeline/stencil_mask.hpp
    src/pipeline/stencil_mask.cpp

    src/runtime/shader_compiler.hpp
    src/runtime/shader_compiler.cpp

    src/effects/effect_runner.hpp
    src/effects/effect_runner.cpp

    ${IMGUI_SOURCES}
)

add_library(MariusHybridFX SHARED ${HFX_SOURCES})

target_include_directories(MariusHybridFX PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/minhook/include
    ${IMGUI_DIR}
    ${IMGUI_DIR}/backends
)

target_link_libraries(MariusHybridFX PRIVATE
    minhook
    d3d11
    d3dcompiler
    dxguid
)

# We ship as dxgi.dll — a transparent proxy over system32\dxgi.dll. FiveM's
# plugin loader imports our dxgi.dll in preference to the system one (same
# mechanism that ReShade uses). See src/core/dxgi_proxy.cpp for the forwarder.
#
# - OUTPUT_NAME         -> runtime artefact filename: dxgi.dll
# - ARCHIVE_OUTPUT_NAME -> import library filename: MariusHybridFX.lib
#   (must differ so it doesn't collide with the Windows SDK's dxgi.lib)
#
# We do NOT link against dxgi.lib because every one of its exports we care
# about is re-implemented in dxgi_proxy.cpp as a forwarder stub.
set_target_properties(MariusHybridFX PROPERTIES
    SUFFIX ".dll"
    OUTPUT_NAME         "dxgi"
    ARCHIVE_OUTPUT_NAME "MariusHybridFX"
)

# Optional: copy to FiveM/plugins on each build (commented; use deploy.ps1).
# add_custom_command(TARGET MariusHybridFX POST_BUILD
#     COMMAND ${CMAKE_COMMAND} -E copy_if_different
#         $<TARGET_FILE:MariusHybridFX>
#         "$ENV{LOCALAPPDATA}/FiveM/FiveM.app/plugins/$<TARGET_FILE_NAME:MariusHybridFX>")

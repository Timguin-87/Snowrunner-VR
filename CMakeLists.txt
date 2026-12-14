cmake_minimum_required(VERSION 3.24)
project(snowrunner_vr LANGUAGES CXX ASM_MASM)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "SnowRunner is x64 — configure with -A x64")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Dynamic CRT (/MD) to match the FetchContent'd OpenXR loader; the VC++ 2015+
# runtime (MSVCP140) is present on all supported Windows 11 targets.

include(FetchContent)

FetchContent_Declare(minhook
    GIT_REPOSITORY https://github.com/TsudaKageyu/minhook.git
    GIT_TAG        v1.3.4
)

# Static loader so we don't have to ship openxr_loader.dll next to the game exe.
set(DYNAMIC_LOADER OFF CACHE BOOL "" FORCE)
FetchContent_Declare(openxr
    GIT_REPOSITORY https://github.com/KhronosGroup/OpenXR-SDK.git
    GIT_TAG        release-1.1.36
)

# In-game settings overlay. Ships no CMakeLists.txt of its own -- its sources
# are added directly to dxgi_proxy below instead of linked as a target.
FetchContent_Declare(imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG        v1.92.9b
)

FetchContent_MakeAvailable(minhook openxr imgui)

add_library(dxgi_proxy SHARED
    src/proxy/dllmain.cpp
    src/proxy/dxgi_proxy.cpp
    src/proxy/dxgi_stubs.asm
    src/proxy/dxgi.def
    src/common/log.cpp
    src/common/crash_log.cpp
    src/common/config.cpp
    src/hooks/pattern_scan.cpp
    src/hooks/game_addresses.cpp
    src/hooks/frame_sync.cpp
    src/hooks/swapchain_hook.cpp
    src/hooks/resolution_hook.cpp
    src/hooks/input_block.cpp
    src/hooks/camera_hook.cpp
    src/hooks/cbuffer_hook.cpp
    src/hooks/viewbuild_hook.cpp
    src/hooks/depth_probe.cpp
    src/hooks/ui_hook.cpp
    src/hooks/shader_cull.cpp
    src/hooks/camera_fov.cpp
    src/hooks/marker_camera.cpp
    src/hooks/menu_hook.cpp
    src/render/dibr.cpp
    src/render/reproject.cpp
    src/render/mirror_mask.cpp
    src/render/rigid_mask.cpp
    src/render/ui_layer.cpp
    src/render/cursor_overlay.cpp
    src/render/smudge_layer.cpp
    src/render/winch_layer.cpp
    src/render/frame_dump.cpp
    src/render/dlss.cpp
    src/render/fsr.cpp
    src/render/motion_field.cpp
    src/render/motion_overlay.cpp
    src/render/sharpen.cpp
    src/xr/xr_mirror.cpp
    src/xr/xr_input.cpp
    # Dear ImGui (no CMakeLists.txt upstream; compiled directly into this target)
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp
)

set_target_properties(dxgi_proxy PROPERTIES OUTPUT_NAME "dxgi" PREFIX "")
# A LINKER MAP, because the crash handler reports module+offset (see
# common/crash_log.h) and this is what turns an offset from somebody else's log
# back into a function. Keep the map for any build that is given out.
target_link_options(dxgi_proxy PRIVATE /MAP)
target_include_directories(dxgi_proxy PRIVATE src ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends)
target_compile_definitions(dxgi_proxy PRIVATE
    WIN32_LEAN_AND_MEAN NOMINMAX
    XR_USE_GRAPHICS_API_D3D11 XR_USE_PLATFORM_WIN32
    IMGUI_IMPL_WIN32_DISABLE_GAMEPAD   # we poll XInput ourselves once/frame (menu_hook.cpp);
                                       # this avoids a second, redundant XInputGetState call.
)
# Deliberately NOT linking dxgi.lib — the real dxgi.dll is resolved at runtime
# from System32 so the proxy never binds to itself.
# dxguid supplies GUID_SysKeyboard/GUID_SysMouse, which input_block.cpp uses to
# name the game's DirectInput devices in its log. Still no dinput8 link — every
# DirectInput entry point is reached through a hook, never called directly.
target_link_libraries(dxgi_proxy PRIVATE minhook openxr_loader d3d11 d3dcompiler
                                        windowscodecs ole32 xinput psapi dxguid)

# NVIDIA DLSS (render/dlss.cpp). NOTHING OF NVIDIA'S IS IN THIS TREE: the
# SDK's headers and its dynamic-CRT (/MD) library are downloaded at configure
# time from NVIDIA's own release tag on GitHub into the build directory, and
# each file is checked against the SHA-256 below. No network, a changed file,
# or -DSRVR_DLSS=OFF: the DLL builds with DLSS compiled out. The DLSS runtime,
# nvngx_dlss.dll, is never fetched -- players download it themselves and put it
# next to SnowRunner.exe (README).
option(SRVR_DLSS "Build with NVIDIA DLSS (downloads NVIDIA's DLSS SDK headers and library at configure time)" ON)
set(DLSS_SDK_TAG "v310.9.16")
set(DLSS_SDK_DIR "${CMAKE_BINARY_DIR}/_deps/dlss_sdk-${DLSS_SDK_TAG}")
set(DLSS_SDK_FILES
    "include/nvsdk_ngx.h|dc38e7467cf415379c9d12ae1b6e4a494c453ed92720fb53e92aecb523e7b848"
    "include/nvsdk_ngx_defs.h|ea23f33497cd274860d1c25a97644fce807dcb0037c594547203343103fad03e"
    "include/nvsdk_ngx_params.h|943bc8cc5cdae03b6303016fbad3183636f2335ae27a2d18776798c3b4efabbc"
    "include/nvsdk_ngx_loader.h|abdf5f66a692620538357d29fdf78e3e2a677ee8140b7a638962ecb766585e75"
    "include/nvsdk_ngx_helpers.h|5bcbadfe7478b802cf6d3aca4dc5ddd7d0889b99726e69c63f9e9bd555f44471"
    "include/nvsdk_ngx_helpers_d3d.h|ec75224f36ed6580baaf250fa83620405ad81a1d98c2c436654a0c9cf6a6b8ba"
    "include/nvsdk_ngx_helpers_cuda.h|f2851a76107bdf4fbcb7b261f3c35573c312d8ecb4bc18fb02d9e2cec7705042"
    "lib/Windows_x86_64/x64/nvsdk_ngx_d.lib|bc43df9ec032004fde681d3e3afd01cde239e03a0125b822e88674c84287f99c")
set(dlss_ok FALSE)
if(SRVR_DLSS)
    set(dlss_ok TRUE)
    foreach(entry IN LISTS DLSS_SDK_FILES)
        string(REPLACE "|" ";" parts "${entry}")
        list(GET parts 0 rel)
        list(GET parts 1 want)
        get_filename_component(name "${rel}" NAME)
        if(rel MATCHES "^include/")
            set(dst "${DLSS_SDK_DIR}/include/${name}")
        else()
            set(dst "${DLSS_SDK_DIR}/lib/${name}")
        endif()
        if(NOT EXISTS "${dst}")
            file(DOWNLOAD "https://raw.githubusercontent.com/NVIDIA/DLSS/${DLSS_SDK_TAG}/${rel}"
                 "${dst}" STATUS st)
            list(GET st 0 code)
            if(NOT code EQUAL 0)
                message(WARNING "DLSS SDK: could not download ${rel} (${st}) -- DLSS compiled out")
                file(REMOVE "${dst}")
                set(dlss_ok FALSE)
                break()
            endif()
        endif()
        file(SHA256 "${dst}" got)
        if(NOT got STREQUAL want)
            message(WARNING "DLSS SDK: ${rel} does not match its pinned SHA-256 -- DLSS compiled out")
            file(REMOVE "${dst}")
            set(dlss_ok FALSE)
            break()
        endif()
    endforeach()
endif()
if(dlss_ok)
    target_include_directories(dxgi_proxy PRIVATE "${DLSS_SDK_DIR}/include")
    target_link_libraries(dxgi_proxy PRIVATE "${DLSS_SDK_DIR}/lib/nvsdk_ngx_d.lib")
    target_compile_definitions(dxgi_proxy PRIVATE SRVR_HAVE_DLSS=1)
    message(STATUS "DLSS SDK ${DLSS_SDK_TAG}: DLSS compiled in")
else()
    target_compile_definitions(dxgi_proxy PRIVATE SRVR_HAVE_DLSS=0)
    message(STATUS "DLSS: compiled out")
endif()

# AMD FSR 3 and 4 (render/fsr.cpp), the same way: NOTHING OF AMD'S IS IN THIS
# TREE. Four MIT-licensed API headers of AMD's FSR SDK are downloaded at
# configure time from its release tag on GitHub, into the build directory with
# the SDK's own folder layout (they include each other by relative path), and
# each is checked against the SHA-256 below. Nothing is linked: the mod loads
# AMD's DLLs at run time, and those -- amd_fidelityfx_loader_dx12.dll and
# amd_fidelityfx_upscaler_dx12.dll -- are never fetched; players put them next
# to SnowRunner.exe themselves (README). No network, a changed file, or
# -DSRVR_FSR=OFF: the DLL builds with FSR compiled out.
option(SRVR_FSR "Build with AMD FSR (downloads four API headers of AMD's FSR SDK at configure time)" ON)
set(FSR_SDK_TAG "v2.4.0")
set(FSR_SDK_DIR "${CMAKE_BINARY_DIR}/_deps/fsr_sdk-${FSR_SDK_TAG}")
set(FSR_SDK_FILES
    "Kits/FidelityFX/api/include/ffx_api.h|4d9dcf243ef5efbf03340a02f16b51a22053243a22e8a9a0b3ce91c26982b4bf"
    "Kits/FidelityFX/api/include/ffx_api_types.h|53f07c113a9ba493f297656e4481b6539aed0afc9f3cc8da682aa477d270c46c"
    "Kits/FidelityFX/api/include/dx12/ffx_api_dx12.h|c9afbc3c4c673723e9e5369a666f0ff54560543b5a93537f8ff453bf1c3bf530"
    "Kits/FidelityFX/upscalers/include/ffx_upscale.h|13091e7fe5fd9c82b1fb7c044b9f08f664d9653f599d2ea500738709236fca4d")
set(fsr_ok FALSE)
if(SRVR_FSR)
    set(fsr_ok TRUE)
    foreach(entry IN LISTS FSR_SDK_FILES)
        string(REPLACE "|" ";" parts "${entry}")
        list(GET parts 0 rel)
        list(GET parts 1 want)
        set(dst "${FSR_SDK_DIR}/${rel}")
        if(NOT EXISTS "${dst}")
            file(DOWNLOAD "https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/${FSR_SDK_TAG}/${rel}"
                 "${dst}" STATUS st)
            list(GET st 0 code)
            if(NOT code EQUAL 0)
                message(WARNING "FSR SDK: could not download ${rel} (${st}) -- FSR compiled out")
                file(REMOVE "${dst}")
                set(fsr_ok FALSE)
                break()
            endif()
        endif()
        file(SHA256 "${dst}" got)
        if(NOT got STREQUAL want)
            message(WARNING "FSR SDK: ${rel} does not match its pinned SHA-256 -- FSR compiled out")
            file(REMOVE "${dst}")
            set(fsr_ok FALSE)
            break()
        endif()
    endforeach()
endif()
if(fsr_ok)
    target_include_directories(dxgi_proxy PRIVATE
        "${FSR_SDK_DIR}/Kits/FidelityFX/api/include"
        "${FSR_SDK_DIR}/Kits/FidelityFX/upscalers/include")
    target_compile_definitions(dxgi_proxy PRIVATE SRVR_HAVE_FSR=1)
    message(STATUS "FSR SDK ${FSR_SDK_TAG}: FSR compiled in")
else()
    target_compile_definitions(dxgi_proxy PRIVATE SRVR_HAVE_FSR=0)
    message(STATUS "FSR: compiled out")
endif()

# --- tests -------------------------------------------------------------------
# Host-side only: this links nothing but a header, so it builds and runs on the
# dev machine with no game, no headset and no D3D device. That is the whole
# reason src/common/dibr_policy.h exists as a separate, dependency-free header
# -- see its file comment. Run with `ctest` from the build directory.
#
# GUARDED, because tests/ is not part of the published tree: a source-only
# checkout has to configure and build the DLL without it rather than fail here.
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/dibr_policy_tests.cpp")
    enable_testing()
    add_executable(dibr_policy_tests tests/dibr_policy_tests.cpp)
    target_include_directories(dibr_policy_tests PRIVATE src)
    target_compile_definitions(dibr_policy_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    add_test(NAME dibr_policy COMMAND dibr_policy_tests)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/cursor_policy_tests.cpp")
    enable_testing()
    add_executable(cursor_policy_tests tests/cursor_policy_tests.cpp)
    target_include_directories(cursor_policy_tests PRIVATE src)
    add_test(NAME cursor_policy COMMAND cursor_policy_tests)
endif()


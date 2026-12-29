#include "hooks/menu_hook.h"
#include "hooks/viewbuild_hook.h"
#include "hooks/camera_fov.h"
#include "hooks/camera_hook.h"
#include "hooks/ui_hook.h"
#include "hooks/shader_cull.h"
#include "hooks/depth_probe.h"
#include "hooks/cbuffer_hook.h"
#include "hooks/marker_camera.h"
#include "hooks/resolution_hook.h"
#include "hooks/input_block.h"
#include "common/log.h"
#include "common/config.h"
#include "render/dibr.hpp"
#include "render/frame_dump.hpp"
#include "render/ui_layer.hpp"
#include "render/smudge_layer.hpp"
#include "render/dlss.hpp"
#include "render/motion_field.hpp"
#include "render/motion_overlay.hpp"
#include "xr/xr_mirror.h"
#include "xr/xr_input.h"

#include <d3d11.h>
#include <wrl/client.h>
#include <windows.h>
#include <xinput.h>

#include <imgui.h>
#include <imgui_internal.h>   // the window list, for the headset crop (publish_drawn_rect)
#include <imgui_impl_win32.h>
#include <imgui_impl_dx11.h>

#include <MinHook.h>

#include <atomic>
#include <algorithm>
#include <cfloat>
#include <cstdlib>
#include <cmath>
#include <cstdint>
#include <string>

using Microsoft::WRL::ComPtr;

// imgui_impl_win32.h intentionally comments this declaration out (to avoid
// pulling <windows.h> into a header meant to be included from anywhere) and
// says to copy it into the .cpp that calls it.
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace hooks {
namespace {

// --- install state ---------------------------------------------------

std::atomic<bool> g_installed{false};
HWND    g_hwnd = nullptr;
WNDPROC g_origWndProc = nullptr;
ComPtr<ID3D11Device>           g_device;
ComPtr<ID3D11DeviceContext>    g_ctx;
ComPtr<ID3D11RenderTargetView> g_backbufferRtv;

// Guards the shared ImGuiContext against being touched from both the
// message-pump thread (WndProc) and the Present thread at once -- Dear
// ImGui's own FAQ requires a lock for cross-thread same-context use, and
// this codebase already has the identical hazard elsewhere (xr_mirror.cpp's
// g_poseLock, for the same reason: the camera-hook thread differs from the
// Present thread).
//
// CRITICAL_SECTION, not this project's usual SRWLOCK: ImGui_ImplWin32_WndProcHandler
// calls SetCapture()/ReleaseCapture() on mouse button messages, which
// synchronously sends WM_CAPTURECHANGED back through this SAME window's
// WndProc on the SAME thread before the original call returns -- i.e.
// Detour_WndProc legitimately re-enters itself. SRWLOCK's exclusive mode is
// NOT reentrant (a thread re-acquiring it deadlocks itself -- this is
// exactly what caused every mouse click to freeze the game).
// CRITICAL_SECTION supports same-thread reentrancy by design while still
// blocking a genuinely different thread, which is the actual property
// needed here.
CRITICAL_SECTION g_imguiLock;

std::atomic<bool> g_menuOpen{false};

// FIRST-RUN RESOLUTION, and the one thing in this file that acts on its own.
//
// The render resolution is consumed at CreateWindowExW, long before any OpenXR
// runtime exists -- so the config cannot be born with the right value. The best
// that can be done is to fill it in the moment a runtime IS reachable, write it,
// and say so. OK then applies it to the running game, the same way the slider
// does: a launch with no size chosen ('auto') still installs the window hooks a
// live apply needs (hooks::install_resolution_hooks). Where this session cannot
// resize the game at all (hooks::live_resize_available() -- fullscreen, or
// signatures that did not match), the notice asks for a restart instead.
//
// Runs from the Present tick rather than from a draw, because the menu is
// almost certainly closed when this fires and ImGui only builds draw data while
// it is open -- so this opens the menu itself. That is deliberate: a notice the
// player has to already be looking at the settings to see would never be seen
// on the launch it matters for.
std::atomic<bool> g_firstRunNotice{false};   // popup owed
bool              g_firstRunPopupShown = false;
uint32_t          g_firstRunW = 0, g_firstRunH = 0;
uint32_t          g_firstRunNativeW = 0, g_firstRunNativeH = 0;

void check_first_run_resolution()
{
    if (!vrcfg::resolution_unset()) return;

    uint32_t nativeW = 0, nativeH = 0;
    if (!xr::native_eye_size(nativeW, nativeH) || !nativeW) return;

    // 100% of the headset's own per-eye WIDTH, squared and rounded to 8 the
    // same way the slider does -- so the slider reads exactly 100% afterwards
    // instead of 99 or 101 from a value it did not produce itself.
    uint32_t e = (nativeW + 7u) & ~7u;
    if (e < 640u) e = 640u;

    hooks::set_force_resolution((int)e, (int)e);
    vrcfg::save();              // clears resolution_unset() on the way through
    g_firstRunW = e; g_firstRunH = e;
    g_firstRunNativeW = nativeW; g_firstRunNativeH = nativeH;
    g_firstRunNotice.store(true);
    g_menuOpen.store(true);     // nothing draws while it is closed
    VRLOG("resolution: first run -- wrote %ux%u to the config from the headset's "
          "native %ux%u per eye; %s", e, e, nativeW, nativeH,
          hooks::live_resize_available()
              ? "OK on the notice applies it to the running game"
              : "this session cannot resize the game, so it takes a restart");
}

// --- input blocking while the menu is open --------------------------------
// SnowRunner reads gameplay input by direct polling, not window messages --
// confirmed in testing: keys and gamepad buttons still reached the game while
// the menu was open despite Detour_WndProc already swallowing
// WM_KEY*/WM_MOUSE* messages below.
//
// THE GAMEPAD HALF IS NOT DONE HERE. input_block.cpp owns it, and its header
// carries what was actually measured about how this game reaches the pad.
// This file only POLLS the pad, for menu navigation and the toggle combo, and
// it does so through hooks::xinput_poll_self() so its own reads pass through
// the block that is silencing the game.
//
// THE KEYBOARD HALF IS UNSOLVED. The game polls GetAsyncKeyState, and hooking
// that process-wide crashed the game on startup three times -- twice with
// Steam Input and the Steam overlay ruled out, so RTSS (confirmed present and
// hooking this process; swapchain_hook.cpp has logged RTSSHooks64.dll as a
// ResizeBuffers caller in the same session) is the remaining suspect. MinHook
// reported success every time, so it was never a resolve or create failure.
//
// Those detours are gone rather than left switched off. Whatever revisits this
// needs a diagnostic first -- dump the target's first bytes before patching, to
// see whether something has already redirected it -- and a dead #if 0 block was
// not helping anyone do that. Keyboard input reaches the game while the menu is
// open until then.

// --- rebindable toggle -------------------------------------------------

std::atomic<int>      g_menuToggleVk{VK_INSERT};
std::atomic<uint32_t> g_menuToggleCombo{XINPUT_GAMEPAD_LEFT_THUMB | XINPUT_GAMEPAD_RIGHT_THUMB};

// --- mod UI scale: the WHOLE panel, not just its text ---------------------
//
// Three parts, and the slider only ever looked like a font-size control
// because two of them were missing:
//   - ImGui's own metrics: the font, and every padding, spacing and rounding
//     (ScaleAllSizes), applied from a pristine copy of the style;
//   - the widths this file spells out in pixels itself, through ui_px(), and
//     the window's own size (g_pendingWindowRescale);
//   - the size of the panel IN THE HEADSET, which follows from those: a panel
//     pixel is a fixed size there (kMenuMetresPerPx). The quad used to be a
//     fixed 0.42 m wide whatever the panel's pixel size, so a bigger UI just
//     packed more pixels into the same 0.42 m: the text grew against widgets
//     that did not, and nothing got any bigger to look at.

std::atomic<float> g_modUiScale{1.0f};
// Un-rescaled style, captured once right after StyleColorsDark() in
// install_menu_hook(); every scale change rebuilds GetStyle() from this
// baseline (ScaleAllSizes() is NOT idempotent -- reapplying it to an
// already-scaled style every frame would compound multiplicatively).
ImGuiStyle g_baseStyle;
float g_lastAppliedUiScale = -1.0f;   // force-apply on the first present

// The panel's quad in the headset: the default-width panel is this wide at
// 100%, a metre away (see build_menu_quad_layer in xr_mirror.cpp). 0.6 m was
// oversized -- it filled most of the vertical FOV and its top ran outside the
// rendered image once the composited FOV was shrunk (map view) -- so 0.42 m is
// the 100% baseline.
//
// ONE FIXED SCALE, metres per panel pixel, rather than a fixed width. The
// window used to size itself to its content and the quad stayed 0.42 m wide
// whatever that came to, so every tab with a wider line, and every popup the
// crop had to take in, packed more pixels into the same width and shrank the
// whole panel in the headset. Now a pixel is always the same size there: a
// wider window is a wider quad, and the UI size slider (which scales the
// pixels) is what makes everything bigger.
constexpr float kMenuQuadWidthM    = 0.42f;
constexpr float kMenuDefaultWidth  = 560.0f;   // px at 100% -- the 0.42 m panel
constexpr float kMenuDefaultHeight = 620.0f;
constexpr float kMenuMetresPerPx   = kMenuQuadWidthM / kMenuDefaultWidth;

// The tallest and widest the quad may be and still be seen whole, published by
// the XR side from the field of view; 0 = not known (no headset). The quad is
// head-locked, so a panel bigger than this cannot be looked at -- the window
// cannot be dragged past it, and scrolls instead.
std::atomic<float> g_menuQuadMaxHeightM{0.0f};
std::atomic<float> g_menuQuadMaxWidthM{0.0f};

// A UI size change, as new/old, to apply to the window on its next Begin: the
// window keeps its own size now, and without this a bigger UI would only cram
// the same window.
float g_pendingWindowRescale = 0.0f;

// A size this file writes in pixels, at the current UI size. Everything ImGui
// measures itself is already scaled; these are the rest.
float ui_px(float v)
{
    return v * (g_lastAppliedUiScale > 0.0f ? g_lastAppliedUiScale : 1.0f);
}

// PRESENT RATE. Measured here rather than read from ImGui's io.Framerate
// because menu_hook_update() runs on EVERY Present, including while the menu is
// closed -- so this is the game's real frame rate, not the rate with the
// overlay up and ImGui's own frame timing running.
std::atomic<float> g_fps{0.0f};

void tick_fps()
{
    static LARGE_INTEGER freq{}, last{};
    static int frames = 0;
    if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (last.QuadPart == 0) { last = now; frames = 0; return; }
    ++frames;
    const double dt = double(now.QuadPart - last.QuadPart) / double(freq.QuadPart);
    if (dt >= 0.5) {          // twice a second: settled enough to read, quick to react
        g_fps.store((float)(frames / dt));
        last = now;
        frames = 0;
    }
}

void apply_ui_scale_if_changed()
{
    const float s = g_modUiScale.load();
    if (s == g_lastAppliedUiScale)
        return;
    ImGuiStyle& style = ImGui::GetStyle();
    style = g_baseStyle;
    style.ScaleAllSizes(s);
    // style.FontScaleMain, not io.FontGlobalScale: since ImGui 1.92 the font is
    // rasterised at the size it is drawn, so this stays sharp at any scale --
    // and the old field asserts once the new one is in use.
    style.FontScaleMain = s;
    // The window grows with it, so the layout stays as it was and the panel is
    // simply bigger. Not on the first apply: the size ImGui restored was saved
    // at this scale.
    if (g_lastAppliedUiScale > 0.0f) g_pendingWindowRescale = s / g_lastAppliedUiScale;
    g_lastAppliedUiScale = s;
}

// --- rebind capture state (touched only from the Present-hook thread,
// inside menu_hook_update -- no lock needed) ------------------------

enum class RebindTarget { kNone, kKeyboard, kGamepad };
RebindTarget g_rebindTarget = RebindTarget::kNone;
bool         g_captureBaseline[256] = {};   // keys already down when kKeyboard capture began
unsigned     g_captureComboSeen = 0;        // buttons OR'd together since kGamepad capture began

void begin_keyboard_capture()
{
    for (int vk = 0; vk < 256; ++vk)
        g_captureBaseline[vk] = (::GetAsyncKeyState(vk) & 0x8000) != 0;
    g_rebindTarget = RebindTarget::kKeyboard;
}

void begin_gamepad_capture()
{
    g_captureComboSeen = 0;
    g_rebindTarget = RebindTarget::kGamepad;
}

// --------------------------------------------------------------------------
// WndProc subclass
// --------------------------------------------------------------------------

LRESULT CALLBACK Detour_WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    const bool open = g_menuOpen.load();

    // Only feed ImGui while actually open. ImGui_ImplWin32_WndProcHandler
    // queues input events internally (mouse position/buttons, key state)
    // and NewFrame() is what drains that queue -- but NewFrame() only ever
    // runs while the menu is open (menu_hook_update). Feeding it
    // unconditionally meant every ordinary game click/keypress while the
    // menu was closed sat in ImGui's queue, stale, and got played back
    // against whatever widget happened to be under that position the
    // instant the menu reopened -- exactly the "changes apply as soon as I
    // press Insert" bug. Not feeding it at all while closed means the queue
    // starts clean every time the menu opens.
    // Mouse POSITION and BUTTONS come from the capture (feed_captured_mouse), not
    // from these messages, whose positions are the held Windows cursor's. The wheel
    // and the keyboard still go through.
    const bool capturedMouseMsg =
        (msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST && msg != WM_MOUSEWHEEL && msg != WM_MOUSEHWHEEL) ||
        msg == WM_MOUSELEAVE || msg == WM_NCMOUSEMOVE || msg == WM_NCMOUSELEAVE;
    if (open && !capturedMouseMsg) {
        EnterCriticalSection(&g_imguiLock);
        ImGui_ImplWin32_WndProcHandler(hwnd, msg, wParam, lParam);
        LeaveCriticalSection(&g_imguiLock);
    }

    // Modal while open: swallow keyboard/mouse from the game entirely.
    // Everything else (WM_SIZE, WM_ACTIVATE, WM_DEVICECHANGE, ...) always
    // passes through so window management keeps working regardless of menu
    // state. NOTE: if SnowRunner reads mouse-look via raw input (WM_INPUT)
    // rather than WM_MOUSEMOVE, that path isn't covered here -- not
    // confirmed to be in use, so not preemptively handled.
    if (open &&
        ((msg >= WM_KEYFIRST && msg <= WM_KEYLAST) ||
         (msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST)))
        return 0;

    return CallWindowProcW(g_origWndProc, hwnd, msg, wParam, lParam);
}

// --------------------------------------------------------------------------
// ImGui / D3D11 backend lifecycle
// --------------------------------------------------------------------------

bool ensure_backbuffer_rtv(IDXGISwapChain* swapchain)
{
    if (g_backbufferRtv)
        return true;
    ComPtr<ID3D11Texture2D> bb;
    if (FAILED(swapchain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb)))
        return false;
    return SUCCEEDED(g_device->CreateRenderTargetView(bb.Get(), nullptr, &g_backbufferRtv));
}

// --------------------------------------------------------------------------
// Gamepad -> ImGui navigation. Targets the current, non-deprecated API
// (io.AddKeyEvent/AddKeyAnalogEvent + ImGuiKey_Gamepad*), not the pre-1.88
// io.NavInputs[] array -- mirrors imgui_impl_win32.cpp's own (disabled, see
// IMGUI_IMPL_WIN32_DISABLE_GAMEPAD in CMakeLists.txt) UpdateGamepads().
// --------------------------------------------------------------------------

void feed_gamepad_nav(const XINPUT_GAMEPAD& gp, bool connected)
{
    ImGuiIO& io = ImGui::GetIO();
    if (connected) io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    else           io.BackendFlags &= ~ImGuiBackendFlags_HasGamepad;
    if (!connected)
        return;

    auto btn = [&](ImGuiKey key, WORD mask) { io.AddKeyEvent(key, (gp.wButtons & mask) != 0); };
    btn(ImGuiKey_GamepadStart,     XINPUT_GAMEPAD_START);
    btn(ImGuiKey_GamepadBack,      XINPUT_GAMEPAD_BACK);
    btn(ImGuiKey_GamepadFaceLeft,  XINPUT_GAMEPAD_X);
    btn(ImGuiKey_GamepadFaceRight, XINPUT_GAMEPAD_B);
    btn(ImGuiKey_GamepadFaceUp,    XINPUT_GAMEPAD_Y);
    btn(ImGuiKey_GamepadFaceDown,  XINPUT_GAMEPAD_A);
    btn(ImGuiKey_GamepadDpadLeft,  XINPUT_GAMEPAD_DPAD_LEFT);
    btn(ImGuiKey_GamepadDpadRight, XINPUT_GAMEPAD_DPAD_RIGHT);
    btn(ImGuiKey_GamepadDpadUp,    XINPUT_GAMEPAD_DPAD_UP);
    btn(ImGuiKey_GamepadDpadDown,  XINPUT_GAMEPAD_DPAD_DOWN);
    // L1/R1 deliberately NOT forwarded: they drive the tab strip (see
    // cycle_tab()). ImGui maps them to its tweak-slow/tweak-fast modifiers,
    // which would otherwise change the value of whatever slider is focused on
    // the very press that is switching away from it.
    btn(ImGuiKey_GamepadL3,        XINPUT_GAMEPAD_LEFT_THUMB);
    btn(ImGuiKey_GamepadR3,        XINPUT_GAMEPAD_RIGHT_THUMB);

    auto analogBtn = [&](ImGuiKey key, BYTE v, int thresh) {
        io.AddKeyAnalogEvent(key, v > thresh, v > thresh ? (v - thresh) / float(255 - thresh) : 0.0f);
    };
    analogBtn(ImGuiKey_GamepadL2, gp.bLeftTrigger,  XINPUT_GAMEPAD_TRIGGER_THRESHOLD);
    analogBtn(ImGuiKey_GamepadR2, gp.bRightTrigger, XINPUT_GAMEPAD_TRIGGER_THRESHOLD);

    auto stick = [&](ImGuiKey keyLo, ImGuiKey keyHi, SHORT v, int deadzone) {
        float f = (std::abs((int)v) > deadzone)
            ? (std::abs((int)v) - deadzone) / float(32767 - deadzone) : 0.0f;
        io.AddKeyAnalogEvent(keyLo, v < -deadzone, v < -deadzone ? f : 0.0f);
        io.AddKeyAnalogEvent(keyHi, v >  deadzone, v >  deadzone ? f : 0.0f);
    };
    stick(ImGuiKey_GamepadLStickLeft, ImGuiKey_GamepadLStickRight, gp.sThumbLX, XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE);
    stick(ImGuiKey_GamepadLStickDown, ImGuiKey_GamepadLStickUp,    gp.sThumbLY, XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE);
}

// --------------------------------------------------------------------------
// Settings window content
// --------------------------------------------------------------------------

// Render resolution, expressed as a percentage of the OpenXR runtime's own
// recommended per-eye WIDTH and applied as a SQUARE window (the vertical
// recommendation is deliberately ignored).
//
// Square is a deliberate choice, not an oversight, and an aspect-preserving
// variant was tried and reverted 2026-08-14: a square canvas is a known,
// controllable quantity that this mod has been developed and tested against on
// every screen (gameplay, map, garage, menus), whereas letting the window take
// an arbitrary per-headset aspect would ship an untested render and UI shape to
// anyone whose headset reports a different one.
//
// The consequence, now that eye_frustum_half_angles() declares the frustum from
// the HORIZONTAL FOV, is visible and intended: the image always spans the
// display's full width and is never cropped left/right, while vertically it
// letterboxes on a portrait-ish per-eye FOV (Quest 3) and is cropped on a
// landscape one. That is the honest result of rendering a square -- we have no
// content for a portrait headset's extra vertical angle, and the old formula's
// only way of filling it was to declare a window the content was never drawn
// for.
//
// Nothing happens while it moves: letting go is the choice. Then it writes the
// resolved pixel size into the config (ForceGameResolution), where the next launch
// reads it, and asks for it to be applied to the running game. An apply rebuilds
// the game's render targets and the headset images, which is far too much to do
// for every step of a drag.
//
// A launch reads the pixel size before an OpenXR instance exists, which is why
// that is what the config holds. The percentage is not stored at all: it is
// derived back from pixels / native width each time the menu opens, so the slider
// always shows what is really configured rather than a number that could drift
// out of agreement with it (e.g. after switching headsets, where the same pixel
// size is a different percentage).
void draw_resolution_scale()
{
    uint32_t nativeW = 0, nativeH = 0;
    const bool haveNative = xr::native_eye_size(nativeW, nativeH);

    // Snapped to a multiple of 8 (safe for RT alignment / block formats) and
    // floored at the config parser's own minimum, so every value this writes
    // survives a save/load round trip.
    auto edge_for = [&](int pct) -> uint32_t {
        uint32_t e = (uint32_t)((float)nativeW * (float)pct / 100.0f + 0.5f);
        e = (e + 7u) & ~7u;
        return e < 640u ? 640u : e;
    };

    // Derived once, the first frame the runtime's native size is known, and
    // owned by the slider from then on. Re-deriving every frame would fight
    // the drag, since the config only holds the last committed value.
    static int s_pct = -1;
    if (haveNative && s_pct < 0) {
        const int cur = hooks::force_resolution_w();
        s_pct = (cur > 0) ? (int)((float)cur * 100.0f / (float)nativeW + 0.5f) : 100;
        s_pct = (s_pct < 50) ? 50 : (s_pct > 150 ? 150 : s_pct);
    }
    int pct = (s_pct < 0) ? 100 : s_pct;

    ImGui::BeginDisabled(!haveNative);
    if (ImGui::SliderInt("Render resolution", &pct, 50, 150, "%d%%"))
        s_pct = pct;
    if (ImGui::IsItemDeactivatedAfterEdit()) {
        const uint32_t e = edge_for(pct);
        hooks::set_force_resolution((int)e, (int)e);
        vrcfg::save();
        hooks::request_resolution_apply();
    }
    ImGui::EndDisabled();

    // AllowWhenDisabled so the explanation is still reachable in the state
    // where the user most needs it -- no runtime up yet.
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        if (!haveNative) {
            ImGui::SetTooltip("No OpenXR runtime reachable yet.\n"
                              "Start the headset/runtime and reopen this menu.");
        } else {
            const uint32_t e = edge_for(pct);
            // The "currently rendering" line is the only way to see at a
            // glance whether the chosen value has reached the game yet.
            //
            // Compared against what the CONFIG actually asks for, not against
            // the square size this slider would write. ForceGameResolution is a
            // free WxH -- hand-editing it to a non-square (e.g. the headset's
            // own aspect, which the frustum declaration handles correctly) is a
            // supported thing to do, and testing against `e` would have told
            // anyone who did that they were still waiting for it forever.
            const int cfgW = hooks::force_resolution_w();
            const int cfgH = hooks::force_resolution_h();
            // Under an upscaling mode the window -- what the game renders -- is
            // that mode's share of this size, and the upscaler makes up the rest.
            int winW = (int)e, winH = (int)e, expW = cfgW, expH = cfgH;
            dlss::render_size_for(dlss::mode(), (int)e, (int)e, winW, winH);
            if (cfgW > 0 && cfgH > 0)
                dlss::render_size_for(dlss::mode(), cfgW, cfgH, expW, expH);
            uint32_t curW = 0, curH = 0;
            char now[80];
            const bool live = hooks::live_resize_available();
            if (xr::render_canvas_wh(curW, curH)) {
                // Mid-drag the config still holds the old value, by design.
                const bool dragged = ImGui::IsItemActive() && (int)e != cfgW;
                const bool matches = !dragged && ((cfgW > 0 && cfgH > 0)
                    ? ((int)curW == expW && (int)curH == expH)
                    : ((int)curW == winW && (int)curH == winH));
                snprintf(now, sizeof(now), "%ux%u%s", curW, curH,
                         matches ? "  (matches)" : live ? "  (applies on release)"
                                                        : "  (restart pending)");
            } else {
                snprintf(now, sizeof(now), "(unknown)");
            }

            char dlssNote[96] = "";
            if (dlss::is_upscaling(dlss::mode()))
                _snprintf_s(dlssNote, sizeof(dlssNote), _TRUNCATE,
                            " (%s %s brings it up to %ux%u)",
                            dlss::method_name(dlss::method()), dlss::mode_name(dlss::mode()),
                            e, e);
            ImGui::SetTooltip("Headset native: %ux%u per eye (width is what scales).\n"
                              "Game window becomes: %dx%d%s\n"
                              "Currently rendering: %s\n"
                              "\n"
                              "%s"
                              "\n"
                              "Square by design. The image always spans the full\n"
                              "width of the display; vertically it letterboxes if\n"
                              "your headset's per-eye view is taller than wide.",
                              nativeW, nativeH, winW, winH, dlssNote, now,
                              live ? "Applied when you let go of the slider\n"
                                   : "A RESTART IS REQUIRED. This session cannot resize\n"
                                     "the game (the log says why: it needs windowed\n"
                                     "mode). Letting go of this slider saves to\n"
                                     "Snowrunner_VR_config.txt, and it takes effect the\n"
                                     "next time you launch.\n");
        }
    }

    if (hooks::resolution_apply_waiting())
        ImGui::TextDisabled("Applying -- waiting for the game to finish loading.");
}

void draw_settings_tab()
{
    // Re-snaps the recenter origin (yaw AND position) to wherever the head is
    // now. The position half is the one that matters here: the startup origin
    // is captured on the first tracked frame, which is often while the headset
    // is still on a desk or being put on, and every frame after is measured as
    // an offset from it -- fed to the camera as a lateral/forward LEAN, i.e. a
    // view that is slid off-centre rather than rotated. The runtime's own
    // recenter does not reset this: it redefines the runtime's LOCAL space,
    // while this origin is our own snapshot taken inside it.
    // Pitch and roll are deliberately untouched (see update_head_pose): they
    // should always read as the headset's true absolute tilt -- or, with
    // "Align horizon" off, as its tilt against the play space's own horizon.
    // Under Synched Sequential a stereo pair takes two of the game's frames, so
    // the world moves on at half this rate. Said beside it, since the frame
    // rate alone reads as twice the pair rate the headset gets.
    const float fps = g_fps.load();
    if (xr::synched_sequential_active())
        ImGui::TextDisabled("%.0f FPS = %.0f stereo pairs/s", fps, fps * 0.5f);
    else
        ImGui::TextDisabled("%.0f FPS", fps);

    if (ImGui::Button("Recenter view", ImVec2(-1.0f, 0.0f)))
        xr::request_recenter();
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Sets the game's forward yaw to where you are looking.\n"
                          "Same as the HOME key.");

    // THE HORIZON. Ticked, it is the real one, and the recenter above leaves
    // pitch and roll alone as it always has. Unticked, the button beside it
    // comes alive: it is the recenter above with the horizon taken from the
    // head as well, so someone lying down gets a level world to look at.
    // Unticking moves nothing by itself; ticking it again puts the horizon
    // back (xr::set_align_horizon()).
    bool alignHorizon = xr::align_horizon();
    if (ImGui::Checkbox("Align horizon", &alignHorizon)) {
        xr::set_align_horizon(alignHorizon);
        vrcfg::save();
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("On: the game's horizon is the real one.\n"
                          "Off: \"Align playspace\" sets it instead, for playing\n"
                          "lying down. Turning this back on levels it again.");
    ImGui::SameLine();
    ImGui::BeginDisabled(alignHorizon);
    // The tilt it produces is saved a frame later, once the head has been read
    // (menu_hook_update): there is nothing to save yet at the click.
    if (ImGui::Button("Align playspace", ImVec2(-1.0f, 0.0f)))
        xr::request_align_playspace();
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("%s", alignHorizon
            ? "Turn off \"Align horizon\" to use this."
            : "Look where straight ahead should be, then press. That\n"
              "becomes the game's forward and its horizon, so you can\n"
              "play lying down. Also recenters, like the button above.\n"
              "Recenter view and HOME keep this horizon afterwards.");
    ImGui::Separator();

    // THE RENDER METHOD FIRST: it decides what else there is to set. Synched
    // Sequential renders both eyes for real, so the two options that supply
    // AER's missing eye have nothing to do there and are hidden -- their
    // settings are kept, for switching back.
    const bool ssAvailable = xr::synched_sequential_available();
    const bool aer = xr::render_method() == xr::kRenderAER || !ssAvailable;
    {
        static const char* kMethods[2] = { "Synched Sequential", "Alternate Eye Rendering" };
        const int current = aer ? 1 : 0;
        ImGui::SetNextItemWidth(ui_px(230.0f));
        if (ImGui::BeginCombo("Render method", kMethods[current])) {
            for (int i = 0; i < 2; ++i) {
                const ImGuiSelectableFlags flags =
                    (i == 0 && !ssAvailable) ? ImGuiSelectableFlags_Disabled : 0;
                if (ImGui::Selectable(kMethods[i], i == current, flags) && i != current) {
                    xr::set_render_method(i == 0 ? xr::kRenderSynchedSequential
                                                 : xr::kRenderAER);
                    vrcfg::save();
                }
                if (i == current) ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip(
                "SYNCHED SEQ: Both eyes are rendered from the same moment.%s\n"
                "\n"
                "ALTERNATE EYE RENDERING: every frame is a new moment, for one\n"
                "eye. The other eye is supplied by the stale eye warp and DIBR\n"
                "shift below.",
                ssAvailable ? ""
                            : "\n\nNOT AVAILABLE in this game build: the frame callbacks\n"
                              "were not found (see the game addresses in the log).");
    }

    // AER's TWO OPTIONS. One eye is rendered per Present, and these decide what
    // the OTHER eye is made of:
    //
    //   the warp    brings that eye's own last real render to now
    //   the shift   reprojects the eye that WAS rendered into it, by depth
    //
    // They compose. The shift lands where it has depth and a source; the warp
    // fills every pixel it could not reach. So each is a checkbox with its own
    // detail control beside it, rather than a mode that excludes the other.
    if (aer) {
        bool warpOn = xr::warp_enabled();
        if (ImGui::Checkbox("Stale eye warp", &warpOn)) {
            xr::set_warp_enabled(warpOn);
            vrcfg::save();
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Bring the eye that was not rendered this frame to the\n"
                              "current instant.");

        if (warpOn) {
            ImGui::SameLine();
            int wtype = xr::warp_type();
            const char* warpLabels[xr::kWarpTypeCount] = {
                "Headset rotation only",
                "Headset + game rotation",
                "Headset + game 6dof",
                "Motion vectors" };
            ImGui::SetNextItemWidth(ui_px(230.0f));
            if (ImGui::Combo("Warp type", &wtype, warpLabels, xr::kWarpTypeCount)) {
                xr::set_warp_type(wtype);
                vrcfg::save();
            }
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip(
                    "From least smooth to smoothest.");
            if (xr::warp_uses_motion() && motionfield::wanted() && !motionfield::measuring())
                ImGui::TextDisabled("Motion vectors: waiting for the game's TAA -- set "
                                    "its anti-aliasing to TAA");
        }

        bool shift = xr::dibr_shift_enabled();
        if (ImGui::Checkbox("DIBR shift", &shift)) {
            xr::set_dibr_shift_enabled(shift);
            vrcfg::save();
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Reproject the eye that WAS rendered into the other one.\n"
                              "Off by default: has visual artefacts.\n"
                              "\n"
                              "Not available while upscaling (Upscaling tab).");
        {
            uint32_t uw = 0, uh = 0;
            if (shift && xr::upscale_canvas(uw, uh)) {
                ImGui::SameLine();
                ImGui::TextDisabled("(off while upscaling)");
            }
        }

        if (shift) {
            ImGui::SameLine();
            // The LIST order is not the mode numbering. Modes are numbered in
            // dibr.hpp by the order they were implemented; the dropdown is
            // ordered by how it is used -- the two fills you would actually play
            // with first, then the two diagnostics. kFillOrder[i] is the mode
            // the i-th entry selects, so going through it in both directions
            // means the stored value and the numbering do not change with the
            // presentation.
            static const int kFillOrder[4] = { 1, 2, 0, 3 };
            const char* fillLabels[4] = {
                "Stale eye, warped (default)",
                "Background stretch",
                "Magenta (show the holes)",
                "Disparity debug view" };
            const int current = dibr::fill_mode();
            int item = 0;
            for (int i = 0; i < 4; ++i)
                if (kFillOrder[i] == current) { item = i; break; }
            ImGui::SetNextItemWidth(ui_px(230.0f));
            if (ImGui::Combo("Hole fill", &item, fillLabels, 4))
                dibr::set_fill_mode(kFillOrder[item]);
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip(
                    "Not saved to the config -- it is a diagnostic.");
        }

    }

    ImGui::Separator();

    // The cab glass and the muck on it, by pixel-shader identity (shader_cull.h).
    // Both hurt most with DIBR shift on, but the glass is worth removing either
    // way: it is a refracting surface a few centimetres from the eyes, which is
    // awkward in stereo however the frame was produced. The smudge is specific
    // to the shift -- without it the other eye is a warped copy of a frame that
    // already had the splatters in the right place, so they fuse.
    bool disableWindows = hooks::cull_role_enabled(hooks::kCullWindows);
    if (ImGui::Checkbox("Disable windows", &disableWindows)) {
        hooks::set_cull_role_enabled(hooks::kCullWindows, disableWindows);
        vrcfg::save();
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip(
            "Skips the cab glass entirely. It refracts the scene behind it but\n"
            "writes no depth, so any reprojection moves the refracted image by\n"
            "the depth of the terrain beyond the cab instead of the glass's own.");
    if (disableWindows) {
        ImGui::SameLine();
        ImGui::TextDisabled("(%d of %d shaders seen)",
                            hooks::cull_role_seen_count(hooks::kCullWindows),
                            hooks::cull_role_hash_count(hooks::kCullWindows));
    }

    // NO SMUDGE CONTROLS ANY MORE, and the reasoning is the same for all three
    // that used to be here.
    //
    // "Disable window smudge" hid the mud and rain because, under DIBR shift,
    // they inherit the depth of whatever is behind the glass and so land in the
    // wrong place in the synthesized eye. That was a workaround for a problem
    // the smudge layer now solves properly -- captured to its own target and
    // put back at the glass's own depth -- so hiding real content the game drew
    // is no longer a trade anyone needs to make. The role is baked and simply
    // never enabled.
    //
    // "Reproject window smudge" was the switch for that layer. It is not a
    // preference: with the shift on, not reprojecting puts the mud at the
    // terrain's depth, which is wrong rather than different. It is on whenever
    // the shift is.
    //
    // The alpha-curve and brightness sliders are gone with the shader terms
    // behind them -- see smudge_layer.hpp.
    ImGui::Separator();

    // (The look locks moved to the Camera tab.)

    // The VR controllers presented to the game as Xbox pad 0 (xr/xr_input.h).
    bool vrPad = xrinput::enabled();
    if (ImGui::Checkbox("VR controllers as gamepad", &vrPad)) {
        xrinput::set_enabled(vrPad);
        vrcfg::save();
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Triggers = LT/RT, grips = LB/RB, A/B/X/Y, sticks and\n"
                          "stick clicks. Left menu button: tap = Start,\n"
                          "hold half a second = Back (Select).\n"
                          "Hold the left stick down (L3): the right stick becomes\n"
                          "the D-pad and the menu button becomes Back.\n"
                          "Works alongside a real gamepad.");

    ImGui::Separator();

    // Applied when the slider is let go, not while it moves: the whole panel
    // resizes with it, this slider included, and a slider that grows under the
    // mouse feeds its own new size back into the value being dragged.
    {
        static float s_pendingPct = -1.0f;
        float modUiPct = (s_pendingPct > 0.0f) ? s_pendingPct : mod_ui_scale() * 100.0f;
        if (ImGui::SliderFloat("Mod UI size", &modUiPct, 50.0f, 250.0f, "%.0f%%"))
            s_pendingPct = modUiPct;
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Size of this whole panel: text, controls, and how big\n"
                              "it is in the headset. Applies when you let go.");
        if (s_pendingPct > 0.0f && !ImGui::IsItemActive()) {
            set_mod_ui_scale(s_pendingPct / 100.0f);
            vrcfg::save();
            s_pendingPct = -1.0f;
        }
    }

    // --- flat screens --------------------------------------------------------
    // Directly above the UI plane controls because that is what they follow:
    // in 2D the scene goes on a plane placed and sized by exactly those three.
    {
        const char* modeLabels[2] = { "3D", "2D" };

        int mapMode = xr::map_render_mode();
        ImGui::SetNextItemWidth(ui_px(120.0f));
        if (ImGui::Combo("Render map", &mapMode, modeLabels, 2)) {
            xr::set_map_render_mode(mapMode);
            vrcfg::save();
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip(
                "3D shows the map as the stereo world it is drawn as.\n"
                "\n"
                "2D puts it on a flat panel instead -- one image, both eyes,\n"
                "placed and sized by the UI plane settings below. Head locked\n"
                "or pinned, whichever you have set there. The camera is the\n"
                "game's own, as on a monitor: its FOV, no head tracking.\n"
                "\n"
                "Map UI size does not apply in 2D: the UI covers the panel.");

        int garageMode = xr::garage_render_mode();
        ImGui::SetNextItemWidth(ui_px(120.0f));
        if (ImGui::Combo("Render garage", &garageMode, modeLabels, 2)) {
            xr::set_garage_render_mode(garageMode);
            vrcfg::save();
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip(
                "Same flat panel, for the garage.\n"
                "\n"
                "2D here also flattens the main menu, pause menus, loading\n"
                "screens and the fly-in when a level loads.");

        if (garageMode == xr::kScreenRender2D)
            ImGui::TextDisabled("  also the menus, loading screens and the fly-in");
    }

    ImGui::Separator();

    // --- UI plane -----------------------------------------------------------
    // The game's HUD/menus/map are no longer rendered into the eye images at
    // all: they are captured to their own layer and submitted as a quad, which
    // is what these three controls place.
    //
    // The MAP ignores all three in 3D -- it is forced head-locked, sized by the
    // Map UI size slider further down, with its markers placed for that plane.
    // In 2D it follows them like everything else, because there the markers
    // ride the panel rather than the render (see place_ui_plane_quad).
    ImGui::TextDisabled("UI plane");

    // First, because it is the switch for whether the other three place
    // anything at all: the plane is where the game's UI goes, and this is
    // whether the game draws one.
    bool hideHud = hooks::hide_hud_enabled();
    if (ImGui::Checkbox("Hide HUD", &hideHud)) {
        hooks::set_hide_hud_enabled(hideHud);
        vrcfg::save();
    }

    float uiSize = xr::ui_plane_size();
    if (ImGui::SliderFloat("In-game UI size", &uiSize, 0.2f, 10.0f, "%.2f m")) {
        xr::set_ui_plane_size(uiSize);
        vrcfg::save();
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Width of the UI plane, as a real size in metres.");

    float uiDist = xr::ui_plane_distance();
    if (ImGui::SliderFloat("UI distance", &uiDist, 0.3f, 20.0f, "%.2f m")) {
        xr::set_ui_plane_distance(uiDist);
        vrcfg::save();
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("How far away the plane sits.");

    int uiMode = xr::ui_plane_mode();
    const char* uiModeLabels[] = { "Head locked", "Forward (pinned)" };
    if (ImGui::Combo("UI placement", &uiMode, uiModeLabels, 2)) {
        xr::set_ui_plane_mode(uiMode);
        vrcfg::save();
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Head locked: follows the head.\n"
                          "Forward: stays where you put it in the\n"
                          "world, so you can look away from it.");

    // Not a setting: what the world markers are doing (marker_camera.h).
    ImGui::TextDisabled("World markers: %s", hooks::marker_camera_status());

    ImGui::Separator();

    float mapUiPct = xr::map_ui_scale() * 100.0f;
    if (ImGui::SliderFloat("Map UI size", &mapUiPct, 20.0f, 100.0f, "%.0f%%")) {
        xr::set_map_ui_scale(mapUiPct / 100.0f);
        vrcfg::save();
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("The map's icons, panels and cursor, as a share of the\n"
                          "rendered view, with the same centre. The map itself\n"
                          "fills the render size on the Advanced tab. The icons\n"
                          "stay on the map features they mark; features outside\n"
                          "the smaller UI lose their icons. 3D map only.");
    // Without the marker camera the game projects the icons itself, onto the
    // full window, so the window shrinks with the UI (composited_fov_scale).
    if (!hooks::marker_camera_available())
        ImGui::TextDisabled("  no world-marker camera in this game build: the map's view\n"
                            "  shrinks with its UI");

    ImGui::Separator();
    draw_resolution_scale();

    ImGui::Separator();
    ImGui::Text("Menu key: %s", vrcfg::vk_name(menu_toggle_vk()).c_str());
    ImGui::SameLine();
    if (ImGui::Button("Rebind##key"))
        begin_keyboard_capture();

    ImGui::Text("Menu gamepad combo: %s", vrcfg::gamepad_combo_name(menu_toggle_gamepad_combo()).c_str());
    ImGui::SameLine();
    if (ImGui::Button("Rebind##pad"))
        begin_gamepad_capture();
}

// THE CAMERA TAB: where the head sits and how big the world reads, then the
// look locks that decide what the stick still does to the view.
void draw_camera_tab()
{
    // The seat in the cab, three sliders on one line. Truck-relative and
    // cockpit only (hooks::cockpit_offset); shown in centimetres, kept in metres.
    ImGui::TextUnformatted("First person offset");
    {
        float off[3];
        hooks::cockpit_offset(off[0], off[1], off[2]);
        static const char* kIds[3]  = { "##fpoH", "##fpoV", "##fpoF" };
        static const char* kFmts[3] = { "horizontal %.0f cm", "vertical %.0f cm",
                                        "forward %.0f cm" };
        static const char* kTips[3] = { "Toward the truck's right.",
                                        "Toward the truck's roof, however it lies.",
                                        "Toward the truck's bonnet." };
        const float gap = ImGui::GetStyle().ItemInnerSpacing.x;
        const float w = (ImGui::GetContentRegionAvail().x - 2.0f * gap) / 3.0f;
        bool changed = false;
        for (int i = 0; i < 3; ++i) {
            if (i) ImGui::SameLine(0.0f, gap);
            float cm = off[i] * 100.0f;
            ImGui::SetNextItemWidth(w);
            if (ImGui::SliderFloat(kIds[i], &cm, -50.0f, 50.0f, kFmts[i])) {
                off[i] = cm / 100.0f;
                changed = true;
            }
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("%s Cockpit only.", kTips[i]);
        }
        if (changed) {
            hooks::set_cockpit_offset(off[0], off[1], off[2]);
            vrcfg::save();
        }
    }

    // Logarithmic, so 100% sits in the middle: half and double size are the
    // same distance either side of it.
    float worldPct = xr::world_scale() * 100.0f;
    if (ImGui::SliderFloat("World scale", &worldPct, 50.0f, 200.0f, "%.0f%%",
                           ImGuiSliderFlags_Logarithmic)) {
        xr::set_world_scale(worldPct / 100.0f);
        vrcfg::save();
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("How big the world looks. 100%% is life size; 200%%\n"
                          "renders the eyes half as far apart and moves the view\n"
                          "half as far as your head, so everything looks twice\n"
                          "the size. Every 3D view.");

    // Milliseconds here, seconds in the hook (hooks::head_smoothing).
    float smoothMs = hooks::head_smoothing() * 1000.0f;
    if (ImGui::SliderFloat("Head smoothing", &smoothMs, 0.0f, 250.0f,
                           smoothMs < 0.5f ? "off" : "%.0f ms")) {
        hooks::set_head_smoothing(smoothMs < 0.5f ? 0.0f : smoothMs / 1000.0f);
        vrcfg::save();
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Cockpit only. Smooths how the truck throws your head\n"
                          "about -- sideways and up and down, and its roll and\n"
                          "pitch. Never front to back or its heading, so speeding\n"
                          "up, braking and steering do not drag the view. Your own\n"
                          "head movement is never smoothed. Higher is softer, and\n"
                          "the cab moves around you more.");

    ImGui::Separator();

    bool horizonLock = hooks::horizon_lock_enabled();
    if (ImGui::Checkbox("Orbit camera horizon lock", &horizonLock)) {
        hooks::set_horizon_lock_enabled(horizonLock);
        vrcfg::save();
    }

    // Cockpit counterparts to the orbit horizon lock above, levelled against
    // the TRUCK rather than the world -- the truck's tilt on hills is kept,
    // only the stick's own look input is dropped on the locked axis.
    bool truckLevelLock = hooks::truck_level_lock_enabled();
    if (ImGui::Checkbox("Cockpit lock truck level", &truckLevelLock)) {
        hooks::set_truck_level_lock_enabled(truckLevelLock);
        vrcfg::save();
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Stick look-PITCH stops moving the view; head pitch\n"
                          "becomes the only source. Truck tilt on hills is kept.");

    bool truckYawLock = hooks::truck_yaw_lock_enabled();
    if (ImGui::Checkbox("Cockpit lock truck yaw", &truckYawLock)) {
        hooks::set_truck_yaw_lock_enabled(truckYawLock);
        vrcfg::save();
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Stick look-YAW stops moving the view; head yaw\n"
                          "becomes the only source.");
}

// THE ADVANCED TAB: the controls that are diagnostics or one-time
// calibrations rather than things you would reach for while playing, plus the
// readouts that tell you whether the machinery underneath is working.
//
// Nothing here is second-guessed elsewhere -- these are the only copies of
// these controls, moved out of Settings to stop that tab reading like a list
// of everything the mod can do rather than a list of what you would change.
// THE UPSCALING TAB (render/dlss.hpp, render/fsr.hpp): the method -- off,
// NVIDIA DLSS, AMD FSR 3 or 4 -- then, with one picked, its quality and its own
// settings, what it needs, and one debug switch. The sharpening is every
// method's, Off included.
void draw_upscaling_tab()
{
    if (!dlss::compiled_in()) {
        ImGui::TextWrapped("This build of the mod was made without NVIDIA's DLSS SDK and "
                           "without AMD's FSR SDK, so it has no upscaler.");
        return;
    }

    // True on the confirm alone -- a click, or A on the pad. Moving through an
    // open list only moves the highlight, so nothing here runs while browsing,
    // which matters: both lists can rebuild the game's render targets.
    const int meth = dlss::method();
    ImGui::SetNextItemWidth(ui_px(230.0f));
    if (ImGui::BeginCombo("Upscaling method", dlss::method_name(meth))) {
        for (int m = 0; m < dlss::kMethodCount; ++m) {
            if (!dlss::method_compiled_in(m)) continue;
            if (ImGui::Selectable(dlss::method_name(m), m == meth) && m != meth) {
                dlss::set_method(m);
                vrcfg::save();
                hooks::request_resolution_apply();
            }
            if (m == meth) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip(
            "What stands in for the game's own TAA:\n"
            "  Off    the game's TAA, as it is.\n"
            "  DLSS   NVIDIA DLSS, on an RTX card.\n"
            "  FSR 3  AMD FSR 3, on any DirectX 12 GPU -- NVIDIA and Intel too.\n"
            "  FSR 4  AMD FSR 4, on Radeon RX 9000, 7000 and 6000 cards; on any\n"
            "         other GPU FSR 3 runs instead.\n"
            "All of them need the game's TAA switched on. None ships with the\n"
            "mod -- the DLLs each needs are named below.");

    const int cur = dlss::mode();
    if (meth != dlss::kMethodOff) {
        // The same five for every method, named its way: DLAA, or Native AA.
        const int q = dlss::quality();
        ImGui::SetNextItemWidth(ui_px(230.0f));
        if (ImGui::BeginCombo("Quality", dlss::mode_name(q))) {
            for (int m = dlss::kDlaa; m < dlss::kModeCount; ++m) {
                if (ImGui::Selectable(dlss::mode_name(m), m == q) && m != q) {
                    dlss::set_quality(m);
                    vrcfg::save();
                    hooks::request_resolution_apply();
                }
                if (m == q) ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip(
                "%s: the upscaler at the game's own resolution, as anti-aliasing.\n"
                "\n"
                "Quality, Balanced, Performance, Ultra Performance: the game renders\n"
                "smaller -- 67%%, 58%%, 50%%, 33%% of the headset image on each side --\n"
                "and the upscaler brings each eye up to the full size. VR only.\n"
                "While upscaling, DIBR shift is off.", dlss::mode_name(dlss::kDlaa));
        ImGui::TextDisabled("%s", dlss::status());
    } else {
        ImGui::TextDisabled("The game's own TAA, as it is.");
    }
    if (hooks::resolution_apply_waiting())
        ImGui::TextDisabled("Applying -- waiting for the game to finish loading.");

    // WHAT THE GAME RENDERS AT, for the mode picked, and whether that needs a
    // restart -- which it does only when this session cannot resize the game
    // (hooks::live_resize_available()): then the mode here can be ahead of the
    // game until the next launch.
    {
        const int ow = hooks::force_resolution_w(), oh = hooks::force_resolution_h();
        int rw = ow, rh = oh;
        dlss::render_size_for(cur, ow, oh, rw, rh);
        int sOw = 0, sOh = 0, sRw = 0, sRh = 0;
        const bool upSession = hooks::upscale_session(sOw, sOh, sRw, sRh);
        uint32_t fw = 0, fh = 0;
        const bool haveFrame = xr::render_canvas_wh(fw, fh);
        if (dlss::is_upscaling(cur)) {
            if (ow <= 0 || oh <= 0)
                ImGui::TextWrapped("Upscaling needs the Render resolution set (Settings "
                                   "tab): it is the size the upscaler brings each eye up "
                                   "to.");
            else
                ImGui::TextDisabled("Renders %dx%d, upscaled to %dx%d per eye", rw, rh, ow,
                                    oh);
        }
        // Restart owed: the frame is not the size this mode renders at, and
        // nothing here can make it so.
        const bool owed = !hooks::live_resize_available() && haveFrame && ow > 0 && oh > 0 &&
                          ((int)fw != rw || (int)fh != rh) &&
                          (dlss::is_upscaling(cur) || upSession);
        if (owed)
            ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f),
                               "Restart the game to apply -- it renders at %ux%u now.", fw,
                               fh);
    }

    // DLSS's own: the model. Recreates DLSS, so the image resets for a moment.
    if (meth == dlss::kMethodDlss) {
        static const int   kPresetVal[]  = { dlss::kPresetDefault, dlss::kPresetJ,
                                             dlss::kPresetK, dlss::kPresetL, dlss::kPresetM };
        static const char* kPresetName[] = { "Default (DLSS decides)", "J", "K", "L", "M" };
        constexpr int kPresetCount = (int)(sizeof(kPresetVal) / sizeof(kPresetVal[0]));
        int pi = 0;
        for (int i = 0; i < kPresetCount; ++i)
            if (kPresetVal[i] == dlss::preset()) pi = i;
        ImGui::SetNextItemWidth(ui_px(230.0f));
        if (ImGui::Combo("Preset", &pi, kPresetName, kPresetCount)) {
            dlss::set_preset(kPresetVal[pi]);
            vrcfg::save();
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip(
                "Which DLSS model runs (NVIDIA calls these presets):\n"
                "  Default  DLSS's own choice for the mode -- K for DLAA. May change\n"
                "           with a newer nvngx_dlss.dll.\n"
                "  J        like K; slightly less ghosting, a little more flicker.\n"
                "  K        transformer model, the best image; default for DLAA,\n"
                "           Quality and Balanced.\n"
                "  L        default for Ultra Performance.\n"
                "  M        default for Performance.\n"
                "The others in NVIDIA's list are retired and not offered.");
    }

    // Every method's sharpening (render/sharpen.hpp). Straight away, nothing
    // rebuilt.
    float sharpPct = dlss::sharpness() * 100.0f;
    ImGui::SetNextItemWidth(ui_px(230.0f));
    if (ImGui::SliderFloat("Sharpness", &sharpPct, 0.0f, 100.0f, "%.0f%%")) {
        dlss::set_sharpness(sharpPct / 100.0f);
        vrcfg::save();
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip(
            "AMD's contrast adaptive sharpening (CAS): on the upscaler's image\n"
            "after the upscale, natively on the finished frame -- and with the\n"
            "method Off, on the frame the game's own TAA finished. It lifts\n"
            "detail where the image is soft and holds back at edges that already\n"
            "have contrast, so it adds little shimmer. 0%% is off.");

    if (meth == dlss::kMethodDlss) {
        ImGui::Separator();
        ImGui::TextWrapped(
            "Needs an NVIDIA RTX card, and the game's own TAA switched ON in its graphics "
            "settings.");
        ImGui::TextWrapped(
            "And nvngx_dlss.dll in the game's folder, next to SnowRunner.exe. The mod does "
            "not ship it: download it from NVIDIA's DLSS SDK on GitHub "
            "(github.com/NVIDIA/DLSS, lib/Windows_x86_64/rel/nvngx_dlss.dll).");
    } else if (meth == dlss::kMethodFsr3 || meth == dlss::kMethodFsr4) {
        ImGui::Separator();
        ImGui::TextWrapped(
            "Needs a DirectX 12 GPU, and the game's own TAA switched ON in its graphics "
            "settings. FSR 4 runs on Radeon RX 9000, 7000 and 6000 cards and some Ryzen "
            "APUs; anywhere else FSR 3 runs instead.");
        ImGui::TextWrapped(
            "And amd_fidelityfx_loader_dx12.dll and amd_fidelityfx_upscaler_dx12.dll in "
            "the game's folder, next to SnowRunner.exe. The mod does not ship them: "
            "download both from AMD's FSR SDK on GitHub "
            "(github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK, "
            "Kits/FidelityFX/signedbin).");
    }

    if (meth != dlss::kMethodOff) {
        ImGui::Separator();
        bool flip = dlss::jitter_flip_y();
        if (ImGui::Checkbox("Flip jitter Y (debug)", &flip))
            dlss::set_jitter_flip_y(flip);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Not saved. If the image looks soft or faintly shimmers while\n"
                              "standing still, the vertical jitter sign handed to the\n"
                              "upscaler is wrong -- this flips it.");
    }

    // The attributions, which the SDKs' licenses and trademarks ask for -- each
    // only in a build that has that SDK in it.
    ImGui::Separator();
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    if (dlss::method_compiled_in(dlss::kMethodDlss))
        ImGui::TextWrapped("This mod uses the NVIDIA DLSS SDK. NVIDIA, NVIDIA RTX and DLSS are "
                           "trademarks of NVIDIA Corporation. This mod is not sponsored or "
                           "endorsed by NVIDIA.");
    if (dlss::method_compiled_in(dlss::kMethodFsr3))
        ImGui::TextWrapped("This mod uses the AMD FSR SDK. AMD, FSR, FidelityFX and Radeon "
                           "are trademarks of Advanced Micro Devices, Inc. This mod is not "
                           "sponsored or endorsed by AMD.");
    ImGui::PopStyleColor();
}

void draw_advanced_tab()
{
    // BASE render size. Shrinks the rendered FOV and the compositor window
    // together, so lowering it draws less scene into fewer pixels with no
    // stretch. Everything downstream re-derives from it automatically (it lives
    // inside composited_fov_scale), the map included, whose UI size on the
    // Settings tab is a share OF this rather than of the headset's native FOV.
    float renderPct = xr::render_fov_scale() * 100.0f;
    ImGui::SetNextItemWidth(ui_px(230.0f));
    if (ImGui::SliderFloat("Render size (FOV)", &renderPct, 30.0f, 100.0f, "%.0f%%")) {
        xr::set_render_fov_scale(renderPct / 100.0f);
        vrcfg::save();
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip(
            "Renders a narrower FOV into a smaller window.\n\n"
            "Cheaper than it looks: fewer pixels AND less scene, with no\n"
            "stretch, because the submitted FOV and the rendered FOV stay\n"
            "locked to each other. Costs peripheral vision, not sharpness.");

    // THE CULLING FOV, declared on combine::CAMERA itself (hooks/camera_fov.h).
    //
    // ALWAYS ON, and there is no switch any more. It replaced writing the game's
    // own FOV fields, which no longer happens at all: that value needed ~200 deg
    // before geometry stopped vanishing at the periphery and was already culling
    // small objects dead ahead by ~150, so no setting satisfied both ends.
    // m_fFOV is the field the engine genuinely builds its cull frustum from, and
    // at 1.00x the periphery is clear and what forward culling remains has moved
    // further out. Off would mean the game's own value, which is far too narrow
    // for a headset -- not a state worth being able to reach.
    //
    // The search that finds the camera looks after itself: it waits for
    // gameplay, takes one attempt per visit, and re-arms on its own if the
    // object is ever replaced. Its progress reads out below the sliders.
    {
        float ff = hooks::camera_fov_factor();
        ImGui::SetNextItemWidth(ui_px(230.0f));
        if (ImGui::SliderFloat("Culling FOV", &ff, 0.5f, 2.5f, "%.2fx")) {
            hooks::set_camera_fov_factor(ff);
            vrcfg::save();
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip(
                "Multiplier on the RENDERED FOV, written into\n"
                "combine::CAMERA::m_fFOV (+0x108, radians) -- the field the\n"
                "engine derives its cull frustum from. The game's own FOV\n"
                "fields are never touched, and what the renderer DRAWS is\n"
                "unaffected either way: PROJ LOCK owns the projection matrix\n"
                "independently of this.\n"
                "\n"
                "1.00x declares exactly what is drawn -- currently %.1f deg.\n"
                "Higher keeps more geometry alive at the edges of vision and\n"
                "costs draw calls.\n"
                "\n"
                "Small stones and debris have their own distance below: the\n"
                "game also judges their size on screen from this FOV, which is\n"
                "why widening it used to make them vanish dead ahead.",
                hooks::camera_fov_result_deg());
    }

    // THE SMALL-OBJECT CULL (camera_fov.h): the second thing m_fFOV decides,
    // and the forward culling the note above found left over. A multiplier on
    // the FOV scale the game's size test sees, nothing else -- the frustum is
    // the slider above's.
    {
        float sd = hooks::small_object_distance();
        ImGui::SetNextItemWidth(ui_px(230.0f));
        if (ImGui::SliderFloat("Small object distance", &sd, 1.0f, 8.0f, "%.1fx")) {
            hooks::set_small_object_distance(sd);
            vrcfg::save();
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip(
                "How far away small stones, debris and loose branches are\n"
                "still drawn. Trees and plants are a different system and are\n"
                "not affected.\n"
                "\n"
                "The game drops a small object once it covers less than a\n"
                "fixed share of the screen, worked out from the culling FOV --\n"
                "so the wide headset view loses them at about a third of the\n"
                "distance a monitor does, and straight ahead first (it measures\n"
                "depth, not distance).\n"
                "\n"
                "1.0x is the game's own rule at the headset's FOV, 3.0x is\n"
                "roughly what a monitor shows, 5.0x is the default. Higher draws\n"
                "more of them and costs draw calls; takes effect immediately.");
    }

    // How the culling-FOV camera search is getting on (hooks/camera_fov.h).
    // It runs itself -- waits for gameplay, one attempt per visit, re-arms if
    // the object is replaced -- so this is the only place that says whether it
    // ever succeeded.
    ImGui::TextDisabled("Culling FOV: %s", hooks::camera_fov_status());
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip(
            "The camera object lives on the heap under ASLR, so there is no\n"
            "fixed address to record and it is found by sweeping for\n"
            "m_tmViewProj == m_tmView * m_tmProj -- sixteen floats that must\n"
            "be the exact product of thirty-two others.\n"
            "\n"
            "It only exists IN GAMEPLAY, so the search waits for the drive\n"
            "camera rather than wasting an attempt on a menu. Every write\n"
            "re-checks the object first, so a freed or recycled block starts\n"
            "a fresh search by itself.");

    ImGui::Separator();

    // Kept as a switch so the two can be compared in the headset: depth_probe.cpp
    // has why one read is enough, and the log's "GPU time" line what each costs.
    {
        bool once = hooks::depth_at_resolve();
        if (ImGui::Checkbox("Read scene depth once per frame", &once)) {
            hooks::set_depth_at_resolve(once);
            vrcfg::save();
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip(
                "The 6-DoF warp needs each frame's depth. With the game's TAA on,\n"
                "this reads it once, at the TAA pass, where it is finished.\n"
                "\n"
                "Off reads it at every depth pass of the frame and merges them,\n"
                "up to 30 full-screen reads a frame. That is what runs with TAA\n"
                "off either way. Takes effect immediately.");
    }

    // A DEBUG VIEW, not a setting: off at every start (render/motion_overlay.hpp).
    {
        bool mv = motionoverlay::enabled();
        if (ImGui::Checkbox("Show motion vectors", &mv))
            motionoverlay::set_enabled(mv);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip(
                "Paints what the stale-eye warp moves each pixel by over both\n"
                "eyes, half transparent. Needs the Motion vectors warp type.\n"
                "\n"
                "The colour is how a surface moved relative to your head in one\n"
                "frame: red right, yellow-green up, cyan left, violet down. White\n"
                "is measured but not moving relative to you, like the cab; full\n"
                "colour is 30 px or more. No tint: the game reported nothing\n"
                "moving there, so the warp moves it as static world.\n"
                "\n"
                "In the warped eye: solid = the next render's own vectors, striped\n"
                "/ = borrowed from a neighbour, striped \\ = its own motion from\n"
                "the frame before, corrected by the change measured further along\n"
                "the same surface, striped across = that motion uncorrected, as\n"
                "nothing on the surface was measured nearby. Magenta dots =\n"
                "nothing landed there at all, so it shows the rotation-only image,\n"
                "a frame old: what the last render could not see (beside the cab\n"
                "when you lean or the truck moves, the edge of view when you turn)\n"
                "and the mirrors.");
        if (mv && !xr::warp_uses_motion())
            ImGui::TextDisabled("Motion vectors: select the Motion vectors warp type");
    }

    ImGui::Separator();

    // WHICH SCREEN THE MOD THINKS YOU ARE ON. It drives the render FOV, the HUD
    // shrink bypass and whether DIBR shift runs, so a wrong answer is visible
    // immediately -- which is why both classifiers stay live and only the one
    // that is READ changes here.
    {
        const char* gateLabels[2] = { "Legacy (camera pose)", "Direct markers" };
        int gate = hooks::screen_gate_direct() ? 1 : 0;
        ImGui::SetNextItemWidth(ui_px(230.0f));
        if (ImGui::Combo("Screen gate", &gate, gateLabels, 2)) {
            hooks::set_screen_gate_direct(gate != 0);
            vrcfg::save();
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip(
                "LEGACY reads the main camera's POSE: pitched -45 degrees near the\n"
                "world origin means the map. It needs nothing to be found first and\n"
                "works from the first frame, but gameplay can reach that pose, and\n"
                "when it does the map's reduced FOV arrives mid-drive.\n"
                "\n"
                "DIRECT MARKERS reads the game's own state instead, from two\n"
                "sources.\n"
                "\n"
                "THE MAP comes from five pixel shaders that draw on it and nowhere\n"
                "else, found with a probe and then baked in. All five must be\n"
                "drawing for the map to be selected, so a bad member shows up as a\n"
                "map that never fires rather than as an occasional wrong answer.\n"
                "\n"
                "EVERYTHING ELSE is separated by the drive-camera idle timer. No\n"
                "shader can tell the garage from gameplay -- the garage shares its\n"
                "interface with the menus and its world with gameplay -- and the\n"
                "engine's own camera-mode enum is no help either, because\n"
                "SnowRunner's garage does not tick the drive camera at all. That\n"
                "silence IS the signal, and the timer reads it directly.\n"
                "\n"
                "The menu had a marker of its own until it turned out to draw inside\n"
                "a level too, so it is answered the same way now.\n"
                "\n"
                "Both gates run either way, and the log reports what this one would\n"
                "say while the setting is still on Legacy.");
        ImGui::SameLine();
        ImGui::TextDisabled("-> %s%s", hooks::screen_name(hooks::direct_screen()),
                            hooks::direct_screen_positive() ? "" : " (fallback)");
        if (gate != 0)
            ImGui::TextDisabled("Map from its baked marker list; everything else "
                                "from the drive-camera idle timer.");
    }

    ImGui::Separator();

    // Degrees for the UI; xr::vertical_recenter()/set_vertical_recenter() are
    // radians, clamped to [-0.5, 0.5] there (matched here so the slider can't
    // show a range it'd immediately get clamped away from).
    constexpr float kRad2Deg = 180.0f / 3.14159265f;
    constexpr float kDeg2Rad = 3.14159265f / 180.0f;
    float vertRecenterDeg = xr::vertical_recenter() * kRad2Deg;
    if (ImGui::SliderFloat("Vertical recenter", &vertRecenterDeg, -0.5f * kRad2Deg, 0.5f * kRad2Deg, "%.1f deg")) {
        xr::set_vertical_recenter(vertRecenterDeg * kDeg2Rad);
        vrcfg::save();
    }
    // What the slider ADDS TO, so 0 is not mistaken for "no correction". The
    // headset's own vertical FOV asymmetry is applied automatically; this used
    // to be folded into the slider's -8 deg default, which was only ever right
    // for the machine it was tuned on.
    {
        // Under off-centre projection the render already is the eye's own
        // lopsided frustum, so no automatic tilt is applied (see
        // xr::submitted_vertical_pitch).
        const bool  offc    = xr::offcenter_projection();
        const float autoDeg = offc ? 0.0f : xr::fov_center_pitch() * kRad2Deg;
        ImGui::TextDisabled(offc ? "  + %.1f deg auto (off-centre projection) = %.1f total"
                                 : "  + %.1f deg auto (headset FOV centre) = %.1f total",
                            autoDeg, autoDeg + vertRecenterDeg);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip(
                "Your runtime reports its per-eye frustum, and it is not\n"
                "symmetric: this headset shows more below the optical axis\n"
                "than above it, so the middle of the panel is not straight\n"
                "ahead. That offset is read once and applied for you.\n"
                "\n"
                "Both terms tilt the game's camera and the image together, so\n"
                "the world stays where it really is: they only choose which\n"
                "part of it is drawn, i.e. where the image sits on the panel.\n"
                "\n"
                "0.0 here means the runtime has not reported a frustum yet --\n"
                "or off-centre projection is on, which covers the panel\n"
                "exactly without a tilt.\n"
                "\n"
                "The slider above is preference on top. If you find yourself\n"
                "needing a large value again, the automatic term is wrong --\n"
                "check the fov_center_pitch line in the log.");
    }

    ImGui::Separator();

    // THE TWO CAPTURES, and they answer different questions -- which is why
    // both are here rather than one being the other with a number changed.
    //
    // The single shot keeps every pixel, because a question about SHARPNESS
    // (soft edges, UI legibility, compositor upscaling) cannot be asked of an
    // image that was point-decimated 2:1 on the way to disk -- the answer comes
    // back as an artefact of the dump. The burst halves resolution and takes 20
    // frames, because a question about MOTION needs consecutive frames far more
    // than it needs detail, and 20 full-res stereo pairs is a lot of disk for
    // one press.
    if (ImGui::Button("Stereo screenshot (full res)"))
        framedump::request(1, true);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Writes ONE full-resolution stereo pair, left eye on the\n"
                          "left, to dibr_dump/<HHMMSS>/f0_LR.jpg beside the DLL --\n"
                          "the exact images handed to the headset.");

    ImGui::SameLine();
    if (ImGui::Button("20-frame burst"))
        framedump::request(20);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Twenty consecutive stereo pairs at HALF resolution, to\n"
                          "dibr_dump/<HHMMSS>/f0_LR.jpg .. f19_LR.jpg. The same\n"
                          "thing the PageUp key does, which still works.\n"
                          "\n"
                          "This is the one for judder, ghosting and anything else\n"
                          "that only exists between frames: half resolution is\n"
                          "plenty to see an eye lagging the other one, and it\n"
                          "keeps a burst to a sane size on disk.\n"
                          "\n"
                          "This menu does not appear in them: it is submitted as\n"
                          "its own quad layer, and what gets captured is the eye\n"
                          "images underneath it.");

    ImGui::Separator();

    // Test knob, not a preference. Headsets with outward-angled panels (Index,
    // Bigscreen Beyond, some Pimax) report a per-eye ROTATION in XrView.pose
    // on top of the +/-IPD/2 translation; we read and apply it automatically,
    // but that path can't be exercised on a parallel-panel headset. This fakes
    // one. Because the same cant is applied to the render AND declared in the
    // submitted pose, the compositor undoes exactly what the render added:
    // dragging this slider should change NOTHING visually. If the world shifts
    // or the HUD stops fusing, something in the chain has a sign backwards.
    float cantDeg = xr::debug_eye_cant_deg();
    if (ImGui::SliderFloat("Eye cant (TEST)", &cantDeg, -15.0f, 15.0f, "%.1f deg")) {
        xr::set_debug_eye_cant_deg(cantDeg);
        vrcfg::save();
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Diagnostic only -- leave at 0.\n"
                          "Simulates a canted-panel headset. A correct build\n"
                          "looks identical at every value.");

    ImGui::Separator();

    ImGui::Separator();

    // OFF-CENTRE PROJECTION. The correct render, and a trade -- see xr_mirror.h.
    {
        bool oc = xr::offcenter_projection();
        if (ImGui::Checkbox("Off-centre projection (exact per-eye FOV)", &oc)) {
            xr::set_offcenter_projection(oc);
            vrcfg::save();
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip(
                "Renders each eye at the exact lopsided frustum your runtime\n"
                "reports for it, instead of a symmetric one wide enough to\n"
                "contain it.\n"
                "\n"
                "Strictly more correct, and it stops drawing the surplus: on a\n"
                "wide headset about a third of every frame is currently\n"
                "rendered and then thrown away, so the pixels you keep get\n"
                "sharper for free.\n"
                "\n"
                "THE TRADE, and it is a real one. The two eyes then look at\n"
                "different angles and overlap over only part of their width.\n"
                "DIBR shift builds one eye out of the other, so outside that\n"
                "overlap it has nothing to build from and the outer edge falls\n"
                "back to the stale-eye warp. Best paired with DIBR shift OFF.\n"
                "\n"
                "The warp and the shift are both corrected for the new frustum\n"
                "shape, so this is not expected to break them -- but it is the\n"
                "least-travelled path in the mod. Report what you see.");

        if (oc) {
            ImGui::SameLine();
            ImGui::TextDisabled("(FOV asymmetry handled here, not by the crop)");
        }
    }

    ImGui::Separator();

    // THE ASYMMETRY CROP. Off by default -- see the measurement in xr_mirror.cpp.
    {
        bool al = xr::fov_asymmetry_align();
        if (ImGui::Checkbox("Align FOV asymmetry to the lens", &al)) {
            xr::set_fov_asymmetry_align(al);
            vrcfg::save();
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip(
                "Your headset sees further toward the temple than toward the\n"
                "nose; the game is rendered symmetrically. ON submits only the\n"
                "part of that render each eye can actually see, so the image\n"
                "sits on the lens rather than on the straight-ahead axis.\n"
                "\n"
                "OFF BY DEFAULT, because the part it drops is not small. On a\n"
                "Quest 3 each eye loses about a fifth of the frame width, on\n"
                "opposite sides, and the two eyes then only agree across the\n"
                "middle 61%% -- which looks like the picture not lining up\n"
                "toward the outer edges.\n"
                "\n"
                "Turn it ON if your headset's per-eye view is close to\n"
                "symmetric: then the crop is a few pixels and you get the\n"
                "lens-accurate placement for free.\n"
                "\n"
                "The arithmetic is sound either way -- this is a trade, not a\n"
                "bug. Off-centre projection above is the version that needs no\n"
                "crop at all, because it renders each eye's real shape.");
    }

    ImGui::Separator();

    // THE RENDER'S VERTICAL FOV. See xr_mirror.h -- it used to come from the
    // canvas aspect and never from the runtime.
    {
        bool mv = xr::match_headset_vfov();
        if (ImGui::Checkbox("Match headset vertical FOV", &mv)) {
            xr::set_match_headset_vfov(mv);
            vrcfg::save();
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip(
                "Renders the vertical FOV your headset actually reports,\n"
                "instead of deriving it from the shape of the render canvas.\n"
                "\n"
                "The canvas is SQUARE, so without this the frame is rendered\n"
                "as tall as it is wide whatever your panel shows. If the panel\n"
                "is less tall than wide the surplus is drawn and thrown away,\n"
                "and the pixels you DO see are spread thinner for it. If it is\n"
                "taller, the top and bottom have no content at all.\n"
                "\n"
                "Both errors grow with the FOV, so this is aimed at wide\n"
                "headsets -- on a roughly square per-eye FOV it changes almost\n"
                "nothing, which is why it is off by default.\n"
                "\n"
                "Your headset reports %.1f deg vertical against %.1f deg\n"
                "horizontal. Turning this on renders the first number instead\n"
                "of the second.",
                xr::headset_vfov_deg(), xr::headset_hfov_deg());

        const float hv = xr::headset_vfov_deg(), hh = xr::headset_hfov_deg();
        if (hv > 1.0f && hh > 1.0f) {
            // The share of the rendered frame the panel can actually show,
            // which is the number this setting exists to move.
            const float k = 0.5f * 0.0174532925f;
            const float tv = std::tan(hv * k), th = std::tan(hh * k);
            const float shown = mv ? 1.0f : (tv / th);
            ImGui::TextDisabled("  headset %.1f x %.1f deg -- %.0f%% of the "
                                "rendered height is displayed", hh, hv,
                                (shown > 1.0f ? 1.0f : shown) * 100.0f);
        }
    }

    ImGui::Separator();

    // THE READOUTS. None of these is a control; they are the three places the
    // mod can be wrong about something without saying so on screen.
    ImGui::TextDisabled("Readouts");

    // Which screen the camera POSE says we are on, and whether the world is
    // actually being played -- the two booleans the legacy gate is built from,
    // shown raw so a disagreement with the marker gate above is visible.
    ImGui::TextDisabled("Map = %d      Gameplay = %d",
                        (int)hooks::map_by_pose(), (int)hooks::in_gameplay());

    // Where the stale-eye warp got its rotation from, counted since the last
    // reset. Only shown when a warp type that reads the game camera is
    // selected -- with headset-rotation-only there is no second source to
    // disagree with.
    if (xr::warp_uses_game_rot()) {
        xr::WarpSourceStats ws;
        xr::warp_source_stats(ws);
        // stale = the camera had not rebuilt since the retained eye's
        //         capture; a large share means the camera snapshot is
        //         slower than the submit rate.
        // orbit = not the cockpit camera, where a rotation-only warp is
        //         worse than none.
        // delta   should stay under a degree or so; a steady large value
        //         means the two sources disagree about which way the view
        //         turned, i.e. a wrong axis convention.
        ImGui::TextDisabled("  camera %u   stale %u   orbit %u   max delta %.2f deg",
                            ws.used, ws.staleSnapshot, ws.orbitDeclined,
                            ws.worstDisagreeDeg);
    }
}

void draw_cull_tab()
{
    bool enabled = hooks::shader_cull_enabled();
    if (ImGui::Checkbox("Enable shader culling", &enabled)) {
        hooks::set_shader_cull_enabled(enabled);
        vrcfg::save();
    }
    ImGui::SameLine();
    ImGui::TextDisabled("(off = draw path untouched)");

    ImGui::TextWrapped(
        "Removes the windscreen so DIBR shift stops reprojecting the glass, and the "
        "mud/rain on it, by the depth of the terrain behind the cab -- which is "
        "what makes splatters sit at the wrong distance and refuse to fuse. "
        "Sit in the cockpit with the windscreen clearly in view before "
        "searching. Changes take a moment to show: the game bakes draws into "
        "command lists and re-records them continuously, so a suppressed shader "
        "keeps drawing until its list is rebuilt.");
    ImGui::Separator();

    const hooks::CullSearch s = hooks::cull_search_state();
    const int count = hooks::cull_shader_count();

    if (!s.active) {
        // The filter is the whole reason the search is usable. Searching every
        // shader blacks the frame out on most steps -- a step that includes the
        // final composite pass leaves nothing to judge "is the windscreen gone"
        // against, in the headset or on the desktop.
        int minElems  = (int)hooks::search_min_elems();
        int maxDraws  = (int)hooks::search_max_draws_frame();
        bool changed = false;
        ImGui::SetNextItemWidth(ui_px(160.0f));
        changed |= ImGui::SliderInt("Min elements/draw", &minElems, 1, 64);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Excludes fullscreen passes (tonemap, composite, copy):\n"
                              "they draw 3-6 elements, real geometry draws more.\n"
                              "This is what stops a search step blacking the frame out.");
        ImGui::SetNextItemWidth(ui_px(160.0f));
        changed |= ImGui::SliderInt("Max draws/frame", &maxDraws, 1, 512);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Excludes bulk geometry (terrain, foliage, shadow casters).\n"
                              "A windscreen is a handful of draws per frame.");
        if (changed) hooks::set_search_filter((unsigned)minElems, (unsigned)maxDraws);

        ImGui::Text("Shaders seen: %d    passing the filter: %d",
                    count, hooks::search_candidate_count());
        if (count <= 0) {
            ImGui::TextUnformatted("Nothing seen yet -- get into the game first.");
        } else if (ImGui::Button("Start search")) {
            hooks::cull_search_begin();
        }
    } else if (s.found) {
        ImGui::Text("Converged after %d answers: candidate #%d", s.step, s.foundIndex);
        ImGui::Text("Hash: %016llX", (unsigned long long)s.foundHash);
        if (s.foundHash == 0)
            ImGui::TextWrapped("This shader was created before the mod attached, so it "
                               "has no hash and cannot be saved -- it can still be ticked "
                               "below for this session.");
        ImGui::TextUnformatted("Only this one is suppressed now. Is the effect gone?");
        // Saving into a NAMED setting is the normal outcome, not the exception:
        // a game compiles permutations, so the second and third shader found
        // for the same effect belong alongside the first rather than in the
        // anonymous list, where they would answer to a different switch.
        //
        // Only the roles that are still OPEN are offered. The glass, its muck,
        // the UI and the mirrors are baked into the build and closed (see
        // shader_cull.h) -- add_cull_role_hash() would refuse anyway, so a
        // button for them could only mislead.
        if (s.foundHash != 0) {
            ImGui::TextUnformatted("Save it to:");
            bool firstRole = true;
            for (int r = 0; r < hooks::kCullRoleCount; ++r) {
                const hooks::CullRole role = (hooks::CullRole)r;
                if (!hooks::cull_role_extensible(role)) continue;
                char label[64];
                snprintf(label, sizeof(label), "%s (%d)",
                         hooks::cull_role_key(role), hooks::cull_role_hash_count(role));
                if (!firstRole) ImGui::SameLine();
                firstRole = false;
                if (ImGui::Button(label)) {
                    hooks::add_cull_role_hash(role, s.foundHash);
                    hooks::set_cull_role_enabled(role, true);
                    hooks::cull_search_cancel();
                    vrcfg::save();
                }
            }
            ImGui::SameLine();
            if (ImGui::Button("Experimental list")) {
                hooks::set_cull_shader_culled(s.foundIndex, true);
                hooks::cull_search_cancel();
                vrcfg::save();
            }
        }
        if (ImGui::Button("Discard / search again")) hooks::cull_search_cancel();
    } else {
        ImGui::Text("Step %d -- suppressing %d of %d candidates (%d still in play)",
                    s.step + 1, s.testCount, s.total, s.hi - s.lo);
        ImGui::TextUnformatted("Is the effect gone?");
        if (ImGui::Button("Yes, gone"))     hooks::cull_search_answer(true);
        ImGui::SameLine();
        if (ImGui::Button("No, still there")) hooks::cull_search_answer(false);
        ImGui::SameLine();
        if (ImGui::Button("Cancel"))        hooks::cull_search_cancel();
    }

    ImGui::Separator();
    // Zero here while a search is running means the cull is not reaching the
    // geometry at all -- a different problem from picking the wrong shader,
    // and worth being able to tell apart at a glance.
    ImGui::Text("Draws suppressed last frame: %u", hooks::suppressed_draws_last_frame());

    // The full list, for pinning something found another way (a RenderDoc
    // capture, or a hash from someone else's config). Sorted by nothing --
    // first-bind order is what the search indexes into, so re-ordering the
    // rows here would make the two disagree about what "#37" means.
    static bool showAll = false;
    ImGui::Checkbox("Show every shader", &showAll);
    ImGui::SameLine();
    ImGui::TextDisabled("(otherwise: candidates, culled and in-search rows)");

    if (ImGui::BeginTable("cull_table", 6,
            ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY |
            ImGuiTableFlags_SizingStretchProp,
            ImVec2(0.0f, ui_px(220.0f)))) {
        ImGui::TableSetupColumn("Cull");
        ImGui::TableSetupColumn("#");
        ImGui::TableSetupColumn("Hash (stable)");
        ImGui::TableSetupColumn("Pointer (session)");
        ImGui::TableSetupColumn("Draws/frame");
        ImGui::TableSetupColumn("Max elems");
        ImGui::TableHeadersRow();

        for (int i = 0; i < count; ++i) {
            hooks::CullShaderInfo info;
            if (!hooks::cull_shader_info(i, info)) continue;
            // Culled and in-search rows always show, so a mistake is never
            // hidden by the filter that was on when it was made.
            if (!showAll && !info.isCandidate && !info.culled && !info.inSearchRange) continue;

            ImGui::PushID(i);
            ImGui::TableNextRow();

            ImGui::TableSetColumnIndex(0);
            bool culled = info.culled;
            if (ImGui::Checkbox("##cull", &culled)) {
                hooks::set_cull_shader_culled(i, culled);
                vrcfg::save();
            }

            ImGui::TableSetColumnIndex(1);
            if (info.inSearchRange) ImGui::TextDisabled("%d*", i);
            else                    ImGui::Text("%d", i);

            ImGui::TableSetColumnIndex(2);
            if (info.hash) ImGui::Text("%016llX", (unsigned long long)info.hash);
            else           ImGui::TextDisabled("(pre-hook)");

            ImGui::TableSetColumnIndex(3);
            ImGui::Text("%p", info.ps);

            ImGui::TableSetColumnIndex(4);
            ImGui::Text("%u", info.drawsPerFrame);

            ImGui::TableSetColumnIndex(5);
            ImGui::Text("%u", info.maxElems);

            ImGui::PopID();
        }
        ImGui::EndTable();
    }
}

// Settings panel's own pixel rect within the full desktop draw data, captured
// fresh each Present -- see menu_panel_rect() / the headset quad layer, which
// is placed by it.
std::atomic<int> g_panelX{0}, g_panelY{0}, g_panelW{0}, g_panelH{0};

// --------------------------------------------------------------------------
// the mouse, captured while the menu is open (see menu_hook.h)
// --------------------------------------------------------------------------
constexpr float kMenuMouseSpeed = 1.5f;      // menu pixels per mouse pixel (as RoadCraft VR)
std::atomic<bool> g_mouseCaptured{false};
float g_menuMouseX = 0.0f, g_menuMouseY = 0.0f;   // the menu's cursor, in ImGui pixels
POINT g_savedCursor{};
bool  g_savedCursorValid = false;

// The middle of the game window's client area, in screen pixels -- or false while
// the game is not the active window (alt-tabbed: the mouse is left alone).
bool game_window_centre(POINT& c)
{
    if (!g_hwnd || GetForegroundWindow() != g_hwnd || IsIconic(g_hwnd)) return false;
    RECT r{};
    if (!GetClientRect(g_hwnd, &r)) return false;   // the mod's own call: the real window
    c = {(r.right - r.left) / 2, (r.bottom - r.top) / 2};
    return ClientToScreen(g_hwnd, &c) != FALSE;
}

// Called every frame the menu is open, after ImGui_ImplWin32_NewFrame() and before
// ImGui::NewFrame(): the movement since last frame moves the menu's cursor, and
// the Windows cursor goes back to the middle.
void feed_captured_mouse()
{
    ImGuiIO& io = ImGui::GetIO();
    if (!g_mouseCaptured.load()) {
        // Just opened: remember where the cursor was, start in the panel's middle.
        g_savedCursorValid = GetCursorPos(&g_savedCursor) != FALSE;
        const int pw = g_panelW.load(), ph = g_panelH.load();
        g_menuMouseX = pw > 0 ? (float)g_panelX.load() + pw * 0.5f : io.DisplaySize.x * 0.5f;
        g_menuMouseY = ph > 0 ? (float)g_panelY.load() + ph * 0.5f : io.DisplaySize.y * 0.5f;
        POINT c{};
        if (game_window_centre(c)) SetCursorPos(c.x, c.y);
        g_mouseCaptured.store(true);
    }
    io.MouseDrawCursor = true;   // the cursor is drawn on the panel (the headset has no other)
    POINT c{}, p{};
    if (!game_window_centre(c) || !GetCursorPos(&p)) return;
    const float dx = (float)(p.x - c.x), dy = (float)(p.y - c.y);
    if (dx != 0.0f || dy != 0.0f) {
        const float maxX = io.DisplaySize.x > 1.0f ? io.DisplaySize.x - 1.0f : 0.0f;
        const float maxY = io.DisplaySize.y > 1.0f ? io.DisplaySize.y - 1.0f : 0.0f;
        g_menuMouseX = (std::min)(maxX, (std::max)(0.0f, g_menuMouseX + dx * kMenuMouseSpeed));
        g_menuMouseY = (std::min)(maxY, (std::max)(0.0f, g_menuMouseY + dy * kMenuMouseSpeed));
        SetCursorPos(c.x, c.y);
    }
    io.AddMousePosEvent(g_menuMouseX, g_menuMouseY);
    static bool s_l = false, s_r = false, s_m = false;
    const bool l = (::GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
    const bool r = (::GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;
    const bool m = (::GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0;
    if (l != s_l) io.AddMouseButtonEvent(ImGuiMouseButton_Left, l);
    if (r != s_r) io.AddMouseButtonEvent(ImGuiMouseButton_Right, r);
    if (m != s_m) io.AddMouseButtonEvent(ImGuiMouseButton_Middle, m);
    s_l = l; s_r = r; s_m = m;
}

// The menu closed: the Windows cursor goes back where it was.
void release_captured_mouse()
{
    if (!g_mouseCaptured.exchange(false)) return;
    ImGui::GetIO().MouseDrawCursor = false;
    if (g_savedCursorValid) SetCursorPos(g_savedCursor.x, g_savedCursor.y);
    g_savedCursorValid = false;
}

// EVERYTHING THE MENU DREW, as one rect: the panel plus every tooltip, popup
// and combo list that was up this frame. The headset quad crops to this rather
// than to the panel alone.
//
// A tooltip or a popup is its own window, so a crop to the panel's bounds cut
// off whatever of it fell outside -- most tooltips, most of an open combo, and
// the first-run notice (ImGui centres a modal on the VIEWPORT, which here is
// the whole desktop-sized texture, and only its bottom-left corner fell inside
// the crop; it is also positioned over the panel now, below). Taken from
// ImGui's own window list after Render(), so nothing has to remember to
// report itself. With the quad at a fixed scale, a tooltip that reaches past
// the panel makes the quad bigger around it instead of shrinking the panel.
std::atomic<int> g_drawnX{0}, g_drawnY{0}, g_drawnW{0}, g_drawnH{0};

void publish_drawn_rect()
{
    const int px = g_panelX.load(), py = g_panelY.load();
    const int pw = g_panelW.load(), ph = g_panelH.load();
    ImRect r((float)px, (float)py, (float)(px + pw), (float)(py + ph));
    if (ImGuiContext* ctx = ImGui::GetCurrentContext()) {
        for (ImGuiWindow* w : ctx->Windows) {
            // Active = submitted this frame. Children sit inside their parent
            // and are clipped to it; only these float free of it.
            if (!w || !w->Active || w->Hidden) continue;
            if (!(w->Flags & (ImGuiWindowFlags_Tooltip | ImGuiWindowFlags_Popup))) continue;
            r.Add(w->Rect());
        }
    }
    g_drawnX.store((int)std::floor(r.Min.x));
    g_drawnY.store((int)std::floor(r.Min.y));
    g_drawnW.store((int)std::ceil(r.Max.x) - (int)std::floor(r.Min.x));
    g_drawnH.store((int)std::ceil(r.Max.y) - (int)std::floor(r.Min.y));
}

// --- tab strip -----------------------------------------------------------
// Table-driven so the shoulder-button cycling in menu_hook_update() and the
// strip itself can never disagree about how many tabs exist or their order.
// The rigid-shader list, one checkbox per hash. A hand-built map of every
// vehicle in the game is going to contain wrong entries -- that is the expected
// failure, not a hypothetical one -- and the only way to find them is to take
// one out and look. Unticking mutes that hash: it keeps its place in the list
// but stops answering to the role, so it drops out of the 6-DoF reprojection's
// rigid mask AND out of the hide-rigid switch together, because both read the
// same role.
//
// Session only, deliberately. Nothing here is written to the config -- a value
// that survived a restart would turn an experiment into a setting, and the
// point is to decide what belongs in the BAKED list, which is a code change.
void draw_rigid_tab()
{
    constexpr hooks::CullRole kRole = hooks::kCullRigid;
    const int n     = hooks::cull_role_hash_count(kRole);
    const int baked = hooks::cull_role_builtin_count(kRole);

    ImGui::Text("%d shaders -- %d built in, %d found this install", n, baked, n - baked);
    ImGui::TextDisabled("Session only: none of this is saved. Untick to take a shader");
    ImGui::TextDisabled("out of the rigid role and see what changes.");

    ImGui::Separator();

    // THE ONLY COPY of this toggle now -- Settings had a second one with its
    // own tooltip, and the two are merged here rather than one being dropped.
    bool hideRigid = hooks::cull_role_enabled(kRole);
    if (ImGui::Checkbox("Hide rigid shaders (mask check)", &hideRigid))
        hooks::set_cull_role_enabled(kRole, hideRigid);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip(
            "Suppresses every un-muted shader below, so what VANISHES is\n"
            "exactly what the 6-DoF reprojection treats as rigid -- and what\n"
            "is LEFT is what the mask does not cover.\n"
            "\n"
            "That second reading is the one that matters: an unmapped truck\n"
            "part looks exactly like a correctly-masked one, it just warps a\n"
            "little. Sit in the cockpit and look for truck that refuses to\n"
            "disappear -- that is the geometry still getting the camera's\n"
            "translation. Then find its shader in the list below and tick it in.\n"
            "\n"
            "While it is on the mask itself is empty (the culled draws never\n"
            "reach the marking pass), so the warp behaves as if nothing were\n"
            "rigid. Untick it to judge the result.\n"
            "\n"
            "NOT SAVED: it resets on the next launch, so leaving it on cannot\n"
            "cost you an invisible truck later.");

    ImGui::SameLine();
    ImGui::TextDisabled("(%d seen)", hooks::cull_role_seen_count(kRole));

    ImGui::SameLine();
    if (ImGui::Button("All on"))
        for (int i = 0; i < n; ++i) hooks::set_cull_role_hash_muted(kRole, i, false);
    ImGui::SameLine();
    if (ImGui::Button("All off"))
        for (int i = 0; i < n; ++i) hooks::set_cull_role_hash_muted(kRole, i, true);

    ImGui::Separator();

    // "seen" is the column that makes this usable: an entry never bound this
    // session cannot be the cause of anything on screen, so it needs no test.
    ImGui::TextDisabled("hash                 seen   origin");
    ImGui::BeginChild("rigidlist", ImVec2(0.0f, 0.0f), true);
    for (int i = 0; i < n; ++i) {
        const uint64_t h = hooks::cull_role_hash_at(kRole, i);
        bool on = !hooks::cull_role_hash_muted(kRole, i);
        char label[64];
        snprintf(label, sizeof(label), "%016llX##rigid%d", (unsigned long long)h, i);
        if (ImGui::Checkbox(label, &on))
            hooks::set_cull_role_hash_muted(kRole, i, !on);
        ImGui::SameLine(ui_px(220.0f));
        if (hooks::cull_role_hash_seen(kRole, i)) ImGui::TextUnformatted("seen");
        else                                      ImGui::TextDisabled("-");
        ImGui::SameLine(ui_px(280.0f));
        ImGui::TextDisabled(i < baked ? "built in" : "found");
    }
    ImGui::EndChild();
}

struct MenuTab { const char* name; void (*draw)(); };
constexpr MenuTab kTabs[] = {
    { "Settings",    &draw_settings_tab },
    { "Camera",      &draw_camera_tab },
    { "Upscaling",   &draw_upscaling_tab },
    { "Advanced",    &draw_advanced_tab },
    { "Shader Cull", &draw_cull_tab },
    { "Rigid",       &draw_rigid_tab },
};
constexpr int kTabCount = (int)(sizeof(kTabs) / sizeof(kTabs[0]));

// g_activeTab is learned from ImGui rather than assumed, so a tab picked with
// the mouse stays the reference point for the next LB/RB press. Both are
// touched only from the Present-hook thread (menu_hook_update drives the poll
// and the draw), so no lock -- same rule as g_rebindTarget above.
int g_activeTab  = 0;
int g_pendingTab = -1;   // -1 = no switch requested

void cycle_tab(int delta)
{
    g_pendingTab = ((g_activeTab + delta) % kTabCount + kTabCount) % kTabCount;
}

void draw_settings_window()
{
    // A FIXED SIZE THAT YOU CHANGE BY DRAGGING, like any window: the edges and
    // the corner grip resize it, and ImGui keeps the result in imgui.ini. It
    // used to be AlwaysAutoResize, so its width followed whichever tab and
    // whichever line was widest -- and the headset quad, then a fixed width in
    // metres, rescaled the whole panel every time it did. Long tabs scroll.
    //
    // A new ID ("###" -- the title is unchanged), so the size the old
    // auto-sizing window left in imgui.ini is not restored as if it had been
    // chosen.
    ImGui::SetNextWindowPos(ImVec2(60, 60), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(ui_px(kMenuDefaultWidth), ui_px(kMenuDefaultHeight)),
                             ImGuiCond_FirstUseEver);
    if (g_pendingWindowRescale > 0.0f) {
        const int lastW = g_panelW.load(), lastH = g_panelH.load();
        if (lastW > 0 && lastH > 0)
            ImGui::SetNextWindowSize(ImVec2((float)lastW * g_pendingWindowRescale,
                                            (float)lastH * g_pendingWindowRescale),
                                     ImGuiCond_Always);
        g_pendingWindowRescale = 0.0f;
    }
    // NO BIGGER THAN THE HEADSET CAN SHOW. The quad is head-locked, so a panel
    // past the edge of the view could never be looked at; capped, it scrolls
    // instead, and gamepad navigation scrolls to whatever it focuses. A pixel
    // is a fixed size in the headset, so the limits convert directly.
    {
        const float maxHm = g_menuQuadMaxHeightM.load();
        const float maxWm = g_menuQuadMaxWidthM.load();
        const ImVec2 minPx(ui_px(360.0f), ui_px(200.0f));
        const ImVec2 maxPx(maxWm > 0.0f ? (std::max)(minPx.x, maxWm / kMenuMetresPerPx) : FLT_MAX,
                           maxHm > 0.0f ? (std::max)(minPx.y, maxHm / kMenuMetresPerPx) : FLT_MAX);
        ImGui::SetNextWindowSizeConstraints(minPx, maxPx);
    }
    ImGui::Begin("SnowRunner VR Settings###SrvrSettings", nullptr, 0);

    // The first-run resolution notice, as a MODAL -- the whole reason the menu
    // was opened, so it should not be possible to miss it behind a tab.
    //
    // CENTRED ON THIS PANEL, not on the viewport, which is what ImGui would do
    // by default. The viewport here is the desktop-sized texture the menu is
    // drawn into, and the headset is placed by this window (menu_panel_rect),
    // so a viewport-centred popup would sit far off to one side of it.
    if (g_firstRunNotice.load() && !g_firstRunPopupShown) {
        g_firstRunPopupShown = true;
        ImGui::OpenPopup("First-time setup");
    }
    if (g_firstRunNotice.load()) {
        const ImVec2 wp = ImGui::GetWindowPos();
        const ImVec2 ws = ImGui::GetWindowSize();
        ImGui::SetNextWindowPos(ImVec2(wp.x + ws.x * 0.5f, wp.y + ws.y * 0.5f),
                                ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowSizeConstraints(ImVec2(ui_px(360.0f), 0.0f), ImVec2(ui_px(520.0f), FLT_MAX));
    }
    if (ImGui::BeginPopupModal("First-time setup", nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize)) {
        // Asked every frame rather than once: OK acts on whatever is true when it
        // is pressed, and the text has to promise that and nothing else.
        const bool live = hooks::live_resize_available();
        ImGui::TextWrapped("First time startup: detected %ux%u per eye from your headset.",
                           g_firstRunNativeW, g_firstRunNativeH);
        ImGui::Spacing();
        if (live)
            ImGui::TextWrapped("Render resolution set to %ux%u to match. Press OK to apply it.",
                               g_firstRunW, g_firstRunH);
        else
            ImGui::TextWrapped("Render resolution set to %ux%u in config, please restart game "
                               "to launch with corrected resolution.", g_firstRunW, g_firstRunH);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        if (live)
            ImGui::TextWrapped("The game rebuilds itself at the new size, which takes a moment. "
                               "Change it any time with Render resolution on the Settings tab.");
        else
            ImGui::TextWrapped("This session cannot resize the game. It needs windowed mode; if "
                               "the game is windowed, the log says why.");
        ImGui::PopStyleColor();
        ImGui::Spacing();
        if (ImGui::Button("OK", ImVec2(ui_px(120.0f), 0.0f))) {
            hooks::request_resolution_apply();   // nothing, where this session cannot
            g_firstRunNotice.store(false);
            ImGui::CloseCurrentPopup();
        }
        ImGui::SetItemDefaultFocus();
        ImGui::EndPopup();
    }

    if (g_rebindTarget == RebindTarget::kKeyboard) {
        ImGui::TextUnformatted("Press any key to bind... (Esc cancels)");
    } else if (g_rebindTarget == RebindTarget::kGamepad) {
        ImGui::TextUnformatted("Hold the gamepad buttons, then release... (Esc cancels)");
    } else if (ImGui::BeginTabBar("tabs")) {
        // Consumed here, once: SetSelected has to be passed on exactly the
        // frame the switch is wanted, or the tab would be forced open again
        // every frame and become impossible to leave by clicking.
        const int want = g_pendingTab;
        g_pendingTab = -1;
        for (int i = 0; i < kTabCount; ++i) {
            const ImGuiTabItemFlags flags = (i == want) ? ImGuiTabItemFlags_SetSelected : 0;
            if (ImGui::BeginTabItem(kTabs[i].name, nullptr, flags)) {
                g_activeTab = i;   // only the visible tab reports true
                kTabs[i].draw();
                ImGui::EndTabItem();
            }
        }
        ImGui::EndTabBar();
    }

    ImVec2 pos = ImGui::GetWindowPos();
    ImVec2 size = ImGui::GetWindowSize();
    g_panelX.store((int)pos.x);
    g_panelY.store((int)pos.y);
    g_panelW.store((int)size.x);
    g_panelH.store((int)size.y);

    ImGui::End();
}

} // namespace

// --------------------------------------------------------------------------
// Public API
// --------------------------------------------------------------------------

void install_menu_hook(IDXGISwapChain* swapchain)
{
    bool expected = false;
    if (!g_installed.compare_exchange_strong(expected, true))
        return;

    DXGI_SWAP_CHAIN_DESC scd{};
    if (FAILED(swapchain->GetDesc(&scd)) || !scd.OutputWindow) { g_installed = false; return; }
    if (FAILED(swapchain->GetDevice(__uuidof(ID3D11Device), (void**)&g_device))) { g_installed = false; return; }
    g_device->GetImmediateContext(&g_ctx);

    // Must be ready before the subclass below can start routing messages.
    InitializeCriticalSection(&g_imguiLock);

    g_hwnd = scd.OutputWindow;
    g_origWndProc = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&Detour_WndProc)));
    if (!g_origWndProc) { g_installed = false; return; }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    ImGui::StyleColorsDark();
    g_baseStyle = ImGui::GetStyle();
    g_lastAppliedUiScale = -1.0f;   // force apply_ui_scale_if_changed() to run on the next present

    if (!ImGui_ImplWin32_Init(g_hwnd) || !ImGui_ImplDX11_Init(g_device.Get(), g_ctx.Get())) {
        VRLOG("menu hook: ImGui backend init FAILED");
        SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_origWndProc));
        g_installed = false;
        return;
    }

    VRLOG("menu hook installed (toggle: %s / %s)",
          vrcfg::vk_name(g_menuToggleVk.load()).c_str(),
          vrcfg::gamepad_combo_name(g_menuToggleCombo.load()).c_str());
}

void menu_hook_update()
{
    tick_fps();   // every Present, menu open or not -- see g_fps

    if (!g_installed.load())
        return;

    // hooks::xinput_poll_self(), NOT XInputGetState directly: input_block.cpp
    // silences the gamepad for everyone while the menu is open, and this is
    // the call that marks itself as ours so it reads the real pad anyway.
    // Without it the menu cannot be navigated -- or even closed -- with the
    // controller that opened it.
    XINPUT_STATE state{};
    const bool gamepadConnected = (hooks::xinput_poll_self(0, &state) == ERROR_SUCCESS);
    const XINPUT_GAMEPAD& gp = state.Gamepad;

    // Rebind capture takes over the toggle entirely while active.
    if (g_rebindTarget == RebindTarget::kKeyboard) {
        if (::GetAsyncKeyState(VK_ESCAPE) & 0x8000) {
            g_rebindTarget = RebindTarget::kNone;
        } else {
            for (int vk = 0; vk < 256; ++vk) {
                if (g_captureBaseline[vk]) continue;
                if ((::GetAsyncKeyState(vk) & 0x8000) != 0) {
                    g_menuToggleVk.store(vk);
                    g_rebindTarget = RebindTarget::kNone;
                    vrcfg::save();
                    break;
                }
            }
        }
    } else if (g_rebindTarget == RebindTarget::kGamepad) {
        if (::GetAsyncKeyState(VK_ESCAPE) & 0x8000) {
            g_rebindTarget = RebindTarget::kNone;
        } else if (gamepadConnected) {
            g_captureComboSeen |= gp.wButtons;
            if (gp.wButtons == 0 && g_captureComboSeen != 0) {
                g_menuToggleCombo.store(g_captureComboSeen);
                g_rebindTarget = RebindTarget::kNone;
                vrcfg::save();
            }
        }
    } else {
        // Normal toggle edge-detect -- key OR full combo held. A single
        // gated store (not two independent ones) so a coincident key+combo
        // edge in the same frame still only flips the menu once.
        static bool prevKeyHeld = false;
        static bool prevComboHeld = false;
        const bool keyHeld = (::GetAsyncKeyState(g_menuToggleVk.load()) & 0x8000) != 0;
        const uint32_t combo = g_menuToggleCombo.load();
        const bool comboHeld = gamepadConnected && combo != 0 && (gp.wButtons & combo) == combo;

        if ((keyHeld && !prevKeyHeld) || (comboHeld && !prevComboHeld))
            g_menuOpen.store(!g_menuOpen.load());
        prevKeyHeld = keyHeld;
        prevComboHeld = comboHeld;
    }

    // LB/RB cycle the tab strip. Edge-detected from our own poll rather than
    // through ImGui, which has no gamepad binding for tab bars at all. Held
    // state is tracked unconditionally, including while the menu is closed, so
    // a shoulder button already down when the menu opens is not read as a
    // fresh press on the first frame.
    {
        static bool prevLB = false, prevRB = false;
        const bool lb = gamepadConnected && (gp.wButtons & XINPUT_GAMEPAD_LEFT_SHOULDER) != 0;
        const bool rb = gamepadConnected && (gp.wButtons & XINPUT_GAMEPAD_RIGHT_SHOULDER) != 0;
        if (g_menuOpen.load() && g_rebindTarget == RebindTarget::kNone) {
            if (lb && !prevLB) cycle_tab(-1);
            if (rb && !prevRB) cycle_tab(+1);
        }
        prevLB = lb;
        prevRB = rb;
    }

    check_first_run_resolution();

    // The play space's tilt (Align playspace, or HOME while it is tilted) is
    // only known once the head has been read, later in the Present it was asked
    // for in -- so it is saved here, on the next one. Menu open or not: HOME
    // works with it closed.
    if (xr::playspace_tilt_changed())
        vrcfg::save();

    if (!g_menuOpen.load()) {
        if (g_mouseCaptured.load()) {
            EnterCriticalSection(&g_imguiLock);
            release_captured_mouse();
            LeaveCriticalSection(&g_imguiLock);
        }
        return;
    }

    EnterCriticalSection(&g_imguiLock);

    apply_ui_scale_if_changed();
    feed_gamepad_nav(gp, gamepadConnected);

    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    feed_captured_mouse();
    ImGui::NewFrame();
    draw_settings_window();
    ImGui::Render();
    publish_drawn_rect();

    LeaveCriticalSection(&g_imguiLock);
}

void menu_render_to_desktop(IDXGISwapChain* swapchain)
{
    if (!g_installed.load() || !g_menuOpen.load())
        return;

    EnterCriticalSection(&g_imguiLock);
    if (ensure_backbuffer_rtv(swapchain)) {
        ID3D11RenderTargetView* rtv = g_backbufferRtv.Get();
        // Bind only -- do NOT clear, the game's already-rendered frame is there.
        g_ctx->OMSetRenderTargets(1, &rtv, nullptr);
        // ImGui works in the window's real client size (its mouse and DisplaySize
        // come from the window). With the window fitted to the monitor
        // (FitWindowToMonitor) the backbuffer is larger than that, and Windows
        // shrinks it into the window: draw the menu scaled up by the same factor so
        // it lands under the mouse. 1:1 otherwise. Only here -- the headset quad
        // (menu_render_to_extra_target) is sized to DisplaySize itself.
        ImDrawData* dd = ImGui::GetDrawData();
        const ImVec2 oldScale = dd ? dd->FramebufferScale : ImVec2(1.0f, 1.0f);
        if (dd && dd->DisplaySize.x > 0 && dd->DisplaySize.y > 0) {
            ComPtr<ID3D11Texture2D> bb;
            if (SUCCEEDED(swapchain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb))) {
                D3D11_TEXTURE2D_DESC bd{};
                bb->GetDesc(&bd);
                dd->FramebufferScale = ImVec2((float)bd.Width / dd->DisplaySize.x,
                                              (float)bd.Height / dd->DisplaySize.y);
            }
        }
        ImGui_ImplDX11_RenderDrawData(dd);
        if (dd) dd->FramebufferScale = oldScale;
    }
    LeaveCriticalSection(&g_imguiLock);
}

bool menu_mouse_captured() { return g_mouseCaptured.load(); }

bool menu_wants_quad(uint32_t& outW, uint32_t& outH)
{
    if (!g_installed.load() || !g_menuOpen.load())
        return false;
    ImVec2 size = ImGui::GetIO().DisplaySize;
    if (size.x <= 0 || size.y <= 0)
        return false;
    outW = (uint32_t)size.x;
    outH = (uint32_t)size.y;
    return true;
}

bool menu_panel_rect(int& x, int& y, int& w, int& h)
{
    if (!g_installed.load() || !g_menuOpen.load())
        return false;
    x = g_panelX.load(); y = g_panelY.load();
    w = g_panelW.load(); h = g_panelH.load();
    return w > 0 && h > 0;
}

bool menu_drawn_rect(int& x, int& y, int& w, int& h)
{
    if (!g_installed.load() || !g_menuOpen.load())
        return false;
    x = g_drawnX.load(); y = g_drawnY.load();
    w = g_drawnW.load(); h = g_drawnH.load();
    return w > 0 && h > 0;
}

void menu_render_to_extra_target(ID3D11RenderTargetView* rtv, ID3D11DeviceContext* ctx)
{
    if (!g_installed.load() || !g_menuOpen.load() || !rtv || !ctx)
        return;

    EnterCriticalSection(&g_imguiLock);
    const float clear[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    ctx->ClearRenderTargetView(rtv, clear);
    ctx->OMSetRenderTargets(1, &rtv, nullptr);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    LeaveCriticalSection(&g_imguiLock);
}

void menu_hook_on_resize()
{
    g_backbufferRtv.Reset();
}

bool is_menu_open() { return g_menuOpen.load(); }

int      menu_toggle_vk() { return g_menuToggleVk.load(); }
void     set_menu_toggle_vk(int vk) { g_menuToggleVk.store(vk); }
uint32_t menu_toggle_gamepad_combo() { return g_menuToggleCombo.load(); }
void     set_menu_toggle_gamepad_combo(uint32_t mask) { g_menuToggleCombo.store(mask); }

float mod_ui_scale() { return g_modUiScale.load(); }
void  set_mod_ui_scale(float scale)
{
    g_modUiScale.store((std::max)(0.5f, (std::min)(3.0f, scale)));
}

float menu_quad_metres_per_px() { return kMenuMetresPerPx; }
void  set_menu_quad_max_size_m(float w, float h)
{
    g_menuQuadMaxWidthM.store(w > 0.0f ? w : 0.0f);
    g_menuQuadMaxHeightM.store(h > 0.0f ? h : 0.0f);
}

} // namespace hooks

#pragma once

// Render-resolution override, bypassing SnowRunner's own resolution clamp.
// See docs/resolution_clamp_strategies.md for how the clamp was found and why
// this is the injection point that works.
namespace hooks {

// Installs the two window hooks this needs. MUST run before the game creates
// its window, i.e. from DllMain, after hooks::init() (MinHook) and
// vrcfg::init() (so the size is already known). Idempotent. A no-op for
// ForceGameResolution=off, which leaves the game's window handling completely
// untouched. With 'auto' (vrcfg::resolution_unset(): no size chosen yet) they go
// in with nothing forced, so the size the headset asks for can be applied to the
// running game once it is known -- menu_hook.cpp's first-run notice does that.
void install_resolution_hooks();

// 0,0 = off. Otherwise the exact CLIENT size the game's main window is created
// at, overriding whatever resolution the game itself decided on. The engine
// sizes its swapchain from the window's client rect (it calls GetClientRect
// straight after creating the window), so this dictates the render resolution
// outright -- no video.dat edit, and independent of the game's own clamp.
//
// Set from the config file at startup and from the settings menu's "Render
// resolution" slider, which stores pixels rather than a percentage because the
// value is consumed before any OpenXR instance exists to scale against.
void set_force_resolution(int w, int h);
int  force_resolution_w();
int  force_resolution_h();

// DLSS UPSCALING STARTS HERE. With an upscaling mode selected (render/dlss.hpp)
// the window is sized to that mode's RENDER size instead of the forced size,
// and the forced size becomes the size of the HEADSET image, which DLSS brings
// each eye up to.
//
// True when the window really is at the reduced size: out* is the headset image
// size, render* the window's client size. Both follow a live apply, below.
bool upscale_session(int& outW, int& outH, int& renderW, int& renderH);
// The DLSS mode the window is sized for now, or dlss::kOff when it is not.
int  upscale_mode_applied();

// THE LIVE APPLY: the size and DLSS mode reach the running game, no restart.
// How, and what it took to find, is docs/resolution_clamp_strategies.md §11.
//
// install_live_resize() runs where install_frame_sync() does, once the game's
// code is decrypted. false from live_resize_available() means this session
// cannot do it, and the setting waits for the next launch as it always did: the
// signatures did not match, the game is fullscreen, or it was started with
// ForceGameResolution=off, so the window hooks above are not in.
void install_live_resize();
bool live_resize_available();

// Takes force_resolution_w/h() and dlss::mode() as they are when it runs, which
// is the next frame with nothing loading. Call it once a choice is final -- each
// apply rebuilds the game's render targets and can rebuild the headset images.
void request_resolution_apply();
// Asked for a while ago and still held back, which is what a load looks like.
bool resolution_apply_waiting();

// THE DESKTOP WINDOW, FITTED TO THE MONITOR (FitWindowToMonitor, on by default).
// The forced size is usually taller than the monitor, so the window ran off the
// screen and the mouse -- which Windows keeps on the screen -- could not reach part
// of it. The window is now shrunk to the MAIN monitor's work area, same shape, and
// kept on that monitor (a big virtual display is not needed any more); the
// swapchain keeps the full size and Windows scales it into the window. The game is
// told its window is still full size: its own GetClientRect / ScreenToClient /
// ClientToScreen / MapWindowPoints calls on the main window, and WM_SIZE and mouse
// message coordinates, are scaled between the real (fitted) and the full client
// area. Only game-code calls are scaled: this mod, ImGui and the D3D runtime see
// the real window, so their own cursor maths stays consistent.
void set_fit_window(bool on);
bool fit_window_enabled();
// ConfineMouseToWindow (on by default): while the game window is the active one
// the cursor is kept inside its client area -- SnowRunner never does this itself.
// Released while the window is inactive, minimised or being dragged.
void set_confine_mouse(bool on);
bool confine_mouse_enabled();
// The main window's client size as the GAME sees it: the full render size, even
// while the window on the desktop is fitted smaller. Use this, not GetClientRect,
// wherever the mod compares the window with the render size.
void game_client_size(void* hwnd, int& w, int& h);

// (A live ResizeTarget/ResizeBuffers pair behind an "Apply resolution now" button
// lived here until 2026-08-24. Both calls succeed and the picture does not change,
// so do not rebuild that: see the note in resolution_hook.cpp.)

} // namespace hooks

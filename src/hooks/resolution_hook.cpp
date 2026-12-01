#include "hooks/resolution_hook.h"
#include "hooks/game_addresses.h"
#include "hooks/swapchain_hook.h"
#include "render/dlss.hpp"
#include "xr/xr_mirror.h"
#include "common/config.h"
#include "common/log.h"

#include <windows.h>
#include <MinHook.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <intrin.h>

namespace hooks {
namespace {

// --------------------------------------------------------------------------
// state
// --------------------------------------------------------------------------

std::atomic<int>  g_forceW{0}, g_forceH{0};
std::atomic<bool> g_installed{false};

// The window's client size: the forced size, or -- under a DLSS upscaling mode --
// that mode's render size, with the forced size then describing the headset image
// instead. Set at install time for the CreateWindowExW detour, and by each live
// apply after that, so moving the slider alone changes neither.
std::atomic<int>  g_winW{0}, g_winH{0};
std::atomic<int>  g_upMode{0};            // dlss::Mode the window is sized for; 0 = off
std::atomic<int>  g_upOutW{0}, g_upOutH{0};
std::atomic<bool> g_upApplied{false};     // ...and it really is that size

std::atomic<bool> g_windowHooks{false};   // the hooks below are in (a size set, or 'auto')
std::atomic<HWND> g_mainWindow{nullptr};  // the game's main window, as they found it

// The live apply, see below.
std::atomic<bool>      g_applyWanted{false};
std::atomic<ULONGLONG> g_applyAskedAt{0};

uintptr_t g_exeBase = 0;
uintptr_t g_exeEnd  = 0;

void init_exe_range()
{
    HMODULE exe = GetModuleHandleW(nullptr);
    if (!exe) return;
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(exe);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(
        reinterpret_cast<uint8_t*>(exe) + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return;
    g_exeBase = reinterpret_cast<uintptr_t>(exe);
    g_exeEnd  = g_exeBase + nt->OptionalHeader.SizeOfImage;
}

// Both hooks below sit on APIs that every module in the process uses. Acting
// only on calls made by game code keeps our own overlay, the D3D runtime and
// anything else that creates a window entirely out of it.
bool caller_is_exe(void* ret)
{
    const uintptr_t a = reinterpret_cast<uintptr_t>(ret);
    return g_exeBase && a >= g_exeBase && a < g_exeEnd;
}

// --------------------------------------------------------------------------
// the desktop window, fitted to the monitor (see resolution_hook.h)
// --------------------------------------------------------------------------
std::atomic<bool> g_fitWindow{true};       // FitWindowToMonitor
std::atomic<int>  g_virtW{0}, g_virtH{0};  // client size the game asked for (full size)
std::atomic<int>  g_realW{0}, g_realH{0};  // client size the window really has

bool fit_scaling()
{
    return g_virtW.load() > 0 && g_realW.load() > 0 && g_realH.load() > 0 &&
           (g_virtW.load() != g_realW.load() || g_virtH.load() != g_realH.load());
}
float fit_sx() { return float(g_virtW.load()) / float(g_realW.load()); }
float fit_sy() { return float(g_virtH.load()) / float(g_realH.load()); }

// A game-code call about the main window, while it is fitted: the ones to scale.
bool game_call_on_main(HWND h, void* ret)
{
    return h && h == g_mainWindow.load() && fit_scaling() && caller_is_exe(ret);
}

// The frame around a client area, for this window's styles.
void frame_of(HWND hwnd, int& fw, int& fh)
{
    RECT r{0, 0, 0, 0};
    AdjustWindowRectEx(&r, DWORD(GetWindowLongPtrW(hwnd, GWL_STYLE)), GetMenu(hwnd) != nullptr,
                       DWORD(GetWindowLongPtrW(hwnd, GWL_EXSTYLE)));
    fw = r.right - r.left;
    fh = r.bottom - r.top;
}

// ALWAYS THE MAIN MONITOR. The game puts its window wherever it was last, which
// with a large virtual display (the old way round the size clamp) is that display;
// fitting to "the window's monitor" then just fitted it there. The primary monitor
// is the one at (0,0).
RECT main_work_area()
{
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi);
    return mi.rcWork;
}

// Where a window of ww x wh goes: at x,y if it fits on the main monitor's work area
// there, else at that work area's top-left corner.
void place_on_main(int& x, int& y, int ww, int wh)
{
    const RECT w = main_work_area();
    if (x < w.left || y < w.top || x + ww > w.right || y + wh > w.bottom) {
        x = w.left;
        y = w.top;
    }
}

// The game wants a client area of vw x vh: the largest same-shape client that fits
// the main monitor's work area (or the full size, if that fits). Returns the WINDOW
// size and records both client sizes for the scaling.
void fit_to_monitor(HWND hwnd, int vw, int vh, int& ww, int& wh)
{
    int fw = 0, fh = 0;
    frame_of(hwnd, fw, fh);
    MONITORINFO mi{sizeof(mi)};
    mi.rcWork = main_work_area();
    const int aw = (mi.rcWork.right - mi.rcWork.left) - fw;
    const int ah = (mi.rcWork.bottom - mi.rcWork.top) - fh;
    float s = 1.0f;
    if (aw > 0 && ah > 0 && vw > 0 && vh > 0)
        s = std::fmin(1.0f, std::fmin(float(aw) / float(vw), float(ah) / float(vh)));
    const int cw = std::max(64, int(float(vw) * s)), ch = std::max(64, int(float(vh) * s));
    const bool changed = g_virtW.load() != vw || g_virtH.load() != vh || g_realW.load() != cw || g_realH.load() != ch;
    g_virtW.store(vw);
    g_virtH.store(vh);
    g_realW.store(cw);
    g_realH.store(ch);
    ww = cw + fw;
    wh = ch + fh;
    if (changed)
        VRLOG("resolution: desktop window -- the game renders %dx%d, shown as %dx%d on the "
              "monitor (mouse scaled x%.2f)", vw, vh, cw, ch, float(vw) / float(cw));
}

// EVERY RESIZE OF THE FITTED WINDOW, whoever asks. The SetWindowPos/MoveWindow
// detours only see the game's own calls; a live resolution change (the render
// resolution slider) took the window to the full render size by another route,
// so the fit is also applied in WM_WINDOWPOSCHANGING, which every resize sends.
// Only a size larger than the main monitor, or the full render size, is changed:
// anything that already fits -- the fitted size itself, a drag -- is left alone.
// Inactive until the first fit (g_virtW set), so the start-up corrective resize,
// which must reach the full size before the fit is measured, is untouched.
void fit_window_pos(HWND h, WINDOWPOS* wp)
{
    if (!wp || (wp->flags & SWP_NOSIZE) || g_virtW.load() <= 0) return;
    int fw = 0, fh = 0;
    frame_of(h, fw, fh);
    const int cw = wp->cx - fw, ch = wp->cy - fh;
    if (cw <= 0 || ch <= 0) return;
    const RECT work = main_work_area();
    const bool tooBig = cw > (work.right - work.left) - fw || ch > (work.bottom - work.top) - fh;
    const bool fullSize = cw == g_virtW.load() && ch == g_virtH.load();
    if (!tooBig && !fullSize) return;
    int ww = 0, wh = 0;
    fit_to_monitor(h, cw, ch, ww, wh);
    if (ww == wp->cx && wh == wp->cy) return;
    const int askedW = wp->cx, askedH = wp->cy;
    wp->cx = ww;
    wp->cy = wh;
    int x = wp->x, y = wp->y;
    if (wp->flags & SWP_NOMOVE) {
        RECT wr{};
        GetWindowRect(h, &wr);
        x = wr.left;
        y = wr.top;
    }
    const int wasX = x, wasY = y;
    place_on_main(x, y, ww, wh);
    if (!(wp->flags & SWP_NOMOVE) || x != wasX || y != wasY) {
        wp->x = x;
        wp->y = y;
        wp->flags &= ~SWP_NOMOVE;
    }
    VRLOG("resolution: window resize to %dx%d kept on the monitor as %dx%d", askedW, askedH, ww, wh);
}

// After a live resolution change: if the window's real client area is not the
// fitted size for the new render size, fit it again (the mod's own call, which
// the detours pass through).
void refit_main_window(HWND hwnd, int vw, int vh)
{
    if (!hwnd || !g_fitWindow.load() || vw <= 0 || vh <= 0) return;
    RECT cr{};
    GetClientRect(hwnd, &cr);   // the mod's own call: the real size
    const int cw = cr.right - cr.left, ch = cr.bottom - cr.top;
    int ww = 0, wh = 0;
    fit_to_monitor(hwnd, vw, vh, ww, wh);
    if (cw == g_realW.load() && ch == g_realH.load()) return;
    RECT wr{};
    GetWindowRect(hwnd, &wr);
    int x = wr.left, y = wr.top;
    place_on_main(x, y, ww, wh);
    SetWindowPos(hwnd, nullptr, x, y, ww, wh, SWP_NOZORDER | SWP_NOACTIVATE);
    VRLOG("resolution: window client was %dx%d after the resolution change -- fitted again", cw, ch);
}

// ---- the mouse kept in the window (ConfineMouseToWindow) ----
// SnowRunner never confines the cursor itself (it does not even import ClipCursor);
// with a window smaller than the screen the mouse simply walked off it. While the
// game window is the active one, the cursor is clipped to its client area; losing
// activation, minimising or dragging the window releases it, and the first mouse
// move over the window puts it back (Windows also drops a clip on its own, e.g.
// for a UAC prompt).
std::atomic<bool> g_confineMouse{true};
std::atomic<bool> g_clipped{false};

void release_mouse()
{
    if (g_clipped.exchange(false)) ClipCursor(nullptr);
}

void confine_mouse(HWND h)
{
    if (!g_confineMouse.load() || GetForegroundWindow() != h || IsIconic(h)) {
        release_mouse();
        return;
    }
    RECT cr{};
    if (!GetClientRect(h, &cr) || cr.right <= cr.left || cr.bottom <= cr.top) return;
    POINT tl{cr.left, cr.top}, br{cr.right, cr.bottom};
    ClientToScreen(h, &tl);   // the mod's own calls: real screen pixels
    ClientToScreen(h, &br);
    const RECT want{tl.x, tl.y, br.x, br.y};
    RECT now{};
    GetClipCursor(&now);
    if (!g_clipped.load() || !EqualRect(&now, &want)) {
        ClipCursor(&want);
        g_clipped.store(true);
    }
}

LPARAM scale_point_lparam(LPARAM lp)
{
    int x = short(LOWORD(lp)), y = short(HIWORD(lp));
    x = int(float(x) * fit_sx());
    y = int(float(y) * fit_sy());
    return MAKELPARAM(WORD(short(x)), WORD(short(y)));
}

// The window-manager ceiling has to clear the requested client size plus the
// window frame; Windows applies its limit to the WINDOW size, so an exact-fit
// ceiling would still clip by the border width.
bool ceiling_size(LONG& cx, LONG& cy)
{
    const int w = g_forceW.load(), h = g_forceH.load();
    if (w <= 0 || h <= 0) return false;
    cx = (LONG)w + 512;
    cy = (LONG)h + 512;
    return true;
}

// --------------------------------------------------------------------------
// hooks
// --------------------------------------------------------------------------

using PFN_CreateWindowExW = HWND (WINAPI*)(DWORD, LPCWSTR, LPCWSTR, DWORD, int, int, int, int,
                                           HWND, HMENU, HINSTANCE, LPVOID);
using PFN_RegisterClassW  = ATOM (WINAPI*)(const WNDCLASSW*);

PFN_CreateWindowExW real_CreateWindowExW = nullptr;
PFN_RegisterClassW  real_RegisterClassW = nullptr;

// --------------------------------------------------------------------------
// WM_GETMINMAXINFO ceiling
// --------------------------------------------------------------------------
//
// Forcing the size is only half the job: Windows independently refuses to size
// a window beyond MINMAXINFO::ptMaxTrackSize, which defaults to the virtual
// screen plus the frame. Measured on a 1920x1080 desktop at 125% scaling:
// asking for a 2688x2688 client (2706x2733 window) produced a 1942x1102
// window -- exactly that default -- and hence a 1924x1057 swapchain. Raising
// the ceiling is what lets the forced size actually stick, and it is also why
// the old 3000x3000 virtual-display workaround worked: a larger virtual screen
// lifts this limit as a side effect.
//
// The clamp lands INSIDE CreateWindowExW -- the game creates its window at its
// final size in one shot and never calls SetWindowPos or MoveWindow during
// startup at all. Subclassing after CreateWindowExW returns is therefore one
// step too late: WM_GETMINMAXINFO has already been answered, with the default
// ceiling, by the class's own proc. The ceiling has to exist BEFORE the window
// does, so the window procedure is substituted at RegisterClassW time.
struct Subclassed { HWND hwnd; WNDPROC orig; };
constexpr int kMaxSubclassed = 32;
Subclassed g_sub[kMaxSubclassed]{};
std::atomic<int> g_subCount{0};

// Classes whose lpfnWndProc we substituted at registration.
struct ClassEntry { ATOM atom; WNDPROC orig; };
constexpr int kMaxClasses = 16;
ClassEntry g_cls[kMaxClasses]{};
std::atomic<int> g_clsCount{0};

WNDPROC class_orig_for_atom(ATOM a)
{
    if (!a) return nullptr;
    for (int i = 0; i < kMaxClasses; ++i)
        if (g_cls[i].atom == a) return g_cls[i].orig;
    return nullptr;
}

// Scans the whole table rather than up to g_subCount, and the writer fills
// `hwnd` last: an entry becomes findable only once its `orig` is already
// there, so a message arriving mid-install can never route to a half-built
// entry and fall through to DefWindowProc (which would eat it).
WNDPROC orig_proc_for(HWND h)
{
    for (int i = 0; i < kMaxSubclassed; ++i)
        if (g_sub[i].hwnd == h) return g_sub[i].orig;
    return nullptr;
}

void remember_window(HWND h, WNDPROC orig)
{
    const int slot = g_subCount.fetch_add(1);
    if (slot >= kMaxSubclassed) return;   // table full: correct, just uncached
    g_sub[slot].orig = orig;
    g_sub[slot].hwnd = h;                 // published last -- see orig_proc_for()
}

LRESULT CALLBACK Detour_WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    // Per-window table first (one array scan, no syscall). Windows born from a
    // class we patched are not in it until their first message, so fall back
    // to the class table via the window's atom and cache the answer.
    // The mouse kept in the game window (ConfineMouseToWindow).
    if (h == g_mainWindow.load()) {
        switch (msg) {
        case WM_ACTIVATE:
            if (LOWORD(wp) == WA_INACTIVE) release_mouse();
            else confine_mouse(h);
            break;
        case WM_ENTERSIZEMOVE:
        case WM_KILLFOCUS:
            release_mouse();
            break;
        case WM_EXITSIZEMOVE:
        case WM_SETFOCUS:
        case WM_MOUSEMOVE:
        case WM_WINDOWPOSCHANGED:
            confine_mouse(h);
            break;
        case WM_SIZE:
            if (wp == SIZE_MINIMIZED) release_mouse();
            else confine_mouse(h);
            break;
        case WM_NCDESTROY:
            release_mouse();
            break;
        default:
            break;
        }
    }

    // Any resize of the fitted window stays on the monitor (fit_window_pos). Before
    // the real handler: DefWindowProc applies the tracking limits to this same struct.
    if (msg == WM_WINDOWPOSCHANGING && lp && h == g_mainWindow.load() && g_fitWindow.load())
        fit_window_pos(h, reinterpret_cast<WINDOWPOS*>(lp));

    // A fitted window: the game sees its full-size client area (resolution_hook.h).
    // Wheel messages carry SCREEN coordinates, which are real, so they pass as they are.
    if (h == g_mainWindow.load() && fit_scaling()) {
        if (msg == WM_SIZE && lp)
            lp = MAKELPARAM(WORD(g_virtW.load()), WORD(g_virtH.load()));
        else if ((msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST && msg != WM_MOUSEWHEEL &&
                  msg != WM_MOUSEHWHEEL) || msg == WM_MOUSEHOVER)
            lp = scale_point_lparam(lp);
    }

    WNDPROC orig = orig_proc_for(h);
    if (!orig) {
        orig = class_orig_for_atom(static_cast<ATOM>(GetClassWord(h, GCW_ATOM)));
        if (orig) remember_window(h, orig);
    }
    LRESULT r = orig ? CallWindowProcW(orig, h, msg, wp, lp)
                     : DefWindowProcW(h, msg, wp, lp);

    // AFTER the real handler: DefWindowProc is what fills MINMAXINFO in, so
    // overriding before it runs would simply be overwritten.
    if (msg == WM_GETMINMAXINFO && lp) {
        LONG cx = 0, cy = 0;
        if (ceiling_size(cx, cy)) {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
            if (mmi->ptMaxTrackSize.x < cx) mmi->ptMaxTrackSize.x = cx;
            if (mmi->ptMaxTrackSize.y < cy) mmi->ptMaxTrackSize.y = cy;
            if (mmi->ptMaxSize.x < cx)      mmi->ptMaxSize.x = cx;
            if (mmi->ptMaxSize.y < cy)      mmi->ptMaxSize.y = cy;
        }
    }

    // Drop the entry before the HWND value can be recycled by a later window,
    // which would otherwise inherit this one's original proc.
    if (msg == WM_NCDESTROY) {
        for (int i = 0; i < kMaxSubclassed; ++i)
            if (g_sub[i].hwnd == h) { g_sub[i].hwnd = nullptr; break; }
    }
    return r;
}

// The fix for the "one step too late" problem above: substitute the window
// procedure at class-registration time, so it is already in place when
// CreateWindowExW sends the very first WM_GETMINMAXINFO.
ATOM WINAPI Detour_RegisterClassW(const WNDCLASSW* wc)
{
    void* ret = _ReturnAddress();
    if (!wc || !wc->lpfnWndProc || !caller_is_exe(ret))
        return real_RegisterClassW(wc);

    // Reserve the slot BEFORE substituting: a class registered with our proc
    // but no recorded original would route every message to DefWindowProc,
    // which silently breaks the window rather than failing loudly.
    const int slot = g_clsCount.fetch_add(1);
    if (slot >= kMaxClasses)
        return real_RegisterClassW(wc);

    WNDCLASSW copy = *wc;
    copy.lpfnWndProc = &Detour_WndProc;
    ATOM atom = real_RegisterClassW(&copy);
    if (!atom)
        return real_RegisterClassW(wc);   // retry unmodified rather than fail the game

    g_cls[slot].orig = wc->lpfnWndProc;
    g_cls[slot].atom = atom;              // published last
    VRLOG("resolution: hooked window class atom=0x%04X at registration "
          "(WM_GETMINMAXINFO ceiling active before any window exists)", atom);
    return atom;
}

HWND WINAPI Detour_CreateWindowExW(DWORD exStyle, LPCWSTR cls, LPCWSTR name, DWORD style,
                                   int x, int y, int w, int h, HWND parent, HMENU menu,
                                   HINSTANCE inst, LPVOID param)
{
    void* ret = _ReturnAddress();

    // Replace the size the game decided on with ours, before the window is
    // ever created. This is the cleanest injection point available -- the
    // engine sizes its swapchain from GetClientRect on this window immediately
    // afterwards (exe+0x13C2929), so the window IS the source of truth for
    // render resolution. The game's own settings object keeps whatever
    // video.dat said and does not need to agree: it already disagreed for
    // weeks while the clamp was active (settings 2688x2688, actual 1902x977)
    // with no ill effect.
    //
    // Only the first top-level, captioned, explicitly-sized window created by
    // game code is touched -- that is the main window, and the log line below
    // makes it obvious if this ever picks the wrong one.
    //
    // FOUND EVEN WITH NO SIZE TO FORCE. A first launch (ForceGameResolution=auto)
    // creates the window at the game's own size and only learns the headset's
    // once a runtime is up; the live apply then resizes this window, so it has to
    // know which one it is.
    static std::atomic<bool> s_found{false};
    const int fw = g_winW.load(), fh = g_winH.load();
    bool isMain = false;
    if (caller_is_exe(ret) && !(style & WS_CHILD) && (style & WS_CAPTION) && w > 0 && h > 0) {
        bool expected = false;
        isMain = s_found.compare_exchange_strong(expected, true);
    }
    if (isMain && fw > 0 && fh > 0) {
        RECT want{ 0, 0, fw, fh };
        AdjustWindowRectEx(&want, style, menu != nullptr, exStyle);
        const int newW = want.right - want.left, newH = want.bottom - want.top;
        VRLOG("resolution: overriding main window %dx%d -> %dx%d (client %dx%d + frame %dx%d)",
              w, h, newW, newH, fw, fh, newW - fw, newH - fh);
        w = newW;
        h = newH;
        if (g_upMode.load() != dlss::kOff) g_upApplied.store(true);
    } else if (isMain) {
        VRLOG("resolution: main window created at the game's own %dx%d -- no size set yet", w, h);
    }

    HWND hwnd = real_CreateWindowExW(exStyle, cls, name, style, x, y, w, h,
                                     parent, menu, inst, param);
    if (isMain) g_mainWindow.store(hwnd);
    if (!hwnd || !caller_is_exe(ret) || (style & WS_CHILD))
        return hwnd;

    // Only subclass windows whose class we did NOT already patch at
    // registration -- otherwise Detour_WndProc would end up chained to itself
    // and every message would run our WM_GETMINMAXINFO block twice.
    const bool classHooked = class_orig_for_atom(
        static_cast<ATOM>(GetClassWord(hwnd, GCW_ATOM))) != nullptr;
    if (!classHooked) {
        // Reserve the slot BEFORE redirecting the window proc: a successful
        // SetWindowLongPtrW with nowhere to store the original would leave the
        // window pointed at a detour that can only fall back to DefWindowProc,
        // silently breaking every message the game handles itself.
        const int slot = g_subCount.fetch_add(1);
        if (slot >= kMaxSubclassed)
            return hwnd;
        auto prev = reinterpret_cast<WNDPROC>(
            SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&Detour_WndProc)));
        if (!prev)
            return hwnd;
        g_sub[slot].orig = prev;
        g_sub[slot].hwnd = hwnd;      // published last -- see orig_proc_for()
    }

    RECT wr{};
    GetWindowRect(hwnd, &wr);
    const int gotW = wr.right - wr.left, gotH = wr.bottom - wr.top;
    if (gotW != w || gotH != h)
        VRLOG("resolution: game window 0x%p asked %dx%d, got %dx%d  [class hook %s]",
              (void*)hwnd, w, h, gotW, gotH,
              classHooked ? "ACTIVE" : "missed -- subclassed after the fact");

    // Fallback for the case the class hook did not cover: the window was born
    // clamped, but our proc is on it now, so ask again. Safe to do from here
    // even though the game is still inside its own CreateWindowExW call -- the
    // window is WS_VISIBLE, so its proc has already handled a WM_SIZE from
    // creation and a second one is nothing new. The game reads the result back
    // with GetClientRect immediately after this returns, so fixing the size
    // here is enough to carry through to the swapchain.
    if (w > 0 && h > 0 && (gotW < w || gotH < h) && fw > 0 && !(style & WS_POPUP)) {
        SetWindowPos(hwnd, nullptr, 0, 0, w, h, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        RECT after{};
        GetWindowRect(hwnd, &after);
        int nowW = after.right - after.left, nowH = after.bottom - after.top;
        if (nowW < w || nowH < h) {
            // SWP_NOSENDCHANGING skips the WM_WINDOWPOSCHANGING round trip,
            // which is where DefWindowProc applies the tracking limits at all.
            SetWindowPos(hwnd, nullptr, 0, 0, w, h,
                         SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
            GetWindowRect(hwnd, &after);
            nowW = after.right - after.left; nowH = after.bottom - after.top;
        }
        VRLOG("resolution: corrective resize to %dx%d -> %dx%d %s", w, h, nowW, nowH,
              (nowW >= w && nowH >= h) ? "OK" : "STILL CLAMPED");
    }

    // Fit it to the monitor. The engine reads the size back with GetClientRect the
    // moment this returns, and gets the full size from Detour_GetClientRect.
    if (isMain && g_fitWindow.load()) {
        RECT cr{};
        GetClientRect(hwnd, &cr);   // the mod's own call: the real size
        if (cr.right > 0 && cr.bottom > 0) {
            int ww = 0, wh = 0;
            fit_to_monitor(hwnd, cr.right - cr.left, cr.bottom - cr.top, ww, wh);
            RECT wr{};
            GetWindowRect(hwnd, &wr);
            int x = wr.left, y = wr.top;
            place_on_main(x, y, ww, wh);
            SetWindowPos(hwnd, nullptr, x, y, ww, wh, SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }
    return hwnd;
}

// The game moving or resizing its main window -- its own resize (the live apply
// below runs it) does exactly this -- is re-fitted to the monitor.
using PFN_SetWindowPos     = BOOL (WINAPI*)(HWND, HWND, int, int, int, int, UINT);
using PFN_MoveWindow       = BOOL (WINAPI*)(HWND, int, int, int, int, BOOL);
using PFN_GetClientRect    = BOOL (WINAPI*)(HWND, LPRECT);
using PFN_ScreenToClient   = BOOL (WINAPI*)(HWND, LPPOINT);
using PFN_ClientToScreen   = BOOL (WINAPI*)(HWND, LPPOINT);
using PFN_MapWindowPoints  = int  (WINAPI*)(HWND, HWND, LPPOINT, UINT);
PFN_SetWindowPos    real_SetWindowPos    = nullptr;
PFN_MoveWindow      real_MoveWindow      = nullptr;
PFN_GetClientRect   real_GetClientRect   = nullptr;
PFN_ScreenToClient  real_ScreenToClient  = nullptr;
PFN_ClientToScreen  real_ClientToScreen  = nullptr;
PFN_MapWindowPoints real_MapWindowPoints = nullptr;

BOOL WINAPI Detour_SetWindowPos(HWND hwnd, HWND after, int x, int y, int cx, int cy, UINT flags)
{
    if (g_fitWindow.load() && hwnd && hwnd == g_mainWindow.load() && !(flags & SWP_NOSIZE) &&
        caller_is_exe(_ReturnAddress())) {
        int fw = 0, fh = 0, ww = 0, wh = 0;
        frame_of(hwnd, fw, fh);
        fit_to_monitor(hwnd, cx - fw, cy - fh, ww, wh);
        if (!(flags & SWP_NOMOVE)) place_on_main(x, y, ww, wh);
        return real_SetWindowPos(hwnd, after, x, y, ww, wh, flags);
    }
    return real_SetWindowPos(hwnd, after, x, y, cx, cy, flags);
}

BOOL WINAPI Detour_MoveWindow(HWND hwnd, int x, int y, int cx, int cy, BOOL repaint)
{
    if (g_fitWindow.load() && hwnd && hwnd == g_mainWindow.load() && caller_is_exe(_ReturnAddress())) {
        int fw = 0, fh = 0, ww = 0, wh = 0;
        frame_of(hwnd, fw, fh);
        fit_to_monitor(hwnd, cx - fw, cy - fh, ww, wh);
        place_on_main(x, y, ww, wh);
        return real_MoveWindow(hwnd, x, y, ww, wh, repaint);
    }
    return real_MoveWindow(hwnd, x, y, cx, cy, repaint);
}

BOOL WINAPI Detour_GetClientRect(HWND h, LPRECT r)
{
    const BOOL ok = real_GetClientRect(h, r);
    if (ok && r && game_call_on_main(h, _ReturnAddress())) {
        r->left = r->top = 0;
        r->right = g_virtW.load();
        r->bottom = g_virtH.load();
    }
    return ok;
}

BOOL WINAPI Detour_ScreenToClient(HWND h, LPPOINT p)
{
    const BOOL ok = real_ScreenToClient(h, p);
    if (ok && p && game_call_on_main(h, _ReturnAddress())) {
        p->x = LONG(float(p->x) * fit_sx());
        p->y = LONG(float(p->y) * fit_sy());
    }
    return ok;
}

BOOL WINAPI Detour_ClientToScreen(HWND h, LPPOINT p)
{
    if (p && game_call_on_main(h, _ReturnAddress())) {
        p->x = LONG(float(p->x) / fit_sx());
        p->y = LONG(float(p->y) / fit_sy());
    }
    return real_ClientToScreen(h, p);
}

int WINAPI Detour_MapWindowPoints(HWND from, HWND to, LPPOINT pts, UINT n)
{
    void* ret = _ReturnAddress();
    const bool fromMain = game_call_on_main(from, ret), toMain = game_call_on_main(to, ret);
    if (fromMain == toMain || !pts) return real_MapWindowPoints(from, to, pts, n);
    if (fromMain)
        for (UINT i = 0; i < n; ++i) {
            pts[i].x = LONG(float(pts[i].x) / fit_sx());
            pts[i].y = LONG(float(pts[i].y) / fit_sy());
        }
    const int r = real_MapWindowPoints(from, to, pts, n);
    if (toMain)
        for (UINT i = 0; i < n; ++i) {
            pts[i].x = LONG(float(pts[i].x) * fit_sx());
            pts[i].y = LONG(float(pts[i].y) * fit_sy());
        }
    return r;
}

template <typename Fn>
bool hook_api(const wchar_t* mod, const char* name, Fn detour, Fn* original)
{
    void* target = nullptr;
    if (MH_CreateHookApiEx(mod, name, reinterpret_cast<void*>(detour),
                           reinterpret_cast<void**>(original), &target) != MH_OK)
        return false;
    return MH_EnableHook(target) == MH_OK;
}

// --------------------------------------------------------------------------
// the live apply
// --------------------------------------------------------------------------
//
// THE ENGINE RESIZES ITSELF, IF ASKED IN ITS OWN TERMS. Its settings apply calls
// its display apply when the requested size changes, and that does the whole job:
// window, device lost, device reset, swapchain, every render target. So the size
// goes where the display apply reads it, and the display apply runs.
//
// FROM A HOOK ON THE SETTINGS APPLY AND NOWHERE ELSE. Device lost waits with no
// timeout on the load job in progress, so the display apply hangs the game during
// a load -- the first version called it from OnFrameMove and did exactly that.
// OnFrameMove only reaches the settings apply when nothing is loading, so a detour
// there inherits the whole guard, and a request made during a load simply waits.
//
// THE REQUEST IS PUT BACK AFTERWARDS, because the settings apply re-reads the
// object from the game's own variables and compares the two: a size left behind
// would read as a change, on whichever frame the player next touched a video
// setting, and resize the window back to what those variables say. Restored, the
// object is exactly as it is after a launch, when the window disagrees with it
// and nothing minds.
//
// THE CLAMP is the two limits of docs/resolution_clamp_strategies.md §2 again. The
// window apply takes the size down to the monitor's work area, so that is enlarged
// for this one call; the window manager's ceiling is WM_GETMINMAXINFO above, which
// follows g_forceW. MoveWindow is the only thing this ever moves past the desktop.
constexpr LONG kSpoofedWorkArea = 16384;   // D3D11's own largest texture
constexpr int  kCfgRequestW = 0x28, kCfgRequestH = 0x2C, kCfgMode = 0x3C;

using PFN_GetMonitorInfoA = BOOL (WINAPI*)(HMONITOR, LPMONITORINFO);
using PFN_SettingsApply   = void (*)(void*);
using PFN_DisplayApply    = void (*)();

PFN_GetMonitorInfoA real_GetMonitorInfoA = nullptr;
PFN_SettingsApply   real_SettingsApply   = nullptr;
PFN_DisplayApply    g_displayApply       = nullptr;
std::atomic<bool>   g_spoofWorkArea{false};
uint8_t**           g_settings = nullptr;

BOOL WINAPI Detour_GetMonitorInfoA(HMONITOR mon, LPMONITORINFO mi)
{
    void* ret = _ReturnAddress();
    const BOOL ok = real_GetMonitorInfoA(mon, mi);
    if (ok && mi && g_spoofWorkArea.load() && caller_is_exe(ret)) {
        mi->rcWork.right  = mi->rcWork.left + kSpoofedWorkArea;
        mi->rcWork.bottom = mi->rcWork.top + kSpoofedWorkArea;
    }
    return ok;
}

// The size the game renders at, not the (possibly fitted) window's.
void client_size(HWND hwnd, int& w, int& h)
{
    game_client_size(hwnd, w, h);
}

// The engine's own resize, to a client size of w x h.
void run_display_apply(int w, int h)
{
    uint8_t* cfg = *g_settings;
    int* reqW = reinterpret_cast<int*>(cfg + kCfgRequestW);
    int* reqH = reinterpret_cast<int*>(cfg + kCfgRequestH);
    const int oldW = *reqW, oldH = *reqH;

    xr::before_game_resize();
    *reqW = w;
    *reqH = h;
    g_spoofWorkArea.store(true);
    g_displayApply();
    g_spoofWorkArea.store(false);
    *reqW = oldW;
    *reqH = oldH;
}

void apply_resolution()
{
    const HWND hwnd = g_mainWindow.load();
    const int outW = g_forceW.load(), outH = g_forceH.load();
    if (!live_resize_available() || outW <= 0 || outH <= 0) return;

    // The same rule as install_resolution_hooks().
    const int mode = dlss::mode();
    const int upMode = dlss::compiled_in() && dlss::is_upscaling(mode) ? mode : (int)dlss::kOff;
    int rw = outW, rh = outH;
    dlss::render_size_for(upMode, outW, outH, rw, rh);

    int gotW = 0, gotH = 0;
    client_size(hwnd, gotW, gotH);
    if (gotW != rw || gotH != rh) {
        const ULONGLONG t0 = GetTickCount64();
        run_display_apply(rw, rh);
        const int wasW = gotW, wasH = gotH;
        client_size(hwnd, gotW, gotH);
        VRLOG("resolution: the game resized %dx%d -> %dx%d in %llu ms%s", wasW, wasH, gotW, gotH,
              GetTickCount64() - t0, gotW == rw && gotH == rh ? "" : " -- NOT the size asked for");
        RECT real{};
        GetClientRect(hwnd, &real);   // the mod's own call: the real size
        if ((gotW == rw && gotH == rh) || (real.right - real.left == rw && real.bottom - real.top == rh)) {
            refit_main_window(hwnd, rw, rh);
            client_size(hwnd, gotW, gotH);   // the game's view again (the full render size)
        }
    }

    // What the window turned out to be, whatever was asked for: a clamped one is
    // no render size for DLSS, and keeps the 1:1 canvas (xr_mirror.cpp).
    const bool upscaling = upMode != dlss::kOff && gotW == rw && gotH == rh;
    g_winW.store(gotW);
    g_winH.store(gotH);
    g_upOutW.store(outW);
    g_upOutH.store(outH);
    g_upMode.store(upscaling ? upMode : (int)dlss::kOff);
    g_upApplied.store(upscaling);
    if (upscaling) {
        const char* by = dlss::method_name(dlss::method());
        VRLOG("resolution: %s %s -- the game renders at %dx%d, and %s brings each eye up "
              "to %dx%d", by, dlss::mode_name(upMode), gotW, gotH, by, outW, outH);
    }

    dlss::on_resized();
    xr::on_game_resized((uint32_t)gotW, (uint32_t)gotH);
}

void Detour_SettingsApply(void* self)
{
    if (g_applyWanted.exchange(false))
        apply_resolution();
    real_SettingsApply(self);
}

} // namespace

void install_resolution_hooks()
{
    bool expected = false;
    if (!g_installed.compare_exchange_strong(expected, true))
        return;

    init_exe_range();

    const int w = g_forceW.load(), h = g_forceH.load();
    const bool sized = w > 0 && h > 0;
    if (!sized && !vrcfg::resolution_unset()) {
        // ForceGameResolution=off: leave the game's window handling completely
        // alone rather than installing pass-through detours on it.
        VRLOG("resolution: not installed (ForceGameResolution=off)%s",
              dlss::is_upscaling(dlss::mode())
                  ? " -- DLSS upscaling needs it: it sets the headset image size"
                  : "");
        return;
    }
    // 'auto' -- the first launch -- has no size yet either, but is about to get
    // one: the first-run notice (menu_hook.cpp) reads it from the headset and
    // applies it to the running game. That apply needs what these hooks provide,
    // the window ceiling and the main window's handle, so they go in now with
    // nothing forced: the window is created exactly as it would be without them.

    // DLSS UPSCALING: the game renders at the mode's render size and DLSS
    // brings each eye up to the forced size at Present (render/dlss.hpp). The
    // window is the one place the engine takes its render size from, so this
    // is where a mode the config starts with has to act.
    int cw = w, ch = h;
    const int upMode = dlss::mode();
    if (sized && dlss::compiled_in() && dlss::is_upscaling(upMode)) {
        dlss::render_size_for(upMode, w, h, cw, ch);
        g_upMode.store(upMode);
        g_upOutW.store(w);
        g_upOutH.store(h);
        VRLOG("resolution: DLSS %s -- the game renders at %dx%d, and DLSS brings each "
              "eye up to %dx%d", dlss::mode_name(upMode), cw, ch, w, h);
    }
    g_winW.store(cw);
    g_winH.store(ch);

    const bool okCreate = hook_api(L"user32", "CreateWindowExW",
                                   &Detour_CreateWindowExW, &real_CreateWindowExW);
    // Without this one the forced size is created and then immediately clamped
    // back by the window manager -- see the WM_GETMINMAXINFO comment above.
    const bool okClass  = hook_api(L"user32", "RegisterClassW",
                                   &Detour_RegisterClassW, &real_RegisterClassW);
    g_windowHooks.store(okCreate && okClass);

    if (g_fitWindow.load() && okCreate && okClass) {
        const bool okFit = hook_api(L"user32", "SetWindowPos", &Detour_SetWindowPos, &real_SetWindowPos) &&
                           hook_api(L"user32", "MoveWindow", &Detour_MoveWindow, &real_MoveWindow) &&
                           hook_api(L"user32", "GetClientRect", &Detour_GetClientRect, &real_GetClientRect) &&
                           hook_api(L"user32", "ScreenToClient", &Detour_ScreenToClient, &real_ScreenToClient) &&
                           hook_api(L"user32", "ClientToScreen", &Detour_ClientToScreen, &real_ClientToScreen) &&
                           hook_api(L"user32", "MapWindowPoints", &Detour_MapWindowPoints, &real_MapWindowPoints);
        if (!okFit) g_fitWindow.store(false);   // never half-scaled
        VRLOG("resolution: desktop window fitted to the monitor (FitWindowToMonitor) -- hooks %s",
              okFit ? "ok" : "FAILED, window left at full size");
    } else if (!g_fitWindow.load()) {
        VRLOG("resolution: desktop window at full size (FitWindowToMonitor=false)");
    }
    if (sized)
        VRLOG("resolution: forcing %dx%d -- CreateWindowExW hook %s, RegisterClassW hook %s",
              cw, ch, okCreate ? "ok" : "FAILED", okClass ? "ok" : "FAILED");
    else
        VRLOG("resolution: no size yet (ForceGameResolution=auto) -- the game's own size until "
              "the headset's is applied; CreateWindowExW hook %s, RegisterClassW hook %s",
              okCreate ? "ok" : "FAILED", okClass ? "ok" : "FAILED");
}

void install_live_resize()
{
    static std::atomic<bool> s_done{false};
    if (s_done.exchange(true)) return;

    const GameAddresses& a = game_addresses();
    if (!a.settingsApply || !a.displayApply || !a.windowSettings) {
        VRLOG("resolution: no live apply -- the engine's addresses were not found, so a new "
              "size or DLSS mode waits for a restart");
        return;
    }
    if (!g_windowHooks.load()) {
        VRLOG("resolution: no live apply this session -- the window hooks are not in "
              "(ForceGameResolution=off, or they failed above), so a new size waits for a "
              "restart");
        return;
    }

    uint8_t* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    g_settings     = reinterpret_cast<uint8_t**>(base + a.windowSettings);
    g_displayApply = reinterpret_cast<PFN_DisplayApply>(base + a.displayApply);

    const bool okMonitor = hook_api(L"user32", "GetMonitorInfoA", &Detour_GetMonitorInfoA,
                                    &real_GetMonitorInfoA);
    void* target = base + a.settingsApply;
    const bool okApply = okMonitor &&
                         MH_CreateHook(target, reinterpret_cast<void*>(&Detour_SettingsApply),
                                       reinterpret_cast<void**>(&real_SettingsApply)) == MH_OK &&
                         MH_EnableHook(target) == MH_OK;
    if (!okApply) real_SettingsApply = nullptr;
    VRLOG("resolution: live apply %s", okApply ? "ready" : "hook FAILED -- changes wait for a restart");
}

bool live_resize_available()
{
    if (!real_SettingsApply || !g_mainWindow.load() || !*g_settings) return false;
    return *reinterpret_cast<const int*>(*g_settings + kCfgMode) == 0;
}

void request_resolution_apply()
{
    if (!live_resize_available()) return;
    g_applyAskedAt.store(GetTickCount64());
    g_applyWanted.store(true);
}

bool resolution_apply_waiting()
{
    constexpr ULONGLONG kOneFrameIsNotWaiting = 250;
    return g_applyWanted.load() && GetTickCount64() - g_applyAskedAt.load() > kOneFrameIsNotWaiting;
}

// A LIVE RESIZE FROM OUTSIDE THE ENGINE DOES NOT WORK, and this is the record of
// why, because it looks as if it does. apply_resolution_now(), removed 2026-08-24,
// sat behind an "Apply resolution now" button and drove IDXGISwapChain::ResizeTarget
// -> ResizeBuffers, the same pair the game's own video settings and its fullscreen
// toggle use. Both calls succeeded. But the engine does not re-derive its render
// size from a swapchain it did not resize itself, so the picture was resized
// without being re-rendered.
//
// Do not rebuild that on the evidence that the calls succeed. They always did. The
// live apply above works because the engine runs its own device reset.

void set_force_resolution(int w, int h) { g_forceW.store(w); g_forceH.store(h); }

// Read at startup only: the hooks it needs go in with the window hooks.
void set_fit_window(bool on) { g_fitWindow.store(on); }
bool fit_window_enabled()    { return g_fitWindow.load(); }

void set_confine_mouse(bool on)
{
    g_confineMouse.store(on);
    if (!on) release_mouse();
}
bool confine_mouse_enabled() { return g_confineMouse.load(); }

void game_client_size(void* hwnd, int& w, int& h)
{
    const HWND hw = static_cast<HWND>(hwnd);
    if (hw && hw == g_mainWindow.load() && fit_scaling()) {
        w = g_virtW.load();
        h = g_virtH.load();
        return;
    }
    RECT cr{};
    GetClientRect(hw, &cr);
    w = cr.right - cr.left;
    h = cr.bottom - cr.top;
}
int  force_resolution_w()               { return g_forceW.load(); }
int  force_resolution_h()               { return g_forceH.load(); }

bool upscale_session(int& outW, int& outH, int& renderW, int& renderH)
{
    if (!g_upApplied.load()) return false;
    outW = g_upOutW.load();  outH = g_upOutH.load();
    renderW = g_winW.load(); renderH = g_winH.load();
    return outW > 0 && outH > 0 && renderW > 0 && renderH > 0;
}

int upscale_mode_applied() { return g_upApplied.load() ? g_upMode.load() : (int)dlss::kOff; }

} // namespace hooks

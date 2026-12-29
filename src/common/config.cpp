#include "common/config.h"
#include "common/log.h"
#include "hooks/viewbuild_hook.h"
#include "hooks/camera_hook.h"
#include "hooks/camera_fov.h"
#include "hooks/menu_hook.h"
#include "hooks/cbuffer_hook.h"
#include "hooks/depth_probe.h"
#include "hooks/ui_hook.h"
#include "hooks/shader_cull.h"
#include "hooks/resolution_hook.h"
#include "render/dlss.hpp"
#include "hooks/pattern_scan.h"
#include "render/smudge_layer.hpp"
#include "xr/xr_mirror.h"
#include "xr/xr_input.h"

#include <windows.h>
#include <xinput.h>

#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>

namespace vrcfg {
namespace {

// --- path resolution (next to this DLL, same technique as frame_dump.cpp's
// dump_dir(): self-locate via the address of a function in this module
// rather than needing an HMODULE threaded in from DllMain) -------------

// Trailing backslash included. Empty on failure, which leaves every caller
// with a bare filename -- i.e. the process working directory, which is where
// the file would have gone before this module knew how to self-locate.
std::wstring dll_dir()
{
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&dll_dir), &self);
    wchar_t path[MAX_PATH]{};
    DWORD len = GetModuleFileNameW(self, path, MAX_PATH);
    if (len == 0 || len >= MAX_PATH)
        return L"";
    for (wchar_t* p = path + len; p > path; --p) {
        if (p[-1] == L'\\') { *p = L'\0'; break; }
    }
    return std::wstring(path);
}

std::wstring config_path() { return dll_dir() + L"Snowrunner_VR_config.txt"; }

// --- raw Win32 file I/O (no CRT FILE*, matching log.cpp's idiom) ------

std::string read_file(const std::wstring& path)
{
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return {};
    std::string data;
    LARGE_INTEGER size{};
    if (GetFileSizeEx(h, &size) && size.QuadPart > 0 && size.QuadPart < 1'000'000) {
        data.resize(static_cast<size_t>(size.QuadPart));
        DWORD read = 0;
        if (!ReadFile(h, data.data(), (DWORD)data.size(), &read, nullptr) || read != data.size())
            data.clear();
    }
    CloseHandle(h);
    return data;
}

bool write_file(const std::wstring& path, const std::string& data)
{
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    DWORD written = 0;
    bool ok = WriteFile(h, data.data(), (DWORD)data.size(), &written, nullptr) &&
              written == data.size();
    CloseHandle(h);
    return ok;
}

// --- key=value line parser ---------------------------------------------

std::string trim(const std::string& s)
{
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

std::map<std::string, std::string> parse_kv(const std::string& text)
{
    std::map<std::string, std::string> kv;
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t nl = text.find('\n', pos);
        std::string line = text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        pos = (nl == std::string::npos) ? text.size() + 1 : nl + 1;

        std::string t = trim(line);
        if (t.empty() || t[0] == '#' || t[0] == ';')
            continue;
        size_t eq = t.find('=');
        if (eq == std::string::npos)
            continue;
        std::string key = trim(t.substr(0, eq));
        std::string val = trim(t.substr(eq + 1));
        if (!key.empty())
            kv[key] = val;
    }
    return kv;
}

// Case-insensitive lookup -- friendlier for hand-editing than std::map's
// default ordering, and the map is tiny (a handful of keys) so a linear
// scan is fine.
bool kv_find(const std::map<std::string, std::string>& kv, const char* key, std::string& outVal)
{
    for (auto& [k, v] : kv) {
        if (_stricmp(k.c_str(), key) == 0) { outVal = v; return true; }
    }
    return false;
}

// "2688x2688" -> 2688,2688; "off"/"0" -> 0,0 (feature disabled). Anything
// else is rejected so a typo resets the file rather than silently spoofing a
// nonsense monitor size at the game.
bool parse_size(const std::string& s, int& outW, int& outH)
{
    if (s.empty()) return false;
    if (_stricmp(s.c_str(), "off") == 0 || s == "0") { outW = 0; outH = 0; return true; }
    int w = 0, h = 0;
    char tail = 0;
    if (sscanf_s(s.c_str(), "%dx%d%c", &w, &h, &tail, 1u) != 2) return false;
    if (w < 640 || h < 480 || w > 16384 || h > 16384) return false;
    outW = w; outH = h;
    return true;
}

std::string size_str(int w, int h)
{
    if (w <= 0 || h <= 0) return "off";
    char buf[32];
    snprintf(buf, sizeof(buf), "%dx%d", w, h);
    return buf;
}

// Each bad value is reported and skipped, leaving that one
// setting at its default and every other setting intact.
// See vrcfg::resolution_unset(). Module state rather than a Settings field
// because it has to outlive the load that read it.
std::atomic<bool> g_resolutionUnset{true};

void note_invalid(const char* key, const std::string& val)
{
    VRLOG("config: ignoring invalid value  %s=%s  -- keeping the default for it",
          key, val.c_str());
}

// Whole-string float parse (rejects "1.5garbage", trailing junk, empty).
bool parse_float(const std::string& s, float& out)
{
    if (s.empty()) return false;
    char* end = nullptr;
    float v = strtof(s.c_str(), &end);
    if (end != s.c_str() + s.size()) return false;
    out = v;
    return true;
}

// --- culled shader hashes ------------------------------------------------
// Comma-separated 16-digit hex, e.g. "3F2A1C0DE4B57896,00AB...". Each is the
// first 8 bytes of a pixel shader's DXBC container checksum -- see
// shader_cull.h for why that particular value is the identity that survives a
// restart. Whitespace around entries is tolerated because these get pasted in
// by hand from the log as often as they get written by the settings UI.
bool parse_hash_list(const std::string& s, uint64_t* out, int maxOut, int& outCount)
{
    outCount = 0;
    size_t i = 0;
    while (i <= s.size()) {
        size_t end = s.find(',', i);
        if (end == std::string::npos) end = s.size();
        std::string tok = s.substr(i, end - i);
        i = end + 1;
        size_t b = tok.find_first_not_of(" \t");
        size_t e = tok.find_last_not_of(" \t");
        if (b == std::string::npos) continue;          // blank entry, skip
        tok = tok.substr(b, e - b + 1);
        if (tok.size() > 2 && tok[0] == '0' && (tok[1] == 'x' || tok[1] == 'X'))
            tok = tok.substr(2);
        if (tok.empty() || tok.size() > 16) return false;
        char* stop = nullptr;
        const uint64_t v = strtoull(tok.c_str(), &stop, 16);
        if (!stop || *stop != '\0' || v == 0) return false;
        if (outCount < maxOut) out[outCount++] = v;
    }
    return true;
}

// Only the hashes past what the build ships -- what this install's own search
// found. See refresh_role_hashes() for why the built-in ones are not written.
std::string role_extra_hash_str(hooks::CullRole role)
{
    std::string out;
    const int n     = hooks::cull_role_hash_count(role);
    const int baked = hooks::cull_role_builtin_count(role);
    for (int i = baked; i < n; ++i) {
        char buf[24];
        snprintf(buf, sizeof(buf), "%016llX",
                 (unsigned long long)hooks::cull_role_hash_at(role, i));
        if (!out.empty()) out += ',';
        out += buf;
    }
    return out;
}

std::string hash_list_str()
{
    std::string out;
    const int n = hooks::culled_hash_count();
    for (int i = 0; i < n; ++i) {
        char buf[24];
        snprintf(buf, sizeof(buf), "%016llX", (unsigned long long)hooks::culled_hash_at(i));
        if (!out.empty()) out += ',';
        out += buf;
    }
    return out;
}

// --- VK <-> friendly name -----------------------------------------------

struct VkName { int vk; const char* name; };
constexpr VkName kVkNames[] = {
    { VK_INSERT, "Insert" }, { VK_HOME, "Home" }, { VK_END, "End" },
    { VK_DELETE, "Delete" }, { VK_PRIOR, "PageUp" }, { VK_NEXT, "PageDown" },
    { VK_SCROLL, "ScrollLock" }, { VK_OEM_4, "[" }, { VK_OEM_6, "]" },
    { VK_SPACE, "Space" }, { VK_TAB, "Tab" },
    { VK_F1, "F1" }, { VK_F2, "F2" }, { VK_F3, "F3" }, { VK_F4, "F4" },
    { VK_F5, "F5" }, { VK_F6, "F6" }, { VK_F7, "F7" }, { VK_F8, "F8" },
    { VK_F9, "F9" }, { VK_F10, "F10" }, { VK_F11, "F11" }, { VK_F12, "F12" },
};

// --- gamepad digital-button <-> friendly name ---------------------------

struct GpButton { WORD mask; const char* name; };
constexpr GpButton kGpButtons[] = {
    { XINPUT_GAMEPAD_DPAD_UP,        "DpadUp" },
    { XINPUT_GAMEPAD_DPAD_DOWN,      "DpadDown" },
    { XINPUT_GAMEPAD_DPAD_LEFT,      "DpadLeft" },
    { XINPUT_GAMEPAD_DPAD_RIGHT,     "DpadRight" },
    { XINPUT_GAMEPAD_START,          "Start" },
    { XINPUT_GAMEPAD_BACK,           "Back" },
    { XINPUT_GAMEPAD_LEFT_THUMB,     "L3" },
    { XINPUT_GAMEPAD_RIGHT_THUMB,    "R3" },
    { XINPUT_GAMEPAD_LEFT_SHOULDER,  "LB" },
    { XINPUT_GAMEPAD_RIGHT_SHOULDER, "RB" },
    { XINPUT_GAMEPAD_A, "A" }, { XINPUT_GAMEPAD_B, "B" },
    { XINPUT_GAMEPAD_X, "X" }, { XINPUT_GAMEPAD_Y, "Y" },
};

// --- defaults + the live struct load()/save() work with ----------------

// DIBR shift off by default: it is the only thing that pays for the scene-depth
// capture, and its failure mode is disocclusion artefacts rather than a clean
// fallback. The stale-eye warp alone is the safe starting point.
constexpr bool     kDefaultDibrShift   = false;
// Orbit horizon lock off, cockpit truck-level lock on (further down). The
// pair used to be the other way round, which had it stabilising the camera you
// are not usually in and leaving the one you are alone.
constexpr bool     kDefaultHorizonLock = false;
constexpr int      kDefaultMenuVk      = VK_INSERT;
constexpr unsigned kDefaultMenuCombo   = XINPUT_GAMEPAD_LEFT_THUMB | XINPUT_GAMEPAD_RIGHT_THUMB;
constexpr float kDefaultModUiScale      = 1.0f;
// THE UI PLANE, retuned 2026-08-27 from what the numbers had to be while the
// HUD was still painted into the eye images. 1.9 m at 1.6 m away reproduced
// the old fraction-of-the-view sizing, which was the right thing to preserve
// then and is no longer what anyone wants: it is a HUD pressed against your
// face. 8 m at 7 m subtends about the same angle, but at a distance the eyes
// can converge on comfortably instead of crossing to read it.
//
// Forward rather than head-locked for the same reason. Head-locked reproduced
// where the HUD used to sit; a plane 7 m out that follows your head is a wall
// you cannot look away from, while a pinned one is a thing in the world you
// glance at.
constexpr float kDefaultUiPlaneSize     = 8.00f;
constexpr int   kDefaultUiPlaneMode     = xr::kUiPlaneForward;
constexpr float kDefaultUiPlaneDistance = 7.00f;
constexpr float kDefaultRenderFovScale  = 1.0f;
// (WorldMarkerFix -- Off, ShaderDraw or CameraPointer -- was removed
// 2026-11-02: the camera pointer is simply how the world markers are placed
// now, hooks/marker_camera.h. A config that still has the key reads as before,
// the line is ignored, and the next save drops it.)
// (MapWindowShrink -- the map's render and window shrunk together -- was removed
// 2026-11-03: the map renders at the render size like everything else, and
// MapUIScale below sizes its UI. An old line is ignored and the next save drops
// it.)
// The map's UI, as a share of the rendered view. Small enough to sit inside the
// sweet spot of the lenses rather than needing eye movement to read its corners
// -- the UI is a flat screen being looked AT, not a view being looked THROUGH.
// 40% is what the removed window shrink defaulted to, so the UI keeps its size.
constexpr float kDefaultMapUiScale = 0.4f;
constexpr bool     kDefaultHideHud = false;
// Matches xr_mirror.cpp's g_vertOffset initializer (the pre-existing
// hand-tuned, headset-confirmed constant).
// 0 since 2026-08-20: the vertical FOV asymmetry this used to absorb is now
// read from the runtime per headset (xr::fov_center_pitch()). This is the
// user's own preference on top of that.
constexpr float kDefaultVerticalRecenter = 0.0f;
// The stale-eye warp itself, on. Off resubmits the eye that was not rendered
// exactly as it was, one frame stale, which is the thing this mod exists to
// avoid -- so off is a measurement ("is the warp what is wrong, or is what it
// is warping wrong?"), not a way anyone should be playing. It persists anyway:
constexpr int   kDefaultRenderMethod = 0;  // xr::kRenderAER
constexpr int   kDefaultUpscaler     = 0;  // dlss::kMethodOff
// Native, so picking a method first does not change the game's render size.
constexpr int   kDefaultUpQuality    = 1;  // dlss::kDlaa
constexpr int   kDefaultDlssPreset   = 0;  // dlss::kPresetDefault
// Takes the softness off the image, short of making it crisp: at 30% the
// detail is lifted by about the CAS filter's own lowest setting.
constexpr float kDefaultSharpness    = 0.30f;
constexpr bool  kDefaultWarpEnabled = true;
// Stale-eye warp source: the top of the ladder, the game's own motion vectors.
// A frame without any (TAA off) runs the 6-DoF warp, so this is safe on every
// anti-aliasing setting.
constexpr int   kDefaultWarpType = 3;   // xr::kWarpMotion
// The cab band for that reprojection, in view metres. Sized from a cockpit:
// dashboard ~0.8, windscreen ~1.2, and the nearest world geometry a bumper
// reaches is a few metres out.
// Synthetic per-eye display cant (degrees) -- a TEST knob for the canting path
// on parallel-panel hardware, not a preference. 0 = off, which is what any
// real headset should be left at (a genuine cant is read from OpenXR itself).
constexpr float kDefaultDebugEyeCantDeg = 0.0f;
// Cockpit truck-relative look locks. PITCH is locked by default: in a headset
// the stick moving the view up and down fights the head doing the same job,
// and pitch is the axis where that reads as the world tilting. YAW is left to
// the stick, because looking behind you is a thing you actually need and neck
// travel does not reach it.
constexpr bool kDefaultTruckLevelLock = true;
constexpr bool kDefaultTruckYawLock   = false;
// The head where the game puts it, at the eye separation the headset reports.
constexpr float kDefaultFirstPersonOffsetCm = 0.0f;
constexpr float kDefaultWorldScalePct       = 100.0f;
// Tim's setting after trying it, 2026-11-02: enough to take the edge off the
// 60 Hz physics and the jolts without the cab visibly swimming around the head.
constexpr float kDefaultHeadSmoothingMs     = 50.0f;
// Mode 4 only. Off = the original behaviour, so an existing config that predates
// this key reads exactly as it did.
// Off by default: the game keeps its own resolution, exactly as it would
// without the mod, until someone sets a size.
constexpr int  kDefaultForceResW = 0;
constexpr int  kDefaultForceResH = 0;

// The render's vertical FOV from the headset rather than from the canvas
// aspect. OFF, because it changes the shape of every rendered frame and the
// setup it was written for -- a very wide per-eye FOV on a square canvas -- is
// not the common one. See xr_mirror.h.
constexpr bool kDefaultMatchHeadsetVfov = false;
// The subImage crop that aligns the submitted FOV with the lens. OFF since
// 2026-09-20: it is the more correct placement, but it costs each eye the part
// of the frame that eye cannot see, and on a Quest 3's 14 degrees of asymmetry
// that is 19.5% of the width per eye. See the measurement at g_alignAsym in
// xr_mirror.cpp.
constexpr bool kDefaultAlignFovAsymmetry = false;
// Per-eye off-centre projection. OFF: it is the more correct render, and under
// AER it costs DIBR shift its outer coverage, so it is a trade rather than an
// improvement. See xr_mirror.h.
constexpr bool kDefaultOffcenterProjection = false;
// Map and garage rendered in 3D (the stereo world) rather than on a flat panel.
// Default because it is what the mod has always done; 2D is the opt-in.
constexpr int kDefaultMapRender    = xr::kScreenRender3D;
constexpr int kDefaultGarageRender = xr::kScreenRender3D;

constexpr bool kDefaultCullShaders = false;
// The cab glass, skipped by default. It refracts the scene behind it but writes
// no depth, so it is wrong under any reprojection and awkward in stereo even
// without one -- a refracting surface a few centimetres from the eyes.
constexpr bool kDefaultDisableWindows = true;
constexpr bool kDefaultDepthAtTaaResolve = true;

struct Settings {
    bool     dibrShift          = kDefaultDibrShift;
    bool     horizonLock        = kDefaultHorizonLock;
    int      menuVk             = kDefaultMenuVk;
    unsigned menuCombo          = kDefaultMenuCombo;
    float    modUiScale         = kDefaultModUiScale;
    float    uiPlaneSize        = kDefaultUiPlaneSize;
    int      uiPlaneMode        = kDefaultUiPlaneMode;
    float    uiPlaneDistance    = kDefaultUiPlaneDistance;
    float    renderFovScale     = kDefaultRenderFovScale;
    float    mapUiScale         = kDefaultMapUiScale;
    bool     hideHud            = kDefaultHideHud;
    float    verticalRecenter   = kDefaultVerticalRecenter;
    // The play space's horizon is the real one (xr::align_horizon()). On is how
    // it has always been; off is for playing lying down, and playspaceTilt is
    // then how the play space leans (x,y,z,w -- xr::playspace_tilt()).
    bool     alignHorizon       = true;
    float    playspaceTilt[4]   = {0.0f, 0.0f, 0.0f, 1.0f};
    int      mapRender          = kDefaultMapRender;
    int      garageRender       = kDefaultGarageRender;
    bool     offcenterProjection = kDefaultOffcenterProjection;
    bool     alignFovAsymmetry  = kDefaultAlignFovAsymmetry;
    bool     matchHeadsetVfov   = kDefaultMatchHeadsetVfov;
    int      renderMethod       = kDefaultRenderMethod;
    int      upscaler           = kDefaultUpscaler;
    int      upQuality          = kDefaultUpQuality;
    int      dlssPreset         = kDefaultDlssPreset;
    float    sharpness          = kDefaultSharpness;
    bool     warpEnabled        = kDefaultWarpEnabled;
    int      warpType           = kDefaultWarpType;
    float    debugEyeCantDeg    = kDefaultDebugEyeCantDeg;
    bool     truckLevelLock     = kDefaultTruckLevelLock;
    bool     truckYawLock       = kDefaultTruckYawLock;
    float    firstPersonOffsetCm[3] = {kDefaultFirstPersonOffsetCm, kDefaultFirstPersonOffsetCm,
                                       kDefaultFirstPersonOffsetCm};   // right, up, forward
    float    worldScalePct      = kDefaultWorldScalePct;
    float    headSmoothingMs    = kDefaultHeadSmoothingMs;
    int      forceResW          = kDefaultForceResW;
    int      forceResH          = kDefaultForceResH;
    // No resolution has ever been chosen -- see vrcfg::resolution_unset().
    bool     resolutionUnset    = true;
    bool     fitWindowToMonitor = true;
    bool     confineMouse       = true;
    bool     cullShaders        = kDefaultCullShaders;
    std::string cullShaderHashes;   // comma-separated 16-digit hex, "" = none
    bool     disableWindows       = kDefaultDisableWindows;
    bool     screenGateDirect     = false;
    float    cameraFovFactor       = 1.0f;
    float    smallObjectDistance   = 5.0f;
    bool     depthAtTaaResolve     = kDefaultDepthAtTaaResolve;
    // Empty = keep the built-in hash. Only written out once the module has
    // one, which it always does, so these round-trip as documentation of what
    // the build currently targets.
    // Only roles that hooks::cull_role_extensible() allows have a config slot.
    // The rest are baked into the build with no key at all -- see shader_cull.h.
    std::string rigidShaderHash;
    // Developer switch, see hooks::maybe_dump_game_image(). Not a preference:
    // it exists for the session after a game update, and is off otherwise.
    bool     dumpGameCode       = false;
    // The VR controllers as Xbox pad 0 -- see xr/xr_input.h. On by default:
    // without it a player holding motion controllers has no way to drive.
    bool     vrControllersAsGamepad = true;
};

// Where each role's hash list lives in Settings.
//
// ONE mapping, used by load()'s parse table AND by the write-back before every
// save. They used to be separate -- the load side table-driven, the two
// write-back sides hand-written -- and kCullRigid was duly added to the first
// and missed by both of the others, so RigidShaderHash was written empty on
// every launch while the compiled defaults quietly kept working in memory.
//
// The static_assert is the actual guard: adding a role breaks the build here
// rather than silently dropping that role's hashes from the file.
static_assert(hooks::kCullRoleCount == 6,
              "a CullRole was added -- give it a row in role_dst()");
std::string* role_dst(Settings& s, int r)
{
    switch ((hooks::CullRole)r) {
        case hooks::kCullRigid:        return &s.rigidShaderHash;
        // Baked in, no key: kCullWindows, kCullWindowSmudge, kCullUi,
        // kCullMirror, kCullWinchMarker.
        default:                       return nullptr;
    }
}

// Every persisted role's hashes, read back out of the module. Must run before
// the file is written: add_cull_role_hash() runs at runtime, so `s` as the
// caller filled it is not authoritative.
//
// ONLY THE PART THIS INSTALL FOUND. Writing the built-in hashes out too would
// freeze a copy of them into the user's file, and the next build's updated list
// would then be silently overridden by that stale copy -- exactly what baking
// them in is meant to prevent. So the string starts at the built-in count, and
// a fresh install writes an empty value.
void refresh_role_hashes(Settings& s)
{
    for (int r = 0; r < hooks::kCullRoleCount; ++r)
        if (std::string* d = role_dst(s, r))
            *d = role_extra_hash_str((hooks::CullRole)r);
}

std::string format_file(const Settings& s)
{
    const char* wtKey = xr::warp_type_key(s.warpType);
    if (!wtKey) wtKey = "Headset";   // defensive; warpType should always be in range here

    // Sized with headroom, and the result is length-checked below: a silent
    // snprintf truncation here is invisible at write time but shows up much
    // later as "that setting doesn't persist" (the truncated keys read back as
    // missing on the next launch and get quietly reset to defaults). That has
    // already happened once -- three keys were added to the argument list
    // while the format string kept its old, shorter conversion list.
    // Sized with headroom on purpose: this is a single snprintf of the whole
    // file, so overflowing it does not fail loudly -- it truncates, and every
    // setting past the cut stops persisting. That happened at 8263 bytes when
    // the rigid-band keys were added. Grow this before adding blocks, not after
    // noticing settings no longer save.
    char buf[24576];
    const int written = snprintf(buf, sizeof(buf),
        "# Snowrunner_VR_config.txt -- auto-generated. Comments (#) and blank\n"
        "# lines are ignored. A key with an invalid value is reported in\n"
        "# snowrunner_vr.log and falls back to that key's default; a key that is\n"
        "# simply missing (e.g. this file predates a newer setting) is filled in\n"
        "# with its default and the file rewritten. Nothing resets the whole\n"
        "# file except deleting it.\n"
        "\n"
        "# RenderMethod: AlternateEye, SynchedSequential.\n"
        "#   AlternateEye       every frame is a new moment, for one eye; the other\n"
        "#                      eye is supplied by the stale-eye warp and DIBR shift\n"
        "#                      below.\n"
        "#   SynchedSequential  the game's time is frozen on every second frame, so\n"
        "#                      the two eyes are rendered from the SAME moment and\n"
        "#                      shown together; the world moves on once per pair,\n"
        "#                      and the headset's own reprojection fills in between.\n"
        "#                      The warp and DIBR shift settings are kept but unused.\n"
        "RenderMethod=%s\n"
        "# Upscaler: off, dlss, fsr3, fsr4 (the Upscaling tab). What stands in\n"
        "# for the game's own TAA; off leaves the game's TAA as it is. All of\n"
        "# them need the game's TAA switched ON, and none ships with the mod:\n"
        "#   dlss  NVIDIA DLSS. An RTX card and nvngx_dlss.dll next to\n"
        "#         SnowRunner.exe, from NVIDIA's DLSS SDK on GitHub.\n"
        "#   fsr3  AMD FSR 3, any DirectX 12 GPU. amd_fidelityfx_loader_dx12.dll\n"
        "#         and amd_fidelityfx_upscaler_dx12.dll next to SnowRunner.exe,\n"
        "#         from AMD's FSR SDK on GitHub.\n"
        "#   fsr4  AMD FSR 4, the same two DLLs; on a GPU FSR 4 does not run on,\n"
        "#         FSR 3 runs instead.\n"
        "# In VR each eye keeps its own history.\n"
        "Upscaler=%s\n"
        "# UpscalingQuality: native, quality, balanced, performance,\n"
        "# ultraperformance. native is DLAA or FSR's Native AA, at the game's own\n"
        "# resolution, and switches live. The others UPSCALE, in VR only: the game\n"
        "# renders at 67/58/50/33%% of ForceGameResolution on each side and the\n"
        "# upscaler brings each eye up to it. Picked in the Upscaling tab they\n"
        "# apply straight away; edited here, at the next start. DIBR shift is off\n"
        "# while they run.\n"
        "UpscalingQuality=%s\n"
        "# DLSSPreset: default, J, K, L, M -- the DLSS model. default lets DLSS\n"
        "# choose (K for DLAA).\n"
        "DLSSPreset=%s\n"
        "# Sharpness: 0.00 - 1.00, 0 = off. AMD's contrast adaptive sharpening\n"
        "# (CAS), for every upscaler: on its image after the upscale -- natively,\n"
        "# and with Upscaler off after the game's own TAA, on the finished frame.\n"
        "# It lifts detail where the image is soft and holds back at edges that\n"
        "# already have contrast.\n"
        "Sharpness=%.2f\n"
        "# DIBRShift: true, false. Reproject the rendered eye into the other one\n"
        "# using scene depth, instead of leaving that eye to the stale-eye warp\n"
        "# alone. The two compose: the shift lands where it has depth and a\n"
        "# source, the warp fills every pixel it could not reach.\n"
        "DIBRShift=%s\n"
        "# HorizonLock: true, false (orbit camera only)\n"
        "HorizonLock=%s\n"
        "# HideHud: true, false\n"
        "HideHud=%s\n"
        "# MenuKey: keyboard key that opens/closes the mod settings menu\n"
        "MenuKey=%s\n"
        "# MenuGamepadCombo: gamepad buttons (held together) that open/close the menu\n"
        "MenuGamepadCombo=%s\n"
        "# ModUIScale: size of this settings panel -- text, controls and the panel\n"
        "# itself, in the headset too (0.5 - 3.0, 1.0 = 100%%)\n"
        "ModUIScale=%.2f\n"
        "# UIPlaneSize: width of the in-game UI plane, in metres (0.2 - 10). The\n"
        "# UI is a composition layer, not part of the render, so this is a real\n"
        "# size at a real distance -- pushing the plane back with UIPlaneDistance\n"
        "# makes it look smaller, and this is what compensates.\n"
        "UIPlaneSize=%.2f\n"
        "# UIPlaneMode: headlocked, forward. Where that layer sits -- following\n"
        "# the head, or pinned in the world where you were looking at the last\n"
        "# recenter (the Recenter view button, or HOME).\n"
        "# The 3D map screen ignores this: it is always head-locked, sized by\n"
        "# MapUIScale below.\n"
        "UIPlaneMode=%s\n"
        "# UIPlaneDistance: metres from the eye (0.3 - 20). Where the UI converges.\n"
        "# The MAP screen follows this too, but in DEPTH only: its plane always\n"
        "# subtends MapUIScale of the rendered view and is hung on the eye its\n"
        "# capture came from.\n"
        "UIPlaneDistance=%.2f\n"
        "# RenderFovScale: base render size (0.30 - 1.00). Lowers the rendered\n"
        "# FOV and the compositor window together, so less scene is drawn into\n"
        "# fewer pixels with no stretch. Everything else derives from this, the\n"
        "# map included.\n"
        "RenderFovScale=%.2f\n"
        "# MapUIScale: the 3D map's UI -- icons, panels, cursor -- as a share of\n"
        "# the rendered view (0.20 - 1.00, 1.00 = all of it), about the same\n"
        "# centre. The icons stay on the map features they mark; features\n"
        "# outside the smaller UI lose their icons. No effect on a 2D map.\n"
        "MapUIScale=%.2f\n"
        "# VerticalRecenter: vertical image recenter, radians (-0.5 - 0.5). Tilts\n"
        "# the game camera and the image together, on top of the headset's own\n"
        "# offset: it moves where the picture sits, never where the world is.\n"
        "VerticalRecenter=%.4f\n"
        "# AlignHorizon: true, false. true = the game's horizon is the real one.\n"
        "# false = for playing lying down: the \"Align playspace\" button beside\n"
        "# it in the menu makes the way you are looking the game's forward AND\n"
        "# its level, and the horizon stays there. HOME and Recenter view then\n"
        "# turn the view about that tilted play space's own up axis, and the\n"
        "# orbit camera's HorizonLock locks to its horizon.\n"
        "AlignHorizon=%s\n"
        "# PlayspaceTilt: written by the Align playspace button -- how the play\n"
        "# space leans, as a rotation (x,y,z,w), so the next session starts the\n"
        "# same way, facing the headset's own forward. 0,0,0,1 is level. Not\n"
        "# meant to be edited by hand, and ignored while AlignHorizon is true.\n"
        "PlayspaceTilt=%.6f,%.6f,%.6f,%.6f\n"
        "# RenderMap / RenderGarage: 3D, 2D. 3D is the stereo world. 2D shows\n"
        "# that screen as a flat panel instead -- the frame on a plane, both\n"
        "# eyes the same image, placed and sized by the UI plane settings\n"
        "# (UIPlaneMode, UIPlaneSize, UIPlaneDistance), from the game's own\n"
        "# camera at the game's own FOV, as on a monitor. MapUIScale does not\n"
        "# apply in 2D: the UI covers the panel.\n"
        "# RENDERGARAGE IS WIDER THAN ITS NAME. The garage cannot be told\n"
        "# apart from the menus -- it shares its interface with them and its\n"
        "# world with gameplay, and SnowRunner does not tick the drive camera\n"
        "# there either -- so this covers the garage, the main menu, pause\n"
        "# menus, loading screens and the level fly-in.\n"
        "RenderMap=%s\n"
        "RenderGarage=%s\n"
        "# OffcenterProjection: true, false. Render each eye at the exact\n"
        "# asymmetric frustum the runtime reports for it, instead of a\n"
        "# symmetric one wide enough to contain it. Strictly more correct and\n"
        "# it stops rendering the surplus -- on a wide headset that is a third\n"
        "# of every frame drawn and thrown away.\n"
        "# THE TRADE: the two eyes then cover different angles, overlapping\n"
        "# over only part of their width, and DIBR shift synthesizes one eye\n"
        "# from the other -- so outside that overlap it has no source and the\n"
        "# outer edge falls to the stale-eye warp. Best with DIBR shift off.\n"
        "OffcenterProjection=%s\n"
        "# AlignFovAsymmetry: true, false. Your headset's per-eye frustum is\n"
        "# asymmetric (more FOV toward the temple than the nose); the render is\n"
        "# symmetric. TRUE declares a sub-rectangle of the render holding\n"
        "# exactly the angles that eye covers, so the image sits on the lens.\n"
        "# DEFAULT FALSE, because that crop throws away the part of each frame\n"
        "# the eye cannot see: on a Quest 3 (14 deg of asymmetry) it is 19.5%%\n"
        "# of the width per eye, and binocular overlap drops to 61%% -- the two\n"
        "# eyes then agree only in the middle. Worth TRUE on a headset whose\n"
        "# per-eye FOV is nearly symmetric, where the crop is a few pixels.\n"
        "AlignFovAsymmetry=%s\n"
        "# MatchHeadsetVerticalFov: true, false. Take the rendered VERTICAL\n"
        "# FOV from the headset instead of from the render canvas aspect. On a\n"
        "# square canvas the canvas says vh == hh, so a headset whose panel is\n"
        "# not as tall as it is wide has the surplus rendered and thrown away,\n"
        "# and one that is TALLER gets empty bands top and bottom. Both grow\n"
        "# with the FOV, so this matters most on wide headsets. Off leaves the\n"
        "# behaviour exactly as it was.\n"
        "MatchHeadsetVerticalFov=%s\n"
        "# WarpEnabled: true, false. Bring the eye that was NOT rendered this\n"
        "# frame to the current instant, rather than resubmitting it a frame\n"
        "# stale. Off is a diagnostic: if a judder survives with this false,\n"
        "# the warp is not what is causing it.\n"
        "WarpEnabled=%s\n"
        "# WarpType: Headset, GameRotation, Game6Dof, MotionVectors. What the\n"
        "# stale-eye warp is\n"
        "# built from -- a ladder, each level containing the one before it.\n"
        "#   Headset       the headset pose at capture vs now. Blind to the game\n"
        "#                 camera, so stick look and vehicle turns pass through\n"
        "#                 uncorrected.\n"
        "#   GameRotation  the game's own view matrix instead. The rendered view\n"
        "#                 is (game camera x head) and it carries both, so it\n"
        "#                 covers the game camera too. Cockpit only -- an orbit\n"
        "#                 camera swings around the truck rather than turning in\n"
        "#                 place, which a rotation warp cannot represent, so\n"
        "#                 orbit falls back to the pose.\n"
        "#   Game6Dof      that, plus a reprojection by the camera's TRANSLATION\n"
        "#                 using the retained frame's own depth. Rotation is a\n"
        "#                 homography and needs none; a translation moves near\n"
        "#                 pixels further than far ones, which is why it does.\n"
        "#   MotionVectors that, with every pixel moved by the motion the GAME\n"
        "#                 measured for it (its TAA velocity buffer) instead of\n"
        "#                 treating the truck as rigid with the camera. Needs the\n"
        "#                 game's TAA on -- best with DLSS, as the game's own TAA\n"
        "#                 blurs in VR. Frames without vectors run Game6Dof.\n"
        "WarpType=%s\n"
        "# DebugEyeCantDeg: synthetic per-eye display cant for TESTING (-15 - 15).\n"
        "# Leave at 0. Real canting is read from the OpenXR runtime automatically;\n"
        "# this only exists to exercise that path on a headset that has none, where\n"
        "# a correct implementation must look identical at every value.\n"
        "DebugEyeCantDeg=%.2f\n"
        "# TruckLevelLock: cockpit only -- stick look-PITCH stops moving the view;\n"
        "# head pitch becomes the only source. The truck's own tilt on hills is kept.\n"
        "TruckLevelLock=%s\n"
        "# TruckYawLock: cockpit only -- same, for the stick's look-YAW.\n"
        "TruckYawLock=%s\n"
        "# FirstPersonOffsetHorizontal / Vertical / Forward: where your head sits\n"
        "# in the cab, in cm (-50 - 50), along the truck's own axes -- toward its\n"
        "# right, its roof and its bonnet, however it lies. Cockpit only.\n"
        "FirstPersonOffsetHorizontal=%.1f\n"
        "FirstPersonOffsetVertical=%.1f\n"
        "FirstPersonOffsetForward=%.1f\n"
        "# WorldScale: how big the world looks, in percent (50 - 200). Every 3D\n"
        "# view is rendered with your headset's IPD and head movement divided by\n"
        "# it: 200 halves both, so everything looks twice the size.\n"
        "WorldScale=%.0f\n"
        "# HeadSmoothing: cockpit only, in milliseconds (0 - 250, 0 = off). The\n"
        "# camera follows the truck's jolts sideways and toward its roof, and its\n"
        "# roll and pitch, this much more softly, in the world -- never along the\n"
        "# truck's length or its heading, so speeding up, braking and steering do\n"
        "# not drag the view, and never your own head movement.\n"
        "HeadSmoothing=%.0f\n"
        "# VRControllersAsGamepad: true, false. The VR controllers as Xbox pad 0:\n"
        "# triggers = LT/RT, grips = LB/RB, A/B/X/Y, sticks and stick clicks,\n"
        "# left menu button = Start on a tap, Back (Select) when held 0.5 s.\n"
        "# Holding the left stick down (L3) turns the right stick into the\n"
        "# D-pad and the menu button into Back. Merged with a real gamepad if\n"
        "# one is connected.\n"
        "VRControllersAsGamepad=%s\n"
        "\n"
        "# ForceGameResolution: WxH the game window is CREATED at, overriding\n"
        "# whatever resolution the game itself picked (it clamps its own to the\n"
        "# desktop work area). The engine sizes its swapchain from the window,\n"
        "# so this sets the render resolution directly, with no video.dat edit.\n"
        "# Normally driven by the settings menu's \"Render resolution\" slider,\n"
        "# which applies when you let go of it, in windowed mode. Edited here,\n"
        "# it takes effect at the next start.\n"
        "# 'off' = leave the game's own resolution alone.\n"
        "# 'auto' = not chosen yet. The mod fills this in from the headset's\n"
        "# own native width the first time a runtime is reachable, and OK on the\n"
        "# notice it shows applies it to the running game (windowed mode; if the\n"
        "# game cannot be resized, it asks you to restart instead).\n"
        "ForceGameResolution=%s\n"
        "\n"
        "# FitWindowToMonitor: true, false. The game window is created at\n"
        "# ForceGameResolution, usually taller than the monitor, so it ran off the\n"
        "# screen and the mouse could not reach all of it. true = the window is\n"
        "# shrunk to fit the main monitor and kept on it (same shape; no virtual\n"
        "# display needed) while the game still renders at\n"
        "# the full size, and mouse positions are scaled to match. false = the\n"
        "# window is the full size, as before. Takes effect at the next start.\n"
        "FitWindowToMonitor=%s\n"
        "\n"
        "# ConfineMouseToWindow: true, false. true = while the game window is the\n"
        "# active one, the mouse cannot leave it (SnowRunner does not do this\n"
        "# itself). Alt-Tab, clicking another window or minimising releases it.\n"
        "ConfineMouseToWindow=%s\n"
        "\n"
        "# ScreenGate: legacy, direct -- how the mod decides which screen you are\n"
        "# on (map / garage / gameplay), which drives the render FOV, the HUD\n"
        "# shrink bypass and whether DIBR shift runs at all.\n"
        "# 'legacy' reads the main camera's POSE: pitched -45 deg near the world\n"
        "# origin means the map. Known failure: gameplay can reach that pose.\n"
        "# 'direct' reads the game's own state instead. The map comes from five\n"
        "# pixel shaders that draw on it and nowhere else, baked in; all five\n"
        "# must be drawing for it to be selected. Everything else is separated\n"
        "# by the drive-camera idle timer -- the garage does not tick that\n"
        "# camera, which is a direct reading rather than a guess, and needs\n"
        "# nothing discovered first.\n"
        "ScreenGate=%s\n"
        "\n"
        "# CameraFovFactor: the culling FOV. Writes the rendered FOV, times\n"
        "# this factor, into combine::CAMERA::m_fFOV (+0x108, radians) -- the\n"
        "# field the engine builds its cull frustum from. The game's own FOV\n"
        "# fields are never touched. Always declared; there is no off switch,\n"
        "# because off is the game's own value and that is far too narrow for a\n"
        "# headset. 0.5 - 2.5, 1.0 = declare exactly what is rendered; higher\n"
        "# keeps more geometry alive at the edges of vision and costs draw\n"
        "# calls.\n"
        "CameraFovFactor=%.2f\n"
        "# SmallObjectDistance: how far away small stones, debris and loose\n"
        "# branches are still drawn, as a multiple of the game's own rule at the\n"
        "# headset's FOV (1.0 - 8.0). The game drops them once they cover less\n"
        "# than a fixed share of the screen -- and works that out from the same\n"
        "# FOV as above, so the wide headset view loses them at a third of the\n"
        "# distance a monitor does, dead ahead first. 3.0 is about what a\n"
        "# monitor shows, the default of 5.0 goes further; higher costs draw\n"
        "# calls. Trees and plants are not affected.\n"
        "SmallObjectDistance=%.2f\n"
        "\n"
        "# DepthAtTaaResolve: true, false -- with the game's TAA on, read the scene\n"
        "# depth once a frame at the TAA resolve, where it is finished. 'false'\n"
        "# reads it at every depth pass, up to 30 a frame, which is what runs with\n"
        "# TAA off either way. The log's 'GPU time' line reports what each costs.\n"
        "DepthAtTaaResolve=%s\n"
        "\n"
        "# DisableWindows: true, false -- skip the cab glass entirely. The glass\n"
        "# refracts the scene but writes no depth, so DIBR shift reprojects the\n"
        "# refracted image by the depth of the terrain BEYOND the cab and it\n"
        "# lands in the wrong place. Useful whether or not DIBR shift is on.\n"
        "DisableWindows=%s\n"
        "# Which pixel shaders the two settings above skip is BAKED INTO THE\n"
        "# BUILD and has no key here, as are the UI and mirror shader sets. They\n"
        "# name a closed set of effects that was found once and is done, so a\n"
        "# per-install override could only go stale against a later build or be\n"
        "# broken by a mis-answered search. A game patch that recompiles one of\n"
        "# them needs a new build of the mod.\n"
        "\n"
        "# RigidShaderHash: everything rigid with the camera -- truck body, cab\n"
        "# interior, trailers. Never suppressed; used to mask those pixels out of\n"
        "# the 6-DoF stale-eye reprojection, which would otherwise move them by\n"
        "# the camera's own travel and shred the cockpit at near depth.\n"
        "# The only shader set still open, because it is a map of every vehicle in\n"
        "# the game rather than a handful of effects, and is not finished. This\n"
        "# holds ONLY what this install's own search found ON TOP of the built-in\n"
        "# list -- so it starts empty, and the built-in list keeps updating with\n"
        "# the mod instead of being frozen by a copy in here. Add to it from the\n"
        "# \"Shader Cull\" tab's search.\n"
        "RigidShaderHash=%s\n"
        "\n"
        "# CullShaders: true, false -- master switch for the EXPERIMENTAL list\n"
        "# below and the \"Shader Cull\" tab's search. The two named settings\n"
        "# above are independent of it. Off means the draw path behaves exactly\n"
        "# as it did before this feature existed.\n"
        "CullShaders=%s\n"
        "# CullShaderHashes: comma-separated pixel shaders to skip, each the\n"
        "# first 8 bytes of its DXBC checksum in hex -- stable across sessions\n"
        "# and across machines, unlike the pointers shown in the settings UI.\n"
        "# Filled in by the search when it finds something that has no name yet.\n"
        "# Empty = none.\n"
        "CullShaderHashes=%s\n"
        "\n"
        "# DumpGameCode: true, false. FOR UPDATING THE MOD AFTER A GAME PATCH.\n"
        "# Writes the running game's decrypted code beside the log as\n"
        "# snowrunner_image_<build>.bin (~50 MB, once per game build), which is\n"
        "# what new signatures are made from -- the exe on disk is encrypted and\n"
        "# cannot be read. Leave false otherwise.\n"
        "DumpGameCode=%s\n",
        xr::render_method_key(s.renderMethod),
        dlss::method_key(s.upscaler),
        dlss::quality_key(s.upQuality),
        dlss::preset_key(s.dlssPreset),
        s.sharpness,
        s.dibrShift ? "true" : "false",
        s.horizonLock ? "true" : "false", s.hideHud ? "true" : "false",
        vk_name(s.menuVk).c_str(), gamepad_combo_name(s.menuCombo).c_str(),
        s.modUiScale, s.uiPlaneSize,
        s.uiPlaneMode == xr::kUiPlaneForward ? "forward" : "headlocked",
        s.uiPlaneDistance,
        s.renderFovScale, s.mapUiScale,
        s.verticalRecenter,
        s.alignHorizon ? "true" : "false",
        s.playspaceTilt[0], s.playspaceTilt[1], s.playspaceTilt[2], s.playspaceTilt[3],
        xr::screen_render_mode_key(s.mapRender),
        xr::screen_render_mode_key(s.garageRender),
        s.offcenterProjection ? "true" : "false",
        s.alignFovAsymmetry ? "true" : "false",
        s.matchHeadsetVfov ? "true" : "false",
        s.warpEnabled ? "true" : "false",
        wtKey,
        s.debugEyeCantDeg,
        s.truckLevelLock ? "true" : "false", s.truckYawLock ? "true" : "false",
        s.firstPersonOffsetCm[0], s.firstPersonOffsetCm[1], s.firstPersonOffsetCm[2],
        s.worldScalePct,
        s.headSmoothingMs,
        s.vrControllersAsGamepad ? "true" : "false",
        s.resolutionUnset ? "auto" : size_str(s.forceResW, s.forceResH).c_str(),
        s.fitWindowToMonitor ? "true" : "false",
        s.confineMouse ? "true" : "false",
        s.screenGateDirect ? "direct" : "legacy",
        s.cameraFovFactor,
        s.smallObjectDistance,
        s.depthAtTaaResolve ? "true" : "false",
        s.disableWindows ? "true" : "false",
        s.rigidShaderHash.c_str(),
        s.cullShaders ? "true" : "false", s.cullShaderHashes.c_str(),
        s.dumpGameCode ? "true" : "false");
    if (written < 0 || written >= (int)sizeof(buf))
        VRLOG("config: FORMAT TRUNCATED (%d bytes needed) -- settings past the cut "
              "will not persist; grow buf[] in format_file()", written);
    return buf;
}

void write_defaults_or_current(const Settings& s)
{
    if (!write_file(config_path(), format_file(s)))
        VRLOG("config: failed to write Snowrunner_VR_config.txt");
}

} // namespace

std::string vk_name(int vk)
{
    if (vk >= 'A' && vk <= 'Z') return std::string(1, (char)vk);
    if (vk >= '0' && vk <= '9') return std::string(1, (char)vk);
    for (auto& e : kVkNames)
        if (e.vk == vk) return e.name;
    char buf[8];
    snprintf(buf, sizeof(buf), "0x%02X", vk);
    return buf;
}

bool vk_from_name(const std::string& name, int& outVk)
{
    if (name.size() == 1) {
        char c = (char)std::toupper((unsigned char)name[0]);
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) { outVk = c; return true; }
    }
    for (auto& e : kVkNames)
        if (_stricmp(e.name, name.c_str()) == 0) { outVk = e.vk; return true; }
    if (name.size() > 2 && name[0] == '0' && (name[1] == 'x' || name[1] == 'X')) {
        char* end = nullptr;
        long v = strtol(name.c_str() + 2, &end, 16);
        if (end && *end == '\0' && v > 0 && v < 256) { outVk = (int)v; return true; }
    }
    return false;
}

std::string gamepad_combo_name(unsigned int mask)
{
    std::string out;
    for (auto& e : kGpButtons) {
        if (mask & e.mask) {
            if (!out.empty()) out += '+';
            out += e.name;
        }
    }
    return out;
}

bool gamepad_combo_from_name(const std::string& name, unsigned int& outMask)
{
    unsigned int mask = 0;
    size_t pos = 0;
    while (pos <= name.size()) {
        size_t plus = name.find('+', pos);
        std::string tok = trim(name.substr(pos, plus == std::string::npos ? std::string::npos : plus - pos));
        pos = (plus == std::string::npos) ? name.size() + 1 : plus + 1;
        if (tok.empty())
            continue;
        bool found = false;
        for (auto& e : kGpButtons) {
            if (_stricmp(e.name, tok.c_str()) == 0) { mask |= e.mask; found = true; break; }
        }
        if (!found)
            return false;
    }
    if (mask == 0)
        return false;
    outMask = mask;
    return true;
}

void init()
{
    Settings s;
    const std::string text = read_file(config_path());
    const bool fileExisted = !text.empty();
    const std::map<std::string, std::string> kv = parse_kv(text);

    bool anyMissing = false;
    std::string v;

    // Indexed by CullRole, so adding a role means adding one row here
    // rather than extending a chain of ternaries.
    // nullptr = baked into the build, no config key. Indexed by CullRole.
    const char* kRoleKeys[hooks::kCullRoleCount] = {
        nullptr, nullptr, nullptr, nullptr, "RigidShaderHash", nullptr };
    std::string* kRoleDst[hooks::kCullRoleCount] = {};
    for (int r = 0; r < hooks::kCullRoleCount; ++r) kRoleDst[r] = role_dst(s, r);

    if (kv_find(kv, "RenderMethod", v)) {
        int m;
        if (xr::render_method_from_key(v.c_str(), m)) s.renderMethod = m;
        else note_invalid("RenderMethod", v);
    } else anyMissing = true;

    // Upscaler and UpscalingQuality replaced DLSS= on 2026-11-05: its one value
    // was both, off or DLSS at a mode. A file that still has it is read as that
    // and saved in the new keys.
    if (kv_find(kv, "Upscaler", v)) {
        int m;
        if (dlss::method_from_key(v.c_str(), m)) s.upscaler = m;
        else note_invalid("Upscaler", v);
    } else {
        anyMissing = true;
        int q;
        if (kv_find(kv, "DLSS", v) && dlss::quality_from_key(v.c_str(), q)) {
            s.upscaler  = dlss::kMethodDlss;
            s.upQuality = q;
        }
    }

    if (kv_find(kv, "UpscalingQuality", v)) {
        int q;
        if (dlss::quality_from_key(v.c_str(), q)) s.upQuality = q;
        else note_invalid("UpscalingQuality", v);
    } else anyMissing = true;

    if (kv_find(kv, "DLSSPreset", v)) {
        int p;
        if (dlss::preset_from_key(v.c_str(), p)) s.dlssPreset = p;
        else note_invalid("DLSSPreset", v);
    } else anyMissing = true;

    // Sharpness was DLSSSharpness until it served every upscaler.
    if (kv_find(kv, "Sharpness", v) || kv_find(kv, "DLSSSharpness", v)) {
        float f;
        if (parse_float(v, f) && f >= 0.0f && f <= 1.0f) s.sharpness = f;
        else note_invalid("Sharpness", v);
    }
    if (!kv_find(kv, "Sharpness", v)) anyMissing = true;

    if (kv_find(kv, "DIBRShift", v)) {
        if (_stricmp(v.c_str(), "true") == 0 || v == "1")       s.dibrShift = true;
        else if (_stricmp(v.c_str(), "false") == 0 || v == "0") s.dibrShift = false;
        else note_invalid("DIBRShift", v);
    } else anyMissing = true;

    if (kv_find(kv, "HorizonLock", v)) {
        if (_stricmp(v.c_str(), "true") == 0 || v == "1")      s.horizonLock = true;
        else if (_stricmp(v.c_str(), "false") == 0 || v == "0") s.horizonLock = false;
        else note_invalid("HorizonLock", v);
    } else anyMissing = true;

    if (kv_find(kv, "HideHud", v)) {
        if (_stricmp(v.c_str(), "true") == 0 || v == "1")      s.hideHud = true;
        else if (_stricmp(v.c_str(), "false") == 0 || v == "0") s.hideHud = false;
        else note_invalid("HideHud", v);
    } else anyMissing = true;

    if (kv_find(kv, "MenuKey", v)) {
        int vk;
        // VK_ESCAPE is reserved (cancels a rebind-in-progress), never a valid binding.
        if (vk_from_name(v, vk) && vk != VK_ESCAPE) s.menuVk = vk; else note_invalid("MenuKey", v);
    } else anyMissing = true;

    if (kv_find(kv, "MenuGamepadCombo", v)) {
        unsigned mask;
        if (gamepad_combo_from_name(v, mask)) s.menuCombo = mask; else note_invalid("MenuGamepadCombo", v);
    } else anyMissing = true;

    if (kv_find(kv, "ModUIScale", v)) {
        float f;
        if (parse_float(v, f) && f >= 0.5f && f <= 3.0f) s.modUiScale = f; else note_invalid("ModUIScale", v);
    } else anyMissing = true;

    if (kv_find(kv, "UIPlaneSize", v)) {
        float f;
        if (parse_float(v, f) && f >= 0.2f && f <= 10.0f) s.uiPlaneSize = f;
        else note_invalid("UIPlaneSize", v);
    } else anyMissing = true;

    if (kv_find(kv, "UIPlaneMode", v)) {
        if (_stricmp(v.c_str(), "headlocked") == 0)   s.uiPlaneMode = xr::kUiPlaneHeadLocked;
        else if (_stricmp(v.c_str(), "forward") == 0) s.uiPlaneMode = xr::kUiPlaneForward;
        else note_invalid("UIPlaneMode", v);
    } else anyMissing = true;

    if (kv_find(kv, "UIPlaneDistance", v)) {
        float f;
        if (parse_float(v, f) && f >= 0.3f && f <= 20.0f) s.uiPlaneDistance = f;
        else note_invalid("UIPlaneDistance", v);
    } else anyMissing = true;

    if (kv_find(kv, "RenderFovScale", v)) {
        float f;
        if (parse_float(v, f) && f >= 0.30f && f <= 1.00f) s.renderFovScale = f;
        else note_invalid("RenderFovScale", v);
    } else anyMissing = true;

    if (kv_find(kv, "MapUIScale", v)) {
        float f;
        if (parse_float(v, f) && f >= 0.2f && f <= 1.0f) s.mapUiScale = f; else note_invalid("MapUIScale", v);
    } else anyMissing = true;

    if (kv_find(kv, "VerticalRecenter", v)) {
        float f;
        if (parse_float(v, f) && f >= -0.5f && f <= 0.5f) s.verticalRecenter = f; else note_invalid("VerticalRecenter", v);
    } else anyMissing = true;

    if (kv_find(kv, "AlignHorizon", v)) {
        if (_stricmp(v.c_str(), "true") == 0 || v == "1")       s.alignHorizon = true;
        else if (_stricmp(v.c_str(), "false") == 0 || v == "0") s.alignHorizon = false;
        else note_invalid("AlignHorizon", v);
    } else anyMissing = true;

    if (kv_find(kv, "PlayspaceTilt", v)) {
        // Four numbers that make a rotation: anything else -- too few, not
        // numbers, or nowhere near unit length -- is not one.
        constexpr size_t kEnd = std::string::npos;
        float q[4] = {};
        int n = 0;
        size_t at = 0, comma = 0;
        bool ok = true;
        while (ok && n < 4) {
            comma = v.find(',', at);
            ok = parse_float(trim(v.substr(at, comma == kEnd ? kEnd : comma - at)), q[n]);
            ++n;
            if (comma == kEnd) break;   // that was the last number
            at = comma + 1;
        }
        const float len2 = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
        // comma == kEnd: the fourth number was the last thing on the line.
        if (ok && n == 4 && comma == kEnd && len2 > 0.8f && len2 < 1.25f)
            for (int i = 0; i < 4; ++i) s.playspaceTilt[i] = q[i];
        else note_invalid("PlayspaceTilt", v);
    } else anyMissing = true;

    if (kv_find(kv, "RenderMap", v)) {
        int m;
        if (xr::screen_render_mode_from_key(v.c_str(), m)) s.mapRender = m;
        else note_invalid("RenderMap", v);
    } else anyMissing = true;

    if (kv_find(kv, "RenderGarage", v)) {
        int m;
        if (xr::screen_render_mode_from_key(v.c_str(), m)) s.garageRender = m;
        else note_invalid("RenderGarage", v);
    } else anyMissing = true;

    if (kv_find(kv, "OffcenterProjection", v)) {
        if (_stricmp(v.c_str(), "true") == 0 || v == "1")       s.offcenterProjection = true;
        else if (_stricmp(v.c_str(), "false") == 0 || v == "0") s.offcenterProjection = false;
        else note_invalid("OffcenterProjection", v);
    } else anyMissing = true;

    if (kv_find(kv, "AlignFovAsymmetry", v)) {
        if (_stricmp(v.c_str(), "true") == 0 || v == "1")       s.alignFovAsymmetry = true;
        else if (_stricmp(v.c_str(), "false") == 0 || v == "0") s.alignFovAsymmetry = false;
        else note_invalid("AlignFovAsymmetry", v);
    } else anyMissing = true;

    if (kv_find(kv, "MatchHeadsetVerticalFov", v)) {
        if (_stricmp(v.c_str(), "true") == 0 || v == "1")       s.matchHeadsetVfov = true;
        else if (_stricmp(v.c_str(), "false") == 0 || v == "0") s.matchHeadsetVfov = false;
        else note_invalid("MatchHeadsetVerticalFov", v);
    } else anyMissing = true;

    if (kv_find(kv, "WarpEnabled", v)) {
        if (_stricmp(v.c_str(), "true") == 0 || v == "1")       s.warpEnabled = true;
        else if (_stricmp(v.c_str(), "false") == 0 || v == "0") s.warpEnabled = false;
        else note_invalid("WarpEnabled", v);
    } else anyMissing = true;

    if (kv_find(kv, "WarpType", v)) {
        int t;
        if (xr::warp_type_from_key(v.c_str(), t)) s.warpType = t;
        else note_invalid("WarpType", v);
    } else anyMissing = true;

    if (kv_find(kv, "DebugEyeCantDeg", v)) {
        float f;
        if (parse_float(v, f) && f >= -15.0f && f <= 15.0f) s.debugEyeCantDeg = f; else note_invalid("DebugEyeCantDeg", v);
    } else anyMissing = true;

    if (kv_find(kv, "TruckLevelLock", v)) {
        if (_stricmp(v.c_str(), "true") == 0 || v == "1")      s.truckLevelLock = true;
        else if (_stricmp(v.c_str(), "false") == 0 || v == "0") s.truckLevelLock = false;
        else note_invalid("TruckLevelLock", v);
    } else anyMissing = true;

    if (kv_find(kv, "TruckYawLock", v)) {
        if (_stricmp(v.c_str(), "true") == 0 || v == "1")      s.truckYawLock = true;
        else if (_stricmp(v.c_str(), "false") == 0 || v == "0") s.truckYawLock = false;
        else note_invalid("TruckYawLock", v);
    } else anyMissing = true;

    {
        static const char* const kOffsetKeys[3] = { "FirstPersonOffsetHorizontal",
                                                    "FirstPersonOffsetVertical",
                                                    "FirstPersonOffsetForward" };
        for (int i = 0; i < 3; ++i) {
            if (kv_find(kv, kOffsetKeys[i], v)) {
                float f;
                if (parse_float(v, f) && f >= -50.0f && f <= 50.0f) s.firstPersonOffsetCm[i] = f;
                else note_invalid(kOffsetKeys[i], v);
            } else anyMissing = true;
        }
    }

    if (kv_find(kv, "WorldScale", v)) {
        float f;
        if (parse_float(v, f) && f >= 50.0f && f <= 200.0f) s.worldScalePct = f;
        else note_invalid("WorldScale", v);
    } else anyMissing = true;

    if (kv_find(kv, "HeadSmoothing", v)) {
        float f;
        if (parse_float(v, f) && f >= 0.0f && f <= 250.0f) s.headSmoothingMs = f;
        else note_invalid("HeadSmoothing", v);
    } else anyMissing = true;

    if (kv_find(kv, "VRControllersAsGamepad", v)) {
        if (_stricmp(v.c_str(), "true") == 0 || v == "1")       s.vrControllersAsGamepad = true;
        else if (_stricmp(v.c_str(), "false") == 0 || v == "0") s.vrControllersAsGamepad = false;
        else note_invalid("VRControllersAsGamepad", v);
    } else anyMissing = true;

    if (kv_find(kv, "ForceGameResolution", v)) {
        int w = 0, h = 0;
        if (_stricmp(v.c_str(), "auto") == 0) {
            s.resolutionUnset = true;   // still waiting for a runtime to size it
        } else if (parse_size(v, w, h)) {
            s.forceResW = w; s.forceResH = h;
            s.resolutionUnset = false;  // includes an explicit "off"
        } else {
            note_invalid("ForceGameResolution", v);
        }
    } else anyMissing = true;   // absent -> resolutionUnset keeps its default, true

    if (kv_find(kv, "FitWindowToMonitor", v)) {
        if (_stricmp(v.c_str(), "true") == 0 || v == "1")       s.fitWindowToMonitor = true;
        else if (_stricmp(v.c_str(), "false") == 0 || v == "0") s.fitWindowToMonitor = false;
        else note_invalid("FitWindowToMonitor", v);
    } else anyMissing = true;

    if (kv_find(kv, "ConfineMouseToWindow", v)) {
        if (_stricmp(v.c_str(), "true") == 0 || v == "1")       s.confineMouse = true;
        else if (_stricmp(v.c_str(), "false") == 0 || v == "0") s.confineMouse = false;
        else note_invalid("ConfineMouseToWindow", v);
    } else anyMissing = true;

    if (kv_find(kv, "ScreenGate", v)) {
        // "fingerprint" was this option's name until the garage/gameplay half
        // stopped coming from shaders. Still accepted so an existing config
        // keeps working; it is written back as "direct".
        if (_stricmp(v.c_str(), "direct") == 0 ||
            _stricmp(v.c_str(), "fingerprint") == 0)   s.screenGateDirect = true;
        else if (_stricmp(v.c_str(), "legacy") == 0)   s.screenGateDirect = false;
        else note_invalid("ScreenGate", v);
    } else anyMissing = true;

    if (kv_find(kv, "CameraFovFactor", v)) {
        float f;
        if (parse_float(v, f) && f >= 0.5f && f <= 2.5f) s.cameraFovFactor = f;
        else note_invalid("CameraFovFactor", v);
    } else anyMissing = true;

    if (kv_find(kv, "SmallObjectDistance", v)) {
        float f;
        if (parse_float(v, f) && f >= 1.0f && f <= 8.0f) s.smallObjectDistance = f;
        else note_invalid("SmallObjectDistance", v);
    } else anyMissing = true;

    if (kv_find(kv, "DepthAtTaaResolve", v)) {
        if (_stricmp(v.c_str(), "true") == 0 || v == "1")      s.depthAtTaaResolve = true;
        else if (_stricmp(v.c_str(), "false") == 0 || v == "0") s.depthAtTaaResolve = false;
        else note_invalid("DepthAtTaaResolve", v);
    } else anyMissing = true;

    if (kv_find(kv, "DisableWindows", v)) {
        if (_stricmp(v.c_str(), "true") == 0 || v == "1")      s.disableWindows = true;
        else if (_stricmp(v.c_str(), "false") == 0 || v == "0") s.disableWindows = false;
        else note_invalid("DisableWindows", v);
    } else anyMissing = true;

    // Reuses the list parser for a single value: same hex form, same rules,
    // and it already rejects the mistakes worth catching (empty, too long,
    // trailing junk, zero).
    for (int r = 0; r < hooks::kCullRoleCount; ++r) {
        const char* key = kRoleKeys[r];
        if (!key || !kRoleDst[r]) continue;   // baked-in role, no key to read
        std::string& dst = *kRoleDst[r];
        if (kv_find(kv, key, v)) {
            uint64_t probe[hooks::kMaxRoleHashes];
            int got = 0;
            // EMPTY IS VALID and is the normal state: this key holds only what
            // this install found ON TOP of the baked list, so a fresh install
            // writes it empty. Treating that as invalid put a false alarm at
            // the top of the first log anyone attaches to a bug report.
            if (v.find_first_not_of(" 	") == std::string::npos) dst.clear();
            else if (parse_hash_list(v, probe, hooks::kMaxRoleHashes, got) && got >= 1) dst = v;
            else note_invalid(key, v);
        } else anyMissing = true;
    }

    if (kv_find(kv, "CullShaders", v)) {
        if (_stricmp(v.c_str(), "true") == 0 || v == "1")      s.cullShaders = true;
        else if (_stricmp(v.c_str(), "false") == 0 || v == "0") s.cullShaders = false;
        else note_invalid("CullShaders", v);
    } else anyMissing = true;

    if (kv_find(kv, "CullShaderHashes", v)) {
        // Validated by parsing it here; the values themselves are handed to
        // the module below rather than kept in Settings, since that is where
        // the live set lives.
        uint64_t probe[64];
        int probeCount = 0;
        if (parse_hash_list(v, probe, 64, probeCount)) s.cullShaderHashes = v;
        else note_invalid("CullShaderHashes", v);
    } else anyMissing = true;

    if (kv_find(kv, "DumpGameCode", v)) {
        if (_stricmp(v.c_str(), "true") == 0 || v == "1")       s.dumpGameCode = true;
        else if (_stricmp(v.c_str(), "false") == 0 || v == "0") s.dumpGameCode = false;
        else note_invalid("DumpGameCode", v);
    } else anyMissing = true;

    if (anyMissing) {
        VRLOG("config: Snowrunner_VR_config.txt is missing one or more keys -- filling defaults");
    } else if (fileExisted) {
        VRLOG("config: loaded Snowrunner_VR_config.txt");
    }

    xr::set_render_method(s.renderMethod);
    dlss::set_quality(s.upQuality);
    dlss::set_method(s.upscaler);
    dlss::set_preset(s.dlssPreset);
    dlss::set_sharpness(s.sharpness);
    xr::set_dibr_shift_enabled(s.dibrShift);
    hooks::set_horizon_lock_enabled(s.horizonLock);
    hooks::set_hide_hud_enabled(s.hideHud);
    hooks::set_menu_toggle_vk(s.menuVk);
    hooks::set_menu_toggle_gamepad_combo(s.menuCombo);
    hooks::set_mod_ui_scale(s.modUiScale);
    xr::set_ui_plane_size(s.uiPlaneSize);
    xr::set_ui_plane_mode(s.uiPlaneMode);
    xr::set_ui_plane_distance(s.uiPlaneDistance);
    xr::set_render_fov_scale(s.renderFovScale);
    xr::set_map_ui_scale(s.mapUiScale);
    xr::set_vertical_recenter(s.verticalRecenter);
    // The switch first: turning it ON clears the tilt, so the tilt goes in
    // after it, and only when there is one to keep.
    xr::set_align_horizon(s.alignHorizon);
    if (!s.alignHorizon) xr::set_playspace_tilt(s.playspaceTilt);
    xr::set_map_render_mode(s.mapRender);
    xr::set_garage_render_mode(s.garageRender);
    xr::set_offcenter_projection(s.offcenterProjection);
    xr::set_fov_asymmetry_align(s.alignFovAsymmetry);
    xr::set_match_headset_vfov(s.matchHeadsetVfov);
    xr::set_warp_enabled(s.warpEnabled);
    xr::set_warp_type(s.warpType);
    xr::set_debug_eye_cant_deg(s.debugEyeCantDeg);
    hooks::set_truck_level_lock_enabled(s.truckLevelLock);
    hooks::set_truck_yaw_lock_enabled(s.truckYawLock);
    hooks::set_cockpit_offset(s.firstPersonOffsetCm[0] / 100.0f, s.firstPersonOffsetCm[1] / 100.0f,
                              s.firstPersonOffsetCm[2] / 100.0f);
    xr::set_world_scale(s.worldScalePct / 100.0f);
    hooks::set_head_smoothing(s.headSmoothingMs / 1000.0f);
    xrinput::set_enabled(s.vrControllersAsGamepad);
    hooks::set_screen_gate_direct(s.screenGateDirect);
    hooks::set_camera_fov_factor(s.cameraFovFactor);
    hooks::set_small_object_distance(s.smallObjectDistance);
    hooks::set_depth_at_resolve(s.depthAtTaaResolve);
    hooks::set_force_resolution(s.forceResW, s.forceResH);
    hooks::set_fit_window(s.fitWindowToMonitor);
    hooks::set_confine_mouse(s.confineMouse);
    hooks::set_dump_game_code(s.dumpGameCode);
    g_resolutionUnset.store(s.resolutionUnset);

    // Hashes first: add_culled_hash() checks each against the named shaders,
    // so the roles have to be pointed at the right values before it runs or a
    // config override would be missed and the hash would land in the anonymous
    // list instead.
    // ADDED TO the built-in set, never replacing it: the value holds only what
    // this install found on top (see refresh_role_hashes). add_cull_role_hash
    // skips duplicates and refuses non-extensible roles, so a hand-edited file
    // cannot corrupt a baked list.
    for (int r = 0; r < hooks::kCullRoleCount; ++r) {
        if (!kRoleDst[r]) continue;
        const std::string& src = *kRoleDst[r];
        uint64_t hs[hooks::kMaxRoleHashes];
        int got = 0;
        if (src.empty() || !parse_hash_list(src, hs, hooks::kMaxRoleHashes, got) || got < 1)
            continue;
        for (int i = 0; i < got; ++i)
            hooks::add_cull_role_hash((hooks::CullRole)r, hs[i]);
    }
    hooks::set_cull_role_enabled(hooks::kCullWindows, s.disableWindows);

    hooks::clear_culled_hashes();
    {
        uint64_t hashes[64];
        int n = 0;
        parse_hash_list(s.cullShaderHashes, hashes, 64, n);
        for (int i = 0; i < n; ++i) hooks::add_culled_hash(hashes[i]);
        if (n > 0) VRLOG("config: %d shader hash(es) marked for culling", n);
    }
    hooks::set_shader_cull_enabled(s.cullShaders);

    // Re-read the cull settings from the module before writing: add_culled_hash()
    // moves a hash the search found into whichever named setting owns it, which
    // happens AFTER `s` was filled in. Without this the file would be written
    // back in its pre-migration form and migrate again on every single launch.
    s.disableWindows         = hooks::cull_role_enabled(hooks::kCullWindows);
    s.cullShaderHashes       = hash_list_str();
    refresh_role_hashes(s);

    if (!fileExisted || anyMissing)
        write_defaults_or_current(s);
}

bool resolution_unset() { return g_resolutionUnset.load(); }

void save()
{
    Settings s;
    s.renderMethod    = xr::render_method();
    s.upscaler        = dlss::method();
    s.upQuality       = dlss::quality();
    s.dlssPreset      = dlss::preset();
    s.sharpness       = dlss::sharpness();
    s.dibrShift       = xr::dibr_shift_enabled();
    s.horizonLock     = hooks::horizon_lock_enabled();
    s.hideHud         = hooks::hide_hud_enabled();
    s.menuVk          = hooks::menu_toggle_vk();
    s.menuCombo       = hooks::menu_toggle_gamepad_combo();
    s.modUiScale      = hooks::mod_ui_scale();
    s.uiPlaneSize     = xr::ui_plane_size();
    s.uiPlaneMode     = xr::ui_plane_mode();
    s.uiPlaneDistance = xr::ui_plane_distance();
    s.renderFovScale  = xr::render_fov_scale();
    s.mapUiScale      = xr::map_ui_scale();
    s.verticalRecenter = xr::vertical_recenter();
    s.alignHorizon = xr::align_horizon();
    xr::playspace_tilt(s.playspaceTilt);   // identity while the horizon is aligned
    s.mapRender    = xr::map_render_mode();
    s.garageRender = xr::garage_render_mode();
    s.offcenterProjection = xr::offcenter_projection();
    s.alignFovAsymmetry = xr::fov_asymmetry_align();
    s.matchHeadsetVfov = xr::match_headset_vfov();
    s.warpEnabled      = xr::warp_enabled();
    s.warpType         = xr::warp_type();
    s.debugEyeCantDeg = xr::debug_eye_cant_deg();
    s.truckLevelLock = hooks::truck_level_lock_enabled();
    s.truckYawLock = hooks::truck_yaw_lock_enabled();
    {
        float r = 0.0f, u = 0.0f, f = 0.0f;
        hooks::cockpit_offset(r, u, f);
        s.firstPersonOffsetCm[0] = r * 100.0f;
        s.firstPersonOffsetCm[1] = u * 100.0f;
        s.firstPersonOffsetCm[2] = f * 100.0f;
    }
    s.worldScalePct = xr::world_scale() * 100.0f;
    s.headSmoothingMs = hooks::head_smoothing() * 1000.0f;
    s.vrControllersAsGamepad = xrinput::enabled();
    s.screenGateDirect = hooks::screen_gate_direct();
    s.cameraFovFactor    = hooks::camera_fov_factor();
    s.smallObjectDistance = hooks::small_object_distance();
    s.depthAtTaaResolve   = hooks::depth_at_resolve();
    // Answering the question is what clears it, and setting a real size is the
    // only way to answer it -- so this is the one place that needs to remember.
    if (hooks::force_resolution_w() > 0) g_resolutionUnset.store(false);
    s.resolutionUnset = g_resolutionUnset.load();
    s.forceResW = hooks::force_resolution_w();
    s.forceResH = hooks::force_resolution_h();
    s.fitWindowToMonitor = hooks::fit_window_enabled();
    s.confineMouse = hooks::confine_mouse_enabled();
    s.cullShaders = hooks::shader_cull_enabled();
    s.cullShaderHashes = hash_list_str();
    s.disableWindows      = hooks::cull_role_enabled(hooks::kCullWindows);
    s.dumpGameCode        = hooks::dump_game_code();
    refresh_role_hashes(s);
    write_defaults_or_current(s);
}

} // namespace vrcfg

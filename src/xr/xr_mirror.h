#pragma once
#include <dxgi.h>
#include <cstdint>

// THE OPENXR SIDE: session, swapchains and layer submission.
//
// Driven entirely from the Present hook -- no separate thread. The first call
// lazily brings up an OpenXR instance and session on the game's own D3D11
// device; every Present after that renders one eye from the backbuffer,
// synthesizes the other, and submits both as a stereo projection layer, with
// the game's UI on a quad layer of its own on top.
//
// The name is older than the file. It started as a flat mirror -- the
// backbuffer on a head-locked quad -- and the mirror is now the desktop
// window's copy of one eye rather than the thing being submitted.
//
// Every entry point is best-effort: on any failure it logs once and falls back
// to doing nothing, so the game keeps rendering flat to its monitor.
namespace xr {

// Head pose relative to the recenter origin, consumed by the camera hook.
// Angles in radians; position offset in metres in the recentered head frame
// (x = right, y = up, z = backward, per OpenXR), divided by world_scale() -- the
// camera's travel, not the head's. `valid` is false until the first successful
// locate.
struct HeadLook {
    bool  valid = false;
    float yaw = 0, pitch = 0, roll = 0;
    float ox = 0, oy = 0, oz = 0;
};

// Thread-safe snapshot of the latest head pose (camera hook runs on the game's
// update thread, which differs from the Present thread that writes it).
HeadLook head_look();

// AER: the per-eye side offset (± IPD/2, metres) for the eye currently being
// rendered. The camera hooks add this along the camera right axis so each
// alternate frame renders one eye. 0 until stereo is up.
float eye_side_offset();

// WORLD SCALE: how big the world looks, 1 = life size, clamped to [0.5, 2].
// Every 3D view is rendered with the runtime's IPD divided by this, and with the
// head's travel divided by it (head_look()), so 2 renders the eyes half as far
// apart, moves the camera half as far as the head, and the world reads twice
// the size. Turning stays one to one, and the declared eye poses stay the
// runtime's own.
float world_scale();
void  set_world_scale(float scale);

// THE RENDER METHOD. Both render one eye per game frame and run one XR frame
// per Present; they differ in which MOMENT each eye shows.
//
//   ALTERNATE EYE (AER)  every frame is a new moment, for one eye; the other
//                        eye is supplied -- warped forward, or reprojected by
//                        depth (the two options below, which compose).
//   SYNCHED SEQUENTIAL   the game's time is frozen on every second frame
//                        (hooks/frame_sync.h), so frames come in pairs that
//                        render the SAME moment, one per eye. Both eyes are
//                        real renders of one instant, submitted together; the
//                        world moves on once per pair, and the runtime's own
//                        reprojection fills the display rate in between.
//
// "Double AER", removed 2026-08-24, also paired frames -- two DIFFERENT
// moments -- and bought nothing; the freeze is what makes a pair one instant.
enum RenderMethod { kRenderAER = 0, kRenderSynchedSequential = 1 };
int  render_method();
void set_render_method(int method);   // refuses Synched Sequential if unavailable
bool synched_sequential_available();  // the frame callbacks were found and hooked
const char* render_method_key(int method);                 // config spelling
bool render_method_from_key(const char* key, int& method);

// The stale-eye warp and DIBR shift below are AER's: they supply the eye that
// was not rendered, and under Synched Sequential every eye is rendered.
// Their SETTINGS are kept as they are while Synched Sequential runs (the menu
// hides them, the config keeps them); everything that would otherwise act on
// them asks these instead, which are false whenever it is in effect.
bool dibr_shift_active();
bool warp_active();

// STALE EYE WARP. Bring the un-rendered eye's own last real render to the
// current instant instead of resubmitting it unchanged. On by default; this is
// the only way to take it out of the picture, so if a judder survives with it
// off, the warp is not causing it.
bool warp_enabled();
void set_warp_enabled(bool on);

// WHAT THAT WARP IS BUILT FROM -- a ladder, not a set of independent flags,
// because each level contains the one before it:
//
//   0  headset rotation only   pose at capture vs now. Blind to the game
//                              camera, so stick look and vehicle turns pass
//                              through uncorrected.
//   1  headset + game rotation the game's own view matrix, which already has
//                              the head composed in. Cockpit only -- orbit
//                              falls back to the pose, see warp_homography_for().
//   2  headset + game 6-DoF    that, plus a depth reprojection by the camera's
//                              translation. Supersedes the homography wherever
//                              it lands, so level 1 is what fills the rest.
//   3  ... + motion vectors    that, with every pixel moved by the motion the
//                              GAME measured for it (render/motion_field.hpp)
//                              instead of the rigid-truck mask. Needs the
//                              game's TAA on; a frame without a field falls
//                              back to level 2 exactly.
//
// set_warp_type() clamps out of range to 0 and logs. warp_type_key()/_from_key()
// are stable config tokens ("Headset"/"GameRotation"/"Game6Dof"), separate from
// the verbose log wording so a saved config never breaks if that changes.
//
// Which pixels the 6-DoF level treats as rigid with the camera is decided by
// render/rigid_mask.hpp -- a coverage mask of the truck's own shaders, not a
// tunable. There is nothing to configure there.
constexpr int kWarpTypeCount = 4;
int  warp_type();
void set_warp_type(int type);

// The two questions callers outside xr_mirror.cpp actually ask of the ladder,
// so its numbering stays in one file: whether the game camera contributes at
// all (the warp-source diagnostics are meaningless below that), and whether the
// 6-DoF level is selected (the scene-depth capture and the rigid mask both have
// to be provisioned for it).
bool warp_uses_game_rot();
bool warp_uses_6dof();
bool warp_uses_motion();   // level 3: the game's motion vectors move the pixels
const char* warp_type_key(int type);                        // nullptr if out of range
bool warp_type_from_key(const char* key, int& outType);     // case-insensitive

// Diagnostics for the above, reset whenever the setting is toggled.
//   used             warps actually built from the game camera
//   staleSnapshot    fell back because the camera had not rebuilt since capture
//   orbitDeclined    fell back because this is not the cockpit camera -- the
//                    orbit camera swings around the truck rather than turning
//                    in place, which a rotation warp cannot represent
//   worstDisagreeDeg largest gap between the two sources' rotation magnitudes;
//                    stays small if the axis convention is right
struct WarpSourceStats {
    uint32_t used = 0;
    uint32_t staleSnapshot = 0;
    uint32_t orbitDeclined = 0;
    float    worstDisagreeDeg = 0.0f;
};
void warp_source_stats(WarpSourceStats& out);


// DIBR SHIFT. Reproject the rendered eye into the other one using scene depth,
// rather than leaving that eye entirely to the stale-eye warp. Off by default.
// It shares depth_probe's scene-depth capture with the 6-DoF warps: full-res
// R32_FLOAT textures plus one compute dispatch per scene pass, every frame, so
// that pipeline gates on either of them being in use.
//
// The two settings compose rather than exclude: the shift lands where it has
// depth and a source, and the stale-eye warp fills every pixel it could not
// reach -- which is why the warp is not "the alternative to" this.
bool dibr_shift_enabled();
void set_dibr_shift_enabled(bool on);

// BASE render size, 0.30 - 1.00. Shrinks the compositor window and the game's
// own render FOV together, so a lower value renders less scene into fewer
// pixels with no stretch. Everything downstream re-derives from it, the map
// included.
float render_fov_scale();
void  set_render_fov_scale(float s);

// The 3D map's UI as a share of the rendered view, about the same centre: 1.0
// covers all of it, smaller shows the game's UI on a smaller quad. The world
// markers stay on their map features at any value (they are placed for the quad
// as submitted); features outside the smaller quad lose their icons. Without
// the marker camera (hooks::marker_camera_available()) the map's render and
// window shrink to this size instead, with the UI over all of it. No effect on
// a 2D map. Clamped to [0.2, 1.0].
float map_ui_scale();
void  set_map_ui_scale(float v);

// Vertical recenter (radians): a tilt of the whole eye, applied to the game's
// camera and the submitted pose together -- see g_vertOffset in xr_mirror.cpp.
// Config-file / UI tunable, clamped to [-0.5, 0.5].
float vertical_recenter();
void  set_vertical_recenter(float radians);

// The headset's OWN vertical offset, radians, negative = the display is centred
// below the optical axis. Read from the runtime's per-eye angleUp/angleDown and
// applied automatically as the same kind of tilt, in addition to
// vertical_recenter() -- except under off-centre projection, whose render
// already covers it. 0 until the runtime has reported a frustum. For the
// settings UI, so the manual slider can be read as what it adds rather than as
// the whole correction.
float fov_center_pitch();


// --- UI plane ---------------------------------------------------------------
//
// The game's HUD, menus and map are drawn into their own layer instead of into
// the eye images (render/ui_layer.hpp) and submitted as a quad. These control
// where that quad goes.
//
// The MAP ignores the mode and size controls: it is forced head-locked at the
// render's own angular size times map_ui_scale(), about the render's centre.
// It DOES follow the distance -- hung on the eye its capture came from, and the
// distance sets the depth the eyes see it at. Its apparent size is unaffected:
// the map plane's size is derived from the distance to hold that share of the
// rendered view's subtense exactly.
//
// Size and distance are both in METRES and both real: the plane behaves like a
// physical board, so moving it further away makes it look smaller. Apparent
// size is the ratio of the two, and either slider can be used to reach it --
// the choice between them is about where the UI CONVERGES.

// True while the UI can actually be shown on its own layer. Everything that
// takes the UI out of the render follows this; false always means the UI is
// rendered into the frame as it was before, never that there is no UI.
bool  ui_plane_wanted();

// 0 = head-locked (follows the head, the original behaviour), 1 = forward
// (pinned in the world where the last explicit recenter put it).
enum { kUiPlaneHeadLocked = 0, kUiPlaneForward = 1 };
int   ui_plane_mode();
void  set_ui_plane_mode(int mode);

// Width of the plane in metres, clamped to [0.2, 8].
float ui_plane_size();
void  set_ui_plane_size(float metres);

// Metres from the eye, clamped to [0.3, 20]. Further away is easier on the
// eyes and smaller; the size above is what compensates for the second half.
float ui_plane_distance();
void  set_ui_plane_distance(float metres);

// A world-pinned plane is moved ONLY by request_recenter() -- the explicit
// one. A camera-mode change or a truck swap leaves it exactly where it is.

// THE PLANE AS A GAME CAMERA SEES IT, for the world markers
// (hooks/marker_camera.h). `eye`/`fwd`: a camera's position and forward axis in
// the game's world, as its view matrix has them. The camera is matched to the
// build it came from, and the answer is where the UI quad sits relative to the
// middle of that build's two eyes, in the game camera's axes (x right, y up,
// z forward), in metres: the quad's centre, its unit right and up axes, the
// unit normal pointing away from the eyes into it, and its size. Pinned or
// head-locked, whichever the last submitted quad was. `origin` is that middle
// point in the game, as an offset from `eye` in the game's world axes -- the
// build's eye offset, taken back off.
//
// False whenever there is no such plane to describe: no session, a 2D screen,
// no quad submitted yet, or a camera that matches no recent build.
struct UiPlaneInCamera {
    float center[3] = {}, right[3] = {}, up[3] = {}, normal[3] = {};
    float origin[3] = {};
    float width = 0.0f, height = 0.0f;
    // For the log: which build and eye it was matched to, how far off, and
    // whether the quad was pinned.
    uint32_t build = 0;
    int      eye = 0;
    float    matchM = 0.0f;
    bool     pinned = false;
};
bool ui_plane_in_camera(const float eye[3], const float fwd[3], UiPlaneInCamera& out);


// Aspect-preserving variant: scales origW x origH by the same factor on both
// axes (no squash from forcing square).
bool  desired_render_size_for(uint32_t origW, uint32_t origH, uint32_t& outW, uint32_t& outH);

// The OpenXR runtime's own recommended per-eye render size, unscaled and
// unshaped -- the reference the settings UI's resolution slider is expressed
// as a percentage of. False when no runtime is reachable yet. Brings up a
// lightweight XR instance on first call (no session/device needed) and caches
// the result, so it is cheap to poll from UI code.
bool  native_eye_size(uint32_t& w, uint32_t& h);

// The game's real backbuffer size, i.e. the pixel space viewports are
// expressed in -- what is actually being rendered. False before the first
// Present. Not always the headset image size: see upscale_canvas().
bool  render_canvas_wh(uint32_t& w, uint32_t& h);

// DLSS UPSCALING (render/dlss.hpp): true when the eye images are LARGER than
// the game's frame -- the session was started with an upscaling mode, so the
// game renders at that mode's size and DLSS brings each eye up to w x h, the
// size the eye swapchains were created at. Fixed for the session. While it
// holds, DIBR shift is off: it reprojects the game's frame by its depth into
// the other eye, both on one pixel grid, and the eye images are on another.
bool  upscale_canvas(uint32_t& w, uint32_t& h);

// Called by the camera hooks at the start of the main-camera build; the first
// call per frame advances the AER eye parity (keeps offset + routing in lockstep).
//
// Under Synched Sequential the first call per frame CHOOSES the eye instead of
// flipping it: the first render of a moment is the left eye, its frozen repeat
// the right. `cameraFingerprint` is a hash of the game's own camera input for
// this build, taken before any of ours is applied; a change marks the first
// render of a new moment, which is how the render lag (0 on the menus, 1
// in-game) is learned. 0 = no fingerprint from this site. `gameplayCamera`: the
// in-game drive camera (cockpit or orbit), where the camera's own stick motion
// says nothing about the lag -- see ss_choose_eye().
void  advance_aer_parity(uint64_t cameraFingerprint = 0, bool gameplayCamera = false);

// The frame being built under Synched Sequential: its build number (one per
// frame, counted as the camera builds that turn the frame over), the moment it
// shows and whether it is the first render of that moment. False when Synched
// Sequential is not in effect. For the camera hooks, after advance_aer_parity().
struct SsBuildInfo {
    uint32_t build  = 0;
    uint32_t moment = 0;
    bool     first  = false;
};
bool ss_build_info(SsBuildInfo& out);

// The main camera build's final camera direction (after our head rotation),
// and whether it is a map / garage / menu camera. Each build leaves a record;
// every Present works out which build its image was actually drawn with -- the
// latest in gameplay, the one before on those screens (measured) -- and routes
// and declares that image by that build. See update_on_screen().
// `eye`: the camera POSITION it handed the game, after the head and eye
// offsets -- what identifies the GPU camera as this build (match_built_camera).
// `builder`: which of the game's camera builders it came from (CameraBuilder).
// `eyeOffset`: the eye offset inside `eye`, in the game's world axes -- `eye`
// less it is the middle of the two eyes, where the world markers are projected
// from (ui_plane_in_camera).
enum CameraBuilder : int { kBuilderUnknown = 0, kBuilderGame = 1, kBuilderMenu = 2 };
void note_built_camera(const float fwd[3], bool previousBuildScreen,
                       const float eye[3] = nullptr, int builder = kBuilderUnknown,
                       const float eyeOffset[3] = nullptr);

// THE SCREEN, FROM THE CAMERA ON IT: which camera builder made the camera of
// the image at the latest Present -- kBuilderMenu on the main menu and the
// garage and map opened from it, kBuilderGame in gameplay and on the garage,
// map and pause menu reached from a drive; kBuilderUnknown when the image's
// build is not known. Per frame and positive, unlike the timers and marker
// lists: it changes on the first image the other camera renders.
int onscreen_camera_builder();

// WHICH BUILD A GPU CAMERA CAME FROM, by content: the newest of the recent
// builds whose recorded camera sits within `tolM` of `eye` and looks along
// `fwd` (either sign, within 2 deg). Every build's camera is distinct -- the
// eye offset alone separates the two renders of a pair -- so a camera that
// sits on one IS that build, whatever the screen and whenever it is uploaded.
// Asked at upload time (cbuffer_hook.cpp), where "newest" can only reach the
// builds that existed then: two identical cameras in a row (a still head on a
// still screen) resolve to the one the render could have taken. False when no
// recorded camera is that close. `distM`: its distance.
bool match_built_camera(const float eye[3], const float fwd[3], float tolM,
                        uint32_t& build, float& distM);

// The newest build (one per frame, counted as the camera builds that turn the
// frame over).
uint32_t current_build();

// Any of the recent builds recorded its camera (note_built_camera with an eye).
bool have_built_camera();

// Synched Sequential in effect (asked for, and the freeze running).
bool synched_sequential_active();

// An XR session is up and frames are going to the headset. False on the flat
// screen (no OpenXR, or the AER-only fallback).
bool xr_session_running();

// THE RENDER IN PROGRESS, for passes the game runs late in its frame (DLSS in
// place of its TAA resolve): the eye its camera was built for, and the moment
// it shows -- under Synched Sequential the SS moment, which both renders of a
// pair share; otherwise the build itself, every render its own moment. Taken
// from the build whose camera the GPU is using: the one the render's camera
// was recognised as at upload (cbuffer_hook.cpp), or the newest build then.
// False if that build's record is gone.
struct RenderInfo {
    uint32_t build = 0;       // the camera build it was drawn with
    int      eye = 0;
    uint32_t moment = 0;
    bool     synched = false;
};
bool render_in_progress(RenderInfo& out);

// Called by the camera hooks (cockpit/orbit) every time they run. Lets
// Present's fallback parity-advance detect "no camera active" (menu/loading
// screen) generically, without needing to identify either state specifically.
void  note_camera_active();

// GROUND-TRUTH EYE IDENTITY -- the eye index and the offset that produced it,
// as ONE atomic snapshot.
//
// The camera hooks call record_applied_eye_offset() with the ±IPD/2 they
// actually baked into the frame they are building; it pairs that with the eye
// index in force at that instant (g_frameEye, set moments earlier by
// advance_aer_parity() in the same call) and publishes both together. Eye
// identity therefore travels WITH the content instead of being inferred from a
// frame counter -- a counter drifts whenever a build is skipped or doubled, and
// the drift persists, which shows up as one eye ghosting for seconds before
// swapping.
//
// One 64-bit store, so index and offset can never be read from different
// frames. That pairing is what DIBR shift needs: the disparity DIRECTION is the sign of
// the offset and the destination eye is the recorded index's partner, neither of
// which can be recovered reliably from a swapchain index alone.
// HOW the eye offset reached the render. The 6-DoF reprojection displaces the
// view matrix and re-projects through depth, which is only the same operation
// the renderer performed if the offset MOVED THE CAMERA. Applied as a
// projection shear it moves every depth alike, and with the opposite sign --
// see kMapEyeSign in viewbuild_hook.cpp and sixdof_model_applies().
constexpr int kEyeAppliedAsCameraMove = 0;
constexpr int kEyeAppliedAsProjShift  = 1;
// OR-ed on top: the render applied kMapEyeSign, i.e. it baked the eye offset on
// the side OPPOSITE to gameplay. That flip is a correction for how those screens
// render, not a description of where the camera was, so a reprojection that
// models camera geometry must not inherit it -- it would place the synthesized
// eye on the wrong side and invert the stereo for that eye.
//
// MEASURED 2026-08-26 during a level fly-in: submitted disparity came out at
// -1.1x the true disparity (recovered from the real renders either side with
// the camera's own motion cancelled) at every frame and in both eyes. Same
// magnitude, opposite sign. Because the synthesized eye alternates, the pair
// rocked by twice the disparity every frame.
constexpr int kEyeAppliedMapSign      = 2;

struct AppliedEye {
    bool  valid  = false;
    int   eye    = 0;      // 0 or 1, matching the XR swapchain index
    float offset = 0.0f;   // metres along the game's camera-right axis
    int   how    = kEyeAppliedAsCameraMove;
    // See kEyeAppliedMapSign. Set by whatever made the RENDER flip: a
    // confirmed map, or the menu/cutscene camera CALL SITE, which is a property
    // of where the view was built and is not under the screen-gate selector at
    // all. A level fly-in builds through that site while the marker gate calls
    // the same frame a garage, so nothing else in the chain knew the eye
    // convention had changed underneath it.
    bool  mapSign = false;
    // Was this recorded since the current frame's AER parity flip? The record
    // is otherwise sticky and keeps answering for the previous frame on any
    // screen where the camera build stops running while Present keeps flipping
    // the eye -- which reads as an eye identity that is wrong every other frame.
    bool  fresh  = false;
};

void       record_applied_eye_offset(float off, int how);
AppliedEye applied_eye();

// --- per-eye display canting -------------------------------------------------
// Headsets with outward-angled panels (Index, Bigscreen Beyond, some Pimax)
// report a rotation, not just a +/-IPD/2 translation, in XrView[eye].pose.
// It is measured once at startup and logged (including the "0.00 deg" result
// on the parallel-panel headsets that are the common case), then folded into
// head_look() so the rendered camera matches the pose we were already
// submitting. See g_cantQuat in xr_mirror.cpp.

// (current_eye_cant_yaw() lived here: the yaw of the eye being rendered, which
// the UI hook used to counter-shift screen-space HUD content so it would not
// inherit the cant and diverge between the eyes. Removed with the UI itself --
// a composition layer is placed by the compositor for each eye, so canted
// optics need no compensation from us at all.)

// (THE DESKTOP DEBUG HEAD POSE lived here: a synthetic rotation and lean driven
// by the mouse -- hold J or K and drag -- so the camera paths could be exercised
// with no headset attached. It overrode head_look() and made headset_hfov_deg()
// report a plausible 100 deg, which is what got the projection-based modes to
// engage without a runtime. Removed 2026-08-27: it was scaffolding for finding
// those paths, and they are found.)

// Synthetic cant (degrees of outward yaw per eye) for testing the canting path
// on hardware that has none. Applied to BOTH the render and the submitted
// pose, so a correct implementation is invisible at every value. Config-file /
// in-game settings UI tunable; clamped to [-15, 15].
float debug_eye_cant_deg();
void  set_debug_eye_cant_deg(float deg);

// Per-eye horizontal FOV of the headset in degrees (|angleLeft|+|angleRight|
// from xrLocateViews, averaged across both eyes). Returns 0 until the first XR
// frame locates the views. This is the raw headset HFOV.
float headset_hfov_deg();

// The same for the VERTICAL, which nothing used to ask for -- the render's
// vertical half-angle came from the canvas aspect instead, so a square canvas
// declared vh == hh whatever the panel showed. On a wide headset that renders
// tens of degrees of vertical nobody sees; on a tall one it leaves the top and
// bottom of the panel empty. 0 until the runtime has reported a frustum.
float headset_vfov_deg();

// Whether the render's VERTICAL FOV is taken from the headset (above) instead
// of from the canvas aspect. Off by default: it changes the shape of every
// rendered frame, and the case it was written for -- a very wide per-eye FOV on
// a square canvas -- is not the common one.
//
// Both halves of the pair read this: PROJ LOCK for what it renders, and
// eye_frustum_half_angles() for what it declares. Config file / Advanced tab.
// Whether the per-eye FOV asymmetry is declared by cropping the submitted
// subImage to the part of the symmetric render the eye actually covers.
//
// OFF by default. It places the image on the lens rather than the boresight,
// which is the more correct thing to do -- but it costs each eye the part of
// the frame that eye cannot see, and on a Quest 3's 14 degrees of asymmetry
// that is 19.5% of the width per eye and drops binocular overlap to 61%. See
// the measurement at g_alignAsym in xr_mirror.cpp.
//
// ON is still the right answer for a headset whose per-eye frustum is nearly
// symmetric, where the crop is a few pixels and the lens alignment is free.
// 2D SCREEN MODES: show the map and/or the garage as a flat panel on the UI
// plane instead of a stereo world. The frame goes on a quad, sized and placed by
// the UI plane settings (head-locked or pinned, size, distance), and the eye
// projection layer is not submitted at all.
//
// THE SCREEN'S CAMERA IS THE GAME'S OWN in 2D, as on a monitor: no head
// tracking, no eye offset, no FOV lock and none of the camera conditioning
// (viewbuild_hook.cpp's detour_projbuild and detour_fna), the game's m_fFOV
// handed back (camera_fov.h) and the small-object cull at the game's own test.
// Only the canvas stays ours -- square, at the render size.
//
// "GARAGE" IS WIDER THAN ITS NAME. The garage cannot be identified -- see the
// note at g_garageRender in xr_mirror.cpp -- so it is the fallback bucket:
// the garage, the main menu, every pause menu, loading screens and the level
// fly-in. 2D flattens all of them.
enum { kScreenRender3D = 0, kScreenRender2D = 1 };
int  map_render_mode();
void set_map_render_mode(int mode);
int  garage_render_mode();
void set_garage_render_mode(int mode);

// Stable config tokens ("3D"/"2D"), so the file and the UI cannot disagree.
const char* screen_render_mode_key(int mode);
bool screen_render_mode_from_key(const char* key, int& out);

// TRUE while the screen currently shown is set to 2D. The one question every
// consumer asks -- the FOV scale, the eye offset, both quads and the layer list.
bool flat_screen_active();

// TRUE while the game's UI should stay IN the rendered frame instead of moving
// to its own quad layer. Only ever on a runtime that takes a single quad per
// frame (SteamVR under Proton): a 2D screen spends that quad on its panel, so
// the UI is left to draw into the panel's own image. Read per UI draw by
// ui_hook's redirect. Always false on Windows.
bool ui_stays_in_frame();

// OFF-CENTRE PROJECTION: render each eye at the runtime's own asymmetric
// frustum instead of a symmetric one that encloses it. Correct, and off by
// default because under AER it costs DIBR shift its outer coverage -- the two
// eyes then overlap over only part of their width, and outside that overlap the
// shift has no source. See the note at g_offcenter in xr_mirror.cpp.
bool offcenter_projection();
void set_offcenter_projection(bool on);

// THE frustum this eye is rendered at, as tangent bounds, already scaled by
// composited_fov_scale(). Every consumer that has to agree about the shape of a
// frame reads this one function: PROJ LOCK, the layer submission, the warp's
// intrinsics and DIBR shift's inter-eye offset. False before the first frustum.
bool render_eye_frustum_tan(int eye, float& tl, float& tr, float& tu, float& td);

// Which eye this Present renders for real; the other is synthesized.
int render_eye();

bool fov_asymmetry_align();
void set_fov_asymmetry_align(bool on);

bool match_headset_vfov();
void set_match_headset_vfov(bool on);

// headset_vfov_deg() with composited_fov_scale() applied in tangent space --
// the vertical twin of render_hfov_deg(), and what PROJ LOCK builds m[5] from
// when the option above is on.
float render_vfov_deg();

// Render-plane horizontal FOV in degrees, after the render-size shrink.
// This is the frustum actually submitted to the compositor -- the FOV cone the
// game content must fill for a geometrically correct VR image.
float render_hfov_deg();

// Recenter the origin to the current head pose on the next located frame.
// THE EXPLICIT RECENTER (settings button, HOME key). Three things at once,
// because they are one gesture -- "put everything where I am looking":
//   * the play-space POSITION centre moves to the head,
//   * the game's forward YAW becomes the direction the head is facing,
//   * a world-pinned UI plane re-pins straight ahead.
// Pitch and roll are never recentered, so the horizon stays world-locked --
// or, with align_horizon() off, locked to the play space's own horizon: the
// yaw is then turned about the play space's up axis rather than the real one.
void request_recenter();

// ALIGN HORIZON. On (the default): the play space's horizon is the real one,
// and nothing can tilt it. Off: the play space keeps the horizon
// request_align_playspace() last gave it, for playing lying down. Everything
// that reads the head -- the camera, orbit's horizon lock, the recenter, the
// pinned UI plane and the settings panel -- then reads it against that horizon.
// Turning it off changes nothing by itself; turning it on levels the play
// space again, keeping its heading.
bool align_horizon();
void set_align_horizon(bool on);

// THE EXPLICIT RECENTER, PLUS THE HORIZON: the head's whole orientation becomes
// the play space's, so the way it looks is the game's forward and level --
// pitch and roll included. Everything request_recenter() does happens too.
// With align_horizon() on it IS request_recenter().
void request_align_playspace();

// The play space's tilt with its heading taken off, as a quaternion (x,y,z,w):
// what the config keeps, so a session starts leaning the way the last one did,
// facing the runtime's forward. Identity while align_horizon() is on. The
// setter is for the config, before the first frame.
void playspace_tilt(float q[4]);
void set_playspace_tilt(const float q[4]);

// True once after the tilt has changed, which is a frame or more after it was
// asked for: when the config should be saved again. Present thread.
bool playspace_tilt_changed();

// POSITION ONLY -- for camera-mode changes and teleports, which must not swing
// the world round. Startup does neither of these: it takes the current position
// as centre but adopts the RUNTIME's forward (whatever the player set their
// play space up to face), rather than whatever direction the headset happened
// to be pointing when the level finished loading.
void request_position_recenter();

// Called every frame from the Present detour, before the real Present.
void mirror_on_present(IDXGISwapChain* swapchain);

// Called from the ResizeBuffers detour: releases cached backbuffer-derived
// resources so they are rebuilt against the new size.
void mirror_on_resize();

// Either side of a resize the mod asked the engine for (resolution_hook.cpp),
// both between two Presents. A resize the game makes on its own passes by these:
// a fullscreen toggle leaves the eye images as they are, as it always has.
//
// before: nothing of the XR frame may still be running while the device resets.
// on: the frame is this size from now on, and the eye images follow it at the
// next Present.
void before_game_resize();
void on_game_resized(uint32_t w, uint32_t h);

// Closes the XR session and instance, children first. Called once from the
// ExitProcess hook so the runtime releases everything while the game's device
// still exists -- see the note at its definition. Idempotent; no-op without XR.
void shutdown_xr();

} // namespace xr

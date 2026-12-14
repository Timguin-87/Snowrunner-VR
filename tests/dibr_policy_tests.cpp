// Tests for src/common/dibr_policy.h.
//
// No framework on purpose: the header has no dependencies, so neither should
// this. Build and run it with tools/test.ps1, or via ctest from build/.
//
// What is worth testing here is not "does the arithmetic work" but the two
// things that actually cost time in this project: the ORDER of the decline
// ladder (which determines what the log blames when several guards would fire
// at once) and the CLAMPS (which are the difference between an artefact and a
// driver reset).

#include "common/dibr_policy.h"

#include <cmath>
#include <cstdio>
#include <limits>
#include <string_view>

namespace {

int g_failures = 0;
int g_checks = 0;

void check(bool ok, const char* what, int line)
{
    ++g_checks;
    if (!ok) {
        ++g_failures;
        std::printf("FAIL (line %d): %s\n", line, what);
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

bool near_eq(float a, float b, float eps = 1.0e-4f)
{
    return std::fabs(a - b) <= eps;
}

using namespace dibrpolicy;

// A set of inputs that passes every guard, so each test can spoil exactly one
// thing and assert that this is what gets blamed.
GateInputs good_inputs()
{
    GateInputs in;
    in.eyesCanted      = false;
    in.driveIdle       = false;
    in.appliedEyeValid = true;
    in.appliedEye      = 1;
    in.appliedEyeFresh = true;
    in.appliedEyeIsCameraMove = true;
    in.appliedEyeMapSign = false;
    in.haveDepth       = true;
    in.depthEye        = 1;
    in.projectionValid = true;
    in.fullSeparationM = 0.062f;
    return in;
}

void test_gate_passes_when_everything_is_right()
{
    CHECK(gate(good_inputs()) == Decision::Warped);
    CHECK(!is_decline(Decision::Warped));
    CHECK(!is_decline(Decision::WarpedPreHud));
    CHECK(is_decline(Decision::DeclinedCantedEyes));
    CHECK(is_decline(Decision::DeclinedWarpFailed));
}

void test_each_guard_is_reported_on_its_own()
{
    { auto in = good_inputs(); in.eyesCanted = true;
      CHECK(gate(in) == Decision::DeclinedCantedEyes); }
    { auto in = good_inputs(); in.driveIdle = true;
      CHECK(gate(in) == Decision::DeclinedNotGameplay); }
    { auto in = good_inputs(); in.appliedEyeValid = false;
      CHECK(gate(in) == Decision::DeclinedNoAppliedEye); }
    { auto in = good_inputs(); in.haveDepth = false;
      CHECK(gate(in) == Decision::DeclinedNoDepth); }
    { auto in = good_inputs(); in.projectionValid = false;
      CHECK(gate(in) == Decision::DeclinedBadProjection); }
    { auto in = good_inputs(); in.depthEye = 0;
      CHECK(gate(in) == Decision::DeclinedEyeMismatch); }
}

// THE POINT OF THE ORDERING. Cant is a session-long property, so when it is
// present it must be what gets blamed even though other guards would also
// fire -- otherwise the log names a per-frame symptom and the permanent cause
// never appears at all.
void test_cant_outranks_every_other_guard()
{
    GateInputs in{};
    in.eyesCanted = true;
    // Everything else is simultaneously wrong.
    in.driveIdle = true;
    in.appliedEyeValid = false;
    in.haveDepth = false;
    in.projectionValid = false;
    in.fullSeparationM = 0.0f;
    in.appliedEye = 0;
    in.depthEye = 1;
    CHECK(gate(in) == Decision::DeclinedCantedEyes);
}

// The mismatch test is last because it is only meaningful once both an applied
// eye and a depth capture exist. Checked earlier, a missing capture's -1
// sentinel would be reported as a mismatch -- a different fault, and one that
// would send you looking at the wrong subsystem.
void test_missing_capture_is_not_reported_as_a_mismatch()
{
    { auto in = good_inputs(); in.haveDepth = false; in.depthEye = -1;
      CHECK(gate(in) == Decision::DeclinedNoDepth); }
    { auto in = good_inputs(); in.appliedEyeValid = false; in.appliedEye = -1;
      CHECK(gate(in) == Decision::DeclinedNoAppliedEye); }
}

void test_separation_band()
{
    { auto in = good_inputs(); in.fullSeparationM = 0.0f;
      CHECK(gate(in) == Decision::DeclinedBadProjection); }
    { auto in = good_inputs(); in.fullSeparationM = 0.004f;   // below the band
      CHECK(gate(in) == Decision::DeclinedBadProjection); }
    { auto in = good_inputs(); in.fullSeparationM = 0.20f;    // above the band
      CHECK(gate(in) == Decision::DeclinedBadProjection); }
    { auto in = good_inputs(); in.fullSeparationM = 0.062f;   // a real IPD
      CHECK(gate(in) == Decision::Warped); }
}

void test_warp_outcome()
{
    CHECK(warp_outcome(false, false) == Decision::DeclinedWarpFailed);
    CHECK(warp_outcome(false, true)  == Decision::DeclinedWarpFailed);
    CHECK(warp_outcome(true,  false) == Decision::Warped);
    CHECK(warp_outcome(true,  true)  == Decision::WarpedPreHud);
}

void test_every_decision_has_distinct_text()
{
    for (size_t i = 0; i < (size_t)Decision::Count; ++i) {
        const char* n = decision_name((Decision)i);
        const char* t = decision_tag((Decision)i);
        CHECK(n != nullptr && n[0] != '\0');
        CHECK(t != nullptr && t[0] != '\0');
        // A name that fell through to the default would silently make two
        // different outcomes indistinguishable in the log.
        CHECK(std::string_view(n) != "(unknown)");
        CHECK(std::string_view(t) != "?");
    }
}

// The camera sat at +offset; the synthesized eye sits at -offset. Sign follows
// from that, and nothing else.
void test_eye_sign_follows_the_baked_offset()
{
    CHECK(near_eq(eye_sign(+0.031f, +1.0f), +1.0f));
    CHECK(near_eq(eye_sign(-0.031f, +1.0f), -1.0f));
    // The empirical constant flips both together, never one of them.
    CHECK(near_eq(eye_sign(+0.031f, -1.0f), -1.0f));
    CHECK(near_eq(eye_sign(-0.031f, -1.0f), +1.0f));
    // Exactly zero is treated as the positive side rather than falling into an
    // unhandled third case.
    CHECK(near_eq(eye_sign(0.0f, +1.0f), +1.0f));
}

void test_full_separation_is_twice_the_offset_either_way()
{
    CHECK(near_eq(full_separation_m(+0.031f), 0.062f));
    CHECK(near_eq(full_separation_m(-0.031f), 0.062f));
    CHECK(near_eq(full_separation_m(0.0f), 0.0f));
}

// Reverse-Z on this build: near = 1, far = 0, A ~= 0, B = 0.1 (the near plane).
void test_view_z_is_reverse_z()
{
    constexpr float A = 0.0f, B = 0.1f;
    // depth 1.0 (nearest) -> the near plane itself.
    CHECK(near_eq(view_z(A, B, 1.0f), 0.1f));
    // Halving the depth value doubles the view distance.
    CHECK(near_eq(view_z(A, B, 0.5f), 0.2f));
    CHECK(near_eq(view_z(A, B, 0.01f), 10.0f));
    // depth == A would divide by zero; the epsilon floor makes it huge and
    // finite rather than inf, which is what keeps the disparity bounded.
    CHECK(std::isfinite(view_z(A, B, 0.0f)));
}

void test_disparity_falls_off_with_distance()
{
    constexpr float A = 0.0f, B = 0.1f, sep = 0.062f, f = 987.2f;
    const float near_d = disparity_px(sep, f, A, B, 1.0f);    // z = 0.1 m
    const float mid_d  = disparity_px(sep, f, A, B, 0.1f);    // z = 1.0 m
    const float far_d  = disparity_px(sep, f, A, B, 0.001f);  // z = 100 m
    CHECK(near_d > mid_d);
    CHECK(mid_d > far_d);
    // z = 1 m: 0.062 * 987.2 / 1.0
    CHECK(near_eq(mid_d, 61.2064f, 0.01f));
    // Far geometry still produces a real, sub-pixel-ish shift rather than zero.
    CHECK(far_d > 0.0f);
}

// THE TDR GUARD. A degenerate projection must not be able to produce an
// unbounded scatter span.
void test_disparity_is_always_bounded_and_nan_safe()
{
    constexpr float qnan = std::numeric_limits<float>::quiet_NaN();
    constexpr float inf  = std::numeric_limits<float>::infinity();

    // A collapsed near plane is the exact failure the 2026-08-16 dump caught.
    CHECK(disparity_px(0.062f, 987.2f, 0.0f, 1.0e-9f, 1.0f) <= kMaxDisparityPx);
    // Every degenerate input still lands in [0, kMaxDisparityPx].
    const float cases[] = {qnan, inf, -inf, 0.0f, 1.0f, -1.0f, 1.0e9f};
    for (float d : cases) {
        for (float b : cases) {
            const float v = disparity_px(0.062f, 987.2f, 0.0f, b, d);
            CHECK(v >= 0.0f);
            CHECK(v <= kMaxDisparityPx);
            CHECK(!std::isnan(v));
        }
    }
}

void test_projection_plausibility()
{
    // The measured triple for this build.
    CHECK(projection_plausible(-2.9e-5f, 0.1f, 0.73454f));
    // Near plane at zero -- this is what collapsed z_view and turned the
    // synthesized eye into a rigid 512 px translation.
    CHECK(!projection_plausible(0.0f, 0.0f, 0.73454f));
    CHECK(!projection_plausible(0.0f, 1.0e-6f, 0.73454f));
    CHECK(!projection_plausible(std::numeric_limits<float>::quiet_NaN(), 0.1f, 0.73454f));
    CHECK(!projection_plausible(0.0f, std::numeric_limits<float>::infinity(), 0.73454f));
    CHECK(!projection_plausible(0.0f, 0.1f, 0.0f));     // zero focal ratio
    CHECK(!projection_plausible(0.0f, 0.1f, 100.0f));   // absurd focal ratio
    CHECK(!projection_plausible(50.0f, 0.1f, 0.73454f));// absurd depth row A
}

void test_projection_reuse_expiry()
{
    CHECK(!projection_reuse_expired(0));
    CHECK(!projection_reuse_expired(1));
    CHECK(!projection_reuse_expired(kMaxProjectionReusePresents));
    CHECK(projection_reuse_expired(kMaxProjectionReusePresents + 1));
    // A transient blip must survive; a sustained failure must not.
    CHECK(!projection_reuse_expired(2, 8));
    CHECK(projection_reuse_expired(9, 8));
}

void test_warp_params_usable()
{
    CHECK(warp_params_usable(0.062f, 987.2f, 0.0f, 0.1f));
    CHECK(!warp_params_usable(0.062f, 987.2f, 0.0f, 0.0f));      // collapsed B
    CHECK(!warp_params_usable(0.0f,   987.2f, 0.0f, 0.1f));      // no separation
    CHECK(!warp_params_usable(1.5f,   987.2f, 0.0f, 0.1f));      // absurd separation
    CHECK(!warp_params_usable(0.062f, 0.0f,   0.0f, 0.1f));      // no focal length
    CHECK(!warp_params_usable(0.062f, 1.0e7f, 0.0f, 0.1f));      // absurd focal length
    CHECK(!warp_params_usable(0.062f, 987.2f,
                              std::numeric_limits<float>::quiet_NaN(), 0.1f));
}

// Both the live read at Present and the snapshot frozen beside a depth capture
// go through this, so the two cannot drift. Built from a known view/proj pair
// and checked against the values that produced them.
void test_derive_projection_round_trips()
{
    // A camera at (3, 1, -4) with a 30 deg yaw, as a rigid row-major view.
    const float c = std::cos(0.5236f), sn = std::sin(0.5236f);
    const float eye[3] = {3.0f, 1.0f, -4.0f};
    float view[16] = {
        c,    0.0f, sn,   0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        -sn,  0.0f, c,    0.0f,
        0.0f, 0.0f, 0.0f, 1.0f };
    // Translation column = -R * eye, so the view actually places the camera.
    for (int r = 0; r < 3; ++r)
        view[r * 4 + 3] = -(view[r * 4 + 0] * eye[0] +
                            view[r * 4 + 1] * eye[1] +
                            view[r * 4 + 2] * eye[2]);

    // Reverse-Z projection: z_ndc = A + B/z_view, with A ~= 0 and B = near.
    const float wantA = -2.9e-5f, wantB = 0.1f, wantP00 = 0.73454f, wantP11 = 1.30f;
    const float proj[16] = {
        wantP00, 0.0f,    0.0f,  0.0f,
        0.0f,    wantP11, 0.0f,  0.0f,
        0.0f,    0.0f,    wantA, wantB,
        0.0f,    0.0f,    1.0f,  0.0f };

    float viewProj[16] = {};
    for (int r = 0; r < 4; ++r)
        for (int col = 0; col < 4; ++col) {
            float t = 0.0f;
            for (int k = 0; k < 4; ++k) t += proj[r * 4 + k] * view[k * 4 + col];
            viewProj[r * 4 + col] = t;
        }

    float a = 0.0f, b = 0.0f, p00 = 0.0f;
    CHECK(derive_projection(view, viewProj, a, b, p00));
    CHECK(near_eq(a, wantA, 1.0e-5f));
    CHECK(near_eq(b, wantB, 1.0e-5f));
    CHECK(near_eq(p00, wantP00, 1.0e-5f));

    // And the recovered triple must be one the rest of the pipeline accepts.
    CHECK(projection_plausible(a, b, p00));
}

// A collapsed near plane is the failure that turned the synthesized eye into a
// rigid 512 px translation, so it is rejected at the point of derivation rather
// than being allowed to propagate as a plausible-looking number.
void test_derive_projection_rejects_a_collapsed_near_plane()
{
    float view[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    float viewProj[16] = {};   // all zero -> b == 0
    float a = 1.0f, b = 1.0f, p00 = 1.0f;
    CHECK(!derive_projection(view, viewProj, a, b, p00));
    CHECK(!projection_plausible(a, b, p00));

    CHECK(!derive_projection(nullptr, viewProj, a, b, p00));
    CHECK(!derive_projection(view, nullptr, a, b, p00));
}

// The stale eye is not always the partner of the rendered one, and assuming it
// was is what made the main menu's bushes jitter: on screens with no camera
// build the applied-eye record freezes while the AER parity keeps advancing, so
// the two disagree every other frame and the reprojection displaced by a full
// IPD on half of them.
void test_stale_eye_lateral()
{
    const float sep = 0.062f;

    // Normal case: warping the partner of the eye just rendered.
    CHECK(near_eq(stale_eye_lateral(0, 1, sep), sep));
    CHECK(near_eq(stale_eye_lateral(1, 0, sep), sep));

    // THE MENU CASE. The retained frame belongs to the SAME eye being warped,
    // so there is no inter-eye offset to apply -- only the camera's own motion
    // through the world separates them, and the reprojection handles that from
    // the matrices. Displacing here is what produced the alternating IPD shift.
    CHECK(near_eq(stale_eye_lateral(0, 0, sep), 0.0f));
    CHECK(near_eq(stale_eye_lateral(1, 1, sep), 0.0f));

    // A frozen or absent applied-eye record reads as -1. It matches neither
    // eye, so it is treated as the partner case -- which is the pre-existing
    // behaviour and no worse than it was.
    CHECK(near_eq(stale_eye_lateral(0, -1, sep), sep));
    CHECK(near_eq(stale_eye_lateral(1, -1, sep), sep));

    // Scales with the separation rather than baking one in.
    CHECK(near_eq(stale_eye_lateral(0, 1, 0.030f), 0.030f));
    CHECK(near_eq(stale_eye_lateral(0, 0, 0.030f), 0.0f));
}

// Every guard on the 6-DoF model, each provably load-bearing on its own. The
// two new ones are facts read off the applied-eye record rather than inferred
// from which screen we think we are on -- see sixdof_model_applies().
// The DIBR shift is depth-weighted for the same reason the 6-DoF reprojection
// is, so an applied-eye record it cannot trust fails it the same way: an
// oscillation that alternates with the parity and scales with local disparity.
void test_gate_refuses_an_untrustworthy_applied_eye()
{
    { auto in = good_inputs(); in.appliedEyeFresh = false;
      CHECK(gate(in) == Decision::DeclinedStaleAppliedEye); }
    { auto in = good_inputs(); in.appliedEyeIsCameraMove = false;
      CHECK(gate(in) == Decision::DeclinedEyeNotCameraMove); }
    { auto in = good_inputs(); in.appliedEyeMapSign = true;
      CHECK(gate(in) == Decision::DeclinedMapEyeSign); }

    // Both guards are about the SAME record, so neither is meaningful before it
    // exists -- "no record at all" must still be blamed on the record's absence.
    { auto in = good_inputs();
      in.appliedEyeValid = false;
      in.appliedEyeFresh = false;
      in.appliedEyeIsCameraMove = false;
      CHECK(gate(in) == Decision::DeclinedNoAppliedEye); }

    // And a record we cannot trust outranks a missing depth capture: there is
    // no point asking about depth for a shift we would not perform anyway.
    { auto in = good_inputs(); in.appliedEyeFresh = false; in.haveDepth = false;
      CHECK(gate(in) == Decision::DeclinedStaleAppliedEye); }

    // Defaults are FAIL-CLOSED: a caller that fills nothing gets a decline.
    { GateInputs in; in.appliedEyeValid = true;
      CHECK(is_decline(gate(in))); }
}

void test_mask_marking()
{
    // rigid_mask_marks(dibrShift, usesMotion, fieldsArriving)
    // The rigid path is running, so it needs its mask.
    CHECK(rigid_mask_marks(false, false, false));
    // Fields arriving replace it...
    CHECK(!rigid_mask_marks(false, true, true));
    // ...and only fields actually arriving: TAA off, or anything else that stops
    // them, must bring the mask back.
    CHECK(rigid_mask_marks(false, true, false));
    // A stale flag from before the warp type changed does not stop it.
    CHECK(rigid_mask_marks(false, false, true));
    // DIBR shift's hole fill keeps it either way.
    CHECK(rigid_mask_marks(true, true, true));

    // mirror_mask_marks(dibrShift, motionMeasured)
    CHECK(mirror_mask_marks(true, false));
    CHECK(mirror_mask_marks(false, true));
    // The motion-vector warp with the game's TAA off: nothing reads it.
    CHECK(!mirror_mask_marks(false, false));
}

void test_stale_eye_one_build_behind()
{
    // Gameplay: the latest build is the one on screen, so nothing changes.
    CHECK(near_eq(shown_eye_offset(1, 1, 0.031f), 0.031f));
    CHECK(near_eq(shown_eye_offset(0, 0, -0.031f), -0.031f));

    // THE MAP. The image on screen was built for eye 0, and the latest build,
    // already made for the next frame, is eye 1 at +31 mm. Eye 0 sat at -31 mm.
    CHECK(near_eq(shown_eye_offset(0, 1, 0.031f), -0.031f));

    // Why it matters. The eye being warped is the partner of the one on screen,
    // eye 1, and that is also the latest build's eye. Compared against the latest
    // build it looks like the rendered eye and gets no separation at all;
    // compared against the eye actually on screen it gets all of it.
    CHECK(near_eq(stale_eye_lateral(/*stale=*/1, /*latest=*/1, 0.062f), 0.0f));
    CHECK(near_eq(stale_eye_lateral(/*stale=*/1, /*shown=*/0, 0.062f), 0.062f));
}

void test_sixdof_model_applies()
{
    // Everything right.
    CHECK(sixdof_model_applies(true, true, true, true, false));

    // Each guard alone is enough to refuse.
    CHECK(!sixdof_model_applies(false, true, true, true, false));  // not 6dof
    CHECK(!sixdof_model_applies(true, false, true, true, false));  // no record
    CHECK(!sixdof_model_applies(true, true, false, true, false));  // stale
    CHECK(!sixdof_model_applies(true, true, true, false, false));  // proj shift
    CHECK(!sixdof_model_applies(true, true, true, true, true));    // map sign

    // A RENDER BAKED WITH THE OPPOSITE EYE SIGN, as a level fly-in was when the
    // flip was in force: the synthesized eye came out at -1.1x the true disparity.
    CHECK(!sixdof_model_applies(/*uses6dof=*/true, /*eyeValid=*/true, /*eyeFresh=*/true,
                                /*eyeIsCameraMove=*/true, /*eyeMapSign=*/true));

    // A PROJECTION SHEAR: a fresh record, but the offset was depth-independent.
    CHECK(!sixdof_model_applies(true, true, true, false, false));
}

// --- camera-rigid geometry ---------------------------------------------------

// A view matrix for a camera at world `p` with orientation `yawRad` about Y.
// Row-major, [R | -R*p], which is the layout every matrix in the header uses.
void make_view(float yawRad, const float p[3], float* out)
{
    const float c = std::cos(yawRad), s = std::sin(yawRad);
    // Rows are the camera's world-space right / up / forward axes.
    const float R[3][3] = {{  c, 0.0f,   -s},
                           {0.0f, 1.0f, 0.0f},
                           {  s, 0.0f,    c}};
    for (int i = 0; i < 16; ++i) out[i] = 0.0f;
    out[15] = 1.0f;
    for (int r = 0; r < 3; ++r) {
        for (int col = 0; col < 3; ++col) out[r * 4 + col] = R[r][col];
        out[r * 4 + 3] = -(R[r][0] * p[0] + R[r][1] * p[1] + R[r][2] * p[2]);
    }
}

void test_camera_position_round_trips()
{
    const float want[3] = {270.0f, 19.8f, 425.0f};   // a real gameplay eye
    float view[16], got[3];
    make_view(0.7f, want, view);
    camera_position(view, got);
    for (int i = 0; i < 3; ++i) CHECK(near_eq(got[i], want[i], 1.0e-2f));

    // Identity view: camera at the origin, which is also the camera-relative
    // case -- if the engine ever hands us those, the rigid branch must come out
    // as a no-op rather than as garbage.
    float ident[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    camera_position(ident, got);
    for (int i = 0; i < 3; ++i) CHECK(near_eq(got[i], 0.0f));
}

void test_camera_translation_delta()
{
    const float a[3] = {0.0f, 0.0f, 0.0f};
    const float b[3] = {0.0f, 0.0f, 0.08f};   // one present at 30 km/h
    float va[16], vb[16];
    make_view(0.3f, a, va);
    make_view(0.9f, b, vb);   // rotated as well: only the TRANSLATION counts
    CHECK(near_eq(camera_translation_delta(vb, va), 0.08f, 1.0e-3f));
    CHECK(near_eq(camera_translation_delta(va, va), 0.0f));

    // The signal that says the correction is pointed at the wrong term.
    float i1[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    float i2[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    CHECK(near_eq(camera_translation_delta(i1, i2), 0.0f));
}

// THE PROPERTY THE WHOLE FIX RESTS ON: a point rigid with the camera projects
// to the same place under the rigid view as it did under the old view, however
// far the camera travelled.
void test_rigid_view_cancels_camera_translation()
{
    const float pOld[3] = {10.0f, 2.0f, 5.0f};
    const float travel[3] = {0.03f, 0.0f, 0.08f};
    const float pNew[3] = {pOld[0] + travel[0], pOld[1] + travel[1],
                           pOld[2] + travel[2]};

    float oldView[16], newView[16], rigid[16];
    make_view(0.4f, pOld, oldView);
    make_view(0.4f, pNew, newView);          // same orientation, moved
    rigid_view_at_old_position(newView, oldView, rigid);

    // A dashboard point 0.7 m ahead, rigid with the camera: it travels with it.
    const float xOld[4] = {10.5f, 2.1f, 5.6f, 1.0f};
    const float xNew[4] = {xOld[0] + travel[0], xOld[1] + travel[1],
                           xOld[2] + travel[2], 1.0f};

    auto apply = [](const float* m, const float* v, float* out) {
        for (int r = 0; r < 4; ++r)
            out[r] = m[r*4+0]*v[0] + m[r*4+1]*v[1] + m[r*4+2]*v[2] + m[r*4+3]*v[3];
    };
    float underOld[4], underRigid[4], underFull[4];
    apply(oldView, xOld, underOld);       // where it was, in the retained frame
    apply(rigid,   xOld, underRigid);     // where the rigid branch puts it
    apply(newView, xOld, underFull);      // where the full transform puts it

    // Rigid branch: unchanged in view space, which is the truth for the cab.
    for (int i = 0; i < 3; ++i) CHECK(near_eq(underRigid[i], underOld[i], 1.0e-4f));

    // ...and the full transform is what was wrecking it. 0.08 m against a 0.7 m
    // standoff is an 11% error, which at 1344 px of half-width is ~150 px.
    CHECK(!near_eq(underFull[2], underOld[2], 1.0e-3f));

    // The rigid view really does see the MOVED point from the MOVED camera the
    // same way -- the cancellation, stated directly.
    float movedUnderNew[4];
    apply(newView, xNew, movedUnderNew);
    for (int i = 0; i < 3; ++i) CHECK(near_eq(movedUnderNew[i], underOld[i], 1.0e-4f));
}

// Rotation must SURVIVE the translation being removed: dropping it too would
// undo the head-look parallax the rotation warp is there to provide.
void test_rigid_view_keeps_the_new_orientation()
{
    const float p[3] = {4.0f, 1.0f, 9.0f};
    float oldView[16], newView[16], rigid[16];
    make_view(0.2f, p, oldView);
    make_view(0.6f, p, newView);          // turned in place, no travel
    rigid_view_at_old_position(newView, oldView, rigid);

    // No translation to remove, so the rigid view IS the new view.
    for (int i = 0; i < 16; ++i) CHECK(near_eq(rigid[i], newView[i], 1.0e-4f));

    // And the 3x3 always matches the new view, travel or not.
    const float pMoved[3] = {p[0], p[1], p[2] + 0.08f};
    float movedView[16];
    make_view(0.6f, pMoved, movedView);
    rigid_view_at_old_position(movedView, oldView, rigid);
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c)
            CHECK(near_eq(rigid[r*4+c], movedView[r*4+c], 1.0e-4f));
}

// A camera-relative engine would hand us views with no translation at all. The
// rigid branch must then be an exact no-op, so the gate cannot make anything
// worse on a build where it has nothing to correct.
void test_rigid_view_is_a_noop_without_translation()
{
    const float origin[3] = {0.0f, 0.0f, 0.0f};
    float oldView[16], newView[16], rigid[16];
    make_view(0.2f, origin, oldView);
    make_view(0.6f, origin, newView);
    rigid_view_at_old_position(newView, oldView, rigid);
    for (int i = 0; i < 16; ++i) CHECK(near_eq(rigid[i], newView[i], 1.0e-5f));
}



// The synthesized eye must be declared at the separation the WARP used, along
// the runtime's true inter-pupillary axis -- not at the runtime's own eye
// position, which is a baseline the image was never built with whenever the
// camera hook scaled the offset.
void test_rebase_synth_eye()
{
    EyePose rendered;                     // left eye at the origin, identity
    rendered.position[0] = 0.0f;
    EyePose other;                        // right eye 64 mm along +X
    other.position[0] = 0.064f;

    EyePose synth;
    CHECK(rebase_synth_eye(rendered, other, 0.064f, synth));
    CHECK(near_eq(synth.position[0], 0.064f));
    CHECK(near_eq(synth.position[1], 0.0f));
    CHECK(near_eq(synth.position[2], 0.0f));

    // A baked separation SMALLER than the runtime's: direction preserved,
    // magnitude taken from what was baked.
    CHECK(rebase_synth_eye(rendered, other, 0.032f, synth));
    CHECK(near_eq(synth.position[0], 0.032f));

    // ...and larger.
    CHECK(rebase_synth_eye(rendered, other, 0.100f, synth));
    CHECK(near_eq(synth.position[0], 0.100f));

    // Direction follows the captured pair, so the mirror case lands the other
    // way without any sign convention of its own.
    EyePose leftOfRendered;
    leftOfRendered.position[0] = -0.064f;
    CHECK(rebase_synth_eye(rendered, leftOfRendered, 0.064f, synth));
    CHECK(near_eq(synth.position[0], -0.064f));

    // Off-axis pairs keep the true axis rather than snapping to one.
    EyePose diagonal;
    diagonal.position[0] = 0.048f;
    diagonal.position[1] = 0.064f;      // length 0.08
    CHECK(rebase_synth_eye(rendered, diagonal, 0.08f, synth));
    CHECK(near_eq(synth.position[0], 0.048f));
    CHECK(near_eq(synth.position[1], 0.064f));

    // Both eyes inherit the rendered orientation -- exact here, because a
    // canted headset has already been refused by gate().
    rendered.orientation[1] = 0.3826834f;   // 45 deg about Y
    rendered.orientation[3] = 0.9238795f;
    CHECK(rebase_synth_eye(rendered, other, 0.064f, synth));
    for (int i = 0; i < 4; ++i)
        CHECK(near_eq(synth.orientation[i], rendered.orientation[i]));
}

// A degenerate pair must be refused, so the caller submits the runtime poses
// unchanged instead of inventing geometry.
void test_rebase_synth_eye_refuses_degenerate_input()
{
    EyePose rendered, other, synth;
    other.position[0] = 0.064f;

    CHECK(!rebase_synth_eye(rendered, other, 0.0f, synth));     // no separation
    CHECK(!rebase_synth_eye(rendered, other, 0.004f, synth));   // below the band
    CHECK(!rebase_synth_eye(rendered, other, 0.20f, synth));    // above the band
    CHECK(!rebase_synth_eye(rendered, other,
                            std::numeric_limits<float>::quiet_NaN(), synth));

    // Coincident eyes: no axis to place the synthesized one along.
    EyePose coincident;
    CHECK(!rebase_synth_eye(rendered, coincident, 0.064f, synth));

    // An implausible runtime pair is not a headset geometry we can reason about.
    EyePose absurd;
    absurd.position[0] = 5.0f;
    CHECK(!rebase_synth_eye(rendered, absurd, 0.064f, synth));
}

// Measures starvation directly. The garage alternates parity perfectly well,
// and a camera-idle timer forced mono there -- turning a stable stereo pair
// into a shared 90 Hz oscillation.
void test_mono_screen_tracks_starvation_not_idleness()
{
    CHECK(!mono_screen(0, 1));            // healthy alternation
    CHECK(!mono_screen(0, 3));            // at the limit, still fine
    CHECK(mono_screen(0, 4));             // eye 1 has starved
    CHECK(mono_screen(4, 0));             // eye 0 has starved
    CHECK(mono_screen(9, 9));             // nothing is rendering
    CHECK(!mono_screen(0, 5, 8));         // a looser bound tolerates more
}

}  // namespace

int main()
{
    test_gate_passes_when_everything_is_right();
    test_each_guard_is_reported_on_its_own();
    test_cant_outranks_every_other_guard();
    test_missing_capture_is_not_reported_as_a_mismatch();
    test_separation_band();
    test_warp_outcome();
    test_every_decision_has_distinct_text();
    test_eye_sign_follows_the_baked_offset();
    test_full_separation_is_twice_the_offset_either_way();
    test_view_z_is_reverse_z();
    test_disparity_falls_off_with_distance();
    test_disparity_is_always_bounded_and_nan_safe();
    test_projection_plausibility();
    test_projection_reuse_expiry();
    test_warp_params_usable();
    test_stale_eye_lateral();
    test_sixdof_model_applies();
    test_mask_marking();
    test_stale_eye_one_build_behind();
    test_gate_refuses_an_untrustworthy_applied_eye();
    test_camera_position_round_trips();
    test_camera_translation_delta();
    test_rigid_view_cancels_camera_translation();
    test_rigid_view_keeps_the_new_orientation();
    test_rigid_view_is_a_noop_without_translation();
    test_rebase_synth_eye();
    test_rebase_synth_eye_refuses_degenerate_input();
    test_derive_projection_round_trips();
    test_derive_projection_rejects_a_collapsed_near_plane();
    test_mono_screen_tracks_starvation_not_idleness();

    if (g_failures == 0) {
        std::printf("dibr_policy_tests: %d checks passed\n", g_checks);
        return 0;
    }
    std::printf("dibr_policy_tests: %d of %d checks FAILED\n", g_failures, g_checks);
    return 1;
}

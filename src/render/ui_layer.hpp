#pragma once
#include <d3d11.h>
#include <cstdint>

// The frame's UI, captured on its own so it can be shown as a QUAD LAYER in
// the headset instead of being rendered into the eye images.
//
// WHY IT LEFT THE RENDER. Screen-space UI drawn into a stereo pair is stuck at
// infinity, keystones with any per-eye cant, and -- under DIBR shift -- sits over scene
// depth, so reprojecting the finished backbuffer drags it sideways and leaves a
// hole behind it. All three problems are the same problem: a 2D overlay has no
// place in an image that describes a 3D frustum. A composition layer is where
// the runtime expects flat content to go, and once it lives there the
// compositor owns its placement: correct in both eyes by construction, at a
// distance and size we choose, optionally pinned in the world.
//
// So the seven known UI pixel shaders (shader_cull.h's kCullUi) are REDIRECTED
// here -- drawn into this transparent target INSTEAD of the game's backbuffer,
// not in addition to it -- and xr_mirror.cpp submits the result as its own
// quad. What used to be an extra draw is now the only draw.
//
// Two consequences of that move, both deliberate:
//   * DIBR shift no longer needs a pre-HUD copy of the backbuffer at all: with the UI
//     gone from the render, the finished frame IS the pre-HUD frame.
//   * The viewport shrink that used to resize the HUD in place is gone too --
//     the quad's angular size does that job now, and does it without touching
//     any of the game's render state.
//
// A pixel difference between the finished and pre-HUD frames was tried and
// rejected before this: semi-transparent UI does not survive a subtraction, and
// the result looked wrong wherever the HUD was blended rather than opaque.
//
// PREMULTIPLIED. The draws are re-issued with SrcBlendAlpha=ONE so that alpha
// accumulates correctly against a transparent target rather than being squared
// the way ordinary SrcAlpha blending would. The result is a premultiplied
// layer, which is exactly what an XrCompositionLayerQuad expects when
// XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT is not set. Only the alpha is
// ours: the colour blend and the colour write mask stay the game's, so a
// Scaleform mask (colour off, stencil only) stays invisible and an additive
// element stays additive.
//
// SCALEFORM MASKS RUN AGAINST A STENCIL OF THE LAYER'S OWN. The game's UI is
// Scaleform GFx, which clips a masked element by drawing the mask shape into the
// stencil and testing the element against it. With no stencil bound the element
// drew whole: the HUD's damage rings (hud_lib.gfx vehicleModuleBar, two masked
// half rings each) read as full circles above half damage and as exact half
// circles below it. The game's own stencil state is kept, on our buffer, with
// the depth test off -- the depth buffer bound at that point describes the 3D
// frame, not the UI.
//
// AS LARGE AS THE IMAGE SHOWN, not as the game renders. With an upscaler the
// game's canvas is smaller than the eye images, and the scene is upscaled to
// them -- but not this layer, which goes to the compositor on its own. At the
// canvas size the HUD was the one thing left at the render resolution, stretched
// over its plane. It is vector art, so the draws are simply rasterised larger:
// the viewport and the scissor are scaled for each one and put back after it.
// Text comes out of Scaleform's glyph cache, made for the canvas, and gains only
// what a larger target gives a glyph drawn from it.
//
// THE CANVAS ONLY. A UI draw into any other target -- Scaleform's offscreen
// passes for filters and cached bitmaps -- is left where it was going, so the
// texture it fills is there when the composite onto the canvas reads it.
namespace uilayer {

// True once the target exists and the feature is on. Everything -- the
// redirect included -- is inert otherwise, which is the fallback that matters:
// with no layer to draw into, the UI simply renders into the frame the way it
// always did.
bool active();

// Whether anything was actually captured since the last clear(). Lets the
// submission skip the quad entirely on a frame that drew no UI, rather than
// paying for a blit and a layer to show nothing.
bool drew_this_frame();

// Size of the capture target (layerW x layerH of update()). False when inactive.
bool size(uint32_t& w, uint32_t& h);

// Bound state saved across a capture draw. The redirect records into the
// game's own command list, so it has to leave the context exactly as it found
// it -- the same rule mirror_mask.hpp follows, and for the same reason.
struct Saved {
    ID3D11RenderTargetView*  rtv[8] = {};
    UINT                     rtvCount = 0;
    ID3D11DepthStencilView*  dsv = nullptr;
    ID3D11BlendState*        blend = nullptr;
    float                    blendFactor[4] = {};
    UINT                     sampleMask = 0;
    ID3D11DepthStencilState* dss = nullptr;
    UINT                     stencilRef = 0;
    bool                     stencil = false;   // ran against the layer's stencil
    D3D11_VIEWPORT           viewport[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    D3D11_RECT               scissor[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    UINT                     viewportCount = 0;
    UINT                     scissorCount = 0;
    bool                     scaled = false;    // viewport and scissor were changed
    bool                     valid = false;
};

// What begin_capture() made of a draw.
enum Capture {
    kNotCaptured = 0,   // issue it as it was: the layer is down, or the draw is
                        // going to a target other than the canvas
    kCaptured,          // drawn into the layer INSTEAD of the game's target
    kCapturedMask,      // a mask (stencil only, no colour): drawn into the
                        // layer's stencil, and the caller issues it to the
                        // game's target as well, where it draws no colour and
                        // keeps the game's stencil right for anything masked
                        // that is still drawn there
};

// `masksOnly`: capture the draw only if it is a mask -- for the UI shaders
// whose visible draws stay in the render (ui_hook.cpp's kUiCopyExclude).
// end_capture() goes with every capture, and only with one.
Capture begin_capture(ID3D11DeviceContext* ctx, Saved& saved, bool masksOnly);
void    end_capture(ID3D11DeviceContext* ctx, Saved& saved);

// Clears the layer and its stencil for the next frame. Call from Present AFTER
// the quad has been built from it. Also writes the periodic "ui layer:" line.
void clear(ID3D11DeviceContext* ctx);

// The captured UI, or null. Two views of one texture: srv() reads the values
// the game's UI shaders wrote (gamma-encoded, exactly as they would have landed
// in the backbuffer), srv_srgb() decodes them to linear on read. Which one a
// copy wants is decided by the format it is copying INTO -- see
// build_ui_quad_layer(), and the note at the texture's creation.
ID3D11ShaderResourceView* srv();
ID3D11ShaderResourceView* srv_srgb();

// `wanted` is the whole gate: xr_mirror.cpp decides whether a quad can be
// shown at all (session running, HUD not hidden, swapchain healthy), and the
// capture follows that answer exactly. Releasing the target when it goes false
// is what puts the UI back into the render. canvasW x canvasH is what the game
// draws its UI into, layerW x layerH what it is captured at.
void update(ID3D11Device* dev, uint32_t canvasW, uint32_t canvasH,
            uint32_t layerW, uint32_t layerH, bool wanted);
void shutdown();

} // namespace uilayer

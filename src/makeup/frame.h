#pragma once
// frame.h — everything one frame of makeup needs besides pixels: the uniform
// blocks the shaders read, the filtered mesh, and the liner, lip and lash
// geometry. No GPU calls: a backend uploads these arrays and runs the passes
// listed in docs/MAKEUP.md.
#include "arkit_face.h"
#include "look.h"
#include <cstddef>
#include <vector>

namespace makeup {

struct Vec4 { float x = 0.f, y = 0.f, z = 0.f, w = 0.f; };

constexpr int kStrokePts = 24;     // upper lash line and wing
constexpr int kLowerPts = 12;      // lower lash line, waterline
constexpr int kLipSide = kLipPts;      // points per lip edge, corner to corner

// std140: only vec4 and mat4, so the C++ and GLSL layouts cannot drift.
// Mirrored by `Frame` in shaders/makeup/common.glsl, member for member.
// Colors are linear RGB; pixel positions have the top row first.
struct FrameUniforms {
    float mvp[16];
    float mv[16];
    Vec4 target;                   // w, h, 1/w, 1/h
    Vec4 scale;                    // px per mm, amount, min(amount, 1), split x in px
    Vec4 ref;                      // the skin colors are authored on, its luma
    Vec4 light_dir;                // view space, toward the light; w gain
    Vec4 lens;                     // x softness of a drawn hair, y sigma of this photo's sharp edges, px;
                                   // z how far the mean colors move to this picture's, 0..1
    Vec4 down;                     // xy one mm toward the chin in px; w overlay on
    Vec4 base;                     // coverage, even, smooth, lift
    Vec4 base2;                    // concealer, brighten, finish
    Vec4 contour, bronzer, blush, freckle;     // color, amount
    Vec4 opacity;                  // of those four
    Vec4 highlight;                // color, amount
    Vec4 highlight2;               // roughness, sheen
    Vec4 shadow[kShadowZones];     // color, amount
    Vec4 shadow_fx[kShadowZones];  // sheen, sparkle, flake size mm, opacity
    Vec4 brow;                     // color, fill
    Vec4 brow2;                    // tint, reach mm, 1 when the brows were found
    Vec4 ink;                      // color, amount
    Vec4 ink2;                     // smudge, lower amount
    Vec4 water;                    // waterline color, amount
    Vec4 lip;                      // color, cover
    Vec4 lip_liner;                // color, amount
    Vec4 lip_center;               // color, ombre
    Vec4 lip2;                     // blur, overline mm, liner mm, shine
    Vec4 lip3;                     // roughness, match, smooth, finish 0 matte 1 satin 2 gloss
    Vec4 lip_box;                  // px bounds of the mouth, padded
    Vec4 lip_nrm;                  // the mouth's facing, view space
    Vec4 lash;                     // color
    Vec4 stroke[2][kStrokePts];    // x, y, half width (px), opacity
    Vec4 lower[2][kLowerPts];
    Vec4 waterline[2][kLowerPts];
    Vec4 brow_line[2][kBrowPts];   // x, y, half height (px)
    Vec4 lip_outer[2 * kLipSide];  // closed: upper edge right → left, lower edge back; z how much
                                   // product holds there, w mm along the lip
    Vec4 lip_inner[2 * kLipSide];
};
static_assert(sizeof(FrameUniforms) % 16 == 0, "std140");

// Per fullscreen or mesh pass; mirrored by `Pass`.
struct PassUniforms {
    Vec4 target;                   // 1/w, 1/h of the pass's own target; xy step of a blur
    Vec4 blur;                     // luminance range (0 = plain Gaussian), source level
};

// Screen geometry: eye and lip quads, lash ribbons. Triangle list.
struct FlatVertex {
    float clip[4];
    float a[4];                    // quads: x = eye index
                                   // lashes: side px, core half-width px, opacity, lightness
};

struct FrameTarget {
    int  w = 0, h = 0;
    bool y_down = false;           // clip-space y grows downward in memory (GL render to texture)
};

// Builds one frame at a time; keeps the temporal filter of the wearer's mesh.
class FrameBuilder {
public:
    struct Range { int first = 0, count = 0; };   // vertices in `flat`

    void build(const ARKitFace3D& face, const Look& look, const RenderOptions& opt, FrameTarget target);

    FrameUniforms u{};
    float pos[ARKIT_NPTS][3];      // anchor space, m
    float nrm[ARKIT_NPTS][3];
    std::vector<FlatVertex> flat;
    Range eyes, lashes, lips;      // draw in this order; count 0 = nothing to draw
    // Pixel sizes of the blur passes: sigma of the skin blur at half
    // resolution and of the wide one at an eighth.
    float skin_sigma_px = 1.f, wide_sigma_px = 1.f;

private:
    float mean_follow(double t) const;
    void filter(float (*v)[3], double t);
    float flt_[ARKIT_NPTS][3], vel_[ARKIT_NPTS][3];
    double last_ = -1.0;
};

}  // namespace makeup

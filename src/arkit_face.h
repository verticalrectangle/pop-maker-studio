#pragma once
// ARKit face slot (iOS TrueDepth front camera). The Swift capture submits one
// ARFrame's full face state — model-space mesh, transform chain, eye
// transforms, blendshapes, light estimate — through pms_submit_arkit_face_3d;
// arkit_eyes.cpp moves the mesh's eye rims onto the eyelids measured on that
// frame's pixels and finds the lips and brows there; the makeup renderer
// (src/makeup) draws ARKit's mesh with ARKit's own camera.
#include <cmath>
#include "generated/arkit_face_mesh.h"  // ARKIT_NPTS, ARKIT_NTRI, k_arkit_uv/tris

static constexpr int ARKIT_NBLEND = 52;

// ARFrame.lightEstimate. Face tracking delivers an ARDirectionalLightEstimate
// (primary light + 2nd-order spherical harmonics); `directional` is false when
// only the ambient terms are available.
struct ARKitLight {
    bool  directional = false;
    float dir[3] = {0.f, 0.f, -1.f};  // world space; the direction light travels
    float intensity = 0.f;            // primary light, lumens
    float sh[27] = {};                // ARKit sphericalHarmonicsCoefficients
    float ambient = 1000.f;           // lumens (1000 = neutral)
    float kelvin = 6500.f;            // ambient color temperature
};

// ARKit topology: the eye-hole rims. Eye 0 is the person's RIGHT eye (x < 0
// in anchor space), eye 1 the left. Upper rims run outer → inner corner along
// the upper lid, lower rims outer → inner along the lower lid; the corners are
// shared.
inline constexpr int kArkitUpper[2][12] = {
    {1101, 1100, 1099, 1098, 1097, 1096, 1095, 1094, 1093, 1092, 1091, 1090},
    {1069, 1070, 1071, 1072, 1073, 1074, 1075, 1076, 1077, 1078, 1079, 1080}};
inline constexpr int kArkitLower[2][14] = {
    {1101, 1102, 1103, 1104, 1105, 1106, 1107, 1108, 1085, 1086, 1087, 1088, 1089, 1090},
    {1069, 1068, 1067, 1066, 1065, 1064, 1063, 1062, 1061, 1084, 1083, 1082, 1081, 1080}};

// The mouth opening's rim, person's right corner → left.
inline constexpr int kArkitMouthUpper[17] = {393, 250, 251, 252, 253, 254, 255, 256, 24, 691, 690, 689, 688, 687, 686, 685, 823};
inline constexpr int kArkitMouthLower[21] = {393, 249, 404, 305, 248, 247, 275, 290, 274, 265, 25,
                                             700, 709, 725, 710, 682, 683, 740, 834, 684, 823};

// Per-frame eye state; eye index as above.
struct ARKitEyes {
    bool  have_xform = false;      // ARFaceAnchor eye transforms were submitted
    float xform[2][16] = {};       // anchor space, column-major; origin = eyeball center
    bool  measured = false;        // lids were measured on this frame's pixels
    float lid2d[2][2][9][2] = {};  // detected lids [eye][upper, lower] outer → inner, frame px
    float weight[2] = {0.f, 0.f};  // how far the measurement moved each eye's rims (0..1)
    float det_ms = 0.f;            // crop + inference wall time
};

// The wearer's lips and brows on this frame, from the same landmark run as the
// eyelids: anchor space (m), filtered over time, ready to be drawn with the
// frame's own matrices. Every line runs from the person's right to their left.
constexpr int kLipPts = 20, kBrowPts = 5;
// The mouth bends around the teeth: how far (rad) it faces outward at anchor x (m).
inline float lip_turn(float x) { return std::fmax(-0.8f, std::fmin(x / 0.025f * 0.6f, 0.8f)); }

// Millimetres along the mouth, read off ARKit's own seam: `x` are its points'
// places along the line between the corners (px), `mm` their distance along it.
// The depth under a single pixel is too rough for that once the head turns.
struct MouthRuler {
    float x[17], mm[17];
    void set(int i, float at, const float a[3], const float b[3]) {   // point i, and the one before
        x[i] = i ? std::fmax(at, x[i - 1] + 1e-3f) : at;
        mm[i] = i ? mm[i - 1] + 1e3f * std::sqrt((a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1])
                                                 + (a[2] - b[2]) * (a[2] - b[2])) : 0.f;
    }
    // Straight on past ARKit's corners. Where the far cheek hides the seam behind
    // itself a pixel is worth at most twice the average.
    float at(float px) const {
        const float most = 2.f * mm[16] / std::fmax(x[16] - x[0], 1e-3f);
        auto scale = [&](int a, int b) { return std::fmin((mm[b] - mm[a]) / std::fmax(x[b] - x[a], 1e-3f), most); };
        if (px <= x[0]) return (px - x[0]) * scale(0, 4);
        float sum = 0.f;
        int i = 0;
        for (; i < 16 && x[i + 1] < px; ++i) sum += (x[i + 1] - x[i]) * scale(i, i + 1);
        return i < 16 ? sum + (px - x[i]) * scale(i, i + 1) : sum + (px - x[16]) * scale(12, 16);
    }
};
// Where column j lies between the corners of the mouth, 0..1: twice as close
// together at the corners, where the lips change fastest.
inline float lip_column(int j) {
    const float t = (float)j / (float)(kLipPts - 1);
    return t - 0.33f * std::sin(6.2831853f * t) / 6.2831853f;
}
struct ARKitLips {
    bool  measured = false;
    // [upper, lower]; point j of all four lines lies in the same column across
    // the mouth, columns closer together toward the corners.
    float outer[2][kLipPts][3] = {};   // vermilion border; corners shared
    float inner[2][kLipPts][3] = {};   // where the lips meet the mouth opening
    float ms = 0.f;                    // wall time of the measurement
};
// How far (mm) a lip border may sit from the seam `d` mm in from the corner of
// the mouth. Vermilion thins to nothing there: the lower lip hugs the seam for
// the last centimetre, the upper one leaves it in a flat wedge. An open mouth
// (`open` mm at its widest) pulls the lower lip round the corner.
inline float lip_reach_mm(bool upper, float d, float open) {
    return upper ? 0.2f + 0.33f * d + 0.012f * d * d
                 : 0.15f + 0.12f * d + 0.05f * d * d + 0.55f * std::fmin(std::fmax(open - 0.4f, 0.f), 2.f) * std::fmin(d, 8.f);
}
struct ARKitBrows {
    bool  measured = false;
    float line[2][2][kBrowPts][3] = {};  // [person's right, left][upper, lower edge]
};

struct ARKitFace3D {
    bool  valid = false;
    bool  has_blend = false;
    double t = 0.0;               // the ARFrame's timestamp (camera host time, s)
    float verts[ARKIT_NPTS][3];   // face-anchor model space (meters); eye rims corrected
    float model[16];              // anchor transform (column-major)
    float view[16];               // camera view matrix (portrait)
    float proj[16];               // projection for the portrait viewport
    float blend[ARKIT_NBLEND];    // MediaPipe blendshape order (_neutral = 0)
    ARKitLight light;
    ARKitEyes eyes;
    ARKitLips lips;
    ARKitBrows brows;
    float blur_px = 0.f;          // how soft the sharpest edges of the face are on this
                                  // frame (Gaussian sigma, px); 0 = not measured
    int   w = 0, h = 0;           // viewport the projection targets
};

// Eyeball center of eye `e` in anchor space: the eye transform's origin. ARKit
// places it at the eyeball pivot — fixed in the head to 0.05 mm across frames,
// rotating with gaze, its lid rims ~15 mm out. Without transforms: 12.9 mm
// behind and 1.4 mm above the rims' centroid, where the pivot sits on real
// ARKit meshes (three captures, both eyes).
inline void arkit_eye_center(const ARKitFace3D& f, int e, float out[3]) {
    if (f.eyes.have_xform) {
        out[0] = f.eyes.xform[e][12]; out[1] = f.eyes.xform[e][13]; out[2] = f.eyes.xform[e][14];
        return;
    }
    float c[3] = {0.f, 0.f, 0.f};
    for (int k = 0; k < 12; ++k)
        for (int a = 0; a < 3; ++a) c[a] += f.verts[kArkitUpper[e][k]][a];
    for (int k = 1; k < 13; ++k)
        for (int a = 0; a < 3; ++a) c[a] += f.verts[kArkitLower[e][k]][a];
    for (int a = 0; a < 3; ++a) out[a] = c[a] / 24.f;
    out[1] += 0.0014f;
    out[2] -= 0.0129f;
}

// Staleness guard: pms_submit_camera_frame notes each frame's host time and
// the face carries its own; arkit_face3d_take returns false when the newest
// camera frame is >0.15 s past the face — a stalled anchor stream (fast
// motion, tracking loss) must never keep painting frozen geometry onto fresh
// video.
void arkit_face_note_camera_time(double host_time);
void arkit_face3d_submit(const ARKitFace3D* f);   // null / !valid clears
bool arkit_face3d_take(ARKitFace3D* out);         // false when empty or stale

// Debug overlay for the makeup renderer (the "face_overlay" IPC command):
// draws the mesh as a UV checker plus the live lash-line polylines — on-device
// alignment QA.
extern bool g_face_overlay;
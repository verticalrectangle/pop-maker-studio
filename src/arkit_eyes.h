#pragma once
// arkit_eyes — the real eyelids, measured on every ARKit frame.
//
// ARKit's eye-hole rims are the lash lines only with the eyes wide open. With
// the lids lowered (looking down at the phone, the usual selfie pose) the
// upper rim rides ~2 mm onto the lid over the iris and sits inside the eye
// toward the outer corner, the lower rim sits inside the eye opening, a
// closed eye's corners sit 3–4 mm below ARKit's open almond, and ARKit's
// blink value stays near 0 through all of it.
//
// So the eyelids are measured on the frame's own pixels: MediaPipe's face
// landmark model (models/face/face_landmarks_v2.onnx, bundled for the script
// API) runs on a 256² roll-normalized crop placed from ARKit's projected mesh,
// synchronously, while the face is submitted. Each rim vertex moves only
// across the eye: in the eye's 2D frame (x along ARKit's corner-to-corner
// axis) it keeps its x and takes the detected lid's height there; the corners
// go to the detected corners, sliding at most 3 mm along the eye. It moves
// within the image plane at its own depth, one-euro filtered, capped at 4 mm,
// weighted by how squarely the eye faces the camera. The lid skin around the
// rims follows on a smooth geodesic falloff. Every consumer of the mesh —
// liner, lashes, eyeshadow, skin smoothing, occlusion — then sees the real
// eye, with no eye-specific corrections downstream.
//
// The net in turn draws a half-closed upper lid too high, where ARKit has it
// right; there the dark line under the lid's edge picks between the two.
//
// The same landmark run locates the lips and brows, which ARKit's mesh only
// approximates: its mouth loops sit up to a few millimetres off the wearer's
// vermilion border. The lips are then fitted to the pixels column by column:
// the seam is the dark line between them, the border is where lip color turns
// into skin, and near the corners a border keeps to lip_reach_mm.
#include "arkit_face.h"
#include <cstdint>

struct ArkitPixels {               // CPU view of the face's frame, 8-bit sRGB
    const uint8_t* data = nullptr;
    int w = 0, h = 0;              // must equal the face's viewport (f->w, f->h)
    int stride = 0;                // bytes per row
    int bpp = 4;                   // 4 = BGRA (RGBA with `rgba`), 3 = RGB
    bool rgba = false;
};

// Measure the lids on `px` (the frame `f` was tracked on), move f->verts' eye
// rims and the lid skin around them onto the real lids, and record the
// measurement in f->eyes; fill f->lips and f->brows. Leaves f->verts as ARKit's without the model, a
// confident face, or recent makeup use. One caller thread (the face submit).
void arkit_eyes_update(ARKitFace3D* f, const ArkitPixels& px);

// The makeup renderer calls this with the camera time of every frame it draws
// a look on. Frames are measured only while makeup was drawn within the last
// half second, so a plain camera costs nothing.
void arkit_eyes_note_used(double t);

// Auto: measure while makeup is in use (the app). Always: tools without a
// renderer. Off: synthetic heads with no real face to measure.
enum class ArkitEyesMode { Auto, Always, Off };
void arkit_eyes_set_mode(ArkitEyesMode mode);

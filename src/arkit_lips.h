#pragma once
// arkit_lips — the wearer's lips, followed on every ARKit frame.
//
// The border of the lips is a line on the skin. It is estimated once and
// carried, not found again on every frame:
//
//   · Around both borders the picture is unrolled along the mesh's own lines
//     into a strip: columns along the lip, rows square to it, in millimetres.
//   · The strip of this frame is laid onto the one of the last frame. What is
//     left over is how far the skin moved against ARKit's mesh, which jitters
//     by a pixel at rest and is millimetres off in turns and expressions; it is
//     smooth along a lip, so a handful of numbers describe it. The border moves
//     with it.
//   · The strips, laid onto each other like that, are averaged over about half
//     a second. The border is found on the average, by color: lip is redder and
//     less yellow than the skin beside it, on every skin. The line drawn drifts
//     there slowly, so no single frame can shake it.
//   · When the skin jumped farther than one frame can follow, the average finds
//     its place again.
//
// The opening of the mouth is no line on the skin. It is measured on every
// frame between the borders (dark, or as gray as teeth) and only calmed.
//
// A first frame, a still picture, a face that was lost or changed: the border
// is what this one picture says, and the averaging starts over.
#include "arkit_eyes.h"

namespace arkit { struct Cam; }

constexpr int kMpLipPts = 11;
struct LipLandmarks { float p[2][2][kMpLipPts][2]; };   // [outer, inner][upper, lower], px, the
                                                        // person's right to left
class LipTracker {
public:
    static constexpr int kCols = 37, kRows = 57;        // along a lip; −6..8 mm across its border
    static constexpr int kAcross = 41;                  // columns from corner to corner

    // Fills f->lips from this frame. `f` still holds ARKit's own mesh.
    void update(ARKitFace3D* f, const ArkitPixels& px, const arkit::Cam& cam, const LipLandmarks& net, float dt);
    void reset() { started_ = false; }

private:
    struct Cell { float red, luma; };
    using Strip = Cell[kCols][kRows];
    struct Side {                                       // one lip
        float off[kCols], slide[kCols];                 // skin against the mesh: mm outward, columns along
        float shift, stretch;                           // what `slide` is made of
        float border[kCols];                            // the border, mm outward from there
        float drawn[kCols][2];                          // where that was on the last frame, px
        float net[kCols];                               // where the landmarks have it, averaged
        float seen[kCols];                              // seconds of evidence in the average
        Strip mean, last;
    };
    struct Frame;
    struct Mouth;

    void start(const Frame& fr, int l);
    void follow(const Frame& fr, int l, float dt);
    float find_border(Side& s, const float* from, int l, float* found) const;
    float corner_height(const Frame& fr, const Mouth& m, int e) const;
    void opening(const Frame& fr, Mouth& m) const;

    bool started_ = false;
    Side side_[2];
    float corner_[2][2] = {}, corner_seen_[2] = {};     // mm from the mesh's corners, right and left
    float lip_[2][kAcross] = {}, lip_speed_[2][kAcross] = {};   // height of each lip, mm, along the mouth
    float rest_[kAcross] = {};                          // the upper one's while the mouth was last shut
};

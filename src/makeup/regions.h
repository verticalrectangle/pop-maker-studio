#pragma once
// regions.h — where each product goes: soft coverage masks painted on the
// canonical ARKit head in millimetres and stored in ARKit UV space, so they
// ride the mesh. Baked on the CPU whenever a look's placement changes; every
// layer re-bakes only when a value it reads changed.
#include "arkit_face.h"
#include "look.h"
#include <cstdint>
#include <vector>

namespace makeup {

// ── The canonical head ───────────────────────────────────────────────────────
struct HeadTopology {
    // Mouth loops of the mesh, corner to corner (person's right → left):
    // [0] the mouth opening, [1] the canonical vermilion border.
    std::vector<int> upper_lip[2], lower_lip[2];
    std::vector<int> outline;              // the mesh's outer boundary, closed
};
const HeadTopology& head_topology();

// Where blush sits on the person's left cheek: a soft ellipse, axes a (outward)
// and b in mm, turned by `angle` degrees toward the temple.
struct BlushPatch { float x, y, a, b, angle, nose; };
BlushPatch blush_patch(const Look& look);
// The hollow under the left cheekbone that contour follows, ear to mouth corner.
struct ContourLine { float x0, y0, x1, y1; };
ContourLine contour_line(const Look& look);

// ── Masks ────────────────────────────────────────────────────────────────────
class Regions {
public:
    enum Atlas { kSkin, kLids, kGlow, kFreckles, kAtlases };
    //   kSkin  base, concealer, contour, blush
    //   kLids  lid, crease, outer corner, lower lid
    //   kGlow  inner corner, highlight, bronzer, skin that catches light
    // Square, sized by the sharpest thing in them: 1 mm per texel on the
    // cheeks, 0.35 mm around the eyes, 0.25 mm for freckles. RGBA8; freckles R8.
    static constexpr int size(Atlas a) { return a == kFreckles ? 1024 : a == kLids ? 512 : 256; }

    Regions();
    // Re-bakes what `look` changed. Bit (1 << Atlas) set = that atlas changed;
    // the first call returns every bit.
    unsigned bake(const Look& look);
    const uint8_t* pixels(Atlas a) const { return px_[a].data(); }

private:
    template <class F> void paint(Atlas atlas, int channel, const std::vector<int>& where, F coverage);
    bool changed(int layer, std::initializer_list<float> key);
    void bake_freckles(const Look& look);

    std::vector<uint8_t> px_[kAtlases];
    std::vector<std::vector<float>> keys_;
    bool first_ = true;
};

}  // namespace makeup

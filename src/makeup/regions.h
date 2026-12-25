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

// ── Masks ────────────────────────────────────────────────────────────────────
class Regions {
public:
    static constexpr int kSize = 512;          // RGBA8 atlases, ~0.45 mm per texel
    static constexpr int kFreckleSize = 1024;  // R8
    // RGBA channels per atlas.
    enum Atlas { kSkin, kLids, kGlow, kFreckles, kAtlases };
    //   kSkin  base, concealer, contour, blush
    //   kLids  lid, crease, outer corner, lower lid
    //   kGlow  inner corner, highlight, bronzer, skin that catches light

    Regions();
    // Re-bakes what `look` changed. Bit (1 << Atlas) set = that atlas changed;
    // the first call returns every bit.
    unsigned bake(const Look& look);
    const uint8_t* pixels(Atlas a) const { return px_[a].data(); }

private:
    template <class F> void paint(int atlas, int channel, const std::vector<int>& where, F coverage);
    bool changed(int layer, std::initializer_list<float> key);
    void bake_freckles(const Look& look);

    std::vector<uint8_t> px_[kAtlases];
    std::vector<std::vector<float>> keys_;
    bool first_ = true;
};

}  // namespace makeup

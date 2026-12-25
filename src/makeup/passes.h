#pragma once
// passes.h — what both GPU backends share about the pass list in
// docs/MAKEUP.md: target sizes, the blur chain and which look is drawn.
#include "frame.h"
#include <algorithm>
#include <iterator>

namespace makeup {

// Targets are the picture's size divided by these.
constexpr int kFine = 2, kCoarse = 8;
struct TargetSize { int w, h; };
inline TargetSize scaled(int w, int h, int k) { return {std::max(w / k, 1), std::max(h / k, 1)}; }
// The mean colors: skin and lips, one pixel each, kept from frame to frame.
constexpr TargetSize kMeans{2, 1};

enum PassId { kTonePass, kPrepPass, kBlurX, kBlurY, kWideX, kWideY, kPasses };
struct PassTable { PassUniforms at[kPasses]; };

// Uniforms of the passes before the face, for a w × h picture.
inline PassTable make_passes(const FrameBuilder& f, int w, int h) {
    // A blur tap is a third of its sigma, never under half a texel.
    const float tap = std::max(f.skin_sigma_px / 3.f, 0.5f), wide = std::max(f.wide_sigma_px / 3.f, 0.5f);
    const struct { int scale; float dx, dy, range, level; } rows[] = {
        {kCoarse, 0.f, 0.f, 0.f, 0.f},    {kFine, 0.f, 0.f, 0.f, 0.f},
        {kFine, tap, 0.f, 0.14f, 0.f},    {kFine, 0.f, tap, 0.14f, 0.f},
        {kCoarse, wide, 0.f, 0.f, 2.f},   {kCoarse, 0.f, wide, 0.f, 0.f}};
    static_assert(std::size(rows) == kPasses);
    PassTable t;
    for (int i = 0; i < kPasses; ++i) {
        const auto& r = rows[i];
        const TargetSize s = scaled(w, h, r.scale);
        t.at[i].target = {1.f / (float)s.w, 1.f / (float)s.h, r.dx / (float)s.w, r.dy / (float)s.h};
        t.at[i].blur = {r.range, r.level, 0.f, 0.f};
    }
    return t;
}

// The look to draw: the snapshot's own, or `scratch` cut down to one section.
inline const Look& look_to_draw(const LookSnapshot& snap, const RenderOptions& opt, Look& scratch) {
    if (opt.solo.empty()) return snap.look;
    scratch = snap.look;
    keep_only(scratch, opt.solo);
    return scratch;
}

}  // namespace makeup

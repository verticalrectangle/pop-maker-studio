#pragma once
// look.h — a look document resolved for the renderer. Internal to src/makeup;
// clients edit documents through makeup.h.
#include "makeup.h"
#include <cstdint>
#include <memory>
#include <string>

namespace makeup {

// The skin every document color is authored on: a color says how the product
// reads there. Linear RGB of #deb7ae.
constexpr float kRefSkin[3] = {0.7304608f, 0.4735315f, 0.4232677f};
constexpr float kRefLuma = 0.2126f * kRefSkin[0] + 0.7152f * kRefSkin[1] + 0.0722f * kRefSkin[2];

struct Rgb { float r = 0.f, g = 0.f, b = 0.f; };   // linear

enum class Finish { Matte, Satin, Shimmer, Glitter };
enum class BlushShape { Apples, Draped, SunKissed, UnderEye };

struct ShadowZone {
    Rgb    color;
    float  amount = 0.f;
    float  size_mm = 0.f;      // height, reach or radius, by zone
    Finish finish = Finish::Matte;
};
enum { kLid, kCrease, kOuter, kLower, kInner, kShadowZones };

struct Look {
    struct { float coverage, even, smooth, smooth_mm, concealer, brighten, finish, lift; } base{};
    struct {
        float amount, cheek, jaw, nose, forehead, softness_mm, up_mm, angle;
        float bronzer;
        Rgb color, bronzer_color;
    } contour{};
    struct {
        float amount, size, up_mm, out_mm, angle, softness, nose, opacity;
        BlushShape shape;
        Rgb color;
    } blush{};
    struct {
        float amount, cheekbones, nose, brow_bone, cupids_bow, size, roughness, sheen;
        Rgb color;
    } highlight{};
    struct {
        float amount, blend_mm, opacity, sparkle, puff;
        ShadowZone zone[kShadowZones];
    } shadow{};
    struct {
        float amount, inner_mm, outer_mm, wing_mm, wing_angle, softness, offset_mm;
        float lower, lower_mm, waterline, inner_point_mm;
        Rgb color, waterline_color;
    } liner{};
    struct {
        float amount, length_mm, inner_ratio, density, curl, flare, wisp, clump, thickness_mm;
        float lower, lower_mm;
        Rgb color;
    } lashes{};
    struct { float amount, tint, reach_mm; Rgb color; } brows{};
    struct {
        float amount, liner, liner_mm, ombre, blur, overline_mm, shine, roughness, match, smooth;
        Finish finish;             // Matte, Satin or Shimmer (= gloss)
        Rgb color, liner_color, ombre_color;
    } lips{};
    struct { float amount, density, size_mm, spread; int pattern; Rgb color; } freckles{};
};

// ── Documents (look.cpp) ─────────────────────────────────────────────────────
// Every registered value present and in range, unknown keys dropped, v1
// documents migrated. False only when `doc` is not an object.
bool normalize(const json& doc, json& out, std::string* err);
// Strict: the first unknown key, wrong type or out-of-range value, by path.
bool validate(const json& doc, std::string* err);
Look resolve(const json& normalized);
void keep_only(Look& look, const std::string& section);   // RenderOptions::solo
void take_off(Look& look, const std::string& section);
std::vector<std::string> swatches(const json& normalized);

// ── Library (library.cpp) ────────────────────────────────────────────────────
struct LookSnapshot { uint64_t revision = 0; Look look; };
// The current state of a look, or null when there is none.
std::shared_ptr<const LookSnapshot> snapshot(const std::string& id);

}  // namespace makeup

#pragma once
// change_skin — a rough stand-in for another wearer or another room, for tools.
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

// Scales the picture's reflectance the way more (k < 0) or less (k > 0) melanin
// would, blue most, and its light by `light`. RGBA, in place.
inline void change_skin(uint8_t* rgba, size_t bytes, float k, float light) {
    const float deep[3] = {1.0f, 1.35f, 1.6f}, fair[3] = {0.25f, 0.4f, 0.45f};
    uint8_t lut[3][256];
    for (int c = 0; c < 3; ++c)
        for (int i = 0; i < 256; ++i) {
            const float s = (float)i / 255.f;
            float l = s <= 0.04045f ? s / 12.92f : std::pow((s + 0.055f) / 1.055f, 2.4f);
            l = std::min(l * light * std::exp(k * (k < 0.f ? deep : fair)[c]), 1.f);
            const float o = l <= 0.0031308f ? l * 12.92f : 1.055f * std::pow(l, 1.f / 2.4f) - 0.055f;
            lut[c][i] = (uint8_t)std::lround(std::clamp(o, 0.f, 1.f) * 255.f);
        }
    for (size_t i = 0; i < bytes; i += 4)
        for (size_t c = 0; c < 3; ++c) rgba[i + c] = lut[c][rgba[i + c]];
}

#pragma once
// Design tokens. Every colour, size and duration in the desktop UI comes from
// here; panels never write raw IM_COL32 values or pixel sizes for text.
#include <imgui.h>

namespace kit {

constexpr ImU32 hex(unsigned rgb, float alpha = 1.f) {
    return IM_COL32((rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF, (int)(alpha * 255.f + 0.5f));
}
// Same colour at a different opacity.
constexpr ImU32 fade(ImU32 c, float alpha) {
    return (c & ~IM_COL32_A_MASK) |
           ((ImU32)(((c >> IM_COL32_A_SHIFT) & 0xFF) * alpha + 0.5f) << IM_COL32_A_SHIFT);
}
ImU32 mix(ImU32 a, ImU32 b, float t);   // t = 0 gives a, 1 gives b

namespace color {
// Surfaces, back to front. Neighbouring areas differ by one step; that step is
// the separator, so panels need no border.
inline constexpr ImU32 floor       = hex(0x0A0A0C);   // window, canvas surround
inline constexpr ImU32 panel       = hex(0x121215);   // rail, library, inspector, timeline
inline constexpr ImU32 raised      = hex(0x1B1B1F);   // inputs, cards, tracks
inline constexpr ImU32 hover       = hex(0x25252A);
inline constexpr ImU32 active      = hex(0x303037);
inline constexpr ImU32 overlay     = hex(0x1A1A1E);   // menus, popovers, sheets
inline constexpr ImU32 line        = hex(0xFFFFFF, 0.07f);
inline constexpr ImU32 line_strong = hex(0xFFFFFF, 0.14f);
inline constexpr ImU32 scrim       = hex(0x000000, 0.55f);
inline constexpr ImU32 none        = 0;
// Around a picture whose colours are being judged: neutral, and light enough
// that skin does not look brighter than it is.
inline constexpr ImU32 neutral     = hex(0x3A3A3A);

inline constexpr ImU32 text        = hex(0xEDEDF1);
inline constexpr ImU32 text_2      = hex(0xA9A9B3);   // labels, secondary text
inline constexpr ImU32 text_3      = hex(0x7D7D88);   // hints, units, captions
inline constexpr ImU32 text_off    = hex(0x515159);   // disabled

// The single accent: selection, focus and the primary action. Nothing else.
inline constexpr ImU32 accent       = hex(0xB5A8FF);
inline constexpr ImU32 accent_hover = hex(0xC8BEFF);
inline constexpr ImU32 accent_press = hex(0x9C8DF0);
inline constexpr ImU32 accent_soft  = hex(0xB5A8FF, 0.15f);
inline constexpr ImU32 accent_line  = hex(0xB5A8FF, 0.60f);
inline constexpr ImU32 on_accent    = hex(0x15112A);

inline constexpr ImU32 ok     = hex(0x6BD69A);
inline constexpr ImU32 warn   = hex(0xF0B95B);
inline constexpr ImU32 danger = hex(0xFF7272);
inline constexpr ImU32 record = hex(0xFF4F58);
inline constexpr ImU32 key    = hex(0xF0C45B);        // keyframes

// Timeline clips by kind: one lightness and chroma, only the hue changes.
inline constexpr ImU32 clip_video      = hex(0x5B6EA8);
inline constexpr ImU32 clip_image      = hex(0x4F86A6);
inline constexpr ImU32 clip_audio      = hex(0x3F8F73);
inline constexpr ImU32 clip_text       = hex(0x8A6BB5);
inline constexpr ImU32 clip_lyrics     = hex(0xA8843F);
inline constexpr ImU32 clip_effect     = hex(0xA8604A);
inline constexpr ImU32 clip_shape      = hex(0xA85B86);
inline constexpr ImU32 clip_background = hex(0x6A6F7E);
inline constexpr ImU32 clip_record     = hex(0xB04A52);
}

// 4 px grid.
namespace space {
inline constexpr float xs = 4.f, s = 8.f, m = 12.f, l = 16.f, xl = 24.f, xxl = 32.f;
}

namespace radius {
inline constexpr float s = 4.f, m = 6.f, l = 10.f, full = 999.f;
}

namespace metric {
inline constexpr float row       = 28.f;   // every control and property row
inline constexpr float row_small = 24.f;
inline constexpr float row_large = 36.f;
inline constexpr float pad       = 12.f;   // panel side padding
inline constexpr float topbar    = 44.f;
inline constexpr float rail      = 68.f;
inline constexpr float header    = 40.f;   // panel title / tab strip
inline constexpr float transport = 44.f;
}

namespace motion {
inline constexpr float fast = 90.f, normal = 130.f;   // milliseconds
}

}  // namespace kit

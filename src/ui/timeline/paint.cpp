// Small drawing helpers the timeline files share.
#include "internal.h"
#include <imgui_internal.h>
#include <algorithm>
#include <cmath>
#include <cstdarg>

namespace tl {

void gradient(ImDrawList* dl, ImVec2 min, ImVec2 max, ImU32 from, ImU32 to, bool across, float r, ImDrawFlags corners) {
    if (max.x <= min.x || max.y <= min.y) return;
    const int first = dl->VtxBuffer.Size;
    dl->AddRectFilled(min, max, IM_COL32_WHITE, r, corners);
    for (int i = first; i < dl->VtxBuffer.Size; ++i) {
        ImDrawVert& p = dl->VtxBuffer[i];
        float k = across ? (p.pos.x - min.x) / (max.x - min.x) : (p.pos.y - min.y) / (max.y - min.y);
        float edge = (float)((p.col >> IM_COL32_A_SHIFT) & 0xFF) / 255.f;      // the soft rim keeps its fade
        p.col = kit::fade(kit::mix(from, to, std::clamp(k, 0.f, 1.f)), edge);
    }
}

float pill(ImDrawList* dl, ImVec2 at, std::string_view s, ImU32 bg, ImU32 fg, float align) {
    const float tw = kit::text_width(kit::Text::Micro, s), w = tw + 12.f, h = 18.f;
    const float x = kit::snap(at.x - w * align), y = kit::snap(at.y);
    dl->AddRectFilled({x, y}, {x + w, y + h}, bg, kit::radius::s);
    kit::draw_text(dl, kit::Text::Micro, {x + 6.f, y}, {x + w, y + h}, fg, s);
    return w;
}

void hatch(ImDrawList* dl, ImVec2 min, ImVec2 max, ImU32 col, float step) {
    const float h = max.y - min.y;
    dl->PushClipRect(min, max, true);
    // Lines sit on a fixed grid, so they stay put while the clip changes size.
    for (float x = std::floor((min.x - h) / step) * step; x < max.x; x += step)
        dl->AddLine({x, max.y}, {x + h, min.y}, col, 1.f);
    dl->PopClipRect();
}

void hold_ring(ImDrawList* dl, ImVec2 c, double since) {
    const float k = (float)((ImGui::GetTime() - since) / kHold);
    if (k <= 0.f || k >= 1.f) return;
    dl->AddCircleFilled(c, 13.f, kit::fade(kit::color::floor, 0.75f), 32);
    dl->AddCircle(c, 9.f, kit::color::line_strong, 32, 2.5f);
    dl->PathArcTo(c, 9.f, -IM_PI * 0.5f, -IM_PI * 0.5f + k * 2.f * IM_PI, 32);
    dl->PathStroke(kit::color::accent, 0, 2.5f);
}

void tip(const char* fmt, ...) {
    va_list a;
    va_start(a, fmt);
    ImGui::SetTooltipV(fmt, a);
    va_end(a);
}

std::string timecode(const View& v, float t) {
    const int per = (int)std::max(1.f, std::round(v.fps));
    const int f = (int)std::lround(std::max(0.f, t) * v.fps), s = f / per;
    char b[40];
    snprintf(b, sizeof b, "%d:%02d:%02d", s / 60, s % 60, f % per);
    return b;
}

ImU32 family_color(uint32_t id) {
    float r, g, b;
    ImGui::ColorConvertHSVtoRGB((float)(id * 2654435761u >> 24) / 256.f, 0.42f, 0.86f, r, g, b);
    return ImGui::ColorConvertFloat4ToU32({r, g, b, 1.f});
}

const char* prop_title(const std::string& prop) {
    static const struct { const char *prop, *title; } known[] = {
        {"pos_x", "Position X"}, {"pos_y", "Position Y"}, {"scale_x", "Width"}, {"scale_y", "Height"},
        {"rotation", "Rotation"}, {"opacity", "Opacity"}, {"volume", "Volume"}, {"pan", "Pan"}, {"speed", "Speed"},
        {"fade_in", "Fade in"}, {"fade_out", "Fade out"},
    };
    for (auto& k : known) if (prop == k.prop) return k.title;
    // Effect values are stored as fx_<effect>_<value>.
    static std::string s;
    s = prop.rfind("fx_", 0) == 0 ? prop.substr(3) : prop;
    std::replace(s.begin(), s.end(), '_', ' ');
    if (!s.empty()) s[0] = (char)toupper((unsigned char)s[0]);
    return s.c_str();
}

}  // namespace tl

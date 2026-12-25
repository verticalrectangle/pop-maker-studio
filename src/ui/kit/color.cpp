// Colour picker, swatches and the canvas eyedropper.
#include "kit_internal.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

namespace kit {

// ── Eyedropper ───────────────────────────────────────────────────────────────

static struct {
    ImGuiID owner = 0;
    bool armed = false, has = false;
    float rgb[3] = {};
} s_drop;

static void dropper_arm(ImGuiID owner) { s_drop.owner = owner; s_drop.armed = true; s_drop.has = false; }
static bool dropper_take(ImGuiID owner, float rgb[3]) {
    if (!s_drop.has || s_drop.owner != owner) return false;
    std::memcpy(rgb, s_drop.rgb, sizeof s_drop.rgb);
    s_drop.has = false;
    s_drop.owner = 0;
    return true;
}
bool dropper_active() { return s_drop.armed; }
void dropper_cancel() { s_drop.armed = s_drop.has = false; s_drop.owner = 0; }
void dropper_feed(float r, float g, float b) {
    if (!s_drop.armed) return;
    s_drop.rgb[0] = r; s_drop.rgb[1] = g; s_drop.rgb[2] = b;
    s_drop.armed = false;
    s_drop.has = true;
}
bool dropper_button(const char* id, float rgb_out[3]) {
    ImGuiID owner = ImGui::GetID(id);
    bool armed = s_drop.armed && s_drop.owner == owner;
    if (icon_button(id, ico::eyedropper, armed ? "Click the preview, Esc cancels" : "Pick from the preview",
                    {.size = metric::row_small, .icon_size = 16.f, .selected = armed})) {
        if (armed) dropper_cancel();
        else       dropper_arm(owner);
    }
    return dropper_take(owner, rgb_out);
}

// ── Picker ───────────────────────────────────────────────────────────────────

static std::vector<ImU32> s_recent;
static void remember(const float* rgb) {
    ImU32 c = ImGui::ColorConvertFloat4ToU32({rgb[0], rgb[1], rgb[2], 1.f});
    std::erase(s_recent, c);
    s_recent.insert(s_recent.begin(), c);
    if (s_recent.size() > 8) s_recent.resize(8);
}

static void checker(ImDrawList* dl, const ImRect& bb, float cell) {
    dl->AddRectFilled(bb.Min, bb.Max, ImGui::GetColorU32(hex(0x3A3A40)));
    dl->PushClipRect(bb.Min, bb.Max, true);
    for (int y = 0; y * cell < bb.GetHeight(); ++y)
        for (int x = y & 1; x * cell < bb.GetWidth(); x += 2)
            dl->AddRectFilled({bb.Min.x + x * cell, bb.Min.y + y * cell},
                              {bb.Min.x + (x + 1) * cell, bb.Min.y + (y + 1) * cell}, ImGui::GetColorU32(hex(0x5A5A62)));
    dl->PopClipRect();
}

static bool drag_area(const char* id, const ImRect& bb, ImVec2* uv) {
    ImGui::SetCursorScreenPos(bb.Min);
    ImGui::InvisibleButton(id, bb.GetSize());
    if (!ImGui::IsItemActive()) return false;
    ImVec2 m = ImGui::GetIO().MousePos;
    *uv = {ImSaturate((m.x - bb.Min.x) / bb.GetWidth()), ImSaturate((m.y - bb.Min.y) / bb.GetHeight())};
    ImGui::MarkItemEdited(ImGui::GetItemID());
    return true;
}

static void knob(ImDrawList* dl, ImVec2 c, ImU32 fill) {
    dl->AddCircleFilled(c, 7.f, hex(0x000000, 0.35f));
    dl->AddCircleFilled(c, 6.f, IM_COL32_WHITE);
    dl->AddCircleFilled(c, 4.5f, fill);
}

static ColorEvent picker_body(ImGuiID owner, float* rgb, bool alpha, float w) {
    ColorEvent ev;
    // Hue and saturation survive a trip through black or grey.
    static ImGuiID s_for = 0;
    static float s_hsv[3], s_rgb[3];
    if (s_for != owner || std::memcmp(s_rgb, rgb, sizeof s_rgb) != 0) {
        float h, s, v;
        ImGui::ColorConvertRGBtoHSV(rgb[0], rgb[1], rgb[2], h, s, v);
        if (s_for != owner || (s > 0.f && v > 0.f)) s_hsv[0] = h;
        if (s_for != owner || v > 0.f) s_hsv[1] = s;
        s_hsv[2] = v;
        s_for = owner;
    }
    auto store = [&] {
        ImGui::ColorConvertHSVtoRGB(s_hsv[0], s_hsv[1], s_hsv[2], rgb[0], rgb[1], rgb[2]);
        ev.changed = true;
    };
    auto done = [&] { if (ImGui::IsItemDeactivatedAfterEdit()) { ev.committed = true; remember(rgb); } };

    ImGui::BeginGroup();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos(), uv;

    ImRect sv(p, {p.x + w, p.y + 148.f});
    float hr, hg, hb;
    ImGui::ColorConvertHSVtoRGB(s_hsv[0], 1.f, 1.f, hr, hg, hb);
    ImU32 hue = ImGui::ColorConvertFloat4ToU32({hr, hg, hb, 1.f});
    dl->AddRectFilledMultiColor(sv.Min, sv.Max, IM_COL32_WHITE, hue, hue, IM_COL32_WHITE);
    dl->AddRectFilledMultiColor(sv.Min, sv.Max, 0, 0, IM_COL32_BLACK, IM_COL32_BLACK);
    if (drag_area("##sv", sv, &uv)) { s_hsv[1] = uv.x; s_hsv[2] = 1.f - uv.y; store(); }
    done();

    ImRect hb_({p.x, sv.Max.y + 12.f}, {p.x + w, sv.Max.y + 24.f});
    static const ImU32 wheel[7] = {hex(0xFF0000), hex(0xFFFF00), hex(0x00FF00), hex(0x00FFFF),
                                   hex(0x0000FF), hex(0xFF00FF), hex(0xFF0000)};
    for (int i = 0; i < 6; ++i)
        dl->AddRectFilledMultiColor({hb_.Min.x + w * i / 6.f, hb_.Min.y}, {hb_.Min.x + w * (i + 1) / 6.f, hb_.Max.y},
                                    wheel[i], wheel[i + 1], wheel[i + 1], wheel[i]);
    if (drag_area("##hue", hb_, &uv)) { s_hsv[0] = std::min(uv.x, 0.9999f); store(); }
    done();

    float y = hb_.Max.y + 12.f;
    ImU32 solid = ImGui::ColorConvertFloat4ToU32({rgb[0], rgb[1], rgb[2], 1.f});
    if (alpha) {
        ImRect ab({p.x, y}, {p.x + w, y + 12.f});
        checker(dl, ab, 6.f);
        dl->AddRectFilledMultiColor(ab.Min, ab.Max, fade(solid, 0.f), solid, solid, fade(solid, 0.f));
        if (drag_area("##alpha", ab, &uv)) { rgb[3] = uv.x; ev.changed = true; }
        done();
        knob(dl, {ab.Min.x + 6.f + (w - 12.f) * ImSaturate(rgb[3]), ab.GetCenter().y}, solid);
        y += 24.f;
    }
    knob(dl, {sv.Min.x + ImClamp(s_hsv[1] * w, 6.f, w - 6.f),
              sv.Min.y + ImClamp((1.f - s_hsv[2]) * sv.GetHeight(), 6.f, sv.GetHeight() - 6.f)}, solid);
    knob(dl, {hb_.Min.x + 6.f + (w - 12.f) * s_hsv[0], hb_.GetCenter().y}, hue);

    ImGui::SetCursorScreenPos({p.x, y});
    static char s_hex[8];
    static ImGuiID s_hex_edit = 0;
    if (s_hex_edit != owner)
        std::snprintf(s_hex, sizeof s_hex, "%02X%02X%02X", solid & 0xFF, (solid >> 8) & 0xFF, (solid >> 16) & 0xFF);
    ImGui::SetNextItemWidth(w - (owner ? metric::row + 6.f : 0.f));
    if (input_text("##hex", s_hex, sizeof s_hex, ImGuiInputTextFlags_CharsHexadecimal | ImGuiInputTextFlags_CharsUppercase |
                                                 ImGuiInputTextFlags_AutoSelectAll)) {
        unsigned v = 0;
        if (std::strlen(s_hex) == 6 && std::sscanf(s_hex, "%x", &v) == 1) {
            rgb[0] = ((v >> 16) & 0xFF) / 255.f; rgb[1] = ((v >> 8) & 0xFF) / 255.f; rgb[2] = (v & 0xFF) / 255.f;
            ev.changed = true;
        }
    }
    s_hex_edit = ImGui::IsItemActive() ? owner : s_hex_edit == owner ? 0 : s_hex_edit;
    done();
    if (owner) {
        ImGui::SameLine(0.f, 6.f);
        if (icon_button("##pick", ico::eyedropper, "Pick from the preview")) {
            dropper_arm(owner);
            ImGui::CloseCurrentPopup();
        }
    }
    if (!s_recent.empty()) {
        for (size_t i = 0; i < s_recent.size(); ++i) {
            if (i) ImGui::SameLine(0.f, (w - 8 * 20.f) / 7.f);
            ImGui::PushID((int)i);
            if (ImGui::InvisibleButton("##recent", {20.f, 20.f})) {
                ImVec4 c = ImGui::ColorConvertU32ToFloat4(s_recent[i]);
                rgb[0] = c.x; rgb[1] = c.y; rgb[2] = c.z;
                ev.changed = ev.committed = true;
            }
            ImRect r(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
            dl->AddRectFilled(r.Min, r.Max, s_recent[i], radius::s);
            dl->AddRect(r.Min, r.Max, ImGui::IsItemHovered() ? color::text : color::line_strong, radius::s);
            ImGui::PopID();
        }
    }
    ImGui::EndGroup();
    std::memcpy(s_rgb, rgb, sizeof s_rgb);
    return ev;
}

ColorEvent color_picker(const char* id, float* rgb, bool alpha, float width) {
    ImGui::PushID(id);
    ColorEvent e = picker_body(ImGui::GetID("picker"), rgb, alpha, width);
    ImGui::PopID();
    ImGuiID owner = 0;
    ImGui::PushID(id); owner = ImGui::GetID("picker"); ImGui::PopID();
    if (dropper_take(owner, rgb)) { remember(rgb); e.changed = e.committed = true; }
    return e;
}

static void paint_swatch(ImDrawList* dl, const ImRect& bb, const float* rgb, bool alpha, bool hot) {
    ImU32 solid = ImGui::GetColorU32(ImVec4(rgb[0], rgb[1], rgb[2], 1.f));
    if (alpha && rgb[3] < 1.f) {
        checker(dl, bb, 6.f);
        dl->AddRectFilled(bb.Min, {bb.GetCenter().x, bb.Max.y}, solid);
        dl->AddRectFilled({bb.GetCenter().x, bb.Min.y}, bb.Max, fade(solid, rgb[3]));
    } else {
        dl->AddRectFilled(bb.Min, bb.Max, solid, radius::s);
    }
    dl->AddRect(bb.Min, bb.Max, ImGui::GetColorU32(hot ? hex(0xFFFFFF, 0.5f) : hex(0xFFFFFF, 0.2f)), radius::s);
}

static ColorEvent swatch_popup(ImGuiID owner, float* rgb, bool alpha) {
    ColorEvent e;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.f, 12.f));
    if (ImGui::BeginPopup("picker")) {
        e = picker_body(owner, rgb, alpha, 216.f);
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar();
    if (dropper_take(owner, rgb)) { remember(rgb); e.changed = e.committed = true; }
    return e;
}

bool color_swatch(const char* id, float* rgb, bool alpha, float size) {
    ImGui::PushID(id);
    ImGui::BeginGroup();
    if (ImGui::InvisibleButton("##sw", {size, size})) ImGui::OpenPopup("picker");
    paint_swatch(ImGui::GetWindowDrawList(), {ImGui::GetItemRectMin(), ImGui::GetItemRectMax()}, rgb, alpha, ImGui::IsItemHovered());
    ColorEvent e = swatch_popup(ImGui::GetID("##sw"), rgb, alpha);
    // The edit happens in a popup, so report it on this item for
    // IsItemDeactivatedAfterEdit() callers.
    if (e.committed) GImGui->LastItemData.StatusFlags |= ImGuiItemStatusFlags_Edited;
    ImGui::EndGroup();
    if (e.committed)
        GImGui->LastItemData.StatusFlags |= ImGuiItemStatusFlags_Edited | ImGuiItemStatusFlags_HasDeactivated | ImGuiItemStatusFlags_Deactivated;
    ImGui::PopID();
    return e.changed;
}

ColorEvent color_field(const char* label, float* rgb, const ColorOpts& o) {
    ImGuiWindow* win = ImGui::GetCurrentWindow();
    if (win->SkipItems) return {};
    const bool alpha = o.alpha, column = o.key != Key::None || o.def;
    const float inset = pending_inset();
    prop_label(label, o.tip);
    ImGui::PushID(label);
    float w = ImGui::GetContentRegionAvail().x - (column ? 24.f : 0.f) - inset;
    if (ImGui::InvisibleButton("##field", {w, metric::row})) ImGui::OpenPopup("picker");
    ImRect bb(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
    paint_frame(win->DrawList, bb, ImGui::GetItemID(), ImGui::IsItemHovered(), ImGui::IsItemActive(), ImGui::IsPopupOpen("picker"));
    paint_swatch(win->DrawList, {bb.Min + ImVec2(4.f, 4.f), {bb.Min.x + 40.f, bb.Max.y - 4.f}}, rgb, alpha, false);
    ImU32 c = ImGui::ColorConvertFloat4ToU32({rgb[0], rgb[1], rgb[2], 1.f});
    char buf[24];
    int n = std::snprintf(buf, sizeof buf, "#%02X%02X%02X", c & 0xFF, (c >> 8) & 0xFF, (c >> 16) & 0xFF);
    if (alpha && rgb[3] < 0.995f) std::snprintf(buf + n, sizeof buf - (size_t)n, "  %d%%", (int)(rgb[3] * 100.f + 0.5f));
    draw_text(win->DrawList, Text::Num, {bb.Min.x + 48.f, bb.Min.y}, {bb.Max.x - 8.f, bb.Max.y}, color::text_2, buf);
    ColorEvent e = swatch_popup(ImGui::GetID("##field"), rgb, alpha);
    if (column) {
        const ImVec2 m = GImGui->IO.MousePos;
        const bool row_hot = ImGui::IsWindowHovered() && m.y >= bb.Min.y && m.y < bb.Max.y;
        const int n = alpha ? 4 : 3;
        const bool at_def = !o.def || std::equal(rgb, rgb + n, o.def, [](float a, float b) { return std::fabs(a - b) < 0.002f; });
        ImGui::SameLine(0.f, 4.f);
        if (o.key != Key::None || (row_hot && !at_def)) {
            const bool hit = ImGui::InvisibleButton("##col", {20.f, metric::row}), hov = ImGui::IsItemHovered();
            const ImVec2 c = (ImGui::GetItemRectMin() + ImGui::GetItemRectMax()) * 0.5f;
            if (o.key != Key::None) {
                ImU32 k = o.key == Key::Off ? (hov ? color::key : row_hot ? color::text_3 : color::text_off) : color::key;
                draw_icon(win->DrawList, ico::diamond, c, 13.f, k, o.key == Key::On);
                tip(o.key == Key::On ? "Remove keyframe" : o.key == Key::Animated ? "Add keyframe" : "Animate");
                e.key_toggle = hit;
            } else {
                draw_icon(win->DrawList, ico::arrow_counter_clockwise, c, 14.f, hov ? color::text : color::text_3);
                tip("Reset");
                if (hit) { std::copy(o.def, o.def + n, rgb); e.changed = e.committed = e.reset = true; }
            }
        } else ImGui::Dummy({20.f, metric::row});
    }
    ImGui::PopID();
    return e;
}

}  // namespace kit

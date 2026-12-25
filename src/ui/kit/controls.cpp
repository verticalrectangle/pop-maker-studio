// Buttons, choices, toggles, value rows and text entry.
#include "kit_internal.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace kit {

ImU32 mix(ImU32 a, ImU32 b, float t) {
    return ImGui::ColorConvertFloat4ToU32(
        ImLerp(ImGui::ColorConvertU32ToFloat4(a), ImGui::ColorConvertU32ToFloat4(b), ImSaturate(t)));
}

// ── Frame and animation ──────────────────────────────────────────────────────

static bool s_animating = false, s_animated_last = false;

void begin_frame() {
    s_animated_last = s_animating;
    s_animating = false;
    thumbs_begin_frame();
}
void end_frame() {
    toasts_draw();
    // Escape closes the topmost menu or picker, after everything under it has
    // seen that a popup owns the key. Sheets handle it themselves.
    ImGuiContext& g = *GImGui;
    if (g.OpenPopupStack.Size > 0 && ImGui::IsKeyPressed(ImGuiKey_Escape, false) && g.ActiveId == 0 && g.ActiveIdPreviousFrame == 0) {
        ImGuiWindow* top = g.OpenPopupStack.back().Window;
        if (top && !(top->Flags & ImGuiWindowFlags_Modal)) ImGui::ClosePopupToLevel(g.OpenPopupStack.Size - 1, true);
    }
}
void keep_awake() { s_animating = true; }
bool animating() { return s_animating || s_animated_last; }
void shutdown() { thumbs_shutdown(); }

float anim(ImGuiID id, bool on, float ms) {
    float* v = ImGui::GetStateStorage()->GetFloatRef(id ^ 0x6B697400u, on ? 1.f : 0.f);
    float target = on ? 1.f : 0.f;
    if (*v != target) {
        // The loop sleeps when idle, so the first delta after a wake is huge.
        float step = std::min(ImGui::GetIO().DeltaTime, 1.f / 30.f) * 1000.f / ms;
        *v = on ? std::min(1.f, *v + step) : std::max(0.f, *v - step);
        s_animating = true;
    }
    float t = 1.f - *v;
    return 1.f - t * t;
}

// ── Drawing helpers ──────────────────────────────────────────────────────────

void hline(ImDrawList* dl, float x0, float x1, float y, ImU32 col) {
    y = snap(y);
    dl->AddRectFilled({x0, y}, {x1, y + px()}, ImGui::GetColorU32(col));
}
void vline(ImDrawList* dl, float x, float y0, float y1, ImU32 col) {
    x = snap(x);
    dl->AddRectFilled({x, y0}, {x + px(), y1}, ImGui::GetColorU32(col));
}

void gap(float h) {
    ImGuiWindow* w = ImGui::GetCurrentWindow();
    if (w->SkipItems) return;
    w->DC.CursorPos.y += h;
    w->DC.CursorMaxPos.y = std::max(w->DC.CursorMaxPos.y, w->DC.CursorPos.y - ImGui::GetStyle().ItemSpacing.y);
}

void divider(float above, float below) {
    ImGuiWindow* w = ImGui::GetCurrentWindow();
    if (w->SkipItems) return;
    if (above > 0.f) gap(above);
    ImVec2 p = ImGui::GetCursorScreenPos();
    hline(w->DrawList, p.x, p.x + ImGui::GetContentRegionAvail().x, p.y);
    ImGui::ItemSize(ImVec2(0.f, 1.f), 0.f);
    if (below > 0.f) gap(below);
}

void spinner(ImDrawList* dl, ImVec2 c, float r, ImU32 col) {
    s_animating = true;
    float a = (float)std::fmod(ImGui::GetTime() * 5.5, IM_PI * 2.0);
    float th = std::max(1.5f, r * 0.22f);
    dl->AddCircle(c, r, ImGui::GetColorU32(fade(col, 0.22f)), 0, th);
    dl->PathArcTo(c, r, a, a + IM_PI * 0.6f, 14);
    dl->PathStroke(ImGui::GetColorU32(col), 0, th);
}

void progress(ImDrawList* dl, ImVec2 p, float w, float v, ImU32 col, float h) {
    if (w <= 0.f) return;
    float r = h * 0.5f;
    dl->AddRectFilled(p, {p.x + w, p.y + h}, ImGui::GetColorU32(hex(0xFFFFFF, 0.10f)), r);
    if (v < 0.f) {
        s_animating = true;
        float t = (float)std::fmod(ImGui::GetTime() * 0.7, 1.0), seg = w * 0.35f;
        float x = p.x - seg + (w + seg) * t;
        dl->PushClipRect(p, {p.x + w, p.y + h}, true);
        dl->AddRectFilled({x, p.y}, {x + seg, p.y + h}, ImGui::GetColorU32(col), r);
        dl->PopClipRect();
    } else if (v > 0.f) {
        dl->AddRectFilled(p, {p.x + std::max(h, w * ImSaturate(v)), p.y + h}, ImGui::GetColorU32(col), r);
    }
}

void paint_ring(ImDrawList* dl, const ImRect& bb, float rounding, ImU32 col) {
    dl->AddRect(bb.Min, bb.Max, ImGui::GetColorU32(col), rounding, 0, 1.5f);
}

void paint_frame(ImDrawList* dl, const ImRect& bb, ImGuiID id, bool hovered, bool held, bool ring, float rounding) {
    ImU32 bg = held ? color::active : mix(color::raised, color::hover, anim(id, hovered));
    dl->AddRectFilled(bb.Min, bb.Max, ImGui::GetColorU32(bg), rounding);
    if (ring) paint_ring(dl, bb, rounding);
}

// ── Buttons ──────────────────────────────────────────────────────────────────

struct Press { bool clicked, hovered, held; };

static Press press(const ImRect& bb, ImGuiID id, bool disabled = false, ImGuiButtonFlags flags = 0) {
    if (disabled) ImGui::BeginDisabled();
    Press r{};
    if (ImGui::ItemAdd(bb, id)) r.clicked = ImGui::ButtonBehavior(bb, id, &r.hovered, &r.held, flags);
    if (disabled) ImGui::EndDisabled();
    return r;
}

static const char* visible_end(const char* s) { return ImGui::FindRenderedTextEnd(s); }
static std::string_view visible(const char* s) { return {s, (size_t)(visible_end(s) - s)}; }

bool button(const char* label, const ButtonOpts& o) {
    ImGuiWindow* win = ImGui::GetCurrentWindow();
    if (win->SkipItems) return false;
    ImGuiID id = win->GetID(label);
    std::string_view text = visible(label);
    const bool big = o.height > metric::row;
    const float icon_sz = big ? 18.f : 16.f, pad = big ? 16.f : 12.f;
    float tw = text_width(Text::Label, text);
    float content = tw + (o.icon || o.busy ? icon_sz + (text.empty() ? 0.f : 6.f) : 0.f);
    float w = o.width > 0.f ? o.width : o.width < 0.f ? ImGui::GetContentRegionAvail().x : std::ceil(content + pad * 2.f);
    ImRect bb(win->DC.CursorPos, win->DC.CursorPos + ImVec2(w, o.height));
    ImGui::ItemSize(bb.GetSize(), (o.height - ImGui::GetFontSize()) * 0.5f);
    bool off = o.disabled || (GImGui->CurrentItemFlags & ImGuiItemFlags_Disabled);
    Press p = press(bb, id, o.disabled || o.busy);
    float h = anim(id, p.hovered && !off);

    ImU32 bg = 0, fg = color::text;
    switch (o.kind) {
        case Kind::Primary:
            bg = p.held ? color::accent_press : mix(color::accent, color::accent_hover, h);
            fg = color::on_accent;
            break;
        case Kind::Secondary:
            bg = p.held ? color::active : mix(hex(0x232328), hex(0x2D2D33), h);
            break;
        case Kind::Ghost:
            bg = p.held ? color::active : fade(color::hover, h);
            fg = mix(color::text_2, color::text, h);
            break;
        case Kind::Danger:
            bg = p.held ? hex(0xFF7272, 0.32f) : fade(color::danger, 0.12f + 0.10f * h);
            fg = color::danger;
            break;
    }
    if (off) {
        bg = o.kind == Kind::Ghost ? 0 : color::raised;
        fg = color::text_off;
    }
    // text_off is already the disabled look; do not dim it twice.
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, off ? 1.f : ImGui::GetStyle().Alpha);
    ImDrawList* dl = win->DrawList;
    dl->AddRectFilled(bb.Min, bb.Max, ImGui::GetColorU32(bg), radius::m);
    float room = w - 12.f, shown = std::min(content, room);
    float x = bb.Min.x + (w - shown) * 0.5f, cy = bb.GetCenter().y;
    if (o.icon || o.busy) {
        if (o.busy) spinner(dl, {x + icon_sz * 0.5f, cy}, icon_sz * 0.40f, fg);
        else        draw_icon(dl, o.icon, {x + icon_sz * 0.5f, cy}, icon_sz, fg);
        x += icon_sz + 6.f;
    }
    bool cut = draw_text(dl, Text::Label, {x, bb.Min.y}, {bb.Max.x - 6.f, bb.Max.y}, fg, text);
    ImGui::PopStyleVar();
    if (o.tip || o.shortcut) tip(o.tip ? o.tip : std::string(text).c_str(), o.shortcut);
    else if (cut) tip(std::string(text).c_str());
    return p.clicked && !o.busy;
}

bool icon_button(const char* id_str, Icon ic, const char* tip_text, const IconButtonOpts& o) {
    ImGuiWindow* win = ImGui::GetCurrentWindow();
    if (win->SkipItems) return false;
    ImGuiID id = win->GetID(id_str);
    ImRect bb(win->DC.CursorPos, win->DC.CursorPos + ImVec2(o.size, o.size));
    ImGui::ItemSize(bb.GetSize(), (o.size - ImGui::GetFontSize()) * 0.5f);
    Press p = press(bb, id, o.disabled);
    float h = anim(id, p.hovered);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * (o.disabled ? ImGui::GetStyle().DisabledAlpha : 1.f));
    ImU32 bg = o.selected ? color::accent_soft : p.held ? color::active : fade(color::hover, h);
    ImU32 fg = o.selected ? color::accent : o.col ? o.col : mix(color::text_2, color::text, h);
    win->DrawList->AddRectFilled(bb.Min, bb.Max, ImGui::GetColorU32(bg), radius::m);
    draw_icon(win->DrawList, ic, bb.GetCenter(), std::min(o.icon_size, o.size - 4.f), fg, o.fill);
    ImGui::PopStyleVar();
    if (tip_text) tip(tip_text, o.shortcut);
    return p.clicked;
}

void flow(const char* next_label, bool first, float gap) {
    if (first) return;
    float w = std::ceil(text_width(Text::Label, visible(next_label)) + 20.f);
    float right = ImGui::GetWindowPos().x + ImGui::GetContentRegionMax().x;
    if (ImGui::GetItemRectMax().x + gap + w <= right + 0.5f) ImGui::SameLine(0.f, gap);
}

bool chip(const char* label, bool selected, float width) {
    ImGuiWindow* win = ImGui::GetCurrentWindow();
    if (win->SkipItems) return false;
    ImGuiID id = win->GetID(label);
    std::string_view text = visible(label);
    float w = width > 0.f ? width : std::ceil(text_width(Text::Label, text) + 20.f);
    ImRect bb(win->DC.CursorPos, win->DC.CursorPos + ImVec2(w, metric::row_small));
    ImGui::ItemSize(bb.GetSize(), 4.f);
    Press p = press(bb, id);
    float h = anim(id, p.hovered);
    ImU32 bg = selected ? color::accent_soft : p.held ? color::active : mix(color::raised, color::hover, h);
    win->DrawList->AddRectFilled(bb.Min, bb.Max, ImGui::GetColorU32(bg), radius::m);
    if (draw_text(win->DrawList, Text::Label, {bb.Min.x + 6.f, bb.Min.y}, {bb.Max.x - 6.f, bb.Max.y},
                  selected ? color::accent : mix(color::text_2, color::text, h), text, Align::Center))
        tip(std::string(text).c_str());
    return p.clicked;
}

// ── One of several ───────────────────────────────────────────────────────────

bool segmented(const char* id_str, int* value, std::span<const Seg> items, float width) {
    ImGuiWindow* win = ImGui::GetCurrentWindow();
    if (win->SkipItems || items.empty()) return false;
    ImGui::PushID(id_str);
    float w = width > 0.f ? width : ImGui::GetContentRegionAvail().x;
    ImRect bb(win->DC.CursorPos, win->DC.CursorPos + ImVec2(w, metric::row));
    ImGui::ItemSize(bb.GetSize(), 6.f);
    ImDrawList* dl = win->DrawList;
    dl->AddRectFilled(bb.Min, bb.Max, ImGui::GetColorU32(color::raised), radius::m);
    const float cw = (w - 4.f) / (float)items.size();
    bool changed = false;
    for (int i = 0; i < (int)items.size(); ++i) {
        const Seg& s = items[(size_t)i];
        ImRect c({snap(bb.Min.x + 2.f + cw * i), bb.Min.y + 2.f}, {snap(bb.Min.x + 2.f + cw * (i + 1)), bb.Max.y - 2.f});
        Press p = press(c, ImGui::GetID(i), s.disabled);
        bool on = *value == i;
        float h = anim(ImGui::GetID(i), p.hovered);
        if (on) dl->AddRectFilled(c.Min, c.Max, ImGui::GetColorU32(color::active), radius::s);
        ImU32 fg = s.disabled ? color::text_off : on ? color::text : mix(color::text_3, color::text_2, h);
        float tw = s.label ? text_width(Text::Label, s.label) : 0.f;
        float iw = s.icon ? 16.f + (s.label ? 6.f : 0.f) : 0.f;
        // Too narrow for both: the icon wins and the label moves to the tooltip.
        bool drop = s.icon && s.label && tw + iw > cw - 8.f;
        if (drop) { tw = 0.f; iw = 16.f; }
        float x = c.Min.x + std::max(4.f, (c.GetWidth() - tw - iw) * 0.5f);
        if (s.icon) draw_icon(dl, s.icon, {x + 8.f, c.GetCenter().y}, 16.f, fg, on);
        bool cut = s.label && !drop &&
                   draw_text(dl, Text::Label, {x + iw, c.Min.y}, {c.Max.x - 2.f, c.Max.y}, fg, s.label);
        if (s.tip) tip(s.tip);
        else if (drop || cut) tip(s.label);
        if (p.clicked && !on) { *value = i; changed = true; }
    }
    ImGui::PopID();
    return changed;
}
bool segmented(const char* id, int* v, std::initializer_list<Seg> items, float w) {
    return segmented(id, v, std::span<const Seg>(items.begin(), items.size()), w);
}

bool tabs(const char* id_str, int* value, std::span<const char* const> labels) {
    ImGuiWindow* win = ImGui::GetCurrentWindow();
    if (win->SkipItems || labels.empty()) return false;
    ImGui::PushID(id_str);
    ImVec2 p0 = win->DC.CursorPos;
    float w = ImGui::GetContentRegionAvail().x, gap_w = 18.f;
    float need = -gap_w;
    for (const char* l : labels) need += text_width(Text::Label, visible(l)) + gap_w;
    if (need > w && labels.size() > 1) gap_w = std::max(8.f, gap_w - (need - w) / (float)(labels.size() - 1));
    ImGui::ItemSize(ImVec2(w, 32.f), 8.f);
    ImDrawList* dl = win->DrawList;
    float x = p0.x;
    bool changed = false;
    for (int i = 0; i < (int)labels.size(); ++i) {
        std::string_view l = visible(labels[(size_t)i]);
        float tw = std::min(text_width(Text::Label, l), std::max(0.f, p0.x + w - x));
        if (tw <= 0.f) break;
        ImRect c({x - gap_w * 0.5f, p0.y}, {x + tw + gap_w * 0.5f, p0.y + 32.f});
        Press p = press(c, ImGui::GetID(i));
        bool on = *value == i;
        ImU32 fg = on ? color::text : mix(color::text_3, color::text_2, anim(ImGui::GetID(i), p.hovered));
        if (draw_text(dl, Text::Label, {x, p0.y}, {x + tw + 1.f, p0.y + 32.f}, fg, l)) tip(std::string(l).c_str());
        float sel = anim(ImGui::GetID(i) + 1, on, motion::normal);
        if (sel > 0.f) {
            float half = tw * 0.5f * sel;
            dl->AddRectFilled({x + tw * 0.5f - half, p0.y + 30.f}, {x + tw * 0.5f + half, p0.y + 32.f},
                              ImGui::GetColorU32(color::accent), 1.f);
        }
        if (p.clicked && !on) { *value = i; changed = true; }
        x += tw + gap_w;
    }
    ImGui::PopID();
    return changed;
}

bool begin_select(const char* id, const char* preview, float width) {
    if (width > 0.f)      ImGui::SetNextItemWidth(width);
    else if (width < 0.f) ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
    ImGuiWindow* win = ImGui::GetCurrentWindow();
    if (win->SkipItems) return false;
    ImVec2 p = win->DC.CursorPos;
    float w = ImGui::CalcItemWidth();
    ImDrawList* dl = win->DrawList;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(4.f, 4.f));
    ImGui::PushStyleColor(ImGuiCol_Text, 0);   // the preview is drawn below, with an ellipsis
    bool open = ImGui::BeginCombo(id, preview, ImGuiComboFlags_NoArrowButton | ImGuiComboFlags_HeightLarge);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    ImRect bb(p, {p.x + w, p.y + metric::row});
    if (preview) draw_text(dl, Text::Label, {p.x + 10.f, bb.Min.y}, {bb.Max.x - 24.f, bb.Max.y}, color::text, preview);
    draw_icon(dl, ico::caret_down, {bb.Max.x - 14.f, bb.GetCenter().y}, 12.f, color::text_3);
    if (open) paint_ring(dl, bb, radius::m);
    return open;
}
void end_select() { ImGui::EndCombo(); }

// One row of a menu or dropdown.
static bool list_row(const char* label, Icon ic, const char* right, bool enabled, bool checked, bool danger,
                     bool reserve_icon, float min_w) {
    ImGuiWindow* win = ImGui::GetCurrentWindow();
    if (win->SkipItems) return false;
    std::string_view text = visible(label);
    float lead = reserve_icon ? 28.f : 0.f;
    float rw = right ? text_width(Text::Caption, right) + 24.f : 0.f;
    float need = 16.f + lead + text_width(Text::Label, text) + rw + (checked && !reserve_icon ? 22.f : 0.f);
    float w = std::max({ImGui::GetContentRegionAvail().x, need, min_w});
    ImVec2 p = win->DC.CursorPos;
    ImRect bb(p, {p.x + w, p.y + metric::row});
    ImGui::ItemSize(ImVec2(std::max(need, min_w), metric::row), 6.f);
    ImGuiID id = win->GetID(label);
    Press r = press(bb, id, !enabled, ImGuiButtonFlags_MouseButtonLeft | (ImGuiButtonFlags)ImGuiButtonFlags_PressedOnRelease);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * (enabled ? 1.f : ImGui::GetStyle().DisabledAlpha));
    ImDrawList* dl = win->DrawList;
    ImU32 fg = danger ? color::danger : color::text;
    if (r.hovered && enabled)
        dl->AddRectFilled(bb.Min, bb.Max, ImGui::GetColorU32(danger ? fade(color::danger, 0.14f) : hex(0xFFFFFF, 0.08f)), radius::m);
    float x = bb.Min.x + 8.f, cy = bb.GetCenter().y;
    if (reserve_icon) {
        if (checked)  draw_icon(dl, ico::check, {x + 8.f, cy}, 16.f, color::accent);
        else if (ic)  draw_icon(dl, ic, {x + 8.f, cy}, 16.f, danger ? color::danger : color::text_2);
        x += lead;
    }
    float right_x = bb.Max.x - 8.f;
    if (checked && !reserve_icon) { draw_icon(dl, ico::check, {right_x - 8.f, cy}, 16.f, color::accent); right_x -= 22.f; }
    if (right) draw_text(dl, Text::Caption, {right_x - rw, bb.Min.y}, {right_x, bb.Max.y}, color::text_3, right, Align::Right);
    if (draw_text(dl, Text::Label, {x, bb.Min.y}, {right_x - rw + 1.f, bb.Max.y}, fg, text)) tip(std::string(text).c_str());
    ImGui::PopStyleVar();
    return r.clicked && enabled;
}

bool option(const char* label, bool selected, Icon ic) {
    ImGui::PushStyleVarY(ImGuiStyleVar_ItemSpacing, 0.f);
    bool hit = list_row(label, ic, nullptr, true, selected, false, ic != 0, 0.f);
    ImGui::PopStyleVar();
    if (selected && ImGui::IsWindowAppearing()) ImGui::SetScrollHereY(0.5f);
    if (hit) ImGui::CloseCurrentPopup();
    return hit;
}

bool select(const char* id, int* value, std::span<const char* const> items, float width) {
    bool changed = false;
    const char* cur = *value >= 0 && *value < (int)items.size() ? items[(size_t)*value] : "";
    if (begin_select(id, cur, width)) {
        for (int i = 0; i < (int)items.size(); ++i)
            if (option(items[(size_t)i], i == *value) && i != *value) { *value = i; changed = true; }
        end_select();
    }
    return changed;
}

bool menu_begin(const char* id) {
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(4.f, 4.f));
    bool open = ImGui::BeginPopup(id);
    ImGui::PopStyleVar();
    if (open) ImGui::PushStyleVarY(ImGuiStyleVar_ItemSpacing, 0.f);
    return open;
}
bool menu_context(const char* id) {
    if (ImGui::IsItemHovered() && ImGui::IsMouseReleased(ImGuiMouseButton_Right)) ImGui::OpenPopup(id);
    return menu_begin(id);
}
void menu_end() { ImGui::PopStyleVar(); ImGui::EndPopup(); }
bool menu_item(Icon ic, const char* label, const char* shortcut, bool enabled, bool checked, bool danger) {
    bool hit = list_row(label, ic, shortcut, enabled, checked, danger, true, 184.f);
    if (hit) ImGui::ClosePopupsOverWindow(nullptr, false);
    return hit;
}
void menu_line() {
    ImGuiWindow* w = ImGui::GetCurrentWindow();
    ImVec2 p = w->DC.CursorPos;
    ImGui::ItemSize(ImVec2(0.f, 9.f), 0.f);
    hline(w->DrawList, p.x + 8.f, p.x + std::max(ImGui::GetContentRegionAvail().x, 0.f) - 8.f, p.y + 4.f);
}

bool submenu_begin(Icon ic, const char* label, bool enabled) {
    ImGuiWindow* win = ImGui::GetCurrentWindow();
    if (win->SkipItems) return false;
    ImVec2 p = win->DC.CursorPos;
    float w = std::max(ImGui::GetContentRegionAvail().x, 184.f);
    ImDrawList* dl = win->DrawList;
    // ImGui owns the hover-intent and placement logic; only its row paint is
    // replaced, so the native row is laid out invisibly at the kit's height.
    dl->ChannelsSplit(2);
    dl->ChannelsSetCurrent(1);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.f, metric::row - ImGui::GetFontSize()));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(4.f, 4.f));
    ImGui::PushStyleColor(ImGuiCol_Text, 0);
    ImGui::PushStyleColor(ImGuiCol_Header, 0);
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, 0);
    ImGui::PushStyleColor(ImGuiCol_HeaderActive, 0);
    ImGui::SetCursorScreenPos({p.x, p.y + (metric::row - ImGui::GetFontSize()) * 0.5f});
    bool open = ImGui::BeginMenu(label, enabled);
    bool hov = !open && ImGui::IsItemHovered();
    ImGui::PopStyleColor(4);
    ImGui::PopStyleVar(2);
    dl->ChannelsSetCurrent(0);
    ImRect bb(p, {p.x + w, p.y + metric::row});
    ImU32 alpha_text = enabled ? color::text : color::text_off;
    if (open || hov) dl->AddRectFilled(bb.Min, bb.Max, ImGui::GetColorU32(hex(0xFFFFFF, 0.08f)), radius::m);
    draw_icon(dl, ic, {p.x + 16.f, bb.GetCenter().y}, 16.f, enabled ? color::text_2 : color::text_off);
    draw_text(dl, Text::Label, {p.x + 36.f, bb.Min.y}, {bb.Max.x - 24.f, bb.Max.y}, alpha_text, visible(label));
    draw_icon(dl, ico::caret_right, {bb.Max.x - 12.f, bb.GetCenter().y}, 12.f, color::text_3);
    dl->ChannelsMerge();
    if (open) ImGui::PushStyleVarY(ImGuiStyleVar_ItemSpacing, 0.f);
    return open;
}
void submenu_end() { ImGui::PopStyleVar(); ImGui::EndMenu(); }

// ── Toggles ──────────────────────────────────────────────────────────────────

bool checkbox(const char* label, bool* v) {
    ImGuiWindow* win = ImGui::GetCurrentWindow();
    if (win->SkipItems) return false;
    ImGuiID id = win->GetID(label);
    std::string_view text = visible(label);
    float avail = std::max(ImGui::GetContentRegionAvail().x, 16.f);
    float tw = text.empty() ? 0.f : text_width(Text::Label, text) + 8.f;
    ImRect bb(win->DC.CursorPos, win->DC.CursorPos + ImVec2(std::min(16.f + tw, avail), metric::row_small));
    ImGui::ItemSize(bb.GetSize(), 4.f);
    Press p = press(bb, id);
    if (p.clicked) { *v = !*v; ImGui::MarkItemEdited(id); }
    float h = anim(id, p.hovered), on = anim(id + 1, *v);
    ImRect box({bb.Min.x, snap(bb.GetCenter().y - 8.f)}, {bb.Min.x + 16.f, snap(bb.GetCenter().y - 8.f) + 16.f});
    ImDrawList* dl = win->DrawList;
    dl->AddRectFilled(box.Min, box.Max, ImGui::GetColorU32(mix(color::raised, color::accent, on)), radius::s);
    if (on < 1.f)
        dl->AddRect(box.Min, box.Max, ImGui::GetColorU32(fade(hex(0xFFFFFF), (0.22f + 0.2f * h) * (1.f - on))), radius::s);
    if (on > 0.f) draw_icon(dl, ico::check, box.GetCenter(), 12.f, fade(color::on_accent, on));
    if (draw_text(dl, Text::Label, {box.Max.x + 8.f, bb.Min.y}, bb.Max, *v ? color::text : mix(color::text_2, color::text, h), text))
        tip(std::string(text).c_str());
    return p.clicked;
}

static void paint_switch(ImDrawList* dl, ImVec2 min, float on, float hover) {
    const float w = 30.f, h = 18.f;
    dl->AddRectFilled(min, {min.x + w, min.y + h},
                      ImGui::GetColorU32(mix(mix(color::active, hex(0x3C3C44), hover), color::accent, on)), h * 0.5f);
    float x = min.x + 9.f + on * (w - 18.f);
    dl->AddCircleFilled({x, min.y + h * 0.5f}, 6.5f, ImGui::GetColorU32(mix(color::text_2, color::on_accent, on)));
}

bool toggle(const char* label, bool* v, const char* tip_text) {
    ImGuiWindow* win = ImGui::GetCurrentWindow();
    if (win->SkipItems) return false;
    ImGuiID id = win->GetID(label);
    ImRect bb(win->DC.CursorPos, win->DC.CursorPos + ImVec2(ImGui::GetContentRegionAvail().x, metric::row));
    ImGui::ItemSize(bb.GetSize(), 6.f);
    Press p = press(bb, id);
    if (p.clicked) { *v = !*v; ImGui::MarkItemEdited(id); }
    float h = anim(id, p.hovered);
    bool cut = draw_text(win->DrawList, Text::Label, bb.Min, {bb.Max.x - 40.f, bb.Max.y},
                         mix(color::text_2, color::text, std::max(h, *v ? 1.f : 0.f)), visible(label));
    paint_switch(win->DrawList, {bb.Max.x - 30.f, snap(bb.GetCenter().y - 9.f)}, anim(id + 1, *v, motion::normal), h);
    if (tip_text) tip(tip_text);
    else if (cut) tip(std::string(visible(label)).c_str());
    return p.clicked;
}

// ── Values ───────────────────────────────────────────────────────────────────

static float s_copied = 0.f;
static bool  s_has_copied = false;

static float to_unit(float v, float lo, float hi, bool log) {
    if (hi == lo) return 0.f;
    if (log && lo > 0.f) return ImSaturate(std::log(std::max(v, lo) / lo) / std::log(hi / lo));
    return ImSaturate((v - lo) / (hi - lo));
}
static float from_unit(float u, float lo, float hi, bool log) {
    if (log && lo > 0.f) return lo * std::pow(hi / lo, ImSaturate(u));
    return lo + (hi - lo) * ImSaturate(u);
}

struct Scrub { bool changed, hovered, active; };

// Track + value field sharing one item id: the track jumps to the mouse, the
// value scrubs relative and opens for typing on a click that did not move.
static Scrub value_item(const char* idstr, ImGuiID id, const ImRect& track, const ImRect& field, float* v,
                        float lo, float hi, const char* fmt, bool log, bool integer, ImU32 tint, bool mixed = false) {
    ImGuiContext& g = *GImGui;
    ImGuiWindow* win = ImGui::GetCurrentWindow();
    ImDrawList* dl = win->DrawList;
    ImRect bb = track;
    bb.Add(field);
    static bool s_on_field = false, s_moved = false;
    static float s_start = 0.f, s_accum = 0.f;
    static ImGuiID s_open_field = 0;
    Scrub r{};

    if (ImGui::TempInputIsActive(id) || s_open_field == id) {
        ImGui::ItemAdd(bb, id, nullptr, ImGuiItemFlags_Inputable);
        r.hovered = ImGui::ItemHoverable(bb, id, 0);
        // A second click right after the one that opened the field means reset.
        if (ImGui::TempInputIsActive(id) && r.hovered && g.IO.MouseClickedCount[0] == 2) {
            ImGui::ClearActiveID();
            s_open_field = 0;
        } else {
            s_open_field = 0;
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(5.f, (field.GetHeight() - g.FontSize) * 0.5f));
            FontScope f(Text::Num);
            float a = std::min(lo, hi), b = std::max(lo, hi);
            r.changed = ImGui::TempInputScalar(field, id, idstr, ImGuiDataType_Float, v, fmt, &a, &b);
            ImGui::PopStyleVar();
            r.active = true;
            paint_ring(dl, field, radius::s);
        }
    } else {
        ImGui::ItemAdd(bb, id, nullptr, ImGuiItemFlags_Inputable);
        bool held;
        bool released = ImGui::ButtonBehavior(bb, id, &r.hovered, &held, ImGuiButtonFlags_PressedOnRelease);
        if (ImGui::IsItemActivated()) {
            s_on_field = field.Contains(g.IO.MousePos);
            s_moved = false;
            s_start = *v;
            s_accum = 0.f;
        }
        if (held) {
            r.active = true;
            float before = *v, range = hi - lo;
            if (std::fabs(g.IO.MousePos.x - g.IO.MouseClickedPos[0].x) > 3.f) s_moved = true;
            if (!s_on_field && !g.IO.KeyShift) {
                *v = from_unit((g.IO.MousePos.x - track.Min.x - 6.f) / std::max(1.f, track.GetWidth() - 12.f), lo, hi, log);
                s_start = *v;
                s_accum = 0.f;
            } else if (s_moved) {
                s_accum += g.IO.MouseDelta.x * (g.IO.KeyShift ? 0.1f : 1.f);
                if (log && lo > 0.f) *v = from_unit(to_unit(s_start, lo, hi, true) + s_accum / 240.f, lo, hi, true);
                else *v = ImClamp(s_start + s_accum * range / 240.f, std::min(lo, hi), std::max(lo, hi));
            }
            if (integer) *v = std::round(*v);
            if (*v != before) { r.changed = true; ImGui::MarkItemEdited(id); }
        }
        if (released && s_on_field && !s_moved && g.IO.MouseClickedCount[0] < 2) {
            s_open_field = id;
            s_animating = true;
        }
        if (r.hovered || held) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);

        float h = anim(id, r.hovered || held);
        dl->AddRectFilled(field.Min, field.Max, ImGui::GetColorU32(mix(color::raised, color::hover, h)), radius::s);
        char buf[48];
        if (integer) ImFormatString(buf, sizeof buf, fmt, (int)*v);
        else         ImFormatString(buf, sizeof buf, fmt, *v);
        // Rounds "-0.00" to "0.00".
        const char* shown = mixed && !held ? "Mixed" : buf[0] == '-' && !std::strpbrk(buf, "123456789") ? buf + 1 : buf;
        draw_text(dl, Text::Num, {field.Min.x + 4.f, field.Min.y}, {field.Max.x - 6.f, field.Max.y}, mixed && !held ? color::text_3 : color::text, shown, Align::Right);
    }

    if (track.GetWidth() > 20.f) {
        float cy = snap(track.GetCenter().y), x0 = track.Min.x + 6.f, x1 = track.Max.x - 6.f;
        float h = anim(id, r.hovered || r.active);
        dl->AddRectFilled({x0, cy - 1.5f}, {x1, cy + 1.5f}, ImGui::GetColorU32(hex(0xFFFFFF, 0.11f)), 1.5f);
        if (mixed && !r.active) return r;   // no single position to show
        float x = x0 + (x1 - x0) * to_unit(*v, lo, hi, log);
        // Ranges through zero fill from zero, so the sign reads at a glance.
        float o = lo < 0.f && hi > 0.f && !log ? x0 + (x1 - x0) * to_unit(0.f, lo, hi, false) : x0;
        ImU32 fill = r.active ? color::accent : tint ? tint : mix(color::text_3, color::text_2, h);
        if (std::fabs(x - o) > 0.5f)
            dl->AddRectFilled({std::min(x, o), cy - 1.5f}, {std::max(x, o), cy + 1.5f}, ImGui::GetColorU32(fill), 1.5f);
        dl->AddCircleFilled({x, cy}, 5.f + h, ImGui::GetColorU32(r.active ? color::accent : tint ? tint : mix(color::text_2, color::text, h)));
    }
    return r;
}

static constexpr float kKeyW = 22.f, kFieldW = 58.f;

static float s_inset = 0.f;
void next_prop_inset(float right) { s_inset = right; }
float pending_inset() { return s_inset; }

struct RowLayout { ImRect bb, label, track, field, key; };
static RowLayout row_layout() {
    ImGuiWindow* win = ImGui::GetCurrentWindow();
    float w = ImGui::GetContentRegionAvail().x - s_inset;
    s_inset = 0.f;
    ImVec2 p = win->DC.CursorPos;
    RowLayout l;
    l.bb = ImRect(p, {p.x + w, p.y + metric::row});
    float label_w = ImClamp(w * 0.34f, 64.f, 132.f);
    l.key   = ImRect({l.bb.Max.x - kKeyW + 2.f, p.y}, l.bb.Max);
    l.field = ImRect({l.key.Min.x - 4.f - kFieldW, p.y + 3.f}, {l.key.Min.x - 4.f, l.bb.Max.y - 3.f});
    l.track = ImRect({p.x + label_w + 2.f, p.y}, {l.field.Min.x - 4.f, l.bb.Max.y});
    if (l.track.GetWidth() < 44.f) l.track.Min.x = l.track.Max.x;   // no room: label + value only
    l.label = ImRect(p, {l.track.Min.x - 6.f, l.bb.Max.y});
    return l;
}

void prop_label(const char* label, const char* tip_text) {
    ImGuiWindow* win = ImGui::GetCurrentWindow();
    if (win->SkipItems) return;
    RowLayout l = row_layout();
    ImGui::ItemSize(ImVec2(l.label.GetWidth(), metric::row), 6.f);
    ImGui::ItemAdd(l.label, 0);
    bool cut = draw_text(win->DrawList, Text::Label, l.label.Min, l.label.Max, color::text_2, visible(label));
    if (tip_text) tip(tip_text);
    else if (cut) tip(std::string(visible(label)).c_str());
    ImGui::SameLine(0.f, 8.f);
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
}

static PropEvent prop_row(const char* label, float* v, const Prop& p, bool integer) {
    PropEvent ev;
    ImGuiWindow* win = ImGui::GetCurrentWindow();
    if (win->SkipItems) return ev;
    char idstr[96];
    ImFormatString(idstr, sizeof idstr, "##%s", p.id ? p.id : label);
    ImGuiID id = win->GetID(idstr);
    RowLayout l = row_layout();
    ImDrawList* dl = win->DrawList;

    // Hovering anywhere on the row brightens the label and shows the extras.
    bool row_hot = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem | ImGuiHoveredFlags_ChildWindows) &&
                   l.bb.Contains(GImGui->IO.MousePos);
    const float def_shown = p.def * p.scale;
    float shown = *v * p.scale;
    const bool at_default = !p.mixed && std::fabs(shown - def_shown) <= 1e-4f * std::max(1.f, std::fabs(p.max - p.min));

    ImGui::BeginGroup();
    // Label: a wide double-click and right-click target.
    ImGui::PushID(idstr);
    ImGui::ItemAdd(l.label, ImGui::GetID("label"));
    bool lab_hov, lab_held;
    ImGui::ButtonBehavior(l.label, ImGui::GetID("label"), &lab_hov, &lab_held);
    bool cut = draw_text(dl, Text::Label, l.label.Min, l.label.Max, row_hot ? color::text : color::text_2, visible(label));
    if (p.tip) tip(p.tip);
    else if (cut) tip(std::string(visible(label)).c_str());
    bool reset = lab_hov && ImGui::IsMouseDoubleClicked(0);
    ImGui::PopID();

    ImU32 tint = p.key == Key::On || p.key == Key::Animated ? color::key : 0;
    Scrub s = value_item(idstr, id, l.track, l.field, &shown, p.min, p.max, p.fmt, p.log, integer, tint, p.mixed);
    if (s.hovered && ImGui::IsMouseDoubleClicked(0)) {
        reset = true;
        if (ImGui::GetActiveID() == id) ImGui::ClearActiveID();
    }
    ev.committed = ImGui::IsItemDeactivatedAfterEdit();
    if (s.changed) { *v = shown / p.scale; ev.changed = true; }

    // Right-hand column: keyframe diamond, or reset when there is nothing to key.
    ImGui::PushID(idstr);
    if (p.key != Key::None) {
        ImGuiID kid = ImGui::GetID("key");
        Press k = press(l.key, kid);
        float h = anim(kid, k.hovered);
        ImU32 c = p.key == Key::On ? color::key : p.key == Key::Animated ? fade(color::key, 0.75f + 0.25f * h)
                  : mix(row_hot ? color::text_3 : color::text_off, color::key, h);
        draw_icon(dl, ico::diamond, l.key.GetCenter(), 13.f, c, p.key == Key::On);
        tip(p.key == Key::On ? "Remove keyframe" : p.key == Key::Animated ? "Add keyframe" : "Animate");
        ev.key_toggle = k.clicked;
        // Animated: the previous / next key arrows take the end of the label.
        if (p.key != Key::Off && row_hot) {
            ImRect a({l.label.Max.x - 32.f, l.bb.Min.y}, {l.label.Max.x - 16.f, l.bb.Max.y});
            ImRect b({l.label.Max.x - 16.f, l.bb.Min.y}, l.label.Max);
            dl->AddRectFilled({a.Min.x - 4.f, a.Min.y + 2.f}, {b.Max.x, b.Max.y - 2.f}, ImGui::GetColorU32(color::panel), radius::s);
            ImGui::SetNextItemAllowOverlap();
            Press pa = press(a, ImGui::GetID("prev"), false, ImGuiButtonFlags_AllowOverlap);
            tip("Previous keyframe");
            Press pb = press(b, ImGui::GetID("next"), false, ImGuiButtonFlags_AllowOverlap);
            tip("Next keyframe");
            draw_icon(dl, ico::caret_left, a.GetCenter(), 12.f, pa.hovered ? color::key : color::text_2);
            draw_icon(dl, ico::caret_right, b.GetCenter(), 12.f, pb.hovered ? color::key : color::text_2);
            // The label below grabs the press, so the arrows read the click themselves.
            if (ImGui::IsMouseClicked(0)) {
                ev.key_prev = a.Contains(GImGui->IO.MousePos);
                ev.key_next = b.Contains(GImGui->IO.MousePos);
                if (ev.key_prev || ev.key_next) reset = false;
            }
        }
    } else if (row_hot && !at_default) {
        Press k = press(l.key, ImGui::GetID("reset"));
        draw_icon(dl, ico::arrow_counter_clockwise, l.key.GetCenter(), 14.f, k.hovered ? color::text : color::text_3);
        tip("Reset");
        reset |= k.clicked;
    }
    if (row_hot && ImGui::IsMouseReleased(ImGuiMouseButton_Right)) ImGui::OpenPopup("menu");
    float paste = 0.f;
    bool do_paste = false;
    if (menu_begin("menu")) {
        if (menu_item(ico::arrow_counter_clockwise, "Reset", nullptr, !at_default)) reset = true;
        if (menu_item(ico::copy, "Copy value")) { s_copied = *v; s_has_copied = true; }
        if (menu_item(ico::clipboard_text, "Paste value", nullptr, s_has_copied)) { paste = s_copied; do_paste = true; }
        menu_end();
    }
    ImGui::PopID();

    // Leave the value as the last item, spanning the row.
    ImGui::SetCursorScreenPos(l.bb.Min);
    ImGui::ItemSize(l.bb.GetSize(), 6.f);
    ImGui::EndGroup();

    if (reset) { *v = p.def; ev.reset = ev.changed = ev.committed = true; }
    if (do_paste) {
        float lo = std::min(p.min, p.max) / p.scale, hi = std::max(p.min, p.max) / p.scale;
        *v = ImClamp(paste, lo, hi);
        ev.changed = ev.committed = true;
    }
    return ev;
}

PropEvent prop(const char* label, float* v, const Prop& p) { return prop_row(label, v, p, false); }

PropEvent prop_int(const char* label, int* v, int min, int max, int def, const char* fmt) {
    float f = (float)*v;
    PropEvent e = prop_row(label, &f, {.min = (float)min, .max = (float)max, .def = (float)def, .fmt = fmt}, true);
    if (e.changed) *v = (int)std::lround(f);
    return e;
}

// Three shapes: bare track + value; with a visible label, a full inspector row;
// with a visible label and an item width under 100, a small "X 12" field.
static bool slider_item(const char* id_str, float* v, float lo, float hi, const char* fmt, bool log, bool integer) {
    ImGuiWindow* win = ImGui::GetCurrentWindow();
    if (win->SkipItems) return false;
    std::string_view label = visible(id_str);
    const float item_w = ImGui::CalcItemWidth();
    char idstr[96];
    ImFormatString(idstr, sizeof idstr, "%s%s", label.empty() ? "" : "##", id_str);
    ImGuiID id = win->GetID(idstr);
    char widest[48];
    if (integer) ImFormatString(widest, sizeof widest, fmt, (int)hi);
    else         ImFormatString(widest, sizeof widest, fmt, hi);
    const float field_w = std::max(kFieldW, text_width(Text::Num, widest) + 14.f);

    if (!label.empty() && item_w >= 100.f) {
        RowLayout l = row_layout();
        ImGui::ItemSize(l.bb.GetSize(), 6.f);
        l.field.Min.x = l.field.Max.x - field_w;
        l.track.Max.x = std::max(l.track.Min.x, l.field.Min.x - 4.f);
        bool hot = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) && l.bb.Contains(GImGui->IO.MousePos);
        draw_text(win->DrawList, Text::Label, l.label.Min, l.label.Max, hot ? color::text : color::text_2, label);
        return value_item(idstr, id, l.track, l.field, v, lo, hi, fmt, log, integer, 0).changed;
    }
    ImVec2 p = win->DC.CursorPos;
    ImRect bb(p, {p.x + item_w, p.y + metric::row});
    ImGui::ItemSize(bb.GetSize(), 6.f);
    ImRect field({std::max(bb.Min.x, bb.Max.x - field_w), bb.Min.y + 3.f}, {bb.Max.x, bb.Max.y - 3.f});
    ImRect track(bb.Min, {std::max(bb.Min.x, field.Min.x - 4.f), bb.Max.y});
    if (!label.empty()) {
        field.Min.x = bb.Min.x;
        track.Max.x = track.Min.x;
        bool c = value_item(idstr, id, track, field, v, lo, hi, fmt, log, integer, 0).changed;
        if (!ImGui::TempInputIsActive(id))
            draw_text(win->DrawList, Text::Caption, {field.Min.x + 6.f, field.Min.y}, {field.Min.x + 40.f, field.Max.y}, color::text_3, label);
        return c;
    }
    return value_item(idstr, id, track, field, v, lo, hi, fmt, log, integer, 0).changed;
}
bool slider(const char* id, float* v, float lo, float hi, const char* fmt, int flags) {
    return slider_item(id, v, lo, hi, fmt, (flags & ImGuiSliderFlags_Logarithmic) != 0, false);
}
bool slider_int(const char* id, int* v, int lo, int hi, const char* fmt) {
    float f = (float)*v;
    bool c = slider_item(id, &f, (float)lo, (float)hi, fmt, false, true);
    if (c) *v = (int)std::lround(f);
    return c;
}

// ── Text entry ───────────────────────────────────────────────────────────────

static bool ringed(bool changed) {
    if (ImGui::IsItemActive()) {
        ImRect bb(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
        paint_ring(ImGui::GetWindowDrawList(), bb, radius::m);
    }
    return changed;
}
bool input_text(const char* id, char* buf, size_t n, int flags) { return ringed(ImGui::InputText(id, buf, n, flags)); }
bool input_text_hint(const char* id, const char* hint, char* buf, size_t n, int flags) {
    return ringed(ImGui::InputTextWithHint(id, hint, buf, n, flags));
}
bool input_multiline(const char* id, char* buf, size_t n, ImVec2 box, int flags) {
    return ringed(ImGui::InputTextMultiline(id, buf, n, box, flags));
}

static int grow_string(ImGuiInputTextCallbackData* d) {
    if (d->EventFlag == ImGuiInputTextFlags_CallbackResize) {
        auto* s = static_cast<std::string*>(d->UserData);
        s->resize((size_t)d->BufTextLen);
        d->Buf = s->data();
    }
    return 0;
}
bool input_text(const char* id, std::string* s, const char* hint, int flags) {
    return ringed(ImGui::InputTextWithHint(id, hint ? hint : "", s->data(), s->capacity() + 1,
                                           flags | ImGuiInputTextFlags_CallbackResize, grow_string, s));
}

bool search(const char* id, std::string* q, const char* hint, float width, bool focus) {
    ImGuiWindow* win = ImGui::GetCurrentWindow();
    if (win->SkipItems) return false;
    float w = width > 0.f ? width : ImGui::GetContentRegionAvail().x;
    ImVec2 p = win->DC.CursorPos;
    ImGui::PushID(id);
    if (focus) ImGui::SetKeyboardFocusHere();
    ImGui::SetNextItemWidth(w);
    ImGui::SetNextItemAllowOverlap();
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(30.f, ImGui::GetStyle().FramePadding.y));
    bool changed = input_text("##q", q, hint, ImGuiInputTextFlags_EscapeClearsAll);
    ImGui::PopStyleVar();
    ImGuiLastItemData item = GImGui->LastItemData;
    draw_icon(win->DrawList, ico::magnifying_glass, {p.x + 16.f, p.y + metric::row * 0.5f}, 16.f, color::text_3);
    if (!q->empty()) {
        ImRect c({p.x + w - 26.f, p.y + 2.f}, {p.x + w - 2.f, p.y + metric::row - 2.f});
        Press x = press(c, ImGui::GetID("clear"));
        if (x.hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Arrow);
        draw_icon(win->DrawList, ico::x_circle, c.GetCenter(), 15.f, x.hovered ? color::text : color::text_3, true);
        if (x.clicked) { q->clear(); changed = true; ImGui::ClearActiveID(); }
        GImGui->LastItemData = item;
    }
    ImGui::PopID();
    return changed;
}

}  // namespace kit

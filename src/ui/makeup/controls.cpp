// The product shelf: one row per section of the schema with its main amount,
// opening into that section's settings. Nothing here knows a setting by name.
#include "ui.h"
#include "shades.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace studio {

using namespace kit;
using makeup::ParamDesc;
using makeup::ParamKind;
using makeup::SectionDesc;

ImU32 swatch(const std::string& hex) {
    float c[3] = {};
    parse_color(hex, c);
    return ImGui::ColorConvertFloat4ToU32({c[0], c[1], c[2], 1.f});
}

std::string sentence(std::string s) {
    for (char& c : s) if (c == '_') c = ' ';
    if (!s.empty() && s[0] >= 'a' && s[0] <= 'z') s[0] = (char)(s[0] - 'a' + 'A');
    return s;
}

static std::string step_label(const SectionDesc& sec, const ParamDesc& p) {
    std::string l = sec.label, q = p.label;
    if (!q.empty() && q.size() > 1 && q[1] >= 'a' && q[0] >= 'A' && q[0] <= 'Z') q[0] = (char)(q[0] - 'A' + 'a');
    return l + ": " + q;
}

// "lips.liner" → "lips.liner_color", "shadow.lid.amount" → "shadow.lid.color".
static const ParamDesc* color_of(const SectionDesc& sec, const ParamDesc& p) {
    if (p.kind != ParamKind::Float) return nullptr;
    const std::string path = p.path;
    const size_t dot = path.rfind('.');
    const std::string own = path + "_color", shared = path.substr(dot) == ".amount" ? path.substr(0, dot) + ".color" : "";
    for (const auto& c : sec.params)
        if (c.kind == ParamKind::Color && (own == c.path || shared == c.path)) return &c;
    return nullptr;
}

static Prop number(const ParamDesc& p) {
    Prop o;
    const bool percent = !std::strcmp(p.unit, "%");
    o.scale = percent ? 100.f : 1.f;
    o.min = p.min * o.scale;
    o.max = p.max * o.scale;
    o.def = p.def;
    const float span = o.max - o.min;
    o.fmt = percent ? "%.0f%%" : !std::strcmp(p.unit, "mm") ? (span < 1.f ? "%.2f" : "%.1f mm") : !std::strcmp(p.unit, "°") ? "%.0f°"
          : !std::strcmp(p.unit, "×") ? "%.2f×" : span > 20.f ? "%.0f" : "%.2f";
    o.tip = *p.hint ? p.hint : nullptr;
    o.id = p.path;
    return o;
}

static void number_row(Session& s, const SectionDesc& sec, const ParamDesc& p) {
    float v = at(s.doc(), p.path).get<float>();
    const PropEvent e = prop(p.label, &v, number(p));
    if (e.changed) s.edit(step_label(sec, p), set(p.path, std::round((double)v * 10000.0) / 10000.0), p.path);
    if (e.committed) s.seal();
}

static void set_color(Session& s, const SectionDesc& sec, const ParamDesc& p, const std::string& hex, bool done) {
    s.edit(step_label(sec, p), set(p.path, hex), p.path);
    if (done) s.seal();
}

static bool dot(const char* id, const std::string& hex, float size, bool on, const char* name) {
    const ImVec2 p = ImGui::GetCursorScreenPos(), c{p.x + size * 0.5f, p.y + size * 0.5f};
    const bool hit = ImGui::InvisibleButton(id, {size, size});
    const float h = anim(ImGui::GetItemID(), ImGui::IsItemHovered() || on);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddCircleFilled(c, size * 0.5f - 2.f, swatch(hex), 28);
    dl->AddCircle(c, size * 0.5f - 2.f, color::line_strong, 28, 1.f);
    if (h > 0.f) dl->AddCircle(c, size * 0.5f - 0.5f, fade(on ? color::accent : color::text, h), 28, 1.5f);
    tip(name);
    return hit;
}

static void shade_rows(Session& s, const SectionDesc& sec, const ParamDesc& p, const std::string& now, float width) {
    const auto list = shades(sec.id);
    if (list.empty()) return;
    const int per_row = std::clamp((int)(width / 26.f), 4, (int)list.size());
    const int columns = (int)list.size() > per_row && (int)list.size() <= per_row * 2 ? ((int)list.size() + 1) / 2 : per_row;
    const float step = std::min(width / (float)columns, 30.f);
    const float x0 = ImGui::GetCursorPosX();
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.f, 4.f));
    for (int i = 0; i < (int)list.size(); ++i) {
        if (i % columns) ImGui::SameLine(x0 + step * (float)(i % columns));
        ImGui::PushID(i);
        if (dot("##shade", list[(size_t)i].hex, 24.f, now == list[(size_t)i].hex, list[(size_t)i].name)) set_color(s, sec, p, list[(size_t)i].hex, true);
        ImGui::PopID();
    }
    ImGui::PopStyleVar();
}

// Swatch that opens the full picker: the look's own colours, ready-made shades,
// free choice and the eyedropper.
static void color_button(Session& s, const SectionDesc& sec, const ParamDesc& p, float w, bool with_text) {
    const std::string now = at(s.doc(), p.path).get<std::string>();
    ImGui::PushID(p.path);
    const ImGuiID owner = ImGui::GetID("##color");
    const ImVec2 a = ImGui::GetCursorScreenPos(), b{a.x + w, a.y + metric::row};
    if (ImGui::InvisibleButton("##color", {w, metric::row})) ImGui::OpenPopup("picker");
    const bool open = ImGui::IsPopupOpen("picker");
    const float h = anim(owner, ImGui::IsItemHovered() || open);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (with_text) {
        dl->AddRectFilled(a, b, mix(color::raised, color::hover, h), radius::m);
        dl->AddRectFilled({a.x + 4.f, a.y + 4.f}, {a.x + 44.f, b.y - 4.f}, swatch(now), radius::s);
        std::string text = now;
        for (char& c : text) if (c >= 'a' && c <= 'f') c = (char)(c - 32);
        const auto ready = shades(sec.id);
        for (const Shade& shade : ready) if (now == shade.hex) text = shade.name;
        draw_text(dl, text[0] == '#' ? Text::Num : Text::Label, {a.x + 54.f, a.y}, {b.x - 8.f, b.y}, color::text_2, text);
    } else {
        dl->AddRectFilled({a.x + 2.f, a.y + 4.f}, {b.x, b.y - 4.f}, swatch(now), radius::s);
        dl->AddRect({a.x + 2.f, a.y + 4.f}, {b.x, b.y - 4.f}, mix(color::line_strong, color::text, h), radius::s);
        tip(p.label);
    }
    float rgb[3];
    parse_color(now, rgb);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.f, 10.f));
    if (ImGui::BeginPopup("picker")) {
        text(Text::Strong, p.label);
        const auto worn = worn_colors(s.doc());
        if (!worn.empty()) {
            text(Text::Caption, "In this look", color::text_3);
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(4.f, 4.f));
            for (int i = 0; i < std::min((int)worn.size(), 8); ++i) {
                if (i) ImGui::SameLine();
                ImGui::PushID(1000 + i);
                if (dot("##worn", worn[(size_t)i], 24.f, worn[(size_t)i] == now, nullptr)) set_color(s, sec, p, worn[(size_t)i], true);
                ImGui::PopID();
            }
            ImGui::PopStyleVar();
        }
        if (!shades(sec.id).empty()) {
            text(Text::Caption, "Shades", color::text_3);
            shade_rows(s, sec, p, now, 216.f);
        }
        gap(2.f);
        const ColorEvent e = color_picker("##free", rgb, false, 216.f, owner);
        if (e.changed) set_color(s, sec, p, color_text(rgb), e.committed);
        else if (e.committed) s.seal();
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar();
    if (dropper_take(owner, rgb)) set_color(s, sec, p, color_text(rgb), true);
    ImGui::PopID();
}

static void choice_row(Session& s, const SectionDesc& sec, const ParamDesc& p) {
    const std::string now = at(s.doc(), p.path).get<std::string>();
    std::vector<std::string> names;
    int value = 0;
    float need = 0.f;
    for (size_t i = 0; i < p.choices.size(); ++i) {
        names.push_back(sentence(p.choices[i]));
        if (now == p.choices[i]) value = (int)i;
        need = std::max(need, text_width(Text::Label, names.back()) + 12.f);
    }
    ImGui::PushID(p.path);
    prop_label(p.label, *p.hint ? p.hint : nullptr);
    const float w = ImGui::GetContentRegionAvail().x;
    bool changed = false;
    if (need * (float)names.size() <= w) {
        Seg segs[5];
        for (size_t i = 0; i < names.size() && i < 5; ++i) segs[i].label = names[i].c_str();
        changed = segmented("##choice", &value, std::span<const Seg>(segs, std::min<size_t>(names.size(), 5)));
    } else {
        std::vector<const char*> items;
        for (const auto& n : names) items.push_back(n.c_str());
        changed = select("##choice", &value, items);
    }
    ImGui::PopID();
    if (changed) { s.edit(step_label(sec, p), set(p.path, p.choices[(size_t)value])); s.seal(); }
}

static void setting(Session& s, const SectionDesc& sec, const ParamDesc& p) {
    switch (p.kind) {
        case ParamKind::Float: {
            const ParamDesc* c = color_of(sec, p);
            if (!c) { number_row(s, sec, p); break; }
            const ImVec2 row = ImGui::GetCursorScreenPos();
            ImGui::SetCursorScreenPos({row.x + ImGui::GetContentRegionAvail().x - 30.f, row.y});
            color_button(s, sec, *c, 30.f, false);
            ImGui::SetCursorScreenPos(row);
            next_prop_inset(32.f);
            number_row(s, sec, p);
            break;
        }
        case ParamKind::Color:
            prop_label(p.label);
            color_button(s, sec, p, ImGui::GetContentRegionAvail().x, true);
            break;
        case ParamKind::Choice: choice_row(s, sec, p); break;
        case ParamKind::Toggle: {
            bool v = at(s.doc(), p.path).get<bool>();
            if (toggle((std::string(p.label) + "##" + p.path).c_str(), &v, *p.hint ? p.hint : nullptr)) { s.edit(step_label(sec, p), set(p.path, v)); s.seal(); }
            break;
        }
    }
}

static void section_menu(Session& s, const SectionDesc& sec) {
    const std::string name = sec.label;
    if (menu_item(ico::copy, "Copy")) s.clipboard = copy_section(s.doc(), sec.id);
    const bool fits = s.clipboard.section == sec.id && s.clipboard.values.is_object();
    if (menu_item(ico::clipboard_text, fits ? ("Paste from " + s.clipboard.from).c_str() : "Paste", nullptr, fits)) {
        s.edit("Paste " + name, paste_patch(s.clipboard));
        s.seal();
    }
    if (submenu_begin(ico::eyedropper, "Take from another look")) {
        const auto looks = s.looks();
        for (const auto& l : looks) {
            json d;
            if (l.id == s.look() || !makeup::get(l.id, d)) continue;
            ImGui::PushID(l.id.c_str());
            if (menu_item(0, l.name.c_str(), nullptr, section_worn(d, sec))) {
                s.edit(name + " from " + l.name, paste_patch(copy_section(d, sec.id)));
                s.seal();
            }
            ImGui::PopID();
        }
        submenu_end();
    }
    menu_line();
    json saved;
    const bool changed = makeup::saved(s.look(), saved) && saved[sec.id] != s.doc()[sec.id];
    if (menu_item(ico::arrow_counter_clockwise, "Back to saved", nullptr, changed)) { s.edit(name + ": back to saved", paste_patch(copy_section(saved, sec.id))); s.seal(); }
    if (menu_item(ico::x, "Clear")) { s.edit("Clear " + name, reset_patch(sec.id)); s.seal(); }
}

// One product: icon in its colour, name, switch, and the main amount below.
static void shelf_row(Session& s, const SectionDesc& sec) {
    Ui& u = ui();
    const json& d = s.doc();
    const bool open = u.section == sec.id, on = section_on(d, sec), worn = section_worn(d, sec);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float w = ImGui::GetContentRegionAvail().x, head = 30.f, row = 58.f;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImGui::PushID(sec.id);

    const bool over = ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows) && ImGui::IsMouseHoveringRect(p, {p.x + w, p.y + row});
    const bool menu_open = ImGui::IsPopupOpen("menu");
    ImGui::SetNextItemAllowOverlap();
    if (ImGui::InvisibleButton("##open", {w - 38.f, head})) u.section = open ? "" : sec.id;
    const float h = anim(ImGui::GetItemID(), ImGui::IsItemHovered());

    // The tile wears the product's first colour.
    const ParamDesc* tint = nullptr;
    for (const auto& q : sec.params) if (q.kind == ParamKind::Color) { tint = &q; break; }
    const ImVec2 ta{p.x, p.y + 5.f}, tb{p.x + 24.f, p.y + 29.f};
    if (worn && tint) {
        const ImU32 c = swatch(at(d, tint->path).get<std::string>());
        const float luma = 0.3f * (float)(c & 0xFF) + 0.59f * (float)((c >> 8) & 0xFF) + 0.11f * (float)((c >> 16) & 0xFF);
        dl->AddRectFilled(ta, tb, c, radius::m);
        dl->AddRect(ta, tb, color::line_strong, radius::m);
        product_icon(dl, sec.icon, {ta.x + 12.f, ta.y + 12.f}, 17.f, luma > 120.f ? hex(0x1A1214) : hex(0xFFFFFF));
    } else {
        dl->AddRectFilled(ta, tb, worn ? color::active : color::raised, radius::m);
        product_icon(dl, sec.icon, {ta.x + 12.f, ta.y + 12.f}, 17.f, worn ? color::text : color::text_3);
    }
    const bool solo = u.solo == sec.id, tools = over || menu_open || solo;
    const float right = p.x + w - 38.f - (tools ? 54.f : 0.f);
    const float name_w = std::min(text_width(Text::Strong, sec.label), right - p.x - 46.f);
    draw_text(dl, Text::Strong, {p.x + 33.f, p.y + 4.f}, {right - 12.f, p.y + 30.f}, mix(on ? color::text : color::text_3, IM_COL32_WHITE, h * 0.6f), sec.label);
    draw_icon(dl, open ? ico::caret_up : ico::caret_down, {p.x + 33.f + name_w + 12.f, p.y + 18.f}, 11.f, mix(color::text_off, color::text_2, std::max(h, open ? 1.f : 0.f)));
    if (tools) {
        ImGui::SetCursorScreenPos({right, p.y + 4.f});
        if (icon_button("##solo", ico::eye, "Show only this. Click to keep it so", {.size = 26.f, .icon_size = 16.f, .selected = solo})) u.solo = solo ? "" : sec.id;
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) u.solo_hover = sec.id;
        ImGui::SetCursorScreenPos({right + 27.f, p.y + 4.f});
        if (icon_button("##more", ico::dots_three, "Copy, paste, take from another look", {.size = 26.f, .icon_size = 17.f})) ImGui::OpenPopup("menu");
    }
    if (over && ImGui::IsMouseReleased(ImGuiMouseButton_Right) && ImGui::GetIO().MousePos.y < p.y + head) ImGui::OpenPopup("menu");
    if (menu_begin("menu")) { section_menu(s, sec); menu_end(); }

    // Switch
    ImGui::SetCursorScreenPos({p.x + w - 34.f, p.y + 4.f});
    if (ImGui::InvisibleButton("##on", {34.f, 26.f})) {
        s.edit(std::string(sec.label) + (on ? " off" : " on"), set(sec.toggle, !on));
        s.seal();
    }
    const float t = anim(ImGui::GetItemID(), on, motion::normal);
    const ImVec2 m{p.x + w - 30.f, p.y + 8.f};
    dl->AddRectFilled(m, {m.x + 30.f, m.y + 18.f}, mix(color::active, color::accent, t), 9.f);
    dl->AddCircleFilled({m.x + 9.f + t * 12.f, m.y + 9.f}, 6.5f, mix(color::text_2, color::on_accent, t));
    tip(on ? "Take it off, keep its settings" : "Put it back on");

    // Main amount
    const ParamDesc* amount = find_param(sec.amount);
    float v = at(s.doc(), sec.amount).get<float>() * 100.f;
    ImGui::SetCursorScreenPos({p.x + 28.f, p.y + 29.f});
    ImGui::SetNextItemWidth(w - 28.f);
    if (!on) ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 0.4f);
    const bool changed = slider("##amount", &v, amount->min * 100.f, amount->max * 100.f, "%.0f%%");
    const bool finished = ImGui::IsItemDeactivatedAfterEdit();
    if (ImGui::IsItemHovered()) tip(*amount->hint ? amount->hint : amount->label);
    if (!on) ImGui::PopStyleVar();
    if (changed) {
        json patch = set(sec.amount, std::round((double)v) / 100.0);
        if (!on) patch.merge_patch(set(sec.toggle, true));     // reaching for it puts it on
        s.edit(step_label(sec, *amount), patch, sec.amount);
    }
    if (finished) s.seal();
    ImGui::SetCursorScreenPos({p.x, p.y + row});

    if (open) {

        if (!on) ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 0.55f);
        gap(2.f);
        auto paired = [&](const ParamDesc& c) {
            return std::any_of(sec.params.begin(), sec.params.end(), [&](const ParamDesc& f) {
                return std::strcmp(f.path, sec.amount) && color_of(sec, f) == &c && f.advanced == c.advanced;
            });
        };
        auto rows = [&](bool advanced) {
            for (const auto& q : sec.params) {
                if (q.advanced != advanced || !std::strcmp(q.path, sec.toggle) || !std::strcmp(q.path, sec.amount)) continue;
                if (q.kind == ParamKind::Color && paired(q)) continue;
                setting(s, sec, q);
                // The product's own colour gets its shades right here.
                if (&q == tint && !advanced && !shades(sec.id).empty()) {
                    gap(2.f);
                    shade_rows(s, sec, q, at(s.doc(), q.path).get<std::string>(), ImGui::GetContentRegionAvail().x);
                    gap(4.f);
                }
            }
        };
        rows(false);
        if (std::any_of(sec.params.begin(), sec.params.end(), [](const ParamDesc& q) { return q.advanced; })) {
            const std::string more = std::string("Fine tuning##") + sec.id;
            if (section(more.c_str(), false)) rows(true);
        }
        if (!on) ImGui::PopStyleVar();
        gap(space::s);
    }
    hline(dl, p.x, p.x + w, ImGui::GetCursorScreenPos().y);
    ImGui::Dummy({w, 1.f});
    ImGui::PopID();
}

void controls_panel(Session& s, ImVec2 size) {
    Ui& u = ui();
    const ImVec2 o = ImGui::GetWindowPos();
    u.solo_hover.clear();
    draw_text(ImGui::GetWindowDrawList(), Text::Heading, {o.x + metric::pad, o.y}, {o.x + size.x - 60.f, o.y + metric::header}, color::text, "Makeup");
    if (!u.solo.empty()) {
        const float bw = text_width(Text::Label, "Show everything") + 24.f;
        ImGui::SetCursorPos({size.x - metric::pad - bw, 6.f});
        if (button("Show everything", {.width = bw})) u.solo.clear();
    }
    if (s.doc().is_null()) return;

    ImGui::SetCursorPos({metric::pad, metric::header});
    ImGui::BeginChild("##strength", {size.x - metric::pad * 2.f, metric::row + 6.f}, 0, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoBackground);
    prop("Whole look", &s.amount, {.min = 0.f, .max = 200.f, .def = 1.f, .fmt = "%.0f%%", .scale = 100.f, .tip = "How strongly the look is worn. Not saved with it."});
    ImGui::EndChild();
    hline(ImGui::GetWindowDrawList(), o.x, o.x + size.x, o.y + metric::header + metric::row + 8.f);

    ImGui::SetCursorPos({0.f, metric::header + metric::row + 9.f});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(metric::pad, 0.f));
    ImGui::BeginChild("##shelf", {size.x, size.y - ImGui::GetCursorPosY()}, ImGuiChildFlags_AlwaysUseWindowPadding);
    ImGui::PopStyleVar();
    static std::string s_was;
    for (const auto& sec : makeup::schema()) {
        const float y = ImGui::GetCursorPosY();
        shelf_row(s, sec);
        // Bring a freshly opened product into view.
        if (u.section == sec.id && s_was != u.section) {
            ImGui::SetScrollY(y);
            s_was = u.section;
        }
    }
    if (u.section.empty()) s_was.clear();
    gap(space::l);
    ImGui::EndChild();
}

}  // namespace studio

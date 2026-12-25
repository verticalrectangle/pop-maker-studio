// The stage: her face, large, with the look on it. Zoom, pan, comparing, the
// eyedropper and the handles on the picture.
#include "ui.h"
#include "../prefs.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace studio {

using namespace kit;

static constexpr float kBar = 44.f;

static void pill(ImDrawList* dl, ImVec2 at, const std::string& s, Align side) {
    const float w = text_width(Text::Label, s) + 20.f, h = 24.f;
    const float x = side == Align::Left ? at.x : side == Align::Right ? at.x - w : at.x - w * 0.5f;
    dl->AddRectFilled({x, at.y}, {x + w, at.y + h}, hex(0x000000, 0.55f), h * 0.5f);
    draw_text(dl, Text::Label, {x, at.y}, {x + w, at.y + h}, hex(0xFFFFFF, 0.92f), s, Align::Center);
}

// ── Tools above the picture ──────────────────────────────────────────────────

static void compare_menu(Session& s) {
    auto choose = [&](Compare c, const std::string& look = {}) {
        s.compare = c;
        s.compare_look = look;
    };
    if (menu_item(0, "No comparison", nullptr, true, s.compare == Compare::Off)) choose(Compare::Off);
    menu_line();
    if (menu_item(0, "Bare face", "C", true, s.compare == Compare::Bare)) choose(Compare::Bare);
    if (menu_item(0, "Last saved version", nullptr, s.current().dirty, s.compare == Compare::Saved)) choose(Compare::Saved);
    menu_line();
    for (const auto& l : s.looks()) {
        if (l.id == s.look()) continue;
        ImGui::PushID(l.id.c_str());
        if (menu_item(0, l.name.c_str(), nullptr, true, s.compare == Compare::Look && s.compare_look == l.id)) choose(Compare::Look, l.id);
        ImGui::PopID();
    }
}

static std::string other_name(const Session& s) {
    if (s.compare == Compare::Bare) return "Bare face";
    if (s.compare == Compare::Saved) return "Saved";
    const auto* l = s.info(s.compare_look);
    return l ? l->name : "";
}

static void tools(Session& s, ImVec2 o, float w) {
    Ui& u = ui();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float cy = o.y + kBar * 0.5f, y = cy - metric::row * 0.5f;
    dl->AddRectFilled(o, {o.x + w, o.y + kBar}, color::floor);

    static constexpr const char* kParts[] = {"", "face", "eyes", "lips", "cheeks"};
    int part = 0;
    for (int i = 0; i < 5; ++i) if (u.view.part() == kParts[i]) part = i;
    const bool tight = w < 660.f;
    ImGui::SetCursorScreenPos({o.x + 10.f, y});
    const int before = part;
    segmented("##part", &part, {{"All"}, {"Face"}, {"Eyes"}, {"Lips"}, {"Cheeks"}}, tight ? 250.f : 310.f);
    if (part != before || (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(0))) u.view.show(kParts[part]);
    float x = o.x + (tight ? 266.f : 328.f);
    char zoom[16];
    snprintf(zoom, sizeof zoom, "%.0f%%", u.view.scale() * ImGui::GetIO().DisplayFramebufferScale.x * 100.f);
    ImGui::SetCursorScreenPos({x, y});
    if (button(zoom, {.kind = Kind::Ghost, .width = 58.f, .tip = "Zoom. Click for the picture's own pixels, scroll to zoom"}))
        u.view.zoom_to(1.f / ImGui::GetIO().DisplayFramebufferScale.x);

    x = o.x + w - 10.f;
    auto place = [&](float bw) { x -= bw; ImGui::SetCursorScreenPos({x, y}); x -= 2.f; };
    place(30.f);
    if (icon_button("##still", ico::camera, "Save a picture")) ImGui::OpenPopup("still");
    if (menu_begin("still")) {
        if (menu_item(ico::image, "Save picture…", nullptr, u.stage.ready())) save_still(s, false);
        if (menu_item(ico::square_split_horizontal, "Save before and after…", nullptr, u.stage.ready())) save_still(s, true);
        menu_end();
    }
    place(30.f);
    if (icon_button("##handles", ico::hand, prefs().makeup_handles ? "Handles on the face: on" : "Handles on the face: off", {.selected = prefs().makeup_handles}))
        prefs().makeup_handles = !prefs().makeup_handles;
    place(30.f);
    icon_button("##bare", ico::eye_slash, "Hold to see the bare face", {.shortcut = "B", .selected = s.bare});
    u.bare_button = ImGui::IsItemActive();
    const bool on = s.compare != Compare::Off;
    const std::string label = on ? other_name(s) : "Compare";
    const float cw = std::min(text_width(Text::Label, label) + 48.f, tight ? 120.f : 180.f);
    x -= 4.f;
    place(cw);
    if (button((label + "##compare").c_str(), {.kind = on ? Kind::Secondary : Kind::Ghost, .icon = ico::square_split_horizontal, .width = cw, .tip = "Put another version beside this one", .shortcut = "C"}))
        ImGui::OpenPopup("compare");
    if (menu_begin("compare")) { compare_menu(s); menu_end(); }
}

// ── Handles ──────────────────────────────────────────────────────────────────

static struct {
    std::string id;                // held handle, "" = none
    int side = 0;
    Point grab{};                  // pointer minus handle, picture px
} s_held;

// True when the pointer is on a handle or holds one.
// `from_x`: left of it the stage shows another version, which has no handles.
static bool grips(Session& s, ImDrawList* dl, ImVec2 o, bool hovered, bool visible, float from_x) {
    Ui& u = ui();
    u.grips.clear();
    const auto& f = s.frame();
    if (!visible || !f || !f->face.valid || u.section.empty() || !find_section(u.section)) { s_held.id.clear(); return false; }
    auto list = makeup::handles(f->face, s.look(), u.section);
    std::erase_if(list, [&](const makeup::Handle& h) {
        return o.x + u.view.to_stage({h.x, h.y}).x < from_x && !(s_held.id == h.id && s_held.side == h.side);
    });
    const ImVec2 m = ImGui::GetIO().MousePos;
    const Point mp = u.view.to_picture({m.x - o.x, m.y - o.y});

    if (!s_held.id.empty()) {
        if (!ImGui::IsMouseDown(0)) { s_held.id.clear(); s.seal(); }
        else
            for (const auto& h : list) {
                if (s_held.id != h.id || s_held.side != h.side) continue;
                const float dx = mp.x - s_held.grab.x - h.x, dy = mp.y - s_held.grab.y - h.y;
                if (std::hypot(dx, dy) * u.view.scale() < 0.5f) break;
                const auto* sec = find_section(u.section);
                std::string what = h.label;
                if (!what.empty()) what[0] = (char)std::tolower(what[0]);
                s.edit(std::string(sec->label) + ": " + what, makeup::drag(h, s.look(), dx, dy), std::string("grip ") + h.id);
                break;
            }
    }
    // The nearest one within reach answers to the pointer.
    int hot = -1;
    float best = 16.f;
    for (int i = 0; i < (int)list.size(); ++i) {
        const Point q = u.view.to_stage({list[(size_t)i].x, list[(size_t)i].y});
        const ImVec2 c{o.x + q.x, o.y + q.y};
        u.grips.push_back({list[(size_t)i].id, list[(size_t)i].side, c});
        const float d = std::hypot(m.x - c.x, m.y - c.y);
        if (s_held.id.empty() ? hovered && d < best : s_held.id == list[(size_t)i].id && s_held.side == list[(size_t)i].side) { best = d; hot = i; }
    }
    if (hot >= 0 && s_held.id.empty() && ImGui::IsMouseClicked(0)) {
        const auto& h = list[(size_t)hot];
        s_held = {h.id, h.side, {mp.x - h.x, mp.y - h.y}};
        s.seal();
    }
    for (int i = 0; i < (int)list.size(); ++i) {
        const ImVec2 c = u.grips[(size_t)i].at;
        const bool held = !s_held.id.empty(), me = i == hot;
        if (held && !me) continue;                 // out of the way while one is in hand
        const float a = me ? 1.f : hovered ? 0.75f : 0.35f, r = me ? 7.f : 5.5f;
        dl->AddCircle(c, r + 1.2f, hex(0x000000, 0.45f * a), 28, 2.f);
        dl->AddCircle(c, r, hex(0xFFFFFF, a), 28, 1.6f);
        dl->AddCircleFilled(c, 1.6f, hex(0xFFFFFF, a), 12);
        if (me) pill(dl, {c.x, c.y + 16.f}, list[(size_t)i].label, Align::Center);
    }
    if (hot >= 0) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    return hot >= 0;
}

// ── Eyedropper ───────────────────────────────────────────────────────────────

static void dropper(ImDrawList* dl, ImVec2 o, bool hovered) {
    Ui& u = ui();
    pill(dl, {(u.stage_min.x + u.stage_max.x) * 0.5f, u.stage_min.y + 12.f}, "Click a colour on the face. Esc cancels", Align::Center);
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) { dropper_cancel(); return; }
    if (!hovered) return;
    const ImVec2 m = ImGui::GetIO().MousePos;
    const Point q = u.view.to_picture({m.x - o.x, m.y - o.y});
    float seen[3], skin[3], doc[3];
    if (q.x < 0.f || q.y < 0.f || !u.stage.pixel(true, (int)q.x, (int)q.y, seen)) return;
    if (u.stage.skin(skin)) pixel_to_document(seen, skin, doc);
    else std::copy(seen, seen + 3, doc);
    ImGui::SetMouseCursor(ImGuiMouseCursor_None);
    const ImU32 c = ImGui::ColorConvertFloat4ToU32({seen[0], seen[1], seen[2], 1.f});
    dl->AddCircle(m, 5.f, hex(0x000000, 0.6f), 20, 3.f);
    dl->AddCircle(m, 5.f, IM_COL32_WHITE, 20, 1.5f);
    const ImVec2 b{m.x + 30.f, m.y - 30.f};
    dl->AddCircleFilled(b, 21.f, hex(0x000000, 0.35f), 36);
    dl->AddCircleFilled(b, 20.f, IM_COL32_WHITE, 36);
    dl->AddCircleFilled(b, 18.f, c, 36);
    if (ImGui::IsMouseClicked(0)) dropper_feed(doc[0], doc[1], doc[2]);
}

// ── The picture ──────────────────────────────────────────────────────────────

static void nothing_yet(Session& s, ImVec2 o, ImVec2 size) {
    const float w = std::min(size.x - 48.f, 420.f);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float cx = o.x + size.x * 0.5f;
    float y = o.y + size.y * 0.5f - 130.f;
    draw_icon(dl, ico::device_mobile_camera, {cx, y + 20.f}, 40.f, color::text_2);
    y += 58.f;
    draw_text(dl, Text::Title, {cx - w * 0.5f, y}, {cx + w * 0.5f, y + 28.f}, color::text, "Put your face here", Align::Center);
    y += 34.f;
    for (const char* line : {"Link your iPhone to design makeup live on your own face,", "or open a face recording you made earlier."}) {
        draw_text(dl, Text::Body, {cx - w * 0.5f, y}, {cx + w * 0.5f, y + 20.f}, color::text_2, line, Align::Center);
        y += 20.f;
    }
    y += 18.f;
    const float bw = 170.f, gap = 10.f;
    ImGui::SetCursorScreenPos({cx - bw - gap * 0.5f, y});
    if (button("Link iPhone", {.kind = Kind::Primary, .icon = ico::qr_code, .width = bw, .height = metric::row_large})) {
        s.link_start();
        ui().phone_sheet = true;
    }
    ImGui::SetCursorScreenPos({cx + gap * 0.5f, y});
    if (button("Open recording…", {.icon = ico::folder_open, .width = bw, .height = metric::row_large})) open_capture_dialog(s);
}

void stage_panel(Session& s, ImVec2 size) {
    Ui& u = ui();
    const ImVec2 w0 = ImGui::GetWindowPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (s.source() == Source::None) {
        nothing_yet(s, w0, size);
        return;
    }
    const ImVec2 o{w0.x, w0.y + kBar}, e{w0.x + size.x, w0.y + size.y};
    u.stage_min = o;
    u.stage_max = e;
    dl->AddRectFilled(o, e, color::neutral);

    const auto& f = s.frame();
    if (!f || !u.stage.ready()) {
        tools(s, w0, size.x);
        spinner(dl, {(o.x + e.x) * 0.5f, (o.y + e.y) * 0.5f}, 12.f);
        return;
    }
    const float sw = e.x - o.x, sh = e.y - o.y;
    u.view.resize(sw, sh, (float)f->w, (float)f->h);
    makeup::PictureBox box;
    const bool found = !u.view.part().empty() && makeup::picture_box(f->face, u.view.part(), box);
    u.view.follow(found ? &box : nullptr, ImGui::GetIO().DeltaTime, !s.moving());

    ImGui::SetCursorScreenPos(o);
    ImGui::SetNextItemAllowOverlap();
    ImGui::InvisibleButton("##stage", {sw, sh}, ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonMiddle);
    const bool hovered = ImGui::IsItemHovered(), active = ImGui::IsItemActive();
    const ImVec2 m = ImGui::GetIO().MousePos;

    const Point a = u.view.to_stage({0.f, 0.f}), b = u.view.to_stage({(float)f->w, (float)f->h});
    const ImVec2 p0{o.x + a.x, o.y + a.y}, p1{o.x + b.x, o.y + b.y};
    const ImVec2 v0{std::max(p0.x, o.x), std::max(p0.y, o.y)}, v1{std::min(p1.x, e.x), std::min(p1.y, e.y)};   // visible part
    const bool split = s.compare != Compare::Off && !s.bare;
    const float sx = v0.x + (v1.x - v0.x) * std::clamp(s.split, 0.f, 1.f);

    dl->PushClipRect(o, e, true);
    const Texture& main = s.bare ? u.stage.camera() : u.stage.worn();
    dl->AddImage((ImTextureID)main.id, p0, p1);
    bool on_split = false;
    static bool s_split_held = false;
    if (split) {
        const Texture& other = s.compare == Compare::Bare ? u.stage.camera() : u.stage.other();
        dl->PushClipRect(v0, {sx, v1.y}, true);
        if (other.id) dl->AddImage((ImTextureID)other.id, p0, p1);
        dl->PopClipRect();
        const float ky = v0.y + (v1.y - v0.y) * 0.86f;
        on_split = hovered && !dropper_active() && std::fabs(m.x - sx) < 9.f && m.y > v0.y && m.y < v1.y;
        dl->AddRectFilled({sx - 1.f, v0.y}, {sx + 1.f, v1.y}, hex(0xFFFFFF, 0.9f));
        dl->AddCircleFilled({sx, ky}, 15.f, hex(0x000000, 0.35f), 32);
        dl->AddCircleFilled({sx, ky}, 14.f, on_split || s_split_held ? IM_COL32_WHITE : hex(0xF0F0F0), 32);
        draw_icon(dl, ico::arrows_left_right, {sx, ky}, 16.f, hex(0x202024));
    }
    const bool on_grip = !s_split_held && !dropper_active() && grips(s, dl, o, hovered && !on_split, prefs().makeup_handles && !s.bare, split ? sx : o.x);
    if (split && on_split && !on_grip && ImGui::IsMouseClicked(0)) s_split_held = true;
    if (!ImGui::IsMouseDown(0) || !split) s_split_held = false;
    if (s_split_held && v1.x > v0.x) s.split = std::clamp((m.x - v0.x) / (v1.x - v0.x), 0.f, 1.f);
    if (on_split && !on_grip) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);

    const float ly = o.y + 12.f;
    if (split) {
        const float lw = text_width(Text::Label, other_name(s)) + 20.f, rw = text_width(Text::Label, s.current().name) + 20.f;
        if (sx - v0.x > lw + 20.f) pill(dl, {sx - 10.f, ly}, other_name(s), Align::Right);
        if (v1.x - sx > rw + 20.f) pill(dl, {sx + 10.f, ly}, s.current().name, Align::Left);
    } else if (s.bare) pill(dl, {(v0.x + v1.x) * 0.5f, ly}, "Bare face", Align::Center);
    else if (!s.solo.empty())
        if (const auto* sec = find_section(s.solo)) pill(dl, {(v0.x + v1.x) * 0.5f, ly}, std::string("Only ") + sec->label, Align::Center);
    if (!f->face.valid) pill(dl, {(v0.x + v1.x) * 0.5f, e.y - 40.f}, "No face in view", Align::Center);
    else if (!std::strcmp(u.stage.status(), "gl_failed")) pill(dl, {(v0.x + v1.x) * 0.5f, e.y - 40.f}, "This graphics card cannot show makeup", Align::Center);
    if (dropper_active()) dropper(dl, o, hovered);
    dl->PopClipRect();

    // Pointer: scroll zooms where it is, dragging moves the picture.
    if (hovered && ImGui::GetIO().MouseWheel != 0.f) u.view.zoom_at({m.x - o.x, m.y - o.y}, std::pow(1.18f, ImGui::GetIO().MouseWheel));
    if (active && s_held.id.empty() && !s_split_held && !dropper_active()) {
        const ImVec2 d = ImGui::GetIO().MouseDelta;
        if (d.x != 0.f || d.y != 0.f) u.view.pan(d.x, d.y);
        if (ImGui::IsMouseDragging(ImGuiMouseButton_Left, 3.f) || ImGui::IsMouseDown(ImGuiMouseButton_Middle)) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
    }
    if (hovered && !on_grip && !on_split && ImGui::IsMouseDoubleClicked(0)) u.view.show(u.view.moved() ? u.view.part() : "");

    tools(s, w0, size.x);

    if (s.link_lost()) {
        const float nw = std::min(440.f, sw - 24.f);
        ImGui::SetCursorScreenPos({o.x + (sw - nw) * 0.5f, e.y - 62.f});
        ImGui::PushStyleColor(ImGuiCol_ChildBg, color::overlay);
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, radius::m);
        ImGui::BeginChild("##lost", {nw, 46.f}, ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoScrollbar);
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
        ImGui::SetCursorPos({0.f, 0.f});
        const bool have = !s.captures().empty();
        if (notice(Note::Warn, s.link_on() ? "The phone is gone. It comes back by itself when its studio is open."
                                           : "The link is off. This is the last picture.", have ? "Use a recording" : nullptr))
            s.open_capture(s.captures().front().path);
        ImGui::EndChild();
    }
}

}  // namespace studio

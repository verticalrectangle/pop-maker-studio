// Track names on the left: select, rename, reorder, resize, lock, mute, hide.
#include "internal.h"
#include <algorithm>
#include <cmath>

namespace tl {

namespace {

int  s_rename = -1;
bool s_focus = false;
char s_name[64] = {};

ImU32 group_color(const std::string& name) {
    uint32_t h = 2166136261u;
    for (char c : name) { h ^= (uint8_t)c; h *= 16777619u; }
    return family_color(h);
}

kit::Icon track_icon(const Track& t) {
    if (t.kind == TrackKind::Lyrics) return ico::microphone_stage;
    for (const Clip& c : t.clips) if (!c.fx_coupled) return clip_name(c).icon;
    return ico::rows;
}

// Lock, mute and eye. On a group they set every member too.
bool flag(View& v, int ti, float x, float y, bool Track::* field, bool on_is, kit::Icon on, kit::Icon off, ImU32 col, const char* tip_on, const char* tip_off,
          bool row_hot) {
    Track& t = v.s.tracks[(size_t)ti];
    const bool set = t.*field == on_is;
    const bool hot = v.over && !v.popup && g_drag.kind == Drag::None && std::fabs(v.mouse.x - x) < 11.f && std::fabs(v.mouse.y - y) < 12.f &&
                     v.mouse.y >= v.y0 && v.mouse.y < v.y1;
    kit::draw_icon(v.dl, set ? on : off, {x, y}, 15.f, set ? col : hot ? kit::color::text : row_hot ? kit::color::text_3 : kit::color::text_off, set);
    if (!hot) return false;
    if (!ImGui::IsMouseDown(0)) tip("%s", set ? tip_on : tip_off);
    if (!v.click()) return false;
    t.*field = !(t.*field);
    if (is_group_head(t))
        for (int j = ti + 1; j <= ti + t.group_children && j < v.tracks(); ++j) v.s.tracks[(size_t)j].*field = t.*field;
    return true;
}

void rename_field(View& v, int ti, float y, float h) {
    AppState& s = v.s;
    ImGui::SetCursorScreenPos({v.o.x + 6.f, kit::snap(y + (h - 24.f) * 0.5f)});
    ImGui::SetNextItemWidth(dim::header - 14.f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {6.f, 4.f});
    if (s_focus) { ImGui::SetKeyboardFocusHere(); s_focus = false; }
    const bool enter = kit::input_text("##rename", s_name, sizeof s_name, ImGuiInputTextFlags_EnterReturnsTrue);
    const bool escape = ImGui::IsKeyPressed(ImGuiKey_Escape);
    ImGui::PopStyleVar();
    if (enter || (ImGui::IsItemDeactivated() && !escape)) {
        Track& t = s.tracks[(size_t)ti];
        if (s_name[0] && t.name != s_name) { t.name = s_name; history_push(s, "Rename track"); }
        s_rename = -1;
    } else if (escape) s_rename = -1;
}

}  // namespace

bool track_renaming() { return s_rename >= 0; }

int track_insert(AppState& s, int at, std::string name) {
    Track t;
    t.name = name.empty() ? "Track " + std::to_string(s.tracks.size() + 1) : std::move(name);
    at = std::clamp(at, 0, (int)s.tracks.size());
    s.tracks.insert(s.tracks.begin() + at, std::move(t));
    return at;
}

void track_header(View& v, int ti) {
    AppState& s = v.s;
    Track& t = s.tracks[(size_t)ti];
    const Row& r = v.rows[(size_t)ti];
    const float y = v.row_y(ti), x = v.o.x, w = dim::header, mid = y + r.body * 0.5f;
    if (y + r.h <= v.y0 || y >= v.y1) return;
    const bool head = is_group_head(t), sel = s.selected_track == ti;
    const bool on = v.over && v.mouse.y >= std::max(y, v.y0) && v.mouse.y < std::min(y + r.body, v.y1);
    const bool hot = on && v.mouse.x < v.x0;

    v.dl->AddRectFilled({x, y + 1.f}, {x + w - 2.f, y + r.h - 1.f}, sel ? kit::color::hover : kit::mix(kit::color::panel, kit::color::raised, hot ? 1.f : 0.6f));
    v.dl->AddRectFilled({v.x0, y + 1.f}, {v.x1, y + r.h - 1.f}, kit::mix(kit::color::floor, kit::color::raised, on ? 0.75f : 0.5f));

    float name_x = x + 34.f;
    if (head || r.head >= 0) {
        const ImU32 col = group_color(head ? t.name : s.tracks[(size_t)r.head].name);
        if (head) v.dl->AddRectFilled({x, y + 1.f}, {x + w - 2.f, y + r.body - 1.f}, kit::fade(col, 0.12f));
        v.dl->AddRectFilled({x, y + 1.f}, {x + 3.f, y + r.h - 1.f}, col);
    }
    if (head) {
        const ImVec2 c{x + 18.f, mid};
        const bool over = hot && std::fabs(v.mouse.x - c.x) < 11.f;
        kit::draw_icon(v.dl, t.group_collapsed ? ico::caret_right : ico::caret_down, c, 14.f, over ? kit::color::text : kit::color::text_2);
        if (over) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (v.click()) {
                t.group_collapsed = !t.group_collapsed;
                history_push(s, t.group_collapsed ? "Collapse group" : "Expand group");
                return;
            }
        }
    } else kit::draw_icon(v.dl, track_icon(t), {x + 19.f, mid}, 15.f, t.visible ? kit::color::text_3 : kit::color::text_off);

    // Fold the opened lanes back from beside them.
    if (r.h > r.body) {
        const ImVec2 c{x + w - 20.f, y + r.body + std::min(12.f, (r.h - r.body) * 0.5f)};
        const bool over = v.over && !v.popup && std::fabs(v.mouse.x - c.x) < 11.f && std::fabs(v.mouse.y - c.y) < 11.f;
        kit::draw_icon(v.dl, ico::caret_up, c, 13.f, over ? kit::color::text : kit::color::text_3);
        if (over) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (v.click() && !t.locked) for (Clip& cl : t.clips) cl.fx_expanded = false;
        }
    }

    if (s_rename == ti) { rename_field(v, ti, y, r.body); return; }

    const float ex = x + w - 20.f, mx = ex - 23.f, lx = mx - 23.f;
    // A long name takes the place of the buttons until the pointer comes.
    const bool named = !hot && t.visible && !t.muted && !t.locked && kit::text_width(kit::Text::Label, t.name) > lx - 12.f - name_x;
    kit::draw_text(v.dl, kit::Text::Label, {name_x, y}, {named ? x + w - 8.f : lx - 12.f, y + r.body},
                   !t.visible ? kit::color::text_off : sel ? kit::color::text : kit::color::text_2, t.name);
    if (named) return;
    if (flag(v, ti, ex, mid, &Track::visible, false, ico::eye_slash, ico::eye, kit::color::warn, "Show track", "Hide track", hot))
        { history_push(s, t.visible ? "Show track" : "Hide track"); return; }
    if (flag(v, ti, mx, mid, &Track::muted, true, ico::speaker_slash, ico::speaker_high, kit::color::danger, "Unmute track", "Mute track", hot))
        { history_push(s, t.muted ? "Mute track" : "Unmute track"); return; }
    if (flag(v, ti, lx, mid, &Track::locked, true, ico::lock_simple, ico::lock_simple_open, kit::color::warn, "Unlock track", "Lock track", hot))
        { history_push(s, t.locked ? "Lock track" : "Unlock track"); return; }

    // The lower edge resizes the row. It also reaches a little into the next one.
    const float edge = y + r.body;
    if (!head && v.over && !v.popup && g_drag.kind == Drag::None && v.mouse.x >= x && v.mouse.x < v.x0 && std::fabs(v.mouse.y - edge) <= 3.f &&
        v.mouse.y >= v.y0 && v.mouse.y < v.y1) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
        v.dl->AddRectFilled({x, edge - 1.f}, {x + w - 2.f, edge + 1.f}, kit::color::accent_line);
        if (ImGui::IsMouseDoubleClicked(0)) { t.row_h = 0.f; return; }
        if (v.click()) { drag_start(v, Drag::TrackHeight, ti); g_drag.a = r.body; }
        return;
    }
    if (!hot || v.popup || g_drag.kind != Drag::None) return;
    if (v.click(1)) { track_menu_open(ti); return; }
    if (v.mouse.x >= lx - 12.f || (head && v.mouse.x < x + 29.f)) return;
    if (ImGui::IsMouseDoubleClicked(0)) {
        s_rename = ti;
        s_focus = true;
        snprintf(s_name, sizeof s_name, "%s", t.name.c_str());
    } else if (v.click()) {
        select_none(s);
        s.selected_track = ti;
        // A group row stays put: moving it alone would leave its members behind.
        if (!head) drag_start(v, Drag::TrackOrder, ti);
    }
}

// A folded group shows where its members have clips.
void group_band(View& v, int ti) {
    const Track& t = v.s.tracks[(size_t)ti];
    if (!t.group_collapsed || t.group_children <= 0) return;
    const float y = v.row_y(ti) + 4.f, step = (v.rows[(size_t)ti].body - 8.f) / (float)t.group_children;
    for (int k = 0; k < t.group_children && ti + 1 + k < v.tracks(); ++k)
        for (const Clip& c : v.s.tracks[(size_t)(ti + 1 + k)].clips) {
            const float x0 = std::max(v.x(c.start), v.x0), x1 = std::min(v.x(c.end) - 1.f, v.x1);
            if (x1 > x0) v.dl->AddRectFilled({x0, y + step * (float)k}, {x1, y + step * (float)k + std::max(1.5f, step - 1.5f)},
                                             kit::mix(clip_type_color(c.clip_type), kit::color::floor, 0.25f), 1.5f);
        }
}

bool add_track_row(View& v) {
    const float y = v.row_y(v.tracks());
    if (y >= v.y1) return false;
    const bool hot = v.over && !v.popup && g_drag.kind == Drag::None && v.mouse.x >= v.o.x && v.mouse.x < v.x0 && v.mouse.y >= std::max(y, v.y0) &&
                     v.mouse.y < std::min(y + dim::add_row, v.y1);
    if (hot) v.dl->AddRectFilled({v.o.x, y + 1.f}, {v.x0 - 2.f, y + dim::add_row - 1.f}, kit::color::raised);
    const ImU32 col = hot ? kit::color::text : kit::color::text_3;
    kit::draw_icon(v.dl, ico::plus, {v.o.x + 19.f, y + dim::add_row * 0.5f}, 14.f, col);
    kit::draw_text(v.dl, kit::Text::Label, {v.o.x + 34.f, y}, {v.x0, y + dim::add_row}, col, "Add track");
    if (!hot || !v.click()) return false;
    track_insert(v.s, 0);
    history_push(v.s, "Add track");
    return true;
}

bool drag_tracks(View& v) {
    AppState& s = v.s;
    if (dragging(Drag::TrackHeight)) {
        const float d = v.mouse.y - g_drag.down.y;
        if (std::fabs(d) > 1.f) g_drag.moved = true;
        if (g_drag.moved && g_drag.ti < v.tracks()) s.tracks[(size_t)g_drag.ti].row_h = std::clamp(g_drag.a + d, dim::row_min, dim::row_max);
        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
        if (!ImGui::IsMouseDown(0)) drag_end();
        return true;
    }
    if (!dragging(Drag::TrackOrder)) return false;
    if (g_drag.ti >= v.tracks()) { drag_end(); return false; }
    if (ImGui::IsMouseDown(0)) {
        if (std::fabs(v.mouse.y - g_drag.down.y) > 4.f) g_drag.moved = true;
        if (!g_drag.moved) return false;
        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
        g_drag.gap = 0;
        for (int k = 0; k < v.tracks() && v.mouse.y >= v.row_y(k) + v.rows[(size_t)k].h * 0.5f; ++k) g_drag.gap = k + 1;
        return false;
    }
    const int from = g_drag.ti, to = g_drag.gap > from ? g_drag.gap - 1 : g_drag.gap;
    const bool move = g_drag.moved && g_drag.gap >= 0 && to != from;
    drag_end();
    if (!move) return false;
    auto at = s.tracks.begin();
    if (from < to) std::rotate(at + from, at + from + 1, at + to + 1);
    else           std::rotate(at + to, at + from, at + from + 1);
    s.selected_track = to;
    history_push(s, "Reorder track");
    return true;
}

void track_overlays(View& v) {
    const float right = v.x1;
    auto line = [&](float y) {
        v.dl->AddRectFilled({v.o.x, y - 1.f}, {right, y + 1.f}, kit::color::accent);
        v.dl->AddCircleFilled({v.o.x + 5.f, y}, 4.f, kit::color::accent);
    };
    if (dragging(Drag::TrackOrder) && g_drag.moved && g_drag.gap >= 0 && g_drag.ti < v.tracks()) {
        line(v.row_y(g_drag.gap));
        const float y = v.mouse.y - 15.f, x = v.o.x + 4.f;
        v.dl->AddRectFilled({x, y}, {v.x0 - 6.f, y + 30.f}, kit::color::overlay, 6.f);
        v.dl->AddRect({x, y}, {v.x0 - 6.f, y + 30.f}, kit::color::accent_line, 6.f);
        kit::draw_text(v.dl, kit::Text::Label, {x + 12.f, y}, {v.x0 - 12.f, y + 30.f}, kit::color::text, v.s.tracks[(size_t)g_drag.ti].name);
    }
    if (dragging(Drag::Move) && g_drag.moved && g_drag.gap >= 0) {
        const float y = v.row_y(g_drag.gap);
        line(y);
        pill(v.dl, {v.o.x + 14.f, y - 9.f}, "New track", kit::color::accent, kit::color::on_accent);
    }
}

void empty_hint(View& v) {
    for (auto& t : v.s.tracks) if (!t.clips.empty()) return;
    const ImGuiPayload* p = ImGui::GetDragDropPayload();
    if (p && p->DataType[0]) return;                        // the drop target says it now
    const ImVec2 c{(v.x0 + v.x1) * 0.5f, std::min((v.y0 + v.y1) * 0.5f, v.y1 - 40.f)};
    kit::draw_icon(v.dl, ico::film_strip, {c.x, c.y - 24.f}, 26.f, kit::color::text_3);
    kit::draw_text(v.dl, kit::Text::Strong, {v.x0, c.y - 4.f}, {v.x1, c.y + 16.f}, kit::color::text_2, "Drop a video, a photo or a song here", kit::Align::Center);
    kit::draw_text(v.dl, kit::Text::Caption, {v.x0, c.y + 17.f}, {v.x1, c.y + 35.f}, kit::color::text_3, "Or add something from the library on the left",
                   kit::Align::Center);
}

}  // namespace tl

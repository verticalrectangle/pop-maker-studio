// Named points in the ruler.
#include "internal.h"
#include <algorithm>
#include <cmath>

namespace tl {

namespace {
int  s_rename = -1, s_menu = -1;
bool s_focus = false, s_open = false;
char s_name[64] = {};

void rename(const AppState& s, int i) {
    s_rename = i;
    s_focus = true;
    snprintf(s_name, sizeof s_name, "%s", s.markers[(size_t)i].label.c_str());
}
}  // namespace

void markers(View& v) {
    AppState& s = v.s;
    const float y0 = v.o.y + dim::loop_strip + 3.f, y1 = v.o.y + dim::ruler - 3.f;
    int over = -1;
    v.dl->PushClipRect({v.x0, v.o.y}, {v.x1, v.y1}, true);
    for (int i = 0; i < (int)s.markers.size(); ++i) {
        const Marker& m = s.markers[(size_t)i];
        const float x = kit::snap(v.x(m.time));
        if (x < v.x0 - 200.f || x > v.x1 + 4.f) continue;
        const bool held = dragging(Drag::Marker) && g_drag.idx == i;
        const ImU32 col = m.color | IM_COL32_A_MASK;
        v.dl->AddRectFilled({x, y1}, {x + 1.f, v.y1}, kit::fade(col, held ? 1.f : 0.38f));
        // A flag ends where the next one starts.
        const float next = i + 1 < (int)s.markers.size() ? v.x(s.markers[(size_t)i + 1].time) - 2.f : v.x1;
        const float icon = m.chapter ? 15.f : 0.f;
        float w = m.label.empty() ? 9.f : kit::text_width(kit::Text::Micro, m.label) + 12.f + icon;
        w = std::clamp(w, 6.f, std::max(6.f, next - x));
        const bool hot = v.over && !v.popup && v.mouse.x >= x - 4.f && v.mouse.x <= x + w && v.mouse.y >= y0 && v.mouse.y <= y1 + 3.f;
        if (hot) over = i;
        v.dl->AddRectFilled({x, y0}, {x + w, y1}, hot || held ? kit::mix(col, kit::hex(0xFFFFFF), 0.25f) : col, 4.f, ImDrawFlags_RoundCornersRight);
        if (s_rename == i) continue;
        if (m.chapter && w > 20.f) kit::draw_icon(v.dl, ico::bookmark_simple, {x + 11.f, (y0 + y1) * 0.5f}, 12.f, kit::color::floor, true);
        if (w > 16.f) kit::draw_text(v.dl, kit::Text::Micro, {x + 6.f + icon, y0}, {x + w - 3.f, y1}, kit::color::floor, m.label);
    }
    v.dl->PopClipRect();

    if (over >= 0 && g_drag.kind == Drag::None) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        if (!v.popup && ImGui::IsMouseDoubleClicked(0)) rename(s, over);
        else if (s_rename < 0 && v.click()) { drag_start(v, Drag::Marker, -1, -1, over); g_drag.a = s.markers[(size_t)over].time; }
        else if (v.click(1)) { s_menu = over; s_open = true; }
    }

    if (s_rename >= (int)s.markers.size()) s_rename = -1;
    if (s_rename < 0) return;
    const float w = 130.f, x = std::clamp(v.x(s.markers[(size_t)s_rename].time) + 2.f, v.x0 + 2.f, std::max(v.x0 + 2.f, v.x1 - w - 4.f));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {5.f, 2.f});
    ImGui::SetCursorScreenPos({x, y0 - 2.f});
    ImGui::SetNextItemWidth(w);
    if (s_focus) { ImGui::SetKeyboardFocusHere(); s_focus = false; }
    const bool enter = kit::input_text("##mk_rename", s_name, sizeof s_name, ImGuiInputTextFlags_EnterReturnsTrue);
    const bool escape = ImGui::IsKeyPressed(ImGuiKey_Escape);
    if (enter || (ImGui::IsItemDeactivated() && !escape)) {
        s.markers[(size_t)s_rename].label = s_name;
        history_push(s, "Rename marker");
        s_rename = -1;
    } else if (escape) s_rename = -1;
    ImGui::PopStyleVar();
}

void drag_marker(View& v) {
    if (!dragging(Drag::Marker)) return;
    AppState& s = v.s;
    if (g_drag.idx >= (int)s.markers.size()) { drag_end(); return; }
    Marker& m = s.markers[(size_t)g_drag.idx];
    if (ImGui::IsMouseDown(0)) {
        if (std::fabs(v.mouse.x - g_drag.down.x) > 3.f) g_drag.moved = true;
        if (g_drag.moved)
            m.time = snap_to_frame(s, snap_time(v, std::clamp(g_drag.a + (v.mouse.x - g_drag.down.x) / s.tl_zoom, 0.f, v.dur),
                                                snap_points(v, WithPlayhead | WithBeats | WithEnd)));
        return;
    }
    if (!g_drag.moved) seek_to(s, m.time);
    else {
        std::sort(s.markers.begin(), s.markers.end(), [](const Marker& a, const Marker& b) { return a.time < b.time; });
        history_push(s, "Move marker");
    }
    snap_guide_set(nullptr);
    drag_end();
}

void marker_menu(View& v) {
    AppState& s = v.s;
    if (s_open) { ImGui::OpenPopup("##marker_ctx"); s_open = false; }
    if (!kit::menu_begin("##marker_ctx")) return;
    if (s_menu >= 0 && s_menu < (int)s.markers.size()) {
        Marker& m = s.markers[(size_t)s_menu];
        if (kit::menu_item(ico::pencil_simple, "Rename")) rename(s, s_menu);
        if (kit::menu_item(ico::repeat, "Loop to next marker")) {
            auto n = std::find_if(s.markers.begin(), s.markers.end(), [&](const Marker& o) { return o.time > m.time + 1e-3f; });
            s.loop_in = m.time;
            s.loop_out = n != s.markers.end() ? n->time : v.dur;
            s.loop_play = true;
            history_push(s, "Loop to next marker");
        }
        if (kit::menu_item(ico::repeat, "Start loop here")) {
            s.loop_in = m.time;
            if (s.loop_out <= m.time) s.loop_out = v.dur;
            s.loop_play = true;
            history_push(s, "Set loop start");
        }
        if (kit::menu_item(ico::bookmark_simple, "Chapter point", nullptr, true, m.chapter)) {
            m.chapter = !m.chapter;
            history_push(s, "Toggle chapter");
        }
        kit::menu_line();
        if (kit::menu_item(ico::trash, "Delete", nullptr, true, false, true)) {
            s.markers.erase(s.markers.begin() + s_menu);
            history_push(s, "Delete marker");
        }
    }
    kit::menu_end();
}

}  // namespace tl

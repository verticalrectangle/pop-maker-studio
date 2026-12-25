// One frame of the timeline. The order matters: see timeline/internal.h.
#include "timeline/internal.h"
#include "timeline/filmstrip.h"
#include "perf.h"
#include "waveform.h"
#include <algorithm>
#include <chrono>

int   s_tl_hover_track   = -1;
float s_drop_flash_t     = 0.f;
int   s_drop_flash_track = -1;

bool& timeline_snapping() { static bool on = true; return on; }

namespace tl { bool view_moving(); }

static int s_drawn = -10;               // last frame the timeline was on screen

bool timeline_busy() {
    return ImGui::GetFrameCount() - s_drawn <= 1 && (tl::film_busy() || waveform_busy() || tl::view_moving());
}

void draw_timeline(AppState& state, ImVec2 origin, float total_w, float total_h) {
    using namespace tl;
    const auto began = std::chrono::steady_clock::now();
    s_drawn = ImGui::GetFrameCount();
    g_tl_geom.clips.clear();
    g_tl_geom.lanes.clear();
    normalize_timeline_to_grid(state);
    normalize_track_groups(state);
    film_begin_frame();

    static std::vector<Row> rows;
    View v{.s = state, .dl = ImGui::GetWindowDrawList(), .o = origin, .w = total_w, .h = total_h, .rows = rows};
    v.x0 = origin.x + dim::header;
    v.x1 = origin.x + total_w - dim::bar;
    v.y0 = origin.y + dim::ruler;
    v.y1 = origin.y + total_h - dim::bar;
    v.fps = std::max(1.f, tl_fps(state));
    v.mouse = ImGui::GetIO().MousePos;
    v.popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
    v.over = ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows | ImGuiHoveredFlags_AllowWhenBlockedByActiveItem | ImGuiHoveredFlags_AllowWhenBlockedByPopup) &&
             v.mouse.x >= origin.x && v.mouse.x < origin.x + total_w && v.mouse.y >= origin.y && v.mouse.y < origin.y + total_h;

    view_begin(v);
    rows_build(v);
    rows_scroll(v);
    v.in_rows = v.over && v.mouse.x >= v.x0 && v.mouse.x < v.x1 && v.mouse.y >= v.y0 && v.mouse.y < v.y1;

    const bool clips_changed = drag_clips(v), tracks_changed = drag_tracks(v);
    if (clips_changed || tracks_changed) rows_build(v);
    drag_transition(v);
    drag_fx_lane(v);
    drag_keys(v);
    drag_loop(v);
    drag_marker(v);
    drag_scrub(v);
    drag_scroll(v);
    drag_box(v);

    const int under = v.over && v.mouse.y >= v.y0 && v.mouse.y < v.y1 ? v.row_at(v.mouse.y) : -1;
    s_tl_hover_track = under < v.tracks() ? under : -1;
    const Hit hit = hit_test(v);

    ImDrawList* dl = v.dl;
    dl->AddRectFilled(origin, {origin.x + total_w, origin.y + total_h}, kit::color::floor);
    // Through ImGui, not the draw list, so the window's own clip rectangle follows.
    ImGui::PushClipRect({origin.x, v.y0}, {v.x1, v.y1}, true);
    for (int ti = 0; ti < v.tracks(); ++ti) if (v.rows[(size_t)ti].h > 0.f) track_header(v, ti);
    if (add_track_row(v)) rows_build(v);
    ImGui::PopClipRect();

    ruler_draw(v);
    loop_strip(v);
    beats_draw(v);
    markers(v);
    scrub_press(v);                     // markers take the press first

    ImGui::PushClipRect({v.x0, v.y0}, {v.x1, v.y1}, true);
    fx_scope_draw(v);
    for (int ti = 0; ti < v.tracks(); ++ti) {
        const Row& r = v.rows[(size_t)ti];
        const float y = v.row_y(ti);
        if (r.h <= 0.f || y >= v.y1 || y + r.h <= v.y0) continue;
        if (is_group_head(state.tracks[(size_t)ti])) { group_band(v, ti); continue; }
        clips_draw(v, ti, hit);
        transitions_draw(v, ti, hit);
        lanes_draw(v, ti, hit);
        fx_overlays_draw(v, ti);
        if (s_drop_flash_t > 0.f && s_drop_flash_track == ti)
            dl->AddRectFilled({v.x0, y}, {v.x1, y + r.h}, kit::fade(kit::color::accent, 0.35f * std::min(1.f, s_drop_flash_t / 0.6f)));
    }
    if (s_drop_flash_t > 0.f) s_drop_flash_t -= ImGui::GetIO().DeltaTime;
    empty_hint(v);
    ImGui::PopClipRect();
    past_end_draw(v);

    dl->PushClipRect({v.x0, origin.y}, {v.x1, v.y1}, true);
    snap_guide_draw(v);
    dl->PopClipRect();
    dl->PushClipRect({v.x0 - 7.f, origin.y}, {v.x1, v.y1}, true);       // its head is whole at 0:00 too
    playhead_draw(v);
    dl->PopClipRect();
    dl->PushClipRect({origin.x, v.y0}, {v.x1, v.y1}, true);
    track_overlays(v);
    box_draw(v);
    drag_overlays(v);
    library_drops(v);
    dl->PopClipRect();
    scrollbars(v);

    hover_feedback(v, hit);
    press(v, hit);
    menus(v);
    couple_tick(state);
    view_end(v);
    perf::record(perf::S_TIMELINE, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count());
}

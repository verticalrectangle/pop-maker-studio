// What is under the pointer, selection, and what a press starts.
#include "internal.h"
#include "../panel_clip.h"
#include <imgui_internal.h>
#include <algorithm>
#include <cmath>
#include <set>

namespace tl {

DragState g_drag;
static std::set<std::pair<int, int>> s_kept;     // Box with Ctrl or Shift: what was selected before

void drag_start(const View& v, Drag kind, int ti, int ci, int idx) {
    g_drag = {};
    g_drag.kind = kind;
    g_drag.ti = ti;
    g_drag.ci = ci;
    g_drag.idx = idx;
    g_drag.down = v.mouse;
}
void drag_end() {
    g_drag = {};
    snap_guide_set(nullptr);
}

bool valid_clip(const AppState& s, int ti, int ci) {
    return ti >= 0 && ti < (int)s.tracks.size() && ci >= 0 && ci < (int)s.tracks[(size_t)ti].clips.size();
}

// ── Selection ────────────────────────────────────────────────────────────────

// Clips selected from the canvas or by the agent set only the single selection.
bool selected(const AppState& s, int ti, int ci) {
    return s.clip_selection.empty() ? s.selected_track == ti && s.selected_clip == ci : s.clip_selection.count({ti, ci}) > 0;
}
void select_only(AppState& s, int ti, int ci) {
    s.clip_selection = {{ti, ci}};
    s.selected_track = ti;
    s.selected_clip = ci;
}
void select_none(AppState& s) {
    s.clip_selection.clear();
    s.selected_track = s.selected_clip = -1;
}
void select_groups(AppState& s) {
    std::set<int> groups;
    for (auto [t, c] : s.clip_selection)
        if (valid_clip(s, t, c) && s.tracks[(size_t)t].clips[(size_t)c].group_id) groups.insert(s.tracks[(size_t)t].clips[(size_t)c].group_id);
    if (groups.empty()) return;
    for (int t = 0; t < (int)s.tracks.size(); ++t)
        for (int c = 0; c < (int)s.tracks[(size_t)t].clips.size(); ++c)
            if (groups.count(s.tracks[(size_t)t].clips[(size_t)c].group_id)) s.clip_selection.insert({t, c});
}

// ── Hit test ─────────────────────────────────────────────────────────────────

static Hit clip_part(const View& v, int ti, int ci, const Box& b) {
    Hit h{.kind = Hit::ClipBody, .ti = ti, .ci = ci};
    const Track& t = v.s.tracks[(size_t)ti];
    const float left = std::max(b.cx0, v.x0);
    if (b.fx < b.y1 && v.mouse.y >= b.fx) {
        h.kind = v.mouse.x < left + dim::toggle ? Hit::FxToggle : Hit::FxBar;
        h.idx = fx_bar_at(v, ti, ci, b, v.mouse.x);
        return h;
    }
    if (is_fx(t.clips[(size_t)ci]) && v.mouse.x >= left + 8.f && v.mouse.x < left + dim::toggle + 2.f && lane_count(v, ti, ci) > 0) { h.kind = Hit::FxToggle; return h; }
    if (key_strip_hit(v, ti, ci, b, h.time)) { h.kind = Hit::Key; return h; }
    if (t.locked) return h;
    // Narrow clips keep a middle to grab.
    const float w = b.cx1 - b.cx0, reach = w >= 36.f ? dim::edge : w >= 12.f ? w / 3.f : 0.f;
    if (v.mouse.x < b.cx0 + reach)       h.kind = Hit::ClipStart;
    else if (v.mouse.x >= b.cx1 - reach) h.kind = Hit::ClipEnd;
    return h;
}

static Hit lane_part(const View& v, int ti, float y) {
    static std::vector<Lane> lanes;
    const auto& clips = v.s.tracks[(size_t)ti].clips;
    for (int ci = (int)clips.size() - 1; ci >= 0; --ci) {
        const Clip& c = clips[(size_t)ci];
        if (!c.fx_expanded || v.mouse.x < v.x(c.start) - 6.f || v.mouse.x > v.x(c.end) + 6.f || lanes_of(v, ti, ci, lanes) <= 0.f) continue;
        for (const Lane& l : lanes) {
            if (y < l.y - 1.f || y >= l.y + l.h + 1.f) continue;
            const float x0 = v.x(l.t0), x1 = v.x(l.t1), left = std::max(x0, v.x0);
            if (v.mouse.x < x0 - 4.f || v.mouse.x > x1 + 4.f) return {};
            Hit h{.kind = Hit::LaneBody, .ti = ti, .ci = ci};
            h.lane = l;
            if (l.can_open && v.mouse.x < left + 17.f) { h.kind = Hit::LaneToggle; return h; }
            const Clip& owner = clips[(size_t)l.owner];
            std::vector<Pose> poses;
            const Clip& keys = l.entry >= 0 ? owner.fx_chain[(size_t)l.entry] : owner;
            if (l.kind == Lane::Value) for (auto& k : keys.ktracks.at(*l.prop).keys) poses.push_back({k.time, 1});
            else if (l.entry >= 0 || l.kind == Lane::Clip) poses_of(keys, poses);
            float best = 8.f;
            for (const Pose& p : poses)
                if (float d = std::fabs(v.mouse.x - v.x(owner.start + p.time)); d < best) { best = d; h.kind = Hit::LaneKey; h.time = p.time; }
            if (h.kind == Hit::LaneKey || l.kind != Lane::Effect || l.entry < 0) return h;
            const float reach = std::min(6.f, (x1 - x0) * 0.25f);
            if (v.mouse.x < x0 + reach)       h.kind = Hit::LaneStart;
            else if (v.mouse.x > x1 - reach)  h.kind = Hit::LaneEnd;
            return h;
        }
    }
    return {};
}

Hit hit_test(const View& v) {
    Hit h;
    if (!v.in_rows || v.popup || g_drag.kind != Drag::None) return h;
    const int ti = v.row_at(v.mouse.y);
    if (ti >= v.tracks() || is_group_head(v.s.tracks[(size_t)ti])) return h;
    const Row& r = v.rows[(size_t)ti];
    const float y = v.mouse.y - v.row_y(ti);
    if (y >= r.body) return lane_part(v, ti, y - r.body);
    const Track& t = v.s.tracks[(size_t)ti];
    if (!t.locked && transition_hit(v, ti, h)) return h;
    Box b;
    for (int pass = 0; pass < 2; ++pass)                    // loose effects lie on top
        for (int ci = (int)t.clips.size() - 1; ci >= 0; --ci) {
            const Clip& c = t.clips[(size_t)ci];
            if (is_fx(c) != (pass == 0) || (r.attached && r.host[(size_t)ci] >= 0)) continue;
            if (v.mouse.x < v.x(c.start) || v.mouse.x >= v.x(c.end) || !clip_box(v, ti, ci, b) || v.mouse.y < b.y0 || v.mouse.y >= b.y1) continue;
            return clip_part(v, ti, ci, b);
        }
    return h;
}

void hover_feedback(const View& v, const Hit& hit) {
    if (dragging(Drag::TrimStart) || dragging(Drag::TrimEnd) || dragging(Drag::CutStart) || dragging(Drag::CutEnd) || dragging(Drag::FxStart) ||
        dragging(Drag::FxEnd)) { ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW); return; }
    if (dragging(Drag::Lyric)) { ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll); return; }
    if (hit.kind == Hit::None) return;
    const AppState& s = v.s;
    const Track& t = s.tracks[(size_t)hit.ti];
    const bool still = ImGui::GetIO().MouseDelta.x == 0.f && ImGui::GetIO().MouseDelta.y == 0.f && !ImGui::IsMouseDown(0);
    switch (hit.kind) {
        case Hit::ClipStart: case Hit::ClipEnd: case Hit::CutStart: case Hit::CutEnd: case Hit::LaneStart: case Hit::LaneEnd:
            if (!t.locked) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
            break;
        case Hit::FxToggle: case Hit::FxBar: case Hit::LaneToggle: case Hit::CutAdd: case Hit::CutBody: case Hit::Key: case Hit::LaneKey:
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            break;
        default: break;
    }
    if (!still) return;
    switch (hit.kind) {
        case Hit::CutAdd:  tip("Add transition"); break;
        case Hit::CutBody: {
            const Clip& a = t.clips[(size_t)hit.ci];
            tip("%.2f s before the cut, %.2f s after\nClick to change, right-click to remove", a.transition_pre, a.transition_post);
            break;
        }
        case Hit::Key:     key_tip(t.clips[(size_t)hit.ci], hit.time); break;
        case Hit::LaneKey: {
            const Clip& owner = t.clips[(size_t)hit.lane.owner];
            const Clip& keys = hit.lane.entry >= 0 ? owner.fx_chain[(size_t)hit.lane.entry] : owner;
            if (hit.lane.kind != Lane::Value) { key_tip(keys, hit.time); break; }
            const PropTrack& p = keys.ktracks.at(*hit.lane.prop);
            if (int i = p.find_nearest(hit.time, 0.02f); i >= 0) tip("%s  %.3f", prop_title(*hit.lane.prop), p.keys[(size_t)i].value);
            break;
        }
        case Hit::FxToggle: tip("%s", t.clips[(size_t)hit.ci].fx_expanded ? "Hide the timing of effects" : "Show the timing of effects"); break;
        case Hit::FxBar:    if (hit.idx >= 0) tip("%s", fx_title(t.clips[(size_t)hit.idx]).c_str()); break;
        default: break;
    }
}

// ── Presses ──────────────────────────────────────────────────────────────────

void clip_press(View& v, int ti, int ci, Drag kind) {
    AppState& s = v.s;
    const Track& t = s.tracks[(size_t)ti];
    const Clip& c = t.clips[(size_t)ci];
    const ImGuiIO& io = ImGui::GetIO();
    const std::pair<int, int> me{ti, ci};
    bool collapse = false;
    if (io.KeyCtrl) {
        if (s.clip_selection.erase(me)) {
            if (!io.KeyAlt && c.group_id)
                std::erase_if(s.clip_selection, [&](auto& p) {
                    return valid_clip(s, p.first, p.second) && s.tracks[(size_t)p.first].clips[(size_t)p.second].group_id == c.group_id;
                });
        } else s.clip_selection.insert(me);
    } else if (io.KeyShift && valid_clip(s, s.selected_track, s.selected_clip)) {
        // Everything that starts between the last selected clip and this one.
        const float from = s.tracks[(size_t)s.selected_track].clips[(size_t)s.selected_clip].start;
        const auto [lo, hi] = std::minmax(from, c.start);
        for (int a = 0; a < v.tracks(); ++a)
            for (int b = 0; b < (int)s.tracks[(size_t)a].clips.size(); ++b) {
                const float at = s.tracks[(size_t)a].clips[(size_t)b].start;
                if (at >= lo && at <= hi && !(v.rows[(size_t)a].attached && v.rows[(size_t)a].host[(size_t)b] >= 0)) s.clip_selection.insert({a, b});
            }
    } else if (!s.clip_selection.count(me)) {
        s.clip_selection = {me};
    } else collapse = true;             // keep the selection for a drag; a plain click picks this one
    if (!io.KeyAlt) select_groups(s);
    s.selected_track = ti;
    s.selected_clip = ci;

    snprintf(s_edit_buf, sizeof s_edit_buf, "%s", c.text.c_str());
    // One click keeps the keyboard on the timeline, so Delete, S and undo work
    // on a title too; two open it for typing.
    s_edit_focus_next = ImGui::IsMouseDoubleClicked(0) && s.clip_selection.size() == 1 &&
                        (c.clip_type == ClipType::Text || c.clip_type == ClipType::Lyrics || c.clip_type == ClipType::Subtitle);

    if (t.locked) return;
    if (kind == Drag::Move && t.kind != TrackKind::Normal) {
        // Lines of a lyrics track slide between their neighbours.
        if (c.clip_type != ClipType::Lyrics) return;
        kind = Drag::Lyric;
    }
    drag_start(v, kind, ti, ci);
    g_drag.a = c.start;
    g_drag.b = c.end;
    g_drag.c = kind == Drag::TrimStart || kind == Drag::TrimEnd ? c.in_point : v.t(v.mouse.x) - c.start;
    g_drag.collapse = collapse;
    if (kind == Drag::Move) {
        g_drag.clips.push_back({ti, ci, c.start, c.end});
        for (auto [a, b] : s.clip_selection)
            if (std::pair{a, b} != me && valid_clip(s, a, b) && !s.tracks[(size_t)a].locked) {
                const Clip& o = s.tracks[(size_t)a].clips[(size_t)b];
                g_drag.clips.push_back({a, b, o.start, o.end});
            }
    }
}

void press(View& v, const Hit& hit) {
    AppState& s = v.s;
    if (ImGui::IsKeyPressed(ImGuiKey_Escape) && !v.popup && !track_renaming() && s.crop_edit_track < 0) {
        if (g_drag.kind != Drag::None) drag_cancel(v);
        else select_none(s);
    }
    if (g_drag.kind != Drag::None) return;
    if (v.click(1) && v.in_rows) {
        switch (hit.kind) {
            case Hit::None: empty_menu_open(v, v.row_at(v.mouse.y)); break;
            case Hit::CutAdd: break;
            case Hit::CutStart: case Hit::CutEnd: case Hit::CutBody: {
                Clip& a = s.tracks[(size_t)hit.ti].clips[(size_t)hit.ci];
                a.transition_type = TransitionType::None;
                a.transition_pre = a.transition_post = 0.f;
                history_push(s, "Remove transition");
                break;
            }
            case Hit::LaneBody: case Hit::LaneStart: case Hit::LaneEnd: case Hit::LaneToggle: case Hit::LaneKey: lane_menu(v, hit); break;
            case Hit::Key: key_menu_open(hit.ti, hit.ci, -1, hit.time); break;
            case Hit::FxBar:
                select_only(s, hit.ti, hit.ci);
                if (hit.idx >= 0) attached_menu_open(hit.ti, hit.idx);
                break;
            default: clip_menu_open(v, hit.ti, hit.ci);
        }
        return;
    }
    if (!v.click()) return;
    if (!v.in_rows) {
        // Below the names: the same as clicking empty space.
        if (v.mouse.x < v.x0 && v.mouse.y >= v.y0 && v.mouse.y < v.y1 && v.row_at(v.mouse.y) >= v.tracks() && !ImGui::IsAnyItemActive()) select_none(s);
        return;
    }
    switch (hit.kind) {
        case Hit::None: {
            if (ImGui::IsAnyItemActive()) return;
            const bool add = ImGui::GetIO().KeyCtrl || ImGui::GetIO().KeyShift;
            s_kept.clear();
            if (add) s_kept = s.clip_selection;
            else select_none(s);
            drag_start(v, Drag::Box);
            // In timeline units, so the corner stays put while the view scrolls.
            g_drag.a = v.t(v.mouse.x);
            g_drag.b = v.mouse.y - v.y0 + s.tl_v_scroll;
            break;
        }
        case Hit::ClipBody:  clip_press(v, hit.ti, hit.ci, Drag::Move); break;
        case Hit::ClipStart: clip_press(v, hit.ti, hit.ci, Drag::TrimStart); break;
        case Hit::ClipEnd:   clip_press(v, hit.ti, hit.ci, Drag::TrimEnd); break;
        case Hit::Key:       key_press(v, hit.ti, hit.ci, hit.time); break;
        case Hit::FxToggle:
            if (!s.tracks[(size_t)hit.ti].locked) {
                Clip& c = s.tracks[(size_t)hit.ti].clips[(size_t)hit.ci];
                c.fx_expanded = !c.fx_expanded;
            }
            break;
        case Hit::FxBar:
            // The bar is part of its clip: it selects and drags the clip, and shows the effects.
            clip_press(v, hit.ti, hit.ci, Drag::Move);
            if (hit.idx >= 0)
                request_panel_view(fx_brick_is_audio_kind(s.tracks[(size_t)hit.ti].clips[(size_t)hit.idx]) ? PanelView::HostAudioFX : PanelView::HostFX);
            break;
        case Hit::CutAdd: case Hit::CutStart: case Hit::CutEnd: case Hit::CutBody: transition_press(v, hit); break;
        default: lane_press(v, hit);
    }
}

// ── Box selection ────────────────────────────────────────────────────────────

static ImRect box_rect(const View& v) {
    const float x = v.x(g_drag.a), y = g_drag.b + v.y0 - v.s.tl_v_scroll;
    const ImVec2 m{std::clamp(v.mouse.x, v.x0, v.x1), std::clamp(v.mouse.y, v.y0, v.y1)};
    return {std::min(x, m.x), std::min(y, m.y), std::max(x, m.x), std::max(y, m.y)};
}

void drag_box(View& v) {
    if (!dragging(Drag::Box)) return;
    AppState& s = v.s;
    const ImRect r = box_rect(v);
    if (r.GetWidth() > 4.f || r.GetHeight() > 4.f) g_drag.moved = true;
    if (g_drag.moved) {
        s.clip_selection = s_kept;
        const float t0 = v.t(r.Min.x), t1 = v.t(r.Max.x);
        for (int ti = v.row_at(r.Min.y); ti < v.tracks() && v.row_y(ti) <= r.Max.y; ++ti)
            for (int ci = 0; ci < (int)s.tracks[(size_t)ti].clips.size(); ++ci) {
                const Clip& c = s.tracks[(size_t)ti].clips[(size_t)ci];
                const Row& row = v.rows[(size_t)ti];
                if (row.h > 0.f && c.end > t0 && c.start < t1 && !(row.attached && row.host[(size_t)ci] >= 0)) s.clip_selection.insert({ti, ci});
            }
        select_groups(s);
    }
    if (ImGui::IsMouseDown(0)) return;
    if (!s.clip_selection.empty()) std::tie(s.selected_track, s.selected_clip) = *s.clip_selection.begin();
    drag_end();
}

void box_draw(const View& v) {
    if (!dragging(Drag::Box) || !g_drag.moved) return;
    const ImRect r = box_rect(v);
    v.dl->AddRectFilled(r.Min, r.Max, kit::fade(kit::color::accent, 0.12f), 2.f);
    v.dl->AddRect(r.Min, r.Max, kit::color::accent_line, 2.f);
    const size_t n = v.s.clip_selection.size();
    if (n > 1) pill(v.dl, {v.mouse.x + 12.f, v.mouse.y + 12.f}, std::to_string(n) + " clips", kit::color::overlay, kit::color::text);
}

}  // namespace tl

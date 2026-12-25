// Zoom, scrolling and row positions.
#include "internal.h"
#include <algorithm>
#include <cmath>

namespace tl {

namespace {

// Zoom eases toward `goal` around a fixed point on screen.
struct { float goal = 0.f, at_t = 0.f, at_px = 0.f; } s_zoom;
struct { float zoom = -1.f, scroll = 0.f, floor = 0.f, playhead = -1.f; bool playing = false; } s_last;   // previous frame
float s_glide = -1.f;                   // scroll position on its way to
bool  s_hands_on = false;               // scrolled away during playback: stop following

float ease(float rate) { return 1.f - std::exp(-std::min(ImGui::GetIO().DeltaTime, 0.1f) * rate); }

float scroll_max(const View& v) { return std::max(0.f, v.dur * v.s.tl_zoom - (v.x1 - v.x0) + v.margin); }

void user_scroll(View& v, float to) {
    v.s.tl_scroll = std::clamp(to, 0.f, std::max(scroll_max(v), v.s.tl_scroll));
    s_glide = -1.f;
    s_hands_on = v.s.playing;
}

void keep_in_view(View& v, float t) {
    const float w = v.x1 - v.x0, px = v.x(t) - v.x0;
    if (px < 0.f || px > w - 8.f) s_glide = std::clamp(t * v.s.tl_zoom - w * 0.3f, 0.f, scroll_max(v));
}

void follow(View& v) {
    AppState& s = v.s;
    const float w = v.x1 - v.x0, px = v.x(s.playhead) - v.x0;
    if (s.playing != s_last.playing) s_hands_on = false;
    if (s.playing) {
        if (px >= 0.f && px < w * 0.7f) s_hands_on = false;
        if (s_hands_on || g_drag.kind != Drag::None) return;
        if (px < 0.f || px > w) keep_in_view(v, s.playhead);
        else if (s_glide < 0.f && px > w * 0.75f)
            s.tl_scroll = std::min(scroll_max(v), s.tl_scroll + (px - w * 0.75f) * ease(10.f));
    } else if (s_last.playhead >= 0.f && s.playhead != s_last.playhead && !dragging(Drag::Scrub)) {
        keep_in_view(v, s.playhead);
    }
}

// A drag held near an edge moves the view under it, faster the further out.
void auto_scroll(View& v) {
    const bool drop = ImGui::GetDragDropPayload() != nullptr && v.over;
    if (!drop && (g_drag.kind == Drag::None || !ImGui::IsMouseDragging(0))) return;
    AppState& s = v.s;
    const float dt = ImGui::GetIO().DeltaTime;
    auto depth = [](float at, float lo, float hi, float inset) {
        float d = at < lo + inset ? at - (lo + inset) : at > hi - inset ? at - (hi - inset) : 0.f;
        return std::clamp(d, -160.f, 160.f) * 8.f;
    };
    switch (g_drag.kind) {
        case Drag::ScrollX: case Drag::ScrollY: case Drag::Pan: case Drag::TrackHeight: return;
        default: break;
    }
    // A trimmed edge stops at the margin, so there is always room ahead of it;
    // it may run past the end of the project.
    const bool trim = dragging(Drag::TrimStart) || dragging(Drag::TrimEnd);
    if (!dragging(Drag::TrackOrder)) {
        float dx = depth(v.mouse.x, v.x0, v.x1, trim ? v.margin : 28.f) * dt;
        if (dx != 0.f) {
            float to = s.tl_scroll + dx;
            if (!trim) to = std::min(to, std::max(scroll_max(v), s.tl_scroll));
            s.tl_scroll = std::max(0.f, to);
            s_glide = -1.f;
        }
    }
    if (drop || dragging(Drag::Move) || dragging(Drag::Box) || dragging(Drag::TrackOrder))
        s.tl_v_scroll += depth(v.mouse.y, v.y0, v.y1, 14.f) * dt;       // limited in rows_scroll()
}

void row_size(const Track& t, bool attached, float& want, float& least) {
    if (is_group_head(t)) { want = least = 30.f; return; }
    want = t.clips.empty() ? 40.f : 36.f;
    least = 28.f;
    for (const Clip& c : t.clips) {
        if (clip_is_videolike_type(c.clip_type)) { want = 62.f; least = 44.f; break; }
        if (c.clip_type == ClipType::Audio || c.clip_type == ClipType::Record) { want = 52.f; least = 38.f; }
    }
    if (attached) { want += dim::fx_bar; least += dim::fx_bar; }
}

void find_hosts(const AppState& s, int ti, Row& r) {
    const auto& clips = s.tracks[(size_t)ti].clips;
    r.attached = false;
    for (size_t i = 0; i < clips.size(); ++i) {
        const Clip& c = clips[i];
        if (!c.fx_coupled || !is_fx(c)) continue;
        int host = -1;
        // An attached effect spans exactly its clip, so comparing times first
        // keeps the string comparison to one candidate.
        for (size_t k = 0; k < clips.size(); ++k)
            if (clips[k].start == c.start && clips[k].end == c.end && !is_fx(clips[k]) &&
                fx_host_fingerprint(clips[k]) == c.fx_host_sid) { host = (int)k; break; }
        if (host < 0) host = fx_coupled_host(s, ti, c);
        if (host < 0) continue;
        if (!r.attached) { r.attached = true; r.host.assign(clips.size(), -1); r.carries.assign(clips.size(), 0); }
        r.host[i] = host;
        r.carries[(size_t)host] = 1;
    }
}

}  // namespace

float View::row_y(int ti) const {
    float y = ti < (int)rows.size() ? rows[(size_t)ti].y : rows.empty() ? 0.f : rows.back().y + rows.back().h;
    return y0 - s.tl_v_scroll + y;
}

int View::row_at(float y) const {
    for (int i = 0; i < (int)rows.size(); ++i)
        if (y < row_y(i) + rows[(size_t)i].h) return i;
    return (int)rows.size();
}

void view_begin(View& v) {
    AppState& s = v.s;
    const float w = v.x1 - v.x0;
    s.tl_clip_area_w = w;
    v.dur = s.duration > 0.05f ? std::max(s.duration, 1.f) : 30.f;        // an empty project shows half a minute
    v.margin = std::clamp(w * 0.05f, 24.f, 64.f);

    // The whole project always fits at the far end of the zoom range. The limit
    // moves with the project length, but never under a drag: trimming the last
    // clip would rescale everything beneath the pointer.
    const float floor = std::max(0.02f, (w - v.margin) / v.dur);
    s.tl_zoom_min = floor;
    const bool set_outside = s_last.zoom > 0.f && s.tl_zoom != s_last.zoom;
    if (set_outside) {
        s_zoom.goal = 0.f;
        // Buttons and shortcuts change only the zoom: keep the playhead, or the middle, in place.
        if (s.tl_scroll == s_last.scroll && s.tl_zoom > floor * 1.001f) {
            float px = s.playhead * s_last.zoom - s.tl_scroll;
            if (px < 0.f || px > w) px = w * 0.5f;
            float target = s.tl_zoom;
            s.tl_zoom = s_last.zoom;
            s_zoom = {target, (px + s.tl_scroll) / s_last.zoom, px};
        }
    }
    if (!dragging_clip()) {
        const bool fitted = !set_outside && s_zoom.goal <= 0.f && s_last.zoom > 0.f && s_last.zoom <= s_last.floor * 1.0005f;
        if (s.tl_zoom < floor || (fitted && s.tl_zoom != floor)) {
            s.tl_zoom += (floor - s.tl_zoom) * ease(14.f);
            if (std::fabs(s.tl_zoom - floor) < floor * 0.002f) s.tl_zoom = floor;
            s_glide = -1.f;
        }
    }
    // A clip was added past the visible part: zoom out until it shows, never in.
    if (s.tl_zoom_to_fit_end > 0.f) {
        float least = std::max(0.02f, (w - v.margin) / std::max(v.dur, s.tl_zoom_to_fit_end));
        float zoom = std::max(least, std::min(w / (s.tl_zoom_to_fit_end * 1.15f), dim::zoom_max));
        if (zoom < s.tl_zoom) s_zoom = {zoom, s.tl_scroll / s.tl_zoom, 0.f};
        s.tl_zoom_to_fit_end = 0.f;
    }
    if (s_zoom.goal > 0.f) {
        float k = std::log(s_zoom.goal / s.tl_zoom);
        s.tl_zoom = std::fabs(k) < 0.002f ? s_zoom.goal : s.tl_zoom * std::exp(k * ease(26.f));
        s.tl_scroll = std::clamp(s_zoom.at_t * s.tl_zoom - s_zoom.at_px, 0.f, scroll_max(v));
        if (s.tl_zoom == s_zoom.goal) s_zoom.goal = 0.f;
        s_glide = -1.f;
    }
    auto_scroll(v);
    follow(v);
    if (s_glide >= 0.f) {
        s.tl_scroll += (s_glide - s.tl_scroll) * ease(14.f);
        if (std::fabs(s_glide - s.tl_scroll) < 0.5f) { s.tl_scroll = s_glide; s_glide = -1.f; }
    }
    if (g_drag.kind == Drag::None) {
        const float most = scroll_max(v);
        if (s.tl_scroll > most) s.tl_scroll = s.tl_scroll - most < 0.5f ? most : s.tl_scroll + (most - s.tl_scroll) * ease(14.f);
    }
}

void view_end(View& v) { s_last = {v.s.tl_zoom, v.s.tl_scroll, v.s.tl_zoom_min, v.s.playhead, v.s.playing}; }

bool view_moving() { return s_zoom.goal > 0.f || s_glide >= 0.f; }

void rows_build(View& v) {
    AppState& s = v.s;
    const int n = v.tracks();
    v.rows.resize((size_t)n);
    int head = -1, members = 0;
    float want = 0.f, least = 0.f, fixed = dim::add_row;
    for (int i = 0; i < n; ++i) {
        const Track& t = s.tracks[(size_t)i];
        Row& r = v.rows[(size_t)i];
        r.head = -1;
        if (is_group_head(t)) { head = i; members = t.group_children; }
        else if (members > 0) { r.head = head; --members; }
        find_hosts(s, i, r);
        r.body = r.h = 0.f;
        if (r.head >= 0 && s.tracks[(size_t)r.head].group_collapsed) continue;
        for (int c = 0; c < (int)t.clips.size(); ++c)
            if (t.clips[(size_t)c].fx_expanded) {
                static std::vector<Lane> lanes;
                if (float h = lanes_of(v, i, c, lanes); h > 0.f) r.h = std::max(r.h, h + 4.f);
            }
        fixed += r.h;
        if (t.row_h > 0.f) { r.body = std::clamp(t.row_h, dim::row_min, dim::row_max); fixed += r.body; continue; }
        float a, b;
        row_size(t, r.attached, a, b);
        want += a;
        least += b;
    }
    // Rows without a height of their own shrink a little before they scroll.
    const float room = v.y1 - v.y0 - fixed;
    const float k = want > least ? std::clamp((room - least) / (want - least), 0.f, 1.f) : 1.f;
    float y = 0.f;
    for (int i = 0; i < n; ++i) {
        Row& r = v.rows[(size_t)i];
        const Track& t = s.tracks[(size_t)i];
        const bool folded = r.head >= 0 && s.tracks[(size_t)r.head].group_collapsed;
        if (!folded && r.body <= 0.f) {
            float a, b;
            row_size(t, r.attached, a, b);
            r.body = kit::snap(b + (a - b) * k);
        }
        r.h += r.body;
        r.y = y;
        y += r.h;
    }
    v.rows_h = y + dim::add_row;
}

void rows_scroll(View& v) {
    AppState& s = v.s;
    ImGuiIO& io = ImGui::GetIO();
    const float w = v.x1 - v.x0, h = v.y1 - v.y0, most = std::max(0.f, v.rows_h - h);

    if (v.over && !v.popup) {
        const bool rows = v.mouse.y >= v.y0 && v.mouse.y < v.y1;
        if (io.MouseWheelH != 0.f) user_scroll(v, s.tl_scroll - io.MouseWheelH * 60.f);
        if (io.MouseWheel != 0.f) {
            if (io.KeyCtrl) {
                float px = std::clamp(v.mouse.x - v.x0, 0.f, w);
                float goal = (s_zoom.goal > 0.f ? s_zoom.goal : s.tl_zoom) * std::pow(1.15f, io.MouseWheel);
                s_zoom = {std::clamp(goal, s.tl_zoom_min, dim::zoom_max), v.t(v.x0 + px), px};
                s_hands_on = s.playing;
            } else if (io.KeyShift || !rows || most <= 0.f) {
                user_scroll(v, s.tl_scroll - io.MouseWheel * 60.f);
            } else {
                s.tl_v_scroll -= io.MouseWheel * 44.f;
            }
        }
    }

    // Show the selected clip (picked on the canvas, or just added).
    if (s.request_scroll_to_clip && valid_clip(s, s.selected_track, s.selected_clip)) {
        s.request_scroll_to_clip = false;
        const Clip& c = s.tracks[(size_t)s.selected_track].clips[(size_t)s.selected_clip];
        const float a = c.start * s.tl_zoom, b = c.end * s.tl_zoom, pad = 40.f;
        if (a - s.tl_scroll < pad || b - a > w - pad * 2.f) s_glide = std::max(0.f, a - pad);
        else if (b - s.tl_scroll > w - pad) s_glide = b - w + pad;
        const Row& r = v.rows[(size_t)s.selected_track];
        if (r.y < s.tl_v_scroll) s.tl_v_scroll = r.y;
        else if (r.y + r.h > s.tl_v_scroll + h) s.tl_v_scroll = r.y + r.h - h;
    }
    s.tl_v_scroll = std::clamp(s.tl_v_scroll, 0.f, most);
}

bool clip_box(const View& v, int ti, int ci, Box& b) {
    const Clip& c = v.s.tracks[(size_t)ti].clips[(size_t)ci];
    b.cx0 = v.x(c.start);
    b.cx1 = std::max(v.x(c.end), b.cx0 + 2.f);
    if (b.cx1 < v.x0 || b.cx0 > v.x1) return false;
    const Row& r = v.rows[(size_t)ti];
    const float y = v.row_y(ti);
    b.y0 = y + dim::pad;
    b.y1 = y + r.body - dim::pad;
    if (b.y1 <= v.y0 || b.y0 >= v.y1) return false;
    b.x0 = std::max(b.cx0, v.x0 - 12.f);
    b.x1 = std::min(b.cx1 - kit::px(), v.x1 + 12.f);
    b.fx = r.attached && r.carries[(size_t)ci] ? b.y1 - dim::fx_bar : b.y1;
    return true;
}

// ── Scrollbars ───────────────────────────────────────────────────────────────

void scrollbars(View& v) {
    AppState& s = v.s;
    const float bottom = v.o.y + v.h;
    v.dl->AddRectFilled({v.o.x, v.y1}, {v.o.x + v.w, bottom}, kit::color::panel);
    v.dl->AddRectFilled({v.x1, v.y0}, {v.x1 + dim::bar, v.y1}, kit::color::panel);

    auto bar = [&](bool across, float lo, float hi, float at, float most, float share, Drag kind) {
        const float len = hi - lo, thumb = std::max(24.f, len * share), travel = std::max(1.f, len - thumb);
        const float a = lo + (most > 0.f ? at / most : 0.f) * travel, m = across ? v.mouse.x : v.mouse.y;
        const float c0 = across ? v.y1 : v.x1, off = across ? v.mouse.y : v.mouse.x;
        const bool in = v.over && off >= c0 && off < c0 + dim::bar && m >= lo && m < hi, held = dragging(kind);
        if (in && v.click() && g_drag.kind == Drag::None) {
            // A press beside the thumb brings it under the pointer first.
            float from = m >= a && m < a + thumb ? at : std::clamp((m - lo - thumb * 0.5f) / travel, 0.f, 1.f) * most;
            drag_start(v, kind);
            g_drag.a = from;
        }
        if (held || dragging(kind)) { g_drag.b = most; g_drag.c = travel; }
        const float hot = kit::anim(ImGui::GetID(across ? "##sx" : "##sy"), in || held);
        const ImU32 col = kit::mix(kit::color::active, kit::color::text_3, hot);
        const float inset = 3.f - hot;
        if (across) v.dl->AddRectFilled({a, c0 + inset}, {a + thumb, c0 + dim::bar - inset}, col, 99.f);
        else        v.dl->AddRectFilled({c0 + inset, a}, {c0 + dim::bar - inset, a + thumb}, col, 99.f);
    };
    const float w = v.x1 - v.x0, h = v.y1 - v.y0;
    const float across = v.dur * s.tl_zoom + v.margin;
    if (across > w + 1.f || s.tl_scroll > 0.f)
        bar(true, v.x0, v.x1, s.tl_scroll, std::max(1.f, std::max(across - w, s.tl_scroll)), w / std::max(across, s.tl_scroll + w), Drag::ScrollX);
    if (v.rows_h > h + 1.f)
        bar(false, v.y0, v.y1, s.tl_v_scroll, v.rows_h - h, h / v.rows_h, Drag::ScrollY);
}

void drag_scroll(View& v) {
    AppState& s = v.s;
    const float dx = v.mouse.x - g_drag.down.x, dy = v.mouse.y - g_drag.down.y;
    if (dragging(Drag::ScrollX)) {
        if (g_drag.c > 0.f) user_scroll(v, g_drag.a + dx * g_drag.b / g_drag.c);
    } else if (dragging(Drag::ScrollY)) {
        if (g_drag.c > 0.f) s.tl_v_scroll = g_drag.a + dy * g_drag.b / g_drag.c;
    } else if (dragging(Drag::Pan)) {
        user_scroll(v, g_drag.a - dx);
        s.tl_v_scroll = g_drag.b - dy;
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        if (!ImGui::IsMouseDown(2)) drag_end();
        return;
    } else if (v.over && !v.popup && ImGui::IsMouseClicked(2) && g_drag.kind == Drag::None) {
        drag_start(v, Drag::Pan);
        g_drag.a = s.tl_scroll;
        g_drag.b = s.tl_v_scroll;
        return;
    } else return;
    if (!ImGui::IsMouseDown(0)) drag_end();
}

}  // namespace tl

// The time ruler, the loop region, beats and the playhead.
#include "internal.h"
#include <algorithm>
#include <cmath>

namespace tl {

namespace {

struct Ticks { double minor; int per_major; bool frames; int frame_step; };

// Majors are whole seconds, minutes at a distance. Closer in, a second divides
// by a divisor of the frame rate, so every tick is a frame.
Ticks ticks_for(float zoom, float fps) {
    constexpr float major_px = 84.f, minor_px = 8.f;
    const int per = (int)std::max(1.f, std::round(fps));
    if (zoom >= major_px) {
        int step = per;
        for (int f = 1; f <= per; ++f)
            if (per % f == 0 && (float)f * zoom / (float)per >= minor_px) { step = f; break; }
        return {(double)step / per, per / step, step < per, step};
    }
    static constexpr struct { double secs; int parts; } far[] = {
        {2, 2}, {5, 5}, {10, 2}, {30, 3}, {60, 4}, {300, 5}, {600, 2}, {1800, 3}, {3600, 4}, {7200, 4}};
    for (auto& l : far) if (l.secs * zoom >= major_px) return {l.secs / l.parts, l.parts, false, per};
    return {900.0, 4, false, per};
}

}  // namespace

void ruler_draw(View& v) {
    const float y0 = v.o.y, y1 = y0 + dim::ruler, ty = y0 + dim::loop_strip, zoom = v.s.tl_zoom;
    v.dl->AddRectFilled({v.o.x, y0}, {v.o.x + v.w, y1}, kit::color::panel);
    v.dl->PushClipRect({v.x0, y0}, {v.x1 + dim::bar, y1}, true);
    const Ticks k = ticks_for(zoom, v.fps);
    const bool name_frames = k.frames && k.minor * zoom >= 46.0;
    const float last = v.t(v.x1 + dim::bar);
    for (long i = std::max(0l, (long)std::floor(v.s.tl_scroll / zoom / k.minor)); (double)i * k.minor <= last; ++i) {
        const float t = (float)((double)i * k.minor), x = kit::snap(v.x(t));
        const int sub = (int)(i % k.per_major);
        if (sub == 0) {
            v.dl->AddRectFilled({x, ty + 5.f}, {x + 1.f, y1}, kit::color::line_strong);
            kit::draw_text(v.dl, kit::Text::NumSmall, {x + 5.f, ty + 1.f}, {x + 80.f, y1 - 5.f}, kit::color::text_2, fmt_time_short(t));
        } else {
            const bool fifth = k.frames && k.frame_step == 1 && sub % 5 == 0;
            v.dl->AddRectFilled({x, y1 - (fifth || name_frames ? 8.f : 5.f)}, {x + 1.f, y1}, fifth ? kit::color::line_strong : kit::color::line);
            if (name_frames) {
                char f[12];
                snprintf(f, sizeof f, "%d", sub * k.frame_step);
                kit::draw_text(v.dl, kit::Text::NumSmall, {x + 4.f, ty + 1.f}, {x + 40.f, y1 - 5.f}, kit::color::text_off, f);
            }
        }
    }
    // Where a click would go.
    const bool on = v.over && !v.popup && v.mouse.y >= ty && v.mouse.y < y1 && v.mouse.x >= v.x0 && v.mouse.x < v.x1;
    if (on && g_drag.kind == Drag::None) {
        const float x = kit::snap(v.x(snap_to_frame(v.s, std::clamp(v.t(v.mouse.x), 0.f, v.dur))));
        v.dl->AddRectFilled({x, ty}, {x + 1.f, y1}, kit::fade(kit::color::text, 0.45f));
    }
    v.dl->PopClipRect();
    v.dl->AddRectFilled({v.o.x, y1 - 1.f}, {v.o.x + v.w, y1}, kit::color::line);
}

void scrub_press(View& v) {
    if (g_drag.kind == Drag::None && v.click() && v.mouse.x >= v.x0 && v.mouse.x < v.x1 && v.mouse.y >= v.o.y + dim::loop_strip && v.mouse.y < v.y0)
        drag_start(v, Drag::Scrub);
}

static void scrub_to(View& v) {
    const float t = std::clamp(v.t(std::clamp(v.mouse.x, v.x0, v.x1)), 0.f, v.dur);
    seek_to(v.s, snap_time(v, to_frame(v, t), snap_points(v, 0)));
}

void drag_scrub(View& v) {
    if (!dragging(Drag::Scrub)) return;
    scrub_to(v);
    if (!ImGui::IsMouseDown(0)) drag_end();
}

// ── Beats ────────────────────────────────────────────────────────────────────

void beats_draw(View& v) {
    const auto& beats = v.s.beats;
    if (beats.size() < 2) return;
    const float gap = (beats.back() - beats.front()) / (float)(beats.size() - 1) * v.s.tl_zoom;
    if (gap < 7.f) return;
    const float y = v.o.y + dim::ruler - 4.f, r = std::min(1.8f, gap * 0.12f + 0.6f);
    const ImU32 col = kit::mix(kit::color::clip_audio, kit::color::text, 0.45f);
    for (auto b = std::lower_bound(beats.begin(), beats.end(), v.t(v.x0)); b != beats.end() && v.x(*b) <= v.x1; ++b)
        v.dl->AddCircleFilled({v.x(*b), y}, r, col, 10);
}

// ── Loop region ──────────────────────────────────────────────────────────────

void loop_strip(View& v) {
    AppState& s = v.s;
    const float y0 = v.o.y, y1 = y0 + dim::loop_strip;
    float lo, hi;
    const bool set = loop_region(s, lo, hi);
    const float a = v.x(lo), b = v.x(hi);
    const bool in = v.over && !v.popup && v.mouse.y >= y0 && v.mouse.y < y1 && v.mouse.x >= v.x0 && v.mouse.x < v.x1;
    const bool held = dragging(Drag::LoopIn) || dragging(Drag::LoopOut) || dragging(Drag::LoopBody) || dragging(Drag::LoopNew);
    Drag would = Drag::LoopNew;
    if (set && std::fabs(v.mouse.x - a) <= 7.f)          would = Drag::LoopIn;
    else if (set && std::fabs(v.mouse.x - b) <= 7.f)     would = Drag::LoopOut;
    else if (set && v.mouse.x > a && v.mouse.x < b)      would = Drag::LoopBody;

    if (in && g_drag.kind == Drag::None) {
        ImGui::SetMouseCursor(would == Drag::LoopBody ? ImGuiMouseCursor_Hand : ImGuiMouseCursor_ResizeEW);
        if (!ImGui::IsMouseDown(0) && ImGui::GetIO().MouseDelta.x == 0.f && !set) tip("Drag to loop a part");
        if (v.click()) {
            drag_start(v, would);
            g_drag.a = lo;
            g_drag.b = hi;
            g_drag.c = set ? 1.f : 0.f;
            if (would == Drag::LoopNew) {
                g_drag.a = g_drag.b = snap_to_frame(s, std::clamp(v.t(v.mouse.x), 0.f, v.dur));
                s.loop_in = s.loop_out = -1.f;
            }
        }
    }
    v.dl->PushClipRect({v.x0, y0}, {v.x1, v.y1}, true);
    v.dl->AddRectFilled({v.x0, y0}, {v.x1, y1}, kit::hex(0xFFFFFF, in || held ? 0.06f : 0.025f));
    if (loop_region(s, lo, hi)) {
        const float x0 = v.x(lo), x1 = v.x(hi);
        const ImU32 col = !s.loop_play ? kit::color::text_off : in || held ? kit::color::accent : kit::color::accent_press;
        v.dl->AddRectFilled({x0, y1}, {x1, v.y1}, kit::fade(s.loop_play ? kit::color::accent : kit::color::text_2, 0.05f));
        v.dl->AddRectFilled({x0, y0 + 2.f}, {x1, y1 - 2.f}, kit::fade(col, 0.55f), 3.f);
        for (float x : {x0, x1 - 3.f}) v.dl->AddRectFilled({x, y0 + 1.f}, {x + 3.f, y1 - 1.f}, col, 1.5f);
        for (float x : {x0, x1 - 1.f}) v.dl->AddRectFilled({kit::snap(x), y1}, {kit::snap(x) + 1.f, v.y1}, kit::fade(col, 0.45f));
    }
    v.dl->PopClipRect();
}

void drag_loop(View& v) {
    AppState& s = v.s;
    const bool fresh = dragging(Drag::LoopNew);
    if (!fresh && !dragging(Drag::LoopIn) && !dragging(Drag::LoopOut) && !dragging(Drag::LoopBody)) return;
    ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
    if (ImGui::IsMouseDown(0)) {
        if (std::fabs(v.mouse.x - g_drag.down.x) > 2.f) g_drag.moved = true;
        if (!g_drag.moved) return;
        auto& pts = snap_points(v, WithMarkers | WithEnd);
        auto at = [&](float t) { return snap_to_frame(s, snap_time(v, std::clamp(t, 0.f, v.dur), pts)); };
        const float t = at(v.t(v.mouse.x)), least = 1.f / v.fps;
        if (dragging(Drag::LoopIn))       { s.loop_in = std::min(t, g_drag.b - least); s.loop_out = g_drag.b; }
        else if (dragging(Drag::LoopOut)) { s.loop_in = g_drag.a; s.loop_out = std::max(t, g_drag.a + least); }
        else if (dragging(Drag::LoopBody)) {
            const float len = g_drag.b - g_drag.a;
            s.loop_in = std::clamp(at(g_drag.a + (v.mouse.x - g_drag.down.x) / s.tl_zoom), 0.f, std::max(0.f, v.dur - len));
            s.loop_out = s.loop_in + len;
        } else { s.loop_in = std::min(g_drag.a, t); s.loop_out = std::max(g_drag.a, t); }
        return;
    }
    // A click on the empty strip, or a region too small to hold, clears it.
    const bool tiny = s.loop_out - s.loop_in < 3.f / s.tl_zoom;
    if (g_drag.moved || fresh) {
        if (tiny || !g_drag.moved) s.loop_in = s.loop_out = -1.f;
        else s.loop_play = true;
        if (g_drag.moved)         history_push(s, "Set loop region");
        else if (g_drag.c > 0.f)  history_push(s, "Clear loop region");
    }
    drag_end();
}

// ── Playhead ─────────────────────────────────────────────────────────────────

void past_end_draw(View& v) {
    const float x = std::max(v.x(v.dur), v.x0);
    if (x >= v.x1) return;
    v.dl->AddRectFilled({x, v.o.y}, {v.x1, v.y1}, kit::fade(kit::color::floor, 0.45f));
    if (v.s.duration > 0.05f) v.dl->AddRectFilled({kit::snap(x), v.o.y + dim::loop_strip}, {kit::snap(x) + 1.f, v.y1}, kit::color::line_strong);
}

void playhead_draw(View& v) {
    // The last position that shows a frame is one frame short of the end; there
    // the line is drawn at the end, where the last clip stops.
    float t = v.s.playhead;
    if (v.s.duration > 0.f && t >= last_playable_time(v.s) - 1e-4f) t = v.s.duration;
    const float x = kit::snap(v.x(t)), w = std::max(1.f, kit::px());
    if (x < v.x0 - 0.5f || x > v.x1) return;
    const float y = v.o.y + dim::loop_strip + 1.f;
    const ImU32 col = kit::color::text;
    v.dl->AddRectFilled({x - 1.f, y}, {x + w + 1.f, v.y1}, kit::fade(kit::color::floor, 0.35f));
    v.dl->AddRectFilled({x, y}, {x + w, v.y1}, col);
    if (dragging(Drag::Scrub)) {
        pill(v.dl, {std::clamp(x, v.x0 + 32.f, v.x1 - 32.f), y}, timecode(v, v.s.playhead), col, kit::color::floor, 0.5f);
        return;
    }
    const float c = x + w * 0.5f;
    v.dl->PathLineTo({c - 6.f, y});
    v.dl->PathLineTo({c + 6.f, y});
    v.dl->PathLineTo({c + 6.f, y + 8.f});
    v.dl->PathLineTo({c, y + 14.f});
    v.dl->PathLineTo({c - 6.f, y + 8.f});
    v.dl->PathFillConvex(col);
}

}  // namespace tl

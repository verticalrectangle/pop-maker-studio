// Moving and trimming clips, and where they land.
#include "internal.h"
#include "audio.h"
#include "video.h"
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <set>

namespace tl {

namespace {

Clip& clip_at(AppState& s, int ti, int ci) { return s.tracks[(size_t)ti].clips[(size_t)ci]; }

// A preview decoder is keyed by the clip's start. Renaming its key along with
// the clip keeps it open instead of reopening the file on every step.
void set_start(AppState& s, Clip& c, float start) {
    if (c.clip_type == ClipType::Video && !c.text.empty() && start != c.start) {
        const std::string was = clip_slot_key(c.text, c.start), now = clip_slot_key(c.text, start);
        for (int i = 0; i < MAX_VIDEO_SLOTS; ++i)
            if (s.proxy_paths[i] == was) { s.proxy_paths[i] = now; break; }
    }
    c.start = start;
}

float source_length(const Clip& c) {
    if (c.text.empty() || (c.clip_type != ClipType::Video && c.clip_type != ClipType::Audio)) return 0.f;
    if (c.clip_type == ClipType::Video && is_image_path(c.text)) return 0.f;       // a still lasts as long as it is stretched
    auto [it, fresh] = s_source_durations.try_emplace(c.text, 0.f);
    if (fresh || it->second <= 0.f) {
        AudioMeta m;
        it->second = c.clip_type == ClipType::Video ? video_probe_duration(c.text) : audio_probe(c.text, m) ? m.duration_secs : 0.f;
    }
    return it->second;
}

// Clips joined by a transition move together.
Clip* joined_next(AppState& s, int ti, int ci) {
    auto& clips = s.tracks[(size_t)ti].clips;
    if (clips[(size_t)ci].transition_type == TransitionType::None || ci + 1 >= (int)clips.size()) return nullptr;
    return clips[(size_t)ci + 1].clip_type == ClipType::Video ? &clips[(size_t)ci + 1] : nullptr;
}
Clip* joined_before(AppState& s, int ti, int ci) {
    if (ci <= 0) return nullptr;
    Clip& c = s.tracks[(size_t)ti].clips[(size_t)ci - 1];
    return c.clip_type == ClipType::Video && c.transition_type != TransitionType::None ? &c : nullptr;
}

bool travels(int ti, int ci) {
    return std::any_of(g_drag.clips.begin(), g_drag.clips.end(), [&](const Origin& o) { return o.ti == ti && o.ci == ci; });
}

// Attached effects count as part of the clip they are on.
bool rides_along(const View& v, int ti, int ci) {
    const Row& r = v.rows[(size_t)ti];
    return travels(ti, ci) || (r.attached && ci < (int)r.host.size() && r.host[(size_t)ci] >= 0 && travels(ti, r.host[(size_t)ci]));
}

// Whether everything that moves fits `delta` rows away.
bool fits(const View& v, int delta) {
    const AppState& s = v.s;
    for (const Origin& o : g_drag.clips) {
        const int to = o.ti + delta;
        if (to < 0 || to >= v.tracks()) return false;
        const Track& t = s.tracks[(size_t)to];
        if (delta != 0 && (t.locked || t.kind != TrackKind::Normal)) return false;
        const Clip& c = s.tracks[(size_t)o.ti].clips[(size_t)o.ci];
        for (int i = 0; i < (int)t.clips.size(); ++i)
            if (!rides_along(v, to, i) && clips_conflict(c, t.clips[(size_t)i])) {
                // The partner of a transition was moved out of the way with it.
                if (delta == 0 && ((i == o.ci + 1 && c.transition_type != TransitionType::None) ||
                                   (i == o.ci - 1 && t.clips[(size_t)i].transition_type != TransitionType::None))) continue;
                return false;
            }
    }
    return true;
}

bool one_row() {
    return std::all_of(g_drag.clips.begin(), g_drag.clips.end(), [](const Origin& o) { return o.ti == g_drag.ti; });
}

void put_back(AppState& s) {
    for (const Origin& o : g_drag.clips) {
        Clip& c = clip_at(s, o.ti, o.ci);
        set_start(s, c, o.start);
        c.end = o.end;
    }
    const Clip& c = clip_at(s, g_drag.ti, g_drag.ci);
    if (Clip* n = joined_next(s, g_drag.ti, g_drag.ci))   { const float d = n->end - n->start; set_start(s, *n, c.end); n->end = c.end + d; }
    if (Clip* n = joined_before(s, g_drag.ti, g_drag.ci)) { const float d = n->end - n->start; n->end = c.start; set_start(s, *n, c.start - d); }
}

// Takes the travelling clips, with their effects, to other rows. `row_of` maps
// a source row to its target. The grabbed clip ends up selected with the rest.
template <class F>
void take_to(View& v, F row_of) {
    AppState& s = v.s;
    struct Moved { int ti, ci; bool chosen, grabbed; };
    std::vector<Moved> list;
    for (int ti = 0; ti < v.tracks(); ++ti)
        for (int ci = 0; ci < (int)s.tracks[(size_t)ti].clips.size(); ++ci)
            if (rides_along(v, ti, ci)) list.push_back({ti, ci, travels(ti, ci), ti == g_drag.ti && ci == g_drag.ci});
    std::vector<Clip> clips;
    for (const Moved& m : list) clips.push_back(clip_at(s, m.ti, m.ci));
    for (size_t i = list.size(); i-- > 0;) {
        auto& from = s.tracks[(size_t)list[i].ti].clips;
        from.erase(from.begin() + list[i].ci);
    }
    s.clip_selection.clear();
    std::vector<int> touched;
    for (size_t i = 0; i < list.size(); ++i) {
        const int to = row_of(list[i].ti);
        auto& into = s.tracks[(size_t)to].clips;
        into.push_back(std::move(clips[i]));
        touched.push_back(to);
        if (list[i].chosen) s.clip_selection.insert({to, (int)into.size() - 1});
        if (list[i].grabbed) { s.selected_track = to; s.selected_clip = (int)into.size() - 1; }
    }
    std::sort(touched.begin(), touched.end());
    touched.erase(std::unique(touched.begin(), touched.end()), touched.end());
    for (int t : touched) sort_row(s, t);
}

// ── Holding an effect over a target ──────────────────────────────────────────

void find_target(View& v) {
    AppState& s = v.s;
    const Clip& c = clip_at(s, g_drag.ti, g_drag.ci);
    int ti = -1, ci = -1;
    bool attach = false;
    if (is_fx(c) && !c.fx_coupled && g_drag.clips.size() == 1 && g_drag.gap < 0) {
        const int row = g_drag.row >= 0 && g_drag.row < v.tracks() ? g_drag.row : g_drag.ti;
        const float at = v.t(v.mouse.x);
        const auto& clips = s.tracks[(size_t)row].clips;
        // What the pointer is on decides, not what the clip happens to cover.
        if (!s.tracks[(size_t)row].locked)
            for (int i = 0; i < (int)clips.size(); ++i) {
                if (row == g_drag.ti && i == g_drag.ci) continue;
                const Clip& o = clips[(size_t)i];
                if (is_fx(o) && fx_brick_is_audio_kind(o) == fx_brick_is_audio_kind(c) && at >= o.start && at < o.end) { ti = row; ci = i; break; }
            }
        if (ci < 0 && !s.tracks[(size_t)row].locked) {
            ci = fx_host_pick(s, row, row == g_drag.ti ? g_drag.ci : -1, fx_brick_is_audio_kind(c), c.start, c.end, at);
            if (ci >= 0) { ti = row; attach = true; }
        }
    }
    if (ti != g_drag.over_ti || ci != g_drag.over_ci) g_drag.over_since = ImGui::GetTime();
    g_drag.over_ti = ti;
    g_drag.over_ci = ci;
    g_drag.attach = attach;
}

void join_target(View& v) {
    AppState& s = v.s;
    int ti = g_drag.over_ti, ci = g_drag.over_ci;
    Clip dragged = clip_at(s, g_drag.ti, g_drag.ci);
    auto& from = s.tracks[(size_t)g_drag.ti].clips;
    from.erase(from.begin() + g_drag.ci);
    if (ti == g_drag.ti && ci > g_drag.ci) --ci;
    auto& into = s.tracks[(size_t)ti].clips;
    if (g_drag.attach) {
        into.push_back(std::move(dragged));
        ci = timeline_couple_fx_brick(s, ti, (int)into.size() - 1, ci);
        history_push(s, "Attach effect");
    } else {
        merge_fx(into[(size_t)ci], dragged);
        history_push(s, "Merge effects");
    }
    select_only(s, ti, ci);
    fx_joined(ti, ci);
    drag_end();
}

// Keyframes count from the start of their clip, and stay where they are on the
// timeline while that edge moves. Ones left outside would collapse onto the
// edge, so every step starts from the keyframes as they were.
decltype(Clip::ktracks) s_keys;
void keys_from_origin(Clip& c) {
    c.ktracks = s_keys;
    clip_keys_shift(c, g_drag.a - c.start);
}

// ── Each kind of drag ────────────────────────────────────────────────────────

void trim(View& v) {
    AppState& s = v.s;
    Clip& c = clip_at(s, g_drag.ti, g_drag.ci);
    const bool start = dragging(Drag::TrimStart);
    // The side shared with a transition is fixed.
    if (c.clip_type == ClipType::Video && (start ? joined_before(s, g_drag.ti, g_drag.ci) != nullptr : c.transition_type != TransitionType::None)) return;

    // Neighbours of the same kind are walls.
    float lo = 0.f, hi = FLT_MAX;
    const auto& clips = s.tracks[(size_t)g_drag.ti].clips;
    for (int i = 0; i < (int)clips.size(); ++i) {
        const Clip& o = clips[(size_t)i];
        if (i == g_drag.ci || is_fx(o) != is_fx(c) || fx_brick_is_audio_kind(o) != fx_brick_is_audio_kind(c)) continue;
        if (o.end <= c.start + 1e-3f)  lo = std::max(lo, o.end);
        if (o.start >= c.end - 1e-3f)  hi = std::min(hi, o.start);
    }
    // The edge stays inside the view, a margin from the end: auto-scroll moves
    // the view under it. Limited before snapping, so it always lands on a frame.
    const float w = v.x1 - v.x0, frame = 1.f / v.fps, speed = std::max(0.01f, c.speed);
    const float seen_lo = s.tl_scroll > 0.5f ? (s.tl_scroll + v.margin) / s.tl_zoom : 0.f;
    const float seen_hi = (s.tl_scroll + w - v.margin) / s.tl_zoom;
    const float t = to_frame(v, std::clamp(v.t(v.mouse.x), seen_lo, std::max(seen_lo, seen_hi)));
    const float source = source_length(c);
    auto& pts = snap_points(v, WithPlayhead | WithMarkers | WithBeats | WithTakes, g_drag.ti, g_drag.ci);
    if (start) {
        float at = std::max(lo, snap_time(v, t, pts));
        const float first = source > 0.f ? c.start - c.in_point / speed : 0.f;       // where the source begins
        at = std::max({first, 0.f, std::min(at, c.end - frame)});
        c.in_point = std::max(0.f, c.in_point + (at - c.start) * speed);
        set_start(s, c, at);
        keys_from_origin(c);
    } else {
        // The playhead follows the end of the project, so an edge that snapped
        // to it there would chase itself.
        if (s.playhead >= c.end - 1.5f * frame) std::erase_if(pts, [&](const SnapPoint& p) { return std::fabs(p.t - s.playhead) <= 1e-4f; });
        const float at = snap_time(v, t, pts);
        const float last = source > 0.f ? c.start + (source - c.in_point) / speed : FLT_MAX;
        c.end = std::max(c.start + frame, std::min({at, last, hi}));
    }
}

void move(View& v) {
    AppState& s = v.s;
    Clip& c = clip_at(s, g_drag.ti, g_drag.ci);
    const float len = c.end - c.start, raw = to_frame(v, v.t(v.mouse.x) - g_drag.c);
    float at = raw;

    // Both ends look for something to stick to. Once stuck, the clip stays
    // until it is pulled clear, or it would flicker between close neighbours.
    snap_guide_set(nullptr);
    auto& pts = snap_points(v, WithPlayhead | WithMarkers | WithBeats | WithTakes, g_drag.ti, g_drag.ci);
    if (g_drag.clips.size() > 1)
        std::erase_if(pts, [&](const SnapPoint& p) { return p.ci >= 0 && travels(p.ti, p.ci); });
    const bool snapping = timeline_snapping() && !ImGui::GetIO().KeyCtrl;
    const float reach = dim::snap / s.tl_zoom, clear = std::max(reach * 1.25f, 3.f / v.fps);
    if (!snapping || std::fabs(raw - g_drag.held) >= clear) g_drag.held = -1.f;
    float best = g_drag.held >= 0.f ? 1e-4f : reach;
    const float a = g_drag.held >= 0.f ? g_drag.held : raw;
    if (snapping)
        for (const SnapPoint& p : pts) {
            const float d0 = std::fabs(p.t - a), d1 = std::fabs(p.t - (a + len));
            if (std::min(d0, d1) >= best) continue;
            best = std::min(d0, d1);
            at = d0 <= d1 ? p.t : p.t - len;
            snap_guide_set(&p);
        }
    if (at != raw) g_drag.held = at;
    else if (g_drag.held >= 0.f) at = g_drag.held;

    // The whole selection stops when its first clip reaches the start.
    float first = g_drag.a;
    for (const Origin& o : g_drag.clips) first = std::min(first, o.start);
    const float delta = std::max(at - g_drag.a, -first);
    for (const Origin& o : g_drag.clips) {
        Clip& m = clip_at(s, o.ti, o.ci);
        set_start(s, m, o.start + delta);
        m.end = m.start + (o.end - o.start);
    }
    if (Clip* n = joined_next(s, g_drag.ti, g_drag.ci)) { const float d = n->end - n->start; set_start(s, *n, c.end); n->end = c.end + d; }
    if (Clip* n = joined_before(s, g_drag.ti, g_drag.ci)) { const float d = n->end - n->start; n->end = c.start; set_start(s, *n, std::max(0.f, c.start - d)); }

    g_drag.gap = -1;
    if (one_row())
        for (int i = 0; i <= v.tracks(); ++i)
            if (std::fabs(v.mouse.y - v.row_y(i)) < 5.f) { g_drag.gap = i; break; }
    g_drag.row = v.row_at(v.mouse.y);
}

void lyric(View& v) {
    AppState& s = v.s;
    auto& clips = s.tracks[(size_t)g_drag.ti].clips;
    Clip& c = clips[(size_t)g_drag.ci];
    const float len = g_drag.b - g_drag.a;
    float lo = 0.f, hi = FLT_MAX;
    for (int i = 0; i < (int)clips.size(); ++i) {
        if (i == g_drag.ci) continue;
        if (clips[(size_t)i].start < g_drag.a) lo = std::max(lo, clips[(size_t)i].end);
        else                                   hi = std::min(hi, clips[(size_t)i].start);
    }
    c.start = std::max(lo, std::min(to_frame(v, v.t(v.mouse.x) - g_drag.c), hi - len));
    c.end = c.start + len;
}

// ── Release ──────────────────────────────────────────────────────────────────

bool drop(View& v) {
    AppState& s = v.s;
    const int ti = g_drag.ti, row = g_drag.row, gap = g_drag.gap, n = v.tracks();
    if (g_drag.over_ci >= 0 && ImGui::GetIO().KeyAlt) { join_target(v); return true; }      // no need to hold

    if (gap >= 0 || (row == n && one_row())) {
        const int at = gap >= 0 ? gap : n;
        // Keep indices valid: the clips leave first, for a row at the end.
        track_insert(s, n);
        v.rows.resize((size_t)n + 1);
        v.rows[(size_t)n] = {};
        take_to(v, [&](int) { return n; });
        if (at != n) {
            std::rotate(s.tracks.begin() + at, s.tracks.begin() + n, s.tracks.end());
            std::set<std::pair<int, int>> sel;
            for (auto [t, c] : s.clip_selection) sel.insert({t == n ? at : t, c});
            s.clip_selection = std::move(sel);
            s.selected_track = at;
        }
        history_push(s, g_drag.clips.size() > 1 ? "Move clips to new track" : "Move clip to new track");
        return true;
    }
    const int delta = row >= 0 ? row - ti : 0;
    if (!fits(v, delta)) { put_back(s); return false; }
    if (delta == 0) {
        std::set<int> rows;
        for (const Origin& o : g_drag.clips) rows.insert(o.ti);
        const bool many = g_drag.clips.size() > 1;
        for (int r : rows) sort_row(s, r);
        history_push(s, many ? "Move clips" : "Move clip");
        return true;
    }
    const bool one = g_drag.clips.size() == 1, fx = one && is_fx(clip_at(s, ti, g_drag.ci));
    take_to(v, [&](int from) { return from + delta; });
    const char* what = one ? "Move clip to track" : "Move clips to track";
    if (fx) {
        // Dropped right onto a clip: attach without waiting.
        const int now = couple_now(s, row, s.selected_clip, v.t(v.mouse.x));
        select_only(s, row, now);
        if (clip_at(s, row, now).fx_coupled) what = "Attach effect";
    }
    history_push(s, what);
    return true;
}

}  // namespace

void sort_row(AppState& s, int ti) {
    auto& clips = s.tracks[(size_t)ti].clips;
    std::vector<int> order(clips.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = (int)i;
    // A transition belongs to a clip and the next one in the list, so effects
    // must not sit between them.
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
        const Clip &x = clips[(size_t)a], &y = clips[(size_t)b];
        return is_fx(x) != is_fx(y) ? is_fx(y) : !is_fx(x) && x.start < y.start;
    });
    if (std::is_sorted(order.begin(), order.end())) return;
    std::vector<int> now(order.size());
    std::vector<Clip> sorted;
    sorted.reserve(clips.size());
    for (size_t i = 0; i < order.size(); ++i) { now[(size_t)order[i]] = (int)i; sorted.push_back(std::move(clips[(size_t)order[i]])); }
    clips = std::move(sorted);

    auto follow = [&](int& c) { if (c >= 0 && c < (int)now.size()) c = now[(size_t)c]; };
    std::set<std::pair<int, int>> sel;
    for (auto [t, c] : s.clip_selection) { if (t == ti) follow(c); sel.insert({t, c}); }
    s.clip_selection = std::move(sel);
    if (s.selected_track == ti) follow(s.selected_clip);
    if (s.kf_sel_track == ti) follow(s.kf_sel_clip);
    for (Track& t : s.tracks)
        for (Clip& c : t.clips) {
            if (c.beat_src_track == ti) follow(c.beat_src_clip);
            for (Clip& e : c.fx_chain) if (e.beat_src_track == ti) follow(e.beat_src_clip);
        }
}

void drag_cancel(View& v) {
    AppState& s = v.s;
    if (valid_clip(s, g_drag.ti, g_drag.ci) && g_drag.moved && (dragging_clip() || dragging(Drag::Lyric))) {
        Clip& c = clip_at(s, g_drag.ti, g_drag.ci);
        if (dragging(Drag::Move)) put_back(s);
        else {
            set_start(s, c, g_drag.a);
            c.end = g_drag.b;
            if (dragging(Drag::TrimStart)) { keys_from_origin(c); c.in_point = g_drag.c; }
        }
    }
    if (dragging(Drag::Box)) select_none(s);
    // Other drags have no way back; let go where they are on release.
    if (dragging_clip() || dragging(Drag::Lyric) || dragging(Drag::Box) || dragging(Drag::TrackOrder)) drag_end();
}

bool drag_clips(View& v) {
    if (!dragging_clip() && !dragging(Drag::Lyric)) return false;
    AppState& s = v.s;
    if (!valid_clip(s, g_drag.ti, g_drag.ci) ||
        std::any_of(g_drag.clips.begin(), g_drag.clips.end(), [&](const Origin& o) { return !valid_clip(s, o.ti, o.ci); })) {
        drag_end();
        return false;
    }
    if (ImGui::IsMouseDragging(0)) {
        if (!g_drag.moved && dragging(Drag::TrimStart)) s_keys = clip_at(s, g_drag.ti, g_drag.ci).ktracks;
        g_drag.moved = true;
        if (dragging(Drag::Move)) {
            move(v);
            find_target(v);
            if (g_drag.over_ci >= 0 && ImGui::GetTime() - g_drag.over_since >= kHold) {
                join_target(v);
                return true;
            }
        } else if (dragging(Drag::Lyric)) lyric(v);
        else trim(v);
    }
    if (ImGui::IsMouseDown(0)) return false;

    bool changed = false;
    Clip& c = clip_at(s, g_drag.ti, g_drag.ci);
    if (!g_drag.moved) {
        if (g_drag.collapse) {
            select_only(s, g_drag.ti, g_drag.ci);
            if (!ImGui::GetIO().KeyAlt) select_groups(s);
        }
    } else if (dragging(Drag::Move)) {
        changed = drop(v);
    } else if (dragging(Drag::Lyric)) {
        const float d = c.start - g_drag.a;
        if (std::fabs(d) > 0.5f / v.fps) {
            for (auto& w : c.words) { w.start += d; w.end += d; }
            history_push(s, "Move lyric");
        }
    } else if (c.start != g_drag.a || c.end != g_drag.b) {
        history_push(s, dragging(Drag::TrimStart) ? "Trim clip start" : "Trim clip end");
    }
    drag_end();
    return changed;
}

// ── Feedback ─────────────────────────────────────────────────────────────────

void ghost_draw(View& v, int row, float start, float end, bool ok) {
    const float x0 = std::max(v.x(start), v.x0 - 8.f), x1 = std::min(v.x(end), v.x1 + 8.f);
    float y0, y1;
    if (row < v.tracks()) { y0 = v.row_y(row) + dim::pad; y1 = v.row_y(row) + v.rows[(size_t)row].body - dim::pad; }
    else                  { y0 = v.row_y(v.tracks()) + dim::pad; y1 = y0 + dim::add_row - dim::pad * 2.f; }
    if (x1 <= x0 || y1 <= y0) return;
    const ImU32 col = ok ? kit::color::accent : kit::color::danger;
    v.dl->AddRectFilled({x0, y0}, {x1, y1}, kit::fade(col, 0.25f), 5.f);
    v.dl->AddRect({x0, y0}, {x1, y1}, col, 5.f, 0, 1.5f);
}

void drag_overlays(View& v) {
    if (!g_drag.moved || !valid_clip(v.s, g_drag.ti, g_drag.ci)) return;
    AppState& s = v.s;
    const Clip& c = clip_at(s, g_drag.ti, g_drag.ci);
    std::string text;
    ImU32 bg = kit::color::overlay, fg = kit::color::text;
    auto signed_time = [&](float d) { return (d < 0.f ? "\xe2\x88\x92" : "+") + timecode(v, std::fabs(d)); };
    if (dragging(Drag::Move)) {
        const int delta = g_drag.row >= 0 ? g_drag.row - g_drag.ti : 0;
        const bool fresh = g_drag.gap >= 0 || (g_drag.row >= v.tracks() && one_row());
        text = timecode(v, c.start) + "   " + signed_time(c.start - g_drag.a);
        if (!fresh && g_drag.over_ci < 0) {
            const bool ok = fits(v, delta);
            if (delta != 0 || !ok)
                for (const Origin& o : g_drag.clips) {
                    const Clip& m = clip_at(s, o.ti, o.ci);
                    if (o.ti + delta >= 0 && o.ti + delta < v.tracks()) ghost_draw(v, o.ti + delta, m.start, m.end, ok);
                }
            if (!ok) {
                const int to = g_drag.row;
                const bool locked = delta != 0 && to < v.tracks() && s.tracks[(size_t)to].locked;
                const bool lyrics = delta != 0 && to < v.tracks() && s.tracks[(size_t)to].kind != TrackKind::Normal;
                text = locked ? "This track is locked" : lyrics ? "Clips do not go here" : "No room here";
                bg = kit::color::danger;
                fg = kit::color::floor;
            }
        } else if (fresh && g_drag.gap < 0) {
            ghost_draw(v, v.tracks(), c.start, c.end, true);
            pill(v.dl, {v.o.x + 14.f, v.row_y(v.tracks()) + 8.f}, "New track", kit::color::accent, kit::color::on_accent);
        } else if (g_drag.over_ci >= 0) text = g_drag.attach ? "Hold to attach" : "Hold to merge";
    } else if (dragging(Drag::TrimStart) || dragging(Drag::TrimEnd)) {
        text = timecode(v, dragging(Drag::TrimStart) ? c.start : c.end) + "   " + timecode(v, c.end - c.start) + " long";
    } else if (dragging(Drag::Lyric)) {
        text = timecode(v, c.start) + "   " + signed_time(c.start - g_drag.a);
    } else if (dragging(Drag::CutStart) || dragging(Drag::CutEnd)) {
        char b[32];
        snprintf(b, sizeof b, "%.2f s", dragging(Drag::CutStart) ? c.transition_pre : c.transition_post);
        text = b;
    } else return;
    const float w = kit::text_width(kit::Text::Micro, text) + 12.f;
    float x = v.mouse.x + 16.f, y = v.mouse.y - 30.f;
    if (x + w > v.x1) x = v.mouse.x - w - 12.f;
    x = std::clamp(x, v.x0, std::max(v.x0, v.x1 - w));
    y = std::clamp(y, v.o.y + dim::ruler + 2.f, v.y1 - 20.f);
    v.dl->AddRectFilled({x - 1.f, y - 1.f}, {x + w + 1.f, y + 19.f}, kit::color::line_strong, 5.f);
    pill(v.dl, {x, y}, text, bg, fg);
}

}  // namespace tl

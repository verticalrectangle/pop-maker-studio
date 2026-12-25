// The lanes under an opened clip: one per effect, one per animated value.
#include "internal.h"
#include <algorithm>
#include <cmath>

namespace tl {

namespace {

// Animated values in a stable order.
std::vector<const std::string*> animated(const Clip& c) {
    std::vector<const std::string*> out;
    for (auto& [name, track] : c.ktracks) if (!track.keys.empty()) out.push_back(&name);
    std::sort(out.begin(), out.end(), [](auto* a, auto* b) { return *a < *b; });
    return out;
}

bool any_keys(const Clip& c) {
    for (auto& [name, track] : c.ktracks) if (!track.keys.empty()) return true;
    return false;
}

}  // namespace

Clip& lane_keys(AppState& s, int ti, const Lane& l) {
    Clip& c = s.tracks[(size_t)ti].clips[(size_t)l.owner];
    return l.entry >= 0 ? c.fx_chain[(size_t)l.entry] : c;
}

int lane_count(const View& v, int ti, int ci) {
    const Clip& c = v.s.tracks[(size_t)ti].clips[(size_t)ci];
    if (is_fx(c)) return !fx_opens(v.s, ti, c) ? 0 : is_chain(c) ? (int)c.fx_chain.size() : any_keys(c) ? 1 : 0;
    int n = 0;
    for (int k : attached_to(v, ti, ci)) {
        const Clip& f = v.s.tracks[(size_t)ti].clips[(size_t)k];
        n += is_chain(f) ? (int)f.fx_chain.size() : 1;
    }
    return n;
}

float lanes_of(const View& v, int ti, int ci, std::vector<Lane>& out) {
    out.clear();
    if (lane_count(v, ti, ci) == 0) return 0.f;
    const auto& clips = v.s.tracks[(size_t)ti].clips;
    const Clip& c = clips[(size_t)ci];
    float y = 1.f;
    auto add = [&](Lane l, float h) { l.y = y; l.h = h - 2.f; y += h; out.push_back(l); };
    auto values = [&](const Clip& keys, int owner, int entry, float t0, float t1) {
        for (const std::string* p : animated(keys))
            add({.kind = Lane::Value, .owner = owner, .entry = entry, .prop = p, .t0 = t0, .t1 = t1}, dim::sub_lane);
    };
    auto effect = [&](int k, int entry) {
        const Clip& f = clips[(size_t)k];
        const Clip& e = entry >= 0 ? f.fx_chain[(size_t)entry] : f;
        const float t0 = entry >= 0 ? f.start + e.rel_start : f.start;
        const float t1 = entry >= 0 && e.rel_end > 0.f ? f.start + e.rel_end : f.end;
        const bool keyed = !fx_brick_is_audio_kind(f) && any_keys(e);
        add({.kind = Lane::Effect, .owner = k, .entry = entry, .t0 = t0, .t1 = t1, .can_open = keyed && entry >= 0, .open = e.params_expanded}, dim::lane);
        if (keyed && (entry < 0 || e.params_expanded)) values(e, k, entry, t0, t1);
    };
    std::vector<int> effects{ci};
    if (!is_fx(c)) {
        effects = attached_to(v, ti, ci);
        if (any_keys(c)) {
            add({.kind = Lane::Clip, .owner = ci, .t0 = c.start, .t1 = c.end, .can_open = true, .open = c.params_expanded}, dim::lane);
            if (c.params_expanded) values(c, ci, -1, c.start, c.end);
        }
    }
    for (int pass = 0; pass < 2; ++pass)                    // picture first, then sound
        for (int k : effects) {
            const Clip& f = clips[(size_t)k];
            if (fx_brick_is_audio_kind(f) != (pass == 1)) continue;
            if (is_chain(f)) for (int e = 0; e < (int)f.fx_chain.size(); ++e) effect(k, e);
            else effect(k, -1);
        }
    return y;
}

void lanes_draw(View& v, int ti, const Hit& hit) {
    using namespace kit;
    AppState& s = v.s;
    const auto& clips = s.tracks[(size_t)ti].clips;
    const Row& r = v.rows[(size_t)ti];
    const float base = v.row_y(ti) + r.body;
    static std::vector<Lane> lanes;
    static std::vector<Pose> poses;
    if (r.h <= r.body) return;
    for (int ci = 0; ci < (int)clips.size(); ++ci) {
        const Clip& c = clips[(size_t)ci];
        if (!c.fx_expanded || v.x(c.end) < v.x0 || v.x(c.start) > v.x1 || lanes_of(v, ti, ci, lanes) <= 0.f) continue;
        int shown = 0;
        for (const Lane& l : lanes) {
            const float y0 = base + l.y, y1 = y0 + l.h;
            const float x0 = std::max(v.x(l.t0), v.x0 - 8.f), x1 = std::clamp(v.x(l.t1), x0 + 3.f, v.x1 + 8.f);
            const float left = std::max(v.x(l.t0), v.x0);
            const Clip& owner = clips[(size_t)l.owner];
            const Clip& keys = l.entry >= 0 ? owner.fx_chain[(size_t)l.entry] : owner;
            const bool over = hit.kind >= Hit::LaneBody && hit.ti == ti && hit.lane.owner == l.owner && hit.lane.entry == l.entry &&
                              hit.lane.kind == l.kind && (l.kind != Lane::Value || *hit.lane.prop == *l.prop);
            if (y1 < v.y0 || y0 > v.y1) { shown += l.kind == Lane::Effect; continue; }
            const bool sound = fx_brick_is_audio_kind(owner);
            float text_x = left + 7.f;
            if (l.kind == Lane::Effect) {
                const bool sel = s.selected_track == ti && (s.selected_clip == ci || s.selected_clip == l.owner) && owner.fx_chain_selected == l.entry;
                v.dl->AddRectFilled({x0, y0}, {x1, y1}, mix(sound ? color::clip_audio : color::clip_effect, color::floor, sel ? 0.36f : over ? 0.46f : 0.58f), 4.f);
                if (sel) v.dl->AddRect({x0, y0}, {x1, y1}, color::accent, 4.f, 0, 1.5f);
            } else if (l.kind == Lane::Clip) {
                v.dl->AddRectFilled({x0, y0}, {x1, y1}, over ? color::active : color::hover, 4.f);
            } else {
                v.dl->AddRectFilled({x0, y0}, {x1, y1}, fade(color::floor, over ? 0.9f : 0.7f), 4.f);
                text_x += 14.f;
            }
            if (l.can_open) {
                draw_icon(v.dl, l.open ? ico::caret_down : ico::caret_right, {left + 9.f, (y0 + y1) * 0.5f}, 11.f,
                          over && hit.kind == Hit::LaneToggle ? color::text : color::text_2, true);
                text_x += 11.f;
            }
            const std::string name = l.kind == Lane::Clip ? "Clip" : l.kind == Lane::Value ? prop_title(*l.prop) : fx_title(keys);
            const Text style = l.kind == Lane::Value ? Text::Micro : Text::Caption;
            draw_text(v.dl, style, {text_x, y0}, {x1 - 4.f, y1}, l.kind == Lane::Value ? color::text_2 : color::text, name);

            poses.clear();
            float picked = -1.f;
            if (l.kind == Lane::Value) {
                auto it = keys.ktracks.find(*l.prop);
                for (auto& k : it->second.keys) poses.push_back({k.time, 1});
                picked = key_selected(s, ti, l.owner, l.entry, l.prop);
            } else if (l.entry >= 0 || l.kind == Lane::Clip) {
                poses_of(keys, poses);
                picked = key_selected(s, ti, l.owner, l.entry);
            }
            poses_draw(v.dl, poses, v.x(owner.start), s.tl_zoom, left, x1, (y0 + y1) * 0.5f,
                       over && hit.kind == Hit::LaneKey ? hit.time : -1.f, picked);

            if (l.kind == Lane::Effect) {
                for (bool start : {true, false}) {
                    const bool held = dragging(start ? Drag::FxStart : Drag::FxEnd) && g_drag.ti == ti && g_drag.ci == l.owner && g_drag.idx == l.entry;
                    if (!held && !(over && hit.kind == (start ? Hit::LaneStart : Hit::LaneEnd))) continue;
                    const float x = start ? x0 : x1 - 3.f;
                    v.dl->AddRectFilled({x, y0}, {x + 3.f, y1}, color::accent_hover, 2.f);
                }
                TLGeomLane g{};
                g.track = ti; g.clip = ci; g.idx = shown++;
                g.x0 = left; g.y0 = y0; g.x1 = std::min(x1, v.x1); g.y1 = y1;
                g.audio = sound;
                g_tl_geom.lanes.push_back(g);
            }
        }
    }
}

void lane_press(View& v, const Hit& hit) {
    AppState& s = v.s;
    const Lane& l = hit.lane;
    if (s.tracks[(size_t)hit.ti].locked) return;
    Clip& owner = s.tracks[(size_t)hit.ti].clips[(size_t)l.owner];
    Clip& keys = lane_keys(s, hit.ti, l);
    if (hit.kind == Hit::LaneToggle) { keys.params_expanded = !keys.params_expanded; return; }

    if (l.kind == Lane::Value) {
        if (hit.kind == Hit::LaneKey) {
            select_only(s, hit.ti, hit.ci);
            if (l.entry >= 0) {
                owner.fx_chain_selected = l.entry;
                request_panel_view(fx_brick_is_audio_kind(owner) ? PanelView::HostAudioFX : PanelView::HostFX);
            } else if (!is_fx(owner)) request_panel_view(PanelView::Clip);
            key_press_one(v, hit.ti, l, hit.time);
        }
        return;
    }
    if (l.kind == Lane::Clip) {
        select_only(s, hit.ti, hit.ci);
        request_panel_view(PanelView::Clip);
    } else if (l.entry >= 0) {
        // An attached chain is edited through its clip.
        select_only(s, hit.ti, hit.ci);
        owner.fx_chain_selected = l.entry;
        request_panel_view(fx_brick_is_audio_kind(owner) ? PanelView::HostAudioFX : PanelView::HostFX);
        drag_start(v, hit.kind == Hit::LaneStart ? Drag::FxStart : hit.kind == Hit::LaneEnd ? Drag::FxEnd : Drag::FxBody, hit.ti, l.owner, l.entry);
        g_drag.a = l.t0 - owner.start;
        g_drag.b = l.t1 - owner.start;
    }
    if (hit.kind == Hit::LaneKey) seek_to(s, owner.start + hit.time);
}

void lane_menu(View& v, const Hit& hit) {
    if (v.s.tracks[(size_t)hit.ti].locked) return;
    if (hit.kind == Hit::LaneKey)                                      key_menu_open(hit.ti, hit.lane.owner, hit.lane.entry, hit.time);
    else if (hit.lane.kind == Lane::Effect && hit.lane.entry >= 0)     fx_menu_open(hit.ti, hit.lane.owner, hit.lane.entry);
}

void drag_fx_lane(View& v) {
    if (!dragging(Drag::FxStart) && !dragging(Drag::FxEnd) && !dragging(Drag::FxBody)) return;
    AppState& s = v.s;
    if (!valid_clip(s, g_drag.ti, g_drag.ci) || g_drag.idx >= (int)s.tracks[(size_t)g_drag.ti].clips[(size_t)g_drag.ci].fx_chain.size()) {
        drag_end();
        return;
    }
    const Clip& f = s.tracks[(size_t)g_drag.ti].clips[(size_t)g_drag.ci];
    Clip& e = s.tracks[(size_t)g_drag.ti].clips[(size_t)g_drag.ci].fx_chain[(size_t)g_drag.idx];
    const float dur = f.end - f.start, least = 0.05f, s0 = g_drag.a, e0 = g_drag.b;
    if (ImGui::IsMouseDragging(0)) {
        g_drag.moved = true;
        const float dt = (v.mouse.x - g_drag.down.x) / s.tl_zoom;
        auto& pts = snap_points(v, WithPlayhead | WithMarkers | WithBeats | WithTakes, g_drag.ti, g_drag.ci);
        for (int k = 0; k < (int)f.fx_chain.size(); ++k) {
            if (k == g_drag.idx) continue;
            const Clip& o = f.fx_chain[(size_t)k];
            pts.push_back({f.start + o.rel_start, SnapTo::ClipStart, g_drag.ti, g_drag.ci});
            pts.push_back({f.start + (o.rel_end > 0.f ? o.rel_end : dur), SnapTo::ClipEnd, g_drag.ti, g_drag.ci});
        }
        auto at = [&](float rel) { return snap_to_frame(s, snap_time(v, f.start + rel + dt, pts)) - f.start; };
        if (dragging(Drag::FxStart)) {
            e.rel_start = std::clamp(at(s0), 0.f, std::max(0.f, e0 - least));
            e.rel_end = e0;
        } else if (dragging(Drag::FxEnd)) {
            e.rel_start = s0;
            e.rel_end = std::min(dur, std::max(at(e0), s0 + least));
        } else {
            const float len = e0 - s0;
            e.rel_start = std::clamp(at(s0), 0.f, std::max(0.f, dur - len));
            e.rel_end = e.rel_start + len;
        }
    }
    if (!ImGui::IsMouseDown(0)) {
        if (g_drag.moved) {
            if (e.rel_start <= 0.001f && e.rel_end >= dur - 0.001f) e.rel_start = e.rel_end = 0.f;     // 0,0 means the whole clip
            history_push(s, "Retime effect");
        }
        drag_end();
    }
}

}  // namespace tl

// Keyframes on clips and lanes: drawing, moving, joining and splitting them.
#include "internal.h"
#include <algorithm>
#include <cmath>

namespace tl {

namespace {

constexpr float kSame = 0.02f;          // seconds; keys closer than this are one moment
constexpr float kReach = 8.f;           // pointer distance that still grabs a key

struct { int ti = -1, ci = -1; float time = 0.f; double since = 0.0; } s_joined;
struct { int ti = -1, ci = -1, source = -1; float time = 0.f; bool open = false; } s_menu;

struct Member { const std::string* prop; int idx; };
struct Moment { float time; std::vector<Member> keys; };

std::vector<Moment> moments(const Clip& c) {
    std::vector<Moment> out;
    for (auto& [name, track] : c.ktracks)
        for (int i = 0; i < (int)track.keys.size(); ++i) {
            const float t = track.keys[(size_t)i].time;
            auto m = std::find_if(out.begin(), out.end(), [&](const Moment& o) { return std::fabs(o.time - t) < kSame; });
            if (m == out.end()) m = out.insert(out.end(), {t, {}});
            m->keys.push_back({&name, i});
        }
    for (auto& m : out) std::sort(m.keys.begin(), m.keys.end(), [](const Member& a, const Member& b) { return *a.prop < *b.prop; });
    return out;
}

void diamond(ImDrawList* dl, float x, float y, float r, ImU32 col, ImU32 rim) {
    const ImVec2 p[4] = {{x, y - r}, {x + r, y}, {x, y + r}, {x - r, y}};
    dl->AddConvexPolyFilled(p, 4, col);
    dl->AddPolyline(p, 4, rim, ImDrawFlags_Closed, 1.f);
}

// Moves key `i` to `t` and keeps the list sorted; returns its new index.
int move_key(PropTrack& track, int i, float t) {
    auto& k = track.keys;
    k[(size_t)i].time = t;
    for (; i > 0 && k[(size_t)i].time < k[(size_t)i - 1].time; --i) std::swap(k[(size_t)i], k[(size_t)i - 1]);
    for (; i + 1 < (int)k.size() && k[(size_t)i].time > k[(size_t)i + 1].time; ++i) std::swap(k[(size_t)i], k[(size_t)i + 1]);
    return i;
}

// A value has one key per frame: the one that was moved replaces the other.
bool replace_same_frame(PropTrack& track, int& i, float half_frame) {
    bool any = false;
    const float t = track.keys[(size_t)i].time;
    for (int k = (int)track.keys.size() - 1; k >= 0; --k) {
        if (k == i || std::fabs(track.keys[(size_t)k].time - t) >= half_frame) continue;
        track.keys.erase(track.keys.begin() + k);
        if (k < i) --i;
        any = true;
    }
    return any;
}

void drag_pose(View& v) {
    AppState& s = v.s;
    if (!valid_clip(s, g_drag.ti, g_drag.ci)) { drag_end(); return; }
    Clip& c = s.tracks[(size_t)g_drag.ti].clips[(size_t)g_drag.ci];
    for (auto& [prop, i] : g_drag.keys) {
        auto it = c.ktracks.find(prop);
        if (it == c.ktracks.end() || i >= (int)it->second.keys.size()) { drag_end(); return; }
    }
    if (ImGui::IsMouseDown(0)) {
        if (!ImGui::IsMouseDragging(0)) return;
        float t = g_drag.a + (v.mouse.x - g_drag.down.x) / s.tl_zoom;
        // Held over another moment, the keys wait beside it and join when the
        // ring closes. A moment has one key per value, so moments that share a
        // value never join; dropping there replaces instead.
        const float reach = std::max(kSame, kReach / s.tl_zoom), beside = std::max(0.03f, 4.f / s.tl_zoom);
        const std::vector<Moment> all = moments(c);
        const Moment* near = nullptr;
        for (const Moment& m : all) {
            auto mine = [&](const Member& k) { return *k.prop == g_drag.keys[0].first && k.idx == g_drag.keys[0].second; };
            if (std::any_of(m.keys.begin(), m.keys.end(), mine) || std::fabs(t - m.time) >= reach) continue;
            if (!near || std::fabs(t - m.time) < std::fabs(t - near->time)) near = &m;
        }
        const bool shares = near && std::any_of(near->keys.begin(), near->keys.end(), [&](const Member& k) {
            return std::any_of(g_drag.keys.begin(), g_drag.keys.end(), [&](auto& d) { return d.first == *k.prop; });
        });
        if (near && !shares) {
            const double now = ImGui::GetTime();
            if (std::fabs(g_drag.join_time - near->time) > 0.0005f) { g_drag.join_time = near->time; g_drag.join_since = now; }
            if (now - g_drag.join_since >= kHold) {
                t = near->time;
                for (const Member& k : near->keys) g_drag.keys.push_back({*k.prop, k.idx});
                s_joined = {g_drag.ti, g_drag.ci, t, now};
                g_drag.join_time = -1.f;
                g_drag.a = t;
                g_drag.down = v.mouse;
            } else t = near->time + (t >= near->time ? beside : -beside);
        } else g_drag.join_time = -1.f;

        t = std::clamp(snap_to_frame(s, c.start + t) - c.start, 0.f, c.end - c.start);
        for (auto& [prop, i] : g_drag.keys) {
            PropTrack& track = c.ktracks[prop];
            const bool sel = s.kf_sel_prop == prop && s.kf_sel_idx == i;
            if (std::fabs(t - track.keys[(size_t)i].time) > 1e-4f) g_drag.moved = true;
            i = move_key(track, i, t);
            if (sel) s.kf_sel_idx = i;
        }
        return;
    }
    if (g_drag.moved) {
        bool replaced = false;
        for (auto& [prop, i] : g_drag.keys) replaced |= replace_same_frame(c.ktracks[prop], i, 0.5f / v.fps);
        history_push(s, replaced ? "Replace keyframe" : g_drag.keys.size() > 1 ? "Move keyframes" : "Move keyframe");
    }
    drag_end();
}

void drag_one(View& v) {
    AppState& s = v.s;
    PropTrack* track = nullptr;
    const Clip* owner = nullptr;
    if (valid_clip(s, g_drag.ti, g_drag.ci)) {
        Clip& c = s.tracks[(size_t)g_drag.ti].clips[(size_t)g_drag.ci];
        owner = &c;
        if (g_drag.entry < (int)c.fx_chain.size()) {
            auto& keys = (g_drag.entry >= 0 ? c.fx_chain[(size_t)g_drag.entry] : c).ktracks;
            if (auto it = keys.find(g_drag.prop); it != keys.end() && g_drag.idx < (int)it->second.keys.size()) track = &it->second;
        }
    }
    if (!track) { drag_end(); return; }
    if (ImGui::IsMouseDragging(0)) {
        const float t = g_drag.a + (v.mouse.x - g_drag.down.x) / s.tl_zoom;
        g_drag.moved = true;
        g_drag.idx = move_key(*track, g_drag.idx, snap_to_frame(s, std::clamp(t, 0.f, owner->end - owner->start)));
        s.kf_sel_idx = g_drag.idx;                  // pressing the key selected it
    }
    if (!ImGui::IsMouseDown(0)) {
        if (g_drag.moved) {
            replace_same_frame(*track, g_drag.idx, 0.5f / v.fps);
            s.kf_sel_idx = g_drag.idx;
            history_push(s, "Move keyframe");
        }
        drag_end();
    }
}

}  // namespace

void poses_of(const Clip& c, std::vector<Pose>& out) {
    for (auto& [name, track] : c.ktracks)
        for (auto& k : track.keys) {
            auto p = std::find_if(out.begin(), out.end(), [&](const Pose& o) { return std::fabs(o.time - k.time) < kSame; });
            if (p == out.end()) out.push_back({k.time, 1});
            else ++p->count;
        }
}

void poses_draw(ImDrawList* dl, const std::vector<Pose>& poses, float x_start, float zoom, float x0, float x1, float y,
                float hover, float picked, float r) {
    for (const Pose& p : poses) {
        const float x = x_start + p.time * zoom;
        if (x < x0 - r || x > x1 + r) continue;
        const bool hot = hover >= 0.f && std::fabs(p.time - hover) < kSame, sel = picked >= 0.f && std::fabs(p.time - picked) < kSame;
        const ImU32 col = sel ? kit::hex(0xFFFFFF) : kit::color::key;
        if (hot || sel) dl->AddCircleFilled({x, y}, r + 4.f, kit::fade(kit::color::key, sel ? 0.45f : 0.30f), 20);
        // Several values at once: a second diamond peeks out behind.
        if (p.count > 1) diamond(dl, x + r * 0.6f, y, r * 0.85f, kit::mix(kit::color::key, kit::color::floor, 0.45f), kit::color::floor);
        diamond(dl, x, y, hot ? r + 1.f : r, col, kit::color::floor);
    }
}

float key_selected(const AppState& s, int ti, int ci, int source, const std::string* prop) {
    if (s.kf_sel_track != ti || s.kf_sel_clip != ci || s.kf_sel_source != source || !valid_clip(s, ti, ci)) return -1.f;
    if (prop && s.kf_sel_prop != *prop) return -1.f;
    const Clip& c = s.tracks[(size_t)ti].clips[(size_t)ci];
    if (source >= (int)c.fx_chain.size()) return -1.f;
    const auto& keys = (source >= 0 ? c.fx_chain[(size_t)source] : c).ktracks;
    auto it = keys.find(s.kf_sel_prop);
    if (it == keys.end() || s.kf_sel_idx < 0 || s.kf_sel_idx >= (int)it->second.keys.size()) return -1.f;
    return it->second.keys[(size_t)s.kf_sel_idx].time;
}

void key_strip_draw(View& v, int ti, int ci, const Box& b, const Hit& hit) {
    const Clip& c = v.s.tracks[(size_t)ti].clips[(size_t)ci];
    static std::vector<Pose> poses;
    poses.clear();
    poses_of(c, poses);
    if (poses.empty()) return;
    const float y0 = b.fx - dim::key_strip, y = b.fx - 7.f;
    gradient(v.dl, {b.x0, y0 - 5.f}, {b.x1, b.fx}, kit::hex(0x000000, 0.f), kit::hex(0x000000, 0.55f), false, 5.f,
             b.fx < b.y1 ? 0 : ImDrawFlags_RoundCornersBottom);
    float first = poses[0].time, last = first;
    for (const Pose& p : poses) { first = std::min(first, p.time); last = std::max(last, p.time); }
    const float xa = std::max(b.cx0 + first * v.s.tl_zoom, b.x0), xb = std::min(b.cx0 + last * v.s.tl_zoom, b.x1);
    if (xb > xa) v.dl->AddRectFilled({xa, y - 0.5f}, {xb, y + 0.5f}, kit::fade(kit::color::key, 0.45f));
    float picked = key_selected(v.s, ti, ci, -1);
    if (dragging(Drag::Pose) && g_drag.ti == ti && g_drag.ci == ci && !g_drag.keys.empty())
        if (auto it = c.ktracks.find(g_drag.keys[0].first); it != c.ktracks.end() && g_drag.keys[0].second < (int)it->second.keys.size())
            picked = it->second.keys[(size_t)g_drag.keys[0].second].time;
    poses_draw(v.dl, poses, b.cx0, v.s.tl_zoom, b.x0, b.x1, y, hit.is(Hit::Key, ti, ci) ? hit.time : -1.f, picked);
    if (dragging(Drag::Pose) && g_drag.ti == ti && g_drag.ci == ci && g_drag.join_time >= 0.f)
        hold_ring(v.dl, {b.cx0 + g_drag.join_time * v.s.tl_zoom, y}, g_drag.join_since);
    if (s_joined.ti == ti && s_joined.ci == ci) {
        const float k = (float)(ImGui::GetTime() - s_joined.since) / 0.4f;
        if (k >= 1.f) s_joined.ti = -1;
        else v.dl->AddCircle({b.cx0 + s_joined.time * v.s.tl_zoom, y}, 6.f + k * 14.f, kit::fade(kit::color::accent, 0.9f * (1.f - k)), 28, 2.f);
    }
}

bool key_strip_hit(const View& v, int ti, int ci, const Box& b, float& time) {
    const Clip& c = v.s.tracks[(size_t)ti].clips[(size_t)ci];
    if (c.ktracks.empty() || std::fabs(v.mouse.y - (b.fx - 7.f)) > kReach) return false;
    float best = kReach;
    bool found = false;
    for (auto& [name, track] : c.ktracks)
        for (auto& k : track.keys)
            if (float d = std::fabs(v.mouse.x - (b.cx0 + k.time * v.s.tl_zoom)); d < best) { best = d; time = k.time; found = true; }
    return found;
}

void key_press(View& v, int ti, int ci, float time) {
    AppState& s = v.s;
    const Clip& c = s.tracks[(size_t)ti].clips[(size_t)ci];
    for (const Moment& m : moments(c)) {
        if (std::fabs(m.time - time) >= kSame) continue;
        // Clicking again steps through the values that share this moment.
        int next = 0;
        if (s.kf_sel_track == ti && s.kf_sel_clip == ci && s.kf_sel_source == -1)
            for (int i = 0; i < (int)m.keys.size(); ++i)
                if (*m.keys[(size_t)i].prop == s.kf_sel_prop && m.keys[(size_t)i].idx == s.kf_sel_idx) next = (i + 1) % (int)m.keys.size();
        s.kf_sel_track = ti;
        s.kf_sel_clip = ci;
        s.kf_sel_source = -1;
        s.kf_sel_prop = *m.keys[(size_t)next].prop;
        s.kf_sel_idx = m.keys[(size_t)next].idx;
        if (!selected(s, ti, ci)) select_only(s, ti, ci);
        s.selected_track = ti;
        s.selected_clip = ci;
        if (s.tracks[(size_t)ti].locked) return;
        drag_start(v, Drag::Pose, ti, ci);
        g_drag.a = m.time;
        for (const Member& k : m.keys) g_drag.keys.push_back({*k.prop, k.idx});
        return;
    }
}

void key_press_one(View& v, int ti, const Lane& l, float time) {
    AppState& s = v.s;
    const Clip& owner = s.tracks[(size_t)ti].clips[(size_t)l.owner];
    const std::string prop = *l.prop;
    const int i = lane_keys(s, ti, l).ktracks.at(prop).find_nearest(time, kSame);
    if (i < 0) return;
    s.kf_sel_track = ti;
    s.kf_sel_clip = l.owner;
    s.kf_sel_source = l.entry;
    s.kf_sel_prop = prop;
    s.kf_sel_idx = i;
    s.focus_prop = l.entry < 0 && prop == "scale_y" ? "scale_x" : prop;       // both sizes share a row
    s.focus_prop_t = ImGui::GetTime();
    seek_to(s, owner.start + time);
    drag_start(v, Drag::Key, ti, l.owner, i);
    g_drag.entry = l.entry;
    g_drag.prop = prop;
    g_drag.a = time;
}

void key_tip(const Clip& c, float time) {
    std::string s;
    int n = 0;
    for (const Moment& m : moments(c)) {
        if (std::fabs(m.time - time) >= kSame) continue;
        for (const Member& k : m.keys) {
            char line[96];
            snprintf(line, sizeof line, "%s%s  %.2f", s.empty() ? "" : "\n", prop_title(*k.prop),
                     c.ktracks.at(*k.prop).keys[(size_t)k.idx].value);
            s += line;
            ++n;
        }
    }
    if (n > 1) s += "\nClick again for the next value, right-click to separate";
    tip("%s", s.c_str());
}

void drag_keys(View& v) {
    if (dragging(Drag::Pose)) drag_pose(v);
    else if (dragging(Drag::Key)) drag_one(v);
}

// ── Menu ─────────────────────────────────────────────────────────────────────

void key_menu_open(int ti, int ci, int source, float time) { s_menu = {ti, ci, source, time, true}; }

void key_menu(View& v) {
    if (s_menu.open) { ImGui::OpenPopup("##kf_ctx"); s_menu.open = false; }
    if (!kit::menu_begin("##kf_ctx")) return;
    AppState& s = v.s;
    const bool ok = valid_clip(s, s_menu.ti, s_menu.ci) &&
                    s_menu.source < (int)s.tracks[(size_t)s_menu.ti].clips[(size_t)s_menu.ci].fx_chain.size();
    if (!ok) { ImGui::CloseCurrentPopup(); kit::menu_end(); return; }
    Clip& c = s.tracks[(size_t)s_menu.ti].clips[(size_t)s_menu.ci];
    auto& keys = (s_menu.source >= 0 ? c.fx_chain[(size_t)s_menu.source] : c).ktracks;
    std::vector<std::string> here;
    for (auto& [name, track] : keys) if (track.find_nearest(s_menu.time, kSame) >= 0) here.push_back(name);
    std::sort(here.begin(), here.end());
    if (here.empty()) { ImGui::CloseCurrentPopup(); kit::menu_end(); return; }

    // The next free frames beside this moment, so separated keys stay apart.
    auto separate = [&](const std::string& prop) {
        const float dur = c.end - c.start, step = std::max(1.f / v.fps, 0.04f);
        auto taken = [&](float t) {
            for (auto& [name, track] : keys) if (track.find_nearest(t, 0.025f) >= 0) return true;
            return false;
        };
        float t = s_menu.time + step;
        while (t <= dur && taken(t)) t += step;
        if (t > dur) for (t = s_menu.time - step; t >= 0.f && taken(t);) t -= step;
        if (t < 0.f) return;
        PropTrack& track = keys[prop];
        move_key(track, track.find_nearest(s_menu.time, kSame), t);
    };
    if (kit::menu_item(ico::map_pin, "Go to keyframe")) seek_to(s, c.start + s_menu.time);
    const bool locked = s.tracks[(size_t)s_menu.ti].locked;
    if (here.size() > 1) {
        kit::menu_line();
        if (kit::menu_item(ico::arrows_split, "Separate all", nullptr, !locked)) {
            for (size_t i = 1; i < here.size(); ++i) separate(here[i]);
            s.kf_sel_idx = -1;
            history_push(s, "Separate keyframes");
        }
        for (auto& prop : here)
            if (kit::menu_item(0, (std::string("Separate ") + prop_title(prop)).c_str(), nullptr, !locked)) {
                separate(prop);
                s.kf_sel_idx = -1;
                history_push(s, "Separate keyframe");
            }
    }
    kit::menu_line();
    if (kit::menu_item(ico::trash, here.size() > 1 ? "Delete keyframes" : "Delete keyframe", nullptr, !locked, false, true)) {
        for (auto& prop : here) {
            PropTrack& track = keys[prop];
            track.keys.erase(track.keys.begin() + track.find_nearest(s_menu.time, kSame));
            if (track.keys.empty()) keys.erase(prop);
        }
        s.kf_sel_idx = -1;
        history_push(s, here.size() > 1 ? "Delete keyframes" : "Delete keyframe");
    }
    kit::menu_end();
}

}  // namespace tl

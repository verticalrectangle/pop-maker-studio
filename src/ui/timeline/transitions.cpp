// Transitions on the cut between two video clips.
#include "internal.h"
#include <algorithm>
#include <cmath>

namespace tl {

namespace {

struct { int ti = -1, ci = -1; bool open = false; } s_menu;

struct Kind { TransitionType type; const char* name; kit::Icon icon; };
constexpr Kind kKinds[] = {
    {TransitionType::Dissolve,  "Dissolve",      ico::intersect},
    {TransitionType::FadeBlack, "Fade to black", ico::moon},
    {TransitionType::DipWhite,  "Dip to white",  ico::sun},
    {TransitionType::Shake,     "Shake",         ico::vibrate},
};
const Kind& kind_of(TransitionType t) {
    for (const Kind& k : kKinds) if (k.type == t) return k;
    return kKinds[0];
}

// Clips `ci` and `ci + 1` meet, so the cut between them can carry a transition.
bool is_cut(const Track& t, int ci) {
    if (ci < 0 || ci + 1 >= (int)t.clips.size()) return false;
    const Clip &a = t.clips[(size_t)ci], &b = t.clips[(size_t)ci + 1];
    return a.clip_type == ClipType::Video && b.clip_type == ClipType::Video && std::fabs(b.start - a.end) <= 0.5f;
}

struct Cut {
    float x, x0, x1, y0, y1;            // x0..x1: the transition itself
    bool set;
    // Small on low rows, so the trim handles beside it stay in reach.
    float node() const { return std::clamp((y1 - y0) * 0.16f, 5.f, 9.f); }
};

Cut cut_at(const View& v, int ti, int ci) {
    const Clip& a = v.s.tracks[(size_t)ti].clips[(size_t)ci];
    const Row& r = v.rows[(size_t)ti];
    const float y = v.row_y(ti) + dim::pad, x = v.x(a.end);
    const bool bar = r.attached && (r.carries[(size_t)ci] || r.carries[(size_t)ci + 1]);
    const float y1 = y + r.body - dim::pad * 2.f - (bar ? dim::fx_bar : 0.f);
    return {x, x - a.transition_pre * v.s.tl_zoom, x + a.transition_post * v.s.tl_zoom, y, y1, a.transition_type != TransitionType::None};
}

}  // namespace

bool transition_hit(const View& v, int ti, Hit& hit) {
    const Track& t = v.s.tracks[(size_t)ti];
    for (int ci = 0; ci + 1 < (int)t.clips.size(); ++ci) {
        if (!is_cut(t, ci)) continue;
        const Cut c = cut_at(v, ti, ci);
        if (v.mouse.y < c.y0 || v.mouse.y > c.y1) continue;
        auto set = [&](Hit::Kind k) { hit.kind = k; hit.ti = ti; hit.ci = ci; return true; };
        if (!c.set) {
            if (std::hypot(v.mouse.x - c.x, v.mouse.y - (c.y0 + c.y1) * 0.5f) <= c.node() + 1.f) return set(Hit::CutAdd);
            continue;
        }
        const float reach = std::min(8.f, std::max(2.f, (c.x1 - c.x0) * 0.25f));
        if (v.mouse.x < c.x0 - 3.f || v.mouse.x > c.x1 + 3.f) continue;
        if (v.mouse.x <= c.x0 + reach) return set(Hit::CutStart);
        if (v.mouse.x >= c.x1 - reach) return set(Hit::CutEnd);
        return set(Hit::CutBody);
    }
    return false;
}

void transitions_draw(View& v, int ti, const Hit& hit) {
    using namespace kit;
    const Track& t = v.s.tracks[(size_t)ti];
    for (int ci = 0; ci + 1 < (int)t.clips.size(); ++ci) {
        if (!is_cut(t, ci)) continue;
        const Cut c = cut_at(v, ti, ci);
        if (std::max(c.x, c.x1) < v.x0 - 12.f || std::min(c.x, c.x0) > v.x1 + 12.f || c.y1 <= v.y0 || c.y0 >= v.y1) continue;
        const ImVec2 mid{snap(c.x), (c.y0 + c.y1) * 0.5f};
        const bool mine = hit.ti == ti && hit.ci == ci && hit.kind >= Hit::CutAdd && hit.kind <= Hit::CutBody;
        const bool open = s_menu.ti == ti && s_menu.ci == ci && ImGui::IsPopupOpen("##trans_picker");
        if (!c.set) {
            if (t.locked) continue;
            const bool near = v.in_rows && v.row_at(v.mouse.y) == ti && std::fabs(v.mouse.x - c.x) < 90.f && g_drag.kind == Drag::None;
            const float k = anim(ImGui::GetID((void*)(intptr_t)(0x7A000000 + ti * 8192 + ci)), near || open);
            const float r = std::lerp(3.f, c.node(), k);
            v.dl->AddCircleFilled(mid, r, color::overlay, 24);
            v.dl->AddCircle(mid, r, mine || open ? color::accent : mix(color::text_3, color::text_2, k), 24, 1.5f);
            if (k > 0.4f) draw_icon(v.dl, ico::plus, mid, r * 1.25f, mine || open ? color::accent : color::text);
            continue;
        }
        const Kind& kind = kind_of(t.clips[(size_t)ci].transition_type);
        const bool held = g_drag.ti == ti && g_drag.ci == ci && (dragging(Drag::CutStart) || dragging(Drag::CutEnd) || dragging(Drag::CutBody));
        const bool hot = mine || held || open;
        const float x0 = std::max(c.x0, v.x0 - 12.f), x1 = std::min(c.x1, v.x1 + 12.f), r = std::min(4.f, (c.x1 - c.x0) / 3.f);
        v.dl->AddRectFilled({x0, c.y0}, {x1, c.y1}, fade(color::floor, 0.45f), r);
        // The outgoing clip fades down as the incoming one fades up.
        v.dl->AddTriangleFilled({c.x0, c.y0}, {c.x0, c.y1}, {c.x1, c.y1}, fade(color::accent, hot ? 0.30f : 0.20f));
        v.dl->AddTriangleFilled({c.x1, c.y0}, {c.x1, c.y1}, {c.x0, c.y1}, fade(color::accent, hot ? 0.30f : 0.20f));
        v.dl->AddRect({x0, c.y0}, {x1, c.y1}, hot ? color::accent : color::accent_line, r, 0, hot ? 2.f : 1.f);
        if (c.x1 - c.x0 > 22.f) {
            v.dl->AddCircleFilled(mid, c.node(), color::overlay, 24);
            draw_icon(v.dl, kind.icon, mid, c.node() * 1.45f, hot ? color::text : color::text_2);
        }
        for (bool start : {true, false}) {
            if (!(mine && hit.kind == (start ? Hit::CutStart : Hit::CutEnd)) && !dragging(start ? Drag::CutStart : Drag::CutEnd)) continue;
            if (!mine && !held) continue;
            const float x = start ? c.x0 : c.x1 - 4.f;
            v.dl->AddRectFilled({x, c.y0}, {x + 4.f, c.y1}, color::accent_hover, 2.f);
        }
    }
}

void transition_press(View& v, const Hit& hit) {
    if (v.s.tracks[(size_t)hit.ti].locked) return;
    const Clip& a = v.s.tracks[(size_t)hit.ti].clips[(size_t)hit.ci];
    if (hit.kind == Hit::CutAdd) { s_menu = {hit.ti, hit.ci, true}; return; }
    drag_start(v, hit.kind == Hit::CutStart ? Drag::CutStart : hit.kind == Hit::CutEnd ? Drag::CutEnd : Drag::CutBody, hit.ti, hit.ci);
    g_drag.a = a.transition_pre;
    g_drag.b = a.transition_post;
    g_drag.c = a.start;
}

void drag_transition(View& v) {
    if (!dragging(Drag::CutStart) && !dragging(Drag::CutEnd) && !dragging(Drag::CutBody)) return;
    AppState& s = v.s;
    if (!valid_clip(s, g_drag.ti, g_drag.ci) || !is_cut(s.tracks[(size_t)g_drag.ti], g_drag.ci)) { drag_end(); return; }
    auto& clips = s.tracks[(size_t)g_drag.ti].clips;
    Clip &a = clips[(size_t)g_drag.ci], &b = clips[(size_t)g_drag.ci + 1];
    const float dt = (v.mouse.x - g_drag.down.x) / s.tl_zoom, la = a.end - a.start, lb = b.end - b.start;
    if (ImGui::IsMouseDragging(0)) {
        g_drag.moved = true;
        const float least = 1.f / v.fps;
        if (dragging(Drag::CutStart))    a.transition_pre  = snap_to_frame(s, std::clamp(g_drag.a - dt, least, std::max(least, la - 0.05f)));
        else if (dragging(Drag::CutEnd)) a.transition_post = snap_to_frame(s, std::clamp(g_drag.b + dt, least, std::max(least, lb - 0.05f)));
        else {
            // The pair moves as one, between its neighbours.
            float lo = 0.f, hi = 1e9f;
            for (int i = 0; i < (int)clips.size(); ++i) {
                if (i == g_drag.ci || i == g_drag.ci + 1 || is_fx(clips[(size_t)i])) continue;
                if (clips[(size_t)i].start < g_drag.c) lo = std::max(lo, clips[(size_t)i].end);
                else                                   hi = std::min(hi, clips[(size_t)i].start);
            }
            a.start = snap_to_frame(s, std::max(lo, std::min(g_drag.c + dt, hi - la - lb)));
            a.end = b.start = a.start + la;
            b.end = b.start + lb;
        }
    }
    if (ImGui::IsMouseDown(0)) return;
    if (g_drag.moved) history_push(s, dragging(Drag::CutBody) ? "Move clips" : "Adjust transition");
    else if (dragging(Drag::CutBody)) s_menu = {g_drag.ti, g_drag.ci, true};
    drag_end();
}

void transition_menu(View& v) {
    AppState& s = v.s;
    if (s_menu.open) {
        s_menu.open = false;
        if (valid_clip(s, s_menu.ti, s_menu.ci)) {
            ImVec2 at{v.x(s.tracks[(size_t)s_menu.ti].clips[(size_t)s_menu.ci].end) - 90.f, v.row_y(s_menu.ti) - 6.f};
            const ImVec2 screen = ImGui::GetIO().DisplaySize;
            ImGui::SetNextWindowPos({std::clamp(at.x, 4.f, screen.x - 204.f), std::max(4.f, at.y)}, ImGuiCond_Always, {0.f, 1.f});
            ImGui::OpenPopup("##trans_picker");
        }
    }
    if (!kit::menu_begin("##trans_picker")) return;
    if (valid_clip(s, s_menu.ti, s_menu.ci)) {
        Clip& a = s.tracks[(size_t)s_menu.ti].clips[(size_t)s_menu.ci];
        for (const Kind& k : kKinds)
            if (kit::menu_item(k.icon, k.name, nullptr, true, a.transition_type == k.type)) {
                a.transition_type = k.type;
                if (a.transition_pre <= 0.f)  a.transition_pre  = 0.25f;
                if (a.transition_post <= 0.f) a.transition_post = 0.25f;
                history_push(s, "Transition");
                ImGui::CloseCurrentPopup();
            }
        if (a.transition_type != TransitionType::None) {
            kit::menu_line();
            if (kit::menu_item(ico::trash, "Remove", nullptr, true, false, true)) {
                a.transition_type = TransitionType::None;
                a.transition_pre = a.transition_post = 0.f;
                history_push(s, "Remove transition");
                ImGui::CloseCurrentPopup();
            }
        }
    }
    kit::menu_end();
}

}  // namespace tl

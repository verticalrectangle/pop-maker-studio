// Effect clips: which clip they belong to, joining them, and how they look.
#include "internal.h"
#include "body_fx.h"
#include <algorithm>
#include <cmath>

namespace tl {

namespace {

struct { int ti = -1, ci = -1; double since = 0.0; } s_joined;
// A loose effect lying on a clip attaches to it after kHold.
struct { int ti = -1, ci = -1, host = -1; double since = 0.0; size_t history = 0; } s_pending;

bool audio_host(const Clip& c) {
    return c.clip_type == ClipType::Audio || c.clip_type == ClipType::Record || clip_is_videolike_type(c.clip_type);
}
bool video_host(const Clip& c) { return clip_is_videolike_type(c.clip_type) || c.clip_type == ClipType::Background; }

const char* entry_name(const Clip& e) {
    if (e.clip_type == ClipType::BodyFX)
        if (const BodyFXInfo* i = body_fx_find_info(e.body_fx_type)) return i->title;
    return fx_type_display(e.fx_type);
}

struct Part { int ci; float x0, x1; std::string name; bool audio; };

// The effects written on the bar under a clip, left to right.
std::vector<Part> bar_parts(const View& v, int ti, int ci, const Box& b) {
    std::vector<Part> out;
    float x = std::max(b.cx0, v.x0) + dim::toggle;
    const float end = std::min(b.cx1, v.x1) - 4.f;
    for (int pass = 0; pass < 2; ++pass)
        for (int k : attached_to(v, ti, ci)) {
            const Clip& c = v.s.tracks[(size_t)ti].clips[(size_t)k];
            if (fx_brick_is_audio_kind(c) != (pass == 1)) continue;
            Part p{k, x, x, fx_title(c), pass == 1};
            p.x1 = std::min(end, x + 17.f + kit::text_width(kit::Text::Micro, p.name) + 10.f);
            x = p.x1;
            out.push_back(std::move(p));
        }
    return out;
}

void toggle_mark(ImDrawList* dl, ImVec2 c, bool open, bool hot) {
    kit::draw_icon(dl, open ? ico::caret_down : ico::caret_right, c, 12.f, hot ? kit::color::text : kit::color::text_2, true);
}

}  // namespace

bool is_fx(const Clip& c) {
    return c.clip_type == ClipType::Effect || c.clip_type == ClipType::MultiFX || c.clip_type == ClipType::BodyFX ||
           c.clip_type == ClipType::AudioMultiFX;
}
bool is_chain(const Clip& c) { return c.clip_type == ClipType::MultiFX || c.clip_type == ClipType::AudioMultiFX; }

bool fx_opens(const AppState& s, int ti, const Clip& c) {
    if (is_chain(c)) return !fx_clip_is_glass(s, ti, c);
    return c.clip_type == ClipType::Effect && !c.fx_coupled && fx_brick_is_video(c);
}

// Effects may lie over content, but two of the same kind (picture or sound)
// must join or move apart.
bool clips_conflict(const Clip& a, const Clip& b) {
    if (is_fx(a) != is_fx(b) || fx_brick_is_audio_kind(a) != fx_brick_is_audio_kind(b)) return false;
    return a.start < b.end && a.end > b.start;
}

void merge_fx(Clip& target, const Clip& dragged) {
    if (!is_chain(target)) {
        Clip first = target;
        first.clip_type = target.clip_type == ClipType::BodyFX ? ClipType::BodyFX : ClipType::Effect;
        first.rel_start = first.rel_end = 0.f;
        target.clip_type = fx_brick_is_audio_kind(target) ? ClipType::AudioMultiFX : ClipType::MultiFX;
        target.fx_chain = {std::move(first)};
        target.fx_chain_selected = 0;
    }
    if (is_chain(dragged)) {
        target.fx_chain.insert(target.fx_chain.end(), dragged.fx_chain.begin(), dragged.fx_chain.end());
    } else {
        target.fx_chain.push_back(dragged);
        target.fx_chain.back().rel_start = target.fx_chain.back().rel_end = 0.f;
    }
}

// The clip under `at` wins; without one, the clip the effect covers most.
int fx_host_pick(const AppState& s, int ti, int skip_ci, bool audio, float t0, float t1, float at) {
    if (ti < 0 || ti >= (int)s.tracks.size()) return -1;
    const auto& clips = s.tracks[(size_t)ti].clips;
    int best = -1;
    float most = 0.05f;
    for (int i = 0; i < (int)clips.size(); ++i) {
        const Clip& c = clips[(size_t)i];
        if (i == skip_ci || !(audio ? audio_host(c) : video_host(c))) continue;
        if (at >= 0.f && at >= c.start && at < c.end) return i;
        if (float o = std::min(t1, c.end) - std::max(t0, c.start); o > most) { most = o; best = i; }
    }
    return best;
}

void fx_joined(int ti, int ci) { s_joined = {ti, ci, ImGui::GetTime()}; }

// For an effect dropped right onto a clip. The caller records the undo step.
int couple_now(AppState& s, int ti, int ci, float at) {
    if (!valid_clip(s, ti, ci)) return ci;
    const Clip& c = s.tracks[(size_t)ti].clips[(size_t)ci];
    const bool audio = fx_brick_is_audio_kind(c);
    if (c.fx_coupled || !is_fx(c) || (!audio && !fx_brick_is_video(c))) return ci;
    int host = fx_host_pick(s, ti, ci, audio, c.start, c.end, at);
    if (host < 0) return ci;
    int now = timeline_couple_fx_brick(s, ti, ci, host);
    fx_joined(ti, now);
    return now;
}

bool couple_tick(AppState& s) {
    int ti = -1, ci = -1, host = -1;
    for (int t = 0; t < (int)s.tracks.size() && ti < 0; ++t)
        for (int i = 0; i < (int)s.tracks[(size_t)t].clips.size(); ++i) {
            const Clip& c = s.tracks[(size_t)t].clips[(size_t)i];
            if (!is_fx(c) || c.fx_coupled) continue;
            const bool audio = fx_brick_is_audio_kind(c);
            if (!audio && !fx_brick_is_video(c)) continue;
            if (dragging_clip() && g_drag.ti == t && g_drag.ci == i) continue;
            if (int h = fx_host_pick(s, t, i, audio, c.start, c.end, c.start); h >= 0) { ti = t; ci = i; host = h; break; }
        }
    if (ti != s_pending.ti || ci != s_pending.ci || host != s_pending.host) {
        s_pending = {ti, ci, host, ImGui::GetTime(), history_entries().size()};
        return false;
    }
    if (ti < 0 || ImGui::GetTime() - s_pending.since < kHold) return false;
    int now = timeline_couple_fx_brick(s, ti, ci, host);
    select_only(s, ti, now);
    fx_joined(ti, now);
    // The drop and what followed are one undo step, or undoing would leave the
    // loose effect on the clip, where it attaches again.
    if (s_pending.history == history_entries().size()) history_amend(s, "Attach effect");
    else                                               history_push(s, "Attach effect");
    s_pending = {};
    return true;
}

std::vector<int> attached_to(const View& v, int ti, int ci) {
    std::vector<int> out;
    const Row& r = v.rows[(size_t)ti];
    if (r.attached && r.carries[(size_t)ci])
        for (int i = 0; i < (int)r.host.size(); ++i) if (r.host[(size_t)i] == ci) out.push_back(i);
    return out;
}

std::string fx_title(const Clip& c) {
    if (!is_chain(c)) return entry_name(c);
    if (c.fx_chain.empty()) return "Effects";
    std::string s = entry_name(c.fx_chain[0]);
    for (size_t i = 1; i < c.fx_chain.size() && i < 3; ++i) s += std::string(", ") + entry_name(c.fx_chain[i]);
    if (c.fx_chain.size() > 3) s += " +" + std::to_string(c.fx_chain.size() - 3);
    return s;
}

// ── Drawing ──────────────────────────────────────────────────────────────────

// A loose effect changes everything below it, an audio bus the sound down to
// the next bus. A faint column shows how far that reaches.
void fx_scope_draw(View& v) {
    AppState& s = v.s;
    for (int ti = 0; ti + 1 < v.tracks(); ++ti) {
        const auto& clips = s.tracks[(size_t)ti].clips;
        for (int ci = 0; ci < (int)clips.size(); ++ci) {
            const Clip& c = clips[(size_t)ci];
            const bool bus = c.clip_type == ClipType::Bus;
            if (!bus && !((c.clip_type == ClipType::Effect || c.clip_type == ClipType::MultiFX) && !c.fx_coupled)) continue;
            const float x0 = std::max(v.x0, v.x(c.start)), x1 = std::min(v.x1, v.x(c.end));
            if (x1 <= x0) continue;
            int last = v.tracks();
            if (bus)
                for (int t = ti + 1; t < last; ++t)
                    for (auto& o : s.tracks[(size_t)t].clips)
                        if (o.clip_type == ClipType::Bus && o.start < c.end && o.end > c.start) { last = t; break; }
            const float top = v.row_y(ti) + v.rows[(size_t)ti].body - dim::pad, y1 = std::min(v.y1, v.row_y(last));
            if (y1 <= std::max(top, v.y0)) continue;
            const bool hot = selected(s, ti, ci) || (v.in_rows && v.mouse.x >= x0 && v.mouse.x < x1 && v.row_at(v.mouse.y) == ti);
            const float k = kit::anim(ImGui::GetID((void*)(intptr_t)(0x5C000000 + ti * 8192 + ci)), hot);
            const ImU32 tint = kit::mix(bus || fx_brick_is_audio_kind(c) ? kit::color::clip_audio : kit::color::clip_effect, kit::color::text, 0.25f);
            gradient(v.dl, {x0, std::max(top, v.y0)}, {x1, y1}, kit::fade(tint, 0.13f + 0.12f * k), kit::fade(tint, 0.03f + 0.07f * k));
            for (float x : {v.x(c.start), v.x(c.end) - 1.f})
                if (x >= v.x0 && x < v.x1)
                    v.dl->AddRectFilled({kit::snap(x), top}, {kit::snap(x) + 1.f, y1}, kit::fade(tint, 0.25f + 0.45f * k));
        }
    }
}

void fx_clip_draw(View& v, int ti, int ci, const Box& b, const Hit& hit) {
    using namespace kit;
    const Clip& c = v.s.tracks[(size_t)ti].clips[(size_t)ci];
    const bool sel = selected(v.s, ti, ci), hov = hit.on(ti, ci), opens = lane_count(v, ti, ci) > 0;
    const float r = std::min(5.f, (b.cx1 - b.cx0) / 3.f), mid = (b.y0 + b.y1) * 0.5f;
    v.dl->AddRectFilled({b.x0, b.y0}, {b.x1, b.y1}, mix(clip_tint(c), color::floor, sel ? 0.36f : hov ? 0.42f : 0.50f), r);
    if (b.cx1 - b.cx0 < 14.f) return;
    const ClipName n = clip_name(c);
    float x = std::max(b.cx0, v.x0) + dim::inset;
    const float end = std::min(b.cx1, v.x1) - 6.f;
    if (opens) { toggle_mark(v.dl, {std::max(b.cx0, v.x0) + 15.f, mid}, c.fx_expanded, hit.is(Hit::FxToggle, ti, ci)); x += 14.f; }
    if (end - x > 14.f) { draw_icon(v.dl, n.icon, {x + 6.f, mid}, 14.f, color::text); x += 18.f; }
    const bool below = !c.fx_coupled && c.clip_type != ClipType::AudioMultiFX && end - x > 70.f;
    if (below) draw_icon(v.dl, ico::arrow_line_down, {end - 6.f, mid}, 13.f, fade(color::text, 0.6f));
    if (end - x > 12.f) draw_text(v.dl, Text::Caption, {x, b.y0}, {end - (below ? 18.f : 0.f), b.y1}, color::text, n.text);
    if (is_chain(c)) {
        static std::vector<Pose> poses;
        poses.clear();
        for (auto& e : c.fx_chain) poses_of(e, poses);
        poses_draw(v.dl, poses, b.cx0, v.s.tl_zoom, b.x0, b.x1, b.y1 - 5.f, -1.f, -1.f, 3.f);
    }
}

void fx_bar_draw(View& v, int ti, int ci, const Box& b, const Hit& hit) {
    using namespace kit;
    const Clip& c = v.s.tracks[(size_t)ti].clips[(size_t)ci];
    const float r = std::min(5.f, (b.cx1 - b.cx0) / 3.f), mid = (b.fx + b.y1) * 0.5f;
    const std::vector<Part> parts = bar_parts(v, ti, ci, b);
    const bool sound = !parts.empty() && parts.front().audio;
    const bool hov = hit.on(ti, ci) && (hit.kind == Hit::FxBar || hit.kind == Hit::FxToggle);
    v.dl->AddRectFilled({b.x0, b.fx}, {b.x1, b.y1}, mix(sound ? color::clip_audio : color::clip_effect, color::floor, hov ? 0.34f : 0.46f), r,
                        ImDrawFlags_RoundCornersBottom);
    v.dl->AddRectFilled({b.x0, b.fx}, {b.x1, b.fx + 1.f}, fade(color::floor, 0.6f));
    const float left = std::max(b.cx0, v.x0);
    if (std::min(b.cx1, v.x1) - left < 18.f) return;
    toggle_mark(v.dl, {left + 15.f, mid}, c.fx_expanded, hit.is(Hit::FxToggle, ti, ci));
    for (const Part& p : parts) {
        if (p.x1 - p.x0 < 12.f) continue;
        const bool on = hit.is(Hit::FxBar, ti, ci) && hit.idx == p.ci;
        const ImU32 col = on ? color::text : fade(color::text, 0.82f);
        draw_icon(v.dl, p.audio ? ico::waveform : ico::sparkle, {p.x0 + 6.f, mid}, 12.f, col);
        draw_text(v.dl, Text::Micro, {p.x0 + 16.f, b.fx}, {p.x1, b.y1}, col, p.name);
    }
    static std::vector<Pose> poses;
    poses.clear();
    for (const Part& p : parts) {
        const Clip& f = v.s.tracks[(size_t)ti].clips[(size_t)p.ci];
        poses_of(f, poses);
        for (auto& e : f.fx_chain) poses_of(e, poses);
    }
    const float clear = parts.empty() ? b.x0 : parts.back().x1;
    poses_draw(v.dl, poses, b.cx0, v.s.tl_zoom, clear, b.x1, mid, -1.f, -1.f, 3.f);
}

int fx_bar_at(const View& v, int ti, int ci, const Box& b, float x) {
    const std::vector<Part> parts = bar_parts(v, ti, ci, b);
    for (const Part& p : parts) if (x < p.x1) return p.ci;
    return parts.empty() ? -1 : parts.back().ci;
}

void fx_overlays_draw(View& v, int ti) {
    Box b;
    auto center = [&] { return ImVec2{(std::max(b.cx0, v.x0) + std::min(b.cx1, v.x1)) * 0.5f, (b.y0 + b.y1) * 0.5f}; };
    if (dragging(Drag::Move) && g_drag.over_ti == ti && valid_clip(v.s, ti, g_drag.over_ci) && clip_box(v, ti, g_drag.over_ci, b)) {
        v.dl->AddRect({b.x0, b.y0}, {b.x1, b.y1}, kit::color::accent, 5.f, 0, 2.f);
        hold_ring(v.dl, center(), g_drag.over_since);
    }
    if (s_pending.ti == ti && valid_clip(v.s, ti, s_pending.ci) && clip_box(v, ti, s_pending.ci, b)) {
        v.dl->AddRect({b.x0, b.y0}, {b.x1, b.y1}, kit::color::accent_line, 5.f, 0, 1.5f);
        hold_ring(v.dl, center(), s_pending.since);
    }
    if (s_joined.ti == ti) {
        const float k = (float)(ImGui::GetTime() - s_joined.since) / 0.45f;
        if (k >= 1.f || !valid_clip(v.s, ti, s_joined.ci)) s_joined.ti = -1;
        else if (clip_box(v, ti, s_joined.ci, b)) {
            const float grow = 10.f * (1.f - (1.f - k) * (1.f - k));
            v.dl->AddRect({b.x0 - grow, b.y0 - grow}, {b.x1 + grow, b.y1 + grow}, kit::fade(kit::color::accent, 0.9f * (1.f - k)), 5.f + grow, 0, 2.f);
        }
    }
}

}  // namespace tl

#include "studio_types.h"
#include "studio_shared.h"
#include "panel_media.h"
#include "app.h"
#include "audio.h"
#include "video.h"
#include "proxy.h"
#include "history.h"
#include "project.h"
#include "fx_shader.h"
#include "kit/kit.h"
#include <imgui.h>
#include <imgui_internal.h>
#include <filesystem>
#include <algorithm>
#include <set>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <chrono>

namespace fs = std::filesystem;

extern double s_scrub_until;  // owned by canvas.cpp (used in ui_studio scrub expiry)

// ── Shared source-duration cache ──────────────────────────────────────────────
std::unordered_map<std::string, float> s_source_durations;

// ── Time formatting ───────────────────────────────────────────────────────────
std::string fmt_time(float s) {
    int m  = (int)(s / 60);
    int sc = (int)s % 60;
    int cs = (int)((s - floorf(s)) * 100.f);
    char buf[20]; snprintf(buf, sizeof(buf), "%d:%02d.%02d", m, sc, cs);
    return buf;
}

std::string fmt_time_short(float s) {
    int m  = (int)(s / 60);
    int sc = (int)s % 60;
    char buf[12]; snprintf(buf, sizeof(buf), "%d:%02d", m, sc);
    return buf;
}

// ── Multi-selection ops ───────────────────────────────────────────────────────
bool delete_selected_clips(AppState& state) {
    auto is_fx = [](const Clip& c) {
        return c.clip_type == ClipType::Effect  || c.clip_type == ClipType::MultiFX ||
               c.clip_type == ClipType::BodyFX  || c.clip_type == ClipType::AudioMultiFX;
    };
    // A content clip's welded FX bricks must die with it — otherwise deleting the
    // content (selecting a glass brick selects its host) leaves the FX orphaned.
    auto add_coupled = [&](int ti, int ci, std::vector<int>& out) {
        auto& cls = state.tracks[(size_t)ti].clips;
        for (int k = 0; k < (int)cls.size(); ++k)
            if (k != ci && cls[(size_t)k].fx_coupled && is_fx(cls[(size_t)k]) &&
                fx_coupled_host(state, ti, cls[(size_t)k]) == ci)
                out.push_back(k);
    };
    // Deleting a "Remove Background" body-FX brick turns the cutout back off on
    // its host clip — otherwise the decode-time bg_remove_on flag lingers and the
    // background stays removed even though the effect is gone.
    auto clear_bg_for_deleted = [&](int ti, const std::vector<int>& dels) {
        auto& cls = state.tracks[(size_t)ti].clips;
        for (int k : dels) {
            if (k < 0 || k >= (int)cls.size()) continue;
            const Clip& d = cls[(size_t)k];
            if (d.clip_type != ClipType::BodyFX ||
                d.body_fx_type != BodyFXType::RemoveBackground) continue;
            for (auto& h : cls)
                if (clip_is_videolike_type(h.clip_type) && !h.source_id.empty() &&
                    h.source_id == d.source_id) {
                    h.bg_remove_on     = false;
                    h.bg_remove_status = BgRemoveStatus::Idle;
                }
        }
    };

    if (state.clip_selection.size() <= 1) {
        if (state.selected_track < 0 || state.selected_clip < 0) return false;
        if (state.selected_track >= (int)state.tracks.size()) return false;
        Track& tr = state.tracks[state.selected_track];
        if (state.selected_clip >= (int)tr.clips.size()) return false;
        std::vector<int> dels{state.selected_clip};
        add_coupled(state.selected_track, state.selected_clip, dels);
        std::sort(dels.begin(), dels.end(), std::greater<int>());
        clear_bg_for_deleted(state.selected_track, dels);
        for (int k : dels)
            if (k >= 0 && k < (int)tr.clips.size()) tr.clips.erase(tr.clips.begin() + k);
        state.selected_clip = -1;
        state.clip_selection.clear();
        return true;
    }
    // Group by track; delete descending so erase() doesn't shift indices
    // out from under us within a track.
    std::vector<std::vector<int>> by_track(state.tracks.size());
    for (auto& [ti, ci] : state.clip_selection)
        if (ti >= 0 && ti < (int)state.tracks.size()) {
            by_track[ti].push_back(ci);
            add_coupled(ti, ci, by_track[ti]);
        }
    for (int ti = 0; ti < (int)by_track.size(); ++ti) {
        auto& cis = by_track[ti];
        std::sort(cis.begin(), cis.end(), std::greater<int>());
        cis.erase(std::unique(cis.begin(), cis.end()), cis.end());
        clear_bg_for_deleted(ti, cis);
        for (int ci : cis)
            if (ci >= 0 && ci < (int)state.tracks[ti].clips.size())
                state.tracks[ti].clips.erase(state.tracks[ti].clips.begin() + ci);
    }
    state.clip_selection.clear();
    state.selected_clip = -1;
    return true;
}

bool duplicate_selected_clips(AppState& state) {
    auto valid = [&](int ti, int ci) {
        return ti >= 0 && ti < (int)state.tracks.size() &&
               ci >= 0 && ci < (int)state.tracks[ti].clips.size();
    };
    if (state.clip_selection.size() <= 1) {
        if (!valid(state.selected_track, state.selected_clip)) return false;
        Track& tr = state.tracks[state.selected_track];
        Clip dup = tr.clips[state.selected_clip];
        if (dup.clip_type == ClipType::Lyrics) dup.source_id.clear();  // duplicated lyric is freestanding — survives a typography regen
        float len = dup.end - dup.start;
        dup.start = dup.end;
        dup.end   = dup.start + len;
        tr.clips.insert(tr.clips.begin() + state.selected_clip + 1, dup);
        state.selected_clip = state.selected_clip + 1;
        state.clip_selection.clear();
        state.clip_selection.insert({state.selected_track, state.selected_clip});
        return true;
    }
    float gmin =  1e30f, gmax = -1e30f;
    for (auto& [ti, ci] : state.clip_selection) {
        if (!valid(ti, ci)) continue;
        const Clip& c = state.tracks[ti].clips[ci];
        gmin = fminf(gmin, c.start);
        gmax = fmaxf(gmax, c.end);
    }
    if (!(gmax > gmin)) return false;
    float shift = gmax - gmin;
    // Snapshot per-track originals first; append copies after so we don't
    // duplicate clips we just inserted.
    std::vector<std::vector<Clip>> dups(state.tracks.size());
    for (auto& [ti, ci] : state.clip_selection) {
        if (!valid(ti, ci)) continue;
        Clip d = state.tracks[ti].clips[ci];
        if (d.clip_type == ClipType::Lyrics) d.source_id.clear();  // duplicated lyric is freestanding
        d.start += shift;
        d.end   += shift;
        dups[ti].push_back(std::move(d));
    }
    state.clip_selection.clear();
    int new_primary_ti = -1, new_primary_ci = -1;
    for (int ti = 0; ti < (int)dups.size(); ++ti) {
        for (auto& d : dups[ti]) {
            state.tracks[ti].clips.push_back(std::move(d));
            int nci = (int)state.tracks[ti].clips.size() - 1;
            state.clip_selection.insert({ti, nci});
            if (new_primary_ti < 0) { new_primary_ti = ti; new_primary_ci = nci; }
        }
    }
    if (new_primary_ti >= 0) {
        state.selected_track = new_primary_ti;
        state.selected_clip  = new_primary_ci;
    }
    return true;
}

void seek_to(AppState& state, float t) {
    // Quantize to the timeline frame grid (falls back to 30 fps). A hard-coded
    // 30 fps grid eats sub-frame steps for >30 fps content, which made the
    // back-arrow stick at high zoom on 60 fps footage.
    t = snap_to_frame(state, t);
    // Never past the last playable frame (a playhead at `duration` shows nothing).
    t = fmaxf(0.f, fminf(t, last_playable_time(state)));
    state.playhead = t;
    audio_seek(t);
    if (state.playing) {
        state.play_start_pos  = t;
        state.play_start_wall = std::chrono::steady_clock::now();
    } else {
        audio_play();
        s_scrub_until = ImGui::GetTime() + 0.08;
    }
}

void toggle_play(AppState& state) {
    state.playing = !state.playing;
    if (state.playing) {
        state.play_start_pos  = state.playhead;
        state.play_start_wall = std::chrono::steady_clock::now();
        audio_seek(state.playhead);
        audio_play();
    } else {
        audio_pause();
    }
}

void normalize_timeline_to_grid(AppState& state) {
    float fps = tl_fps(state);
    if (!(fps > 0.f)) return;
    auto q = [fps](float t){ return std::roundf(t * fps) / fps; };
    for (auto& tr : state.tracks)
        for (auto& c : tr.clips) {
            c.start = q(c.start);
            c.end   = q(c.end);
            if (c.end <= c.start) c.end = c.start + 1.f / fps;   // never collapse below a frame
            c.in_point        = fmaxf(0.f, q(c.in_point));
            c.transition_pre  = fmaxf(0.f, q(c.transition_pre));
            c.transition_post = fmaxf(0.f, q(c.transition_post));
            c.fade_in         = fmaxf(0.f, q(c.fade_in));
            c.fade_out        = fmaxf(0.f, q(c.fade_out));
            for (auto& kv : c.ktracks)
                for (auto& k : kv.second.keys) k.time = fmaxf(0.f, q(k.time));
        }
    for (auto& m : state.markers) m.time = fmaxf(0.f, q(m.time));
    if (state.loop_in  >= 0.f) state.loop_in  = q(state.loop_in);
    if (state.loop_out >= 0.f) state.loop_out = q(state.loop_out);
}

bool loop_region(const AppState& state, float& lo, float& hi) {
    bool custom = state.loop_in >= 0.f && state.loop_out > state.loop_in;
    lo = custom ? fmaxf(0.f, state.loop_in) : 0.f;
    hi = custom ? state.loop_out : state.duration;
    // The brace edges are the loop's wrap points — force them onto the frame
    // grid so a loop can never cycle mid-frame (set paths already snap; this is
    // the belt-and-braces guard for older saved regions).
    if (custom) { lo = snap_to_frame(state, lo); hi = snap_to_frame(state, hi); }
    if (hi > state.duration) hi = state.duration;   // never cycle past content
    if (hi <= lo) { lo = 0.f; hi = state.duration; return false; }  // degenerate → whole
    return custom;
}

int marker_add(AppState& state, float time, const char* label) {
    Marker m;
    m.time = snap_to_frame(state, fmaxf(0.f, time));
    if (label && *label) {
        m.label = label;
    } else {
        char buf[24];
        snprintf(buf, sizeof(buf), "Marker %d", (int)state.markers.size() + 1);
        m.label = buf;
    }
    // Keep markers sorted by time so prev/next jumps and the ruler walk are linear.
    auto it = std::lower_bound(state.markers.begin(), state.markers.end(), m.time,
                               [](const Marker& a, float t){ return a.time < t; });
    int idx = (int)(it - state.markers.begin());
    state.markers.insert(it, std::move(m));
    history_push(state, "Add marker");
    return idx;
}

// ── Cross-surface FX clipboard ──────────────────────────────────────────────────
Clip s_fx_clipboard;
bool s_fx_clipboard_has   = false;
bool s_fx_clipboard_audio = false;

void fx_clip_copy(const Clip& se, bool audio) {
    s_fx_clipboard = se; s_fx_clipboard_has = true; s_fx_clipboard_audio = audio;
}
bool fx_clip_can_paste(const Clip& brick) {
    return s_fx_clipboard_has && s_fx_clipboard_audio == fx_brick_is_audio_kind(brick);
}
void fx_chain_duplicate(AppState& state, Clip& brick, int idx) {
    if (idx < 0 || idx >= (int)brick.fx_chain.size()) return;
    Clip cp = brick.fx_chain[(size_t)idx];                  // copies params + keyframes
    brick.fx_chain.insert(brick.fx_chain.begin() + idx + 1, std::move(cp));
    brick.fx_chain_selected = idx + 1;
    history_push(state, std::string(fx_brick_is_audio_kind(brick) ? "Audio Multi-FX: " : "Multi-FX: ") + "duplicate effect");
}
void fx_chain_paste(AppState& state, Clip& brick, int after_idx) {
    if (!fx_clip_can_paste(brick)) return;
    int n  = (int)brick.fx_chain.size();
    int at = (after_idx >= 0 && after_idx < n) ? after_idx + 1 : n;
    brick.fx_chain.insert(brick.fx_chain.begin() + at, s_fx_clipboard);
    brick.fx_chain_selected = at;
    history_push(state, std::string(fx_brick_is_audio_kind(brick) ? "Audio Multi-FX: " : "Multi-FX: ") + "paste effect");
}
void fx_chain_delete(AppState& state, Clip& brick, int idx) {
    if (idx < 0 || idx >= (int)brick.fx_chain.size()) return;
    brick.fx_chain.erase(brick.fx_chain.begin() + idx);
    int n = (int)brick.fx_chain.size();
    if (n == 0)                             brick.fx_chain_selected = -1;
    else if (brick.fx_chain_selected > idx) brick.fx_chain_selected--;
    else if (brick.fx_chain_selected >= n)  brick.fx_chain_selected = n - 1;
    history_push(state, std::string(fx_brick_is_audio_kind(brick) ? "Audio Multi-FX: " : "Multi-FX: ") + "remove effect");
}

bool kf_slider(AppState& state, Clip& clip, int sel_ti, int sel_ci, const char* prop, const char* label,
               float* val_ptr, float vmin, float vmax, const char* fmt, float disp, const char* prop2) {
    // Keys live on frames: take the clip-local time from the snapped playhead.
    const float t_local = snap_to_frame(state.playhead, (int)tl_fps(state)) - clip.start;
    const float kf_tol  = 0.5f / fmaxf(1.f, tl_fps(state));
    auto it = clip.ktracks.find(prop);
    PropTrack* pt = it != clip.ktracks.end() && !it->second.empty() ? &it->second : nullptr;
    const bool on_key = pt && pt->find_nearest(t_local, kf_tol) >= 0;

    float v = pt ? clip.eval_prop(prop, state.playhead) : *val_ptr;
    const ImVec2 row0 = ImGui::GetCursorScreenPos();
    const float row_w = ImGui::GetContentRegionAvail().x;
    kit::PropEvent ev = kit::prop(label, &v, {.min = vmin, .max = vmax, .def = clip_prop_default(prop, *val_ptr), .fmt = fmt,
        .scale = disp, .key = on_key ? kit::Key::On : pt ? kit::Key::Animated : kit::Key::Off, .id = prop});

    auto key_at = [&](PropTrack& tr, float raw) {
        int k = tr.find_nearest(t_local, kf_tol);
        if (k >= 0) tr.keys[(size_t)k].value = raw; else tr.set(t_local, raw);
    };
    if (ev.changed) {
        *val_ptr = v;
        if (pt) {
            key_at(*pt, v);
            if (prop2) key_at(clip.ktracks[prop2], v);
        }
    }
    if (ev.committed) history_push(state, std::string(ev.reset ? "Reset " : "Edit ") + label);

    if (pt && (ev.key_prev || ev.key_next)) {
        float to = -1.f;
        for (auto& k : pt->keys) {
            if (ev.key_prev && k.time < t_local - 1e-4f) to = k.time;
            if (ev.key_next && k.time > t_local + 1e-4f) { to = k.time; break; }
        }
        if (to >= 0.f) seek_to(state, clip.start + to);
    }
    if (ev.key_toggle && on_key) {
        for (const char* p : {prop, prop2}) {
            auto k = p ? clip.ktracks.find(p) : clip.ktracks.end();
            if (k == clip.ktracks.end()) continue;
            k->second.remove_at(t_local, kf_tol);
            if (k->second.empty()) clip.ktracks.erase(k);
        }
        history_push(state, std::string("Remove keyframe: ") + label);
    } else if (ev.key_toggle) {
        clip.ktracks[prop].set(t_local, clip.eval_prop(prop, state.playhead));
        if (prop2) clip.ktracks[prop2].set(t_local, clip.eval_prop(prop2, state.playhead));
        state.kf_sel_track = sel_ti; state.kf_sel_clip = sel_ci;
        state.kf_sel_prop  = prop;
        state.kf_sel_idx   = clip.ktracks[prop].find_nearest(t_local, kf_tol);
        state.kf_sel_source = -1;
        history_push(state, std::string("Add keyframe: ") + label);
        // A key on an effect inside a chain opens that effect's rows in the
        // timeline, so the new diamond is visible.
        if (sel_ti >= 0 && sel_ti < (int)state.tracks.size() &&
            sel_ci >= 0 && sel_ci < (int)state.tracks[(size_t)sel_ti].clips.size()) {
            Clip& owner = state.tracks[(size_t)sel_ti].clips[(size_t)sel_ci];
            if (&clip != &owner) {
                for (int i = 0; i < (int)owner.fx_chain.size(); ++i)
                    if (&owner.fx_chain[(size_t)i] == &clip) { state.kf_sel_source = i; break; }
                clip.params_expanded = true;
                int host = fx_coupled_host(state, sel_ti, owner);
                if (host >= 0) state.tracks[(size_t)sel_ti].clips[(size_t)host].fx_expanded = true;
                else owner.fx_expanded = true;
            }
        }
    }
    // Clicking a key in the timeline brings its row into view and marks it.
    if (state.focus_prop == prop) {
        float el = (float)(ImGui::GetTime() - state.focus_prop_t);
        if (el < 0.15f) ImGui::SetScrollHereY(0.5f);
        if (el < 0.6f)
            ImGui::GetWindowDrawList()->AddRect({row0.x - 4.f, row0.y}, {row0.x + row_w, row0.y + kit::metric::row},
                                                kit::fade(kit::color::key, 1.f - el / 0.6f), kit::radius::m, 0, 1.5f);
        else { state.focus_prop.clear(); state.focus_prop_t = 0.0; }
    }
    return ev.changed;
}

void kf_color_diamond(AppState& state, Clip& clip, int sel_ti, int sel_ci, const char* prefix) {
    char pr[64], pg[64], pb[64];
    snprintf(pr, sizeof(pr), "%s_r", prefix);
    snprintf(pg, sizeof(pg), "%s_g", prefix);
    snprintf(pb, sizeof(pb), "%s_b", prefix);
    float t_local = snap_to_frame(state.playhead, (int)tl_fps(state)) - clip.start;
    float kf_tol  = 0.5f / fmaxf(1.f, tl_fps(state));
    auto it_r = clip.ktracks.find(pr);
    PropTrack* pt = (it_r != clip.ktracks.end()) ? &it_r->second : nullptr;
    bool has_keys = pt && !pt->empty();
    bool has_kf   = pt && pt->find_nearest(t_local, kf_tol) >= 0;

    ImGui::InvisibleButton((std::string("##kfcol_") + prefix).c_str(), {18.f, kit::metric::row_small});
    const bool hv = ImGui::IsItemHovered();
    ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
    kit::draw_icon(ImGui::GetWindowDrawList(), ico::diamond, {(a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f}, 13.f,
                   hv || has_keys ? kit::color::key : kit::color::text_off, has_kf);
    kit::tip(has_kf ? "Remove keyframe" : has_keys ? "Add keyframe" : "Animate");
    if (ImGui::IsItemClicked()) {
        const char* props[3] = {pr, pg, pb};
        if (has_kf) {
            for (const char* p : props) {
                auto it = clip.ktracks.find(p);
                if (it != clip.ktracks.end()) {
                    it->second.remove_at(t_local, kf_tol);
                    if (it->second.empty()) clip.ktracks.erase(it);
                }
            }
            history_push(state, std::string("Remove keyframe: ") + prefix + " color");
        } else {
            for (const char* p : props)
                clip.ktracks[p].set(t_local, clip.eval_prop(p, state.playhead));
            state.kf_sel_track = sel_ti; state.kf_sel_clip = sel_ci;
            state.kf_sel_prop  = pr;
            state.kf_sel_idx   = clip.ktracks[pr].find_nearest(t_local, kf_tol);
            state.kf_sel_source = -1;
            // Auto-expose if `clip` is a MultiFX sub-effect (mirror kf_slider).
            if (sel_ti >= 0 && sel_ti < (int)state.tracks.size() &&
                sel_ci >= 0 && sel_ci < (int)state.tracks[(size_t)sel_ti].clips.size()) {
                Clip& owner = state.tracks[(size_t)sel_ti].clips[(size_t)sel_ci];
                if (&clip != &owner) {
                    for (int i = 0; i < (int)owner.fx_chain.size(); ++i)
                        if (&owner.fx_chain[(size_t)i] == &clip) { state.kf_sel_source = i; break; }
                    clip.params_expanded = true;
                    int host = fx_coupled_host(state, sel_ti, owner);
                    if (host >= 0) state.tracks[(size_t)sel_ti].clips[(size_t)host].fx_expanded = true;
                    else owner.fx_expanded = true;
                }
            }
            history_push(state, std::string("Add keyframe: ") + prefix + " color");
        }
    }
}

void kf_color_edit(AppState& state, Clip& clip, const char* prefix, float r, float g, float b) {
    float t_local = snap_to_frame(state.playhead, (int)tl_fps(state)) - clip.start;
    float kf_tol  = 0.5f / fmaxf(1.f, tl_fps(state));
    const char* sfx[3] = {"_r", "_g", "_b"};
    float vals[3] = {r, g, b};
    char nm[64];
    for (int i = 0; i < 3; ++i) {
        snprintf(nm, sizeof(nm), "%s%s", prefix, sfx[i]);
        auto it = clip.ktracks.find(nm);
        if (it == clip.ktracks.end() || it->second.empty()) continue;
        int ki = it->second.find_nearest(t_local, kf_tol);
        if (ki >= 0) it->second.keys[(size_t)ki].value = vals[i];
    }
}

bool lib_search_match(const std::string& query, const char* hay1, const char* hay2) {
    if (query.empty()) return true;
    auto contains = [](const char* hay, const std::string& needle) {
        if (!hay) return false;
        std::string h(hay);
        for (auto& c : h) c = (char)std::tolower((unsigned char)c);
        return h.find(needle) != std::string::npos;
    };
    std::string q(query);
    for (auto& c : q) c = (char)std::tolower((unsigned char)c);
    return contains(hay1, q) || contains(hay2, q);
}

bool category_pills(const char* id, const std::vector<const char*>& cats, std::string& sel, std::string& query) {
    ImGui::PushID(id);
    kit::search("search", &query, "Search");
    ImGui::PopID();
    return category_pills(id, cats, sel);
}

bool category_pills(const char* id, const std::vector<const char*>& cats, std::string& sel) {
    if (cats.size() < 2) return false;
    ImGui::PushID(id);
    const std::string before = sel;
    const float x0 = ImGui::GetCursorPosX(), avail = ImGui::GetContentRegionAvail().x;
    float x = 0.f;
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(4.f, 4.f));
    for (int i = -1; i < (int)cats.size(); ++i) {
        const char* label = i < 0 ? "All" : cats[(size_t)i];
        const float w = std::ceil(kit::text_width(kit::Text::Label, label) + 20.f);
        if (x > 0.f && x + w <= avail) ImGui::SameLine(0.f, 4.f);
        else { x = 0.f; ImGui::SetCursorPosX(x0); }
        if (kit::chip(label, i < 0 ? sel.empty() : sel == label)) sel = i < 0 ? "" : label;
        x += w + 4.f;
    }
    ImGui::PopStyleVar();
    ImGui::PopID();
    kit::gap(kit::space::xs);
    return sel != before;
}

void marker_jump(AppState& state, int dir) {
    if (state.markers.empty()) return;
    const float eps = 1e-3f;
    float here = state.playhead;
    float best = -1.f;
    if (dir < 0) {
        for (auto& m : state.markers) if (m.time < here - eps) best = m.time;  // sorted → last match
    } else {
        for (auto& m : state.markers) if (m.time > here + eps) { best = m.time; break; }
    }
    if (best >= 0.f) seek_to(state, best);
}

void normalize_track_groups(AppState& state) {
    int nt = (int)state.tracks.size();
    for (int h = 0; h < nt; ++h) {
        Track& t = state.tracks[(size_t)h];
        if (!is_group_head(t)) continue;
        // A head must never hold clips (it's a folder row, not a lane).
        if (!t.clips.empty()) t.clips.clear();
        int max_run = nt - 1 - h;
        if (t.group_children > max_run) t.group_children = max_run;
        // No nesting: the run stops before the next head.
        for (int j = h + 1; j <= h + t.group_children; ++j)
            if (is_group_head(state.tracks[(size_t)j])) {
                t.group_children = j - h - 1;
                break;
            }
        // Empty folder dissolves back into a plain (invisible-value) track —
        // delete it outright so it doesn't linger as a dead row.
        if (t.group_children <= 0) {
            if (state.selected_track == h) { state.selected_track = -1; state.selected_clip = -1; }
            state.tracks.erase(state.tracks.begin() + h);
            nt = (int)state.tracks.size();
            --h;
        }
    }
}

bool project_dirty(const AppState& state) {
    return history_pos() != state.saved_history_pos;
}

float output_px_height(const AppState& state) {
    switch (state.format) {
        case OutputFormat::Horizontal: return 1080.f;
        case OutputFormat::Square:     return 1080.f;
        default:                       return 1920.f;   // Vertical
    }
}

// ── Slider homebase (double-click reset) ──────────────────────────────────────
bool ui_slider_home(AppState& state, float* v, float defv, const char* hist_label) {
    if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(0)) {
        *v = defv;
        // The first click of the double-click grabbed the slider and jumped the
        // value — release it so the reset sticks instead of resuming the drag.
        ImGui::ClearActiveID();
        history_push(state, std::string("Reset ") + hist_label);
        return true;
    }
    return false;
}

// Default ("homebase") value for a keyframable clip prop: what a freshly
// constructed Clip carries in that field. Falls back to cur when the prop
// isn't in the registry (then a reset is a no-op rather than a surprise).
float clip_prop_default(const char* prop, float cur) {
    static const Clip s_def{};
    for (int i = 0; i < kClipKfFieldCount; ++i)
        if (!strcmp(prop, kClipKfFields[i].name)) return s_def.*(kClipKfFields[i].f);
    return cur;
}

std::string source_from_key(const std::string& key) {
    auto pos = key.find('\x01');
    return pos == std::string::npos ? key : key.substr(0, pos);
}

float project_end(const AppState& state) {
    float end = 0.f;
    for (auto& tr : state.tracks)
        for (auto& cl : tr.clips)
            if (cl.end > end) end = cl.end;
    return fmaxf(end, 0.01f);
}

bool is_audio_file(const std::string& path) {
    std::string ext = fs::path(path).extension().string();
    for (auto& c : ext) c = (char)tolower((unsigned char)c);
    return ext==".wav"||ext==".mp3"||ext==".m4a"||
           ext==".flac"||ext==".mp4"||ext==".mov"||ext==".aac"||
           ext==".mkv"||ext==".webm";
}

void add_clip_to_track(AppState& state, int ti, const std::string& path, ClipType ct, bool reveal) {
    if (ti < 0 || ti >= (int)state.tracks.size()) return;
    Track& tr = state.tracks[ti];

    // Every video/audio that lands on the timeline is also in the project, so
    // mirror it into the bin. No-op for duplicates, so Browse-then-drag flows
    // don't double-list.
    if ((ct == ClipType::Video || ct == ClipType::Audio) && !path.empty())
        bin_add(state, path);

    Clip cl;
    cl.clip_type = ct;
    cl.start     = state.playhead;
    cl.text      = path;
    cl.source_id = path;

    if (ct == ClipType::Video) {
        float dur = video_probe_duration(path);
        if (dur <= 0.f) dur = 4.f;
        cl.end = cl.start + dur;
        s_source_durations[path] = dur;
        int slot = slot_for_video(state, clip_slot_key(path, cl.start), path);
        proxy_start(path);
        if (slot >= 0) {
            if (proxy_is_ready(path)) {
                ProxyInfo pi;
                if (proxy_load(path, pi)) video_open_intermediate(slot, pi);
            } else if (!video_open_native(slot, path)) {
                video_open_still(slot, proxy_still_path(path));
            }
        }
        state.video_loaded = true;
    } else if (ct == ClipType::Audio) {
        AudioMeta meta;
        float dur = audio_probe(path, meta) ? meta.duration_secs : 0.f;
        if (dur <= 0.f) dur = 4.f;
        cl.end = cl.start + dur;
        s_source_durations[path] = dur;
        audio_source_ensure(path);
    } else {
        cl.end = cl.start + 2.f;
    }

    tr.clips.push_back(cl);
    std::sort(tr.clips.begin(), tr.clips.end(),
              [](const Clip& a, const Clip& b){ return a.start < b.start; });
    // Glow the just-placed clip (the sort shifted its index). reveal=false for
    // drops — the user dropped it where they're already looking.
    for (int i = 0; i < (int)tr.clips.size(); ++i)
        if (tr.clips[i].start == cl.start && tr.clips[i].text == cl.text) {
            clip_flash(state, ti, i, reveal); break;
        }

    // Ask draw_timeline to zoom out if the clip extends past the visible right edge.
    // Deferred so it always runs with a valid clip_area_w even on the very first frame.
    state.tl_zoom_to_fit_end = cl.end;

    state.selected_track = ti;
    for (int ci = 0; ci < (int)tr.clips.size(); ++ci)
        if (&tr.clips[ci] == &tr.clips.back() ||
            (fabsf(tr.clips[ci].start - cl.start) < 0.01f &&
             tr.clips[ci].clip_type == ct))
            { state.selected_clip = ci; break; }
    s_panel_view = PanelView::Clip;
    history_push(state, std::string("Add ") +
                        (ct==ClipType::Video ? "video" :
                         ct==ClipType::Audio ? "audio" : "text") + " clip");
}

// ── Panel-view helpers ────────────────────────────────────────────────────────
bool pv_is_lib(PanelView v) {
    return v == PanelView::LibBG    || v == PanelView::LibFX  || v == PanelView::LibAdj ||
           v == PanelView::LibBFX   || v == PanelView::LibAFX || v == PanelView::LibVID ||
           v == PanelView::LibIMG   || v == PanelView::LibAUD || v == PanelView::LibBin ||
           v == PanelView::LibText  || v == PanelView::LibLyric;
}

bool pv_is_override(PanelView v) {
    return v == PanelView::OverrideFX    || v == PanelView::OverrideAdj ||
           v == PanelView::OverrideBG    || v == PanelView::OverrideAudioFX ||
           v == PanelView::OverrideMultiFX ||
           v == PanelView::OverrideAudioMultiFX;
}

PanelView pv_derive(const AppState& state) {
    bool hs = state.selected_track >= 0 &&
              state.selected_track < (int)state.tracks.size() &&
              state.selected_clip  >= 0 &&
              state.selected_clip  < (int)state.tracks[state.selected_track].clips.size();
    if (!hs) return PanelView::Project;
    const Clip& cl = state.tracks[state.selected_track].clips[state.selected_clip];
    if (cl.clip_type == ClipType::Background) return PanelView::OverrideBG;
    // Coupled bricks have no standalone panel — their chain lives in the
    // host content's FX tab (left-click can't even select them anymore;
    // this guard covers stale selections).
    if (cl.clip_type == ClipType::MultiFX && !cl.fx_coupled)
        return PanelView::OverrideMultiFX;
    if (cl.clip_type == ClipType::MultiFX) return PanelView::Clip;
    if (cl.clip_type == ClipType::AudioMultiFX && !cl.fx_coupled)
        return PanelView::OverrideAudioMultiFX;
    if (cl.clip_type == ClipType::AudioMultiFX) return PanelView::Clip;
    if (cl.clip_type == ClipType::Effect) {
        if (cl.fx_type == FXType::Grade    ||
            cl.fx_type == FXType::Blur     ||
            cl.fx_type == FXType::Vignette)
            return PanelView::OverrideAdj;
        if (fx_type_is_audio_fx(cl.fx_type))
            return PanelView::OverrideAudioFX;
        return PanelView::OverrideFX;
    }
    // Styles act on the transcript; without one, or for a title, open the text.
    if ((cl.clip_type == ClipType::Lyrics || cl.clip_type == ClipType::Subtitle) && !state.words_cache.empty())
        return PanelView::Typography;
    return PanelView::Clip;
}

// ── FX / clip display helpers ─────────────────────────────────────────────────
ImU32 clip_type_color(ClipType ct) {
    switch (ct) {
        case ClipType::Text:        return kit::color::clip_text;
        case ClipType::Lyrics:
        case ClipType::Subtitle:    return kit::color::clip_lyrics;
        case ClipType::Video:       return kit::color::clip_video;
        case ClipType::Audio:       return kit::color::clip_audio;
        case ClipType::Shape:       return kit::color::clip_shape;
        case ClipType::Background:  return kit::color::clip_background;
        case ClipType::Record:
        case ClipType::VideoRecord: return kit::color::clip_record;
        default:                    return kit::color::clip_effect;
    }
}

const char* clip_type_name(ClipType ct) {
    switch (ct) {
        case ClipType::Text:        return "Text";
        case ClipType::Lyrics:      return "Lyrics";
        case ClipType::Subtitle:    return "Subtitle";
        case ClipType::Video:       return "Video";
        case ClipType::Audio:       return "Audio";
        case ClipType::Shape:       return "Shape";
        case ClipType::Background:  return "Backdrop";
        case ClipType::BodyFX:      return "Body effect";
        case ClipType::Record:      return "Voice";
        case ClipType::VideoRecord: return "Camera";
        case ClipType::Script:      return "Script";
        case ClipType::Bus:         return "Audio bus";
        default:                    return "Effect";
    }
}

ImU32 fx_type_accent(FXType ft) {
    switch (ft) {
        case FXType::Glitch:     return kit::color::accent;
        case FXType::ZoomPunch:  return kit::color::warn;
        case FXType::LUT:        return kit::color::warn;
        case FXType::LightLeak:  return kit::color::danger;
        case FXType::VHS:        return kit::color::ok;
        case FXType::Datamosh:   return kit::color::danger;
        case FXType::ChromaKey:  return kit::color::ok;   // the clean keyer
        case FXType::ChromaMelt: return kit::color::accent;   // trippy melt — keyed feedback smear
        case FXType::ChromaEcho: return kit::color::danger;   // keyed feedback echo — stacked frames
        case FXType::ChromaFrame: return kit::color::warn;  // keyed multi-tap frame echoes
#include "generated/fx_ui_color.h"
        default:                return kit::color::accent;
    }
}

const char* fx_type_name(FXType ft) {
    switch (ft) {
        case FXType::Glitch:    return "GLITCH";
        case FXType::ZoomPunch: return "ZOOM";
        case FXType::LUT:       return "LUT";
        case FXType::LightLeak: return "LEAK";
        case FXType::VHS:       return "VHS";
        case FXType::Datamosh:  return "MOSH";
        case FXType::ChromaKey: return "KEY";
        case FXType::ChromaMelt: return "MELT";
        case FXType::ChromaEcho: return "ECHO";
        case FXType::ChromaFrame: return "FRAME";
        case FXType::Grade:              return "Grade";
        case FXType::Blur:               return "Blur";
        case FXType::Vignette:           return "Vignette";
        case FXType::AudioAutotune:      return "TUNE";
        case FXType::AudioPitch:         return "PITCH";
        case FXType::AudioFormant:       return "FORM";
        case FXType::AudioDelay:         return "DELAY";
        case FXType::AudioReverb:        return "VERB";
        case FXType::AudioVoiceConvert:  return "VOICE";
#include "generated/fx_ui_abbrev.h"
        default:                         return "FX";
    }
}

const char* fx_type_display(FXType ft) {
    switch (ft) {
        case FXType::Glitch:    return "Glitch";
        case FXType::ZoomPunch: return "Zoom Punch";
        case FXType::LUT:       return "LUT Grade";
        case FXType::LightLeak: return "Light Leak";
        case FXType::VHS:       return "VHS";
        case FXType::Datamosh:  return "Datamosh";
        case FXType::ChromaKey:  return "Chroma Key";
        case FXType::ChromaMelt: return "Chroma Melt";
        case FXType::ChromaEcho: return "Chroma Echo";
        case FXType::ChromaFrame: return "Chroma Frame";
        case FXType::Grade:     return "Grade";
        case FXType::Blur:      return "Blur";
        case FXType::Vignette:  return "Vignette";
        case FXType::AudioAutotune:     return "Autotune";
        case FXType::AudioPitch:        return "Pitch shift";
        case FXType::AudioFormant:      return "Formant";
        case FXType::AudioDelay:        return "Delay";
        case FXType::AudioReverb:       return "Reverb";
        case FXType::AudioVoiceConvert: return "Voice convert";
#include "generated/fx_ui_label.h"
        default:                return "FX";
    }
}

const char* clip_display_name(const Clip& c) {
    if (c.clip_type == ClipType::Effect)  return fx_type_display(c.fx_type);
    if (c.clip_type == ClipType::MultiFX || c.clip_type == ClipType::AudioMultiFX) return "Effect chain";
    if (c.clip_type == ClipType::VideoRecord && c.rec_photo) return "Photo";
    return clip_type_name(c.clip_type);
}

bool fx_type_is_adjustment_style(FXType ft) {
    switch (ft) {
        case FXType::Duotone:          case FXType::Posterize:      case FXType::BleachBypass:
        case FXType::ColorBurn:        case FXType::Solarize:       case FXType::Daguerreotype:
        case FXType::XRay:             case FXType::MiamiVice:      case FXType::HorrorGrade:
        case FXType::SplitToning:      case FXType::DesertGold:     case FXType::GradientMap:
        case FXType::CrossProcess:     case FXType::Technicolor:    case FXType::Kodachrome:
        case FXType::SepiaRich:        case FXType::ColorDodge:     case FXType::InfraredFilm:
        case FXType::Thermal:          case FXType::ThermalMap:     case FXType::VintageNegative:
        case FXType::GoldenHour:       case FXType::CyberpunkGrade: case FXType::ZoneSystemBw:
        case FXType::WarholPop:        case FXType::DitherBayer:    case FXType::BitCrush:
            return true;
        default: return false;
    }
}

void add_record_brick(AppState& state) {
    float qfps = tl_fps(state);
    if (!(qfps > 0.f)) qfps = 30.f;
    Clip cl;
    cl.clip_type = ClipType::Record;
    cl.start     = snap_to_frame(state.playhead, (int)qfps);
    cl.end       = snap_end_to_frame(cl.start + 8.f, (int)qfps);
    Track t;
    char n[32];
    snprintf(n, sizeof(n), "Record %d", (int)state.tracks.size() + 1);
    t.name = n;
    float clip_end = cl.end;
    t.clips.push_back(std::move(cl));
    state.tracks.insert(state.tracks.begin(), std::move(t));
    state.selected_track = 0;
    state.selected_clip  = 0;
    clip_flash(state, 0, 0, /*reveal=*/true);
    // If the brick lands past the current view, zoom out to fit it.
    state.tl_zoom_to_fit_end = fmaxf(state.tl_zoom_to_fit_end, clip_end);
    history_push(state, "Add Record Brick");
}

void add_video_record_brick(AppState& state) {
    float qfps = tl_fps(state);
    if (!(qfps > 0.f)) qfps = 30.f;

    // Record A/V pair: the camera brick arrives WITH a mic twin on the track
    // below, both stamped with a fresh pair id. Recording the camera runs both
    // recorders on the shared loop clock — cycle N of one is cycle N of the
    // other, so their take trays pair by index (and the best video take can
    // ship with the best audio take). Don't want sound? Delete the MIC brick.
    int pair_id = 0;
    for (auto& tr : state.tracks)
        for (auto& c : tr.clips)
            if (c.rec_pair_id > pair_id) pair_id = c.rec_pair_id;
    ++pair_id;
    // The pair is also a selection GROUP: clicking either brick selects both,
    // and dragging moves them together — they record in lockstep, so they
    // should stay aligned on the timeline too.
    int gid = 0;
    for (auto& tr : state.tracks)
        for (auto& c : tr.clips)
            if (c.group_id > gid) gid = c.group_id;
    ++gid;

    Clip cl;
    cl.clip_type   = ClipType::VideoRecord;
    cl.rec_pair_id = pair_id;
    cl.group_id    = gid;
    cl.start       = snap_to_frame(state.playhead, (int)qfps);
    cl.end         = snap_end_to_frame(cl.start + 8.f, (int)qfps);
    Clip mic;
    mic.clip_type   = ClipType::Record;
    mic.rec_pair_id = pair_id;
    mic.group_id    = gid;
    mic.start       = cl.start;
    mic.end         = cl.end;

    int idx = (int)state.tracks.size() + 1;
    Track t;
    char n[32];
    snprintf(n, sizeof(n), "Camera %d", idx);
    t.name = n;
    float clip_end = cl.end;
    t.clips.push_back(std::move(cl));
    Track tm;
    snprintf(n, sizeof(n), "Cam Mic %d", idx);
    tm.name = n;
    tm.clips.push_back(std::move(mic));
    // The pair lives in a folder row (track group) named after the camera —
    // collapse it to one line, mute/lock both from the header, drag as one.
    Track head;
    snprintf(n, sizeof(n), "Camera %d (A/V)", idx);
    head.name           = n;
    head.kind           = TrackKind::GroupHead;
    head.group_children = 2;
    state.tracks.insert(state.tracks.begin(), std::move(tm));
    state.tracks.insert(state.tracks.begin(), std::move(t));
    state.tracks.insert(state.tracks.begin(), std::move(head));
    state.selected_track = 1;
    state.selected_clip  = 0;
    clip_flash(state, 1, 0, /*reveal=*/true);
    // If the brick lands past the current view, zoom out to fit it.
    state.tl_zoom_to_fit_end = fmaxf(state.tl_zoom_to_fit_end, clip_end);
    history_push(state, "Add Record A/V Bricks");
}

void add_photo_capture_brick(AppState& state) {
    float qfps = tl_fps(state);
    if (!(qfps > 0.f)) qfps = 30.f;
    Clip cl;
    cl.clip_type = ClipType::VideoRecord;   // camera brick, in photo mode
    cl.rec_photo = true;
    cl.start     = snap_to_frame(state.playhead, (int)qfps);
    cl.end       = snap_end_to_frame(cl.start + 4.f, (int)qfps);
    Track t;
    char n[32];
    snprintf(n, sizeof(n), "Photo %d", (int)state.tracks.size() + 1);
    t.name = n;
    float clip_end = cl.end;
    t.clips.push_back(std::move(cl));
    state.tracks.insert(state.tracks.begin(), std::move(t));
    state.selected_track = 0;
    state.selected_clip  = 0;
    clip_flash(state, 0, 0, /*reveal=*/true);
    state.tl_zoom_to_fit_end = fmaxf(state.tl_zoom_to_fit_end, clip_end);
    history_push(state, "Add Capture IMG Brick");
}

void add_bus_brick(AppState& state) {
    float qfps = tl_fps(state);
    if (!(qfps > 0.f)) qfps = 30.f;
    Clip cl;
    cl.clip_type = ClipType::Bus;
    cl.start     = 0.f;
    cl.end       = snap_end_to_frame(fmaxf(8.f, state.duration), (int)qfps);
    cl.volume    = 1.f;                       // gain (1.0 = unity)
    Track t;
    char n[32];
    snprintf(n, sizeof(n), "Bus %d", (int)state.tracks.size() + 1);
    t.name = n;
    float clip_end = cl.end;
    t.clips.push_back(std::move(cl));
    state.tracks.insert(state.tracks.begin(), std::move(t));  // top → groups every track below
    state.selected_track = 0;
    state.selected_clip  = 0;
    clip_flash(state, 0, 0, /*reveal=*/true);
    state.tl_zoom_to_fit_end = fmaxf(state.tl_zoom_to_fit_end, clip_end);
    history_push(state, "Add Bus Brick");
}

ImU32 fx_kind_color(FXType ft) {
    return fx_type_is_audio_fx(ft) ? kit::color::clip_audio : kit::color::clip_effect;
}

// Engine hook (engine_seams.h): lay_typography_script asks the app to surface
// the Typography tab after a rebuild. Registered from app_init.
void app_register_engine_hooks() {
    set_focus_typography_hook([] { s_panel_view = PanelView::Typography; });
}

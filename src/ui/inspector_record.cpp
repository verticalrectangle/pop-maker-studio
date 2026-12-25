// Microphone, camera and photo clips: recording, takes, devices, face filters.
#include "inspector.h"
#include "../audio.h"
#include "../face_cache.h"
#include "../face_filters.h"
#include "../face_track.h"
#include "../history.h"
#include "../recorder.h"
#include "../video.h"
#include "../video_recorder.h"
#include "generated/fx_clip_set_dispatch.h"
#include <algorithm>
#include <cmath>
#include <unordered_map>

using namespace kit;

// Partner of a camera or microphone clip that records together with `c`.
static std::pair<int, int> partner(const AppState& s, const Clip& c, ClipType kind) {
    if (c.rec_pair_id != 0)
        for (int t = 0; t < (int)s.tracks.size(); ++t)
            for (int k = 0; k < (int)s.tracks[(size_t)t].clips.size(); ++k) {
                const Clip& o = s.tracks[(size_t)t].clips[(size_t)k];
                if (&o != &c && o.clip_type == kind && !o.rec_photo && o.rec_pair_id == c.rec_pair_id) return {t, k};
            }
    return {-1, -1};
}

// ── Takes ────────────────────────────────────────────────────────────────────

static float take_length(const std::string& path, bool video) {
    static std::unordered_map<std::string, float> s_known;
    auto [it, fresh] = s_known.try_emplace(path, 0.f);
    if (fresh) it->second = video ? video_probe_duration(path) : recorder_wav_duration(path);
    return it->second;
}

static void use_take(Clip& c, int i, AppState& s) {
    c.rec_take_sel = i;
    if (c.clip_type != ClipType::VideoRecord) return;
    c.text = i >= 0 ? c.rec_takes[(size_t)i] : "";      // the camera clip plays its take like a video
    s.proxy_scan_needed = true;
}

// Returns false when the clip list changed and the inspector must stop.
static bool takes(Rows& r) {
    Clip& c = r.c;
    AppState& s = r.s;
    const bool camera = c.clip_type == ClipType::VideoRecord, photo = c.rec_photo;
    char title[32] = "Takes###takes";
    if (!c.rec_takes.empty()) snprintf(title, sizeof title, "Takes (%d)###takes", (int)c.rec_takes.size());
    if (!section(title)) return true;
    if (c.rec_takes.empty()) {
        text_wrapped(Text::Caption, photo ? "Photos you take are kept here, so you can pick the best one."
                                          : "Every pass is kept here, so you can pick the best one.", color::text_3);
        return true;
    }
    int place = -1, drop = -1;
    ImGui::PushStyleVarY(ImGuiStyleVar_ItemSpacing, 2.f);
    for (int i = 0; i < (int)c.rec_takes.size(); ++i) {
        ImGui::PushID(i);
        const bool on = c.rec_take_sel == i;
        const float w = ImGui::GetContentRegionAvail().x;
        ImGui::SetNextItemAllowOverlap();
        if (ImGui::InvisibleButton("##take", {w, 32.f}) && !on) { use_take(c, i, s); history_push(s, "Choose take"); }
        const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        if (on || ImGui::IsItemHovered()) dl->AddRectFilled(a, b, on ? color::accent_soft : color::hover, radius::m);
        tip(on ? "In use" : "Use this take");
        draw_icon(dl, on ? ico::check_circle : photo ? ico::image : camera ? ico::film_strip : ico::waveform, {a.x + 18.f, (a.y + b.y) * 0.5f}, 16.f,
                  on ? color::accent : color::text_3, on);
        char name[32], len[24] = "";
        snprintf(name, sizeof name, "%s %d", photo ? "Photo" : "Take", i + 1);
        if (!photo) snprintf(len, sizeof len, "%.1f s", take_length(c.rec_takes[(size_t)i], camera));
        draw_text(dl, Text::Label, {a.x + 36.f, a.y}, {b.x - 116.f, b.y}, color::text, name);
        draw_text(dl, Text::NumSmall, {b.x - 114.f, a.y}, {b.x - 60.f, b.y}, color::text_3, len, Align::Right);
        ImGui::SetCursorScreenPos({b.x - 54.f, a.y + 4.f});
        if (icon_button("##place", ico::plus, "Put on its own track", {.size = 24.f, .icon_size = 15.f})) place = i;
        ImGui::SameLine(0.f, 2.f);
        if (icon_button("##drop", ico::x, "Remove from this list", {.size = 24.f, .icon_size = 15.f})) drop = i;
        ImGui::PopID();
    }
    ImGui::PopStyleVar();

    if (drop >= 0) {
        // The file stays: a copy of it may be on the timeline.
        c.rec_takes.erase(c.rec_takes.begin() + drop);
        int sel = c.rec_take_sel == drop ? -1 : c.rec_take_sel > drop ? c.rec_take_sel - 1 : c.rec_take_sel;
        if (sel < 0) sel = (int)c.rec_takes.size() - 1;
        use_take(c, sel, s);
        history_push(s, "Remove take");
    }
    if (place < 0) return true;
    const std::string path = c.rec_takes[(size_t)place];
    float len = photo ? c.end - c.start : take_length(path, camera);
    if (len <= 0.f) len = c.end - c.start;
    Clip n;
    n.clip_type = camera ? ClipType::Video : ClipType::Audio;
    n.text = n.source_id = path;
    n.start = c.start;
    n.end = snap_end_to_frame(n.start + len, (int)tl_fps(s));
    Track t;
    t.name = (photo ? "Photo " : "Take ") + std::to_string(place + 1);
    t.clips.push_back(std::move(n));
    s.tracks.insert(s.tracks.begin(), std::move(t));    // r.c is gone
    s.selected_track += 1;
    history_push(s, "Put take on its own track");
    return false;
}

// ── Microphone ───────────────────────────────────────────────────────────────

static bool record_button(const char* label, bool disabled) {
    return button(label, {.kind = Kind::Danger, .icon = ico::record, .width = -1.f, .height = metric::row_large, .disabled = disabled});
}
static bool stop_button(int takes_done) {
    char l[48];
    snprintf(l, sizeof l, takes_done == 1 ? "Stop (1 take)###stop" : "Stop (%d takes)###stop", takes_done);
    return button(l, {.kind = Kind::Danger, .icon = ico::stop, .width = -1.f, .height = metric::row_large});
}

static void microphone_input(Rows& r) {
    if (!section("Microphone")) return;
    static std::vector<std::string> s_devices = audio_capture_devices();
    const int sel = audio_capture_selected();
    prop_label("Device");
    ImGui::BeginDisabled(recorder_active());        // in use
    if (begin_select("##mic", sel >= 0 && sel < (int)s_devices.size() ? s_devices[(size_t)sel].c_str() : "System default")) {
        if (ImGui::IsWindowAppearing()) s_devices = audio_capture_devices();
        if (option("System default", sel < 0)) audio_capture_select(-1);
        for (int i = 0; i < (int)s_devices.size(); ++i) {
            ImGui::PushID(i);
            if (option(s_devices[(size_t)i].c_str(), sel == i)) audio_capture_select(i);
            ImGui::PopID();
        }
        end_select();
    }
    ImGui::EndDisabled();

    bool hear = audio_monitor_get();
    if (toggle("Hear yourself", &hear, "Plays the microphone in your headphones while you record")) {
        if (hear) { if (audio_capture_start()) audio_monitor_set(true); }
        else {
            audio_monitor_set(false);
            if (!recorder_active()) audio_capture_stop();
        }
    }
    const bool has_fx = !collect_audio_fx_segments(r.s, r.ti, r.c).empty();
    bool fx = audio_monitor_fx_get();
    ImGui::BeginDisabled(!has_fx);
    if (toggle("Hear effects", &fx, has_fx ? "What you hear includes this clip's effects. The recording stays clean and the effects are added on playback."
                                           : "Drop an audio effect on this clip first"))
        audio_monitor_fx_set(fx);
    ImGui::EndDisabled();
    bool gate = audio_gate_get();
    if (toggle("Quiet between phrases", &gate, "Mutes the microphone while you are not singing or speaking")) audio_gate_set(gate);
    if (gate) {
        bool bake = audio_gate_bake_get();
        if (toggle("Also in the recording", &bake, "Off: only what you hear is cleaned. On: the recording is cleaned too, for good.")) audio_gate_bake_set(bake);
    }
    bool shared = audio_vmic_get();
    if (toggle("Use in other apps", &shared, "Offers this voice with its effects as a microphone called Pop Maker Studio Mic, for calls and streams")) {
        audio_vmic_set(shared);
        if (shared && !audio_vmic_get()) toast(Note::Error, "This computer's sound system does not support a shared microphone");
    }
    if (audio_perf_mode()) {
        const uint32_t drops = audio_perf_xruns();
        char m[64];
        const float ms = (audio_latency() + audio_capture_latency()) * 1000.f;
        if (drops) snprintf(m, sizeof m, "Delay %.0f ms, %u gaps in the sound", ms, drops);
        else       snprintf(m, sizeof m, "Delay %.0f ms", ms);
        text(Text::Caption, m, drops ? color::warn : color::text_3);
    }
}

void inspect_microphone(Rows& r) {
    Clip& c = r.c;
    AppState& s = r.s;
    static std::string s_failed;
    if (recorder_is_target(r.ti, r.ci)) {
        if (stop_button(recorder_take_count())) recorder_stop(s);
        const float level = std::min(1.f, recorder_input_level());
        progress(ImGui::GetWindowDrawList(), ImGui::GetCursorScreenPos(), ImGui::GetContentRegionAvail().x, level,
                 level > 0.9f ? color::danger : level > 0.7f ? color::warn : color::ok, 6.f);
        gap(space::m);
    } else if (record_button("Record", recorder_active())) {
        s_failed.clear();
        // With a camera the camera leads: it warms up first and then starts
        // both, so take N of one belongs to take N of the other.
        auto [ct, ck] = partner(s, c, ClipType::VideoRecord);
        if (ct >= 0 && !vrecorder_active()) { if (!vrecorder_start(s, ct, ck)) s_failed = "The camera that records with this microphone did not start."; }
        else if (!recorder_start(s, r.ti, r.ci)) s_failed = "The microphone could not be opened. Check that it is plugged in and allowed.";
    }
    if (!s_failed.empty()) notice(Note::Error, s_failed.c_str());
    text_wrapped(Text::Caption, "Plays in a loop while recording. Every pass is a new take and the newest one is used.", color::text_3);
    r.key_pct("volume", "Volume", &c.volume, 0.f, 200.f);
    r.key("pan", "Pan", &c.pan, -100.f, 100.f, "%.0f", 100.f);
    gap(space::xs);
    if (!takes(r)) return;
    microphone_input(r);
    if (section("Lyrics and subtitles", false)) {
        const bool have = c.rec_take_sel >= 0 && c.rec_take_sel < (int)c.rec_takes.size();
        if (!have) text_wrapped(Text::Caption, "Record a take first.", color::text_3);
        speech_tools(s, have ? c.rec_takes[(size_t)c.rec_take_sel] : std::string(), true);
    }
    section_fade(r);
}

// ── Camera ───────────────────────────────────────────────────────────────────

// Adds a microphone clip that records together with the camera clip.
static void add_microphone(Rows& r) {
    AppState& s = r.s;
    int pair = r.c.rec_pair_id, group = 0;
    for (auto& t : s.tracks) for (auto& c : t.clips) {
        if (r.c.rec_pair_id == 0) pair = std::max(pair, c.rec_pair_id);
        group = std::max(group, c.group_id);
    }
    if (r.c.rec_pair_id == 0) r.c.rec_pair_id = ++pair;
    if (r.c.group_id == 0) r.c.group_id = group + 1;
    Clip mic;
    mic.clip_type = ClipType::Record;
    mic.rec_pair_id = r.c.rec_pair_id;
    mic.group_id = r.c.group_id;
    mic.start = r.c.start;
    mic.end = r.c.end;
    Track t;
    t.name = "Camera sound";
    t.clips.push_back(std::move(mic));
    s.tracks.insert(s.tracks.begin() + r.ti + 1, std::move(t));    // r.c is gone
    history_push(s, "Record sound too");
}

// One click looks: a small effect chain attached to the camera clip.
static bool beauty_looks(Rows& r) {
    struct Param { const char* name; float v; };
    struct Fx { const char* id; FXType type; std::vector<Param> params; };
    static const struct { const char* name; const char* what; std::vector<Fx> fx; } kLooks[] = {
        {"Natural", "Softer skin", {{"skin_smooth", FXType::SkinSmooth, {{"amount", 0.50f}, {"radius", 2.5f}, {"tone", 0.50f}}}}},
        {"Soft glow", "Softer skin and a warm glow", {{"skin_smooth", FXType::SkinSmooth, {{"amount", 0.85f}, {"radius", 3.5f}, {"tone", 0.55f}}},
                                                      {"glow_up", FXType::GlowUp, {{"glow", 0.45f}, {"warmth", 0.20f}, {"brighten", 0.10f}}}}},
        {"Golden hour", "Softer skin in evening light", {{"skin_smooth", FXType::SkinSmooth, {{"amount", 0.70f}}}, {"golden_hour", FXType::GoldenHour, {{"amount", 0.90f}}}}},
    };
    for (auto& look : kLooks) {
        if (&look != kLooks) ImGui::SameLine(0.f, space::xs);
        const bool hit = chip(look.name, false, (ImGui::GetContentRegionMax().x - 2.f * space::xs - ImGui::GetStyle().WindowPadding.x) / 3.f);
        tip(look.what);
        if (!hit) continue;
        std::vector<Clip> chain;
        for (const Fx& f : look.fx) {
            Clip e;
            e.clip_type = ClipType::Effect;
            e.fx_type = f.type;
            for (const Param& p : f.params) fx_clip_set_param(e, f.id, p.name, p.v);
            chain.push_back(std::move(e));
        }
        Track& t = r.s.tracks[(size_t)r.ti];
        Clip* brick = nullptr;
        for (Clip& c : t.clips) if (c.clip_type == ClipType::MultiFX && c.start < r.c.end && c.end > r.c.start) { brick = &c; break; }
        const std::string host = fx_host_fingerprint(r.c);
        if (!brick) {
            Clip n;
            n.clip_type = ClipType::MultiFX;
            n.start = r.c.start;
            n.end = r.c.end;
            t.clips.push_back(std::move(n));            // r.c is gone
            brick = &t.clips.back();
        }
        brick->fx_chain = std::move(chain);
        brick->fx_chain_selected = 0;
        brick->fx_coupled = true;
        brick->fx_host_sid = host;
        history_push(r.s, std::string("Beauty look: ") + look.name);
        return false;
    }
    return true;
}

void inspect_camera(Rows& r) {
    Clip& c = r.c;
    AppState& s = r.s;
    if (c.rec_photo) {
        const bool on = vrecorder_monitor_get();
        if (button(on ? "Take photo###shoot" : "Turn on camera###shoot", {.kind = Kind::Primary, .icon = ico::camera, .width = -1.f, .height = metric::row_large})) {
            if (on) vrecorder_capture_photo(s, r.ti, r.ci); else vrecorder_monitor_set(true);
        }
    } else if (vrecorder_is_target(r.ti, r.ci)) {
        if (vrecorder_warming()) button("Starting the camera", {.width = -1.f, .height = metric::row_large, .busy = true});
        else if (stop_button(vrecorder_take_count())) vrecorder_stop(s);
    } else if (record_button("Record", vrecorder_active())) {
        vrecorder_start(s, r.ti, r.ci);
    }
    if (vrecorder_using_test_pattern()) notice(Note::Warn, "No camera found, so a test picture is used.");
    if (!vrecorder_error().empty()) notice(Note::Error, vrecorder_error().c_str());
    text_wrapped(Text::Caption, c.rec_photo ? "The picture shows on the canvas while the camera is on."
                                            : "Plays in a loop while recording. Every pass is a new take and the newest one is used.", color::text_3);
    r.transform();
    r.key_pct("opacity", "Opacity", &c.opacity);
    gap(space::xs);
    if (!takes(r)) return;

    if (section("Camera")) {
        static std::vector<VCamDevice> s_cams = vrecorder_devices();
        const int sel = vrecorder_device_selected();
        prop_label("Device");
        ImGui::BeginDisabled(vrecorder_active() || vrecorder_monitor_get());
        if (begin_select("##camera", s_cams.empty() ? "No camera found" : s_cams[(size_t)(sel >= 0 && sel < (int)s_cams.size() ? sel : 0)].name.c_str())) {
            if (ImGui::IsWindowAppearing()) s_cams = vrecorder_devices();
            for (int i = 0; i < (int)s_cams.size(); ++i) {
                ImGui::PushID(i);
                if (option(s_cams[(size_t)i].name.c_str(), sel == i)) vrecorder_device_select(i);
                tip(s_cams[(size_t)i].path.c_str());            // tells two equal cameras apart
                ImGui::PopID();
            }
            if (s_cams.empty()) text(Text::Caption, "Plug in a camera and open this again", color::text_3);
            end_select();
        }
        ImGui::EndDisabled();
        bool on = vrecorder_monitor_get();
        if (toggle("Show on canvas", &on, "See yourself before you record")) vrecorder_monitor_set(on);

        if (!c.rec_photo) {
            auto [mt, mk] = partner(s, c, ClipType::Record);
            if (mt >= 0) {
                if (button("Recorded with a microphone", {.icon = ico::microphone, .width = -1.f, .tip = "Select the microphone clip"})) {
                    s.clip_selection.clear();
                    clip_flash(s, mt, mk, true);
                }
            } else {
                if (c.rec_pair_id != 0) notice(Note::Warn, "The microphone clip was deleted, so this records without sound.");
                if (button("Record sound too", {.icon = ico::microphone, .width = -1.f, .tip = "Adds a microphone clip that records along"})) { add_microphone(r); return; }
            }
        }
    }
    if (section("Beauty", false) && !beauty_looks(r)) return;
    if (!c.rec_photo && section("Lyrics and subtitles", false)) {
        const bool have = !c.rec_photo && c.rec_take_sel >= 0 && c.rec_take_sel < (int)c.rec_takes.size();
        if (!have) text_wrapped(Text::Caption, "Record a take with sound first.", color::text_3);
        speech_tools(s, have ? c.rec_takes[(size_t)c.rec_take_sel] : std::string(), false);
    }
    section_stretch(r);
    section_fade(r);
}

// ── Face filters ─────────────────────────────────────────────────────────────

void face_filter_cards(Rows& r) {
    Clip& c = r.c;
    if (!face_track_available()) notice(Note::Info, "Face filters need extra files that are not installed.");
    if (c.face_filter != 0) r.value_pct("Strength", &c.face_filter_amt, 0.f, 150.f);
    if (c.face_filter != 0 && !c.text.empty() && !c.rec_photo) {
        float p = 0.f;
        const FaceCacheStatus st = face_cache_status(c.text, &p);
        if (st == FaceCacheStatus::Building) {
            text(Text::Caption, "Finding your face in this take", color::text_2);
            progress(ImGui::GetWindowDrawList(), ImGui::GetCursorScreenPos(), ImGui::GetContentRegionAvail().x, p);
            gap(space::s);
        } else if (st == FaceCacheStatus::Failed) notice(Note::Warn, "No face found in this take.");
    }
    int pw = 3, ph = 4;
    face_filter_preview_dims(&pw, &ph);
    // One new preview per frame keeps the panel responsive while they are made.
    static std::vector<bool> s_made((size_t)face_filter_count());
    bool budget = true;
    Grid g(86.f);
    for (int i = 0; i < face_filter_count(); ++i) {
        g.next();
        ImGui::PushID(i);
        const float pic = std::floor(g.cell_w() * (float)ph / (float)pw);
        const Card k{.w = g.cell_w(), .h = pic + 25.f, .title = face_filter_name(i), .selected = c.face_filter == i, .picture_h = pic};
        if (!ImGui::IsRectVisible({k.w, k.h})) { ImGui::Dummy({k.w, k.h}); ImGui::PopID(); continue; }
        CardEvent e = card_begin("filter", k);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        uintptr_t tex = 0;
        if (s_made[(size_t)i] || budget) {
            budget = budget && s_made[(size_t)i];
            s_made[(size_t)i] = true;
            tex = face_filter_preview_texture(i, 1.f);
        }
        if (tex) dl->AddImageRounded((ImTextureID)tex, e.pic_min, e.pic_max, {0, 0}, {1, 1}, IM_COL32_WHITE, radius::m);
        else {
            dl->AddRectFilled(e.pic_min, e.pic_max, color::raised, radius::m);
            spinner(dl, {(e.pic_min.x + e.pic_max.x) * 0.5f, (e.pic_min.y + e.pic_max.y) * 0.5f}, 8.f, color::text_3);
        }
        card_end(e, k);
        if (e.clicked && c.face_filter != i) {
            c.face_filter = i;
            history_push(r.s, i ? std::string("Face filter: ") + face_filter_name(i) : "Remove face filter");
            if (i != 0 && !c.text.empty() && !c.rec_photo) face_cache_request(c.text, ((int)std::lround(c.rotation / 90.f) % 4 + 4) % 4);
        }
        ImGui::PopID();
    }
}

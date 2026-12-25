// Lyric video styles: the animated look of a whole song, and its settings.
#include "panel_animation.h"
#include "inspector.h"
#include "pipeline.h"
#include "screens.h"
#include "../history.h"
#include "../script_clip.h"
#include "../transcribe.h"
#include "../typography_script.h"
#include "generated/typography_js_presets.h"
#include "json.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

// The selected typography layer, if any (a Script clip with a pms:typography/
// entry). Tune edits its params; the picker replaces its preset.
static bool typo_selected_layer(AppState& state, int& out_ti, int& out_ci) {
    if (state.selected_track >= 0 && state.selected_track < (int)state.tracks.size()) {
        auto& clips = state.tracks[state.selected_track].clips;
        if (state.selected_clip >= 0 && state.selected_clip < (int)clips.size()) {
            const Clip& c = clips[state.selected_clip];
            if (c.clip_type == ClipType::Script &&
                c.script_path.rfind("pms:typography/", 0) == 0) {
                out_ti = state.selected_track;
                out_ci = state.selected_clip;
                return true;
            }
        }
    }
    // Fall back to the first typography layer on the timeline.
    for (int ti = 0; ti < (int)state.tracks.size(); ++ti)
        for (int ci = 0; ci < (int)state.tracks[ti].clips.size(); ++ci) {
            const Clip& c = state.tracks[ti].clips[ci];
            if (c.clip_type == ClipType::Script &&
                c.script_path.rfind("pms:typography/", 0) == 0) {
                out_ti = ti;
                out_ci = ci;
                return true;
            }
        }
    return false;
}

// Sample time for thumbnails: middle of the transcript words mapped to the
// timeline (same mapping as lay_typography_script), else the playhead.
static float typo_thumb_t(const AppState& state) {
    if (!state.words_cache.empty() && !state.audio_path.empty()) {
        double off = 0.0;
        for (auto& tr : state.tracks) {
            bool found = false;
            for (auto& cl : tr.clips) {
                if (cl.clip_type != ClipType::Audio && cl.clip_type != ClipType::Video)
                    continue;
                if (cl.text == state.audio_path || cl.source_id == state.audio_path) {
                    off = (double)cl.in_point - (double)cl.start;
                    found = true;
                    break;
                }
            }
            if (found) break;
        }
        float t0 = 1e9f, t1 = -1e9f;
        for (auto& we : state.words_cache) {
            t0 = std::min(t0, (float)((double)we.start - off));
            t1 = std::max(t1, (float)((double)we.end - off));
        }
        if (t1 > t0) return t0 + (t1 - t0) * 0.35f;
    }
    return state.playhead;
}

// Read a numeric param (or ts_* key) from the clip's params JSON.
static float typo_param_num(const Clip& c, const char* key, float dflt) {
    if (c.script_params.empty()) return dflt;
    try {
        auto j = nlohmann::json::parse(c.script_params);
        if (j.contains(key) && j[key].is_number()) return j[key].get<float>();
    } catch (...) {}
    return dflt;
}

static void typo_param_set(Clip& c, const char* key, float v) {
    nlohmann::json j = nlohmann::json::object();
    if (!c.script_params.empty()) {
        try { j = nlohmann::json::parse(c.script_params); } catch (...) {}
    }
    j[key] = v;
    c.script_params = j.dump();
}

static void typo_param_set4(Clip& c, const char* key, const float v[4]) {
    nlohmann::json j = nlohmann::json::object();
    if (!c.script_params.empty()) {
        try { j = nlohmann::json::parse(c.script_params); } catch (...) {}
    }
    j[key] = {v[0], v[1], v[2], v[3]};
    c.script_params = j.dump();
}

static void typo_params_get4(const Clip& c, const char* key, float v[4], const float dflt[4]) {
    for (int i = 0; i < 4; ++i) v[i] = dflt[i];
    if (c.script_params.empty()) return;
    try {
        auto j = nlohmann::json::parse(c.script_params);
        if (j.contains(key) && j[key].is_array() && j[key].size() == 4)
            for (int i = 0; i < 4; ++i) v[i] = j[key][i].get<float>();
    } catch (...) {}
}

void make_lyric_video(AppState& state, const std::string& media) {
    std::string style = active_typography_preset(state);
    if (style.empty()) style = "flash";
    state.pipeline_on_done = [style](AppState& st) {
        std::string err;
        if (!lay_typography_script(st, style, {}, err) && !err.empty()) kit::toast(kit::Note::Error, err);
    };
    kick_pipeline(state, media, PipelineMode::Both);
}

// Every style, playing the lyrics of this song. A click puts it on the song.
static void style_browser(AppState& state, bool has_layer, int lti, int lci, const std::string& active) {
    const char* active_name = active.c_str();
    for (int i = 0; i < kNTypoJsPresets; ++i)
        if (active == kTypoJsPresets[i].id) { active_name = kTypoJsPresets[i].name; break; }
    char blbl[128];
    snprintf(blbl, sizeof(blbl), "%s%s###typo_browse", active.empty() ? "Styles" : "Style: ", active.empty() ? "" : active_name);
    if (kit::section(blbl)) {

    static std::string s_typo_cat;   // empty = All
    static std::string* s_typo_q = nullptr;
    {
        std::vector<const char*> cats;
        for (int i = 0; i < kNTypoJsPresets; ++i) {
            const char* c = kTypoJsPresets[i].category;
            bool seen = false;
            for (auto* x : cats) if (strcmp(x, c) == 0) { seen = true; break; }
            if (!seen) cats.push_back(c);
        }
        static std::string s_typo_query;
        category_pills("typocat", cats, s_typo_cat, s_typo_query);
        kit::gap(8.f);
        s_typo_q = &s_typo_query;
    }

    // Keep the current layer's Tune params when swapping presets ({} = none).
    std::string keep_params = "{}";
    if (has_layer) {
        const Clip& lc = state.tracks[lti].clips[lci];
        if (!lc.script_params.empty()) keep_params = lc.script_params;
    }

    float sample_t = typo_thumb_t(state);

    kit::Grid grid(130.f);
    const float cell_w = grid.cell_w(), pic_h = 84.f;
    // The words are laid out for the shape of the card, not of the video.
    const int cw = 1080, ch = (int)(1080.f * pic_h / cell_w);
    // Styles of one kind together, kinds in order of first appearance.
    static const std::vector<int> s_order = [] {
        std::vector<int> v;
        for (int i = 0; i < kNTypoJsPresets; ++i) {
            auto same = [&](int j) { return !strcmp(kTypoJsPresets[j].category, kTypoJsPresets[i].category); };
            auto last = std::find_if(v.rbegin(), v.rend(), same);
            v.insert(last.base() == v.begin() ? v.end() : last.base(), i);
        }
        return v;
    }();
    const char* cur_cat = nullptr;
    for (int i : s_order) {
        const TypoJsPreset& pr = kTypoJsPresets[i];
        if (!s_typo_cat.empty() && s_typo_cat != pr.category) continue;
        if (s_typo_q && !lib_search_match(*s_typo_q, pr.name, pr.tagline)) continue;
        if (s_typo_cat.empty() && (!cur_cat || strcmp(cur_cat, pr.category) != 0)) {
            kit::group_label(pr.category);
            grid = kit::Grid(130.f);
        }
        cur_cat = pr.category;
        grid.next();

        kit::Card card{.w = cell_w, .h = pic_h + 25.f, .title = pr.name, .selected = active == pr.id};
        kit::CardEvent e = kit::card_begin(pr.id, card);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(e.pic_min, e.pic_max, kit::color::floor, kit::radius::m);
        if (ImGui::IsRectVisible(e.pic_min, e.pic_max)) {
            // Live thumbnail through the script clip pipeline.
            Clip tmp;
            tmp.clip_type = ClipType::Script;
            tmp.start = 0.f;
            tmp.end = sample_t + 1.f;
            tmp.script_path = std::string("pms:typography/") + pr.id;
            tmp.script_params = keep_params;
            std::vector<ScriptError> serr;
            char keybuf[64];
            snprintf(keybuf, sizeof(keybuf), "typo_preview:%s", pr.id);
            if (unsigned tex = script_clip_texture(state, tmp, keybuf, sample_t, cw, ch, (int)cell_w, (int)pic_h, false, serr))
                dl->AddImageRounded((ImTextureID)(uintptr_t)tex, e.pic_min, e.pic_max, {0, 0}, {1, 1}, IM_COL32_WHITE, kit::radius::m);
        }
        kit::card_end(e, card);
        kit::tip(pr.tagline);
        if (e.clicked) {
            std::string err;
            // Swapping keeps the layer's settings; Reset below clears them.
            if (!lay_typography_script(state, pr.id, keep_params, err) && !err.empty()) kit::toast(kit::Note::Error, err);
        }
    }
    }   // presets
}

// How the lyric video on the timeline looks.
static void style_settings(AppState& state, int lti, int lci) {
    Clip& lc = state.tracks[lti].clips[lci];
    auto touch = [&](const char* action) {
        script_clip_invalidate(script_clip_key(lti, lci));
        history_push(state, action);
    };
    auto number = [&](const char* label, const char* param, float def, float lo, float hi, const char* fmt, float scale) {
        float v = typo_param_num(lc, param, def);
        kit::PropEvent e = kit::prop(label, &v, {.min = lo * scale, .max = hi * scale, .def = def, .fmt = fmt, .scale = scale});
        if (e.changed) {
            typo_param_set(lc, param, v);
            script_clip_invalidate(script_clip_key(lti, lci));
        }
        if (e.committed) history_push(state, std::string("Lyric style: ") + label);
    };
    auto choice = [&](const char* label, const char* param, float def, std::initializer_list<kit::Seg> items) {
        int v = (int)typo_param_num(lc, param, def);
        kit::prop_label(label);
        if (kit::segmented(param, &v, items)) { typo_param_set(lc, param, (float)v); touch((std::string("Lyric style: ") + label).c_str()); }
    };
    auto color = [&](const char* label, const char* param, const float (&def)[4]) {
        float c[4];
        typo_params_get4(lc, param, c, def);
        kit::ColorEvent e = kit::color_field(label, c, {.alpha = true, .def = def});
        if (e.changed) { typo_param_set4(lc, param, c); script_clip_invalidate(script_clip_key(lti, lci)); }
        if (e.committed) history_push(state, std::string("Lyric style: ") + label);
    };
    auto effect = [&](const char* label, const char* param, float def) {
        bool on = typo_param_num(lc, param, def) > 0.5f;
        if (kit::toggle(label, &on)) { typo_param_set(lc, param, on ? 1.f : 0.f); touch((std::string("Lyric style: ") + label + (on ? " on" : " off")).c_str()); }
    };

    if (kit::section("Look of this style")) {
        color("Color", "color", {1, 1, 1, 1});
        color("Sung word", "karaokeHi", {1, 0.85f, 0.1f, 1});
        float c[4], hi[4];
        const float white[4] = {1, 1, 1, 1}, gold[4] = {1, 0.85f, 0.1f, 1};
        typo_params_get4(lc, "color", c, white);
        typo_params_get4(lc, "karaokeHi", hi, gold);
        float* slots[] = {c, hi};
        static constexpr const char* kSlots[] = {"Color", "Sung word"};
        if (palette_button("lyrics", slots, kSlots)) {
            typo_param_set4(lc, "color", c);
            typo_param_set4(lc, "karaokeHi", hi);
            touch("Lyric style: palette");
        }
        number("Text size", "fontSize", 0.09f, 0.03f, 0.30f, "%.0f px", output_px_height(state));
        choice("Place", "pos", 1.f, {{"Bottom"}, {"Middle"}, {"Top"}});
        number("X", "posX", 0.5f, 0.f, 1.f, "%.0f%%", 100.f);
    }
    if (kit::section("Letters", false)) {
        choice("Align", "anchorH", 1.f, {{nullptr, ico::text_align_left, "Left"}, {nullptr, ico::text_align_center, "Center"},
                                         {nullptr, ico::text_align_right, "Right"}});
        choice("Case", "textCase", 0.f, {{"As typed"}, {"AA"}, {"aa"}});
        number("Spacing", "tracking", 0.f, -0.1f, 0.5f, "%.0f%%", 100.f);
        number("Line width", "wrapW", 0.85f, 0.2f, 1.f, "%.0f%%", 100.f);
    }
    if (kit::section("Shadow, outline, glow", false)) {
        effect("Shadow", "ts_shadow_enabled", 1.f);
        effect("Outline", "ts_stroke_enabled", 0.f);
        effect("Glow", "ts_glow_enabled", 0.f);
        effect("Box", "ts_bg_enabled", 0.f);
    }
    if (kit::section("Fade", false)) {
        number("Fade in", "fadeIn", 0.f, 0.f, 4.f, "%.2f s", 1.f);
        number("Fade out", "fadeOut", 0.f, 0.f, 4.f, "%.2f s", 1.f);
    }
    kit::gap(kit::space::s);
    if (kit::button("Reset this style", {.kind = kit::Kind::Ghost, .icon = ico::arrow_counter_clockwise})) {
        lc.script_params = "{}";
        touch("Lyric style: reset");
    }
}

void panel_typography(AppState& state, float /*w*/) {
    kit::gap(8.f);

    int lti = -1, lci = -1;
    bool has_layer = typo_selected_layer(state, lti, lci);
    std::string active = active_typography_preset(state);
    if (state.words_cache.empty()) {
        // The first song in the project, else the first video.
        const Clip* media = nullptr;
        for (const Track& t : state.tracks)
            for (const Clip& c : t.clips)
                if (!media && c.clip_type == ClipType::Audio && !c.text.empty()) media = &c;
        for (const Track& t : state.tracks)
            for (const Clip& c : t.clips)
                if (!media && c.clip_type == ClipType::Video && !c.text.empty() && !is_image_path(c.text)) media = &c;
        const char *hint, *action = nullptr;
        if (transcribe_running())  hint = "Listening for the lyrics. The styles appear here when they are ready.";
        else if (!speech_ready())  hint = "Styles need the lyrics of a song. Finding them needs extra files; see Settings.", action = "Open settings";
        else if (!media)           hint = "Add a song or a video with singing first.";
        else                       hint = "Styles need the lyrics of your song. They can be found from the audio.", action = "Make lyric video";
        if (kit::empty_state(ico::text_aa, "No lyrics yet", hint, action)) {
            if (speech_ready()) make_lyric_video(state, media->text);
            else                state.show_settings_modal = true;
        }
        return;
    }

    if (has_layer) style_settings(state, lti, lci);
    style_browser(state, has_layer, lti, lci, active);
}

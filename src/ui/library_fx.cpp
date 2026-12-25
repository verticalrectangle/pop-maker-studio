// Library: picture effects, filters, body effects and audio effects.
#include "library_internal.h"
#include "fx_catalog.h"
#include "panel_fx.h"
#include "shell.h"
#include "timeline.h"
#include "../bg_remove.h"
#include "../body_fx.h"
#include "../fx_shader.h"
#include "../presets.h"
#include "../runtime_fx.h"
#include "../video.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_set>

using namespace kit;

// Effect types are only ever added at the end, so their number is a stable id.
static std::string fx_key(FXType t) { return "fx:" + std::to_string((int)t); }
static std::string body_key(BodyFXType t) { return "body:" + std::to_string((int)t); }
static std::string filter_key(const EffectPreset& p) { return "filter:" + p.name; }

// ── Effects and filters ──────────────────────────────────────────────────────

void library_add_effect(AppState& s, FXType type) {
    Clip c;
    c.clip_type = ClipType::Effect;
    c.fx_type = type;
    c.start = s.playhead;
    c.end = c.start + 5.f;
    if (type == FXType::Grade)         c.fx_color_on = true;
    else if (type == FXType::Blur)     { c.fx_blur_on = true; c.fx_blur = 4.f; }
    else if (type == FXType::Vignette) { c.fx_vignette_on = true; c.fx_vignette = 0.5f; }
    const char* name = fx_type_display(type);
    library_used(fx_key(type));
    Track t;
    t.name = name;
    s.tracks.insert(s.tracks.begin(), std::move(t));
    library_place(s, 0, std::move(c), PanelView::OverrideFX, std::string("Add ") + name);
}

void library_add_filter(AppState& s, const EffectPreset& p) {
    Clip c;
    c.clip_type = ClipType::Effect;
    c.fx_type = FXType::Grade;
    c.start = s.playhead;
    c.end = c.start + 5.f;
    preset_apply(c, p);
    library_used(filter_key(p));
    Track t;
    t.name = library_title(p.name);
    s.tracks.insert(s.tracks.begin(), std::move(t));
    library_place(s, 0, std::move(c), PanelView::OverrideAdj, "Add " + library_title(p.name));
}

// The first preview of an effect compiles its shader. One new effect per frame
// keeps a freshly opened or scrolled panel responsive; the rest show the
// placeholder until their turn.
static bool preview_ready(uint64_t key) {
    static std::unordered_set<uint64_t> s_warm;
    static int s_frame = -1;
    if (s_warm.contains(key)) return true;
    if (s_frame == ImGui::GetFrameCount()) return false;
    s_frame = ImGui::GetFrameCount();
    s_warm.insert(key);
    return true;
}

// Preview pictures are 9:16; show the part with the face. With `before` the left
// half stays as it was, for effects too gentle to read on their own.
static void fx_picture(ImDrawList* dl, uintptr_t tex, const CardEvent& e, uintptr_t before = 0) {
    const float box = (e.pic_max.y - e.pic_min.y) / (e.pic_max.x - e.pic_min.x), v = std::min(1.f, box * 9.f / 16.f);
    const float v0 = (1.f - v) * 0.3f;
    if (!tex) {
        dl->AddRectFilled(e.pic_min, e.pic_max, color::raised, radius::m);
        spinner(dl, {(e.pic_min.x + e.pic_max.x) * 0.5f, (e.pic_min.y + e.pic_max.y) * 0.5f}, 8.f, color::text_3);
        return;
    }
    dl->AddImageRounded((ImTextureID)tex, e.pic_min, e.pic_max, {0.f, v0}, {1.f, v0 + v}, IM_COL32_WHITE, radius::m);
    if (!before) return;
    const float x = snap((e.pic_min.x + e.pic_max.x) * 0.5f);
    dl->AddImageRounded((ImTextureID)before, e.pic_min, {x, e.pic_max.y}, {0.f, v0}, {0.5f, v0 + v}, IM_COL32_WHITE, radius::m, ImDrawFlags_RoundCornersLeft);
    dl->AddRectFilled({x - 0.75f, e.pic_min.y}, {x + 0.75f, e.pic_max.y}, hex(0xFFFFFF, 0.85f));
}

static CardEvent fx_card(AppState& s, const FxInfo& fx, float w) {
    Card c{.w = w, .h = std::floor(w * 0.9f) + 25.f, .title = fx.name, .addable = true};
    ImGui::PushID((int)fx.type);
    CardEvent e{};
    if (!library_visible(c.h)) { ImGui::Dummy({c.w, c.h}); ImGui::PopID(); return e; }
    e = card_begin("fx", c);
    ImGuiID uid = ImGui::GetItemID();
    float t = library_hover_time(uid, e.hovered);
    const bool face = !std::strcmp(fx.category, "Beauty");
    fx_picture(ImGui::GetWindowDrawList(), preview_ready((uint64_t)fx.type) ? video_fx_preview_texture(fx.type, e.hovered ? t : 0.6f, e.hovered) : 0, e,
               face ? video_face_preview_tex() : 0);
    if (e.hovered) keep_awake();
    card_end(e, c);
    int ft = (int)fx.type;
    library_drag("FX_CREATIVE", &ft, sizeof ft, fx.name);
    library_star(fx_key(fx.type), e, uid);
    if (t > 0.45f && !ImGui::IsItemActive()) {
        bool flip = false;
        int sw = 0, sh = 0, rw = 0, rh = 0;
        uintptr_t src = fx_preview_source_tex(s, &flip, &sw, &sh);
        if (!src && face) src = video_face_preview_tex();
        if (fx.type == FXType::KenBurns) flip = false;      // moves over its own picture
        fx_render_dims(sw, sh, &rw, &rh);
        library_popover((ImTextureID)video_fx_preview_big(fx.type, t, src, rw, rh), (float)rw, (float)rh, flip, fx.name, fx.tagline);
    }
    if (card_add(e.pic_min, c.w, (int)uid, e.hovered) || e.double_clicked) library_add_effect(s, fx.type);
    ImGui::PopID();
    return e;
}

static const char* fx_category(const FxInfo& f) {
    for (const char* c : fx_categories()) if (!std::strcmp(c, f.category)) return c;
    return "Other";
}

void library_video_effects(AppState& s) {
    fxp_motion_advance(ImGui::GetTime());
    static LibraryFilter f{.kind = "fx:"};
    static const std::vector<const char*> cats = [] {
        std::vector<const char*> v;
        for (const char* c : fx_categories())
            for (const FxInfo& x : fx_catalog())
                if (!fx_type_is_adjustment_style(x.type) && !std::strcmp(fx_category(x), c)) { v.push_back(c); break; }
        return v;
    }();
    f.bar(cats);
    bool any = false;
    if (f.plain()) {
        // What was used last comes first.
        const std::vector<std::string> recent = library_recent("fx:");
        Grid g(108.f);
        int shown = 0;
        for (const std::string& key : recent)
            for (const FxInfo& x : fx_catalog()) {
                if (key != fx_key(x.type) || fx_type_is_adjustment_style(x.type) || shown >= g.columns() * 2) continue;
                if (shown++ == 0) group_label("Recent");
                ImGui::PushID("recent");
                g.next();
                fx_card(s, x, g.cell_w());
                ImGui::PopID();
            }
    }
    for (const char* cat : cats) {
        bool head = false;
        Grid g(108.f);
        for (const FxInfo& x : fx_catalog()) {
            if (fx_type_is_adjustment_style(x.type) || std::strcmp(fx_category(x), cat) || !f.shows(fx_key(x.type), cat, x.name, x.tagline)) continue;
            if (!head && f.cat.empty()) group_label(cat);
            head = any = true;
            g.next();
            fx_card(s, x, g.cell_w());
        }
    }
    f.nothing_found(any);
}

static uintptr_t grade_preview(const EffectPreset& p, int id, bool live) {
    return video_adj_preview_texture(id, p.fx_color_on ? p.fx_brightness : 0.f, p.fx_color_on ? p.fx_contrast : 1.f,
                                     p.fx_color_on ? p.fx_saturation : 1.f, p.fx_color_on ? p.fx_hue : 0.f,
                                     p.fx_blur_on ? p.fx_blur : 0.f, p.fx_vignette_on ? p.fx_vignette : 0.f, live);
}

void library_filters(AppState& s) {
    fxp_motion_advance(ImGui::GetTime());
    static LibraryFilter f{.kind = "filter:"};
    std::vector<const char*> cats = {"Color", "Looks", "Blur", "Dark corners", "Mixed"};
    if (!s.user_presets.empty()) cats.insert(cats.begin(), "Mine");
    if (!runtime_fx_list().empty()) cats.push_back("Custom");
    f.bar(cats);
    bool any = false;

    const int builtin = (int)g_builtin_presets.size();
    int remove = -1;
    auto grade_card = [&](const EffectPreset& p, int id, float w) {
        const std::string title = library_title(p.name);
        Card c{.w = w, .h = std::floor(w * 0.9f) + 25.f, .title = title, .addable = true};
        ImGui::PushID(id);
        if (!library_visible(c.h)) { ImGui::Dummy({c.w, c.h}); ImGui::PopID(); return; }
        CardEvent e = card_begin("grade", c);
        ImGuiID uid = ImGui::GetItemID();
        fx_picture(ImGui::GetWindowDrawList(), grade_preview(p, id, e.hovered), e);
        card_end(e, c);
        library_drag("FX_PRESET", &id, sizeof id, title.c_str());
        library_star(filter_key(p), e, uid);
        if (e.hovered) keep_awake();
        if (library_hover_time(uid, e.hovered) > 0.45f && !ImGui::IsItemActive()) {
            bool flip = false;
            int sw = 0, sh = 0, rw = 0, rh = 0;
            uintptr_t src = fx_preview_source_tex(s, &flip, &sw, &sh);
            fx_render_dims(sw, sh, &rw, &rh);
            uintptr_t big = video_adj_preview_big(src, rw, rh, p.fx_color_on ? p.fx_brightness : 0.f, p.fx_color_on ? p.fx_contrast : 1.f,
                                                  p.fx_color_on ? p.fx_saturation : 1.f, p.fx_color_on ? p.fx_hue : 0.f,
                                                  p.fx_blur_on ? p.fx_blur : 0.f, p.fx_vignette_on ? p.fx_vignette : 0.f);
            library_popover((ImTextureID)big, (float)rw, (float)rh, flip, title.c_str(), nullptr);
        }
        if (card_add(e.pic_min, c.w, (int)uid, e.hovered) || e.double_clicked) library_add_filter(s, p);
        if (id >= builtin) {
            if (e.context) ImGui::OpenPopup("menu");
            if (menu_begin("menu")) {
                if (menu_item(ico::trash, "Delete filter", nullptr, true, false, true)) remove = id - builtin;
                menu_end();
            }
        }
        ImGui::PopID();
    };
    auto grades = [&](const char* label, const std::vector<EffectPreset>& list, int base, PresetCategory cat) {
        bool head = false;
        Grid g(108.f);
        for (int i = 0; i < (int)list.size(); ++i) {
            if (list[(size_t)i].category != cat || !f.shows(filter_key(list[(size_t)i]), label, list[(size_t)i].name.c_str())) continue;
            if (!head && f.cat.empty()) group_label(label);
            head = any = true;
            g.next();
            grade_card(list[(size_t)i], base + i, g.cell_w());
        }
    };
    grades("Mine", s.user_presets, builtin, PresetCategory::User);
    grades("Color", g_builtin_presets, 0, PresetCategory::Color);
    {
        bool head = false;
        Grid g(108.f);
        for (const FxInfo& x : fx_catalog()) {
            if (!fx_type_is_adjustment_style(x.type) || !f.shows(fx_key(x.type), "Looks", x.name, x.tagline)) continue;
            if (!head && f.cat.empty()) group_label("Looks");
            head = any = true;
            g.next();
            fx_card(s, x, g.cell_w());
        }
    }
    grades("Blur", g_builtin_presets, 0, PresetCategory::Blur);
    grades("Dark corners", g_builtin_presets, 0, PresetCategory::Vignette);
    grades("Mixed", g_builtin_presets, 0, PresetCategory::Combo);
    if (remove >= 0) {
        s.user_presets.erase(s.user_presets.begin() + remove);
        presets_save_user(s.user_presets);
    }

    // Shaders from the user's effects folder, applied to the selected clip.
    const auto& defs = runtime_fx_list();
    bool head = false;
    for (int i = 0; i < (int)defs.size(); ++i) {
        const RuntimeFXDef& d = defs[(size_t)i];
        if (!f.shows("custom:" + d.id, "Custom", d.name.c_str(), d.description.c_str())) continue;
        if (!head && f.cat.empty()) group_label("Custom");
        head = any = true;
        const bool failed = d.program == 0;
        Clip* c = library_selected(s);
        ImGui::PushID(20000 + i);
        LibraryRow e = library_row("rfx", failed ? ico::warning : ico::code, d.name.c_str(),
                              failed ? "Does not compile" : d.description.empty() ? d.category.c_str() : d.description.c_str(), false,
                              c && c->runtime_fx_id == d.id);
        if (failed) tip(d.compile_error.c_str());
        else library_drag("FX_RUNTIME", &i, sizeof i, d.name.c_str());
        if (e.clicked && !failed) {
            if (c) {
                c->runtime_fx_id = d.id;
                c->runtime_fx_params.clear();
                for (auto& p : d.params) c->runtime_fx_params.push_back(p.default_val);
                c->runtime_fx_amount = 1.f;
                history_push(s, "Apply " + d.name);
            } else toast(Note::Info, "Select a clip first, or drag the filter onto one");
        }
        ImGui::PopID();
    }
    f.nothing_found(any);
}

void library_apply_body_effect(AppState& s, const BodyFXInfo& info) {
    Clip* c = library_selected(s);
    auto defaults = [&](Clip& b) {
        b.body_fx_type = info.type;
        for (int i = 0; i < 4; ++i) b.body_fx_params[i] = i < info.n_params ? info.params[i].default_val : 0.5f;
    };
    if (c && c->clip_type == ClipType::BodyFX) {
        defaults(*c);
        history_push(s, std::string("Body effect: ") + info.title);
        return;
    }
    if (!c || c->clip_type != ClipType::Video) {
        toast(Note::Info, "Select a video clip first, or drag the effect onto one");
        return;
    }
    // Attached to the clip at once and stretched over all of it.
    int ti = s.selected_track, host = s.selected_clip;
    Clip b;
    b.clip_type = ClipType::BodyFX;
    b.start = c->start;
    b.end = c->end;
    defaults(b);
    auto& clips = s.tracks[(size_t)ti].clips;
    clips.push_back(std::move(b));
    s.selected_clip = timeline_couple_fx_brick(s, ti, (int)clips.size() - 1, host);
    library_used(body_key(info.type));
    history_push(s, std::string("Add ") + info.title);
    if (clips[(size_t)host].bg_remove_status != BgRemoveStatus::Ready) bg_remove_start(s, ti, host);
}

void library_body_effects(AppState& s) {
    static LibraryFilter f{.kind = "body:"};
    const BodyFXInfo* infos = body_fx_info_list();
    const int n = body_fx_info_count();
    static const std::vector<const char*> cats = [&] {
        std::vector<const char*> v;
        for (int i = 0; i < n; ++i)
            if (std::none_of(v.begin(), v.end(), [&](const char* c) { return !std::strcmp(c, infos[i].category); })) v.push_back(infos[i].category);
        return v;
    }();
    f.bar(cats);
    const Clip* c = library_selected(s);
    const bool ready = c && (c->clip_type == ClipType::Video || c->clip_type == ClipType::BodyFX);
    if (!ready) text_wrapped(Text::Caption, "These change a person in a video. Select a clip with someone in it first.", color::text_3);
    bool any = false;
    for (const char* cat : cats) {
        bool head = false;
        Grid g(108.f);
        for (int i = 0; i < n; ++i) {
            const BodyFXInfo& x = infos[i];
            if (std::strcmp(x.category, cat) || !f.shows(body_key(x.type), cat, x.title, x.tagline)) continue;
            if (!head && f.cat.empty()) group_label(cat);
            head = any = true;
            g.next();
            Card k{.w = g.cell_w(), .h = std::floor(g.cell_w() * 0.9f) + 25.f, .title = x.title,
                   .selected = c && c->clip_type == ClipType::BodyFX && c->body_fx_type == x.type, .addable = ready};
            ImGui::PushID(i);
            if (!library_visible(k.h)) { ImGui::Dummy({k.w, k.h}); ImGui::PopID(); continue; }
            CardEvent e = card_begin("body", k);
            ImGuiID uid = ImGui::GetItemID();
            float t = library_hover_time(uid, e.hovered);
            uintptr_t tex = preview_ready(1ull << 32 | (uint64_t)x.type) ? body_fx_preview_texture(x.type, e.hovered ? t : 0.6f, e.hovered) : 0;
            fx_picture(ImGui::GetWindowDrawList(), tex, e);
            card_end(e, k);
            int bt = (int)x.type;
            library_drag("FX_BODY", &bt, sizeof bt, x.title);
            library_star(body_key(x.type), e, uid);
            if (e.hovered) keep_awake();
            if (t > 0.45f && !ImGui::IsItemActive()) library_popover((ImTextureID)tex, 144.f, 256.f, false, x.title, x.tagline);
            bool add = k.addable && card_add(e.pic_min, k.w, (int)uid, e.hovered);
            if (add || e.double_clicked || (e.clicked && c && c->clip_type == ClipType::BodyFX)) library_apply_body_effect(s, x);
            ImGui::PopID();
        }
    }
    f.nothing_found(any);
}

// ── Audio effects ────────────────────────────────────────────────────────────

Icon library_audio_fx_icon(FXType t) {
    switch (t) {
        case FXType::AudioAutotune:     return ico::music_note;
        case FXType::AudioPitch:        return ico::arrows_vertical;
        case FXType::AudioFormant:      return ico::user_sound;
        case FXType::AudioDelay:        return ico::repeat;
        case FXType::AudioReverb:       return ico::waves;
        default:                        return ico::microphone_stage;
    }
}

void library_add_audio_effect(AppState& s, FXType type) {
    auto has_audio = [&](int t) {
        for (auto& c : s.tracks[(size_t)t].clips) if (c.clip_type == ClipType::Audio) return true;
        return false;
    };
    int track = s.selected_track >= 0 && s.selected_track < (int)s.tracks.size() && has_audio(s.selected_track) ? s.selected_track : -1;
    for (int i = 0; i < (int)s.tracks.size() && track < 0; ++i) if (has_audio(i)) track = i;
    const char* name = fx_type_display(type);
    if (track < 0) {
        Track t;
        t.name = name;
        s.tracks.push_back(std::move(t));
        track = (int)s.tracks.size() - 1;
    }
    Clip c;
    c.clip_type = ClipType::Effect;
    c.fx_type = type;
    c.start = s.playhead;
    c.end = c.start + 5.f;
    audio_effect_enable(c);
    library_place(s, track, std::move(c), PanelView::OverrideAudioFX, std::string("Add ") + name);
}

void library_audio_effects(AppState& s) {
    ImGui::PushStyleVarY(ImGuiStyleVar_ItemSpacing, 4.f);
    for (const FxInfo& x : audio_fx_catalog()) {
        ImGui::PushID((int)x.type);
        LibraryRow e = library_row("afx", library_audio_fx_icon(x.type), x.name, x.tagline, true);
        int ft = (int)x.type;
        library_drag("FX_AUDIO", &ft, sizeof ft, x.name);
        if (e.add || (e.hovered && ImGui::IsMouseDoubleClicked(0))) library_add_audio_effect(s, x.type);
        ImGui::PopID();
    }
    gap(space::s);
    group_label("Mixing");
    if (library_row("bus", ico::tree_structure, "Audio bus", "Level and effects for the tracks below it", true).add) {
        add_bus_brick(s);
        shell_inspect(PanelView::Clip);
    }
    ImGui::PopStyleVar();
}


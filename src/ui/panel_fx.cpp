// Inspectors for effects, filters, effect chains and backdrops.
#include "panel_fx.h"
#include "fx_catalog.h"
#include "inspector.h"
#include "../bg_presets.h"
#include "../body_fx.h"
#include "../filepicker.h"
#include "../fx_shader.h"
#include "../history.h"
#include "../video.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>

using namespace kit;

static Clip* selected_clip(AppState& s) {
    if (s.selected_track < 0 || s.selected_track >= (int)s.tracks.size()) return nullptr;
    auto& c = s.tracks[(size_t)s.selected_track].clips;
    return s.selected_clip >= 0 && s.selected_clip < (int)c.size() ? &c[(size_t)s.selected_clip] : nullptr;
}

// ── Preview source ───────────────────────────────────────────────────────────

// Source frame the popover previews on, with its native pixel dimensions so the
// preview keeps the source's aspect (no vertical stretch on 16:9 over a 9:16
// canvas) and resolution:
//   selected video clip → that clip's current frame + its preview dims
//   else if timeline has clips → the whole composited frame + the canvas dims
//   else → 0 (built-in portrait default; *sw/*sh stay 0)
// *flip = true when the texture is GL bottom-up (draw with flipped V).
uintptr_t fx_preview_source_tex(AppState& state, bool* flip, int* sw, int* sh) {
    *flip = false; *sw = 0; *sh = 0;
    int st = state.selected_track, sc = state.selected_clip;
    if (st >= 0 && st < (int)state.tracks.size() &&
        sc >= 0 && sc < (int)state.tracks[st].clips.size()) {
        const Clip& c = state.tracks[st].clips[sc];
        if ((c.clip_type == ClipType::Video || c.clip_type == ClipType::VideoRecord) &&
            !c.text.empty()) {
            int slot = slot_for_video(state, clip_slot_key(c.text, c.start), c.text);
            float src_t = c.in_point + (state.playhead - c.start) * c.speed;
            if (slot >= 0 && video_is_open(slot)) {
                // Cache the fetched clip frame across UI frames. video_get_texture
                // re-runs the clip's decode + pixel-FX path, and calling it every
                // frame while hovering an FX card stalled the UI thread — that's
                // why per-clip hover lagged while project hover (scene_result, an
                // already-rendered texture) stayed smooth. Reuse the last result
                // while the clip slot and source time are unchanged.
                static int s_slot = -1; static double s_t = -1e30;
                static uintptr_t s_tex = 0; static int s_sw = 0, s_sh = 0;
                if (slot == s_slot && (double)src_t == s_t && s_tex) {
                    *sw = s_sw; *sh = s_sh; *flip = false;
                    return s_tex;
                }
                uintptr_t tex = video_get_texture(slot, (double)src_t);
                if (tex) {
                    video_preview_dims(slot, sw, sh);
                    // Clip textures upload top-down (same as the portrait default),
                    // so they draw upright with normal UVs — no V-flip. Only
                    // scene_result (a bottom-up FBO) needs flipping.
                    s_slot = slot; s_t = (double)src_t;
                    s_tex = tex; s_sw = *sw; s_sh = *sh;
                    *flip = false;
                    return tex;
                }
            }
        }
    }
    // Composited-canvas fallback (nothing selected) — but only when there's real
    // video on the timeline. With audio-only the canvas is empty and bottom-up, so
    // returning it with flip=true drew the default preview upside down; fall through
    // to the upright synthetic portrait (return 0) instead.
    bool has_vid = false;
    for (auto& tr : state.tracks) {
        for (auto& cl : tr.clips)
            if (cl.clip_type == ClipType::Video || cl.clip_type == ClipType::VideoRecord) {
                has_vid = true; break;
            }
        if (has_vid) break;
    }
    for (auto& tr : state.tracks)
        if (has_vid && !tr.clips.empty()) {
            uintptr_t scn = scene_result();
            if (scn) {
                // Composited frame fills the canvas — preview at the canvas aspect.
                output_format_px(state.format, *sw, *sh);
                *flip = true;
                return scn;
            }
            break;
        }
    return 0;
}

// Render dimensions for the preview: the source aspect, longest side capped so
// the offscreen render stays cheap. 0×0 source → the 9:16 portrait default.
void fx_render_dims(int sw, int sh, int* rw, int* rh) {
    if (sw <= 0 || sh <= 0) { sw = 270; sh = 480; }
    const int MAXL = 480;
    if (sw >= sh) { *rw = MAXL; *rh = (int)lroundf(MAXL * (float)sh / (float)sw); }
    else          { *rh = MAXL; *rw = (int)lroundf(MAXL * (float)sw / (float)sh); }
    if (*rw < 8) *rw = 8;
    if (*rh < 8) *rh = 8;
}

// ── FX preset helpers ─────────────────────────────────────────────────────────

void preset_apply(Clip& clip, const EffectPreset& p) {
    clip.fx_color_on    = p.fx_color_on;
    clip.fx_brightness  = p.fx_brightness;
    clip.fx_contrast    = p.fx_contrast;
    clip.fx_saturation  = p.fx_saturation;
    clip.fx_hue         = p.fx_hue;
    clip.fx_blur_on     = p.fx_blur_on;
    clip.fx_blur        = p.fx_blur;
    clip.fx_vignette_on = p.fx_vignette_on;
    clip.fx_vignette    = p.fx_vignette;
    clip.fx_text_on     = p.fx_text_on;
    clip.fx_opacity_mul = p.fx_opacity_mul;
    clip.fx_scale_mul   = p.fx_scale_mul;
}

static EffectPreset preset_from_clip(const Clip& clip, const std::string& name) {
    EffectPreset p;
    p.name           = name;
    p.category       = PresetCategory::User;
    p.fx_color_on    = clip.fx_color_on;
    p.fx_brightness  = clip.fx_brightness;
    p.fx_contrast    = clip.fx_contrast;
    p.fx_saturation  = clip.fx_saturation;
    p.fx_hue         = clip.fx_hue;
    p.fx_blur_on     = clip.fx_blur_on;
    p.fx_blur        = clip.fx_blur;
    p.fx_vignette_on = clip.fx_vignette_on;
    p.fx_vignette    = clip.fx_vignette;
    p.fx_text_on     = clip.fx_text_on;
    p.fx_opacity_mul = clip.fx_opacity_mul;
    p.fx_scale_mul   = clip.fx_scale_mul;
    return p;
}

// ── Effect parameters ────────────────────────────────────────────────────────

// The metronome at the end of a row: the value follows the music instead of
// staying put. `beat` holds how strongly, 0 = off.
static bool beat_button(const char* id, bool on, ImVec2 at) {
    const ImVec2 keep = ImGui::GetCursorPos();
    ImGui::SetCursorPos(at);
    ImGui::PushID(id);
    const bool hit = icon_button("beat", ico::metronome, on ? "Stop following the beat" : "Follow the beat",
                                 {.size = metric::row_small, .icon_size = 15.f, .selected = on});
    ImGui::PopID();
    ImGui::SetCursorPos(keep);
    return hit;
}
static ImVec2 beat_button_pos() {
    next_prop_inset(metric::row_small + 2.f);
    return {ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - metric::row_small, ImGui::GetCursorPosY() + 2.f};
}

static void beat_row(Rows& r, const char* prop_name, const char* label, float* v, float* beat, float lo, float hi, const char* fmt, float disp) {
    const bool on = *beat > 0.001f;
    const ImVec2 at = beat_button_pos();
    if (on) {
        PropEvent e = prop(label, beat, {.min = 1.f, .max = 100.f, .def = 0.5f, .fmt = "beat %.0f%%", .scale = 100.f, .tip = "How strongly it jumps on every beat", .id = prop_name});
        if (e.committed) history_push(r.s, std::string("Edit beat of ") + label);
    } else r.key(prop_name, label, v, lo, hi, fmt, disp);
    if (beat_button(prop_name, on, at)) {
        *beat = on ? 0.f : 0.5f;
        history_push(r.s, std::string(label) + (on ? " stops following the beat" : " follows the beat"));
    }
}

static void beat_color_row(Rows& r, const char* prefix, const char* label, float* cr, float* cg, float* cb, float* br, float* bg, float* bb) {
    const bool on = *br > 0.001f || *bg > 0.001f || *bb > 0.001f;
    const ImVec2 at = beat_button_pos();
    r.key_color(prefix, label, cr, cg, cb);
    if (beat_button(prefix, on, at)) {
        *br = *bg = *bb = on ? 0.f : 0.5f;
        history_push(r.s, std::string(label) + (on ? " stops following the beat" : " flashes on the beat"));
    }
}

static void choice_row(Rows& r, const char* prop_name, const char* label, float* v, std::initializer_list<const char*> names) {
    int i = std::clamp((int)std::lround(*v), 0, (int)names.size() - 1);
    prop_label(label);
    ImGui::PushID(prop_name);
    if (select("##choice", &i, std::span<const char* const>(names.begin(), names.size()))) {
        *v = (float)i;
        r.c.ktracks.erase(prop_name);
        history_push(r.s, std::string("Edit ") + label);
    }
    ImGui::PopID();
}

// Color, blur, dark corners and the text below, each with a switch. One clip
// can carry all of them; ready-made filters often do.
static void filter_rows(Rows& r) {
    Clip& c = r.c;
    auto part = [&](const char* title, bool* on) {
        const bool before = *on, open = section(title, *on, on);
        if (*on != before) history_push(r.s, std::string(title) + (*on ? " on" : " off"));
        return open;
    };
    if (part("Color", &c.fx_color_on)) {
        r.key_pct("fx_brightness", "Brightness", &c.fx_brightness, -100.f, 100.f);
        r.key_pct("fx_contrast", "Contrast", &c.fx_contrast, 50.f, 200.f);
        r.key_pct("fx_saturation", "Saturation", &c.fx_saturation, 0.f, 200.f);
        r.key("fx_hue", "Hue", &c.fx_hue, -180.f, 180.f, "%.0f°");
    }
    if (part("Blur", &c.fx_blur_on)) r.key("fx_blur", "Blur", &c.fx_blur, 0.f, 20.f, "%.1f px");
    if (part("Dark corners", &c.fx_vignette_on)) r.key_pct("fx_vignette", "Darkness", &c.fx_vignette);
    if (part("Text below", &c.fx_text_on)) {
        r.key_pct("fx_opacity_mul", "Opacity", &c.fx_opacity_mul);
        r.key_pct("fx_scale_mul", "Size", &c.fx_scale_mul, 50.f, 200.f);
    }
}

void effect_rows(Rows& r) {
    Clip& clip = r.c;
    AppState& s = r.s;
    auto kfs = [&](const char* p, const char* l, float* v, float lo, float hi, const char* fmt, float disp = 1.f) {
        // The strength lines up with the rows below it, which can follow the beat.
        if (std::string_view(p).ends_with("_amount")) next_prop_inset(metric::row_small + 2.f);
        r.key(p, l, v, lo, hi, fmt, disp);
    };
    auto kfb = [&](const char* p, const char* l, float* v, float* b, float lo, float hi, const char* fmt, float disp = 1.f) { beat_row(r, p, l, v, b, lo, hi, fmt, disp); };
    auto kfc = [&](const char* p, const char* l, float* cr, float* cg, float* cb, float* br, float* bg, float* bb) { beat_color_row(r, p, l, cr, cg, cb, br, bg, bb); };
    auto kfo = [&](const char* p, const char* l, float* v, std::initializer_list<const char*> n) { choice_row(r, p, l, v, n); };
    // The colour an effect looks for, its palettes, and how close a match counts.
    auto keyed = [&](const char* prefix, const char* label, float* cr, float* cg, float* cb, const char* match, float* threshold) {
        r.key_color(prefix, label, cr, cg, cb);
        r.key_pct(match, "Range", threshold);
    };
    ImGui::PushID((int)clip.fx_type);
    switch (clip.fx_type) {
        case FXType::Grade:
        case FXType::Blur:
        case FXType::Vignette: filter_rows(r); break;

        case FXType::Glitch:
            kfs("fx_glitch_chroma", "Color split", &clip.fx_glitch_chroma, 0.f, 30.f, "%.1f px");
            r.key_pct("fx_glitch_jitter", "Torn rows", &clip.fx_glitch_jitter);
            r.key_pct("fx_glitch_corruption", "Broken blocks", &clip.fx_glitch_corruption);
            r.key_pct("fx_glitch_corruption_bleed", "Holes", &clip.fx_glitch_corruption_bleed);
            break;
        case FXType::ZoomPunch:
            r.key_pct("fx_zoom_strength", "Zoom", &clip.fx_zoom_strength, 0.f, 50.f);
            kfs("fx_zoom_decay", "Settles in", &clip.fx_zoom_decay, 0.05f, 0.5f, "%.2f s");
            r.key_pct("fx_zoom_shake", "Shake", &clip.fx_zoom_shake);
            break;
        case FXType::LUT: {
            const std::string name = clip.fx_lut_path.empty() ? "Choose a file" : std::filesystem::path(clip.fx_lut_path).filename().string();
            prop_label("File");
            if (button((name + "###lut").c_str(), {.icon = ico::file, .width = -1.f, .tip = clip.fx_lut_path.empty() ? "A .cube file, as sold or shared in color packs" : clip.fx_lut_path.c_str()})) {
                std::string p = filepicker_open("Choose a color file", "Color file", "*.cube");
                if (!p.empty()) { clip.fx_lut_path = p; history_push(s, "Choose color file"); }
            }
            break;
        }
        case FXType::LightLeak:
            r.key_pct("fx_leak_intensity", "Intensity", &clip.fx_leak_intensity);
            kfs("fx_leak_speed", "Speed", &clip.fx_leak_speed, 0.f, 4.f, "%.2f×");
            break;
        case FXType::VHS:
            r.key_pct("fx_vhs_noise", "Noise", &clip.fx_vhs_noise);
            kfs("fx_vhs_bleed", "Color bleed", &clip.fx_vhs_bleed, 0.f, 20.f, "%.1f px");
            r.key_pct("fx_vhs_tracking", "Bad tracking", &clip.fx_vhs_tracking);
            break;
        case FXType::Datamosh:
            r.key_pct("fx_datamosh_intensity", "Intensity", &clip.fx_datamosh_intensity);
            r.value_pct("Spread", &clip.fx_datamosh_spread);
            break;
        case FXType::ChromaKey:
            keyed("fx_chroma_key", "Remove", &clip.fx_chroma_key_r, &clip.fx_chroma_key_g, &clip.fx_chroma_key_b, "fx_chroma_key_threshold", &clip.fx_chroma_key_threshold);
            r.key_pct("fx_chroma_key_softness", "Soft edge", &clip.fx_chroma_key_softness, 0.f, 50.f);
            break;
        case FXType::ChromaMelt:
            keyed("fx_chroma_melt", "Color", &clip.fx_chroma_melt_r, &clip.fx_chroma_melt_g, &clip.fx_chroma_melt_b, "fx_chroma_melt_threshold", &clip.fx_chroma_melt_threshold);
            r.key_pct("fx_chroma_melt_persist", "Trail", &clip.fx_chroma_melt_persist, 0.f, 98.f);
            break;
        case FXType::ChromaEcho:
            keyed("fx_chroma_echo", "Without", &clip.fx_chroma_echo_r, &clip.fx_chroma_echo_g, &clip.fx_chroma_echo_b, "fx_chroma_echo_threshold", &clip.fx_chroma_echo_threshold);
            r.key_pct("fx_chroma_echo_persist", "Trail", &clip.fx_chroma_echo_persist, 0.f, 98.f);
            break;
        case FXType::ChromaFrame:
            keyed("fx_chroma_frame", "Without", &clip.fx_chroma_frame_r, &clip.fx_chroma_frame_g, &clip.fx_chroma_frame_b, "fx_chroma_frame_threshold", &clip.fx_chroma_frame_threshold);
            kfs("fx_chroma_frame_taps", "Copies", &clip.fx_chroma_frame_taps, 1.f, 8.f, "%.0f");
            kfs("fx_chroma_frame_spacing", "Apart", &clip.fx_chroma_frame_spacing, 0.02f, 0.5f, "%.2f s");
            r.key_pct("fx_chroma_frame_falloff", "Each keeps", &clip.fx_chroma_frame_falloff, 30.f, 98.f);
            break;
#include "../generated/fx_ui_inspector.h"
        default: text(Text::Caption, "This effect has nothing to adjust.", color::text_3); break;
    }
    ImGui::PopID();
}

void body_effect_rows(Rows& r) {
    const BodyFXInfo* info = body_fx_find_info(r.c.body_fx_type);
    if (!info || r.c.body_fx_type == BodyFXType::RemoveBackground) return;
    ImGui::PushID((int)r.c.body_fx_type);
    r.value_pct("Amount", &r.c.body_fx_amount);
    for (int i = 0; i < info->n_params && i < 4; ++i) {
        const BodyFXParamDef& p = info->params[i];
        const bool part = p.max_val <= 1.f;
        r.value_def(p.title, &r.c.body_fx_params[i], part ? p.min_val * 100.f : p.min_val, part ? p.max_val * 100.f : p.max_val, p.default_val,
                    part ? (p.max_val < 0.2f ? "%.1f%%" : "%.0f%%") : p.max_val > 30.f ? "%.0f" : "%.1f", part ? 100.f : 1.f);
    }
    ImGui::PopID();
}

// ── Sections under the parameters ────────────────────────────────────────────

void effect_target_section(Rows& r) {
    const int host = fx_clip_is_glass(r.s, r.ti, r.c) ? fx_glass_host_index(r.s, r.ti, r.c) : -1;
    if (host < 0 || !section("The clip under it", false)) return;
    Rows h{r.s, r.s.tracks[(size_t)r.ti].clips[(size_t)host], r.ti, host};
    ImGui::PushID("host");
    h.key("rotation", "Rotation", &h.c.rotation, -180.f, 180.f, "%.1f°");
    if (button("Turn a quarter", {.icon = ico::arrow_clockwise})) {
        h.c.rotation = std::fmod(h.c.rotation + 90.f + 180.f, 360.f) - 180.f;
        h.c.ktracks.erase("rotation");
        history_push(r.s, "Turn a quarter");
    }
    ImGui::SameLine(0.f, space::s);
    if (button("Select it", {.kind = Kind::Ghost})) {
        r.s.selected_clip = host;
        r.s.clip_selection.clear();
    }
    ImGui::PopID();
}

void beat_source_section(Rows& r) {
    if (!section("Beat", false)) return;
    AppState& s = r.s;
    Clip& c = r.c;
    struct Source { int track, clip; std::string label; };
    std::vector<Source> list{{-1, -1, "Nothing"}};
    for (int t = 0; t < (int)s.tracks.size(); ++t)
        for (int k = 0; k < (int)s.tracks[(size_t)t].clips.size(); ++k) {
            const Clip& o = s.tracks[(size_t)t].clips[(size_t)k];
            if (o.clip_type != ClipType::Audio && o.clip_type != ClipType::Record && o.clip_type != ClipType::VideoRecord &&
                (o.clip_type != ClipType::Video || is_image_path(o.text))) continue;
            std::string name = o.source_id.empty() ? clip_type_name(o.clip_type) : std::filesystem::path(o.source_id).filename().string();
            char note[48];
            if (!o.beats.empty()) snprintf(note, sizeof note, "  %.0f beats a minute", o.beat_bpm);
            else snprintf(note, sizeof note, "%s", o.beats_analyzing ? "  finding the beats" : "  no beats found yet");
            list.push_back({t, k, name + note});
        }
    size_t cur = 0;
    for (size_t i = 1; i < list.size(); ++i) if (list[i].track == c.beat_src_track && list[i].clip == c.beat_src_clip) cur = i;
    prop_label("Follows", "The metronome beside a value makes it jump on the beats of this clip");
    if (begin_select("##source", list[cur].label.c_str())) {
        for (size_t i = 0; i < list.size(); ++i) {
            ImGui::PushID((int)i);
            if (option(list[i].label.c_str(), i == cur) && i != cur) {
                c.beat_src_track = list[i].track;
                c.beat_src_clip = list[i].clip;
                history_push(s, "Choose the beat");
            }
            ImGui::PopID();
        }
        end_select();
    }
    if (c.beat_src_track >= 0) r.value("Fades in", &c.beat_decay, 0.02f, 1.f, "%.2f s", 1.f, "How long each jump takes to settle");
    else text_wrapped(Text::Caption, "Choose a song, then press the metronome beside a value to make it move with the music.", color::text_3);
}

static void save_filter(Rows& r) {
    static char s_name[64] = {};
    static bool s_naming = false;
    if (!s_naming) {
        if (button("Save as a filter", {.icon = ico::bookmark_simple, .width = -1.f, .tip = "Keeps these settings in the filter library, for every project"})) {
            s_naming = true;
            s_name[0] = '\0';
        }
        return;
    }
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - 64.f - metric::row - 2.f * space::xs);
    if (ImGui::IsWindowFocused() && !ImGui::IsAnyItemActive() && !s_name[0]) ImGui::SetKeyboardFocusHere();
    const bool enter = input_text_hint("##name", "Name", s_name, sizeof s_name, ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine(0.f, space::xs);
    const bool save = button("Save", {.kind = Kind::Primary, .width = 64.f, .disabled = !s_name[0]});
    ImGui::SameLine(0.f, space::xs);
    if (icon_button("cancel", ico::x, "Cancel")) s_naming = false;
    if ((save || enter) && s_name[0]) {
        r.s.user_presets.insert(r.s.user_presets.begin(), preset_from_clip(r.c, s_name));
        presets_save_user(r.s.user_presets);
        toast(Note::Ok, std::string(s_name) + " is in your filters");
        s_naming = false;
    }
}

void panel_fx_clip(AppState& s, float) {
    if (inspector_is_multi(s)) { inspector_multi(s); return; }
    if (!selected_clip(s) || !inspector_header(s) || !selected_clip(s)) return;
    Rows r{s, *selected_clip(s), s.selected_track, s.selected_clip};
    const bool filter = r.c.fx_type == FXType::Grade || r.c.fx_type == FXType::Blur || r.c.fx_type == FXType::Vignette;
    text_wrapped(Text::Caption, fx_clip_is_glass(s, r.ti, r.c) ? "Changes only the clip under it" : "Changes everything on the tracks below", color::text_3);
    effect_rows(r);
    gap(space::xs);
    if (filter) save_filter(r);
    section_custom_effect(r);
    if (!filter) beat_source_section(r);
    effect_target_section(r);
}

// ── Backdrop ─────────────────────────────────────────────────────────────────

void panel_background(AppState& s, float) {
    if (inspector_is_multi(s)) { inspector_multi(s); return; }
    if (!selected_clip(s) || !inspector_header(s) || !selected_clip(s)) return;
    Rows r{s, *selected_clip(s), s.selected_track, s.selected_clip};
    Clip& c = r.c;
    const BgPreset* p = c.text.empty() ? nullptr : bg_preset_by_id(c.text.c_str());
    if (p) {
        float* slots[] = {c.bg_c1, c.bg_c2, c.bg_c3};
        static constexpr const char* kNames[] = {"Color 1", "Color 2", "Color 3"};
        const float* defs[] = {p->dc1, p->dc2, p->dc3};
        for (int i = 0; i < p->n_colors; ++i) {
            ColorEvent e = color_field(p->n_colors == 1 ? "Color" : kNames[i], slots[i], {.def = defs[i]});
            if (e.committed) history_push(s, "Edit backdrop color");
        }
        if (p->n_colors && palette_button("backdrop", std::span<float* const>(slots, (size_t)p->n_colors), std::span<const char* const>(kNames, (size_t)p->n_colors)))
            history_push(s, "Backdrop palette");
        // A plain color does not move.
        if (c.text != "solid") {
            r.value_def("Speed", &c.bg_speed, 0.1f, 4.f, 1.f, "%.1f×");
            r.value_pct("Intensity", &c.bg_intensity);
        }
    } else notice(Note::Info, "Pick a backdrop in the library to fill this clip.");
    r.key_pct("opacity", "Opacity", &c.opacity);
    gap(space::xs);
    if (section("Position", false)) r.transform();
    section_stretch(r);
    section_fade(r);
}

// ── Effect chains ────────────────────────────────────────────────────────────

static Clip* chain_at(AppState& s, int ti, int ci, ClipType kind) {
    if (ti < 0 || ti >= (int)s.tracks.size() || ci < 0 || ci >= (int)s.tracks[(size_t)ti].clips.size()) return nullptr;
    Clip& c = s.tracks[(size_t)ti].clips[(size_t)ci];
    return c.clip_type == kind ? &c : nullptr;
}

static const char* chain_name(const Clip& e) {
    if (e.clip_type != ClipType::BodyFX) return fx_type_display(e.fx_type);
    const BodyFXInfo* i = body_fx_find_info(e.body_fx_type);
    return i ? i->title : "Body effect";
}

// When an effect runs inside its chain: a bar with a handle at each end.
static bool time_bar(Clip& e, float length, bool sel, float w, float h) {
    static int s_edge = 0;                      // 1 = start, 2 = end
    static bool s_moved = false;
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("##time", {w, h});
    const float end = e.rel_end <= 0.f ? length : e.rel_end;    // 0 = to the end
    float x0 = p.x + e.rel_start / length * w, x1 = p.x + end / length * w;
    const float mx = ImGui::GetIO().MousePos.x;
    if (ImGui::IsItemActivated()) {
        const float a = std::fabs(mx - x0), b = std::fabs(mx - x1);
        s_edge = std::min(a, b) > 10.f ? 0 : a < b ? 1 : 2;
        s_moved = false;
    }
    if (ImGui::IsItemActive() && s_edge && ImGui::IsMouseDragging(0)) {
        const float t = (mx - p.x) / w * length;
        if (s_edge == 1) e.rel_start = std::clamp(t, 0.f, std::max(0.f, end - 0.1f));
        else e.rel_end = t >= length * 0.97f ? 0.f : std::clamp(t, e.rel_start + 0.1f, length);
        s_moved = true;
    }
    const bool done = ImGui::IsItemDeactivated() && s_moved;
    const bool near_edge = ImGui::IsItemHovered() && std::min(std::fabs(mx - x0), std::fabs(mx - x1)) <= 10.f;
    if (ImGui::IsItemDeactivated()) s_edge = 0;
    x0 = p.x + e.rel_start / length * w;
    x1 = p.x + (e.rel_end <= 0.f ? length : e.rel_end) / length * w;
    const float cy = p.y + h * 0.5f;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled({p.x, cy - 3.f}, {p.x + w, cy + 3.f}, color::raised, 3.f);
    dl->AddRectFilled({x0, cy - 3.f}, {x1, cy + 3.f}, sel ? color::accent : color::text_3, 3.f);
    if (near_edge || (ImGui::IsItemActive() && s_edge)) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
        for (float x : {x0, x1}) dl->AddRectFilled({x - 1.5f, cy - 6.f}, {x + 1.5f, cy + 6.f}, color::text, 1.5f);
    }
    char t[64];
    snprintf(t, sizeof t, "Runs from %.1f s to %.1f s. Drag an end to change it.", e.rel_start, e.rel_end <= 0.f ? length : e.rel_end);
    tip(t);
    return done;
}

// The list of a chain with everything that can be done to it. Actions are
// collected while the rows draw and applied after the loop.
static void chain_list(AppState& s, Clip& chain, bool with_time) {
    const int n = (int)chain.fx_chain.size();
    int up = -1, down = -1, remove = -1, copy_after = -1, paste = -1;
    const float length = std::max(0.01f, chain.end - chain.start), w = ImGui::GetContentRegionAvail().x, buttons = 72.f;
    const float name_w = with_time ? std::floor((w - buttons) * 0.55f) : w - buttons - space::s;
    ImGui::PushStyleVarY(ImGuiStyleVar_ItemSpacing, 2.f);
    for (int i = 0; i < n; ++i) {
        Clip& e = chain.fx_chain[(size_t)i];
        const bool sel = chain.fx_chain_selected == i;
        ImGui::PushID(i);
        if (ImGui::InvisibleButton("##row", {name_w, metric::row})) chain.fx_chain_selected = i;
        const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        if (sel || ImGui::IsItemHovered()) dl->AddRectFilled(a, {a.x + w, b.y}, sel ? color::accent_soft : color::hover, radius::s);
        if (draw_text(dl, Text::Label, {a.x + 8.f, a.y}, {b.x - 6.f, b.y}, sel ? color::text : color::text_2, chain_name(e))) tip(chain_name(e));
        if (menu_context("##menu")) {
            if (menu_item(ico::copy_simple, "Duplicate")) copy_after = i;
            if (menu_item(ico::copy, "Copy")) fx_clip_copy(e, chain.clip_type != ClipType::MultiFX);
            if (menu_item(ico::clipboard, "Paste after", nullptr, fx_clip_can_paste(chain))) paste = i;
            menu_line();
            if (menu_item(ico::trash, "Remove", nullptr, true, false, true)) remove = i;
            menu_end();
        }
        if (with_time) {
            ImGui::SameLine(0.f, 0.f);
            if (time_bar(e, length, sel, w - buttons - name_w - space::s, metric::row)) history_push(s, "Effect timing");
        }
        ImGui::SetCursorScreenPos({a.x + w - buttons, a.y + 2.f});
        const IconButtonOpts small{.size = 24.f, .icon_size = 14.f};
        auto btn = [&](const char* id, Icon ic, const char* t, bool off) { IconButtonOpts o = small; o.disabled = off; const bool hit = icon_button(id, ic, t, o); ImGui::SameLine(0.f, 0.f); return hit; };
        if (btn("up", ico::caret_up, "Apply earlier", i == 0)) up = i;
        if (btn("down", ico::caret_down, "Apply later", i + 1 == n)) down = i;
        if (btn("remove", ico::x, "Remove", false)) remove = i;
        ImGui::NewLine();
        ImGui::SetCursorScreenPos({a.x, b.y + 2.f});
        ImGui::PopID();
    }
    ImGui::Dummy({0.f, 0.f});
    ImGui::PopStyleVar();

    if (const int from = std::max(up, down); from >= 0) {
        const int to = up >= 0 ? from - 1 : from + 1;
        std::swap(chain.fx_chain[(size_t)from], chain.fx_chain[(size_t)to]);
        if (chain.fx_chain_selected == from) chain.fx_chain_selected = to;
        else if (chain.fx_chain_selected == to) chain.fx_chain_selected = from;
        history_push(s, "Reorder effects");
    }
    if (remove >= 0) fx_chain_delete(s, chain, remove);
    if (copy_after >= 0) fx_chain_duplicate(s, chain, copy_after);
    if (paste >= 0) fx_chain_paste(s, chain, paste);
}

static void chain_add(AppState& s, Clip& chain, Clip e, const char* name) {
    chain.fx_chain.push_back(std::move(e));
    chain.fx_chain_selected = (int)chain.fx_chain.size() - 1;
    history_push(s, std::string("Add ") + name);
}

static void chain_paste_button(AppState& s, Clip& chain) {
    if (!fx_clip_can_paste(chain)) return;
    ImGui::SameLine(0.f, space::xs);
    if (icon_button("paste", ico::clipboard, "Paste the copied effect")) fx_chain_paste(s, chain, (int)chain.fx_chain.size() - 1);
}

// Searchable list of every picture and body effect.
static void add_picture_effect(AppState& s, Clip& chain) {
    static std::string s_query;
    static bool s_focus = false;
    const bool paste = fx_clip_can_paste(chain);
    if (button("Add effect", {.icon = ico::plus, .width = paste ? ImGui::GetContentRegionAvail().x - metric::row - space::xs : -1.f})) {
        s_query.clear();
        s_focus = true;
        ImGui::OpenPopup("add");
    }
    chain_paste_button(s, chain);
    ImGui::SetNextWindowSize({280.f, 420.f});
    if (!menu_begin("add")) return;
    search("q", &s_query, "Search effects", 0.f, s_focus);
    s_focus = false;
    ImGui::BeginChild("list", {0.f, 0.f});
    bool any = false;
    for (const char* cat : fx_categories()) {
        bool head = false;
        for (const FxInfo& x : fx_catalog()) {
            if (std::strcmp(x.category, cat) || !lib_search_match(s_query, x.name, x.tagline)) continue;
            if (!head) group_label(cat);
            head = any = true;
            if (option(x.name, false)) {
                Clip e;
                e.clip_type = ClipType::Effect;
                e.fx_type = x.type;
                e.fx_color_on = x.type == FXType::Grade;
                if (x.type == FXType::Blur) { e.fx_blur_on = true; e.fx_blur = 4.f; }
                if (x.type == FXType::Vignette) { e.fx_vignette_on = true; e.fx_vignette = 0.5f; }
                chain_add(s, chain, std::move(e), x.name);
            }
            tip(x.tagline);
        }
    }
    bool head = false;
    for (int i = 0; i < body_fx_info_count(); ++i) {
        const BodyFXInfo& x = body_fx_info_list()[i];
        if (!lib_search_match(s_query, x.title, x.tagline)) continue;
        if (!head) group_label("On the person");
        head = any = true;
        ImGui::PushID(i);
        if (option(x.title, false)) {
            Clip e;
            e.clip_type = ClipType::BodyFX;
            e.body_fx_type = x.type;
            for (int k = 0; k < 4; ++k) e.body_fx_params[k] = k < x.n_params ? x.params[k].default_val : 0.5f;
            chain_add(s, chain, std::move(e), x.title);
        }
        tip(x.tagline);
        ImGui::PopID();
    }
    if (!any) empty_state(ico::magnifying_glass, "Nothing found", "Try another word.");
    ImGui::EndChild();
    menu_end();
}

void panel_multifx_for(AppState& s, float, int ti, int ci) {
    Clip* chain = chain_at(s, ti, ci, ClipType::MultiFX);
    if (!chain) return;
    add_picture_effect(s, *chain);
    chain_list(s, *chain, true);
    if (chain->fx_chain.empty()) { empty_state(ico::sparkle, "No effects yet", "Add one above, or drag one here from the library onto the timeline."); return; }
    // Chains built by an agent or loaded from a file have nothing selected.
    if (chain->fx_chain_selected < 0 || chain->fx_chain_selected >= (int)chain->fx_chain.size()) chain->fx_chain_selected = 0;
    const int i = chain->fx_chain_selected;
    Rows r{s, chain->fx_chain[(size_t)i], ti, ci, i};
    gap(space::xs);
    divider();
    text(Text::Strong, chain_name(r.c));
    if (r.c.clip_type == ClipType::BodyFX) {
        body_effect_rows(r);
        const int host = fx_glass_host_index(s, ti, *chain);
        if (host >= 0 && s.tracks[(size_t)ti].clips[(size_t)host].bg_remove_status != BgRemoveStatus::Ready) {
            notice(Note::Info, "This effect shows once the person has been found.");
            background_tool(s, ti, host);
        }
    } else effect_rows(r);
    gap(space::xs);
    Rows whole{s, *chain, ti, ci};
    beat_source_section(whole);
    effect_target_section(whole);
}

void panel_multifx(AppState& s, float w) {
    if (inspector_is_multi(s)) { inspector_multi(s); return; }
    if (!selected_clip(s) || !inspector_header(s) || !selected_clip(s)) return;
    text_wrapped(Text::Caption, fx_clip_is_glass(s, s.selected_track, *selected_clip(s)) ? "Changes only the clip under it" : "Changes everything on the tracks below", color::text_3);
    panel_multifx_for(s, w, s.selected_track, s.selected_clip);
}

// ── Audio chains ─────────────────────────────────────────────────────────────

void audio_chain_editor(Rows& r) {
    AppState& s = r.s;
    Clip& chain = r.c;
    const bool bus = chain.clip_type == ClipType::Bus, paste = fx_clip_can_paste(chain);
    if (button("Add effect", {.icon = ico::plus, .width = paste ? ImGui::GetContentRegionAvail().x - metric::row - space::xs : -1.f})) ImGui::OpenPopup("add");
    chain_paste_button(s, chain);
    if (menu_begin("add")) {
        for (const FxInfo& x : audio_fx_catalog()) {
            // Another voice is made from a file, a bus only has live sound.
            if (bus && x.type == FXType::AudioVoiceConvert) continue;
            if (menu_item(ico::plus, x.name)) {
                Clip e;
                e.clip_type = ClipType::Effect;
                e.fx_type = x.type;
                audio_effect_enable(e);
                chain_add(s, chain, std::move(e), x.name);
            }
            tip(x.tagline);
        }
        menu_end();
    }
    chain_list(s, chain, false);
    if (chain.fx_chain.empty()) { text_wrapped(Text::Caption, "No effects yet.", color::text_3); return; }
    if (chain.fx_chain_selected < 0 || chain.fx_chain_selected >= (int)chain.fx_chain.size()) chain.fx_chain_selected = 0;
    const int i = chain.fx_chain_selected;
    Rows e{s, chain.fx_chain[(size_t)i], r.ti, r.ci, i};
    gap(space::xs);
    divider();
    text(Text::Strong, chain_name(e.c));
    audio_effect_rows(e, chain.start, chain.end);
}

void panel_audio_multifx_for(AppState& s, float, int ti, int ci) {
    Clip* chain = chain_at(s, ti, ci, ClipType::AudioMultiFX);
    if (!chain) return;
    Rows r{s, *chain, ti, ci};
    audio_chain_editor(r);
}

void panel_audio_multifx(AppState& s, float w) {
    if (inspector_is_multi(s)) { inspector_multi(s); return; }
    if (!selected_clip(s) || !inspector_header(s)) return;
    panel_audio_multifx_for(s, w, s.selected_track, s.selected_clip);
}

void panel_audio_fx_clip(AppState& s, float) {
    if (inspector_is_multi(s)) { inspector_multi(s); return; }
    if (!selected_clip(s) || !inspector_header(s) || !selected_clip(s)) return;
    Rows r{s, *selected_clip(s), s.selected_track, s.selected_clip};
    audio_effect_rows(r, r.c.start, r.c.end);
}

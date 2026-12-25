#include "studio_types.h"
#include "studio_shared.h"
#include "panel_fx.h"
#include "timeline.h"   // timeline_couple_fx_brick — click-to-weld body FX
#include "app.h"
#include "body_fx.h"
#include "bg_remove.h"
#include "runtime_fx.h"
#include "video.h"
#include "history.h"
#include "filepicker.h"
#include "audio_fx.h"
#include "hf_api.h"
#include "vc_job.h"
#include "bg_presets.h"
#include "fx_catalog.h"
#include "kit/kit.h"
#include "presets.h"
#include "globals.h"
#include "fx_shader.h"   // scene_result() for the hover-preview source
#include <imgui.h>
#include <imgui_internal.h>
#include <filesystem>
#include <map>
#include <cstdio>
#include <cstring>

namespace fs = std::filesystem;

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



// An effect parameter that can follow the beat instead of a fixed or keyframed
// value. While it does, the row sets how strongly it pulses.
static void beat_slider(AppState& state, Clip& clip, int ti, int ci, const char* prop, const char* label,
                        float* v, float* beat, float lo, float hi, const char* fmt) {
    const bool on = *beat > 0.001f;
    const float x = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - kit::metric::row_small, y = ImGui::GetCursorPosY();
    kit::next_prop_inset(kit::metric::row_small + 2.f);
    if (on) {
        kit::PropEvent e = kit::prop(label, beat, {.min = 0.01f, .max = 1.f, .def = 0.5f, .fmt = "beat %.2f", .id = prop});
        if (e.committed) history_push(state, std::string("Beat strength: ") + label);
    } else kf_slider(state, clip, ti, ci, prop, label, v, lo, hi, fmt);
    const float next = ImGui::GetCursorPosY();
    ImGui::SetCursorPos({x, y + 2.f});
    ImGui::PushID(prop);
    if (kit::icon_button("beat", ico::metronome, on ? "Stop following the beat" : "Follow the beat",
                         {.size = kit::metric::row_small, .icon_size = 15.f, .selected = on})) {
        *beat = on ? 0.f : 0.5f;
        history_push(state, std::string(on ? "Beat off: " : "Beat on: ") + label);
    }
    ImGui::PopID();
    ImGui::SetCursorPosY(next);
}

void panel_adjustment(AppState& state, float w) {
    if (state.selected_track < 0 || state.selected_track >= (int)state.tracks.size()) return;
    Track& track = state.tracks[state.selected_track];
    if (state.selected_clip < 0 || state.selected_clip >= (int)track.clips.size()) return;
    Clip& clip = track.clips[state.selected_clip];

    kit::gap(8.f);

    bool is_glass = fx_clip_is_glass(state, state.selected_track, clip);
    ImGui::TextUnformatted("Adjustment");
    ImGui::SameLine(0.f, 8.f);
    kit::text(kit::Text::Caption, is_glass ? "GLASS" : "GLOBAL", is_glass
        ? kit::color::accent : kit::color::accent);

    char info[128];
    snprintf(info, sizeof(info), "%s  ·  %.2fs – %.2fs  ·  %s",
        track.name.c_str(), clip.start, clip.end,
        is_glass ? "clip-specific pre-composite" : "post-composite all tracks below");
    kit::text_wrapped(kit::Text::Caption, info, kit::color::text_2);
    kit::gap(4.f); kit::divider(0.f, 0.f); kit::gap(8.f);


    auto fx_reset_btn = [&](const char* id, float* v, float def) {
        ImGui::SameLine(0.f, 6.f);
        char lbl[16]; snprintf(lbl, sizeof(lbl), "R##%s", id);
        if (kit::button(lbl)) { *v = def; history_push(state, "Effect: reset"); }
    };

    bool show_color    = (clip.fx_type == FXType::Grade);
    bool show_blur     = (clip.fx_type == FXType::Blur);
    bool show_vignette = (clip.fx_type == FXType::Vignette);

    // ── Color Grade ───────────────────────────────────────────────────────────
    if (show_color) {
        bool cg = clip.fx_color_on;
        if (kit::checkbox("Color Grade##fx", &cg)) {
            clip.fx_color_on = cg;
            history_push(state, "Effect: color grade");
        }
        if (clip.fx_color_on) {
            kit::gap(4.f);
            int kti = state.selected_track, kci = state.selected_clip;
            kf_slider(state, clip, kti, kci, "fx_brightness", "Brightness", &clip.fx_brightness, -1.f, 1.f, "%.2f");
            fx_reset_btn("br", &clip.fx_brightness, 0.f);
            kf_slider(state, clip, kti, kci, "fx_contrast", "Contrast", &clip.fx_contrast, 0.5f, 2.f, "%.2f");
            fx_reset_btn("co", &clip.fx_contrast, 1.f);
            kf_slider(state, clip, kti, kci, "fx_saturation", "Saturation", &clip.fx_saturation, 0.f, 2.f, "%.2f");
            fx_reset_btn("sa", &clip.fx_saturation, 1.f);
            kf_slider(state, clip, kti, kci, "fx_hue", "Hue", &clip.fx_hue, -180.f, 180.f, "%.0f\xc2\xb0");
            fx_reset_btn("hu", &clip.fx_hue, 0.f);
            kit::gap(4.f);
        }
        kit::gap(4.f); kit::divider(0.f, 0.f); kit::gap(4.f);
    }

    // ── Blur ──────────────────────────────────────────────────────────────────
    if (show_blur) {
        bool bl = clip.fx_blur_on;
        if (kit::checkbox("Blur##fx", &bl)) {
            clip.fx_blur_on = bl;
            history_push(state, "Effect: blur");
        }
        if (clip.fx_blur_on) {
            kit::gap(4.f);
            kf_slider(state, clip, state.selected_track, state.selected_clip, "fx_blur", "Radius", &clip.fx_blur, 0.f, 20.f, "%.1f px");
            fx_reset_btn("bl", &clip.fx_blur, 0.f);
            kit::text(kit::Text::Caption, "Live preview shows badge — rendered on export", kit::color::text_3);
            kit::gap(4.f);
        }
        kit::gap(4.f); kit::divider(0.f, 0.f); kit::gap(4.f);
    }

    // ── Vignette ──────────────────────────────────────────────────────────────
    if (show_vignette) {
        bool vi = clip.fx_vignette_on;
        if (kit::checkbox("Vignette##fx", &vi)) {
            clip.fx_vignette_on = vi;
            history_push(state, "Effect: vignette");
        }
        if (clip.fx_vignette_on) {
            kit::gap(4.f);
            kf_slider(state, clip, state.selected_track, state.selected_clip, "fx_vignette", "Strength", &clip.fx_vignette, 0.f, 1.f, "%.2f");
            fx_reset_btn("vi", &clip.fx_vignette, 0.f);
            kit::gap(4.f);
        }
    }

    kit::gap(4.f); kit::divider(0.f, 0.f); kit::gap(4.f);

    // ── Text Overrides ────────────────────────────────────────────────────────
    bool tx = clip.fx_text_on;
    if (kit::checkbox("Text Overrides##fx", &tx)) {
        clip.fx_text_on = tx;
        history_push(state, "Effect: text overrides");
    }
    if (clip.fx_text_on) {
        kit::gap(4.f);
        int kti = state.selected_track, kci = state.selected_clip;
        kf_slider(state, clip, kti, kci, "fx_opacity_mul", "Opacity mul", &clip.fx_opacity_mul, 0.f, 1.f, "%.2f");
        fx_reset_btn("op", &clip.fx_opacity_mul, 1.f);
        kf_slider(state, clip, kti, kci, "fx_scale_mul", "Scale mul", &clip.fx_scale_mul, 0.5f, 2.f, "%.2f");
        fx_reset_btn("sc", &clip.fx_scale_mul, 1.f);
        kit::gap(4.f);
    }


    kit::gap(8.f); kit::divider(0.f, 0.f); kit::gap(6.f);
    kit::text_wrapped(kit::Text::Caption, "Adjustments stack — multiple Adjustment clips at the same time compound (brightness adds, contrast/saturation multiply, blur adds).", kit::color::text_3);

    kit::gap(12.f); kit::divider(0.f, 0.f); kit::gap(8.f);

    // ── Save as Preset ────────────────────────────────────────────────────────
    static char s_preset_name[64] = {};
    static bool s_naming = false;
    if (!s_naming) {
        if (kit::button("Save as new preset")) {
            s_naming = true;
            s_preset_name[0] = '\0';
        }
    } else {
        ImGui::SetNextItemWidth(w - 80.f);
        bool enter = kit::input_text("##pname", s_preset_name, sizeof(s_preset_name), ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::SameLine();
        if (kit::button("Save", {.kind = kit::Kind::Primary}) || enter) {
            if (s_preset_name[0] != '\0') {
                state.user_presets.insert(state.user_presets.begin(), preset_from_clip(clip, s_preset_name));
                presets_save_user(state.user_presets);
            }
            s_naming = false;
        }
        ImGui::SameLine();
        if (kit::button("X")) s_naming = false;
    }

    // ── Runtime FX controls ───────────────────────────────────────────────────
    if (!clip.runtime_fx_id.empty()) {
        kit::gap(4.f); kit::divider(0.f, 0.f); kit::gap(4.f);
        const RuntimeFXDef* rdef = runtime_fx_find(clip.runtime_fx_id);
        if (rdef) {
            ImGui::PushStyleColor(ImGuiCol_Text, kit::color::text_2);
            ImGui::Text("Custom FX: %s", rdef->name.c_str());
            ImGui::PopStyleColor();
            kit::gap(4.f);

            clip.runtime_fx_params.resize(rdef->params.size());
            float sw = w - 72.f;

            for (int pi = 0; pi < (int)rdef->params.size(); ++pi) {
                const RuntimeFXParam& p = rdef->params[pi];
                ImGui::PushID(30000 + pi);
                ImGui::SetNextItemWidth(sw);
                kit::slider(p.label.c_str(), &clip.runtime_fx_params[pi], p.min_val, p.max_val, "%.3f");
                if (ImGui::IsItemDeactivatedAfterEdit()) history_push(state, "Runtime FX: " + p.label);
                ui_slider_home(state, &clip.runtime_fx_params[pi], p.default_val, p.label.c_str());
                ImGui::SameLine(0.f, 6.f);
                char rl[24]; snprintf(rl, sizeof(rl), "R##rfx%d", pi);
                if (kit::button(rl)) {
                    clip.runtime_fx_params[pi] = p.default_val;
                    history_push(state, "Runtime FX: reset " + p.label);
                }
                ImGui::PopID();
            }

            ImGui::SetNextItemWidth(sw);
            kit::slider("Amount##rfx", &clip.runtime_fx_amount, 0.f, 1.f, "%.2f");
            if (ImGui::IsItemDeactivatedAfterEdit()) history_push(state, "Runtime FX: amount");
            ui_slider_home(state, &clip.runtime_fx_amount, 1.f, "Runtime FX amount");

            kit::gap(4.f);
            if (kit::button("Remove custom FX")) {
                clip.runtime_fx_id.clear();
                clip.runtime_fx_params.clear();
                clip.runtime_fx_amount = 1.f;
                history_push(state, "Remove custom FX");
            }
        } else {
            ImGui::PushStyleColor(ImGuiCol_Text, kit::color::danger);
            ImGui::Text("Custom FX '%s' not found", clip.runtime_fx_id.c_str());
            ImGui::PopStyleColor();
        }
    }

    kit::gap(4.f);
    if (kit::button("Delete clip")) {
        track.clips.erase(track.clips.begin() + state.selected_clip);
        state.selected_clip = -1;
        history_push(state, "Delete effect clip");
    }
}


// ── Right panel: Background ───────────────────────────────────────────────────

void panel_background(AppState& state, float w) {
    kit::gap(8.f);

    // Resolve the selected Background clip (may be null if panel opened from BG tab without selection)
    Clip* bgclip = nullptr;
    if (state.selected_track >= 0 && state.selected_track < (int)state.tracks.size() &&
        state.selected_clip  >= 0 && state.selected_clip  < (int)state.tracks[state.selected_track].clips.size()) {
        Clip& c = state.tracks[state.selected_track].clips[state.selected_clip];
        if (c.clip_type == ClipType::Background) bgclip = &c;
    }

    // ── Per-clip controls (only when a bg clip is selected) ───────────────────
    if (bgclip) {
        kit::text(kit::Text::Caption, "PRESET", kit::color::text_2);
        kit::gap(4.f);

        // Solid fill has no animation — speed/intensity would be dead sliders.
        if (bgclip->text != "solid") {
            ImGui::SetNextItemWidth(w);
            kit::slider("##bg_speed", &bgclip->bg_speed, 0.1f, 4.f, "Speed %.1fx");
            if (ImGui::IsItemDeactivatedAfterEdit()) history_push(state, "BG speed");
            ui_slider_home(state, &bgclip->bg_speed,
                           struct_field_default(*bgclip, &bgclip->bg_speed), "BG speed");
            ImGui::SetNextItemWidth(w);
            {
                float pct = bgclip->bg_intensity * 100.f;
                if (kit::slider("##bg_int", &pct, 0.f, 100.f, "Intensity %.0f%%"))
                    bgclip->bg_intensity = pct / 100.f;
                if (ImGui::IsItemDeactivatedAfterEdit()) history_push(state, "BG intensity");
                if (ui_slider_home(state, &pct,
                        struct_field_default(*bgclip, &bgclip->bg_intensity) * 100.f,
                        "BG intensity"))
                    bgclip->bg_intensity = pct / 100.f;
            }
        }
        kit::gap(4.f);

        const BgPreset* active_pr = bgclip->text.empty() ? nullptr
                                    : bg_preset_by_id(bgclip->text.c_str());
        if (active_pr && active_pr->n_colors >= 1) {
            const int nc = active_pr->n_colors;
            float* cslots[3] = { bgclip->bg_c1, bgclip->bg_c2, bgclip->bg_c3 };
            // Which colour is selected — clicking a palette swatch lands here, and
            // the picker circle edits it. Shared with palette_widget via &focus.
            static int s_bg_focus = 0;
            if (s_bg_focus >= nc) s_bg_focus = 0;

            ImGui::TextUnformatted("Colors");
            ImGui::SameLine(0.f, 8.f);
            ImDrawList* cdl = ImGui::GetWindowDrawList();
            const float sq = ImGui::GetFrameHeight();

            // Selectable swatches — a click selects the slot (boxed when chosen),
            // it does NOT open a picker.
            for (int s = 0; s < nc; ++s) {
                ImGui::PushID(s);
                ImVec2 sp = ImGui::GetCursorScreenPos();
                ImGui::InvisibleButton("##bgcsel", {sq, sq});
                if (ImGui::IsItemClicked()) s_bg_focus = s;
                ImU32 col = IM_COL32((int)(cslots[s][0]*255),(int)(cslots[s][1]*255),
                                     (int)(cslots[s][2]*255),255);
                cdl->AddRectFilled(sp, {sp.x+sq, sp.y+sq}, col, 3.f);
                bool sel = (s_bg_focus == s);
                cdl->AddRect(sp, {sp.x+sq, sp.y+sq},
                             sel ? kit::hex(0xFFFFFF) : kit::fade(kit::color::active, 0.78f),
                             3.f, 0, sel ? 2.f : 1.f);
                ImGui::PopID();
                ImGui::SameLine(0.f, 4.f);
            }

            // Colourful picker circle (to the right) — shows the selected colour
            // and opens a colour picker for it.
            ImGui::SameLine(0.f, 8.f);
            {
                ImVec2 pp = ImGui::GetCursorScreenPos();
                float r = sq * 0.5f;
                ImGui::InvisibleButton("##bgpick", {sq, sq});
                bool hov = ImGui::IsItemHovered();
                if (ImGui::IsItemClicked()) ImGui::OpenPopup("##bgpickpop");
                ImU32 col = IM_COL32((int)(cslots[s_bg_focus][0]*255),
                                     (int)(cslots[s_bg_focus][1]*255),
                                     (int)(cslots[s_bg_focus][2]*255),255);
                cdl->AddCircleFilled({pp.x+r, pp.y+r}, r-1.f, col);
                cdl->AddCircle({pp.x+r, pp.y+r}, r-1.f,
                               hov ? kit::hex(0xFFFFFF) : kit::fade(kit::color::text_2, 0.82f), 0, 1.5f);
                if (hov) ImGui::SetTooltip("Edit colour");
                if (ImGui::BeginPopup("##bgpickpop")) {
                    if (ImGui::ColorPicker4("##bgpicker", cslots[s_bg_focus],
                            ImGuiColorEditFlags_NoSidePreview | ImGuiColorEditFlags_NoAlpha))
                        history_push(state, "BG color");
                    ImGui::EndPopup();
                }
            }
            ImGui::NewLine();
            kit::gap(4.f);

            // Palette shares the selected slot (no separate "Apply to" chips).
            {
                float* bg_slots[3] = { bgclip->bg_c1, bgclip->bg_c2, bgclip->bg_c3 };
                palette_widget("##pal_bg", bg_slots, nc, true, &s_bg_focus);
            }
            kit::gap(4.f);
        }
    }
}

// ── Right panel: Creative FX library ─────────────────────────────────────────


// ── Audio FX brick catalogue ──────────────────────────────────────────────────

// ── Voice model data (used by panel_audio_fx_clip's VC inspector) ────────────

struct PinnedVoice { const char* label; const char* repo; const char* file; };
static const PinnedVoice k_pinned[] = {
    { "Drake",        "binant/Drake_RVC",                                        "model.pth"       },
    { "Travis Scott", "binant/Travis_Scott_-_RVC_-_1000_Epoch_48k",              "model.pth"       },
    { "The Weeknd",   "binant/The_Weeknd__RVC__1000_Epochs",                     "model.pth"       },
    { "Playboi Carti","Shadow-AI/Playboi_Carti_Deep_Voice_300_Epochs_RVC_V2",    "PBCDeepVoice.zip"},
};

static std::map<std::string, HFDownload> s_dl;

static std::string dl_key(const std::string& repo, const std::string& file) {
    return repo + "::" + file;
}

// ── Right panel: Creative FX clip controls ────────────────────────────────────

// Full per-FX settings: params + presets + the voice-convert model picker and
// conversion controls. SHARED by the standalone audio-FX brick panel and the
// welded-chain selected-entry editor, so a welded effect opens the SAME full
// page as a standalone one. ti / [fx_start,fx_end] locate the audio clips a
// voice-convert should process (the clips overlapping the brick on that track).
void audio_fx_settings_ui(AppState& state, float w, FXType fx_type, AudioFX& afx,
                          int ti, float fx_start, float fx_end) {
    if (ti < 0 || ti >= (int)state.tracks.size()) return;
    Track& track = state.tracks[ti];
    float bar_w = w;

    auto pct_slider = [&](const char* id, const char* lbl, float* v, float mn, float mx, const char* fmt) {
        ImGui::SetNextItemWidth(bar_w);
        float pct = *v * 100.f;
        if (kit::slider(id, &pct, mn*100.f, mx*100.f, fmt))
            *v = pct / 100.f;
        if (ImGui::IsItemDeactivatedAfterEdit()) history_push(state, lbl);
        if (ui_slider_home(state, &pct, struct_field_default(afx, v) * 100.f, lbl))
            *v = pct / 100.f;
    };

    // Brick dry/wet — blends the whole effect under the dry voice. Shown for
    // every DSP audio FX (voice-conversion is a full offline replacement).
    if (fx_type != FXType::AudioVoiceConvert) {
        pct_slider("##afx_mix", "Dry/Wet", &afx.mix, 0.f, 1.f, "Dry/Wet %.0f%%");
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("How much of the effect you hear vs the raw voice.\n"
                              "100%% = full effect, 0%% = bypassed (dry).");
        kit::gap(6.f);
    }

    switch (fx_type) {
        case FXType::AudioAutotune: {
            static const char* keys[]   = {"C","C#","D","D#","E","F","F#","G","G#","A","A#","B"};
            static const char* scales[] = {"Major","Minor","Chromatic"};
            ImGui::SetNextItemWidth(60.f);
            if (ImGui::Combo("Key##at_k", &afx.autotune_key, keys, 12))
                history_push(state, "Autotune key");
            ImGui::SameLine(0.f, 8.f);
            ImGui::SetNextItemWidth(90.f);
            if (ImGui::Combo("Scale##at_sc", &afx.autotune_scale, scales, 3))
                history_push(state, "Autotune scale");
            ImGui::SetNextItemWidth(bar_w);
            kit::slider("##at_sp", &afx.autotune_speed, 0.f, 200.f, "Snap speed %.0f ms");
            if (ImGui::IsItemDeactivatedAfterEdit()) history_push(state, "Autotune speed");
            ui_slider_home(state, &afx.autotune_speed,
                           struct_field_default(afx, &afx.autotune_speed), "Autotune speed");
            kit::gap(6.f);
            kit::text_wrapped(kit::Text::Caption, "Voice presets:", kit::color::text_3);
            for (int pi = 0; pi < k_voice_preset_count; ++pi) {
                const VoicePresetDef& pd = k_voice_presets[pi];
                if (kit::button(pd.name)) {
                    afx = pd.fx; history_push(state, "Voice preset");
                }
                if (pi < k_voice_preset_count-1) ImGui::SameLine(0.f, 4.f);
            }
            break;
        }
        case FXType::AudioPitch: {
            ImGui::SetNextItemWidth(bar_w);
            kit::slider("##pt_st", &afx.pitch_semitones, -24.f, 24.f, "%.0f semitones");
            if (ImGui::IsItemDeactivatedAfterEdit()) history_push(state, "Pitch semitones");
            ui_slider_home(state, &afx.pitch_semitones,
                           struct_field_default(afx, &afx.pitch_semitones), "Pitch semitones");
            break;
        }
        case FXType::AudioFormant: {
            ImGui::SetNextItemWidth(bar_w);
            kit::slider("##fm_sh", &afx.formant_shift, -1.f, 1.f, "Shift %.2f");
            if (ImGui::IsItemDeactivatedAfterEdit()) history_push(state, "Formant shift");
            ui_slider_home(state, &afx.formant_shift,
                           struct_field_default(afx, &afx.formant_shift), "Formant shift");
            kit::gap(6.f);
            kit::text_wrapped(kit::Text::Caption, "Voice presets:", kit::color::text_3);
            for (int pi = 0; pi < k_voice_preset_count; ++pi) {
                const VoicePresetDef& pd = k_voice_presets[pi];
                if (kit::button(pd.name)) {
                    afx = pd.fx; history_push(state, "Voice preset");
                }
                if (pi < k_voice_preset_count-1) ImGui::SameLine(0.f, 4.f);
            }
            break;
        }
        case FXType::AudioDelay: {
            ImGui::SetNextItemWidth(bar_w);
            kit::slider("##dl_t", &afx.delay_time, 0.01f, 2.f, "Time %.2f s");
            if (ImGui::IsItemDeactivatedAfterEdit()) history_push(state, "Delay time");
            ui_slider_home(state, &afx.delay_time,
                           struct_field_default(afx, &afx.delay_time), "Delay time");
            pct_slider("##dl_fb", "Delay feedback", &afx.delay_feedback, 0.f, 0.95f, "Feedback %.0f%%");
            pct_slider("##dl_mx", "Delay mix",      &afx.delay_mix,      0.f, 1.f,   "Mix %.0f%%");
            break;
        }
        case FXType::AudioReverb: {
            pct_slider("##rv_rm", "Reverb room", &afx.reverb_room, 0.f, 1.f, "Room %.0f%%");
            pct_slider("##rv_dp", "Reverb damp", &afx.reverb_damp, 0.f, 1.f, "Damp %.0f%%");
            pct_slider("##rv_mx", "Reverb mix",  &afx.reverb_mix,  0.f, 1.f, "Mix %.0f%%");
            break;
        }
        case FXType::AudioVoiceConvert: {
            // ── Model picker ──────────────────────────────────────────────────
            if (!afx.voice_model_path.empty()) {
                kit::text(kit::Text::Caption, fs::path(afx.voice_model_path).filename().string().c_str(), kit::color::ok);
            } else {
                kit::text(kit::Text::Caption, "No model loaded", kit::color::text_3);
            }
            ImGui::SameLine(0.f, 8.f);
            if (kit::button("Browse…##vc_fp")) {
                std::string p = filepicker_open("Voice model", "Model", "*.pth *.onnx");
                if (!p.empty()) { afx.voice_model_path = p; afx.voice_convert_on = true;
                                  history_push(state, "Voice model"); }
            }
            kit::gap(6.f);

            // ── Transpose into the target's register ─────────────────────────
            {
                bool auto_on = afx.voice_pitch_auto;
                if (kit::checkbox("Auto octave##vc_auto", &auto_on)) {
                    afx.voice_pitch_auto = auto_on;
                    history_push(state, "Voice auto octave");
                }
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("Probes the voice at -12/0/+12 semitones and\n"
                                      "keeps the octave it tracks best. The slider\n"
                                      "adds a manual offset on top.");
                ImGui::SameLine(0.f, 10.f);
                ImGui::SetNextItemWidth(w - ImGui::GetCursorPosX() - 12.f);
                int semis = afx.voice_pitch_semitones;
                if (kit::slider_int("##vc_semi", &semis, -24, 24, "%+d st"))
                    afx.voice_pitch_semitones = semis;
                if (ImGui::IsItemDeactivatedAfterEdit())
                    history_push(state, "Voice transpose");
            }
            kit::gap(6.f);

            // ── Find overlapping audio clips on this track ────────────────────
            // We need them to show conversion state and to trigger vc_start.
            struct AudioRef { int ci; };
            std::vector<AudioRef> audio_refs;
            for (int ci = 0; ci < (int)track.clips.size(); ++ci) {
                const Clip& ac = track.clips[ci];
                bool is_audio = ac.clip_type == ClipType::Audio && !ac.text.empty();
                bool is_take  = ac.clip_type == ClipType::Record &&
                                ac.rec_take_sel >= 0 &&
                                ac.rec_take_sel < (int)ac.rec_takes.size();
                if (!is_audio && !is_take) continue;
                if (ac.end <= fx_start || ac.start >= fx_end) continue;
                audio_refs.push_back({ci});
            }

            // ── Conversion job progress / controls ────────────────────────────
            if (!afx.voice_model_path.empty() && !audio_refs.empty()) {
                // Aggregate status: Processing if any clip is processing
                VcStatus agg = VcStatus::Idle;
                float    agg_prog = 0.f;
                std::string agg_err;
                for (auto& ar : audio_refs) {
                    const Clip& ac = track.clips[ar.ci];
                    if (ac.vc_status == VcStatus::Processing) { agg = VcStatus::Processing; agg_prog = ac.vc_progress; }
                    else if (ac.vc_status == VcStatus::Error && agg != VcStatus::Processing) { agg = VcStatus::Error; agg_err = ac.vc_error; }
                    else if (ac.vc_status == VcStatus::Ready  && agg == VcStatus::Idle)       agg = VcStatus::Ready;
                }

                ImVec2 bp = ImGui::GetCursorScreenPos();
                ImDrawList* dl = ImGui::GetWindowDrawList();

                if (agg == VcStatus::Processing) {
                    ImU32 green     = kit::color::ok;
                    ImU32 green_dim = kit::fade(kit::color::ok, 0.20f);
                    float fill = fmaxf(0.01f, fminf(1.f, agg_prog));
                    dl->AddRectFilled(bp, {bp.x+bar_w, bp.y+6.f}, green_dim, 3.f);
                    dl->AddRectFilled(bp, {bp.x+bar_w*fill, bp.y+6.f}, green, 3.f);
                    kit::gap(10.f);
                    char pct[64];
                    snprintf(pct, sizeof(pct), "Converting voice…  %d%%", (int)(fill * 100.f));
                    kit::text(kit::Text::Caption, pct, kit::color::ok);
                    kit::text_wrapped(kit::Text::Caption, "Running RVC. This may take a minute.", kit::color::text_3);
                } else if (agg == VcStatus::Ready) {
                    // Re-convert lives on the current-voice card below.
                    dl->AddRectFilled(bp, {bp.x+bar_w, bp.y+6.f}, kit::color::ok, 3.f);
                    kit::gap(10.f);
                    kit::text(kit::Text::Caption, "Voice converted", kit::color::ok);
                } else if (agg == VcStatus::Error) {
                    ImGui::PushStyleColor(ImGuiCol_Text, kit::color::danger);
                    ImGui::TextWrapped("Error: %s", agg_err.c_str());
                    ImGui::PopStyleColor();
                    kit::gap(4.f);
                    if (kit::button("Retry##vcretry")) {
                        for (auto& ar : audio_refs)
                            vc_start(state, ti, ar.ci, afx.voice_model_path,
                                     afx.voice_pitch_semitones, afx.voice_pitch_auto);
                    }
                } else {
                    // Idle — show Convert button
                    if (kit::button("Convert##vc_go")) {
                        for (auto& ar : audio_refs)
                            vc_start(state, ti, ar.ci, afx.voice_model_path,
                                     afx.voice_pitch_semitones, afx.voice_pitch_auto);
                    }
                }
            } else if (afx.voice_model_path.empty()) {
                kit::text(kit::Text::Caption, "Load a model below, then hit Convert.", kit::color::text_3);
            } else {
                kit::text_wrapped(kit::Text::Caption, "No audio clips overlap this brick on the timeline.", kit::color::text_3);
            }

            kit::gap(10.f);
            kit::divider(0.f, 0.f);
            kit::gap(8.f);

            // ── HuggingFace model browser ─────────────────────────────────────
            static HFSearch s_vc_search;
            static char     s_vc_query[64] = {};
            static char     s_vc_prev[64]  = {};
            static float    s_vc_debounce  = 0.f;

            ImGui::SetNextItemWidth(w - 8.f);
            if (kit::input_text_hint("##vcq", "Search HuggingFace RVC…", s_vc_query, sizeof(s_vc_query))) {
                if (strcmp(s_vc_query, s_vc_prev) != 0) {
                    memcpy(s_vc_prev, s_vc_query, sizeof(s_vc_query));
                    s_vc_debounce = s_vc_query[0] ? 0.8f : 0.f;
                    if (!s_vc_query[0]) hf_search_cancel(s_vc_search);
                }
            }
            if (s_vc_debounce > 0.f) {
                s_vc_debounce -= ImGui::GetIO().DeltaTime;
                if (s_vc_debounce <= 0.f) {
                    hf_search_cancel(s_vc_search);
                    hf_search(s_vc_query, s_vc_search);
                    s_vc_debounce = 0.f;
                }
            }

            auto ss = s_vc_search.status.load(std::memory_order_acquire);

            // Card: Download + Use (sets model path; user then hits Convert above)
            auto draw_vc_card = [&](int id, const char* lbl,
                                    const char* repo, const char* file,
                                    const char* index_file = "") {
                std::string key = dl_key(repo, file);
                HFDownload& hfdl = s_dl[key];
                hf_download_poll(hfdl);
                // Download completed → select the voice and convert on demand
                if (hfdl.status.load(std::memory_order_acquire) == HFDownload::Status::Done) {
                    afx.voice_model_path = hfdl.out_path;
                    afx.voice_convert_on = true;
                    history_push(state, std::string("Voice: ") + lbl);
                    hfdl.status.store(HFDownload::Status::Idle, std::memory_order_release);
                    for (auto& ar : audio_refs)
                        vc_start(state, ti, ar.ci, afx.voice_model_path,
                                     afx.voice_pitch_semitones, afx.voice_pitch_auto);
                }
                bool installed = hf_rvc_installed(repo, file);
                ImGui::PushID(id);
                ImVec2 cp = ImGui::GetCursorScreenPos();
                float cw = w - 8.f, ch = 44.f;
                ImDrawList* cdl = ImGui::GetWindowDrawList();
                bool hov = ImGui::IsMouseHoveringRect(cp, {cp.x+cw, cp.y+ch});
                cdl->AddRectFilled(cp, {cp.x+cw, cp.y+ch},
                    hov ? kit::color::raised : kit::color::floor, 4.f);
                cdl->AddRect(cp, {cp.x+cw, cp.y+ch},
                    installed ? kit::fade(kit::color::ok, 0.71f) : kit::fade(kit::color::hover, 0.63f), 4.f, 0, 1.f);
                ImGui::PushFont(kit::fonts.semibold, 0.f);
                cdl->AddText(ImGui::GetFont(), 11.f, {cp.x+8.f, cp.y+8.f},
                             kit::hex(0xFFFFFF, 0.86f), lbl);
                ImGui::PopFont();

                auto dst = hfdl.status.load(std::memory_order_acquire);
                if (dst == HFDownload::Status::Running) {
                    float prog = hfdl.progress();
                    float bx0 = cp.x+cw-94.f, bx1 = cp.x+cw-8.f, by = cp.y+18.f;
                    cdl->AddRectFilled({bx0,by},{bx1,by+5.f},kit::color::raised,2.f);
                    cdl->AddRectFilled({bx0,by},{bx0+(bx1-bx0)*prog,by+5.f},kit::color::ok,2.f);
                    cdl->AddText({bx0, by+8.f}, kit::fade(kit::color::ok, 0.71f), "Downloading…");
                } else if (installed) {
                    bool active = (afx.voice_model_path == hf_rvc_model_path(repo, file));
                    cdl->AddText({cp.x+8.f, cp.y+28.f},
                                 active ? kit::color::ok : kit::fade(kit::color::ok, 0.71f),
                                 active ? "Selected" : "Installed");
                    ImGui::SetCursorScreenPos({cp.x+cw-(active?78.f:44.f), cp.y+8.f});
                    // Use switches voice AND converts on demand; on the active
                    // card the same button re-runs the conversion.
                    if (kit::button(active ? "Re-convert##vu" : "Use##vu", {.height = kit::metric::row_small})) {
                        if (!active) {
                            afx.voice_model_path = hf_rvc_model_path(repo, file);
                            afx.voice_convert_on = true;
                            history_push(state, std::string("Voice: ") + lbl);
                        }
                        for (auto& ar : audio_refs)
                            vc_start(state, ti, ar.ci, afx.voice_model_path,
                                     afx.voice_pitch_semitones, afx.voice_pitch_auto);
                    }
                } else {
                    ImGui::SetCursorScreenPos({cp.x+cw-70.f, cp.y+ch/2.f-8.f});
                    if (kit::button("Download##vd", {.height = kit::metric::row_small}))
                        hf_download_model(repo, file, hf_rvc_model_path(repo, file),
                                          hfdl, index_file);
                    if (dst == HFDownload::Status::Error) {
                        cdl->AddText({cp.x+8.f, cp.y+28.f}, kit::fade(kit::color::danger, 0.78f), "Failed");
                        if (ImGui::IsItemHovered() && !hfdl.error_msg.empty())
                            ImGui::SetTooltip("%s", hfdl.error_msg.c_str());
                    }
                }
                ImGui::SetCursorScreenPos(cp);
                ImGui::InvisibleButton("##vcc", {cw-76.f, ch});
                kit::gap(ch + 3.f);
                ImGui::PopID();
            };

            // ── Current voice pinned on top (its button is Re-convert) ────────
            auto is_active_model = [&](const char* repo, const char* file) {
                return !afx.voice_model_path.empty() &&
                       afx.voice_model_path == hf_rvc_model_path(repo, file);
            };
            if (!afx.voice_model_path.empty()) {
                kit::gap(2.f);
                const PinnedVoice* pv = nullptr;
                for (auto& p : k_pinned)
                    if (is_active_model(p.repo, p.file)) { pv = &p; break; }
                const HFModel* rm = nullptr;
                if (!pv && ss == HFSearch::Status::Done)
                    for (auto& m : s_vc_search.results)
                        if (is_active_model(m.repo.c_str(), m.model_file.c_str()))
                            { rm = &m; break; }
                if (pv) {
                    draw_vc_card(59999, pv->label, pv->repo, pv->file);
                } else if (rm) {
                    std::string disp = rm->repo;
                    auto sl = disp.rfind('/');
                    if (sl != std::string::npos) disp = disp.substr(sl+1);
                    for (char& c : disp) if (c=='_'||c=='-') c=' ';
                    draw_vc_card(59999, disp.c_str(), rm->repo.c_str(),
                                 rm->model_file.c_str(), rm->index_file.c_str());
                } else {
                    // Browse-picked or no longer listed: minimal selected card
                    std::string disp = fs::path(afx.voice_model_path)
                                           .stem().string();
                    for (char& c : disp) if (c=='_'||c=='-') c=' ';
                    ImVec2 cp = ImGui::GetCursorScreenPos();
                    float cw = w - 8.f, ch = 44.f;
                    ImDrawList* cdl = ImGui::GetWindowDrawList();
                    cdl->AddRectFilled(cp, {cp.x+cw, cp.y+ch}, kit::color::floor, 4.f);
                    cdl->AddRect(cp, {cp.x+cw, cp.y+ch}, kit::fade(kit::color::ok, 0.71f), 4.f, 0, 1.f);
                    ImGui::PushFont(kit::fonts.semibold, 0.f);
                    cdl->AddText(ImGui::GetFont(), 11.f, {cp.x+8.f, cp.y+8.f},
                                 kit::hex(0xFFFFFF, 0.86f), disp.c_str());
                    ImGui::PopFont();
                    cdl->AddText({cp.x+8.f, cp.y+28.f}, kit::color::ok, "Selected");
                    ImGui::SetCursorScreenPos({cp.x+cw-78.f, cp.y+8.f});
                    if (kit::button("Re-convert##vcur", {.height = kit::metric::row_small}))
                        for (auto& ar : audio_refs)
                            vc_start(state, ti, ar.ci, afx.voice_model_path,
                                     afx.voice_pitch_semitones, afx.voice_pitch_auto);
                    ImGui::SetCursorScreenPos(cp);
                    kit::gap(ch + 3.f);
                }
            }

            if (!s_vc_query[0]) {
                kit::gap(2.f);
                for (auto& p : k_pinned) {
                    if (is_active_model(p.repo, p.file)) continue;  // already on top
                    draw_vc_card(60000 + (int)(&p - k_pinned), p.label, p.repo, p.file);
                }
            } else if (ss == HFSearch::Status::Running || s_vc_debounce > 0.f) {
                kit::text(kit::Text::Caption, "Searching…", kit::color::text_3);
            } else if (ss == HFSearch::Status::Error) {
                kit::text_wrapped(kit::Text::Caption, s_vc_search.error.c_str(), kit::color::danger);
            } else if (ss == HFSearch::Status::Done) {
                if (s_vc_search.results.empty()) {
                    kit::text(kit::Text::Caption, "No models found.", kit::color::text_3);
                }
                for (int i = 0; i < (int)s_vc_search.results.size(); ++i) {
                    const HFModel& m = s_vc_search.results[i];
                    if (is_active_model(m.repo.c_str(), m.model_file.c_str()))
                        continue;  // already on top
                    std::string disp = m.repo;
                    auto sl = disp.rfind('/');
                    if (sl != std::string::npos) disp = disp.substr(sl+1);
                    for (char& c : disp) if (c=='_'||c=='-') c=' ';
                    draw_vc_card(61000+i, disp.c_str(),
                                 m.repo.c_str(), m.model_file.c_str(),
                                 m.index_file.c_str());
                }
            }
            break;
        }
        default: break;
    }
}


// Layout section for glass bricks: the brick has no transform of its own, so
// this edits the HOST clip's rotation — same redirect as the canvas handles.
void glass_host_layout(AppState& state, Clip& brick, float w, int b_ti) {
    if (b_ti < 0) b_ti = state.selected_track;
    if (b_ti < 0 || !fx_clip_is_glass(state, b_ti, brick)) return;
    int host = fx_glass_host_index(state, b_ti, brick);
    if (host < 0) return;
    Clip& hc = state.tracks[(size_t)b_ti].clips[(size_t)host];
    kit::gap(kit::space::m);
            kit::group_label("Host clip layout");
    kit::slider("Rotation##glass_host_rot", &hc.rotation, -180.f, 180.f, "%.0f\xc2\xb0");
    if (ImGui::IsItemDeactivatedAfterEdit()) history_push(state, "Rotate clip");
    ui_slider_home(state, &hc.rotation, 0.f, "Rotation");
    ImGui::SameLine(0.f, 6.f);
    if (kit::button("\xe2\x9f\xb3 90\xc2\xb0")) {
        hc.rotation = fmodf(hc.rotation + 90.f + 180.f, 360.f) - 180.f;
        history_push(state, "Rotate clip");
    }
}

// Beat Sync Source picker — lets `target` (an FX clip or MultiFX brick) choose
// which analyzed audio source drives its per-param "B" beat-sync buttons.
// Writes target.beat_src_track/beat_src_clip/beat_decay (already serialized and
// read by beat_pulse_at). Shared by the single-Effect panel and the MultiFX
// panel so a standalone brick can pick a source too (previously the picker only
// existed on single Effect bricks, so a MultiFX brick's "B" buttons did nothing).
void beat_sync_source_ui(AppState& state, Clip& target, float w) {
    kit::gap(12.f); kit::divider(0.f, 0.f); kit::gap(8.f);
    kit::text(kit::Text::Caption, "Beat Sync Source", kit::color::warn);
    kit::gap(4.f);

    // Build list of audio-bearing clips (audio, video, and the record bricks).
    struct BeatSrcEntry { int ti, ci; std::string label; };
    std::vector<BeatSrcEntry> beat_srcs;
    beat_srcs.push_back({-1, -1, "None"});
    for (int ti2 = 0; ti2 < (int)state.tracks.size(); ++ti2) {
        const auto& tr2 = state.tracks[ti2];
        for (int ci2 = 0; ci2 < (int)tr2.clips.size(); ++ci2) {
            const Clip& c2 = tr2.clips[ci2];
            if (c2.clip_type != ClipType::Audio && c2.clip_type != ClipType::Video &&
                c2.clip_type != ClipType::Record && c2.clip_type != ClipType::VideoRecord) continue;
            std::string nm = c2.source_id.empty()
                ? std::string(clip_type_name(c2.clip_type))
                : fs::path(c2.source_id).filename().string();
            char lbl[160];
            if (!c2.beats.empty())
                snprintf(lbl, sizeof(lbl), "%s  ·  %d beats @ %.1f BPM",
                    nm.c_str(), (int)c2.beats.size(), c2.beat_bpm);
            else if (c2.beats_analyzing)
                snprintf(lbl, sizeof(lbl), "%s  ·  analysing…", nm.c_str());
            else
                snprintf(lbl, sizeof(lbl), "%s  ·  no beats yet", nm.c_str());
            beat_srcs.push_back({ti2, ci2, lbl});
        }
    }

    int sel_idx = 0;
    for (int i = 1; i < (int)beat_srcs.size(); ++i)
        if (beat_srcs[i].ti == target.beat_src_track && beat_srcs[i].ci == target.beat_src_clip)
            { sel_idx = i; break; }

    ImGui::SetNextItemWidth(w);
    if (kit::begin_select("##bsrc", beat_srcs[sel_idx].label.c_str())) {
        for (int i = 0; i < (int)beat_srcs.size(); ++i) {
            bool selected = (i == sel_idx);
            if (kit::option(beat_srcs[i].label.c_str(), selected)) {
                target.beat_src_track = beat_srcs[i].ti;
                target.beat_src_clip  = beat_srcs[i].ci;
                history_push(state, "FX: set beat sync source");
            }
            if (selected) ImGui::SetItemDefaultFocus();
        }
        kit::end_select();
    }

    if (target.beat_src_track >= 0) {
        kit::gap(4.f);
        kit::group_label("Beat Decay");
        ImGui::SetNextItemWidth(w);
        kit::slider("##bdecay", &target.beat_decay, 0.02f, 1.0f, "%.2fs");
        if (ImGui::IsItemDeactivatedAfterEdit()) history_push(state, "FX: beat decay");
        ui_slider_home(state, &target.beat_decay,
                       struct_field_default(target, &target.beat_decay), "Beat decay");
    }
}

// Standalone audio-FX brick inspector — header + the shared full settings.
void panel_audio_fx_clip(AppState& state, float w) {
    if (state.selected_track < 0 || state.selected_track >= (int)state.tracks.size()) return;
    Track& track = state.tracks[state.selected_track];
    if (state.selected_clip < 0 || state.selected_clip >= (int)track.clips.size()) return;
    Clip& clip = track.clips[state.selected_clip];

    kit::gap(8.f);
    kit::text(kit::Text::Caption, fx_type_display(clip.fx_type), kit::color::ok);
    ImGui::PushStyleColor(ImGuiCol_Text, kit::color::text_3);
    char info[128];
    snprintf(info, sizeof(info), "%s  ·  %.2fs – %.2fs", track.name.c_str(), clip.start, clip.end);
    ImGui::TextUnformatted(info);
    ImGui::PopStyleColor();
    kit::gap(8.f); kit::divider(0.f, 0.f); kit::gap(8.f);

    audio_fx_settings_ui(state, w, clip.fx_type, clip.audio_fx,
                         state.selected_track, clip.start, clip.end);
}

void panel_fx_clip(AppState& state, float w) {
    if (state.selected_track < 0 || state.selected_track >= (int)state.tracks.size()) return;
    Track& track = state.tracks[state.selected_track];
    if (state.selected_clip < 0 || state.selected_clip >= (int)track.clips.size()) return;
    Clip& clip = track.clips[state.selected_clip];

    kit::gap(8.f);

    bool is_glass = fx_clip_is_glass(state, state.selected_track, clip);
    kit::text(kit::Text::Strong, fx_type_display(clip.fx_type));
    kit::text_wrapped(kit::Text::Caption, is_glass ? "Applies to the clip under it" : "Applies to every track below", kit::color::text_3);
    kit::gap(kit::space::s);

    // Keyframable creative-FX slider wrapper — the diamond control on the brick's
    // own param (registered floats animate per-frame in preview + export).
    int kti = state.selected_track, kci = state.selected_clip;
    auto kfs = [&](const char* prop, const char* lbl, float* v, float mn, float mx, const char* fmt) {
        kf_slider(state, clip, kti, kci, prop, lbl, v, mn, mx, fmt);
    };
    auto kfb = [&](const char* prop, const char* lbl, float* v, float* beat, float mn, float mx, const char* fmt) {
        beat_slider(state, clip, kti, kci, prop, lbl, v, beat, mn, mx, fmt);
    };

    switch (clip.fx_type) {
        case FXType::Glitch:
            kfs("fx_glitch_chroma", "Chroma Shift", &clip.fx_glitch_chroma, 0.f, 30.f, "%.1f px");
            kit::gap(4.f);
            kfs("fx_glitch_jitter", "Row Jitter", &clip.fx_glitch_jitter, 0.f, 1.f, "%.2f");
            kit::gap(4.f);
            kfs("fx_glitch_corruption", "Block Corruption", &clip.fx_glitch_corruption, 0.f, 1.f, "%.2f");
            kit::gap(4.f);
            kfs("fx_glitch_corruption_bleed", "Layer Bleed", &clip.fx_glitch_corruption_bleed, 0.f, 1.f, "%.2f");
            break;

        case FXType::ZoomPunch:
            kfs("fx_zoom_strength", "Punch Strength", &clip.fx_zoom_strength, 0.f, 0.5f, "%.2f");
            kit::gap(4.f);
            kfs("fx_zoom_decay", "Decay", &clip.fx_zoom_decay, 0.05f, 0.5f, "%.2fs");
            kit::gap(4.f);
            kfs("fx_zoom_shake", "Shake", &clip.fx_zoom_shake, 0.f, 1.f, "%.2f");
            if (state.beats.empty()) {
                kit::gap(6.f);
                kit::text_wrapped(kit::Text::Caption, "No beats loaded — run Beat Sync first for music-driven punches.", kit::color::text_2);
            }
            break;

        case FXType::LUT:
            kit::group_label("LUT File (.cube)");
            kit::text_wrapped(kit::Text::Caption, clip.fx_lut_path.empty() ? "(none)" : clip.fx_lut_path.c_str(), clip.fx_lut_path.empty() ? kit::color::text_2 : kit::color::text);
            kit::gap(4.f);
            if (kit::button("Browse…")) {
                std::string p = filepicker_open("LUT file", "CUBE file", "*.cube");
                if (!p.empty()) { clip.fx_lut_path = p; history_push(state, "LUT: set file"); }
            }
            kit::gap(8.f);
            kit::text_wrapped(kit::Text::Caption, "Standard 3D .cube LUTs — thousands of free packs available online.", kit::color::text_3);
            break;

        case FXType::LightLeak:
            kfs("fx_leak_intensity", "Intensity", &clip.fx_leak_intensity, 0.f, 1.f, "%.2f");
            kit::gap(4.f);
            kfs("fx_leak_speed", "Speed", &clip.fx_leak_speed, 0.f, 4.f, "%.2f\xc3\x97");
            if (state.amplitude_envelope.empty()) {
                kit::gap(6.f);
                kit::text_wrapped(kit::Text::Caption, "No amplitude data — run Analyse Amplitude for music-driven intensity.", kit::color::text_2);
            }
            break;

        case FXType::VHS:
            kfs("fx_vhs_noise", "Noise", &clip.fx_vhs_noise, 0.f, 1.f, "%.2f");
            kit::gap(4.f);
            kfs("fx_vhs_bleed", "Chroma Bleed", &clip.fx_vhs_bleed, 0.f, 20.f, "%.1f px");
            kit::gap(4.f);
            kfs("fx_vhs_tracking", "Tracking Glitch", &clip.fx_vhs_tracking, 0.f, 1.f, "%.2f");
            break;

        case FXType::Datamosh: {
            float sw2 = w;
            kfs("fx_datamosh_intensity", "Intensity", &clip.fx_datamosh_intensity, 0.f, 1.f, "%.2f");
            kit::gap(4.f);
            kit::group_label("Spread");
            ImGui::SetNextItemWidth(sw2);
            kit::slider("##dmspread", &clip.fx_datamosh_spread, 0.f, 1.f, "%.2f");
            ui_slider_home(state, &clip.fx_datamosh_spread,
                           struct_field_default(clip, &clip.fx_datamosh_spread), "Datamosh spread");
            if (ImGui::IsItemDeactivatedAfterEdit()) history_push(state, "Datamosh: spread");
            break;
        }

        case FXType::ChromaKey: {
            float sw2 = w;
            kf_color_diamond(state, clip, kti, kci, "fx_chroma_key");
            ImGui::SameLine(0.f, 6.f);
            kit::group_label("Key Color");
            float col3[3] = { clip.fx_chroma_key_r, clip.fx_chroma_key_g, clip.fx_chroma_key_b };
            ImGui::SetNextItemWidth(sw2);
            if (kit::color_swatch("##ckbcol", col3)) {
                clip.fx_chroma_key_r = col3[0];
                clip.fx_chroma_key_g = col3[1];
                clip.fx_chroma_key_b = col3[2];
                kf_color_edit(state, clip, "fx_chroma_key", col3[0], col3[1], col3[2]);
            }
            if (ImGui::IsItemDeactivatedAfterEdit()) history_push(state, "Chroma Key: color");
            palette_widget("##pal_ck", col3);
            ImGui::SameLine(0.f, 6.f);
            {
                float dp[3];
                if (kit::dropper_button("##dp_ck", dp)) {
                    clip.fx_chroma_key_r = dp[0];
                    clip.fx_chroma_key_g = dp[1];
                    clip.fx_chroma_key_b = dp[2];
                    // Keyframe-aware: mirrors the pick into the key at the
                    // playhead when the color is animated (same path as the
                    // wheel edit).
                    kf_color_edit(state, clip, "fx_chroma_key", dp[0], dp[1], dp[2]);
                    history_push(state, "Chroma Key: color (picked)");
                }
            }
            if (col3[0] != clip.fx_chroma_key_r || col3[1] != clip.fx_chroma_key_g || col3[2] != clip.fx_chroma_key_b) {
                clip.fx_chroma_key_r = col3[0]; clip.fx_chroma_key_g = col3[1]; clip.fx_chroma_key_b = col3[2];
                kf_color_edit(state, clip, "fx_chroma_key", col3[0], col3[1], col3[2]);
                history_push(state, "Chroma Key: color");
            }
            kit::gap(4.f);
            kfs("fx_chroma_key_threshold", "Threshold", &clip.fx_chroma_key_threshold, 0.f, 1.f, "%.2f");
            kit::gap(4.f);
            kfs("fx_chroma_key_softness", "Softness", &clip.fx_chroma_key_softness, 0.f, 0.5f, "%.2f");
            break;
        }

        case FXType::ChromaMelt: {
            float sw2 = w;
            kf_color_diamond(state, clip, kti, kci, "fx_chroma_melt");
            ImGui::SameLine(0.f, 6.f);
            kit::group_label("Melt Color");
            float col3[3] = { clip.fx_chroma_melt_r, clip.fx_chroma_melt_g, clip.fx_chroma_melt_b };
            ImGui::SetNextItemWidth(sw2);
            if (kit::color_swatch("##cmcol", col3)) {
                clip.fx_chroma_melt_r = col3[0]; clip.fx_chroma_melt_g = col3[1]; clip.fx_chroma_melt_b = col3[2];
                kf_color_edit(state, clip, "fx_chroma_melt", col3[0], col3[1], col3[2]);
            }
            if (ImGui::IsItemDeactivatedAfterEdit()) history_push(state, "Chroma Melt: color");
            palette_widget("##pal_cm", col3);
            ImGui::SameLine(0.f, 6.f);
            {
                float dp[3];
                if (kit::dropper_button("##dp_cm", dp)) {
                    clip.fx_chroma_melt_r = dp[0];
                    clip.fx_chroma_melt_g = dp[1];
                    clip.fx_chroma_melt_b = dp[2];
                    // Keyframe-aware: mirrors the pick into the key at the
                    // playhead when the color is animated (same path as the
                    // wheel edit).
                    kf_color_edit(state, clip, "fx_chroma_melt", dp[0], dp[1], dp[2]);
                    history_push(state, "Chroma Melt: color (picked)");
                }
            }
            if (col3[0] != clip.fx_chroma_melt_r || col3[1] != clip.fx_chroma_melt_g || col3[2] != clip.fx_chroma_melt_b) {
                clip.fx_chroma_melt_r = col3[0]; clip.fx_chroma_melt_g = col3[1]; clip.fx_chroma_melt_b = col3[2];
                kf_color_edit(state, clip, "fx_chroma_melt", col3[0], col3[1], col3[2]);
                history_push(state, "Chroma Melt: color");
            }
            kit::gap(4.f);
            kfs("fx_chroma_melt_threshold", "Threshold", &clip.fx_chroma_melt_threshold, 0.f, 1.f, "%.2f");
            kit::gap(4.f);
            kfs("fx_chroma_melt_persist", "Trail", &clip.fx_chroma_melt_persist, 0.f, 0.98f, "%.2f");
            break;
        }

        case FXType::ChromaEcho: {
            float sw2 = w;
            kf_color_diamond(state, clip, kti, kci, "fx_chroma_echo");
            ImGui::SameLine(0.f, 6.f);
            kit::group_label("Echo Color");
            float col3[3] = { clip.fx_chroma_echo_r, clip.fx_chroma_echo_g, clip.fx_chroma_echo_b };
            ImGui::SetNextItemWidth(sw2);
            if (kit::color_swatch("##cecol", col3)) {
                clip.fx_chroma_echo_r = col3[0]; clip.fx_chroma_echo_g = col3[1]; clip.fx_chroma_echo_b = col3[2];
                kf_color_edit(state, clip, "fx_chroma_echo", col3[0], col3[1], col3[2]);
            }
            if (ImGui::IsItemDeactivatedAfterEdit()) history_push(state, "Chroma Echo: color");
            palette_widget("##pal_ce", col3);
            ImGui::SameLine(0.f, 6.f);
            {
                float dp[3];
                if (kit::dropper_button("##dp_ce", dp)) {
                    clip.fx_chroma_echo_r = dp[0];
                    clip.fx_chroma_echo_g = dp[1];
                    clip.fx_chroma_echo_b = dp[2];
                    // Keyframe-aware: mirrors the pick into the key at the
                    // playhead when the color is animated (same path as the
                    // wheel edit).
                    kf_color_edit(state, clip, "fx_chroma_echo", dp[0], dp[1], dp[2]);
                    history_push(state, "Chroma Echo: color (picked)");
                }
            }
            if (col3[0] != clip.fx_chroma_echo_r || col3[1] != clip.fx_chroma_echo_g || col3[2] != clip.fx_chroma_echo_b) {
                clip.fx_chroma_echo_r = col3[0]; clip.fx_chroma_echo_g = col3[1]; clip.fx_chroma_echo_b = col3[2];
                kf_color_edit(state, clip, "fx_chroma_echo", col3[0], col3[1], col3[2]);
                history_push(state, "Chroma Echo: color");
            }
            kit::gap(4.f);
            kfs("fx_chroma_echo_threshold", "Threshold", &clip.fx_chroma_echo_threshold, 0.f, 1.f, "%.2f");
            kit::gap(4.f);
            kfs("fx_chroma_echo_persist", "Echo", &clip.fx_chroma_echo_persist, 0.f, 0.98f, "%.2f");
            break;
        }

        case FXType::ChromaFrame: {
            float sw2 = w;
            kf_color_diamond(state, clip, kti, kci, "fx_chroma_frame");
            ImGui::SameLine(0.f, 6.f);
            kit::group_label("Key Color");
            float col3[3] = { clip.fx_chroma_frame_r, clip.fx_chroma_frame_g, clip.fx_chroma_frame_b };
            ImGui::SetNextItemWidth(sw2);
            if (kit::color_swatch("##cfcol", col3)) {
                clip.fx_chroma_frame_r = col3[0]; clip.fx_chroma_frame_g = col3[1]; clip.fx_chroma_frame_b = col3[2];
                kf_color_edit(state, clip, "fx_chroma_frame", col3[0], col3[1], col3[2]);
            }
            if (ImGui::IsItemDeactivatedAfterEdit()) history_push(state, "Chroma Frame: color");
            palette_widget("##pal_cf", col3);
            ImGui::SameLine(0.f, 6.f);
            {
                float dp[3];
                if (kit::dropper_button("##dp_cf", dp)) {
                    clip.fx_chroma_frame_r = dp[0];
                    clip.fx_chroma_frame_g = dp[1];
                    clip.fx_chroma_frame_b = dp[2];
                    // Keyframe-aware: mirrors the pick into the key at the
                    // playhead when the color is animated (same path as the
                    // wheel edit).
                    kf_color_edit(state, clip, "fx_chroma_frame", dp[0], dp[1], dp[2]);
                    history_push(state, "Chroma Frame: color (picked)");
                }
            }
            if (col3[0] != clip.fx_chroma_frame_r || col3[1] != clip.fx_chroma_frame_g || col3[2] != clip.fx_chroma_frame_b) {
                clip.fx_chroma_frame_r = col3[0]; clip.fx_chroma_frame_g = col3[1]; clip.fx_chroma_frame_b = col3[2];
                kf_color_edit(state, clip, "fx_chroma_frame", col3[0], col3[1], col3[2]);
                history_push(state, "Chroma Frame: color");
            }
            kit::gap(4.f);
            kfs("fx_chroma_frame_threshold", "Threshold", &clip.fx_chroma_frame_threshold, 0.f, 1.f, "%.2f");
            kit::gap(4.f);
            kfs("fx_chroma_frame_taps", "Taps", &clip.fx_chroma_frame_taps, 1.f, 8.f, "%.0f");
            kit::gap(4.f);
            kfs("fx_chroma_frame_spacing", "Spacing", &clip.fx_chroma_frame_spacing, 0.02f, 0.5f, "%.2fs");
            kit::gap(4.f);
            kfs("fx_chroma_frame_falloff", "Falloff", &clip.fx_chroma_frame_falloff, 0.3f, 0.98f, "%.2f");
            break;
        }

#include "generated/fx_ui_inspector.h"

        default: break;
    }


    beat_sync_source_ui(state, clip, w);

    glass_host_layout(state, clip, w);

    kit::gap(12.f); kit::divider(0.f, 0.f); kit::gap(8.f);
    if (track.locked) ImGui::BeginDisabled();
    if (kit::button("Delete clip")) {
        if (track.locked) ImGui::EndDisabled();
        track.clips.erase(track.clips.begin() + state.selected_clip);
        state.selected_clip = -1;
        history_push(state, "Delete FX clip");
        return;
    }
    if (track.locked) ImGui::EndDisabled();
}

// ── Shader FX catalogue for MultiFX picker ───────────────────────────────────
struct ShaderFXCard { FXType type; const char* name; const char* category; };
static const ShaderFXCard k_shader_fx[] = {
    // Glitch & Distortion
    { FXType::Pixelate,            "Pixelate",           "Glitch" },
    { FXType::GlitchBlock,         "Glitch Block",       "Glitch" },
    { FXType::InterlaceGlitch,     "Interlace Glitch",   "Glitch" },
    { FXType::DataCorrupt,         "Data Corrupt",       "Glitch" },
    { FXType::DoubleGhost,         "Double Ghost",       "Glitch" },
    { FXType::RgbSplitWave,        "RGB Split Wave",     "Glitch" },
    { FXType::BitCrush,            "Bit Crush",          "Glitch" },
    { FXType::TVStatic,            "TV Static",          "Glitch" },
    { FXType::DitherBayer,         "Dither",             "Glitch" },
    { FXType::VHSDrop,             "VHS Drop",           "Glitch" },
    // Film & Texture
    { FXType::FilmGrain,           "Film Grain",         "Film" },
    { FXType::OldFilm,             "Old Film",           "Film" },
    { FXType::Lomo,                "Lomo",               "Film" },
    { FXType::Super8Film,          "Super 8",            "Film" },
    { FXType::Daguerreotype,       "Daguerreotype",      "Film" },
    { FXType::BleachBypass,        "Bleach Bypass",      "Film" },
    { FXType::FilmHalation,        "Film Halation",      "Film" },
    { FXType::FilmBurn,            "Film Burn",          "Film" },
    // Color
    { FXType::ChromaticAberration, "Chromatic Aberration","Color" },
    { FXType::Duotone,             "Duotone",            "Color" },
    { FXType::GradientMap,         "Gradient Map",       "Color" },
    { FXType::CrossProcess,        "Cross Process",      "Color" },
    { FXType::Technicolor,         "Technicolor",        "Color" },
    { FXType::Kodachrome,          "Kodachrome",         "Color" },
    { FXType::MiamiVice,           "Miami Vice",         "Color" },
    { FXType::GoldenHour,          "Golden Hour",        "Color" },
    { FXType::SplitToning,         "Split Toning",       "Color" },
    { FXType::Solarize,            "Solarize",           "Color" },
    // Glow & Light
    { FXType::NeonGlow,            "Neon Glow",          "Light" },
    { FXType::GodRays,             "God Rays",           "Light" },
    { FXType::AuroraBorealis,      "Aurora",             "Light" },
    { FXType::StarburstSpike,      "Starburst",          "Light" },
    { FXType::BokehDream,          "Bokeh Dream",        "Light" },
    { FXType::NeonEdgeGlow,        "Neon Edge",          "Light" },
    { FXType::NeonSign,            "Neon Sign",          "Light" },
    // Distort & Warp
    { FXType::Fisheye,             "Fisheye",            "Warp" },
    { FXType::Twirl,               "Twirl",              "Warp" },
    { FXType::Ripple,              "Ripple",             "Warp" },
    { FXType::WaveWarp,            "Wave Warp",          "Warp" },
    { FXType::Kaleidoscope,        "Kaleidoscope",       "Warp" },
    { FXType::MirrorFold,          "Mirror Fold",        "Warp" },
    { FXType::VortexDistort,       "Vortex",             "Warp" },
    { FXType::BarrelWarp,          "Barrel Warp",        "Warp" },
    { FXType::TiltShift,           "Tilt Shift",         "Warp" },
    { FXType::MirrorTunnel,        "Mirror Tunnel",      "Warp" },
    { FXType::LiquidChrome,        "Liquid Chrome",      "Warp" },
    // Scan & Pattern
    { FXType::Scanlines,           "Scanlines",          "Pattern" },
    { FXType::Halftone,            "Halftone",           "Pattern" },
    { FXType::Posterize,           "Posterize",          "Pattern" },
    { FXType::CRT,                 "CRT",                "Pattern" },
    { FXType::CrtBarrel,           "CRT Barrel",         "Pattern" },
    { FXType::LaserGrid,           "Laser Grid",         "Pattern" },
    { FXType::PixelMosaic,         "Pixel Mosaic",       "Pattern" },
    { FXType::AsciiArt,            "ASCII Art",          "Pattern" },
    { FXType::ComicDots,           "Comic Dots",         "Pattern" },
    { FXType::Crosshatch,          "Crosshatch",         "Pattern" },
};
static const int k_n_shader_fx = (int)(sizeof(k_shader_fx)/sizeof(k_shader_fx[0]));

// ── Multi-FX chain panel ──────────────────────────────────────────────────────

void panel_multifx(AppState& state, float w) {
    panel_multifx_for(state, w, state.selected_track, state.selected_clip);
}

// Explicit-target variant: the host clip's FX tab inspects the coupled brick
// while the CONTENT stays selected.
void panel_multifx_for(AppState& state, float w, int b_ti, int b_ci) {
    if (b_ti < 0 || b_ti >= (int)state.tracks.size()) return;
    Track& track = state.tracks[b_ti];
    if (b_ci < 0 || b_ci >= (int)track.clips.size()) return;
    Clip& brick = track.clips[b_ci];
    if (brick.clip_type != ClipType::MultiFX) return;

    kit::gap(8.f);
    kit::text(kit::Text::Caption, "Video Multi-FX", kit::color::warn);
    ImGui::SameLine(0.f, 8.f);
    bool is_glass = fx_clip_is_glass(state, b_ti, brick);
    kit::text(kit::Text::Caption, is_glass ? "GLASS" : "GLOBAL", is_glass ? kit::color::accent : kit::color::accent);

    char info[128];
    snprintf(info, sizeof(info), "%s  ·  %.2fs – %.2fs  ·  %d effect%s",
        track.name.c_str(), brick.start, brick.end,
        (int)brick.fx_chain.size(), brick.fx_chain.size() == 1 ? "" : "s");
    kit::text_wrapped(kit::Text::Caption, info, kit::color::text_2);
    kit::gap(4.f); kit::divider(0.f, 0.f); kit::gap(8.f);

    float brick_dur = fmaxf(0.01f, brick.end - brick.start);

    // Per-effect right-click actions, collected during the row loop, applied after.
    int  dup_idx = -1, paste_idx = -1;
    bool paste_append = false;

    // ── Add Effect dropdown ────────────────────────────────────────────────
    if (kit::begin_select("##mfx_add", "Add effect", -1.f)) {
        for (const FxInfo& fx : fx_catalog()) {
            if (kit::option(fx.name, false)) {
                Clip se;
                se.clip_type = ClipType::Effect;
                se.fx_type   = fx.type;
                se.rel_start = 0.f; se.rel_end = 0.f;
                brick.fx_chain.push_back(std::move(se));
                brick.fx_chain_selected = (int)brick.fx_chain.size() - 1;
                history_push(state, std::string("Multi-FX: add ") + fx.name);
            }
        }
        // Body FX section — always glass within MultiFX
        ImGui::Separator();
        kit::text(kit::Text::Caption, "Body FX  (glass only)", kit::fade(kit::color::ok, 0.63f));
        {
            int n_bfx = body_fx_info_count();
            const BodyFXInfo* bfx_list = body_fx_info_list();
            const char* last_cat = nullptr;
            for (int k = 0; k < n_bfx; ++k) {
                const BodyFXInfo& info = bfx_list[k];
                if (!last_cat || strcmp(last_cat, info.category) != 0) {
                    last_cat = info.category;
                    kit::text(kit::Text::Caption, info.category, kit::fade(kit::color::text_3, 0.71f));
                }
                if (kit::option(info.name, false)) {
                    Clip se;
                    se.clip_type      = ClipType::BodyFX;
                    se.body_fx_type   = info.type;
                    se.body_fx_amount = 1.f;
                    for (int pi = 0; pi < 4; ++pi)
                        se.body_fx_params[pi] = (pi < info.n_params) ? info.params[pi].default_val : 0.5f;
                    se.rel_start = 0.f; se.rel_end = 0.f;
                    brick.fx_chain.push_back(std::move(se));
                    brick.fx_chain_selected = (int)brick.fx_chain.size() - 1;
                    history_push(state, std::string("Multi-FX: add Body FX ") + info.name);
                }
            }
        }
        // Shader FX section
        ImGui::Separator();
        kit::text(kit::Text::Caption, "Shader FX", kit::fade(kit::color::accent, 0.63f));
        {
            const char* last_shader_cat = nullptr;
            for (int k = 0; k < k_n_shader_fx; ++k) {
                const ShaderFXCard& sc = k_shader_fx[k];
                if (!last_shader_cat || strcmp(last_shader_cat, sc.category) != 0) {
                    last_shader_cat = sc.category;
                    kit::text(kit::Text::Caption, sc.category, kit::fade(kit::color::text_3, 0.71f));
                }
                if (kit::option(sc.name, false)) {
                    Clip se;
                    se.clip_type = ClipType::Effect;
                    se.fx_type   = sc.type;
                    se.rel_start = 0.f; se.rel_end = 0.f;
                    brick.fx_chain.push_back(std::move(se));
                    brick.fx_chain_selected = (int)brick.fx_chain.size() - 1;
                    history_push(state, std::string("Multi-FX: add shader ") + sc.name);
                }
            }
        }
        kit::end_select();
    }
    if (fx_clip_can_paste(brick)) {
        ImGui::SameLine();
        if (kit::button("Paste FX", {.height = kit::metric::row_small})) paste_append = true;
    }
    kit::gap(8.f);

    // ── Chain list ─────────────────────────────────────────────────────────
    int del_idx = -1, swap_a = -1, swap_b = -1;
    const float del_btn_reserve = 22.f;  // SmallButton "x" + SameLine gap
    for (int i = 0; i < (int)brick.fx_chain.size(); ++i) {
        Clip& se = brick.fx_chain[i];
        bool sel = (brick.fx_chain_selected == i);
        ImGui::PushID(i);

        // Row background
        ImVec2 row_pos = ImGui::GetCursorScreenPos();
        float row_h   = 28.f;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        if (sel) {
            ImU32 sel_bg = (se.clip_type == ClipType::BodyFX)
                ? kit::fade(kit::color::raised, 0.71f) : kit::fade(kit::color::raised, 0.71f);
            dl->AddRectFilled(row_pos, {row_pos.x + w, row_pos.y + row_h}, sel_bg, 3.f);
        }

        // Up/down reorder buttons (compact)
        ImGui::SetCursorScreenPos({row_pos.x + 2.f, row_pos.y + 5.f});
        ImGui::BeginGroup();
        if (kit::button("^", {.height = kit::metric::row_small}) && i > 0)                        { swap_a = i-1; swap_b = i; }
        ImGui::SameLine(0.f, 2.f);
        if (kit::button("v", {.height = kit::metric::row_small}) && i < (int)brick.fx_chain.size()-1) { swap_a = i; swap_b = i+1; }
        ImGui::EndGroup();

        // Effect name (click to select)
        ImGui::SameLine(0.f, 6.f);
        const char* entry_name = nullptr;
        ImU32 name_col;
        if (se.clip_type == ClipType::BodyFX) {
            const BodyFXInfo* bfi = body_fx_find_info(se.body_fx_type);
            entry_name = bfi ? bfi->name : "Body FX";
            name_col = sel ? kit::color::ok : kit::color::ok;
        } else {
            entry_name = fx_type_display(se.fx_type);
            name_col = sel ? kit::color::warn : kit::color::text;
        }
        ImGui::PushStyleColor(ImGuiCol_Text, name_col);
        if (ImGui::Selectable(entry_name, sel,
                              ImGuiSelectableFlags_DontClosePopups, {80.f, row_h}))
            brick.fx_chain_selected = i;
        ImGui::PopStyleColor();

        // Right-click → per-effect actions, headed by the effect's NAME so there's
        // no doubt which one you're acting on (Chroma Key vs Chroma Melt, etc.).
        if (ImGui::BeginPopupContextItem("##fxrowctx")) {
            ImGui::TextDisabled("%s", entry_name);
            ImGui::Separator();
            if (ImGui::MenuItem("Duplicate")) dup_idx = i;
            if (ImGui::MenuItem("Copy")) fx_clip_copy(se, false);
            if (ImGui::MenuItem("Paste after", nullptr, false, fx_clip_can_paste(brick)))
                paste_idx = i;
            ImGui::Separator();
            if (ImGui::MenuItem("Delete")) del_idx = i;
            ImGui::EndPopup();
        }

        // Duration mini-bar
        ImGui::SameLine(0.f, 6.f);
        {
            // One handle is active at a time, so a single "gesture changed
            // something" flag is enough to push undo once per drag. s_bar_handle
            // latches which edge the press grabbed (1=left, 2=right) so the drag
            // stays on it even if the mouse races past the other edge.
            static bool s_bar_edited = false;
            static int  s_bar_handle = 0;
            float rel_end_eff = (se.rel_end <= 0.f) ? brick_dur : se.rel_end;
            ImVec2 cp = ImGui::GetCursorScreenPos();
            float x0  = cp.x;
            float y0  = cp.y + 8.f;
            float bh  = row_h - 16.f;
            float bar_w = ImGui::GetContentRegionAvail().x - del_btn_reserve;
            if (bar_w < 10.f) bar_w = 10.f;

            // Reserve the whole bar as a single item so the layout grows cleanly
            // — manual SetCursorScreenPos-then-InvisibleButton handle positioning
            // tripped ImGui's "SetCursorPos extends boundaries" check every frame.
            // Edge hit-testing is done from the mouse X instead.
            ImGui::InvisibleButton("##durbar", {bar_w, row_h});
            bool bar_act = ImGui::IsItemActive();
            float rx0 = x0 + (se.rel_start / brick_dur) * bar_w;
            float rx1 = x0 + (rel_end_eff  / brick_dur) * bar_w;
            float mx  = ImGui::GetIO().MousePos.x;

            // On press, latch the nearer edge — but only if the click is actually
            // near one (within 8 px), so clicking the bar's middle does nothing.
            if (ImGui::IsItemActivated()) {
                float dlft = fabsf(mx - rx0), drgt = fabsf(mx - rx1);
                if (dlft <= 8.f && dlft <= drgt)      s_bar_handle = 1;
                else if (drgt <= 8.f)                 s_bar_handle = 2;
                else                                  s_bar_handle = 0;
            }
            // Drag maps to the absolute mouse position on the bar — never
            // accumulate per-frame deltas: rel_end == 0 is the "full duration"
            // sentinel, and delta-from-sentinel re-snaps to full every frame,
            // gluing the right handle in place for any slow drag (the old bug).
            float mouse_t = (mx - x0) / bar_w * brick_dur;
            if (bar_act && s_bar_handle && ImGui::IsMouseDragging(0)) {
                if (s_bar_handle == 1) {
                    float ns = fmaxf(0.f, fminf(mouse_t, rel_end_eff - 0.1f));
                    if (ns != se.rel_start) { se.rel_start = ns; s_bar_edited = true; }
                } else {
                    // Right handle; the last 3% snaps to "full" (rel_end=0).
                    float ne = (mouse_t >= brick_dur * 0.97f)
                        ? 0.f
                        : fmaxf(se.rel_start + 0.1f, fminf(mouse_t, brick_dur));
                    if (ne != se.rel_end) { se.rel_end = ne; s_bar_edited = true; }
                }
            }
            if (ImGui::IsItemDeactivated()) {
                if (s_bar_edited) { history_push(state, "Multi-FX: adjust timing"); s_bar_edited = false; }
                s_bar_handle = 0;
            }
            // recompute active region after a possible edit this frame
            rel_end_eff = (se.rel_end <= 0.f) ? brick_dur : se.rel_end;
            rx0 = x0 + (se.rel_start / brick_dur) * bar_w;
            rx1 = x0 + (rel_end_eff  / brick_dur) * bar_w;

            // Track background, active region, and edge handles (raw draw).
            dl->AddRectFilled({x0, y0}, {x0 + bar_w, y0 + bh}, kit::fade(kit::color::raised, 0.78f), 2.f);
            ImU32 bar_col = sel ? kit::fade(kit::color::warn, 0.86f) : kit::fade(kit::color::warn, 0.71f);
            dl->AddRectFilled({rx0, y0}, {rx1, y0 + bh}, bar_col, 2.f);
            bool near_edge = ImGui::IsItemHovered() &&
                (fabsf(mx - rx0) <= 8.f || fabsf(mx - rx1) <= 8.f);
            if (near_edge || s_bar_handle) {
                ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
                dl->AddLine({rx0, y0}, {rx0, y0 + bh}, kit::hex(0xFFFFFF, 0.78f), 1.6f);
                dl->AddLine({rx1, y0}, {rx1, y0 + bh}, kit::hex(0xFFFFFF, 0.78f), 1.6f);
            }
        }

        // Delete button
        ImGui::SameLine(0.f, 4.f);
        if (kit::button("x", {.height = kit::metric::row_small})) del_idx = i;

        ImGui::PopID();
    }

    // Apply pending swap / delete
    if (swap_a >= 0) {
        std::swap(brick.fx_chain[swap_a], brick.fx_chain[swap_b]);
        if (brick.fx_chain_selected == swap_a) brick.fx_chain_selected = swap_b;
        else if (brick.fx_chain_selected == swap_b) brick.fx_chain_selected = swap_a;
        history_push(state, "Multi-FX: reorder");
    }
    if (del_idx >= 0)      fx_chain_delete(state, brick, del_idx);
    if (dup_idx >= 0)      fx_chain_duplicate(state, brick, dup_idx);
    if (paste_idx >= 0)    fx_chain_paste(state, brick, paste_idx);
    else if (paste_append) fx_chain_paste(state, brick, -1);

    if (brick.fx_chain.empty()) {
        kit::gap(12.f);
        kit::text_wrapped(kit::Text::Caption, "No effects yet — use 'Add Effect' above.", kit::color::text_2);
        glass_host_layout(state, brick, w, b_ti);
        return;
    }

    // ── Parameters for selected sub-effect ────────────────────────────────
    // Default to the FIRST entry instead of "nothing selected": chains built
    // by an agent (add_multifx_brick) or loaded from disk arrive with
    // fx_chain_selected = -1, and the old early-return rendered the list with
    // NO parameter section — on a solo brick that read as "params don't work"
    // (the welded flow masked it because interactive adds select as they go).
    if (brick.fx_chain_selected < 0 ||
        brick.fx_chain_selected >= (int)brick.fx_chain.size())
        brick.fx_chain_selected = 0;
    int si = brick.fx_chain_selected;
    Clip& clip = brick.fx_chain[si];   // named 'clip' so generated includes work

    kit::gap(8.f); kit::divider(0.f, 0.f); kit::gap(8.f);

    if (clip.clip_type == ClipType::BodyFX) {
        // ── BodyFX sub-effect params ──────────────────────────────────────
        const BodyFXInfo* bfi = body_fx_find_info(clip.body_fx_type);
        kit::text(kit::Text::Caption, bfi ? bfi->name : "Body FX", kit::color::ok);
        ImGui::SameLine(0.f, 12.f);
        {
            float re = (clip.rel_end <= 0.f) ? brick_dur : clip.rel_end;
            char dlbl[32]; snprintf(dlbl, sizeof(dlbl), "%.1fs – %.1fs", clip.rel_start, re);
            kit::text(kit::Text::Caption, dlbl, kit::color::text_2);
        }
        kit::gap(4.f);
        if (bfi) {
            kit::text(kit::Text::Caption, bfi->tagline, kit::color::text_2);
        }
        kit::gap(6.f);
        float sw = w;
        kit::group_label("Amount");
        ImGui::SetNextItemWidth(sw);
        kit::slider("##mfx_bfx_amt", &clip.body_fx_amount, 0.f, 1.f, "%.2f");
        if (ImGui::IsItemDeactivatedAfterEdit()) history_push(state, "Multi-FX Body FX: amount");
        ui_slider_home(state, &clip.body_fx_amount, 1.f, "Body FX amount");
        if (bfi && bfi->n_params > 0) {
            kit::gap(4.f);
            for (int pi = 0; pi < bfi->n_params && pi < 4; ++pi) {
                const BodyFXParamDef& pd = bfi->params[pi];
                char pid[32]; snprintf(pid, sizeof(pid), "##mfxbfxp%d", pi);
                kit::group_label(pd.label);
                ImGui::SetNextItemWidth(sw);
                kit::slider(pid, &clip.body_fx_params[pi], pd.min_val, pd.max_val, "%.3f");
                if (ImGui::IsItemDeactivatedAfterEdit()) history_push(state, "Multi-FX Body FX: param");
                ui_slider_home(state, &clip.body_fx_params[pi], pd.default_val, pd.label);
                kit::gap(2.f);
            }
        }
        kit::gap(6.f);
        ImGui::PushStyleColor(ImGuiCol_Text, kit::color::text_2);
        ImGui::TextUnformatted("Masks are sourced from the video clip on this track.");
        ImGui::TextUnformatted("Run 'Process Masks' on the video clip if the effect is invisible.");
        ImGui::PopStyleColor();
    } else {
        // ── Regular Effect params ─────────────────────────────────────────
        ImU32 ac = fx_type_accent(clip.fx_type);
        kit::text(kit::Text::Caption, fx_type_display(clip.fx_type), ac);
        ImGui::SameLine(0.f, 12.f);
        {
            float rel_end_eff = (clip.rel_end <= 0.f) ? brick_dur : clip.rel_end;
            char dur_lbl[32];
            snprintf(dur_lbl, sizeof(dur_lbl), "%.1fs – %.1fs", clip.rel_start, rel_end_eff);
            kit::text(kit::Text::Caption, dur_lbl, kit::color::text_2);
        }
        kit::gap(4.f);

        float sw = w;

        // Every keyframable sub-effect param routes through the shared kf_slider
        // (diamond toggle + prev/next nav + autokey). `clip` is the chain
        // sub-effect; its start/end are synced to the brick in fx_coupling_tick
        // so keys set here share the brick-relative time-base the renderer reads.
        auto kfs = [&](const char* prop, const char* lbl, float* v,
                       float mn, float mx, const char* fmt) {
            kf_slider(state, clip, b_ti, b_ci, prop, lbl, v, mn, mx, fmt);
        };
        auto kfb = [&](const char* prop, const char* lbl, float* v, float* beat,
                       float mn, float mx, const char* fmt) {
            beat_slider(state, clip, b_ti, b_ci, prop, lbl, v, beat, mn, mx, fmt);
        };

        switch (clip.fx_type) {
            case FXType::Glitch:
                kfs("fx_glitch_chroma", "Chroma Shift", &clip.fx_glitch_chroma, 0.f, 30.f, "%.1f px");
                kit::gap(4.f);
                kfs("fx_glitch_jitter", "Row Jitter", &clip.fx_glitch_jitter, 0.f, 1.f, "%.2f");
                kit::gap(4.f);
                kfs("fx_glitch_corruption", "Block Corruption", &clip.fx_glitch_corruption, 0.f, 1.f, "%.2f");
                kit::gap(4.f);
                kfs("fx_glitch_corruption_bleed", "Layer Bleed", &clip.fx_glitch_corruption_bleed, 0.f, 1.f, "%.2f");
                break;

            case FXType::ZoomPunch:
                kfs("fx_zoom_strength", "Punch Strength", &clip.fx_zoom_strength, 0.f, 0.5f, "%.2f");
                kit::gap(4.f);
                kfs("fx_zoom_decay", "Decay", &clip.fx_zoom_decay, 0.05f, 0.5f, "%.2fs");
                kit::gap(4.f);
                kfs("fx_zoom_shake", "Shake", &clip.fx_zoom_shake, 0.f, 1.f, "%.2f");
                break;

            case FXType::LightLeak:
                kfs("fx_leak_intensity", "Intensity", &clip.fx_leak_intensity, 0.f, 1.f, "%.2f");
                kit::gap(4.f);
                kfs("fx_leak_speed", "Speed", &clip.fx_leak_speed, 0.f, 4.f, "%.1f");
                break;

            case FXType::VHS:
                kfs("fx_vhs_noise", "Noise", &clip.fx_vhs_noise, 0.f, 1.f, "%.2f");
                kit::gap(4.f);
                kfs("fx_vhs_bleed", "Chroma Bleed", &clip.fx_vhs_bleed, 0.f, 20.f, "%.1f px");
                kit::gap(4.f);
                kfs("fx_vhs_tracking", "Tracking", &clip.fx_vhs_tracking, 0.f, 1.f, "%.2f");
                break;

            case FXType::Datamosh:
                kfs("fx_datamosh_intensity", "Intensity", &clip.fx_datamosh_intensity, 0.f, 1.f, "%.2f");
                kit::gap(4.f);
                // Spread isn't keyframable (no registry entry) — raw slider.
                kit::group_label("Spread");
                ImGui::SetNextItemWidth(sw);
                kit::slider("##mdmspread", &clip.fx_datamosh_spread, 0.f, 1.f, "%.2f");
                if (ImGui::IsItemDeactivatedAfterEdit()) history_push(state, "Multi-FX Datamosh: spread");
                ui_slider_home(state, &clip.fx_datamosh_spread,
                               struct_field_default(clip, &clip.fx_datamosh_spread), "Datamosh spread");
                break;

            case FXType::ChromaKey: {
                kfs("fx_chroma_key_r", "Key Color R", &clip.fx_chroma_key_r, 0.f, 1.f, "%.2f");
                kit::gap(4.f);
                kfs("fx_chroma_key_g", "Key Color G", &clip.fx_chroma_key_g, 0.f, 1.f, "%.2f");
                kit::gap(4.f);
                kfs("fx_chroma_key_b", "Key Color B", &clip.fx_chroma_key_b, 0.f, 1.f, "%.2f");
                kit::gap(4.f);
                kfs("fx_chroma_key_threshold", "Threshold", &clip.fx_chroma_key_threshold, 0.f, 1.f, "%.2f");
                kit::gap(4.f);
                kfs("fx_chroma_key_softness", "Softness", &clip.fx_chroma_key_softness, 0.f, 0.5f, "%.2f");
                break;
            }

            case FXType::ChromaMelt: {
                kfs("fx_chroma_melt_r", "Melt Color R", &clip.fx_chroma_melt_r, 0.f, 1.f, "%.2f");
                kit::gap(4.f);
                kfs("fx_chroma_melt_g", "Melt Color G", &clip.fx_chroma_melt_g, 0.f, 1.f, "%.2f");
                kit::gap(4.f);
                kfs("fx_chroma_melt_b", "Melt Color B", &clip.fx_chroma_melt_b, 0.f, 1.f, "%.2f");
                kit::gap(4.f);
                kfs("fx_chroma_melt_threshold", "Threshold", &clip.fx_chroma_melt_threshold, 0.f, 1.f, "%.2f");
                kit::gap(4.f);
                kfs("fx_chroma_melt_persist", "Trail", &clip.fx_chroma_melt_persist, 0.f, 0.98f, "%.2f");
                break;
            }

            case FXType::ChromaEcho: {
                kfs("fx_chroma_echo_r", "Echo Color R", &clip.fx_chroma_echo_r, 0.f, 1.f, "%.2f");
                kit::gap(4.f);
                kfs("fx_chroma_echo_g", "Echo Color G", &clip.fx_chroma_echo_g, 0.f, 1.f, "%.2f");
                kit::gap(4.f);
                kfs("fx_chroma_echo_b", "Echo Color B", &clip.fx_chroma_echo_b, 0.f, 1.f, "%.2f");
                kit::gap(4.f);
                kfs("fx_chroma_echo_threshold", "Threshold", &clip.fx_chroma_echo_threshold, 0.f, 1.f, "%.2f");
                kit::gap(4.f);
                kfs("fx_chroma_echo_persist", "Echo", &clip.fx_chroma_echo_persist, 0.f, 0.98f, "%.2f");
                break;
            }

            case FXType::ChromaFrame: {
                kfs("fx_chroma_frame_r", "Key Color R", &clip.fx_chroma_frame_r, 0.f, 1.f, "%.2f");
                kit::gap(4.f);
                kfs("fx_chroma_frame_g", "Key Color G", &clip.fx_chroma_frame_g, 0.f, 1.f, "%.2f");
                kit::gap(4.f);
                kfs("fx_chroma_frame_b", "Key Color B", &clip.fx_chroma_frame_b, 0.f, 1.f, "%.2f");
                kit::gap(4.f);
                kfs("fx_chroma_frame_threshold", "Threshold", &clip.fx_chroma_frame_threshold, 0.f, 1.f, "%.2f");
                kit::gap(4.f);
                kfs("fx_chroma_frame_taps", "Taps", &clip.fx_chroma_frame_taps, 1.f, 8.f, "%.0f");
                kit::gap(4.f);
                kfs("fx_chroma_frame_spacing", "Spacing", &clip.fx_chroma_frame_spacing, 0.02f, 0.5f, "%.2fs");
                kit::gap(4.f);
                kfs("fx_chroma_frame_falloff", "Falloff", &clip.fx_chroma_frame_falloff, 0.3f, 0.98f, "%.2f");
                break;
            }

            case FXType::Grade:
                if (kit::checkbox("Color Grade##mfx", &clip.fx_color_on))
                    history_push(state, "Multi-FX Grade");
                if (clip.fx_color_on) {
                    kfs("fx_brightness", "Brightness", &clip.fx_brightness, -1.f, 1.f, "%.2f");
                    kfs("fx_contrast",   "Contrast",   &clip.fx_contrast, 0.5f, 2.f, "%.2f");
                    kfs("fx_saturation", "Saturation", &clip.fx_saturation, 0.f, 2.f, "%.2f");
                    kfs("fx_hue",        "Hue",        &clip.fx_hue, -180.f, 180.f, "%.0f\xc2\xb0");
                }
                break;

            case FXType::Blur:
                if (kit::checkbox("Blur##mfx", &clip.fx_blur_on))
                    history_push(state, "Multi-FX Blur");
                if (clip.fx_blur_on)
                    kfs("fx_blur", "Radius", &clip.fx_blur, 0.f, 20.f, "%.1f px");
                break;

            case FXType::Vignette:
                if (kit::checkbox("Vignette##mfx", &clip.fx_vignette_on))
                    history_push(state, "Multi-FX Vignette");
                if (clip.fx_vignette_on)
                    kfs("fx_vignette", "Strength", &clip.fx_vignette, 0.f, 1.f, "%.2f");
                break;

            // Shader FX — generated inspector covers these
#include "generated/fx_ui_inspector.h"

            default:
                kit::text_wrapped(kit::Text::Caption, "No parameters for this effect.", kit::color::text_2);
                break;
        }

    }

    // Beat sync source for the whole brick — the pulse is computed per-brick
    // (app.cpp accum_multifx_effects), so the "B" buttons above need a source
    // chosen here to actually do anything.
    beat_sync_source_ui(state, brick, w);

    glass_host_layout(state, brick, w, b_ti);

    kit::gap(12.f); kit::divider(0.f, 0.f); kit::gap(8.f);
    if (track.locked) ImGui::BeginDisabled();
    if (kit::button("Delete Video Multi-FX brick")) {
        if (track.locked) ImGui::EndDisabled();
        track.clips.erase(track.clips.begin() + b_ci);
        if (state.selected_track == b_ti && state.selected_clip == b_ci)
            state.selected_clip = -1;
        else if (state.selected_track == b_ti && state.selected_clip > b_ci)
            --state.selected_clip;
        history_push(state, "Delete Multi-FX clip");
        return;
    }
    if (track.locked) ImGui::EndDisabled();
}

// ── Audio Multi-FX chain panel ────────────────────────────────────────────────

void panel_audio_multifx(AppState& state, float w) {
    panel_audio_multifx_for(state, w, state.selected_track, state.selected_clip);
}

void panel_audio_multifx_for(AppState& state, float w, int b_ti, int b_ci) {
    if (b_ti < 0 || b_ti >= (int)state.tracks.size()) return;
    Track& track = state.tracks[b_ti];
    if (b_ci < 0 || b_ci >= (int)track.clips.size()) return;
    Clip& brick = track.clips[b_ci];
    if (brick.clip_type != ClipType::AudioMultiFX) return;

    kit::gap(8.f);
    kit::text(kit::Text::Caption, "Audio Multi-FX", kit::color::ok);
    ImGui::SameLine(0.f, 8.f);
    bool is_glass = fx_clip_is_glass(state, b_ti, brick);
    kit::text(kit::Text::Caption, is_glass ? "GLASS" : "GLOBAL", is_glass ? kit::color::accent
                                                  : kit::color::accent);
    ImGui::PushStyleColor(ImGuiCol_Text, kit::color::text_2);
    ImGui::TextWrapped("%s  \xc2\xb7  %.2fs \xe2\x80\x93 %.2fs  \xc2\xb7  %d effect%s \xc2\xb7 played live",
        track.name.c_str(), brick.start, brick.end,
        (int)brick.fx_chain.size(), brick.fx_chain.size() == 1 ? "" : "s");
    ImGui::PopStyleColor();
    kit::gap(4.f); kit::divider(0.f, 0.f); kit::gap(8.f);

    float sw = w;
    int remove_idx = -1, move_up = -1, move_dn = -1, dup_idx = -1, paste_idx = -1;
    bool paste_append = false;
    for (int i = 0; i < (int)brick.fx_chain.size(); ++i) {
        Clip& se = brick.fx_chain[(size_t)i];
        ImGui::PushID(31000 + i);
        bool selrow = brick.fx_chain_selected == i;
        if (ImGui::Selectable(fx_type_display(se.fx_type), selrow, 0, {sw - 70.f, 0.f}))
            brick.fx_chain_selected = i;
        // Right-click → per-effect actions, headed by the effect's NAME (no confusion).
        if (ImGui::BeginPopupContextItem("##afxrowctx")) {
            ImGui::TextDisabled("%s", fx_type_display(se.fx_type));
            ImGui::Separator();
            if (ImGui::MenuItem("Duplicate")) dup_idx = i;
            if (ImGui::MenuItem("Copy")) fx_clip_copy(se, true);
            if (ImGui::MenuItem("Paste after", nullptr, false, fx_clip_can_paste(brick)))
                paste_idx = i;
            ImGui::Separator();
            if (ImGui::MenuItem("Delete")) remove_idx = i;
            ImGui::EndPopup();
        }
        ImGui::SameLine(sw - 62.f);
        if (kit::button("^") && i > 0) move_up = i;
        ImGui::SameLine(0.f, 2.f);
        if (kit::button("v") && i + 1 < (int)brick.fx_chain.size()) move_dn = i;
        ImGui::SameLine(0.f, 6.f);
        if (kit::button("\xc3\x97")) remove_idx = i;
        ImGui::PopID();
    }
    if (fx_clip_can_paste(brick)) {
        if (kit::button("Paste FX")) paste_append = true;
    }
    if (move_up > 0) {
        std::swap(brick.fx_chain[move_up], brick.fx_chain[move_up - 1]);
        brick.fx_chain_selected = move_up - 1;
        history_push(state, "Audio Multi-FX: reorder");
    } else if (move_dn >= 0) {
        std::swap(brick.fx_chain[move_dn], brick.fx_chain[move_dn + 1]);
        brick.fx_chain_selected = move_dn + 1;
        history_push(state, "Audio Multi-FX: reorder");
    }
    if (remove_idx >= 0)   fx_chain_delete(state, brick, remove_idx);
    if (dup_idx >= 0)      fx_chain_duplicate(state, brick, dup_idx);
    if (paste_idx >= 0)    fx_chain_paste(state, brick, paste_idx);
    else if (paste_append) fx_chain_paste(state, brick, -1);

    // Default to the first entry — see the video Multi-FX panel note (agent-
    // built / freshly loaded chains arrive with fx_chain_selected = -1).
    if (brick.fx_chain_selected < 0 ||
        brick.fx_chain_selected >= (int)brick.fx_chain.size())
        brick.fx_chain_selected = 0;
    int si = brick.fx_chain_selected;
    if (brick.fx_chain.empty()) { kit::gap(8.f); return; }
    Clip& se = brick.fx_chain[(size_t)si];

    kit::gap(8.f); kit::divider(0.f, 0.f); kit::gap(6.f);
    // Full settings for the selected entry — the SAME page as a standalone brick,
    // including voice-convert model picker + conversion controls (the condensed
    // audio_chain_entry_params_ui is now only the bus chain's inline editor). The
    // VC host is the audio clip this chain rides on: track b_ti, the brick span.
    audio_fx_settings_ui(state, w, se.fx_type, se.audio_fx, b_ti, brick.start, brick.end);

    kit::gap(12.f); kit::divider(0.f, 0.f); kit::gap(8.f);
    if (track.locked) ImGui::BeginDisabled();
    if (kit::button("Delete Audio Multi-FX brick")) {
        if (track.locked) ImGui::EndDisabled();
        track.clips.erase(track.clips.begin() + b_ci);
        if (state.selected_track == b_ti && state.selected_clip == b_ci)
            state.selected_clip = -1;
        else if (state.selected_track == b_ti && state.selected_clip > b_ci)
            --state.selected_clip;
        history_push(state, "Delete Audio Multi-FX clip");
        return;
    }
    if (track.locked) ImGui::EndDisabled();
}

// Shared param widgets for one audio chain entry — used by the Audio
// Multi-FX brick panel and the bus chain editor.
void audio_chain_entry_params_ui(AppState& state, Clip& se, float sw) {
    AudioFX& fx = se.audio_fx;
    auto slider = [&](const char* id, const char* lbl, float* v, float lo, float hi,
                      const char* fmt, const char* hist) {
        kit::group_label(lbl);
        ImGui::SetNextItemWidth(sw);
        kit::slider(id, v, lo, hi, fmt);
        if (ImGui::IsItemDeactivatedAfterEdit()) history_push(state, hist);
        ui_slider_home(state, v, struct_field_default(se, v), hist);
        kit::gap(4.f);
    };
    switch (se.fx_type) {
        case FXType::AudioAutotune: {
            static const char* keys[] = {"C","C#","D","D#","E","F","F#","G","G#","A","A#","B"};
            static const char* scales[] = {"Major","Minor","Chromatic"};
            kit::group_label("Key");
            ImGui::SetNextItemWidth(sw * 0.5f);
            if (ImGui::Combo("##at_key", &fx.autotune_key, keys, 12))
                history_push(state, "Autotune: key");
            ImGui::SameLine();
            ImGui::SetNextItemWidth(sw * 0.45f);
            if (ImGui::Combo("##at_scale", &fx.autotune_scale, scales, 3))
                history_push(state, "Autotune: scale");
            kit::gap(4.f);
            slider("##at_speed", "Glide (0 = hard snap)", &fx.autotune_speed,
                   0.f, 100.f, "%.0f ms", "Autotune: speed");
            break;
        }
        case FXType::AudioPitch:
            slider("##p_semi", "Pitch", &fx.pitch_semitones, -24.f, 24.f,
                   "%+.0f st", "Pitch: semitones");
            break;
        case FXType::AudioFormant:
            slider("##f_shift", "Character", &fx.formant_shift, -1.f, 1.f,
                   "%.2f", "Formant: shift");
            break;
        case FXType::AudioDelay:
            slider("##d_time", "Time",     &fx.delay_time,     0.01f, 2.f,   "%.2f s", "Delay: time");
            slider("##d_fb",   "Feedback", &fx.delay_feedback, 0.f,   0.95f, "%.2f",   "Delay: feedback");
            slider("##d_mix",  "Mix",      &fx.delay_mix,      0.f,   1.f,   "%.2f",   "Delay: mix");
            break;
        case FXType::AudioReverb:
            slider("##r_room", "Room", &fx.reverb_room, 0.f, 1.f, "%.2f", "Reverb: room");
            slider("##r_damp", "Damp", &fx.reverb_damp, 0.f, 1.f, "%.2f", "Reverb: damp");
            slider("##r_mix",  "Mix",  &fx.reverb_mix,  0.f, 1.f, "%.2f", "Reverb: mix");
            break;
        default: break;
    }
    // Brick dry/wet for this chain entry (1 = full effect, 0 = dry bypass).
    slider("##e_mix", "Dry / Wet", &fx.mix, 0.f, 1.f, "%.2f", "Audio FX: dry/wet");
}

// ── Body FX library / toolbox ─────────────────────────────────────────────────

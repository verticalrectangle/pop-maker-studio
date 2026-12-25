// Shape clips and script clips.
#include "inspector.h"
#include "canvas.h"
#include "../filepicker.h"
#include "../history.h"
#include "../script_clip.h"
#include "../script_runtime.h"
#include "../shape.h"
#include <imgui_internal.h>
#include <algorithm>
#include <cmath>
#include <filesystem>

using namespace kit;

// ── Shape ────────────────────────────────────────────────────────────────────

static float clip_time(const Rows& r) { return snap_to_frame(r.s.playhead, (int)tl_fps(r.s)) - r.c.start; }
static float key_tolerance(const Rows& r) { return 0.5f / std::max(1.f, tl_fps(r.s)); }

// One of the shape's colors, with its own keyframes.
static void shape_color(Rows& r, const char* slot, const char* label) {
    Clip& c = r.c;
    const float t = clip_time(r), tol = key_tolerance(r);
    auto it = c.shape_color_tracks.find(slot);
    const bool animated = it != c.shape_color_tracks.end() && !it->second.empty();
    const int on = animated ? it->second.find_nearest(t, tol) : -1;
    ShapeStyle now = c.eval_style(r.s.playhead);
    float rgba[4];
    std::copy_n(shape_style_color_slot(now, slot), 4, rgba);
    ColorEvent e = color_field(label, rgba, {.alpha = true, .key = on >= 0 ? Key::On : animated ? Key::Animated : Key::Off});
    if (e.changed) {
        std::copy_n(rgba, 4, shape_style_color_slot(c.shape_style, slot));
        if (on >= 0) std::copy_n(rgba, 4, it->second.keys[(size_t)on].v);
        else if (animated) it->second.set(t, rgba);
    }
    if (e.committed) history_push(r.s, "Edit " + plain(label));
    if (e.key_toggle && on >= 0) {
        it->second.keys.erase(it->second.keys.begin() + on);
        if (it->second.empty()) c.shape_color_tracks.erase(it);
        history_push(r.s, "Remove keyframe: " + plain(label));
    } else if (e.key_toggle) {
        c.shape_color_tracks[slot].set(t, rgba);
        history_push(r.s, "Add keyframe: " + plain(label));
    }
}

// A keyframe that has no row of its own: jump to it or delete it.
// Returns true when it should go.
static bool key_row(Rows& r, int id, float time, const char* label, const float* rgba = nullptr) {
    ImGui::PushID(id);
    const float w = ImGui::GetContentRegionAvail().x;
    ImGui::SetNextItemAllowOverlap();
    if (ImGui::InvisibleButton("##go", {w, metric::row})) seek_to(r.s, r.c.start + time);
    const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
    const bool here = std::fabs(clip_time(r) - time) < key_tolerance(r);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (here || ImGui::IsItemHovered()) dl->AddRectFilled(a, b, here ? color::accent_soft : color::hover, radius::s);
    tip("Go to this moment");
    float x = a.x + 8.f;
    if (rgba) {
        dl->AddRectFilled({x, a.y + 7.f}, {x + 14.f, a.y + 21.f}, ImGui::ColorConvertFloat4ToU32({rgba[0], rgba[1], rgba[2], 1.f}), radius::s);
        x += 22.f;
    }
    char t[24];
    snprintf(t, sizeof t, "%.2f s", time);
    draw_text(dl, Text::NumSmall, {x, a.y}, {x + 54.f, b.y}, color::text_3, t);
    draw_text(dl, Text::Label, {x + 56.f, a.y}, {b.x - 32.f, b.y}, color::text, label);
    ImGui::SetCursorScreenPos({b.x - 26.f, a.y + 2.f});
    const bool del = icon_button("##del", ico::x, "Delete keyframe", {.size = 24.f, .icon_size = 14.f});
    ImGui::PopID();
    return del;
}

void inspect_shape(Rows& r) {
    Clip& c = r.c;
    AppState& s = r.s;
    ShapeStyle& st = c.shape_style;
    const float out_h = output_px_height(s);
    auto part = [&](const char* title, bool* on, bool open_first) {
        const bool before = *on, open = section(title, open_first, on);
        if (*on != before) history_push(s, std::string(title) + (*on ? " on" : " off"));
        return open;
    };

    r.transform();
    r.key_pct("opacity", "Opacity", &c.opacity);
    const bool pen = canvas_shape_pen_active();
    if (button(pen ? "Drawing: Esc finishes" : "Edit points", {.icon = ico::pen_nib, .width = -1.f, .tip = "Move, add and remove points on the canvas", .shortcut = "P", .disabled = pen}))
        canvas_request_shape_pen();
    gap(space::xs);

    if (part("Fill", &st.fill_on, true)) shape_color(r, "fill_col", "Color##fill");
    if (part("Outline", &st.stroke_on, true)) {
        shape_color(r, "stroke_col", "Color##line");
        r.value("Thickness", &st.stroke_width, 0.001f * out_h, 0.05f * out_h, "%.0f px", out_h);
        r.key_pct("shape_stroke_width_mul", "Times", &c.shape_stroke_width_mul, 10.f, 500.f);
        r.toggle("Close the outline", &c.shape_path.closed, "Connects the last point to the first");
    }
    if (section("Second color", false)) {
        static constexpr const char* kModes[] = {"None", "Across", "From the center", "Every color in turn"};
        r.pick("Blend", &st.grad_mode, kModes);
        if (st.grad_mode == 1 || st.grad_mode == 2) shape_color(r, "grad_col2", "Color##second");
        if (st.grad_mode == 1) r.value("Angle", &st.grad_angle, 0.f, 360.f, "%.0f°");
        float* slots[] = {st.fill_col, st.grad_col2};
        static constexpr const char* kSlots[] = {"First", "Second"};
        if (palette_button("shape_palette", slots, kSlots)) history_push(s, "Shape palette");
    }
    if (part("Glow", &st.glow_on, false)) {
        shape_color(r, "glow_col", "Color##glow");
        r.value("Spread", &st.glow_radius, 0.f, 0.1f * out_h, "%.0f px", out_h);
        r.value_pct("Strength", &st.glow_intensity, 0.f, 300.f);
    }
    if (section("Draw and repeat", false)) {
        r.key_pct("shape_stroke_length", "Drawn", &c.shape_stroke_length);
        r.key("shape_mirror_fold", "Copies", &c.shape_mirror_fold, 1.f, 16.f, "%.0f");
        r.key("shape_mirror_reflect", "Mirrored", &c.shape_mirror_reflect, 0.f, 1.f, "%.0f");
    }
    if (section("Change over time", false)) {
        text_wrapped(Text::Caption, "Save the outline at two moments and it changes from one into the other.", color::text_3);
        if (button("Save outline here", {.icon = ico::diamond, .width = -1.f, .tip = "At the playhead"})) {
            c.shape_path_keys.set(clip_time(r), c.eval_path(s.playhead));
            history_push(s, "Save outline keyframe");
        }
        int gone = -1;
        for (int i = 0; i < (int)c.shape_path_keys.keys.size(); ++i) {
            char label[32];
            snprintf(label, sizeof label, "Outline, %d points", c.shape_path_keys.keys[(size_t)i].path.size());
            if (key_row(r, i, c.shape_path_keys.keys[(size_t)i].time, label)) gone = i;
        }
        if (gone >= 0) {
            c.shape_path_keys.keys.erase(c.shape_path_keys.keys.begin() + gone);
            history_push(s, "Delete outline keyframe");
        }
        static constexpr struct { const char* slot; const char* name; } kSlots[] = {{"fill_col", "Fill"}, {"stroke_col", "Outline color"}, {"grad_col2", "Second color"}, {"glow_col", "Glow"}};
        const char* gone_slot = nullptr;
        for (int k = 0; k < 4; ++k) {
            auto it = c.shape_color_tracks.find(kSlots[k].slot);
            if (it == c.shape_color_tracks.end()) continue;
            for (int i = 0; i < (int)it->second.keys.size(); ++i)
                if (key_row(r, 1000 * (k + 1) + i, it->second.keys[(size_t)i].time, kSlots[k].name, it->second.keys[(size_t)i].v)) { gone = i; gone_slot = kSlots[k].slot; }
        }
        if (gone_slot) {
            auto it = c.shape_color_tracks.find(gone_slot);
            it->second.keys.erase(it->second.keys.begin() + gone);
            if (it->second.empty()) c.shape_color_tracks.erase(it);
            history_push(s, "Delete color keyframe");
        }
        const bool any = !c.shape_path_keys.empty() || !c.shape_color_tracks.empty();
        if (any && button("Delete all of these", {.kind = Kind::Ghost, .icon = ico::trash})) {
            c.shape_path_keys.keys.clear();
            c.shape_color_tracks.clear();
            history_push(s, "Delete shape keyframes");
        }
    }
    section_stretch(r);
    section_fade(r);
}

// ── Script ───────────────────────────────────────────────────────────────────

void inspect_script(Rows& r) {
    Clip& c = r.c;
    AppState& s = r.s;
    const std::string key = script_clip_key(r.ti, r.ci);

    std::string wrong, details;
    for (const ScriptClipReport& rep : script_clip_reports(s)) {
        if (rep.key != key || rep.errors.empty()) continue;
        const std::string at = script_error_place(rep.errors.front());
        wrong = script_error_words(rep.errors.front()) + (at.empty() ? "" : "\n" + at);
        for (const ScriptError& e : rep.errors) {
            const std::string where = script_error_place(e);
            details += (details.empty() ? "" : "\n") + (where.empty() ? "" : where + ": ") + e.message;
        }
    }
    if (!wrong.empty()) {
        notice(Note::Error, wrong.c_str());
        if (button("Copy the full message", {.kind = Kind::Ghost, .icon = ico::copy, .tip = details.c_str()})) ImGui::SetClipboardText(details.c_str());
    }

    r.transform();
    r.key_pct("opacity", "Opacity", &c.opacity);
    gap(space::xs);

    // The settings of a lyric video have their own tab.
    if (!c.script_path.starts_with("pms:typography/") && section("Script")) {
        const bool builtin = c.script_path.starts_with("pms:");
        prop_label("File");
        const std::string name = c.script_path.empty() ? "Choose a file" : builtin ? "Built in" : std::filesystem::path(c.script_path).filename().string();
        if (button((name + "###file").c_str(), {.icon = ico::file_code, .width = -1.f, .tip = builtin ? "Comes with the app. Choose a file to use your own script." : c.script_path.c_str()})) {
            std::string p = filepicker_open("Choose a script", "JavaScript", "*.js *.mjs");
            if (!p.empty()) {
                c.script_path = p;
                script_clip_invalidate(key);
                history_push(s, "Choose script");
            }
        }
        // Applied when the field loses focus and the text is valid; a half
        // typed value would only make the script fail.
        static char s_settings[4096];
        const ImGuiID field = ImGui::GetID("##settings");
        static std::string s_shown_for, s_shown;
        if (ImGui::GetActiveID() != field && (s_shown_for != key || s_shown != c.script_params)) {
            snprintf(s_settings, sizeof s_settings, "%s", c.script_params.c_str());
            s_shown_for = key;
            s_shown = c.script_params;
        }
        group_label("Settings for the script");
        input_multiline("##settings", s_settings, sizeof s_settings, {ImGui::GetContentRegionAvail().x, 84.f});
        tip("Written as JSON, for example {\"speed\": 2}");
        if (ImGui::IsItemDeactivatedAfterEdit() && c.script_params != s_settings) {
            c.script_params = s_shown = s_settings;
            script_clip_invalidate(key);
            history_push(s, "Edit script settings");
        }
        if (!builtin && !c.script_path.empty() && button("Load again", {.kind = Kind::Ghost, .icon = ico::arrow_clockwise, .tip = "Reads the file from disk again"})) script_clip_invalidate(key);
    }
    section_stretch(r);
    section_fade(r);
}

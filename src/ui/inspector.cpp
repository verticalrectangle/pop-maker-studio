#include "inspector.h"
#include "commands.h"
#include "../filepicker.h"
#include "../history.h"
#include "../runtime_fx.h"
#include <imgui_internal.h>
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <iterator>

using namespace kit;

std::string plain(const char* label) { return {label, (size_t)(ImGui::FindRenderedTextEnd(label) - label)}; }

// ── Rows ─────────────────────────────────────────────────────────────────────

// How the value moves between keyframes, under the row whose key is selected.
static void easing_row(Rows& r, const char* prop) {
    AppState& s = r.s;
    if (s.kf_sel_track != r.ti || s.kf_sel_clip != r.ci || s.kf_sel_source != r.chain || s.kf_sel_prop != prop || s.kf_sel_idx < 0) return;
    auto it = r.c.ktracks.find(prop);
    if (it == r.c.ktracks.end() || s.kf_sel_idx >= (int)it->second.keys.size()) return;
    Keyframe& k = it->second.keys[(size_t)s.kf_sel_idx];
    static constexpr InterpType kTypes[] = {InterpType::Linear, InterpType::EaseIn, InterpType::EaseOut, InterpType::EaseBoth, InterpType::Hold};
    static constexpr const char* kNames[] = {"Steady", "Starts slow", "Ends slow", "Smooth", "Jumps at the next keyframe"};
    int v = (int)(std::find(std::begin(kTypes), std::end(kTypes), k.interp) - kTypes);
    prop_label("  Motion", "How the value moves from the selected keyframe to the next one");
    ImGui::PushID(prop);
    if (select("##ease", &v, kNames)) {
        k.interp = kTypes[v];
        // Size is stored as two tracks with keys at the same times.
        const std::string p = prop;
        const char* twin = p == "scale_x" ? "scale_y" : p == "scale_y" ? "scale_x" : nullptr;
        if (auto t = twin ? r.c.ktracks.find(twin) : r.c.ktracks.end(); t != r.c.ktracks.end())
            if (int i = t->second.find_nearest(k.time, 0.02f); i >= 0) t->second.keys[(size_t)i].interp = k.interp;
        history_push(s, "Keyframe motion");
    }
    ImGui::PopID();
}

bool Rows::key(const char* prop, const char* label, float* v, float lo, float hi, const char* fmt, float disp, const char* prop2) {
    bool changed = kf_slider(s, c, ti, ci, prop, label, v, lo, hi, fmt, disp, prop2);
    easing_row(*this, prop);
    return changed;
}

bool Rows::value_def(const char* label, float* v, float lo, float hi, float def, const char* fmt, float disp, const char* tip_text) {
    PropEvent e = prop(label, v, {.min = lo, .max = hi, .def = def, .fmt = fmt, .scale = disp, .tip = tip_text});
    if (e.committed) history_push(s, (e.reset ? "Reset " : "Edit ") + plain(label));
    return e.changed;
}

bool Rows::value(const char* label, float* v, float lo, float hi, const char* fmt, float disp, const char* tip_text) {
    return value_def(label, v, lo, hi, struct_field_default(c, v), fmt, disp, tip_text);
}

bool Rows::toggle(const char* label, bool* v, const char* tip_text) {
    if (!kit::toggle(label, v, tip_text)) return false;
    history_push(s, plain(label) + (*v ? " on" : " off"));
    return true;
}

bool Rows::choice(const char* label, int* v, std::initializer_list<Seg> items) {
    prop_label(label);
    if (!segmented(label, v, items)) return false;
    history_push(s, "Edit " + plain(label));
    return true;
}

bool Rows::pick(const char* label, int* v, std::span<const char* const> items) {
    prop_label(label);
    ImGui::PushID(label);
    const bool hit = select("##pick", v, items);
    ImGui::PopID();
    if (hit) history_push(s, "Edit " + plain(label));
    return hit;
}

bool Rows::color(const char* label, float* rgb, bool alpha) {
    // The colour a fresh clip has in the same field.
    static const Clip s_fresh{};
    const ptrdiff_t off = (const char*)rgb - (const char*)&c;
    const float* def = off >= 0 && off + (ptrdiff_t)(4 * sizeof(float)) <= (ptrdiff_t)sizeof(Clip) ? (const float*)((const char*)&s_fresh + off) : nullptr;
    ColorEvent e = color_field(label, rgb, {.alpha = alpha, .def = def});
    if (e.committed) history_push(s, (e.reset ? "Reset " : "Edit ") + plain(label));
    return e.changed;
}

bool Rows::key_color(const char* prefix, const char* label, float* r, float* g, float* b) {
    const std::string props[3] = {std::string(prefix) + "_r", std::string(prefix) + "_g", std::string(prefix) + "_b"};
    float* v[3] = {r, g, b};
    const float t = snap_to_frame(s.playhead, (int)tl_fps(s)) - c.start, tol = 0.5f / std::max(1.f, tl_fps(s));
    auto first = c.ktracks.find(props[0]);
    const bool animated = first != c.ktracks.end() && !first->second.empty();
    const bool on_key = animated && first->second.find_nearest(t, tol) >= 0;
    float rgb[3];
    for (int i = 0; i < 3; ++i) rgb[i] = animated ? c.eval_prop(props[i], s.playhead) : *v[i];

    ColorEvent e = color_field(label, rgb, {.key = on_key ? Key::On : animated ? Key::Animated : Key::Off});
    auto set_key = [&](int i, float value) {
        PropTrack& tr = c.ktracks[props[i]];
        if (int k = tr.find_nearest(t, tol); k >= 0) tr.keys[(size_t)k].value = value; else tr.set(t, value);
    };
    if (e.changed)
        for (int i = 0; i < 3; ++i) { *v[i] = rgb[i]; if (animated) set_key(i, rgb[i]); }
    if (e.committed) history_push(s, "Edit " + plain(label));
    if (e.key_toggle && on_key) {
        for (const std::string& p : props)
            if (auto it = c.ktracks.find(p); it != c.ktracks.end()) {
                it->second.remove_at(t, tol);
                if (it->second.empty()) c.ktracks.erase(it);
            }
        history_push(s, "Remove keyframe: " + plain(label));
    } else if (e.key_toggle) {
        for (int i = 0; i < 3; ++i) set_key(i, rgb[i]);
        s.kf_sel_track = ti; s.kf_sel_clip = ci; s.kf_sel_source = chain;
        s.kf_sel_prop = props[0];
        s.kf_sel_idx = c.ktracks[props[0]].find_nearest(t, tol);
        if (chain >= 0) kf_reveal_lane(s, ti, ci, c);
        history_push(s, "Add keyframe: " + plain(label));
    }
    return e.changed;
}

// ── Shared sections ──────────────────────────────────────────────────────────

void Rows::transform() {
    float size = (c.scale_x + c.scale_y) * 0.5f;
    if (key("scale_x", "Size", &size, 1.f, 400.f, "%.0f%%", 100.f, "scale_y")) c.scale_x = c.scale_y = size;
    key_pct("pos_x", "X", &c.pos_x, -100.f, 200.f);
    key_pct("pos_y", "Y", &c.pos_y, -100.f, 200.f);
    key("rotation", "Rotation", &c.rotation, -180.f, 180.f, "%.1f°");
}

void Rows::fades() {
    const float longest = std::clamp(c.end - c.start, 0.1f, 4.f);
    value("Fade in", &c.fade_in, 0.f, longest, "%.2f s");
    value("Fade out", &c.fade_out, 0.f, longest, "%.2f s");
}

void section_fade(Rows& r) {
    if (section("Fade", false)) r.fades();
}

void section_stretch(Rows& r) {
    if (!section("Stretch", false)) return;
    ImGui::PushID("stretch");       // Width animates the same track as Size
    r.key("scale_x", "Width", &r.c.scale_x, 0.f, 400.f, "%.0f%%", 100.f);
    r.key("scale_y", "Height", &r.c.scale_y, 0.f, 400.f, "%.0f%%", 100.f);
    ImGui::PopID();
}

void section_custom_effect(Rows& r) {
    Clip& c = r.c;
    if (c.runtime_fx_id.empty()) return;
    const RuntimeFXDef* def = runtime_fx_find(c.runtime_fx_id);
    if (!section("Custom effect")) return;
    if (def) {
        c.runtime_fx_params.resize(def->params.size());
        text(Text::Label, def->name);
        r.key_pct("runtime_fx_amount", "Amount", &c.runtime_fx_amount);
        for (size_t i = 0; i < def->params.size(); ++i) {
            const RuntimeFXParam& p = def->params[i];
            r.value_def(p.label.c_str(), &c.runtime_fx_params[i], p.min_val, p.max_val, p.default_val, "%.2f");
        }
    } else {
        notice(Note::Error, "This effect is not installed on this computer, so the clip shows without it.");
    }
    if (button("Remove custom effect", {.kind = Kind::Ghost, .icon = ico::trash})) {
        c.runtime_fx_id.clear();
        c.runtime_fx_params.clear();
        c.runtime_fx_amount = 1.f;
        history_push(r.s, "Remove custom effect");
    }
}

bool section_text_style(Rows& r) {
    ::TextStyle& t = r.c.ts;
    bool edited = false;
    auto part = [&](const char* title, bool* on) {
        const bool before = *on, open = section(title, false, on);
        if (*on != before) { history_push(r.s, plain(title) + (*on ? " on" : " off")); edited = true; }
        return open;
    };
    if (part("Shadow", &t.shadow_enabled)) {
        ImGui::PushID("shadow");
        edited |= r.color("Color", t.shadow_col, true);
        edited |= r.value("Sideways", &t.shadow_ox, -20.f, 20.f, "%.0f px");
        edited |= r.value("Down", &t.shadow_oy, -20.f, 20.f, "%.0f px");
        ImGui::PopID();
    }
    if (part("Outline", &t.stroke_enabled)) {
        ImGui::PushID("outline");
        edited |= r.color("Color", t.stroke_col, true);
        edited |= r.value("Thickness", &t.stroke_w, 0.5f, 10.f, "%.1f px");
        ImGui::PopID();
    }
    if (part("Glow", &t.glow_enabled)) {
        ImGui::PushID("glow");
        edited |= r.color("Color", t.glow_col, true);
        edited |= r.value("Spread", &t.glow_r, 1.f, 30.f, "%.0f px");
        ImGui::PopID();
    }
    if (part("Box", &t.bg_enabled)) {
        ImGui::PushID("box");
        edited |= r.color("Color", t.bg_col, true);
        edited |= r.value("Space beside", &t.bg_pad_x, 0.f, 40.f, "%.0f px");
        edited |= r.value("Space above", &t.bg_pad_y, 0.f, 40.f, "%.0f px");
        edited |= r.value("Round corners", &t.bg_corner, 0.f, 20.f, "%.0f px");
        ImGui::PopID();
    }
    return edited;
}

// ── Header ───────────────────────────────────────────────────────────────────

bool inspector_header(AppState& s) {
    Track& track = s.tracks[(size_t)s.selected_track];
    Clip& clip = track.clips[(size_t)s.selected_clip];
    const bool media = clip.clip_type == ClipType::Video || clip.clip_type == ClipType::Audio;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float w = ImGui::GetContentRegionAvail().x, bw = (media ? 4.f : 3.f) * 28.f, tx = p.x + 12.f, tr = p.x + w - bw - 6.f;

    dl->AddRectFilled({p.x, p.y + 4.f}, {p.x + 3.f, p.y + 36.f}, clip_type_color(clip.clip_type), 1.5f);
    std::string name = clip_display_name(clip);
    if (media && !clip.text.empty()) name = std::filesystem::path(clip.text).filename().string();
    char info[128];
    snprintf(info, sizeof info, "%.2f s from %s on %s", clip.end - clip.start, fmt_time_short(clip.start).c_str(), track.name.c_str());
    ImGui::Dummy({w - bw - 6.f, 40.f});
    bool cut = draw_text(dl, Text::Strong, {tx, p.y}, {tr, p.y + 21.f}, color::text, name);
    cut |= draw_text(dl, Text::Caption, {tx, p.y + 20.f}, {tr, p.y + 38.f}, color::text_3, info);
    if (cut) tip((name + "\n" + info).c_str());

    ImGui::BeginDisabled(track.locked);
    ImGui::SetCursorScreenPos({p.x + w - bw, p.y + 6.f});
    if (media) {
        const bool video = clip.clip_type == ClipType::Video;
        if (icon_button("swap", ico::swap, "Replace file, keep every edit", {.icon_size = 16.f})) {
            std::string path = filepicker_open(video ? "Replace video" : "Replace audio", video ? "Video, image or audio" : "Audio",
                                               video ? "*.mp4 *.mov *.mkv *.webm *.avi *.png *.jpg *.jpeg *.webp *.mp3 *.wav *.flac *.aac"
                                                     : "*.mp3 *.wav *.flac *.aac *.ogg *.m4a");
            if (!path.empty()) { clip.text = path; history_push(s, "Replace file"); }
        }
        ImGui::SameLine(0.f, 0.f);
    }
    if (icon_button("split", ico::scissors, "Split at playhead", {.shortcut = "S", .icon_size = 16.f})) command_run(s, "clip.split");
    ImGui::SameLine(0.f, 0.f);
    if (icon_button("dup", ico::copy, "Duplicate", {.shortcut = "Ctrl+D", .icon_size = 16.f})) command_run(s, "clip.duplicate");
    ImGui::SameLine(0.f, 0.f);
    const bool del = icon_button("del", ico::trash, "Delete", {.shortcut = "Del", .icon_size = 16.f});
    ImGui::EndDisabled();
    ImGui::SetCursorScreenPos({p.x, p.y + 48.f});
    if (del) { command_run(s, "clip.delete"); return false; }   // `clip` is gone
    if (track.locked) notice(Note::Info, "This track is locked. Unlock it in the timeline to edit its clips.");
    return !track.locked;
}

// ── Several clips ────────────────────────────────────────────────────────────

bool inspector_is_multi(const AppState& s) { return s.clip_selection.size() > 1; }

namespace {
struct Shared {
    AppState& s;
    std::vector<Clip*> clips;

    // One row over every clip that has the property. Clips where it is
    // animated keep their keyframes and are left out. `unset` is what a stored 0 stands for.
    void row(const char* label, const char* prop_name, std::initializer_list<float Clip::*> fields, float lo, float hi, const char* fmt, float disp, float unset = 0.f) {
        std::vector<Clip*> still;
        auto shown = [&](float x) { return x == 0.f ? unset : x; };
        for (Clip* c : clips) if (auto it = c->ktracks.find(prop_name); it == c->ktracks.end() || it->second.empty()) still.push_back(c);
        if (still.empty()) {
            prop_label(label);
            text(Text::Caption, "Animated in every clip", color::text_3);
            return;
        }
        float Clip::* f = *fields.begin();
        float v = shown(still[0]->*f);
        const bool mixed = std::any_of(still.begin(), still.end(), [&](Clip* c) { return std::fabs(shown(c->*f) - v) > 1e-4f; });
        char note[96] = "";
        if (still.size() < clips.size())
            snprintf(note, sizeof note, "%d of these clips animate this and keep their keyframes", (int)(clips.size() - still.size()));
        static const Clip s_fresh{};
        PropEvent e = prop(label, &v, {.min = lo, .max = hi, .def = shown(s_fresh.*f), .fmt = fmt, .scale = disp, .tip = *note ? note : nullptr, .mixed = mixed});
        if (e.changed) for (Clip* c : still) for (auto field : fields) c->*field = v;
        if (e.committed) {
            char h[96];
            snprintf(h, sizeof h, "%s %s on %d clips", e.reset ? "Reset" : "Edit", label, (int)still.size());
            history_push(s, h);
        }
    }
};
}  // namespace

void inspector_multi(AppState& s) {
    std::vector<Clip*> all;
    int locked = 0;
    float from = 1e9f, to = 0.f;
    for (auto [ti, ci] : s.clip_selection) {
        if (ti < 0 || ti >= (int)s.tracks.size() || ci < 0 || ci >= (int)s.tracks[(size_t)ti].clips.size()) continue;
        Clip& c = s.tracks[(size_t)ti].clips[(size_t)ci];
        from = std::min(from, c.start);
        to = std::max(to, c.end);
        if (s.tracks[(size_t)ti].locked) ++locked; else all.push_back(&c);
    }
    const int total = (int)all.size() + locked;

    char title[64], info[96];
    snprintf(title, sizeof title, "%d clips selected", total);
    snprintf(info, sizeof info, "%s to %s", fmt_time_short(from).c_str(), fmt_time_short(to).c_str());
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float w = ImGui::GetContentRegionAvail().x;
    dl->AddRectFilled({p.x, p.y + 4.f}, {p.x + 3.f, p.y + 36.f}, color::accent, 1.5f);
    ImGui::Dummy({w - 90.f, 40.f});
    draw_text(dl, Text::Strong, {p.x + 12.f, p.y}, {p.x + w - 90.f, p.y + 21.f}, color::text, title);
    draw_text(dl, Text::Caption, {p.x + 12.f, p.y + 20.f}, {p.x + w - 90.f, p.y + 38.f}, color::text_3, info);
    ImGui::SetCursorScreenPos({p.x + w - 56.f, p.y + 6.f});
    const bool dup = icon_button("dup", ico::copy, "Duplicate all", {.shortcut = "Ctrl+D", .icon_size = 16.f, .disabled = all.empty()});
    ImGui::SameLine(0.f, 0.f);
    const bool del = icon_button("del", ico::trash, "Delete all", {.shortcut = "Del", .icon_size = 16.f, .disabled = all.empty()});
    ImGui::SetCursorScreenPos({p.x, p.y + 48.f});
    if (locked) {
        char m[96];
        snprintf(m, sizeof m, "%d of them %s on a locked track and will not change.", locked, locked == 1 ? "is" : "are");
        notice(Note::Info, m);
    }

    auto group = [&](const char* name, auto has) {
        Shared g{s, {}};
        for (Clip* c : all) if (has(*c)) g.clips.push_back(c);
        if (!g.clips.empty()) {
            char h[80];
            if ((int)g.clips.size() == total) snprintf(h, sizeof h, "%s", name);
            else snprintf(h, sizeof h, "%s: %d of %d clips", name, (int)g.clips.size(), total);
            group_label(h);
            ImGui::PushID(name);
        }
        return g;
    };
    using T = ClipType;
    if (auto g = group("Picture", [](const Clip& c) { return clip_is_videolike_type(c.clip_type) || c.clip_type == T::Shape || c.clip_type == T::Script || c.clip_type == T::Background; }); !g.clips.empty()) {
        g.row("Size", "scale_x", {&Clip::scale_x, &Clip::scale_y}, 1.f, 400.f, "%.0f%%", 100.f);
        g.row("X", "pos_x", {&Clip::pos_x}, -100.f, 200.f, "%.0f%%", 100.f);
        g.row("Y", "pos_y", {&Clip::pos_y}, -100.f, 200.f, "%.0f%%", 100.f);
        g.row("Rotation", "rotation", {&Clip::rotation}, -180.f, 180.f, "%.1f°", 1.f);
        ImGui::PopID();
    }
    if (auto g = group("Text", [](const Clip& c) { return c.clip_type == T::Text || c.clip_type == T::Lyrics || c.clip_type == T::Subtitle; }); !g.clips.empty()) {
        g.row("Text size", "font_size", {&Clip::font_size}, 0.01f * output_px_height(s), 0.5f * output_px_height(s), "%.0f px", output_px_height(s), 0.055f);
        g.row("X", "sub_pos_x", {&Clip::sub_pos_x}, 0.f, 100.f, "%.0f%%", 100.f);
        g.row("Line width", "sub_wrap_w", {&Clip::sub_wrap_w}, 10.f, 100.f, "%.0f%%", 100.f);
        ImGui::PopID();
    }
    if (auto g = group("Visibility", [](const Clip& c) { return clip_is_videolike_type(c.clip_type) || c.clip_type == T::Shape || c.clip_type == T::Script || c.clip_type == T::Background || c.clip_type == T::Text || c.clip_type == T::Lyrics || c.clip_type == T::Subtitle; }); !g.clips.empty()) {
        g.row("Opacity", "opacity", {&Clip::opacity}, 0.f, 100.f, "%.0f%%", 100.f);
        ImGui::PopID();
    }
    auto sounds = [](const Clip& c) { return c.clip_type == T::Audio || c.clip_type == T::Record || (c.clip_type == T::Video && !is_image_path(c.text)); };
    if (auto g = group("Sound", sounds); !g.clips.empty()) {
        g.row("Volume", "volume", {&Clip::volume}, 0.f, 200.f, "%.0f%%", 100.f);
        g.row("Pan", "pan", {&Clip::pan}, -100.f, 100.f, "%.0f", 100.f);
        ImGui::PopID();
    }
    if (auto g = group("Fade", [&](const Clip& c) { return sounds(c) || clip_is_videolike_type(c.clip_type) || c.clip_type == T::Shape || c.clip_type == T::Script || c.clip_type == T::Background || c.clip_type == T::Text; }); !g.clips.empty()) {
        g.row("Fade in", "fade_in", {&Clip::fade_in}, 0.f, 4.f, "%.2f s", 1.f);
        g.row("Fade out", "fade_out", {&Clip::fade_out}, 0.f, 4.f, "%.2f s", 1.f);
        ImGui::PopID();
    }
    gap(space::s);
    text_wrapped(Text::Caption, "A change here applies to all of these clips. \"Mixed\" means they differ now.", color::text_3);
    if (dup) command_run(s, "clip.duplicate");
    else if (del) command_run(s, "clip.delete");
}

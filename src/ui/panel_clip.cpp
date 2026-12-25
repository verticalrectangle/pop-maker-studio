// The inspector for content clips. Kinds with a lot of their own live in
// inspector_*.cpp; video, image, audio and bus clips are here.
#include "panel_clip.h"
#include "inspector.h"
#include "panel_fx.h"
#include "../body_fx.h"
#include "../history.h"
#include <algorithm>
#include <cmath>
#include <filesystem>

using namespace kit;

static bool has_selection(const AppState& s) {
    return s.selected_track >= 0 && s.selected_track < (int)s.tracks.size() && s.selected_clip >= 0 &&
           s.selected_clip < (int)s.tracks[(size_t)s.selected_track].clips.size();
}

// Playback speed. Effects attached to the clip stretch with it.
static void section_speed(Rows& r) {
    if (!section("Speed", false)) return;
    Clip& c = r.c;
    const float before = c.speed;
    static constexpr float kSteps[] = {0.25f, 0.5f, 1.f, 1.5f, 2.f, 4.f};
    // Up to 100x for screen recordings; the logarithmic track keeps most of
    // its travel in the everyday range.
    PropEvent e = prop("Speed", &c.speed, {.min = 0.25f, .max = 100.f, .def = 1.f, .fmt = "%.2f×", .log = true});
    int step = -1;
    for (int i = 0; i < 6; ++i) if (std::fabs(c.speed - kSteps[i]) < 0.005f) step = i;
    prop_label("Common");
    if (segmented("##steps", &step, {{"¼"}, {"½"}, {"1"}, {"1½"}, {"2"}, {"4"}})) { c.speed = kSteps[step]; e.committed = true; }
    if (std::fabs(c.speed - before) > 1e-5f) rescale_glass_bricks(r.s, r.ti, r.ci, c.speed / before);
    if (e.committed) history_push(r.s, e.reset ? "Reset Speed" : "Edit Speed");
}

// Crop, mirror and quarter turns, one click each.
static void picture_actions(Rows& r) {
    Clip& c = r.c;
    AppState& s = r.s;
    const bool cropping = s.crop_edit_track == r.ti && s.crop_edit_clip == r.ci;
    const float w = ImGui::GetContentRegionAvail().x - 3.f * (metric::row + space::xs);
    if (button(cropping ? "Finish cropping###crop" : "Crop###crop", {.kind = cropping ? Kind::Primary : Kind::Secondary, .icon = ico::crop, .width = w})) {
        s.crop_edit_track = cropping ? -1 : r.ti;
        s.crop_edit_clip = cropping ? -1 : r.ci;
    }
    ImGui::SameLine(0.f, space::xs);
    if (icon_button("fliph", ico::flip_horizontal, "Mirror left and right", {.selected = c.flip_h})) { c.flip_h = !c.flip_h; history_push(s, "Mirror"); }
    ImGui::SameLine(0.f, space::xs);
    if (icon_button("flipv", ico::flip_vertical, "Mirror top and bottom", {.selected = c.flip_v})) { c.flip_v = !c.flip_v; history_push(s, "Mirror upside down"); }
    ImGui::SameLine(0.f, space::xs);
    if (icon_button("turn", ico::arrow_clockwise, "Turn a quarter")) {
        c.rotation = std::fmod(c.rotation + 90.f + 180.f, 360.f) - 180.f;
        c.ktracks.erase("rotation");
        history_push(s, "Turn a quarter");
    }
    gap(space::xs);
}

static void section_crop(Rows& r) {
    if (!section("Crop edges", false)) return;
    Clip& c = r.c;
    // A sliver always stays visible.
    auto side = [&](const char* label, float* v, const float* opposite) { r.value_pct(label, v, 0.f, std::max(1.f, 95.f - *opposite * 100.f)); };
    side("Left", &c.crop_l, &c.crop_r);
    side("Right", &c.crop_r, &c.crop_l);
    side("Top", &c.crop_t, &c.crop_b);
    side("Bottom", &c.crop_b, &c.crop_t);
    if (c.has_crop() && button("Show the whole picture", {.kind = Kind::Ghost, .icon = ico::arrow_counter_clockwise})) {
        c.crop_l = c.crop_t = c.crop_r = c.crop_b = 0.f;
        history_push(r.s, "Remove crop");
    }
}

static void inspect_video(Rows& r) {
    Clip& c = r.c;
    std::string ext = std::filesystem::path(c.text).extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char x) { return (char)std::tolower(x); });
    const bool still = is_image_path(c.text) && ext != ".gif", silent = is_image_path(c.text);
    r.transform();
    r.key_pct("opacity", "Opacity", &c.opacity);
    if (!silent) r.key_pct("volume", "Volume", &c.volume, 0.f, 200.f);
    picture_actions(r);
    section_fade(r);
    if (!still) section_speed(r);
    section_crop(r);
    section_stretch(r);
    if (!silent && section("Sound", false)) {
        r.key("pan", "Pan", &c.pan, -100.f, 100.f, "%.0f", 100.f);
        noise_tool(r.s, c.text);
    }
    if (section("Background", false)) background_tool(r.s, r.ti, r.ci);
    if (!silent && section("Lyrics, subtitles, vocals", false)) speech_tools(r.s, c.text, false);
}

static void inspect_audio(Rows& r) {
    Clip& c = r.c;
    r.key_pct("volume", "Volume", &c.volume, 0.f, 200.f);
    r.key("pan", "Pan", &c.pan, -100.f, 100.f, "%.0f", 100.f);
    r.fades();
    gap(space::xs);
    if (section("Lyrics, subtitles, vocals##audio")) speech_tools(r.s, c.text, false);
    if (section("Clean up", false)) noise_tool(r.s, c.text);
    section_speed(r);
}

// Mixes the tracks below it, down to the next bus.
static void inspect_bus(Rows& r) {
    int tracks = 0, with_sound = 0;
    for (int t = r.ti + 1; t < (int)r.s.tracks.size(); ++t) {
        bool bus = false, sound = false;
        for (const Clip& c : r.s.tracks[(size_t)t].clips) {
            bus |= c.clip_type == ClipType::Bus;
            sound |= c.clip_type == ClipType::Audio || c.clip_type == ClipType::Video;
        }
        if (bus) break;
        ++tracks;
        with_sound += sound;
    }
    char m[128];
    if (!tracks) snprintf(m, sizeof m, "There are no tracks below it yet. It changes the sound of the tracks under it.");
    else snprintf(m, sizeof m, "Changes the sound of the %d track%s below it, %d with sound, for as long as this clip lasts.", tracks, tracks == 1 ? "" : "s", with_sound);
    text_wrapped(Text::Caption, m, color::text_3);
    r.value_pct("Volume", &r.c.volume, 0.f, 200.f);
    gap(space::xs);
    group_label("Effects");
    audio_chain_editor(r);
}

static void inspect_body_effect(Rows& r) {
    if (const BodyFXInfo* info = body_fx_find_info(r.c.body_fx_type)) text_wrapped(Text::Caption, info->tagline, color::text_3);
    body_effect_rows(r);
    // The person is cut out of the video this effect sits on.
    const auto& clips = r.s.tracks[(size_t)r.ti].clips;
    int video = -1;
    for (int i = 0; i < (int)clips.size() && video < 0; ++i)
        if (clips[(size_t)i].clip_type == ClipType::Video && clips[(size_t)i].end > r.c.start && clips[(size_t)i].start < r.c.end) video = i;
    group_label("Finding the person");
    if (video < 0) notice(Note::Warn, "There is no video under this effect. Move it onto a clip with a person in it.");
    else background_tool(r.s, r.ti, video);
    effect_target_section(r);
}

void panel_clip(AppState& s, float) {
    if (inspector_is_multi(s)) { inspector_multi(s); return; }
    if (!has_selection(s)) { empty_state(ico::cursor_click, "Nothing selected", "Click a clip in the timeline to change it."); return; }
    if (!inspector_header(s) || !has_selection(s)) return;
    Rows r{s, s.tracks[(size_t)s.selected_track].clips[(size_t)s.selected_clip], s.selected_track, s.selected_clip};
    const ClipType kind = r.c.clip_type;
    switch (kind) {
        case ClipType::Text:        inspect_text(r); break;
        case ClipType::Lyrics:
        case ClipType::Subtitle:    inspect_lines(r); return;       // may have moved the clip
        case ClipType::Video:       inspect_video(r); break;
        case ClipType::Audio:       inspect_audio(r); break;
        case ClipType::Record:      inspect_microphone(r); return;
        case ClipType::VideoRecord: inspect_camera(r); return;
        case ClipType::Bus:         inspect_bus(r); return;
        case ClipType::BodyFX:      inspect_body_effect(r); return;
        case ClipType::Shape:       inspect_shape(r); break;
        case ClipType::Script:      inspect_script(r); break;
        default: return;                                            // effects and backdrops: panel_fx.cpp
    }
    section_custom_effect(r);
}

void panel_face_filters(AppState& s, float) {
    if (!has_selection(s) || s.tracks[(size_t)s.selected_track].clips[(size_t)s.selected_clip].clip_type != ClipType::VideoRecord) {
        empty_state(ico::smiley, "Pick a camera clip", "Face filters go on what your camera records.");
        return;
    }
    Rows r{s, s.tracks[(size_t)s.selected_track].clips[(size_t)s.selected_clip], s.selected_track, s.selected_clip};
    face_filter_cards(r);
}

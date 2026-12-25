#include "export_ui.h"
#include "app.h"
#include "kit/kit.h"
#include "project_actions.h"
#include "render.h"
#include <cstdio>
#include <filesystem>
#include <thread>

namespace fs = std::filesystem;
using namespace kit;

static bool gpu_encoder_present() {
    static const bool present = fs::exists("/dev/dri/renderD128");
    return present;
}

// Where the export lands. A saved project exports next to its .pms; a song
// without a project gets a folder beside it.
struct ExportPaths { std::string mp4, gif, srt; };
static ExportPaths export_paths(const AppState& state) {
    fs::path base;
    if (!state.project_path.empty()) {
        base = fs::path(state.project_path).replace_extension();
    } else if (!state.audio_path.empty()) {
        fs::path audio(state.audio_path);
        base = audio.parent_path() / audio.stem() / audio.stem();
    } else {
        const char* home = std::getenv("HOME");
        base = fs::path(home ? home : ".") / "Videos" / "pop_maker_export";
    }
    return {base.string() + ".mp4", base.string() + ".gif", base.string() + ".srt"};
}

static void export_start(AppState& state) {
    ExportPaths p = export_paths(state);
    std::error_code ec;
    fs::create_directories(fs::path(p.mp4).parent_path(), ec);
    if (ec) {
        toast(Note::Error, "Could not create " + fs::path(p.mp4).parent_path().string());
        return;
    }
    state.out_mp4 = p.mp4;
    state.out_gif = p.gif;
    state.out_srt = p.srt;
    state.render_done = false;
    render_start_gl(state);
}

// Integrated loudness of the finished file, measured once per output with
// ffmpeg's ebur128: after the mix and the AAC encoder, so these are the numbers
// a platform's normalizer sees.
static void loudness_measure(AppState& state) {
    if (state.loudness_measuring || state.loudness_report_for == state.out_mp4) return;
    state.loudness_measuring  = true;
    state.loudness_report_for = state.out_mp4;
    state.loudness_report.clear();
    std::thread([&state, path = state.out_mp4]() {
        std::string cmd = "ffmpeg -nostats -hide_banner -i \"" + path +
                          "\" -map a:0 -filter:a ebur128=peak=true -f null - 2>&1";
        double lufs = -144.0, peak = -144.0;
        if (FILE* p = popen(cmd.c_str(), "r")) {
            // The summary is the last "I: ... LUFS" / "Peak: ... dBFS" pair.
            char line[512];
            while (fgets(line, sizeof(line), p)) {
                double v;
                if (sscanf(line, " I: %lf LUFS", &v) == 1) lufs = v;
                if (sscanf(line, " Peak: %lf dBFS", &v) == 1) peak = v;
            }
            pclose(p);
        }
        char rep[192] = "";
        if (lufs > -100.0) {
            const double over = lufs + 14.0;   // common platform target
            const char* verdict = over > 0.5 ? "Platforms will turn it down." : over < -0.5 ? "Quieter than the usual -14 LUFS." : "Right at the usual target.";
            snprintf(rep, sizeof(rep), "Loudness %.1f LUFS, peak %.1f dBTP. %s", lufs, peak, verdict);
        }
        state.loudness_report    = rep;
        state.loudness_measuring = false;
    }).detach();
}

static void platform_row(AppState& state) {
    static constexpr struct { RenderPlatform p; const char* name; } kPlatforms[] = {
        {RenderPlatform::Custom, "Anywhere"},       {RenderPlatform::TikTok, "TikTok"},
        {RenderPlatform::InstagramReels, "Reels"},  {RenderPlatform::YouTubeShorts, "Shorts"},
        {RenderPlatform::YouTube, "YouTube"},       {RenderPlatform::X, "X"},
    };
    for (auto& k : kPlatforms) {
        flow(k.name, &k == kPlatforms);
        if (chip(k.name, state.render_settings.platform == k.p)) state.render_settings.platform = k.p;
    }
    if (std::string w = render_platform_check(state); !w.empty()) notice(Note::Warn, "This platform expects another canvas shape. The export keeps the current one.");
}

static void video_options(AppState& state) {
    RenderSettings& rs = state.render_settings;
    group_label("Made for");
    platform_row(state);

    if (rs.platform == RenderPlatform::Custom) {
        group_label("Quality");
        static constexpr int kCrf[] = {28, 23, 18, 12};
        int q = -1;
        for (int i = 0; i < 4; ++i) if (rs.crf == kCrf[i]) q = i;
        if (segmented("##quality", &q, {{"Draft", 0, "Smallest file"}, {"Balanced"}, {"High"}, {"Master", 0, "Largest file, for further editing"}}))
            rs.crf = kCrf[q];
    }

    if (section("Encoder", false)) {
        const bool gpu = gpu_encoder_present();
        int enc = rs.use_vaapi && gpu ? 0 : 1;
        const Seg kinds[] = {{"Graphics card", 0, gpu ? "Many times faster" : "No supported graphics card found", !gpu},
                             {"Processor", 0, "Slower, slightly smaller files"}};
        prop_label("Encode with");
        if (segmented("##enc", &enc, kinds)) rs.use_vaapi = enc == 0;
        if (enc == 1) {
            // The hardware encoder runs at one speed; only x264 has presets.
            int speed = rs.preset == "slow" ? 1 : 0;
            prop_label("Speed");
            if (segmented("##speed", &speed, {{"Fast"}, {"Small file", 0, "Same quality, better compression, slower"}}))
                rs.preset = speed ? "slow" : "fast";
        }
    }
}

static void gif_options(AppState& state) {
    RenderSettings& rs = state.render_settings;
    static constexpr int kFps[] = {8, 12, 15, 24}, kScale[] = {25, 50, 75, 100};
    int f = -1, s = -1;
    for (int i = 0; i < 4; ++i) {
        if (rs.gif_fps == kFps[i]) f = i;
        if (rs.gif_scale == kScale[i]) s = i;
    }
    group_label("Frames per second");
    if (segmented("##giffps", &f, {{"8"}, {"12"}, {"15"}, {"24"}})) rs.gif_fps = kFps[f];
    group_label("Size");
    if (segmented("##gifscale", &s, {{"25%"}, {"50%"}, {"75%"}, {"100%"}})) rs.gif_scale = kScale[s];

    const int bw = state.format == OutputFormat::Horizontal ? 1920 : 1080;
    const int bh = state.format == OutputFormat::Vertical ? 1920 : 1080;
    const int w = bw * rs.gif_scale / 200 * 2, h = bh * rs.gif_scale / 200 * 2;
    char info[96];
    snprintf(info, sizeof(info), "%d x %d, no sound, about %.0f MB", w, h,
             (double)w * h * rs.gif_fps * state.duration * 0.5 / (1024.0 * 1024.0));
    text(Text::Caption, info, color::text_3);
}

// Tracks in the project; true when at least one will be in the file.
static bool contents(const AppState& state) {
    int included = 0, left_out = 0;
    for (const Track& t : state.tracks) {
        if (t.clips.empty()) continue;
        (t.visible && !t.muted ? included : left_out)++;
    }
    if (left_out == 0) return included > 0;
    char title[64];
    snprintf(title, sizeof(title), "%d hidden or muted track%s left out###left_out", left_out, left_out == 1 ? "" : "s");
    if (section(title, false))
        for (const Track& t : state.tracks) {
            if (t.clips.empty() || (t.visible && !t.muted)) continue;
            icon(t.visible ? ico::speaker_slash : ico::eye_slash, 14.f, color::text_3);
            ImGui::SameLine(0.f, space::s);
            text(Text::Caption, t.name.empty() ? "Unnamed track" : t.name, color::text_2);
        }
    return included > 0;
}

static void finished(AppState& state, const std::string& out) {
    std::string msg = fs::path(out).filename().string() + " is ready";
    if (notice(Note::Ok, msg.c_str(), "Show in folder")) reveal_in_files(out);
    if (!state.render_settings.gif_export) {
        loudness_measure(state);
        if (state.loudness_measuring) text(Text::Caption, "Measuring loudness", color::text_3);
        else if (!state.loudness_report.empty()) text_wrapped(Text::Caption, state.loudness_report, color::text_2);
    }
    const struct { const char* label; const std::string& path; } extra[] = {
        {"Vocals only", state.out_wav}, {"Subtitles file", state.out_srt}};
    bool first = true;
    for (auto& e : extra) {
        if (e.path.empty() || !fs::exists(e.path)) continue;
        if (!first) ImGui::SameLine(0.f, space::s);
        first = false;
        if (button(e.label, {.icon = ico::folder_open, .height = metric::row_small, .tip = "Show in folder"})) reveal_in_files(e.path);
    }
}

void draw_export_modal(AppState& state) {
    static bool s_open_when_done = false;
    static bool s_was_running    = false;
    RenderSettings& rs = state.render_settings;
    const std::string& out = rs.gif_export ? state.out_gif : state.out_mp4;

    // Runs with the sheet closed too: exports continue in the background.
    if (s_was_running && !state.render.running && !state.render_done && !state.show_export_modal &&
        state.render.stage.starts_with("Error"))
        toast(Note::Error, "The export did not finish", "Details", [&state] { state.show_export_modal = true; });
    if (s_was_running && !state.render.running && state.render_done) {
        if (s_open_when_done) open_file(out);
        if (!state.show_export_modal)
            toast(Note::Ok, fs::path(out).filename().string() + " is ready", "Show", [out] { reveal_in_files(out); });
    }
    s_was_running = state.render.running;

    if (!sheet_begin("##export", "Export", &state.show_export_modal, {.width = 520.f})) return;

    if (state.render.running) {
        gap(space::s);
        char pct[16];
        snprintf(pct, sizeof(pct), "%d%%", (int)(state.render.progress * 100.f));
        text(Text::Display, pct);
        char left[96];
        const int eta = (int)state.render.eta_secs;
        if (eta > 0) snprintf(left, sizeof(left), "%s, %d:%02d left", state.render.stage.c_str(), eta / 60, eta % 60);
        else         snprintf(left, sizeof(left), "%s", state.render.stage.c_str());
        text(Text::Label, left, color::text_2);
        gap(space::s);
        progress(ImGui::GetWindowDrawList(), ImGui::GetCursorScreenPos(), ImGui::GetContentRegionAvail().x, state.render.progress);
        gap(space::s);
        toggle("Open when finished##oof", &s_open_when_done);
        sheet_footer(120.f + space::s + 120.f);
        if (button("Cancel export", {.kind = Kind::Danger, .width = 120.f, .height = metric::row_large})) render_cancel();
        ImGui::SameLine(0.f, space::s);
        if (button("Hide", {.width = 120.f, .height = metric::row_large, .tip = "The export keeps running"})) state.show_export_modal = false;
        sheet_end();
        return;
    }

    if (state.render_done && !out.empty() && fs::exists(out)) finished(state, out);
    else if (state.render.stage.starts_with("Error"))
        notice(Note::Error, ("The export did not finish. " + state.render.stage).c_str());

    int kind = rs.gif_export ? 1 : 0;
    if (segmented("##kind", &kind, {{"Video", ico::film_strip, "MP4"}, {"Animated GIF", ico::gif}})) rs.gif_export = kind == 1;
    if (rs.gif_export) gif_options(state);
    else               video_options(state);
    const bool any = contents(state);

    gap(space::s);
    ExportPaths p = export_paths(state);
    const std::string& target = rs.gif_export ? p.gif : p.mp4;
    toggle("Open when finished##oof", &s_open_when_done);
    text(Text::Caption, (fs::exists(target) ? "Replaces " : "Saves to ") + target, color::text_3);

    sheet_footer(140.f);
    if (button("Export", {.kind = Kind::Primary, .icon = ico::export_, .width = 140.f, .height = metric::row_large,
                          .tip = any ? nullptr : "Nothing visible to export", .disabled = !any}))
        export_start(state);
    sheet_end();
}

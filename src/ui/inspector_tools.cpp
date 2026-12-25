// Jobs on a clip's file: lyrics, subtitles, vocals, noise, background, speech.
#include "inspector.h"
#include "panel_media.h"
#include "screens.h"
#include "../audio_fx.h"
#include "../bg_remove.h"
#include "../history.h"
#include "../noise_reduce.h"
#include "../proxy.h"
#include "../transcribe.h"
#include <cmath>
#include <map>

using namespace kit;

static void bar(float progress_value, const char* label) {
    progress(ImGui::GetWindowDrawList(), ImGui::GetCursorScreenPos(), ImGui::GetContentRegionAvail().x, progress_value);
    gap(space::s);
    if (label && *label) text(Text::Caption, label, color::text_2);
}

static bool tool(const char* label, Icon icon, const char* what, bool enabled) {
    return button(label, {.icon = icon, .width = -1.f, .tip = what, .disabled = !enabled});
}

static void job_progress(AppState& s) {
    const float p = s.pipeline.progress;
    char label[160];
    snprintf(label, sizeof label, "%s  %d%%", s.pipeline.message.empty() ? "Working" : s.pipeline.message.c_str(), (int)(p * 100.f));
    bar(p > 0.001f ? p : -1.f, label);
    if (button("Cancel##job", {.kind = Kind::Ghost, .icon = ico::x})) transcribe_cancel();
}

void speech_tools(AppState& s, const std::string& media, bool dry_vocal) {
    const bool busy = transcribe_running(), installed = speech_ready(), ready = !media.empty() && !busy && installed;
    if (!installed && notice(Note::Info, "Lyrics, subtitles and vocals need extra files.", "Settings")) s.show_settings_modal = true;
    auto job = [&](const char* label, Icon icon, const char* what, PipelineMode shown, PipelineMode run, void (*done)(AppState&)) {
        if (tool(label, icon, what, ready)) {
            if (done) s.pipeline_on_done = done;
            kick_pipeline(s, media, run);
        }
        if (busy && s.last_pipeline_mode == shown) job_progress(s);
    };
    job("Find the lyrics", ico::microphone_stage, "Turns singing into lyric clips, timed word by word", PipelineMode::Both,
        dry_vocal ? PipelineMode::TranscribeOnly : PipelineMode::Both, apply_subtitle_mode);
    job("Make subtitles", ico::subtitles, "Turns speech into subtitle clips, one per line", PipelineMode::TranscribeOnly, PipelineMode::TranscribeOnly, apply_subtitle_pipeline);
    if (!dry_vocal) job("Separate the vocals", ico::arrows_split, "Splits the sound into voice and music", PipelineMode::SeparateOnly, PipelineMode::SeparateOnly, nullptr);
}

void noise_tool(AppState& s, const std::string& media) {
    if (tool(s.noise_reduce_running ? "Reducing noise###noise" : "Reduce noise###noise", ico::waveform, "Removes room hum, fans and hiss", !media.empty() && !s.noise_reduce_running)) {
        s.noise_reduce_error.clear();
        noise_reduce_start(s, media);
    }
    if (s.noise_reduce_running) bar(s.noise_reduce_progress > 0.f ? s.noise_reduce_progress : -1.f, nullptr);
    else if (!s.noise_reduce_error.empty()) notice(Note::Error, s.noise_reduce_error.c_str());
    else if (!s.noise_reduce_output.empty()) notice(Note::Ok, "The cleaned-up sound is in use.");
}

void background_tool(AppState& s, int ti, int ci) {
    Clip& c = s.tracks[(size_t)ti].clips[(size_t)ci];
    const BgRemoveStatus status = c.bg_remove_status;

    // The canvas follows the frame being worked on and returns afterwards.
    static BgRemoveStatus s_prev = BgRemoveStatus::Idle;
    static std::pair<int, int> s_prev_clip{-1, -1};
    if (status == BgRemoveStatus::Processing && c.bg_remove_progress > 0.f)
        s.playhead = c.start + std::min(c.bg_remove_progress, 0.99f) * (c.end - c.start);
    else if (status == BgRemoveStatus::Ready && s_prev == BgRemoveStatus::Processing && s_prev_clip == std::pair{ti, ci}) seek_to(s, c.start);
    s_prev = status;
    s_prev_clip = {ti, ci};

    switch (status) {
        case BgRemoveStatus::WaitingForProxy: bar(-1.f, "Preparing the video"); return;
        case BgRemoveStatus::Processing: {
            char m[64];
            snprintf(m, sizeof m, "Removing the background  %d%%", (int)(c.bg_remove_progress * 100.f));
            bar(c.bg_remove_progress, c.bg_remove_progress < 0.f ? "Downloading what this needs" : m);
            return;
        }
        case BgRemoveStatus::Ready: {
            Rows r{s, c, ti, ci};
            r.value_pct("Edge", &c.bg_remove_softness, -100.f, 100.f, "Left keeps more of the person, right cuts closer");
            r.toggle("Only in an area", &c.bg_remove_box_on, "Keeps nothing outside the area");
            if (c.bg_remove_box_on) {
                r.value_pct("Left", &c.bg_remove_box_l, 0.f, c.bg_remove_box_r * 100.f - 1.f);
                r.value_pct("Right", &c.bg_remove_box_r, c.bg_remove_box_l * 100.f + 1.f, 100.f);
                r.value_pct("Top", &c.bg_remove_box_t, 0.f, c.bg_remove_box_b * 100.f - 1.f);
                r.value_pct("Bottom", &c.bg_remove_box_b, c.bg_remove_box_t * 100.f + 1.f, 100.f);
            }
            if (button("Bring it back", {.icon = ico::arrow_counter_clockwise, .tip = "Shows the background again"})) {
                c.bg_remove_on = false;
                c.bg_remove_status = BgRemoveStatus::Idle;
                c.bg_remove_mask_dir.clear();
                history_push(s, "Bring the background back");
                return;
            }
            ImGui::SameLine(0.f, space::s);
            if (button("Do it again", {.kind = Kind::Ghost, .tip = "After replacing the file"})) bg_remove_start(s, ti, ci);
            return;
        }
        default: break;
    }
    const bool failed = status == BgRemoveStatus::Error;
    if (failed) notice(Note::Error, c.bg_remove_error.empty() ? "The background could not be removed." : c.bg_remove_error.c_str());
    const bool prepared = !c.text.empty() && proxy_is_ready(c.text);
    if (tool(failed ? "Try again###background" : "Remove the background###background", ico::person_simple,
             prepared ? "Cuts the person out of the picture" : "Ready as soon as the video is prepared", prepared)) bg_remove_start(s, ti, ci);
}

void speech_generator(AppState& s) {
    static char s_text[2048] = {};
    static int s_voice = 0;
    static TTSState s_job;
    static constexpr const char* kIds[] = {"female", "male", "whisper", "narrator"};
    static constexpr const char* kNames[] = {"Female", "Male", "Whisper", "Narrator"};

    ImVec2 p = ImGui::GetCursorScreenPos();
    input_multiline("##speech", s_text, sizeof s_text, {ImGui::GetContentRegionAvail().x, 68.f}, ImGuiInputTextFlags_WordWrap);
    if (!s_text[0] && !ImGui::IsItemActive()) draw_text(ImGui::GetWindowDrawList(), Text::Label, {p.x + 10.f, p.y + 5.f}, {p.x + 240.f, p.y + 27.f}, color::text_3, "Type what to say");
    prop_label("Voice");
    select("##voice", &s_voice, kNames);
    const bool busy = s_job.status == TTSStatus::Running;
    if (button(busy ? "Speaking###speak" : "Add speech###speak", {.icon = ico::user_sound, .width = -1.f, .tip = "Puts it on the timeline at the playhead", .disabled = !s_text[0], .busy = busy})) {
        s_job = TTSState{};
        tts_generate(s_text, kIds[s_voice], s_job);
    }
    if (!s_job.error.empty()) notice(Note::Error, s_job.error.c_str());
    if (s_job.status == TTSStatus::Done && !s_job.out_path.empty()) {
        import_file(s, s_job.out_path);
        s_job = TTSState{};
    }
}

// Parameters of audio effects, and the voices a singer can be changed into.
#include "panel_fx.h"
#include "fx_catalog.h"
#include "inspector.h"
#include "../audio_fx.h"
#include "../filepicker.h"
#include "../hf_api.h"
#include "../history.h"
#include "../vc_job.h"
#include <algorithm>
#include <filesystem>
#include <map>

namespace fs = std::filesystem;
using namespace kit;

void audio_effect_enable(Clip& c) {
    AudioFX& fx = c.audio_fx;
    fx.autotune_on      = c.fx_type == FXType::AudioAutotune;
    fx.pitch_on         = c.fx_type == FXType::AudioPitch;
    fx.formant_on       = c.fx_type == FXType::AudioFormant;
    fx.delay_on         = c.fx_type == FXType::AudioDelay;
    fx.reverb_on        = c.fx_type == FXType::AudioReverb;
    fx.voice_convert_on = c.fx_type == FXType::AudioVoiceConvert;
}

// ── Other voice ──────────────────────────────────────────────────────────────

struct Voice { std::string name, repo, file, index; };

static const Voice kVoices[] = {
    {"Drake", "binant/Drake_RVC", "model.pth", ""},
    {"Travis Scott", "binant/Travis_Scott_-_RVC_-_1000_Epoch_48k", "model.pth", ""},
    {"The Weeknd", "binant/The_Weeknd__RVC__1000_Epochs", "model.pth", ""},
    {"Playboi Carti", "Shadow-AI/Playboi_Carti_Deep_Voice_300_Epochs_RVC_V2", "PBCDeepVoice.zip", ""},
};

static std::string readable(std::string s) {
    if (auto p = s.rfind('/'); p != std::string::npos) s = s.substr(p + 1);
    std::replace_if(s.begin(), s.end(), [](char c) { return c == '_' || c == '-'; }, ' ');
    return s;
}

// The clips under the effect that carry a voice.
static std::vector<int> voices_under(const Track& t, float start, float end) {
    std::vector<int> v;
    for (int i = 0; i < (int)t.clips.size(); ++i) {
        const Clip& c = t.clips[(size_t)i];
        const bool sound = (c.clip_type == ClipType::Audio && !c.text.empty()) ||
                           (c.clip_type == ClipType::Record && c.rec_take_sel >= 0 && c.rec_take_sel < (int)c.rec_takes.size());
        if (sound && c.end > start && c.start < end) v.push_back(i);
    }
    return v;
}

static void convert(Rows& r, const std::vector<int>& clips) {
    const AudioFX& fx = r.c.audio_fx;
    for (int i : clips) vc_start(r.s, r.ti, i, fx.voice_model_path, fx.voice_pitch_semitones, fx.voice_pitch_auto);
}

static void use_voice(Rows& r, const std::string& path, const std::string& name, const std::vector<int>& clips) {
    r.c.audio_fx.voice_model_path = path;
    r.c.audio_fx.voice_convert_on = true;
    history_push(r.s, "Use voice " + name);
    convert(r, clips);
}

// One voice: what it is, and the one thing to do with it.
static void voice_row(Rows& r, const Voice& v, const std::vector<int>& clips) {
    static std::map<std::string, HFDownload> s_downloads;
    HFDownload& dl = s_downloads[v.repo + "::" + v.file];
    hf_download_poll(dl);
    auto st = dl.status.load(std::memory_order_acquire);
    if (st == HFDownload::Status::Done) {
        dl.status.store(HFDownload::Status::Idle, std::memory_order_release);
        use_voice(r, dl.out_path, v.name, clips);
        st = HFDownload::Status::Idle;
    }
    const std::string path = hf_rvc_model_path(v.repo, v.file);
    const bool have = hf_rvc_installed(v.repo, v.file), in_use = r.c.audio_fx.voice_model_path == path, busy = st == HFDownload::Status::Running;

    ImGui::PushID((v.repo + v.file).c_str());
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float w = ImGui::GetContentRegionAvail().x, h = 44.f;
    ImDrawList* d = ImGui::GetWindowDrawList();
    d->AddRectFilled(p, {p.x + w, p.y + h}, in_use ? color::accent_soft : color::raised, radius::m);
    const char* note = in_use ? "In use" : have ? "On this computer" : busy ? "Downloading" : st == HFDownload::Status::Error ? "The download failed" : "Not downloaded yet";
    draw_text(d, Text::Label, {p.x + 10.f, p.y + 3.f}, {p.x + w - 104.f, p.y + 24.f}, color::text, v.name);
    draw_text(d, Text::Caption, {p.x + 10.f, p.y + 22.f}, {p.x + w - 104.f, p.y + 40.f}, st == HFDownload::Status::Error ? color::danger : color::text_3, note);
    if (busy) progress(d, {p.x + w - 98.f, p.y + 20.f}, 88.f, dl.progress());
    else if (!in_use) {
        ImGui::SetCursorScreenPos({p.x + w - 98.f, p.y + 8.f});
        if (button(have ? "Use" : "Download", {.width = 90.f})) {
            if (have) use_voice(r, path, v.name, clips);
            else hf_download_model(v.repo, v.file, path, dl, v.index);
        }
        if (st == HFDownload::Status::Error && !dl.error_msg.empty()) tip(dl.error_msg.c_str());
    } else draw_icon(d, ico::check_circle, {p.x + w - 22.f, p.y + h * 0.5f}, 18.f, color::accent, true);
    ImGui::SetCursorScreenPos(p);
    ImGui::Dummy({w, h});
    ImGui::PopID();
}

static void voice_rows(Rows& r, float start, float end) {
    AppState& s = r.s;
    AudioFX& fx = r.c.audio_fx;
    const Track& track = s.tracks[(size_t)r.ti];
    const std::vector<int> clips = voices_under(track, start, end);

    if (clips.empty()) notice(Note::Warn, "There is no voice under this effect. Move it onto a recording or a song's vocals.");
    else if (fx.voice_model_path.empty()) text_wrapped(Text::Caption, "Pick a voice below. The recording is sung again with it.", color::text_3);
    else {
        VcStatus all = VcStatus::Idle;
        float done = 0.f;
        std::string error;
        for (int i : clips) {
            const Clip& c = track.clips[(size_t)i];
            if (c.vc_status == VcStatus::Processing) { all = VcStatus::Processing; done = c.vc_progress; }
            else if (c.vc_status == VcStatus::Error && all != VcStatus::Processing) { all = VcStatus::Error; error = c.vc_error; }
            else if (c.vc_status == VcStatus::Ready && all == VcStatus::Idle) all = VcStatus::Ready;
        }
        if (all == VcStatus::Processing) {
            char m[64];
            snprintf(m, sizeof m, "Singing it again  %d%%", (int)(done * 100.f));
            progress(ImGui::GetWindowDrawList(), ImGui::GetCursorScreenPos(), ImGui::GetContentRegionAvail().x, done > 0.01f ? done : -1.f);
            gap(space::s);
            text(Text::Caption, m, color::text_2);
        } else {
            if (all == VcStatus::Error) notice(Note::Error, error.empty() ? "The voice could not be changed." : error.c_str());
            if (all == VcStatus::Ready) notice(Note::Ok, "You hear the new voice.");
            if (button(all == VcStatus::Ready ? "Do it again###go" : all == VcStatus::Error ? "Try again###go" : "Change the voice###go",
                       {.kind = all == VcStatus::Ready ? Kind::Secondary : Kind::Primary, .icon = ico::user_sound, .width = -1.f})) convert(r, clips);
        }
    }
    r.toggle("Match the range", &fx.voice_pitch_auto, "Moves your voice an octave up or down when the other singer is higher or lower");
    PropEvent e = prop_int("Higher, lower", &fx.voice_pitch_semitones, -24, 24, 0, "%+d st");
    tip("In semitones; 12 are one octave");
    if (e.committed) history_push(s, "Edit voice pitch");

    if (!section("Voices")) return;
    static HFSearch s_search;
    static std::string s_query;
    static float s_wait = 0.f;
    if (search("voice", &s_query, "Search voices online")) {
        s_wait = s_query.empty() ? 0.f : 0.7f;
        if (s_query.empty()) hf_search_cancel(s_search);
    }
    if (s_wait > 0.f && (s_wait -= ImGui::GetIO().DeltaTime) <= 0.f) {
        hf_search_cancel(s_search);
        hf_search(s_query, s_search);
    }
    ImGui::PushStyleVarY(ImGuiStyleVar_ItemSpacing, 4.f);
    if (s_query.empty()) {
        // A voice from a file or an earlier search is listed on its own.
        const std::string& cur = fx.voice_model_path;
        const bool listed = std::any_of(std::begin(kVoices), std::end(kVoices), [&](const Voice& v) { return hf_rvc_model_path(v.repo, v.file) == cur; });
        if (!cur.empty() && !listed) notice(Note::Ok, (readable(fs::path(cur).stem().string()) + " is in use").c_str());
        for (const Voice& v : kVoices) voice_row(r, v, clips);
    } else {
        const auto st = s_search.status.load(std::memory_order_acquire);
        if (s_wait > 0.f || st == HFSearch::Status::Running) text(Text::Caption, "Searching", color::text_3);
        else if (st == HFSearch::Status::Error) notice(Note::Error, s_search.error.empty() ? "The search did not work. Are you online?" : s_search.error.c_str());
        else if (st == HFSearch::Status::Done && s_search.results.empty()) text_wrapped(Text::Caption, "No voice with that name.", color::text_3);
        else if (st == HFSearch::Status::Done)
            for (const HFModel& m : s_search.results) voice_row(r, {readable(m.repo), m.repo, m.model_file, m.index_file}, clips);
    }
    ImGui::PopStyleVar();
    if (button("Voice from a file", {.kind = Kind::Ghost, .icon = ico::folder_open, .tip = "An RVC voice, .pth or .onnx"})) {
        std::string p = filepicker_open("Choose a voice", "Voice", "*.pth *.onnx");
        if (!p.empty()) use_voice(r, p, readable(fs::path(p).stem().string()), clips);
    }
}

// ── Parameters ───────────────────────────────────────────────────────────────

static void voice_presets(Rows& r) {
    group_label("Ready-made voices");
    for (int i = 0; i < k_voice_preset_count; ++i) {
        const VoicePresetDef& p = k_voice_presets[i];
        flow(p.name, i == 0);
        if (chip(p.name, false)) {
            r.c.audio_fx = p.fx;
            history_push(r.s, std::string("Voice: ") + p.name);
        }
    }
}

void audio_effect_rows(Rows& r, float start, float end) {
    AudioFX& fx = r.c.audio_fx;
    ImGui::PushID((int)r.c.fx_type);
    // Conversion makes a new recording, so there is nothing to blend with.
    if (r.c.fx_type != FXType::AudioVoiceConvert) r.value_pct("Amount", &fx.mix, 0.f, 100.f, "Blends with the sound as it was; 0% is off");
    switch (r.c.fx_type) {
        case FXType::AudioAutotune: {
            static constexpr const char* kKeys[] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
            r.pick("Key", &fx.autotune_key, kKeys);
            r.choice("Scale", &fx.autotune_scale, {{"Major"}, {"Minor"}, {"Every note"}});
            r.value("Glide", &fx.autotune_speed, 0.f, 200.f, "%.0f ms", 1.f, "How fast the voice reaches the note. 0 is the hard, robotic sound");
            voice_presets(r);
            break;
        }
        case FXType::AudioPitch: r.value("Pitch", &fx.pitch_semitones, -24.f, 24.f, "%+.0f st", 1.f, "In semitones; 12 are one octave"); break;
        case FXType::AudioFormant:
            r.value_pct("Size", &fx.formant_shift, -100.f, 100.f, "Left sounds bigger and deeper, right smaller");
            voice_presets(r);
            break;
        case FXType::AudioDelay:
            r.value("Time", &fx.delay_time, 0.01f, 2.f, "%.2f s");
            r.value_pct("Repeats", &fx.delay_feedback, 0.f, 95.f);
            r.value_pct("Loudness", &fx.delay_mix);
            break;
        case FXType::AudioReverb:
            r.value_pct("Room size", &fx.reverb_room);
            r.value_pct("Softness", &fx.reverb_damp, 0.f, 100.f, "How much the walls swallow the high tones");
            r.value_pct("Loudness", &fx.reverb_mix);
            break;
        case FXType::AudioVoiceConvert: voice_rows(r, start, end); break;
        default: break;
    }
    ImGui::PopID();
}

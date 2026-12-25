// Right-click menus of clips, effects, tracks and empty space.
#include "internal.h"
#include "../../body_fx.h"
#include "../../filepicker.h"
#include "../../pipeline.h"
#include "../../render.h"
#include "../../transcribe.h"
#include "../panel_animation.h"
#include "../panel_clip.h"
#include "../screens.h"
#include "../text_styles.h"
#include <algorithm>
#include <filesystem>
#include <functional>
#include <set>

namespace fs = std::filesystem;

namespace tl {

namespace {

enum class Menu { None, Clip, Effect, Attached, Track, Empty };
struct { Menu open = Menu::None; int ti = -1, ci = -1, entry = -1; float at = 0.f; bool fresh = false; } s_ctx;

void ask(Menu m, int ti, int ci = -1, int entry = -1, float at = 0.f) { s_ctx = {m, ti, ci, entry, at, true}; }

void effect_menu(AppState& s) {
    if (!kit::menu_begin("##fxlane_ctx")) return;
    if (valid_clip(s, s_ctx.ti, s_ctx.ci)) {
        Clip& c = s.tracks[(size_t)s_ctx.ti].clips[(size_t)s_ctx.ci];
        const int i = s_ctx.entry;
        if (i >= 0 && i < (int)c.fx_chain.size()) {
            const Clip& e = c.fx_chain[(size_t)i];
            kit::group_label(fx_title(e).c_str());
            const bool duplicate = kit::menu_item(ico::copy_simple, "Duplicate");
            if (kit::menu_item(ico::copy, "Copy")) fx_clip_copy(e, fx_brick_is_audio_kind(c));
            const bool paste = kit::menu_item(ico::clipboard, "Paste after", nullptr, fx_clip_can_paste(c));
            kit::menu_line();
            const bool remove = kit::menu_item(ico::trash, "Delete", nullptr, true, false, true);
            if (duplicate)   fx_chain_duplicate(s, c, i);
            else if (paste)  fx_chain_paste(s, c, i);
            else if (remove) fx_chain_delete(s, c, i);
        }
    }
    kit::menu_end();
}

void detach(AppState& s, int ti, const std::vector<int>& effects) {
    for (size_t i = effects.size(); i-- > 0;) decouple_fx_to_new_track(s, ti, effects[i]);
    history_push(s, "Detach effects");
}
void remove_effects(AppState& s, int ti, const std::vector<int>& effects) {
    auto& clips = s.tracks[(size_t)ti].clips;
    for (size_t i = effects.size(); i-- > 0;) clips.erase(clips.begin() + effects[i]);
    select_none(s);
    history_push(s, "Remove effects");
}

void attached_menu(AppState& s) {
    if (!kit::menu_begin("##attached_ctx")) return;
    const int ti = s_ctx.ti, ci = s_ctx.ci;
    if (!valid_clip(s, ti, ci)) { ImGui::CloseCurrentPopup(); kit::menu_end(); return; }
    const Clip& c = s.tracks[(size_t)ti].clips[(size_t)ci];
    const bool edit = !s.tracks[(size_t)ti].locked, sound = fx_brick_is_audio_kind(c);
    if (kit::menu_item(ico::sliders_horizontal, "Edit effects")) request_panel_view(sound ? PanelView::HostAudioFX : PanelView::HostFX);
    const bool off = kit::menu_item(ico::link_break, "Detach effects", nullptr, edit);
    kit::menu_line();
    const bool gone = kit::menu_item(ico::trash, "Remove effects", nullptr, edit, false, true);
    kit::menu_end();
    if (off)       detach(s, ti, {ci});
    else if (gone) remove_effects(s, ti, {ci});
}

// Every item may add, remove or move clips, so the clip is looked up again for
// each group of items and the change is made after the menu was drawn.
void clip_menu(View& v) {
    if (!kit::menu_begin("##clip_ctx")) return;
    AppState& s = v.s;
    const int ti = s_ctx.ti, ci = s_ctx.ci;
    if (!valid_clip(s, ti, ci)) { ImGui::CloseCurrentPopup(); kit::menu_end(); return; }
    const Track& t = s.tracks[(size_t)ti];
    const Clip& c = t.clips[(size_t)ci];
    const bool edit = !t.locked;
    std::function<void()> run;
    auto item = [&](kit::Icon icon, const char* label, const char* keys, bool on, std::function<void()> fn, bool danger = false, bool checked = false) {
        if (kit::menu_item(icon, label, keys, on, checked, danger)) run = std::move(fn);
    };
    auto clip = [&s, ti, ci]() -> Clip& { return s.tracks[(size_t)ti].clips[(size_t)ci]; };
    const bool video = c.clip_type == ClipType::Video, audio = c.clip_type == ClipType::Audio;
    const bool words = c.clip_type == ClipType::Text || c.clip_type == ClipType::Lyrics;

    item(ico::scissors, "Split at playhead", "S", edit && s.playhead > c.start + 0.02f && s.playhead < c.end - 0.02f, [&s, ti, ci] {
        clip_split_with_fx(s, ti, ci, s.playhead);
        history_push(s, "Split clip");
    });
    item(ico::copy_simple, "Duplicate", "Ctrl+D", edit, [&s] { if (duplicate_selected_clips(s)) history_push(s, "Duplicate clip"); });
    if (video) item(ico::crop, c.has_crop() ? "Edit crop" : "Crop", nullptr, edit, [&s, ti, ci] {
        s.selected_track = s.crop_edit_track = ti;
        s.selected_clip = s.crop_edit_clip = ci;
    });
    if (words) item(ico::text_t, "Edit text", nullptr, edit, [] { request_panel_view(PanelView::Clip); s_edit_focus_next = true; });
    item(c.muted ? ico::speaker_high : ico::speaker_slash, c.muted ? "Unmute clip" : "Mute clip", nullptr, edit, [&s, clip] {
        clip().muted = !clip().muted;
        history_push(s, clip().muted ? "Mute clip" : "Unmute clip");
    });
    kit::menu_line();

    if (video || audio) {
        const bool speech = speech_ready() && !transcribe_running();
        if (video) item(ico::music_note, s.extract_running ? "Extracting audio\xe2\x80\xa6" : "Extract audio to a new track", nullptr, !s.extract_running,
                        [&s, ti, clip] { s.extract_source_track = ti; extract_audio_start(s, clip().text); });
        item(ico::microphone_stage, "Make lyric video", nullptr, speech, [&s, clip] { make_lyric_video(s, clip().text); });
        item(ico::subtitles, "Subtitles from speech", nullptr, speech, [&s, clip] {
            s.pipeline_on_done = apply_subtitle_pipeline;           // puts the result on the timeline
            kick_pipeline(s, clip().text, PipelineMode::TranscribeOnly);
        });
        item(ico::waveform, "Separate vocals", nullptr, speech, [&s, clip] { kick_pipeline(s, clip().text, PipelineMode::SeparateOnly); });
        kit::menu_line();
    }
    if (words && kit::submenu_begin(ico::stack, "Split lyrics by")) {
        const bool source = !s.words_json_path.empty() && fs::exists(s.words_json_path);
        static constexpr struct { SubtitleMode mode; const char* label; } modes[] = {
            {SubtitleMode::Word, "Word"}, {SubtitleMode::Phrase, "Phrase"}, {SubtitleMode::Line, "Line"},
            {SubtitleMode::Karaoke, "Line, lighting up each word"}, {SubtitleMode::Segment, "Sentence"}, {SubtitleMode::CustomN, "Fixed number of words"}};
        for (auto& m : modes)
            item(0, m.label, nullptr, source, [&s, m] {
                s.subtitle_mode = m.mode;
                apply_subtitle_mode(s);
                history_push(s, std::string("Split lyrics by ") + m.label);
            }, false, s.subtitle_mode == m.mode);
        kit::submenu_end();
    }

    // Effects on this clip, or a loose one.
    std::vector<int> effects = is_fx(c) ? std::vector<int>{} : attached_to(v, ti, ci);
    if (c.clip_type == ClipType::Effect)
        item(ico::sparkle, "Turn into an effect stack", nullptr, edit, [&s, clip] {
            Clip e = clip();
            e.rel_start = e.rel_end = 0.f;
            clip().clip_type = fx_brick_is_audio_kind(e) ? ClipType::AudioMultiFX : ClipType::MultiFX;
            clip().fx_chain = {std::move(e)};
            clip().fx_chain_selected = 0;
            history_push(s, "Turn into effect stack");
        });
    if (!effects.empty()) {
        const bool many = effects.size() > 1;
        item(ico::link_break, many ? "Detach effects" : "Detach effect", nullptr, edit, [&s, ti, effects] { detach(s, ti, effects); });
        item(ico::trash, many ? "Remove effects" : "Remove effect", nullptr, edit, [&s, ti, effects] { remove_effects(s, ti, effects); }, true);
    }
    if (!effects.empty() || c.clip_type == ClipType::Effect || words) kit::menu_line();

    // Groups and joining lines.
    bool grouped = false;
    for (auto [a, b] : s.clip_selection) grouped |= valid_clip(s, a, b) && s.tracks[(size_t)a].clips[(size_t)b].group_id != 0;
    const bool can_group = s.clip_selection.size() >= 2;
    if (can_group) item(ico::folder, "Group clips", nullptr, edit, [&s] {
        int id = 0;
        for (auto& tr : s.tracks) for (auto& cl : tr.clips) id = std::max(id, cl.group_id);
        for (auto [a, b] : s.clip_selection) if (valid_clip(s, a, b)) s.tracks[(size_t)a].clips[(size_t)b].group_id = id + 1;
        history_push(s, "Group clips");
    });
    if (grouped) item(ico::folder_open, "Ungroup", nullptr, edit, [&s] {
        std::set<int> ids;
        for (auto [a, b] : s.clip_selection)
            if (valid_clip(s, a, b) && s.tracks[(size_t)a].clips[(size_t)b].group_id) ids.insert(s.tracks[(size_t)a].clips[(size_t)b].group_id);
        for (auto& tr : s.tracks) for (auto& cl : tr.clips) if (ids.count(cl.group_id)) cl.group_id = 0;
        history_push(s, "Ungroup clips");
    });
    std::vector<int> lines;
    if (c.clip_type == ClipType::Lyrics) {
        for (auto [a, b] : s.clip_selection) if (a == ti) lines.push_back(b);           // in order: the set is sorted
        if (lines.size() < 2 && ci + 1 < (int)t.clips.size() && t.clips[(size_t)ci + 1].clip_type == ClipType::Lyrics) lines = {ci, ci + 1};
    }
    if (lines.size() >= 2) item(ico::arrows_merge, "Merge lyric lines", nullptr, edit, [&s, ti, lines] {
        auto& clips = s.tracks[(size_t)ti].clips;
        Clip& first = clips[(size_t)lines[0]];
        for (size_t i = 1; i < lines.size(); ++i) {
            const Clip& o = clips[(size_t)lines[i]];
            first.end = std::max(first.end, o.end);
            first.words.insert(first.words.end(), o.words.begin(), o.words.end());
            if (!first.text.empty() && !o.text.empty()) first.text += ' ';
            first.text += o.text;
        }
        for (size_t i = lines.size(); i-- > 1;) clips.erase(clips.begin() + lines[i]);
        select_only(s, ti, lines[0]);
        history_push(s, "Merge lyric lines");
    });
    if (can_group || grouped || lines.size() >= 2) kit::menu_line();

    item(ico::skip_back, "Go to clip start", nullptr, true, [&s, clip] { seek_to(s, clip().start); });
    item(ico::skip_forward, "Go to clip end", nullptr, true, [&s, clip] { seek_to(s, clip().end); });
    kit::menu_line();
    item(ico::trash, "Delete", "Del", edit, [&s] { if (delete_selected_clips(s)) history_push(s, "Delete clip"); }, true);
    kit::menu_end();
    if (run) run();
}

void track_menu(View& v) {
    if (!kit::menu_begin("##track_ctx")) return;
    AppState& s = v.s;
    const int ti = s_ctx.ti, n = v.tracks();
    if (ti < 0 || ti >= n) { ImGui::CloseCurrentPopup(); kit::menu_end(); return; }
    Track& t = s.tracks[(size_t)ti];
    std::function<void()> run;
    auto item = [&](kit::Icon icon, const char* label, std::function<void()> fn, bool on = true, bool danger = false) {
        if (kit::menu_item(icon, label, nullptr, on, false, danger)) run = std::move(fn);
    };

    static char name[64];
    if (s_ctx.fresh) { snprintf(name, sizeof name, "%s", t.name.c_str()); s_ctx.fresh = false; }
    ImGui::SetNextItemWidth(180.f);
    if (kit::input_text("##rename", name, sizeof name, ImGuiInputTextFlags_EnterReturnsTrue)) {
        if (name[0]) { t.name = name; history_push(s, "Rename track"); }
        ImGui::CloseCurrentPopup();
    }
    kit::menu_line();

    if (t.kind == TrackKind::Normal) {
        item(ico::text_t, "Add text", [&s, ti] { add_clip_to_track(s, ti, "", ClipType::Text); s_edit_focus_next = true; }, !t.locked);
        item(ico::film_strip, "Add video\xe2\x80\xa6", [&s, ti] {
            if (std::string p = filepicker_open("Add video clip", "Video", "*.mp4 *.mov *.mkv *.avi *.webm"); !p.empty()) add_clip_to_track(s, ti, p, ClipType::Video);
        }, !t.locked);
        item(ico::music_note, "Add audio\xe2\x80\xa6", [&s, ti] {
            if (std::string p = filepicker_open("Add audio clip", "Audio", "*.wav *.mp3 *.m4a *.flac *.aac"); !p.empty()) add_clip_to_track(s, ti, p, ClipType::Audio);
        }, !t.locked);
        kit::menu_line();
    }
    if (is_group_head(t)) {
        item(t.group_collapsed ? ico::caret_right : ico::caret_down, t.group_collapsed ? "Expand group" : "Collapse group", [&s, ti] {
            Track& g = s.tracks[(size_t)ti];
            g.group_collapsed = !g.group_collapsed;
            history_push(s, g.group_collapsed ? "Collapse group" : "Expand group");
        });
        item(ico::folder_open, "Ungroup", [&s, ti] {            // the members stay where they are
            if (s.selected_track == ti) select_none(s);
            s.tracks.erase(s.tracks.begin() + ti);
            history_push(s, "Ungroup tracks");
        });
    } else if (const int g = group_head_of(s, ti); g >= 0) {
        // A group is a run of tracks, so only its last one can leave.
        const bool last = g + s.tracks[(size_t)g].group_children == ti;
        item(ico::folder_open, "Remove from group", [&s, g] { --s.tracks[(size_t)g].group_children; history_push(s, "Remove track from group"); }, last);
        if (!last && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) tip("Only the bottom track of a group can leave it");
    } else {
        item(ico::folder, "New track group", [&s, ti] {
            int count = 1;
            for (auto& o : s.tracks) count += is_group_head(o);
            Track head;
            head.name = "Group " + std::to_string(count);
            head.kind = TrackKind::GroupHead;
            head.group_children = 1;
            s.tracks.insert(s.tracks.begin() + ti, std::move(head));
            select_none(s);
            history_push(s, "Group tracks");
        });
        int above = -1;
        if (ti > 0) {
            const int h = is_group_head(s.tracks[(size_t)ti - 1]) ? ti - 1 : group_head_of(s, ti - 1);
            if (h >= 0 && h + s.tracks[(size_t)h].group_children == ti - 1) above = h;
        }
        if (above >= 0)
            item(ico::folder_plus, ("Add to " + s.tracks[(size_t)above].name).c_str(), [&s, above] {
                ++s.tracks[(size_t)above].group_children;
                history_push(s, "Add track to group");
            });
    }
    if (t.managed || is_lyrics_track(t))
        item(ico::link_break, "Turn into a normal track", [&s, ti] {
            Track& tr = s.tracks[(size_t)ti];
            tr.managed = false;
            tr.kind = TrackKind::Normal;
            for (auto& c : tr.clips) if (c.clip_type == ClipType::Lyrics) c.source_id.clear();      // lyrics are no longer rebuilt from the song
            history_push(s, "Turn into normal track");
        });
    kit::menu_line();
    auto swap = [&s](int a, int b, const char* what) {
        std::swap(s.tracks[(size_t)a], s.tracks[(size_t)b]);
        // The selection stays on the same clips.
        auto follow = [&](int t) { return t == a ? b : t == b ? a : t; };
        std::set<std::pair<int, int>> sel;
        for (auto [t, c] : s.clip_selection) sel.insert({follow(t), c});
        s.clip_selection = std::move(sel);
        s.selected_track = follow(s.selected_track);
        history_push(s, what);
    };
    item(ico::arrow_up, "Move up", [=] { swap(ti, ti - 1, "Move track up"); }, ti > 0);
    item(ico::arrow_down, "Move down", [=] { swap(ti, ti + 1, "Move track down"); }, ti + 1 < n);
    if (t.row_h > 0.f) item(ico::arrows_vertical, "Reset height", [&s, ti] { s.tracks[(size_t)ti].row_h = 0.f; });
    kit::menu_line();
    item(t.visible ? ico::eye_slash : ico::eye, t.visible ? "Hide" : "Show", [&s, ti] {
        Track& tr = s.tracks[(size_t)ti];
        tr.visible = !tr.visible;
        history_push(s, tr.visible ? "Show track" : "Hide track");
    });
    item(t.muted ? ico::speaker_high : ico::speaker_slash, t.muted ? "Unmute" : "Mute", [&s, ti] {
        Track& tr = s.tracks[(size_t)ti];
        tr.muted = !tr.muted;
        history_push(s, tr.muted ? "Mute track" : "Unmute track");
    });
    kit::menu_line();
    item(ico::trash, "Delete track", [&s, ti] {
        const std::string was = s.tracks[(size_t)ti].name;
        if (s.selected_track == ti) select_none(s);
        else s.clip_selection.clear();
        if (const int g = group_head_of(s, ti); g >= 0) --s.tracks[(size_t)g].group_children;
        s.tracks.erase(s.tracks.begin() + ti);
        history_push(s, "Delete track: " + was);
    }, true, true);
    kit::menu_end();
    if (run) run();
}

void empty_menu(View& v) {
    if (!kit::menu_begin("##tl_ctx")) return;
    AppState& s = v.s;
    if (s_ctx.ti >= 0 && s_ctx.ti < v.tracks() && is_lyrics_track(s.tracks[(size_t)s_ctx.ti])) {
        if (kit::menu_item(ico::microphone_stage, "Add lyric line", nullptr, !s.tracks[(size_t)s_ctx.ti].locked)) {
            auto& clips = s.tracks[(size_t)s_ctx.ti].clips;
            clips.push_back(make_lyric_brick(s, s_ctx.at));
            select_only(s, s_ctx.ti, (int)clips.size() - 1);
            sort_row(s, s_ctx.ti);
            history_push(s, "Add lyric line");
        }
        kit::menu_line();
    }
    if (kit::menu_item(ico::plus, "Add track")) { track_insert(s, 0); history_push(s, "Add track"); }
    if (kit::menu_item(ico::microphone, "Record audio here"))   add_record_brick(s);
    if (kit::menu_item(ico::video_camera, "Record video here")) add_video_record_brick(s);
    kit::menu_end();
}

}  // namespace

void clip_menu_open(View& v, int ti, int ci) {
    AppState& s = v.s;
    // The menu acts on the selection, so it always includes the clip under it.
    if (!s.clip_selection.count({ti, ci})) { s.clip_selection = {{ti, ci}}; select_groups(s); }
    s.selected_track = ti;
    s.selected_clip = ci;
    ask(Menu::Clip, ti, ci);
}
void track_menu_open(int ti) { ask(Menu::Track, ti); }
void empty_menu_open(View& v, int ti) { ask(Menu::Empty, ti, -1, -1, snap_to_frame(v.s, std::max(0.f, v.t(v.mouse.x)))); }
void attached_menu_open(int ti, int ci) { ask(Menu::Attached, ti, ci); }
void fx_menu_open(int ti, int ci, int entry) { ask(Menu::Effect, ti, ci, entry); }

void menus(View& v) {
    static constexpr const char* ids[] = {nullptr, "##clip_ctx", "##fxlane_ctx", "##attached_ctx", "##track_ctx", "##tl_ctx"};
    if (s_ctx.open != Menu::None) { ImGui::OpenPopup(ids[(int)s_ctx.open]); s_ctx.open = Menu::None; }
    clip_menu(v);
    effect_menu(v.s);
    attached_menu(v.s);
    track_menu(v);
    empty_menu(v);
    key_menu(v);
    marker_menu(v);
    transition_menu(v);
}

}  // namespace tl

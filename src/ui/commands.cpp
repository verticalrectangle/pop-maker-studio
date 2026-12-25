#include "commands.h"
#include "kit/kit.h"
#include "library.h"
#include "palette.h"
#include "panel_terminal.h"
#include "panel_agent.h"
#include "prefs.h"
#include "project_actions.h"
#include "shell.h"
#include "studio_shared.h"
#include "canvas.h"
#include "workspace_makeup.h"
#include "../history.h"
#include "../render.h"
#include <imgui_internal.h>
#include <algorithm>
#include <cstring>
#include <string>
#include <unordered_map>

// ── Conditions ───────────────────────────────────────────────────────────────

static bool has_clip(const AppState& s) {
    return s.selected_track >= 0 && s.selected_track < (int)s.tracks.size() && s.selected_clip >= 0 &&
           s.selected_clip < (int)s.tracks[(size_t)s.selected_track].clips.size();
}
static bool can_edit_clip(const AppState& s) { return has_clip(s) && !s.tracks[(size_t)s.selected_track].locked; }
static bool has_tracks(const AppState& s) { return !s.tracks.empty(); }
static bool in_makeup() { return shell_workspace() == Workspace::Makeup; }
static bool can_undo(const AppState&) { return in_makeup() ? makeup_can_undo() : history_can_undo(); }
static bool can_redo(const AppState&) { return in_makeup() ? makeup_can_redo() : history_can_redo(); }

// ── Actions with a body ──────────────────────────────────────────────────────

static void split(AppState& s) {
    Clip& c = s.tracks[(size_t)s.selected_track].clips[(size_t)s.selected_clip];
    float frame = 1.f / std::max(tl_fps(s), 1.f), cut = s.playhead;
    if (cut <= c.start + frame || cut >= c.end - frame) {
        kit::toast(kit::Note::Info, "Move the playhead inside the clip to split it");
        return;
    }
    clip_split_with_fx(s, s.selected_track, s.selected_clip, cut);
    history_push(s, "Split clip");
}
static void duplicate(AppState& s) {
    bool many = s.clip_selection.size() > 1;
    if (duplicate_selected_clips(s)) history_push(s, many ? "Duplicate clips" : "Duplicate clip");
}
static void remove(AppState& s) {
    bool many = s.clip_selection.size() > 1;
    if (delete_selected_clips(s)) history_push(s, many ? "Delete clips" : "Delete clip");
}
static void add_track(AppState& s) {
    Track t;
    t.name = "Track " + std::to_string(s.tracks.size() + 1);
    s.tracks.push_back(std::move(t));
    history_push(s, "Add track");
}
static void zoom(AppState& s, float k) { s.tl_zoom = std::clamp(s.tl_zoom * k, std::max(1.f, s.tl_zoom_min), 4000.f); }
static void step(AppState& s, int frames) {
    float fps = std::max(tl_fps(s), 1.f);
    seek_to(s, std::clamp(s.playhead + (float)frames / fps, 0.f, std::max(s.duration, 0.f)));
}
static void ui_scale(float delta) {
    prefs().ui_scale = delta == 0.f ? 1.f : std::clamp(std::round((prefs().ui_scale + delta) * 20.f) / 20.f, 0.75f, 2.f);
    kit::toast(kit::Note::Info, "Interface size " + std::to_string((int)std::lround(prefs().ui_scale * 100.f)) + "%");
}

#define RUN [](AppState & s)
#define IF  [](const AppState& s)
static constexpr ImGuiKeyChord Ctrl = ImGuiMod_Ctrl, Shift = ImGuiMod_Shift;

static const Command kCommands[] = {
    // Project
    {"project.new", "New project", ico::file_plus, RUN { project_new(s, s.format); }, {Ctrl | ImGuiKey_N}, "blank create"},
    {"project.open", "Open project…", ico::folder_open, RUN { project_open(s); }, {Ctrl | Shift | ImGuiKey_O}, "load"},
    {"project.save", "Save", ico::floppy_disk, RUN { save_project(s, false); }, {Ctrl | ImGuiKey_S}},
    {"project.save_as", "Save as…", ico::floppy_disk_back, RUN { save_project(s, true); }, {Ctrl | Shift | ImGuiKey_S}, "copy rename"},
    {"project.collect", "Collect into one folder…", ico::package, RUN { project_collect(s); }, {}, "self-contained archive pack media"},
    {"project.import", "Import media…", ico::download_simple, RUN { project_import_media(s); }, {Ctrl | ImGuiKey_O}, "add file audio video"},
    {"project.export", "Export…", ico::export_, RUN { s.show_export_modal = true; }, {Ctrl | ImGuiKey_E}, "render mp4 gif", has_tracks},
    {"project.export_srt", "Export subtitles", ico::subtitles, RUN { project_export_subtitles(s); }, {}, "srt captions", has_tracks},
    {"project.export_blender", "Export Blender script", ico::cube, RUN { project_export_blender(s); }, {}, "3d python", has_tracks},
    {"project.settings", "Project format", ico::frame_corners, RUN { s.selected_track = s.selected_clip = -1; s.clip_selection.clear(); s_panel_view = PanelView::Project; prefs().inspector_open = true; }, {}, "frame rate fps aspect ratio size vertical horizontal square"},
    {"project.home", "Back to projects", ico::house, RUN { project_go_home(s); }, {}, "home recent close"},
    // Edit
    {"edit.undo", "Undo", ico::arrow_u_up_left, RUN { if (in_makeup()) makeup_undo(); else history_undo(s); }, {Ctrl | ImGuiKey_Z}, "", can_undo},
    {"edit.redo", "Redo", ico::arrow_u_up_right, RUN { if (in_makeup()) makeup_redo(); else history_redo(s); }, {Ctrl | Shift | ImGuiKey_Z, Ctrl | ImGuiKey_Y}, "", can_redo},
    {"edit.history", "History", ico::clock_counter_clockwise, RUN { s_panel_view = PanelView::History; prefs().inspector_open = true; }, {Ctrl | Shift | ImGuiKey_H}, "undo steps versions"},
    {"edit.settings", "Settings…", ico::gear_six, RUN { s.show_settings_modal = true; }, {Ctrl | ImGuiKey_Comma}, "preferences api key agent pexels cache"},
    // Clip and track
    {"clip.split", "Split at playhead", ico::scissors, split, {ImGuiKey_S, Ctrl | ImGuiKey_B}, "cut razor blade", can_edit_clip},
    {"clip.duplicate", "Duplicate", ico::copy, duplicate, {Ctrl | ImGuiKey_D}, "copy clone clip", can_edit_clip},
    {"clip.delete", "Delete", ico::trash, remove, {ImGuiKey_Delete, ImGuiKey_Backspace}, "remove clip", can_edit_clip},
    {"track.add", "Add track", ico::plus, add_track, {}, "new layer lane"},
    // Playback
    {"play.toggle", "Play or pause", ico::play, RUN { toggle_play(s); }, {ImGuiKey_Space, ImGuiKey_K}, "stop"},
    {"play.start", "Go to start", ico::skip_back, RUN { seek_to(s, 0.f); }, {ImGuiKey_Home}, "beginning first"},
    {"play.end", "Go to end", ico::skip_forward, RUN { seek_to(s, std::max(s.duration, 0.f)); }, {ImGuiKey_End}, "last"},
    {"play.back", "Previous frame", ico::caret_left, RUN { step(s, -1); }, {ImGuiKey_Comma}, "step back"},
    {"play.forward", "Next frame", ico::caret_right, RUN { step(s, 1); }, {ImGuiKey_Period}, "step forward"},
    {"play.loop", "Loop playback", ico::repeat, RUN { s.loop_play = !s.loop_play; }, {}, "repeat cycle region", nullptr, IF { return s.loop_play; }},
    {"marker.add", "Add marker", ico::flag, RUN { marker_add(s, s.playhead); }, {ImGuiKey_M}, "locator chapter"},
    {"marker.prev", "Previous marker", ico::caret_double_left, RUN { marker_jump(s, -1); }, {ImGuiKey_LeftBracket}},
    {"marker.next", "Next marker", ico::caret_double_right, RUN { marker_jump(s, +1); }, {ImGuiKey_RightBracket}},
    // View
    {"view.palette", "Search commands", ico::magnifying_glass, RUN { palette_open(); }, {Ctrl | ImGuiKey_K, Ctrl | Shift | ImGuiKey_P}, "command palette find"},
    {"view.edit", "Edit", ico::film_strip, RUN { shell_show(Workspace::Edit); }, {Ctrl | ImGuiKey_1}, "workspace editor timeline", nullptr, IF { return shell_workspace() == Workspace::Edit; }},
    {"view.makeup", "Makeup", ico::eye_closed, RUN { shell_show(Workspace::Makeup); }, {Ctrl | ImGuiKey_2}, "workspace studio face beauty lipstick eyeliner", nullptr, IF { return shell_workspace() == Workspace::Makeup; }},
    {"view.library", "Library panel", ico::sidebar_simple, RUN { prefs().library_open = !prefs().library_open; }, {}, "show hide left", nullptr, IF { return prefs().library_open; }},
    {"view.inspector", "Inspector panel", ico::sliders_horizontal, RUN { prefs().inspector_open = !prefs().inspector_open; }, {}, "show hide right properties", nullptr, IF { return prefs().inspector_open; }},
    {"view.timeline", "Timeline", ico::rows, RUN { prefs().timeline_open = !prefs().timeline_open; }, {}, "show hide bottom", nullptr, IF { return prefs().timeline_open; }},
    {"view.agent", "Agent", ico::chat_teardrop_text, RUN { shell_toggle_dock(s, Dock::Agent); }, {}, "ai chat assistant panel", nullptr, IF { return s.agent_panel_open; }},
    {"view.terminal", "Terminal", ico::terminal_window, RUN { shell_toggle_dock(s, Dock::Terminal); }, {}, "shell console panel", nullptr, IF { return s.terminal_open; }},
    {"view.zoom_in", "Zoom in", ico::magnifying_glass_plus, RUN { zoom(s, 1.25f); }, {Ctrl | ImGuiKey_Equal, Ctrl | ImGuiKey_KeypadAdd}, "timeline"},
    {"view.zoom_out", "Zoom out", ico::magnifying_glass_minus, RUN { zoom(s, 0.8f); }, {Ctrl | ImGuiKey_Minus, Ctrl | ImGuiKey_KeypadSubtract}, "timeline"},
    {"view.zoom_fit", "Fit timeline", ico::arrows_out_line_horizontal, RUN { s.tl_zoom = std::max(1.f, s.tl_zoom_min); s.tl_scroll = 0.f; }, {Ctrl | ImGuiKey_0}, "whole project zoom"},
    {"view.safe_zones", "Social safe zones", ico::selection, RUN { s.show_social_safe = !s.show_social_safe; }, {}, "tiktok reels shorts guide overlay 9:16", nullptr, IF { return s.show_social_safe; }},
    {"view.meter", "Loudness meter", ico::chart_bar, RUN { s.show_master_meter = !s.show_master_meter; }, {}, "master lufs peak level", nullptr, IF { return s.show_master_meter; }},
    {"view.snapshot", "Save frame as image", ico::camera, RUN { render_snapshot_gl(s, s.playhead); }, {}, "snapshot still png screenshot", has_tracks},
    {"view.bigger", "Larger interface", ico::text_aa, RUN { (void)s; ui_scale(+0.1f); }, {Ctrl | Shift | ImGuiKey_Equal}, "scale zoom ui"},
    {"view.smaller", "Smaller interface", ico::text_aa, RUN { (void)s; ui_scale(-0.1f); }, {Ctrl | Shift | ImGuiKey_Minus}, "scale zoom ui"},
    // Add
    {"add.text", "Add text", ico::text_t, RUN { library_add_text(s); }, {}, "title caption"},
    {"add.lyric", "Add lyric", ico::subtitles, RUN { library_add_lyric(s); }, {}, "caption line"},
    {"add.shape_pen", "Draw a shape", ico::pen_nib, RUN { (void)s; canvas_request_shape_pen(); }, {}, "pen path bezier"},
    {"add.record_audio", "Record voice", ico::microphone, RUN { add_record_brick(s); shell_inspect(PanelView::Clip); }, {}, "audio mic voiceover"},
    {"add.record_video", "Record camera", ico::video_camera, RUN { add_video_record_brick(s); shell_inspect(PanelView::Clip); }, {}, "webcam video"},
    {"add.photo", "Take a photo", ico::camera, RUN { add_photo_capture_brick(s); shell_inspect(PanelView::Clip); }, {}, "webcam still capture image"},
    {"add.bus", "Add audio bus", ico::tree_structure, RUN { add_bus_brick(s); shell_inspect(PanelView::Clip); }, {}, "submix group mix"},
    // Makeup studio
    {"makeup.save", "Save look", ico::floppy_disk, RUN { (void)s; makeup_save(false); }, {Ctrl | ImGuiKey_S}, "keep makeup"},
    {"makeup.save_as", "Save look as…", ico::floppy_disk_back, RUN { (void)s; makeup_save(true); }, {Ctrl | Shift | ImGuiKey_S}, "copy new name"},
    {"makeup.new", "New look", ico::plus, RUN { (void)s; makeup_new(); }, {Ctrl | ImGuiKey_N}, "blank bare face create"},
    {"makeup.duplicate", "Duplicate look", ico::copy, RUN { (void)s; makeup_duplicate(); }, {Ctrl | ImGuiKey_D}, "copy clone"},
    {"makeup.play", "Play or hold the picture", ico::play, RUN { (void)s; makeup_play(); }, {ImGuiKey_Space, ImGuiKey_K}, "pause freeze"},
    {"makeup.back", "Previous picture", ico::caret_left, RUN { (void)s; makeup_step(-1); }, {ImGuiKey_Comma, ImGuiKey_LeftArrow}, "step frame"},
    {"makeup.forward", "Next picture", ico::caret_right, RUN { (void)s; makeup_step(1); }, {ImGuiKey_Period, ImGuiKey_RightArrow}, "step frame"},
    {"makeup.compare", "Compare with the bare face", ico::square_split_horizontal, RUN { (void)s; makeup_compare(); }, {ImGuiKey_C}, "before after split"},
    {"makeup.all", "Whole picture", ico::corners_out, RUN { (void)s; makeup_zoom(""); }, {ImGuiKey_1, Ctrl | ImGuiKey_0}, "zoom fit"},
    {"makeup.face", "Zoom to the face", ico::user_focus, RUN { (void)s; makeup_zoom("face"); }, {ImGuiKey_2}, "closer"},
    {"makeup.eyes", "Zoom to the eyes", ico::eye, RUN { (void)s; makeup_zoom("eyes"); }, {ImGuiKey_3}, "closer lashes liner"},
    {"makeup.lips", "Zoom to the lips", ico::magnifying_glass_plus, RUN { (void)s; makeup_zoom("lips"); }, {ImGuiKey_4}, "closer mouth"},
    {"makeup.cheeks", "Zoom to the cheeks", ico::magnifying_glass_plus, RUN { (void)s; makeup_zoom("cheeks"); }, {ImGuiKey_5}, "closer blush"},
    {"makeup.phone", "Link iPhone…", ico::qr_code, RUN { (void)s; makeup_phone(); }, {}, "pair connect live camera"},
    // Help
    {"help.start", "Getting started", ico::lifebuoy, RUN { s.show_tutorial = true; s.tutorial_step = 0; }, {}, "tutorial guide learn help"},
};
#undef RUN
#undef IF

std::span<const Command> commands() { return kCommands; }

const Command* command(const char* id) {
    for (const Command& c : kCommands) if (!std::strcmp(c.id, id)) return &c;
    IM_ASSERT(!"unknown command");
    return nullptr;
}
// The editor's and the studio's actions share keys, so each belongs to its
// workspace; everything else works in both.
static bool here(const Command& c) {
    if (!std::strncmp(c.id, "makeup.", 7)) return in_makeup();
    if (!in_makeup()) return true;
    for (const char* group : {"clip.", "track.", "play.", "marker.", "add.", "view.zoom", "view.safe", "view.meter", "view.snap",
                              "view.lib", "view.insp", "view.time", "view.agent", "view.term", "project.export", "project.import", "project.settings", "edit.history"})
        if (!std::strncmp(c.id, group, std::strlen(group))) return false;
    return true;
}
bool command_enabled(const AppState& s, const Command& c) { return here(c) && (!c.enabled || c.enabled(s)); }

const char* command_keys(const Command& c) {
    if (!c.keys[0]) return nullptr;
    static std::unordered_map<ImGuiKeyChord, std::string> s_names;
    auto [it, fresh] = s_names.try_emplace(c.keys[0]);
    if (fresh) {
        ImGuiKeyChord k = c.keys[0];
        std::string n;
        if (k & ImGuiMod_Ctrl)  n += "Ctrl+";
        if (k & ImGuiMod_Shift) n += "Shift+";
        ImGuiKey key = (ImGuiKey)(k & ~ImGuiMod_Mask_);
        switch (key) {
            case ImGuiKey_Equal: n += "+"; break;
            case ImGuiKey_Minus: n += "-"; break;
            case ImGuiKey_Comma: n += ","; break;
            case ImGuiKey_Period: n += "."; break;
            case ImGuiKey_LeftBracket: n += "["; break;
            case ImGuiKey_RightBracket: n += "]"; break;
            case ImGuiKey_Delete: n += "Del"; break;
            default: n += ImGui::GetKeyName(key);
        }
        it->second = n;
    }
    return it->second.c_str();
}

void command_run(AppState& s, const char* id) {
    const Command* c = command(id);
    if (c && command_enabled(s, *c)) c->run(s);
}

// ── Keyboard ─────────────────────────────────────────────────────────────────

void commands_shortcuts(AppState& state) {
    if (terminal_is_focused()) return;
    ImGuiIO& io = ImGui::GetIO();
    const bool modal = ImGui::GetTopMostPopupModal() != nullptr;
    if (!modal && !palette_visible() && (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_K) ||
                                         ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiMod_Shift | ImGuiKey_P))) {
        palette_open();
        return;
    }
    if (modal || palette_visible() || io.WantTextInput) return;

    // Arrows move the playhead even while a slider holds the focus. A plain
    // step is at least one frame and about 5 px at the current zoom.
    bool right = ImGui::IsKeyPressed(ImGuiKey_RightArrow, true), left = ImGui::IsKeyPressed(ImGuiKey_LeftArrow, true);
    if ((right || left) && !in_makeup()) {
        float d = io.KeyShift ? 5.f : std::max(1.f / std::max(tl_fps(state), 1.f), state.tl_zoom > 0.001f ? 5.f / state.tl_zoom : 0.f);
        seek_to(state, std::clamp(state.playhead + (right ? d : -d), 0.f, std::max(state.duration, 0.f)));
        if (ImGui::GetActiveID()) ImGui::ClearActiveID();
        return;
    }
    if (ImGui::IsAnyItemActive()) return;

    if (ImGui::IsKeyPressed(ImGuiKey_L, false) && !io.KeyCtrl && !state.playing && !in_makeup()) { toggle_play(state); return; }
    // The studio's own meaning of a key comes first while it shows.
    for (const bool own : {true, false})
        for (const Command& c : kCommands) {
            if (own != !std::strncmp(c.id, "makeup.", 7) || !here(c)) continue;
            for (ImGuiKeyChord k : c.keys)
                if (k && ImGui::IsKeyChordPressed(k)) {
                    if (command_enabled(state, c)) c.run(state);
                    return;
                }
        }
}

// ── Menu ─────────────────────────────────────────────────────────────────────

bool command_item(AppState& s, const char* id, const char* label) {
    const Command* c = command(id);
    if (!c || !kit::menu_item(c->icon, label ? label : c->title, command_keys(*c), command_enabled(s, *c), c->checked && c->checked(s)))
        return false;
    c->run(s);
    return true;
}

void commands_menu(AppState& s) {
    using namespace kit;
    auto items = [&](std::initializer_list<const char*> ids) {
        for (const char* id : ids) if (id) command_item(s, id); else menu_line();
    };
    if (submenu_begin(ico::file, "File")) {
        items({"project.new", "project.open", "project.home", nullptr, "project.save", "project.save_as", "project.collect", nullptr,
               "project.import", nullptr, "project.export", "project.export_srt", "project.export_blender"});
        submenu_end();
    }
    if (submenu_begin(ico::pencil_simple, "Edit")) {
        items({"edit.undo", "edit.redo", "edit.history", nullptr, "clip.split", "clip.duplicate", "clip.delete", nullptr, "track.add"});
        submenu_end();
    }
    if (submenu_begin(ico::play, "Playback")) {
        items({"play.toggle", "play.start", "play.end", "play.back", "play.forward", "play.loop", nullptr, "marker.add", "marker.prev", "marker.next"});
        submenu_end();
    }
    if (submenu_begin(ico::plus, "Add")) {
        items({"add.text", "add.lyric", "add.shape_pen", nullptr, "add.record_audio", "add.record_video", "add.photo", nullptr, "add.bus"});
        submenu_end();
    }
    if (submenu_begin(ico::layout, "View")) {
        items({"view.edit", "view.makeup", nullptr, "view.library", "view.inspector", "view.timeline", "view.agent", "view.terminal", nullptr,
               "view.zoom_in", "view.zoom_out", "view.zoom_fit", nullptr, "view.safe_zones", "view.meter", "view.snapshot", nullptr,
               "view.bigger", "view.smaller"});
        submenu_end();
    }
    menu_line();
    items({"view.palette", "project.settings", "edit.settings", "help.start"});
}

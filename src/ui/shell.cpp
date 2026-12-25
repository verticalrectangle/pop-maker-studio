#include "shell.h"
#include "canvas.h"
#include "commands.h"
#include "export_ui.h"
#include "kit/kit.h"
#include "library.h"
#include "palette.h"
#include "panel_agent.h"
#include "panel_animation.h"
#include "panel_clip.h"
#include "panel_fx.h"
#include "panel_media.h"
#include "panel_terminal.h"
#include "pipeline.h"
#include "prefs.h"
#include "project_actions.h"
#include "settings.h"
#include "studio_shared.h"
#include "timeline.h"
#include "tutorial.h"
#include "workspace_makeup.h"
#include "../audio.h"
#include "../bg_remove.h"
#include "../history.h"
#include "../ipc_server.h"
#include "../proxy.h"
#include "../recorder.h"
#include "../transcribe.h"
#include "../video_recorder.h"
#include <algorithm>
#include <cmath>
#include <cstring>

using namespace kit;

// The inspector's current view. Panels and the timeline switch it after they
// change the selection.
PanelView s_panel_view = PanelView::Project;

static int s_view_request = -1;
void request_panel_view(PanelView v) { s_view_request = (int)v; }

static Workspace s_workspace = Workspace::Edit;
void shell_show(Workspace w) { s_workspace = w; }
Workspace shell_workspace() { return s_workspace; }

// ── Library groups ───────────────────────────────────────────────────────────

struct LibTab { PanelView view; const char* label; };
struct LibGroup { const char* name; Icon icon; LibTab tabs[3]; int n; };
static const LibGroup kGroups[] = {
    {"Media", ico::film_strip, {{PanelView::LibBin, "Project"}, {PanelView::LibVID, "Videos"}, {PanelView::LibIMG, "Images"}}, 3},
    {"Audio", ico::music_notes, {{PanelView::LibAUD, "Files"}, {PanelView::LibAFX, "Effects"}}, 2},
    {"Text", ico::text_t, {{PanelView::LibText, "Titles"}, {PanelView::LibLyric, "Lyrics"}}, 2},
    {"Shapes", ico::shapes, {{PanelView::LibShape, "Shapes"}}, 1},
    {"Backdrops", ico::gradient, {{PanelView::LibBG, "Backdrops"}}, 1},
    {"Effects", ico::sparkle, {{PanelView::LibFX, "Video"}, {PanelView::LibBFX, "Body"}}, 2},
    {"Filters", ico::circles_three, {{PanelView::LibAdj, "Filters"}}, 1},
    {"Record", ico::microphone, {{PanelView::LibRecord, "Record"}}, 1},
};
static constexpr int kGroupCount = IM_COUNTOF(kGroups);
static int s_lib_tab[kGroupCount] = {};

void shell_open_library(PanelView v) {
    for (int g = 0; g < kGroupCount; ++g)
        for (int t = 0; t < kGroups[g].n; ++t)
            if (kGroups[g].tabs[t].view == v) {
                prefs().library = g;
                s_lib_tab[g] = t;
                prefs().library_open = true;
                s_workspace = Workspace::Edit;
                return;
            }
}
void shell_inspect(PanelView v) {
    s_panel_view = v;
    prefs().inspector_open = true;
}

void shell_toggle_dock(AppState& s, Dock d) {
    bool agent = d == Dock::Agent && !s.agent_panel_open, term = d == Dock::Terminal && !s.terminal_open;
    s.agent_panel_open = agent;
    s.terminal_open = term;
    if (agent) agent_focus_input();
}

// ── Top bar ──────────────────────────────────────────────────────────────────

static void app_menu_button(AppState& state) {
    if (icon_button("##menu", ico::list, "Menu", {.size = 32.f, .icon_size = 20.f, .selected = ImGui::IsPopupOpen("app_menu")}))
        ImGui::OpenPopup("app_menu");
    ImVec2 a{ImGui::GetItemRectMin().x, ImGui::GetItemRectMax().y + 4.f};
    ImGui::SetNextWindowPos(a, ImGuiCond_Appearing);
    if (menu_begin("app_menu")) { commands_menu(state); menu_end(); }
}

static float project_title(AppState& state, float x, float y, float max_w) {
    static bool s_editing = false, s_focus = false;
    static char s_buf[128];
    ImDrawList* dl = ImGui::GetWindowDrawList();
    std::string name = project_name(state);
    float w = std::min(std::max(text_width(Text::Strong, name) + 16.f, 60.f), max_w);
    ImGui::SetCursorScreenPos({x, y});
    if (s_editing) {
        w = std::min(max_w, std::max(w, 200.f));
        ImGui::SetNextItemWidth(w);
        if (s_focus) { ImGui::SetKeyboardFocusHere(); s_focus = false; }
        ImGui::PushFont(fonts.semibold, 16.f);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.f, 6.f));
        bool done = input_text("##name", s_buf, sizeof s_buf, ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
        ImGui::PopStyleVar();
        ImGui::PopFont();
        bool cancel = ImGui::IsKeyPressed(ImGuiKey_Escape, false);
        if (done || ImGui::IsItemDeactivated()) {
            if (!cancel) project_rename(state, s_buf);
            s_editing = false;
        }
        return w;
    }
    if (ImGui::InvisibleButton("##title", {w, metric::row})) {
        s_editing = s_focus = true;
        snprintf(s_buf, sizeof s_buf, "%s", name.c_str());
    }
    float h = anim(ImGui::GetItemID(), ImGui::IsItemHovered());
    if (h > 0.f) dl->AddRectFilled({x, y}, {x + w, y + metric::row}, fade(color::hover, h), radius::m);
    if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_TextInput);
    draw_text(dl, Text::Strong, {x + 8.f, y}, {x + w - 6.f, y + metric::row}, color::text, name);
    tip(state.project_path.empty() ? "Rename" : state.project_path.c_str());
    return w;
}

static void save_status(AppState& state, float x, float y) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const bool dirty = project_dirty(state), never = state.project_path.empty();
    const char* text = dirty || never ? (never ? "Not saved" : "Edited") : "Saved";
    float w = text_width(Text::Caption, text) + 26.f;
    ImGui::SetCursorScreenPos({x, y});
    if (ImGui::InvisibleButton("##save", {w, metric::row}) && (dirty || never)) save_project(state, false);
    bool hot = ImGui::IsItemHovered() && (dirty || never);
    ImU32 c = hot ? color::text : color::text_3;
    draw_icon(dl, dirty || never ? ico::floppy_disk : ico::check, {x + 11.f, y + metric::row * 0.5f}, 15.f, c);
    draw_text(dl, Text::Caption, {x + 22.f, y}, {x + w, y + metric::row}, c, text);
    if (dirty || never) tip("Save", "Ctrl+S");
}

static void topbar(AppState& state, float W) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled({0.f, 0.f}, {W, metric::topbar}, color::panel);
    const float cy = metric::topbar * 0.5f, y = cy - metric::row * 0.5f;

    // Right to left first, so the title knows how much room is left.
    float r = W - 10.f;
    const bool makeup = s_workspace == Workspace::Makeup;
    if (makeup) {
        r = workspace_makeup_actions(r, cy);
    } else {
        r -= 92.f;
        ImGui::SetCursorScreenPos({r, y});
        if (button("Export", {.kind = Kind::Primary, .icon = ico::export_, .width = 92.f, .tip = "Make a video file", .shortcut = "Ctrl+E",
                              .disabled = state.tracks.empty()}))
            state.show_export_modal = true;
        r -= 12.f;
    }
    if (W >= 1240.f) {
        const float sw = 190.f;
        r -= sw;
        ImGui::SetCursorScreenPos({r, y});
        if (ImGui::InvisibleButton("##search", {sw, metric::row})) palette_open();
        float h = anim(ImGui::GetItemID(), ImGui::IsItemHovered());
        dl->AddRectFilled({r, y}, {r + sw, y + metric::row}, mix(color::raised, color::hover, h), radius::m);
        draw_icon(dl, ico::magnifying_glass, {r + 15.f, cy}, 15.f, color::text_3);
        draw_text(dl, Text::Label, {r + 28.f, y}, {r + sw - 52.f, y + metric::row}, color::text_3, "Search");
        draw_text(dl, Text::Caption, {r + sw - 60.f, y}, {r + sw - 10.f, y + metric::row}, color::text_3, "Ctrl+K", Align::Right);
    } else {
        r -= 32.f;
        ImGui::SetCursorScreenPos({r, cy - 16.f});
        if (icon_button("##search", ico::magnifying_glass, "Search commands", {.shortcut = "Ctrl+K", .size = 32.f})) palette_open();
    }
    r -= 8.f;
    for (const char* id : {"edit.redo", "edit.undo"}) {
        const Command* c = command(id);
        r -= 32.f;
        ImGui::SetCursorScreenPos({r, cy - 16.f});
        if (icon_button(id, c->icon, c->title, {.shortcut = command_keys(*c), .size = 32.f, .disabled = !command_enabled(state, *c)})) c->run(state);
    }

    // Centre: workspaces.
    const float ww = 200.f, wx = snap((W - ww) * 0.5f);
    ImGui::SetCursorScreenPos({wx, y});
    int ws = (int)s_workspace;
    if (segmented("##workspace", &ws, {{"Edit", ico::film_strip}, {"Makeup", ico::eye_closed}}, ww)) shell_show((Workspace)ws);

    // Left: menu, home, title, save state.
    ImGui::SetCursorScreenPos({14.f, cy - 16.f});
    app_menu_button(state);
    ImGui::SetCursorScreenPos({52.f, cy - 16.f});
    if (icon_button("##home", ico::house, "Back to projects", {.size = 32.f})) {
        shell_show(Workspace::Edit);
        if (state.in_studio) project_go_home(state);
    }
    float x = 90.f;
    if (makeup) { workspace_makeup_title(x, wx - 16.f, y); return; }
    x += project_title(state, x, y, std::max(80.f, wx - x - 120.f)) + 6.f;
    save_status(state, x, y);
}

void shell_topbar_home(AppState& state) {
    float W = ImGui::GetIO().DisplaySize.x;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float cy = metric::topbar * 0.5f;
    dl->AddRect({24.f, cy - 9.f}, {34.f, cy + 9.f}, color::text, 1.5f, 0, 2.f);
    draw_text(dl, Text::Strong, {46.f, 0.f}, {260.f, metric::topbar}, color::text, "Pop Maker Studio");
    ImGui::SetCursorScreenPos({W - 24.f - 32.f, cy - 16.f});
    if (icon_button("##settings", ico::gear_six, "Settings", {.size = 32.f})) state.show_settings_modal = true;
    // Looks need no project: the studio opens straight from here.
    const float mw = 138.f;
    ImGui::SetCursorScreenPos({W - 24.f - 32.f - 8.f - mw, cy - metric::row * 0.5f});
    if (button("Makeup studio", {.icon = ico::eye_closed, .width = mw, .tip = "Design makeup looks on your own face", .shortcut = "Ctrl+2"})) shell_show(Workspace::Makeup);
}

// ── Rail and library ─────────────────────────────────────────────────────────

static bool rail_button(const char* label, Icon ic, bool selected, float h, ImU32 live = 0) {
    ImGuiID id = ImGui::GetID(label);
    ImVec2 p = ImGui::GetCursorScreenPos();
    bool hit = ImGui::InvisibleButton(label, {metric::rail, h});
    float hv = anim(id, ImGui::IsItemHovered()), on = anim(id + 1, selected, motion::normal);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    float cx = p.x + metric::rail * 0.5f;
    ImVec2 a{cx - 20.f, p.y + 4.f}, b{cx + 20.f, p.y + 30.f};
    if (hv > 0.f || on > 0.f)
        dl->AddRectFilled(a, b, on > 0.f ? fade(color::accent, 0.15f * on) : fade(color::hover, hv), radius::m);
    ImU32 fg = live ? live : mix(mix(color::text_2, color::text, hv), color::accent, on);
    draw_icon(dl, ic, {cx, p.y + 17.f}, 20.f, fg, selected || live);
    if (h > 40.f)
        draw_text(dl, Text::Micro, {p.x + 1.f, p.y + 31.f}, {p.x + metric::rail - 1.f, p.y + 46.f},
                  selected ? color::text : mix(color::text_3, color::text_2, hv), label, Align::Center);
    else tip(label);
    return hit;
}

static void rail(AppState& state, float h) {
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.f, 0.f));
    ImGui::SetCursorPos({0.f, 6.f});
    const bool tight = h < kGroupCount * 50.f + 3 * 36.f + 16.f;
    for (int g = 0; g < kGroupCount; ++g) {
        bool sel = prefs().library_open && prefs().library == g;
        bool live = !std::strcmp(kGroups[g].name, "Record") && (recorder_active() || vrecorder_active());
        if (rail_button(kGroups[g].name, kGroups[g].icon, sel, tight ? 36.f : 50.f, live ? color::record : 0)) {
            prefs().library_open = !sel;
            prefs().library = g;
        }
    }
    ImGui::SetCursorPos({0.f, h - 3 * 36.f - 6.f});
    if (rail_button("Agent", ico::chat_teardrop_text, state.agent_panel_open, 36.f)) shell_toggle_dock(state, Dock::Agent);
    if (rail_button("Terminal", ico::terminal_window, state.terminal_open, 36.f)) shell_toggle_dock(state, Dock::Terminal);
    if (rail_button("Settings", ico::gear_six, false, 36.f)) state.show_settings_modal = true;
    ImGui::PopStyleVar();
}

// Title row of a side panel; returns the left edge for extra buttons.
static void panel_header(const char* title, bool* open, const char* close_tip) {
    ImVec2 p = ImGui::GetWindowPos();
    float w = ImGui::GetWindowWidth();
    draw_text(ImGui::GetWindowDrawList(), Text::Heading, {p.x + metric::pad, p.y}, {p.x + w - 44.f, p.y + metric::header}, color::text, title);
    ImGui::SetCursorPos({w - 36.f, 6.f});
    if (icon_button("##close", ico::x, close_tip, {.icon_size = 15.f})) *open = false;
}

static void library_area(AppState& state) {
    const LibGroup& g = kGroups[std::clamp(prefs().library, 0, kGroupCount - 1)];
    int& tab = s_lib_tab[&g - kGroups];
    panel_header(g.name, &prefs().library_open, "Close");
    ImGui::SetCursorPos({metric::pad, metric::header});
    if (g.n > 1) {
        const char* labels[3];
        for (int i = 0; i < g.n; ++i) labels[i] = g.tabs[i].label;
        ImGui::PushID(g.name);
        ImGui::BeginChild("##tabs", {ImGui::GetWindowWidth() - metric::pad * 2.f, 34.f});
        tabs("##t", &tab, std::span<const char* const>(labels, (size_t)g.n));
        ImGui::EndChild();
        ImGui::PopID();
    }
    ImGui::SetCursorPos({0.f, metric::header + (g.n > 1 ? 36.f : 0.f)});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(metric::pad, space::s));
    ImGui::PushID((int)g.tabs[tab].view);
    ImGui::BeginChild("##body", {0.f, 0.f}, ImGuiChildFlags_AlwaysUseWindowPadding);
    ImGui::PopStyleVar();
    library_panel(state, g.tabs[tab].view);
    ImGui::EndChild();
    ImGui::PopID();
}

// ── Canvas ───────────────────────────────────────────────────────────────────

static void meter(ImVec2 min, float h) {
    LoudnessSnapshot m = audio_master_meter();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float w = 72.f;
    ImVec2 max{min.x + w, min.y + h};
    dl->AddRectFilled(min, max, hex(0x141417, 0.92f), radius::m);
    auto frac = [](float lin) { return std::clamp((lin > 1e-6f ? 20.f * std::log10(lin) + 60.f : 0.f) / 60.f, 0.f, 1.f); };
    float top = min.y + 14.f, bot = max.y - 46.f;
    for (int c = 0; c < 2; ++c) {
        float x = min.x + 25.f + (float)c * 13.f, f = frac(c ? m.peak_r : m.peak_l), y = bot - (bot - top) * f;
        dl->AddRectFilled({x, top}, {x + 9.f, bot}, color::raised, 2.f);
        if (f > 0.f) dl->AddRectFilled({x, y}, {x + 9.f, bot}, f > 0.95f ? color::danger : f > 0.8f ? color::warn : color::ok, 2.f);
        dl->AddRectFilled({x, top - 6.f}, {x + 9.f, top - 3.f}, m.clipped ? color::danger : color::raised, 1.f);
    }
    auto line = [&](float y, const char* k, float v) {
        char b[16];
        if (v > -100.f) snprintf(b, sizeof b, "%.1f", v); else snprintf(b, sizeof b, "–");
        draw_text(dl, Text::NumSmall, {min.x + 8.f, y}, {min.x + 20.f, y + 16.f}, color::text_3, k);
        draw_text(dl, Text::NumSmall, {min.x + 20.f, y}, {max.x - 8.f, y + 16.f}, color::text, b, Align::Right);
    };
    line(max.y - 38.f, "M", m.momentary_lufs);
    line(max.y - 21.f, "I", m.integrated_lufs);
}

// What the agent just did, top right over the picture.
static void agent_activity(AppState& state, ImVec2 stage, float sw) {
    static double s_changed = -1e9;
    static std::string s_last;
    std::string now;
    if (!state.agent_log.empty()) {
        const std::string& m = state.agent_log.front().method;
        const bool looks_only = m.starts_with("get_") || m.starts_with("list_");
        now = looks_only ? s_last : action_words(m);
    }
    if (now != s_last) { s_last = now; s_changed = ImGui::GetTime(); }
    bool show = !now.empty() && ImGui::GetTime() - s_changed < 3.0;
    float a = anim(ImGui::GetID("agent_activity"), show, motion::normal);
    if (a <= 0.f) return;
    float w = std::min(text_width(Text::Caption, now) + 40.f, std::min(280.f, sw - 16.f));
    ImVec2 q{stage.x + sw - 8.f, stage.y + 8.f + 26.f}, p{q.x - w, q.y - 26.f};
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p, q, fade(hex(0x1A1A1E, 0.92f), a), 13.f);
    draw_icon(dl, ico::chat_teardrop_text, {p.x + 15.f, p.y + 13.f}, 14.f, fade(color::accent, a), true);
    draw_text(dl, Text::Caption, {p.x + 27.f, p.y}, {q.x - 10.f, q.y}, fade(color::text, a), now);
}

static void canvas_area(AppState& state) {
    ImVec2 zp = ImGui::GetWindowPos(), zs = ImGui::GetWindowSize();
    float aw = zs.x - 24.f, ah = zs.y - 20.f;
    if (aw < 40.f || ah < 40.f) return;
    float asp = state.format == OutputFormat::Horizontal ? 16.f / 9.f : state.format == OutputFormat::Square ? 1.f : 9.f / 16.f;
    float sw = aw, sh = aw / asp;
    if (sh > ah) { sh = ah; sw = ah * asp; }
    sw = std::floor(sw); sh = std::floor(sh);
    ImVec2 stage{std::floor(zp.x + (zs.x - sw) * 0.5f), std::floor(zp.y + (zs.y - sh) * 0.5f)};
    ImGui::SetCursorScreenPos(stage);
    ImGui::Dummy({sw, sh});
    draw_preview(state, stage, sw, sh);

    if (state.show_master_meter) meter({zp.x + zs.x - 84.f, zp.y + 12.f}, std::min(220.f, zs.y - 24.f));
    agent_activity(state, stage, sw);

    // One status line at a time, most fundamental first.
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (!state.slot_open_queue.empty() && state.slot_open_total > 0) {
        int done = state.slot_open_total - (int)state.slot_open_queue.size();
        char msg[64];
        snprintf(msg, sizeof msg, "Opening media %d of %d", done, state.slot_open_total);
        canvas_banner(dl, stage, sw, sh, msg, (float)done / (float)state.slot_open_total);
    } else if (audio_loading()) canvas_banner(dl, stage, sw, sh, "Loading audio", -1.f);
    else if (proxy_is_generating()) canvas_banner(dl, stage, sw, sh, "Preparing preview", -1.f);
    else if (state.extract_running) canvas_banner(dl, stage, sw, sh, "Extracting audio", -1.f);
    else {
        for (auto& tr : state.tracks)
            for (auto& cl : tr.clips) {
                if (!clip_is_videolike_type(cl.clip_type) || cl.text.empty()) continue;
                std::string fail = proxy_failure(cl.text);
                if (fail.empty()) continue;
                canvas_banner(dl, stage, sw, sh, fail.c_str(), -2.f);
                return;
            }
    }
}

// ── Inspector ────────────────────────────────────────────────────────────────

// Coupled effect chains of the selected content clip.
struct HostFx { int track = -1, video = -1, audio = -1; };
static HostFx host_fx(const AppState& s) {
    HostFx h;
    if (s.selected_track < 0 || s.selected_track >= (int)s.tracks.size()) return h;
    auto& clips = s.tracks[(size_t)s.selected_track].clips;
    if (s.selected_clip < 0 || s.selected_clip >= (int)clips.size()) return h;
    for (int k = 0; k < (int)clips.size(); ++k) {
        const Clip& c = clips[(size_t)k];
        if (!c.fx_coupled || (c.clip_type != ClipType::MultiFX && c.clip_type != ClipType::AudioMultiFX)) continue;
        if (fx_coupled_host(s, s.selected_track, c) != s.selected_clip) continue;
        h.track = s.selected_track;
        (c.clip_type == ClipType::MultiFX ? h.video : h.audio) = k;
    }
    return h;
}

static void decouple(AppState& state, const HostFx& h) {
    Clip& b = state.tracks[(size_t)h.track].clips[(size_t)h.video];
    int host = fx_coupled_host(state, h.track, b);
    float len = b.end - b.start;
    b.fx_coupled = false;
    b.fx_host_sid.clear();
    if (host >= 0) {
        const Clip& hc = state.tracks[(size_t)h.track].clips[(size_t)host];
        b.start = hc.end;
        b.end = hc.end + std::clamp(len, 0.5f, 2.f);
    }
    history_push(state, "Detach effects");
    s_panel_view = PanelView::Clip;
}

static void inspector_area(AppState& state) {
    const int st = state.selected_track, sc = state.selected_clip;
    const bool sel = st >= 0 && st < (int)state.tracks.size() && sc >= 0 && sc < (int)state.tracks[(size_t)st].clips.size();
    const Clip* clip = sel ? &state.tracks[(size_t)st].clips[(size_t)sc] : nullptr;
    const PanelView own = pv_derive(state);
    HostFx h = host_fx(state);

    // A new selection picks its own view, unless the timeline asked for one or
    // the user is reading the history.
    static int s_track = -1, s_clip = -1;
    if (s_view_request >= 0) s_panel_view = (PanelView)s_view_request;
    else if (st != s_track || sc != s_clip) {
        if (s_panel_view != PanelView::History || pv_is_override(own) || !sel) s_panel_view = own;
    }
    s_view_request = -1;
    s_track = st; s_clip = sc;

    struct Tab { PanelView view; const char* label; };
    Tab list[6];
    int n = 0;
    const bool many = state.clip_selection.size() > 1;
    if (!sel) list[n++] = {PanelView::Project, "Project"};
    else if (many) list[n++] = {PanelView::Clip, "Selection"};
    else if (pv_is_override(own)) list[n++] = {own, own == PanelView::OverrideBG ? "Backdrop" : own == PanelView::OverrideAdj ? "Filter" : "Effect"};
    else {
        // A lyric video is a script clip; its style matters more than its script.
        const bool lyric_video = clip->clip_type == ClipType::Script && clip->script_path.starts_with("pms:typography/");
        if (lyric_video) list[n++] = {PanelView::Typography, "Lyric style"};
        list[n++] = {PanelView::Clip, lyric_video ? "Layout" : clip->clip_type == ClipType::Video && is_image_path(clip->text) ? "Image" : clip->rec_photo ? "Photo" : clip_type_name(clip->clip_type)};
        if (clip->clip_type == ClipType::Lyrics) list[n++] = {PanelView::Typography, "Lyric video"};
        if (h.video >= 0) list[n++] = {PanelView::HostFX, "Effects"};
        if (h.audio >= 0) list[n++] = {PanelView::HostAudioFX, "Audio"};
        if (clip->clip_type == ClipType::VideoRecord) list[n++] = {PanelView::Filters, "Face"};
    }
    list[n++] = {PanelView::History, "History"};

    int cur = -1;
    const char* labels[6];
    for (int i = 0; i < n; ++i) { labels[i] = list[i].label; if (list[i].view == s_panel_view) cur = i; }
    if (cur < 0) { cur = 0; s_panel_view = list[0].view; }

    float w = ImGui::GetWindowWidth();
    ImGui::SetCursorPos({metric::pad, 5.f});
    ImGui::BeginChild("##tabs", {w - metric::pad - 40.f, 34.f});
    if (tabs("##inspector", &cur, std::span<const char* const>(labels, (size_t)n))) s_panel_view = list[cur].view;
    ImGui::EndChild();
    ImGui::SetCursorPos({w - 36.f, 6.f});
    if (icon_button("##close", ico::x, "Close inspector", {.icon_size = 15.f})) prefs().inspector_open = false;

    ImGui::SetCursorPos({0.f, metric::header + 2.f});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(metric::pad, space::s));
    ImGui::PushID((int)s_panel_view);
    ImGui::BeginChild("##body", {0.f, 0.f}, ImGuiChildFlags_AlwaysUseWindowPadding);
    ImGui::PopStyleVar();
    float pw = ImGui::GetContentRegionAvail().x;
    switch (s_panel_view) {
        case PanelView::Filters:              panel_face_filters(state, pw); break;
        case PanelView::Typography:           panel_typography(state, pw); break;
        case PanelView::HostAudioFX:          panel_audio_multifx_for(state, pw, h.track, h.audio); break;
        case PanelView::HostFX:
            panel_multifx_for(state, pw, h.track, h.video);
            // The panel may have removed the brick it was showing.
            h = host_fx(state);
            if (h.video >= 0) {
                gap(space::s);
                if (button("Detach effects", {.icon = ico::link_break, .tip = "Turn this chain into its own clip"})) decouple(state, h);
            }
            break;
        case PanelView::Project:              panel_project(state, pw); break;
        case PanelView::History:              panel_history(state, pw); break;
        case PanelView::OverrideFX:
        case PanelView::OverrideAdj:          panel_fx_clip(state, pw); break;
        case PanelView::OverrideBG:           panel_background(state, pw); break;
        case PanelView::OverrideAudioFX:      panel_audio_fx_clip(state, pw); break;
        case PanelView::OverrideMultiFX:      panel_multifx(state, pw); break;
        case PanelView::OverrideAudioMultiFX: panel_audio_multifx(state, pw); break;
        default:                              panel_clip(state, pw); break;
    }
    ImGui::Dummy({1.f, space::xl});     // an item, so ImGui knows where a panel that placed its last control by hand ends
    ImGui::EndChild();
    ImGui::PopID();
}

// ── Timeline ─────────────────────────────────────────────────────────────────

static void timeline_area(AppState& state) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetWindowPos(), s = ImGui::GetWindowSize();
    const float bar = 36.f, cy = p.y + bar * 0.5f;
    float x = p.x + 8.f;
    auto at = [&](float w) { ImGui::SetCursorScreenPos({x, cy - 14.f}); x += w; };
    auto cmd = [&](const char* id) {
        const Command* c = command(id);
        at(30.f);
        if (icon_button(id, c->icon, c->title, {.shortcut = command_keys(*c), .icon_size = 17.f, .selected = c->checked && c->checked(state),
                        .disabled = !command_enabled(state, *c)}))
            c->run(state);
    };
    auto sep = [&] { x += 5.f; vline(dl, x, cy - 8.f, cy + 8.f, color::line_strong); x += 6.f; };

    at(30.f);
    if (icon_button("##snap", ico::magnet_straight, timeline_snapping() ? "Snapping on. Hold Ctrl to skip it" : "Snapping off",
                    {.icon_size = 17.f, .selected = timeline_snapping()}))
        timeline_snapping() = !timeline_snapping();
    sep();
    for (const char* id : {"clip.split", "clip.duplicate", "clip.delete"}) cmd(id);
    sep();
    for (const char* id : {"track.add", "marker.prev", "marker.add", "marker.next", "play.loop"}) cmd(id);

    // Zoom is shown as the position between "whole project" and the closest
    // view, on a log scale so equal travel feels equal.
    const float zmax = 4000.f, zmin = state.tl_zoom_min;
    const float zw = s.x > 760.f ? 120.f : 0.f;
    x = p.x + s.x - 12.f - 30.f * 3.f - zw;
    cmd("view.zoom_fit");
    cmd("view.zoom_out");
    if (zw > 0.f && zmax > zmin * 1.001f) {
        float u = std::clamp(std::log(std::max(state.tl_zoom, zmin) / zmin) / std::log(zmax / zmin), 0.f, 1.f);
        ImGui::SetCursorScreenPos({x + 2.f, cy - 10.f});
        ImGui::InvisibleButton("##zoom", {zw - 4.f, 20.f});
        bool act = ImGui::IsItemActive();
        float x0 = x + 8.f, x1 = x + zw - 8.f;
        if (act) {
            u = std::clamp((ImGui::GetIO().MousePos.x - x0) / (x1 - x0), 0.f, 1.f);
            // Keep the playhead where it is while zooming.
            float at_px = state.playhead * state.tl_zoom - state.tl_scroll;
            state.tl_zoom = zmin * std::pow(zmax / zmin, u);
            state.tl_scroll = std::max(0.f, state.playhead * state.tl_zoom - at_px);
        }
        float h = anim(ImGui::GetItemID(), ImGui::IsItemHovered() || act);
        dl->AddRectFilled({x0, cy - 1.f}, {x1, cy + 1.f}, hex(0xFFFFFF, 0.14f), 1.f);
        dl->AddCircleFilled({x0 + (x1 - x0) * u, cy}, 5.f + h, mix(color::text_2, color::text, h));
        x += zw;
    }
    cmd("view.zoom_in");

    ImVec2 o{p.x, p.y + bar};
    ImGui::SetCursorScreenPos(o);
    ImGui::Dummy({s.x, s.y - bar});
    draw_timeline(state, o, s.x, s.y - bar);
}

// ── Dock ─────────────────────────────────────────────────────────────────────

static void dock_area(AppState& state) {
    ImVec2 s = ImGui::GetWindowSize();
    bool open = true;
    panel_header(state.agent_panel_open ? "Agent" : "Terminal", &open, "Close");
    ImGui::SetCursorPos({0.f, metric::header - 2.f});
    float h = s.y - metric::header + 2.f;
    if (state.agent_panel_open) {
        // The input grows with staged files; the log takes the rest.
        float in_h = agent_input_height(), log_h = std::max(20.f, h - in_h);
        if (ImGui::BeginChild("##agent_log_zone", {s.x, log_h})) draw_agent_log(state, s.x, log_h);
        ImGui::EndChild();
        ImGui::SetCursorPos({0.f, metric::header - 2.f + log_h});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(metric::pad, space::s));
        if (ImGui::BeginChild("##agent_inp_zone", {s.x, in_h}, ImGuiChildFlags_AlwaysUseWindowPadding,
                              ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse))
            draw_agent_input(state, s.x - metric::pad * 2.f);
        ImGui::EndChild();
        ImGui::PopStyleVar();
    } else {
        if (ImGui::BeginChild("##term_zone", {s.x, h})) draw_terminal_panel(state, s.x, h);
        ImGui::EndChild();
    }
    if (!open) shell_toggle_dock(state, Dock::None);
}

// ── Layout ───────────────────────────────────────────────────────────────────

static bool area(const char* id, ImVec2 min, ImVec2 max, ImU32 bg, ImGuiWindowFlags flags = 0) {
    ImGui::SetCursorScreenPos(min);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, bg);
    bool v = ImGui::BeginChild(id, {max.x - min.x, max.y - min.y}, 0,
                               flags | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleColor();
    return v;
}

static void edit_workspace(AppState& state, ImVec2 o, ImVec2 end) {
    Prefs& p = prefs();
    const float W = end.x - o.x, H = end.y - o.y, seam = 1.f;
    const float x0 = o.x + metric::rail + seam;

    // Sizes fit the window first and the remembered value second, so a layout
    // made on a big screen still works on a laptop.
    const float lib_def = W >= 1700.f ? 328.f : 268.f, insp_def = W >= 1700.f ? 340.f : 292.f;
    const float canvas_min = 320.f;
    const float lib_max = std::max(220.f, std::min(560.f, W * 0.38f)), insp_max = std::max(260.f, std::min(640.f, W * 0.42f));
    float lib = p.library_open ? std::clamp(p.library_w > 0.f ? p.library_w : lib_def, 220.f, lib_max) : 0.f;
    float insp = p.inspector_open ? std::clamp(p.inspector_w > 0.f ? p.inspector_w : insp_def, 260.f, insp_max) : 0.f;
    float over = lib + insp + canvas_min - (end.x - x0);
    if (over > 0.f) { float d = std::min(over, std::max(0.f, insp - 260.f)); insp -= d; lib = std::max(0.f, lib - (over - d)); }

    const bool dock_open = state.agent_panel_open || state.terminal_open;
    const float strips = (pipeline_visible(state) ? 32.f : 0.f) + (transcribe_search_running() ? 32.f : 0.f);
    const float body_min = 200.f, tl_min = 150.f, tl_def = std::clamp(H * 0.31f, 220.f, 340.f);
    float dock = dock_open ? std::clamp(p.dock_h > 0.f ? p.dock_h : 240.f, 140.f, H * 0.6f) : 0.f;
    float tl_max = std::max(tl_min, H - body_min - dock - strips);
    float tl = p.timeline_open ? std::clamp(p.timeline_h > 0.f ? p.timeline_h : tl_def, tl_min, tl_max) : 0.f;

    float y_dock = end.y - dock, y_tl = y_dock - tl, y_body = y_tl - strips;
    // Handles go first: they claim the mouse before the panels see it.
    if (dock_open && splitter("dock", {x0, y_dock}, {end.x, y_dock}, &dock, 140.f, H * 0.6f, 240.f, -1)) p.dock_h = dock;
    if (p.timeline_open && splitter("timeline", {x0, y_tl}, {end.x, y_tl}, &tl, tl_min, tl_max, tl_def, -1)) p.timeline_h = tl;
    if (p.library_open && splitter("library", {x0 + lib, o.y}, {x0 + lib, y_body}, &lib, 220.f, lib_max, lib_def, +1)) p.library_w = lib;
    if (p.inspector_open && splitter("inspector", {end.x - insp, o.y}, {end.x - insp, y_body}, &insp, 260.f, insp_max, insp_def, -1)) p.inspector_w = insp;

    if (area("##rail", o, {o.x + metric::rail, end.y}, color::panel)) rail(state, H);
    ImGui::EndChild();

    if (p.library_open) {
        if (area("##library", {x0, o.y}, {x0 + lib, y_body}, color::panel)) library_area(state);
        ImGui::EndChild();
    }
    const float cx0 = x0 + lib, cx1 = end.x - insp, y_tr = y_body - metric::transport;
    if (area("##canvas", {cx0, o.y}, {cx1, y_tr}, color::floor)) canvas_area(state);
    ImGui::EndChild();
    if (area("##transport", {cx0, y_tr}, {cx1, y_body}, color::floor)) transport_bar(state, {cx0, y_tr}, {cx1, y_body});
    ImGui::EndChild();
    if (p.inspector_open) {
        if (area("##inspector", {end.x - insp, o.y}, {end.x, y_body}, color::panel)) inspector_area(state);
        ImGui::EndChild();
    }
    // Collapsed panels leave a small tab to bring them back.
    auto reopen = [&](const char* id, ImVec2 pos, Icon ic, const char* t, bool* open) {
        ImGui::SetCursorScreenPos(pos);
        if (icon_button(id, ic, t, {.icon_size = 16.f})) *open = true;
    };
    if (!p.inspector_open) reopen("##open_inspector", {end.x - 36.f, o.y + 6.f}, ico::sliders_horizontal, "Show inspector", &p.inspector_open);
    if (!p.timeline_open) reopen("##open_timeline", {x0 + lib + 180.f, y_tr + 8.f}, ico::rows, "Show timeline", &p.timeline_open);

    float y = y_body;
    if (strips > 0.f) {
        if (area("##status", {x0, y_body + seam}, {end.x, y_tl}, color::panel)) {
            float sw = end.x - x0;
            draw_pipeline_strip(state, sw);
            draw_search_strip(sw);
        }
        ImGui::EndChild();
        y = y_tl;
    }
    if (p.timeline_open) {
        if (area("##tl_zone", {x0, y + seam}, {end.x, y_dock}, color::panel)) timeline_area(state);
        ImGui::EndChild();
    }
    if (dock_open) {
        if (area("##dock", {x0, y_dock + seam}, end, color::panel)) dock_area(state);
        ImGui::EndChild();
    }
}

void shell_draw(AppState& state) {
    ImVec2 ds = ImGui::GetIO().DisplaySize;
    ImVec2 o{0.f, metric::topbar + 1.f};
    ImGui::SetCursorScreenPos({0.f, 0.f});
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.f, 0.f));
    topbar(state, ds.x);
    ImGui::PopStyleVar();

    if (s_workspace == Workspace::Makeup) {
        if (area("##makeup", o, ds, color::floor)) workspace_makeup(state, o, {ds.x - o.x, ds.y - o.y});
        ImGui::EndChild();
    } else {
        edit_workspace(state, o, ds);
    }

    draw_export_modal(state);
    tutorial_draw(state);
}

#include "screens.h"
#include "kit/kit.h"
#include "library.h"
#include "project_actions.h"
#include "settings.h"
#include "shell.h"
#include "studio_shared.h"
#include "../audio.h"
#include "../engine_seams.h"
#include "../filepicker.h"
#include "../globals.h"
#include "../history.h"
#include "../project.h"
#include "../transcribe.h"
#include "../video.h"
#include "json.hpp"
#include <algorithm>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sys/stat.h>
#include <imgui_internal.h>   // GetTopMostPopupModal

namespace fs = std::filesystem;
using namespace kit;

// ── Autosave / crash recovery ───────────────────────────────────────────────────
// We continuously write the live project to a fixed recovery slot while editing.
// On a clean shutdown the slot is deleted; if the app crashes it survives, and the
// launcher offers to restore it on the next start.
static std::string when(const std::string& path);

static bool project_has_content(const AppState& s) {
    for (auto& tr : s.tracks)
        if (!tr.clips.empty()) return true;
    return false;
}

void autosave_tick(AppState& state, float dt) {
    static float    accum    = 0.f;
    static int      last_pos = -999999;  // history cursor at the last successful write
    const float     INTERVAL = 20.f;     // seconds between recovery writes

    accum += dt;
    if (accum < INTERVAL) return;
    accum = 0.f;
    autosave_now(state);
}

void autosave_now(AppState& state) {
    static int last_pos = -999999;       // history cursor at the last successful write
    if (!project_has_content(state) || !project_dirty(state)) return;
    int pos = history_pos();
    if (pos == last_pos) return;         // nothing changed since the last write

    try {
        fs::create_directories(fs::path(recovery_pms_path()).parent_path());
        std::string tmp = recovery_pms_path() + ".tmp";
        if (project_save(state, tmp)) {
            std::error_code ec;
            fs::rename(tmp, recovery_pms_path(), ec);   // atomic swap
            if (ec) { fs::remove(tmp, ec); return; }
            nlohmann::json m;
            m["orig_path"] = state.project_path;
            m["name"]      = state.project_path.empty()
                                 ? std::string("Untitled project")
                                 : fs::path(state.project_path).stem().string();
            std::ofstream(recovery_meta_path()) << m.dump(2);
            last_pos = pos;
        }
    } catch (...) {}
}

bool recovery_available(std::string* name, std::string* since) {
    if (!fs::exists(recovery_pms_path())) return false;
    if (name) {
        *name = "Recovered project";
        try {
            std::ifstream f(recovery_meta_path());
            if (f) {
                auto j = nlohmann::json::parse(f, nullptr, false);
                if (!j.is_discarded() && j.contains("name"))
                    *name = j["name"].get<std::string>();
            }
        } catch (...) {}
    }
    if (since) *since = when(recovery_pms_path());
    return true;
}

// ── Project actions ───────────────────────────────────────────────────────────
void enter_new_project(AppState& state) {
    // Reset to a blank project but keep the environment flags (models/skip), or
    // the setup screen would reappear, and enter the editor.
    bool mr = state.models_ready, ms = state.models_skipped;
    transcribe_cancel(); history_clear();
    audio_reset(); audio_clips_clear(); video_close();
    state = AppState{};
    state.models_ready = mr; state.models_skipped = ms;
    state.splash_timer = 0.f;
    state.in_studio    = true;
    audio_init();
    history_push(state, "New project");
    mark_project_clean(state);
}

// Restore the crash-recovery slot into the live editor. Unlike open_project_path
// we point project_path at the *original* location (from the meta sidecar), so the
// next Save lands where the user expected — not on the recovery file itself.
static void restore_recovery(AppState& state) {
    AppState loaded;
    if (!project_load(loaded, recovery_pms_path())) return;
    std::string orig;
    try {
        std::ifstream f(recovery_meta_path());
        if (f) {
            auto j = nlohmann::json::parse(f, nullptr, false);
            if (!j.is_discarded() && j.contains("orig_path"))
                orig = j["orig_path"].get<std::string>();
        }
    } catch (...) {}
    bool mr = state.models_ready, ms = state.models_skipped;
    transcribe_cancel(); history_clear();
    audio_reset(); audio_clips_clear(); video_close();
    state = std::move(loaded);
    state.models_ready = mr; state.models_skipped = ms;
    state.project_path = orig;   // may be empty → Save will prompt for a location
    state.splash_timer = 0.f;
    state.in_studio    = true;
    audio_init();
    queue_video_slot_opens(state);
    for (auto& tr : state.tracks)
        for (auto& cl : tr.clips)
            if (cl.clip_type == ClipType::Audio && !cl.text.empty())
                audio_source_ensure(cl.text);
    history_push(state, "Recovered project");
    mark_project_clean(state);
}

// ── Home ─────────────────────────────────────────────────────────────────────

// "Just now", "12 min ago", "Yesterday", "Mar 4".
static std::string when(const std::string& path) {
    struct stat st{};
    if (stat(path.c_str(), &st) != 0) return "";
    std::time_t now = std::time(nullptr);
    long d = (long)(now - st.st_mtime);
    char b[40];
    if (d < 60) return "Just now";
    if (d < 3600) { snprintf(b, sizeof b, "%ld min ago", d / 60); return b; }
    std::tm t{}, n{};
    localtime_r(&st.st_mtime, &t);
    localtime_r(&now, &n);
    if (t.tm_year == n.tm_year && t.tm_yday == n.tm_yday) { snprintf(b, sizeof b, "%ld h ago", d / 3600); return b; }
    if (d < 2 * 86400 && (n.tm_yday - t.tm_yday == 1 || n.tm_yday == 0)) return "Yesterday";
    std::strftime(b, sizeof b, t.tm_year == n.tm_year ? "%b %-d" : "%b %-d, %Y", &t);
    return b;
}

static void format_card(AppState& state, OutputFormat f, const char* name, const char* hint, float rw, float rh, float w) {
    ImGui::PushID(name);
    const float h = 104.f;
    if (ImGui::InvisibleButton("##new", {w, h})) project_new(state, f);
    ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
    float hv = anim(ImGui::GetItemID(), ImGui::IsItemHovered());
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(a, b, mix(color::panel, color::raised, hv), radius::l);
    ImVec2 c{a.x + 44.f, (a.y + b.y) * 0.5f}, r0{snap(c.x - rw * 0.5f), snap(c.y - rh * 0.5f)};
    dl->AddRectFilled(r0, {r0.x + rw, r0.y + rh}, mix(hex(0x2B2B31), fade(color::accent, 0.22f), hv), 4.f);
    dl->AddRect(r0, {r0.x + rw, r0.y + rh}, mix(hex(0x55555F), color::accent, hv), 4.f, 0, 1.5f);
    draw_icon(dl, ico::plus, c, 16.f, mix(color::text_2, color::accent, hv));
    draw_text(dl, Text::Strong, {a.x + 88.f, c.y - 21.f}, {b.x - 12.f, c.y - 1.f}, color::text, name);
    draw_text(dl, Text::Caption, {a.x + 88.f, c.y + 1.f}, {b.x - 12.f, c.y + 19.f}, color::text_3, hint);
    ImGui::PopID();
}

// The poster at its own shape over a dimmed, cropped copy of itself, so
// vertical and landscape projects sit in one tidy grid.
static void draw_poster(ImDrawList* dl, const Thumb& t, const CardEvent& e) {
    draw_thumb(dl, t, e.pic_min, e.pic_max, radius::m, ico::film_slate);
    if (t.state != ThumbState::Ready || t.h <= 0.f) return;
    dl->AddRectFilled(e.pic_min, e.pic_max, hex(0x0A0A0C, 0.72f), radius::m);
    float bw = e.pic_max.x - e.pic_min.x, bh = e.pic_max.y - e.pic_min.y, k = std::min(bw / t.w, bh / t.h);
    float w = t.w * k, h = t.h * k, x = snap(e.pic_min.x + (bw - w) * 0.5f), y = snap(e.pic_min.y + (bh - h) * 0.5f);
    dl->AddImageRounded(t.tex, {x, y}, {x + w, y + h}, {0, 0}, {1, 1}, IM_COL32_WHITE, w >= bw - 1.f || h >= bh - 1.f ? radius::m : 0.f,
                        w >= bw - 1.f ? ImDrawFlags_RoundCornersAll : ImDrawFlags_RoundCornersNone);
}

static void project_card(AppState& state, const std::string& path, float w) {
    std::error_code ec;
    const bool exists = fs::exists(path, ec);
    std::string name = fs::path(path).stem().string(), sub = exists ? when(path) : "File not found";
    Card c{.w = w, .h = std::floor(w * 0.72f) + 42.f, .title = name, .subtitle = sub};
    ImGui::PushID(path.c_str());
    if (!ImGui::IsRectVisible({c.w, c.h})) { ImGui::Dummy({c.w, c.h}); ImGui::PopID(); return; }
    CardEvent e = card_begin("project", c);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (exists) {
        posters_want(path);
        draw_poster(dl, thumb(project_thumb_path(path), 640), e);
    } else {
        dl->AddRectFilled(e.pic_min, e.pic_max, color::panel, radius::m);
        draw_icon(dl, ico::file_dashed, {(e.pic_min.x + e.pic_max.x) * 0.5f, (e.pic_min.y + e.pic_max.y) * 0.5f}, 28.f, color::text_off);
    }
    card_end(e, c);
    if (e.context || (e.clicked && !exists)) ImGui::OpenPopup("menu");
    bool open = e.clicked && exists;
    if (menu_begin("menu")) {
        if (exists) {
            if (menu_item(ico::folder_open, "Open")) open = true;
            if (menu_item(ico::magnifying_glass, "Show in folder")) reveal_in_files(path);
        } else if (menu_item(ico::magnifying_glass, "Find the file…")) {
            std::string p = filepicker_open("Find project", "PMS Project", "*.pms");
            if (!p.empty()) { recent_projects_remove(path); project_open(state, p); }
        }
        menu_line();
        if (menu_item(ico::x, "Remove from list")) recent_projects_remove(path);
        menu_end();
    }
    ImGui::PopID();
    if (open) project_open(state, path);
}

// Projects open; anything else starts a new project with the files in it.
static void home_drops(AppState& state) {
    if (g_drop_batch.empty()) return;
    std::vector<std::string> files;
    files.swap(g_drop_batch);
    g_dropped_file.clear();
    for (const std::string& f : files)
        if (fs::path(f).extension() == ".pms") { project_open(state, f); return; }
    enter_new_project(state);
    // Handed to the editor's own drop handling, which knows about folders.
    g_drop_batch = files;
    if (files.size() == 1) g_dropped_file = files[0];
}

void ui_home(AppState& state) {
    home_drops(state);
    if (state.in_studio) return;
    ImGuiIO& io = ImGui::GetIO();
    if (!io.WantTextInput && !ImGui::GetTopMostPopupModal()) {
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_N)) project_new(state, OutputFormat::Vertical);
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_O)) project_open(state);
    }
    float W = io.DisplaySize.x, H = io.DisplaySize.y;
    shell_topbar_home(state);
    ImGui::SetCursorPos({0.f, metric::topbar});
    ImGui::BeginChild("##home", {W, H - metric::topbar});
    const float side = std::max(24.f, (W - 1320.f) * 0.5f), cw = std::min(W - side * 2.f, 1320.f);
    ImGui::SetCursorPos({side, H > 900.f ? 40.f : 20.f});
    ImGui::BeginGroup();

    text(Text::Title, "New project", color::text, cw);
    gap(space::m);
    const float bw = 168.f, fw = std::floor((cw - bw - 36.f) / 3.f);
    float y0 = ImGui::GetCursorPosY();
    format_card(state, OutputFormat::Vertical, "Vertical", "9:16  Reels, TikTok", 36.f, 64.f, fw);
    ImGui::SameLine(0.f, 12.f);
    format_card(state, OutputFormat::Horizontal, "Landscape", "16:9  YouTube", 64.f, 36.f, fw);
    ImGui::SameLine(0.f, 12.f);
    format_card(state, OutputFormat::Square, "Square", "1:1  Feed posts", 48.f, 48.f, fw);
    ImGui::SameLine(0.f, 12.f);
    float bx = ImGui::GetCursorPosX();
    if (button("Open project", {.icon = ico::folder_open, .width = bw, .height = 48.f, .shortcut = "Ctrl+O"})) project_open(state);
    ImGui::SetCursorPos({bx, y0 + 56.f});
    if (button("Import media", {.icon = ico::download_simple, .width = bw, .height = 48.f, .tip = "Starts a new project with the file"})) {
        std::string p = filepicker_open("Import media", "Media", "*.mp4 *.mov *.mkv *.webm *.wav *.mp3 *.m4a *.flac *.aac *.jpg *.jpeg *.png *.webp *.heic");
        if (!p.empty()) { enter_new_project(state); library_add_media(state, p); }
    }
    ImGui::SetCursorPos({side, y0 + 104.f + 28.f});

    std::string rname, rwhen;
    if (!state.in_studio && recovery_available(&rname, &rwhen)) {
        ImVec2 p = ImGui::GetCursorScreenPos();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(p, {p.x + cw, p.y + 56.f}, fade(color::warn, 0.10f), radius::l);
        draw_icon(dl, ico::clock_counter_clockwise, {p.x + 26.f, p.y + 28.f}, 20.f, color::warn);
        draw_text(dl, Text::Strong, {p.x + 50.f, p.y + 9.f}, {p.x + cw - 220.f, p.y + 29.f}, color::text, "“" + rname + "” was not saved");
        draw_text(dl, Text::Caption, {p.x + 50.f, p.y + 28.f}, {p.x + cw - 220.f, p.y + 46.f}, color::text_2, "The last session ended early. Recovered from " + rwhen + ".");
        ImGui::SetCursorScreenPos({p.x + cw - 206.f, p.y + 14.f});
        if (button("Discard", {.kind = Kind::Ghost, .width = 88.f})) recovery_clear();
        ImGui::SameLine(0.f, 8.f);
        if (button("Restore", {.width = 96.f})) restore_recovery(state);
        ImGui::SetCursorPos({side, y0 + 104.f + 28.f + 56.f + 28.f});
    }

    std::vector<std::string> all = recent_projects_all();
    static std::string s_query;
    if (all.empty()) {
        ImGui::BeginChild("##none", {cw, std::max(220.f, H - metric::topbar - ImGui::GetCursorPosY() - 40.f)});
        empty_state(ico::film_slate, "Your projects show up here", "Pick a format above, or drop a video, a song or a project file anywhere in this window.");
        ImGui::EndChild();
    } else {
        text(Text::Title, "Recent", color::text, 200.f);
        if (all.size() > 8) {
            ImGui::SameLine(side + cw - 240.f);
            search("find", &s_query, "Find a project", 240.f);
        } else s_query.clear();
        gap(space::m);
        Grid g(196.f, 20.f, cw);
        bool any = false;
        for (const std::string& p : all) {
            if (!lib_search_match(s_query, fs::path(p).stem().string().c_str())) continue;
            any = true;
            g.next();
            project_card(state, p, g.cell_w());
            if (state.in_studio) break;
        }
        if (!any) empty_state(ico::magnifying_glass, "No project with that name", nullptr);
    }
    gap(space::xxl);
    ImGui::EndGroup();
    ImGui::EndChild();
}

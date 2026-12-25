#include "project_actions.h"
#include "kit/kit.h"
#include "screens.h"
#include "studio_shared.h"
#include "../blender_export.h"
#include "../engine_seams.h"
#include "../filepicker.h"
#include "../history.h"
#include "../paths.h"
#include "../project.h"
#include "../render.h"
#include "../video.h"
#include "../audio.h"
#include "stb_image_write.h"
#include <deque>
#include <filesystem>
#include <memory>
#include <unordered_map>

namespace fs = std::filesystem;

static std::string s_draft_name;                        // of a project never saved
static std::function<void(AppState&)> s_after_guard;
static bool s_guard_open = false;

std::string project_name(const AppState& state) {
    if (!state.project_path.empty()) return fs::path(state.project_path).stem().string();
    return s_draft_name.empty() ? "Untitled" : s_draft_name;
}

static std::string clean_name(std::string n) {
    std::erase_if(n, [](char c) { return c == '/' || c == '\0' || (unsigned char)c < 32; });
    while (!n.empty() && (n.back() == ' ' || n.back() == '.')) n.pop_back();
    while (!n.empty() && (n.front() == ' ' || n.front() == '.')) n.erase(n.begin());
    return n;
}

void project_rename(AppState& state, const std::string& raw) {
    std::string name = clean_name(raw);
    if (name.empty() || name == project_name(state)) return;
    if (state.project_path.empty()) { s_draft_name = name; return; }
    fs::path from = state.project_path, to = from.parent_path() / (name + from.extension().string());
    std::error_code ec;
    if (fs::exists(to, ec)) { kit::toast(kit::Note::Error, "A project named “" + name + "” is already there"); return; }
    fs::rename(from, to, ec);
    if (ec) { kit::toast(kit::Note::Error, "Could not rename: " + ec.message()); return; }
    fs::rename(project_thumb_path(from.string()), project_thumb_path(to.string()), ec);
    recent_projects_remove(from.string());
    recent_projects_push(to.string());
    state.project_path = to.string();
}

static void saved(AppState& state) {
    recent_projects_push(state.project_path);
    recovery_clear();
    mark_project_saved(state, state.project_path);
}

bool save_project(AppState& state, bool ask_where) {
    std::string path = state.project_path;
    if (path.empty() || ask_where) {
        std::string start = path.empty() ? projects_dir() + "/" + project_name(state) + ".pms" : path;
        path = filepicker_save("Save project", "PMS Project", "*.pms", start.c_str());
        if (path.empty()) return false;
    }
    if (!project_save(state, path)) {
        kit::toast(kit::Note::Error, "Could not save to " + fs::path(path).parent_path().string());
        return false;
    }
    state.project_path = path;
    saved(state);
    return true;
}

void project_guard(AppState& state, std::function<void(AppState&)> then) {
    if (!state.in_studio || !project_dirty(state)) { then(state); return; }
    s_after_guard = std::move(then);
    s_guard_open = true;
}

void project_guard_draw(AppState& state) {
    if (state.quit_prompt && !s_guard_open) {
        s_after_guard = [](AppState& s) { s.quit_confirmed = true; };
        s_guard_open = true;
    }
    state.quit_prompt = false;
    std::string title = "Save “" + project_name(state) + "”?";
    if (!kit::sheet_begin("##guard", title.c_str(), &s_guard_open,
                          {.width = 420.f, .subtitle = "Changes since the last save are lost otherwise."})) {
        if (!s_guard_open && s_after_guard) s_after_guard = {};
        return;
    }
    kit::sheet_footer(96.f + 8.f + 108.f + 8.f + 96.f);
    if (kit::button("Cancel", {.kind = kit::Kind::Ghost, .width = 96.f})) s_guard_open = false;
    ImGui::SameLine();
    bool go = kit::button("Don't save", {.width = 108.f});
    ImGui::SameLine();
    if (kit::button("Save", {.kind = kit::Kind::Primary, .width = 96.f}) || ImGui::IsKeyPressed(ImGuiKey_Enter, false))
        go = save_project(state, false);
    if (go) {
        s_guard_open = false;
        ImGui::CloseCurrentPopup();
    }
    kit::sheet_end();
    if (go) {
        auto then = std::move(s_after_guard);
        s_after_guard = {};
        then(state);
    }
}

void project_new(AppState& state, OutputFormat format) {
    project_guard(state, [format](AppState& s) {
        s_draft_name.clear();
        enter_new_project(s);
        s.format = format;
    });
}

void project_open(AppState& state, const std::string& path) {
    project_guard(state, [path](AppState& s) {
        if (!open_project_path(s, path))
            kit::toast(kit::Note::Error, "Could not open " + fs::path(path).filename().string());
    });
}
void project_open(AppState& state) {
    std::string path = filepicker_open("Open project", "PMS Project", "*.pms");
    if (!path.empty()) project_open(state, path);
}

void project_go_home(AppState& state) {
    project_guard(state, [](AppState& s) {
        s.playing = false;
        audio_pause();
        s.in_studio = false;
        recovery_clear();   // saved or let go on purpose
    });
}

void open_file(const std::string& path) {
    std::string quoted = "'";
    for (char c : path) quoted += c == '\'' ? std::string("'\\''") : std::string(1, c);
    std::string cmd = "xdg-open " + quoted + "' >/dev/null 2>&1 &";
    if (std::system(cmd.c_str()) != 0) kit::toast(kit::Note::Error, "Could not open " + fs::path(path).filename().string());
}

void reveal_in_files(const std::string& path) {
    std::error_code ec;
    open_file(fs::is_directory(path, ec) ? path : fs::path(path).parent_path().string());
}

void project_collect(AppState& state) {
    std::string nm = project_name(state);
    std::string to = filepicker_save("Collect project into folder", "PMS Project", "*.pms",
                                     (projects_dir() + "/" + nm + "/" + nm + ".pms").c_str());
    if (to.empty()) return;
    std::string err;
    int copied = 0;
    if (!collect_project(state, to, err, &copied)) { kit::toast(kit::Note::Error, "Could not collect: " + err); return; }
    recent_projects_push(to);
    recovery_clear();
    kit::toast(kit::Note::Ok, "Project and " + std::to_string(copied) + " files collected", "Show",
               [to] { reveal_in_files(to); });
}

void project_import_media(AppState& state) {
    std::string p = filepicker_open("Import audio or video", "Audio & Video",
                                    "*.wav *.mp3 *.m4a *.flac *.aac *.mp4 *.mov *.mkv *.webm");
    if (!p.empty()) import_file(state, p);
}

void project_export_subtitles(AppState& state) {
    fs::path base = state.audio_path;
    std::string out = base.empty() ? projects_dir() + "/" + project_name(state) + ".srt"
                                   : (base.parent_path() / (base.stem().string() + ".srt")).string();
    if (render_export_srt(state, out))
        kit::toast(kit::Note::Ok, "Subtitles saved as " + fs::path(out).filename().string(), "Show", [out] { reveal_in_files(out); });
    else
        kit::toast(kit::Note::Error, "Could not write the subtitles");
}

void project_export_blender(AppState& state) {
    fs::path base = state.audio_path;
    std::string out = base.empty() ? projects_dir() + "/" + project_name(state) + "_blender.py"
                                   : (base.parent_path() / (base.stem().string() + "_blender.py")).string();
    blender_export_script(state, out);
    kit::toast(kit::Note::Ok, "Blender script saved as " + fs::path(out).filename().string(), "Show", [out] { reveal_in_files(out); });
}

// ── Posters ──────────────────────────────────────────────────────────────────

// The playhead when something is visible there, else the middle of the first
// visual clip. Negative when the project has no picture.
static float poster_time(const AppState& state) {
    const Clip* first = nullptr;
    for (auto& tr : state.tracks) {
        if (!tr.visible) continue;
        for (auto& c : tr.clips) {
            if (!clip_is_videolike_type(c.clip_type) && c.clip_type != ClipType::Background && c.clip_type != ClipType::Shape &&
                c.clip_type != ClipType::Script) continue;
            if (state.playhead >= c.start && state.playhead < c.end) return state.playhead;
            if (!first || c.start < first->start) first = &c;
        }
    }
    return first ? (first->start + first->end) * 0.5f : -1.f;
}

static void write_poster(AppState& state, const std::string& out) {
    float t = poster_time(state);
    if (t < 0.f) return;
    int w = 1080, h = 1920;
    output_format_px(state.format, w, h);
    float k = 640.f / (float)std::max(w, h);
    w = (int)(w * k); h = (int)(h * k);
    std::vector<unsigned char> rgba;
    if (!render_still_rgba(state, t, w, h, rgba)) return;
    bool blank = true;
    for (size_t i = 0; i < rgba.size(); i += 4) {
        if (rgba[i + 3]) blank = false;
        rgba[i + 3] = 255;
    }
    if (blank) return;
    std::string tmp = out + ".tmp";
    std::error_code ec;
    if (stbi_write_png(tmp.c_str(), w, h, 4, rgba.data(), w * 4)) fs::rename(tmp, out, ec);
}

static std::deque<std::string> s_poster_queue;
static std::unordered_map<std::string, fs::file_time_type> s_poster_tried;

void posters_want(const std::string& pms) {
    std::error_code ec;
    fs::file_time_type src = fs::last_write_time(pms, ec);
    if (ec) return;
    auto [it, fresh] = s_poster_tried.try_emplace(pms, src);
    if (!fresh && it->second == src) return;
    it->second = src;
    fs::file_time_type have = fs::last_write_time(project_thumb_path(pms), ec);
    if (ec || have < src) s_poster_queue.push_back(pms);
}

bool posters_busy() { return !s_poster_queue.empty(); }

void posters_tick(AppState& state) {
    if (state.render.running) return;   // an export owns the decoders
    if (!state.thumb_request.empty()) {
        std::string out = std::move(state.thumb_request);
        state.thumb_request.clear();
        write_poster(state, out);
    }
    if (state.in_studio || s_poster_queue.empty()) return;
    std::string pms = std::move(s_poster_queue.front());
    s_poster_queue.pop_front();
    auto other = std::make_unique<AppState>();
    if (project_load(*other, pms)) write_poster(*other, project_thumb_path(pms));
}

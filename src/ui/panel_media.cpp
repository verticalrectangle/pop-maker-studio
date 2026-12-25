#include "studio_types.h"
#include "studio_shared.h"
#include "panel_media.h"
#include "timeline.h"
#include "app.h"
#include "audio.h"
#include "video.h"
#include "proxy.h"
#include "history.h"
#include "filepicker.h"
#include "kit/kit.h"
#include "render.h"
#include "transcribe.h"
#include "noise_reduce.h"
#include "bg_remove.h"
#include "pexels_api.h"
#include <imgui.h>
#include <imgui_internal.h>
#include "json.hpp"
#include <filesystem>
#include <algorithm>
#include <unordered_set>
#include <fstream>
#include <map>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace fs = std::filesystem;

// ── Right panel: History tab ──────────────────────────────────────────────────

void panel_history(AppState& state, float /*w*/) {
    kit::gap(8.f);

    const auto& entries = history_entries();
    int cur = history_pos();

    if (entries.empty()) {
        kit::text(kit::Text::Caption, "No history yet.", kit::color::text_2);
        return;
    }

    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {0.f, 0.f});
    ImGui::BeginChild("##hist_list", {0.f, 0.f}, false);
    static int s_last_hist_pos = -1;
    for (int i = 0; i < (int)entries.size(); ++i) {
        bool is_cur  = (i == cur);
        bool is_redo = (i > cur);
        const float w = ImGui::GetContentRegionAvail().x, h = 28.f;
        ImGui::PushID(i);
        if (ImGui::InvisibleButton("##step", {w, h})) history_jump(state, i);
        ImGui::PopID();
        if (!ImGui::IsItemVisible()) continue;
        ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        if (is_cur || ImGui::IsItemHovered())
            dl->AddRectFilled(a, b, is_cur ? kit::color::accent_soft : kit::color::hover, kit::radius::s);
        dl->AddCircleFilled({a.x + 12.f, (a.y + b.y) * 0.5f}, 2.5f, is_cur ? kit::color::accent : is_redo ? kit::color::text_off : kit::color::text_3);
        kit::draw_text(dl, kit::Text::Label, {a.x + 24.f, a.y}, {b.x - 8.f, b.y},
                       is_redo ? kit::color::text_3 : is_cur ? kit::color::text : kit::color::text_2, entries[i].action);
    }
    if (cur != s_last_hist_pos) {
        float frac = ((int)entries.size() > 1)
            ? (float)cur / (float)((int)entries.size() - 1) : 1.f;
        ImGui::SetScrollY(frac * ImGui::GetScrollMaxY());
        s_last_hist_pos = cur;
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
}

// ── Right panel: Project tab ──────────────────────────────────────────────────

void panel_project(AppState& state, float /*w*/) {
    kit::gap(kit::space::xs);
    static constexpr OutputFormat kFormats[] = {OutputFormat::Vertical, OutputFormat::Horizontal, OutputFormat::Square};
    static constexpr const char* kNames[] = {"Vertical", "Landscape", "Square"};
    int f = 0;
    for (int i = 0; i < 3; ++i) if (state.format == kFormats[i]) f = i;
    kit::group_label("Canvas");
    if (kit::segmented("##format", &f, {{"9:16", ico::device_mobile, "Vertical: Reels, TikTok, Shorts"},
                                        {"16:9", ico::monitor, "Landscape: YouTube"}, {"1:1", ico::square, "Square: feed posts"}})) {
        state.format = kFormats[f];
        history_push(state, std::string("Format: ") + kNames[f]);
    }
    static constexpr int kFps[] = {24, 30, 60};
    int r = -1;
    for (int i = 0; i < 3; ++i) if (state.fps == kFps[i]) r = i;
    kit::group_label("Frames per second");
    if (kit::segmented("##fps", &r, {{"24"}, {"30"}, {"60"}})) state.fps = kFps[r];
}

const char* media_kind_label(MediaKind k) {
    switch (k) {
        case MediaKind::Video: return "video";
        case MediaKind::Image: return "image";
        case MediaKind::Audio: return "audio";
    }
    return "media";
}

// Explicit media-extension test. Unlike kind_for_path (which buckets anything
// non-image/non-video as Audio), this returns false for non-media files so a
// dropped folder doesn't dump .cue/.log/.json/.txt sidecars into the bin.
bool is_media_path(const std::string& p) {
    if (is_image_path(p)) return true;
    std::string ext = fs::path(p).extension().string();
    for (auto& c : ext) c = (char)tolower((unsigned char)c);
    if (!ext.empty() && ext[0] == '.') ext.erase(0, 1);
    static const std::unordered_set<std::string> media = {
        "mp4","mov","mkv","webm","avi","m4v","mpg","mpeg","wmv","flv","ts","m2ts",
        "flac","wav","mp3","m4a","aac","ogg","opus","aiff","aif","wma","alac",
    };
    return media.count(ext) > 0;
}

bool path_is_dir(const std::string& p) {
    std::error_code ec;
    return fs::is_directory(p, ec);
}

// Shallow-list the media files directly inside `dir` (not recursive), sorted by
// name, capped. Used to expand a dropped folder into the bin so its b-roll is
// immediately usable without the agent enumerating it first.
std::vector<std::string> dir_media_files(const std::string& dir, int cap) {
    std::vector<std::string> out;
    std::error_code ec;
    for (fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec)) {
        std::error_code e2;
        if (it->is_directory(e2)) continue;
        std::string p = it->path().string();
        if (is_media_path(p)) out.push_back(p);
        if ((int)out.size() >= cap) break;
    }
    std::sort(out.begin(), out.end());
    return out;
}

int bin_used_count(const AppState& state, const std::string& path) {
    int n = 0;
    for (auto& tr : state.tracks)
        for (auto& cl : tr.clips)
            if ((cl.clip_type == ClipType::Video || cl.clip_type == ClipType::Audio)
                && cl.text == path)
                ++n;
    return n;
}

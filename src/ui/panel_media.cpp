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

    ImGui::BeginDisabled(!history_can_undo());
    if (kit::button("Undo")) history_undo(state);
    ImGui::EndDisabled();
    ImGui::SameLine(0.f, 4.f);
    ImGui::BeginDisabled(!history_can_redo());
    if (kit::button("Redo")) history_redo(state);
    ImGui::EndDisabled();

    kit::gap(4.f); kit::divider(0.f, 0.f); kit::gap(4.f);

    const auto& entries = history_entries();
    int cur = history_pos();

    if (entries.empty()) {
        kit::text(kit::Text::Caption, "No history yet.", kit::color::text_2);
        return;
    }

    ImGui::BeginChild("##hist_list", {0.f, 0.f}, false);
    static int s_last_hist_pos = -1;
    for (int i = 0; i < (int)entries.size(); ++i) {
        bool is_cur  = (i == cur);
        bool is_redo = (i > cur);
        ImU32 col = is_redo ? kit::color::text_3  :
                    is_cur  ? kit::color::text    : kit::color::text_2;
        ImGui::PushStyleColor(ImGuiCol_Text, col);
        char lbl[128];
        snprintf(lbl, sizeof(lbl), "%s %s##hst%d",
            is_cur ? "\xe2\x96\xb6" : " ", entries[i].action.c_str(), i);
        if (ImGui::Selectable(lbl, is_cur)) history_jump(state, i);
        ImGui::PopStyleColor();
    }
    if (cur != s_last_hist_pos) {
        float frac = ((int)entries.size() > 1)
            ? (float)cur / (float)((int)entries.size() - 1) : 1.f;
        ImGui::SetScrollY(frac * ImGui::GetScrollMaxY());
        s_last_hist_pos = cur;
    }
    ImGui::EndChild();
}
// ── Right panel: Project tab ──────────────────────────────────────────────────

void panel_project(AppState& state, float w) {
    kit::gap(8.f);
    kit::group_label("Frame rate"); kit::gap(6.f);
    for (int f : {24, 30, 60}) {
        char lbl[8]; snprintf(lbl, sizeof(lbl), "%d fps", f);
        if (kit::chip(lbl, state.fps == f)) state.fps = f;
        ImGui::SameLine(0.f, 4.f);
    }
    ImGui::NewLine();
    kit::gap(12.f); kit::divider(0.f, 0.f); kit::gap(8.f);

    kit::group_label("Output format"); kit::gap(8.f);
    struct Fmt { OutputFormat fmt; const char* name; const char* ratio; float sw, sh; };
    Fmt fmts[] = {
        {OutputFormat::Vertical,   "TikTok / Reels", "9:16", 24.f, 42.f},
        {OutputFormat::Horizontal, "YouTube",        "16:9", 54.f, 30.f},
        {OutputFormat::Square,     "Instagram",      "1:1",  36.f, 36.f},
    };
    float fw = (w) / 3.f;
    for (int i = 0; i < 3; ++i) {
        if (i > 0) ImGui::SameLine(0.f, 4.f);
        bool sel = state.format == fmts[i].fmt;
        ImGui::PushStyleColor(ImGuiCol_ChildBg, sel ? kit::color::hover : kit::color::raised);
        char fid[8]; snprintf(fid, sizeof(fid), "##pf%d", i);
        if (ImGui::BeginChild(fid, {fw, 80.f}, ImGuiChildFlags_Borders)) {
            ImVec2 sp = ImGui::GetCursorScreenPos();
            float cx = (fw - fmts[i].sw) * 0.5f;
            ImGui::GetWindowDrawList()->AddRect(
                {sp.x+cx, sp.y+4.f}, {sp.x+cx+fmts[i].sw, sp.y+4.f+fmts[i].sh},
                (sel ? kit::color::text : kit::color::line), 2.f);
            ImVec2 rsz = ImGui::CalcTextSize(fmts[i].ratio);
            ImGui::GetWindowDrawList()->AddText(
                {sp.x+cx+(fmts[i].sw-rsz.x)*0.5f, sp.y+4.f+(fmts[i].sh-rsz.y)*0.5f},
                (sel ? kit::color::text : kit::color::text_2), fmts[i].ratio);
            kit::gap(fmts[i].sh+8.f);
            ImGui::SetCursorPosX(4.f);
            kit::text(kit::Text::Caption, fmts[i].name, sel ? kit::color::text : kit::color::text_2);
        }
        ImGui::EndChild();
        if (ImGui::IsItemClicked()) {
            state.format = fmts[i].fmt;
            history_push(state, std::string("Format — ") + fmts[i].name);
        }
        ImGui::PopStyleColor();
    }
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

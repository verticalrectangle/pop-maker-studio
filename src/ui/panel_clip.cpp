#include "studio_types.h"
#include "studio_shared.h"
#include "panel_clip.h"
#include "panel_fx.h"
#include "pipeline.h"
#include "app.h"
#include "audio.h"
#include "audio_fx.h"
#include "video.h"
#include "proxy.h"
#include "history.h"
#include "filepicker.h"
#include "transcribe.h"
#include "beat_detect.h"
#include "waveform.h"
#include "commands.h"
#include "kit/kit.h"
#include "render.h"
#include "palette_presets.h"
#include "bg_remove.h"
#include "body_fx.h"
#include "noise_reduce.h"
#include "generated/fx_clip_set_dispatch.h"  // fx_clip_set_param for beauty preset chips
#include "face_track.h"
#include "face_filters.h"
#include "face_cache.h"
#include "../recorder.h"
#include "../video_recorder.h"
#include "../av_measure.h"
#include "../video.h"
#include "canvas.h"   // canvas_request_shape_pen / canvas_shape_pen_active (Shape inspector)
#include "script_clip.h"
#include "script_runtime.h"  // ScriptError
#include <imgui.h>
#include <imgui_internal.h>
#include <filesystem>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace fs = std::filesystem;

static std::vector<std::string> split_words_panel(const std::string& s) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && (unsigned char)s[i] <= ' ') ++i;
        if (i >= s.size()) break;
        size_t j = i;
        while (j < s.size() && (unsigned char)s[j] > ' ') ++j;
        out.push_back(s.substr(i, j - i));
        i = j;
    }
    return out;
}

// Text edit state — declared extern in panel_clip.h
char s_edit_buf[512] = {};
bool s_edit_focus_next = false;

static void draw_clip_header(AppState& state, Clip& clip, Track& track) {
    using namespace kit;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos();
    const float w = ImGui::GetContentRegionAvail().x;
    const bool many = state.clip_selection.size() > 1, crop = clip.clip_type == ClipType::Video;

    const bool file = clip.clip_type == ClipType::Video || clip.clip_type == ClipType::Audio;
    dl->AddRectFilled({p.x, p.y + 4.f}, {p.x + 3.f, p.y + 36.f}, clip_type_color(clip.clip_type), 1.5f);
    std::string name = many ? std::to_string(state.clip_selection.size()) + " clips selected" : clip_display_name(clip);
    if (!many && file && !clip.text.empty())
        name = std::filesystem::path(clip.text).filename().string();
    char info[96];
    snprintf(info, sizeof info, "%.2f s from %s on %s", clip.end - clip.start, fmt_time_short(clip.start).c_str(), track.name.c_str());
    const float bw = (3.f + crop + file) * 28.f, tx = p.x + 12.f, tr = p.x + w - bw - 6.f;
    ImGui::Dummy({w - bw - 6.f, 40.f});
    bool cut = draw_text(dl, Text::Strong, {tx, p.y}, {tr, p.y + 21.f}, color::text, name);
    cut |= draw_text(dl, Text::Caption, {tx, p.y + 20.f}, {tr, p.y + 38.f}, color::text_3, info);
    if (cut) tip((name + "\n" + info).c_str());

    ImGui::BeginDisabled(track.locked);
    ImGui::SetCursorScreenPos({p.x + w - bw, p.y + 6.f});
    if (crop) {
        const bool on = state.crop_edit_track == state.selected_track && state.crop_edit_clip == state.selected_clip;
        if (icon_button("crop", ico::crop, on ? "Finish cropping" : "Crop", {.icon_size = 16.f, .selected = on, .fill = clip.has_crop()})) {
            state.crop_edit_track = on ? -1 : state.selected_track;
            state.crop_edit_clip  = on ? -1 : state.selected_clip;
        }
        ImGui::SameLine(0.f, 0.f);
    }
    if (file) {
        const bool video = clip.clip_type == ClipType::Video;
        if (icon_button("swap", ico::swap, "Replace file, keep every edit", {.icon_size = 16.f})) {
            std::string np = filepicker_open(video ? "Replace video" : "Replace audio", video ? "Video, image or audio" : "Audio",
                                             video ? "*.mp4 *.mov *.mkv *.webm *.avi *.png *.jpg *.jpeg *.webp *.mp3 *.wav *.flac *.aac"
                                                   : "*.mp3 *.wav *.flac *.aac *.ogg *.m4a");
            if (!np.empty()) { clip.text = np; history_push(state, "Replace source"); }
        }
        ImGui::SameLine(0.f, 0.f);
    }
    if (icon_button("split", ico::scissors, "Split at playhead", {.shortcut = "S", .icon_size = 16.f})) command_run(state, "clip.split");
    ImGui::SameLine(0.f, 0.f);
    if (icon_button("dup", ico::copy, "Duplicate", {.shortcut = "Ctrl+D", .icon_size = 16.f})) command_run(state, "clip.duplicate");
    ImGui::SameLine(0.f, 0.f);
    const bool del = icon_button("del", ico::trash, "Delete", {.shortcut = "Del", .icon_size = 16.f});
    ImGui::EndDisabled();
    ImGui::SetCursorScreenPos({p.x, p.y + 48.f});
    if (del) command_run(state, "clip.delete");   // last: `clip` is gone after this
}

// ── Word strip (deep lyrics word editor) ─────────────────────────────────────

// ── Subtitle / lyric line-list editor ──────────────────────────────────────────
// A whole-track text editor: every line of one source, click to select + seek, edit
// its text, find/replace. `show_timing` adds the timing/structural controls (used by
// Subtitle clips); Lyrics pass false — their timing lives on the timeline and their
// split/merge/add/delete live on the clip context menu.
static void draw_line_list_editor(AppState& state, Clip& clip, float w,
                                  ClipType wanted, bool show_timing) {
    int sel_ti = state.selected_track, sel_ci = state.selected_clip;

    // Re-seed the edit buffer whenever the selected clip changes (selecting via the
    // timeline or via this list both pass through here).
    static int s_ll_last_ti = -1, s_ll_last_ci = -1;
    if (s_ll_last_ti != sel_ti || s_ll_last_ci != sel_ci) {
        strncpy(s_edit_buf, clip.text.c_str(), sizeof(s_edit_buf)-1);
        s_edit_buf[sizeof(s_edit_buf)-1] = '\0';
        s_ll_last_ti = sel_ti; s_ll_last_ci = sel_ci;
    }

    // Cross-track list of this type's clips for the same source, sorted by start.
    struct LineEntry { int ti, ci; };
    std::vector<LineEntry> entries;
    for (int ti2 = 0; ti2 < (int)state.tracks.size(); ++ti2)
        for (int ci2 = 0; ci2 < (int)state.tracks[ti2].clips.size(); ++ci2) {
            const Clip& c2 = state.tracks[ti2].clips[ci2];
            if (c2.clip_type == wanted &&
                // Lyrics: show the whole track regardless of provenance (generated bricks
                // carry the audio source_id, manual/dragged ones are freestanding).
                // Subtitles: scope to the selected source so multiple sources stay apart.
                (wanted == ClipType::Lyrics || clip.source_id.empty() ||
                 c2.source_id == clip.source_id))
                entries.push_back({ti2, ci2});
        }
    std::sort(entries.begin(), entries.end(), [&](const LineEntry& a, const LineEntry& b){
        return state.tracks[a.ti].clips[a.ci].start < state.tracks[b.ti].clips[b.ci].start;
    });
    int n_total = (int)entries.size();

    // Find / Replace (text only — always available)
    static char s_find[128] = {}, s_replace[128] = {};
    if (kit::section("Find and replace", false)) {
        kit::gap(4.f);
        ImGui::SetNextItemWidth(w);
        kit::input_text("Find##fr_find", s_find, sizeof(s_find));
        ImGui::SetNextItemWidth(w);
        kit::input_text("Replace##fr_rep", s_replace, sizeof(s_replace));
        kit::gap(4.f);
        if (kit::button("Replace all##frbtn") && s_find[0]) {
            std::string from(s_find), to(s_replace);
            int count = 0;
            for (auto& e : entries) {
                Clip& sc2 = state.tracks[e.ti].clips[e.ci];
                std::string& txt = sc2.text;
                std::string out; size_t pos = 0, found;
                while ((found = txt.find(from, pos)) != std::string::npos) {
                    out += txt.substr(pos, found - pos); out += to;
                    pos = found + from.size(); ++count;
                }
                out += txt.substr(pos);
                if (count) txt = out;
            }
            if (count) history_push(state, "Find & Replace");
        }
        kit::gap(4.f);
    }

    // Bulk timing shift — timing, so subtitles only
    if (show_timing && kit::section("Shift all lines", false)) {
        kit::gap(4.f);
        static float s_shift_amt = 0.f;
        kit::prop("Seconds##shift", &s_shift_amt, {.min = -30.f, .max = 30.f, .fmt = "%.2f s"});
        if (kit::button("Shift all##shiftbtn", {.width = -1.f})) {
            for (auto& e : entries) {
                state.tracks[e.ti].clips[e.ci].start += s_shift_amt;
                state.tracks[e.ti].clips[e.ci].end   += s_shift_amt;
                if (state.tracks[e.ti].clips[e.ci].start < 0.f) {
                    state.tracks[e.ti].clips[e.ci].end -= state.tracks[e.ti].clips[e.ci].start;
                    state.tracks[e.ti].clips[e.ci].start = 0.f;
                }
            }
            history_push(state, "Bulk shift");
        }
        kit::gap(4.f);
    }

    const char* list_hdr = (wanted == ClipType::Lyrics) ? "Lyrics" : "Subtitles";
    if (kit::section(list_hdr, true)) {
        kit::gap(4.f);
        char info[64];
        if (!clip.source_id.empty()) {
            std::string fn = fs::path(clip.source_id).filename().string();
            snprintf(info, sizeof(info), "%d lines, %s", n_total, fn.c_str());
        } else {
            snprintf(info, sizeof(info), "%d lines", n_total);
        }
        kit::text(kit::Text::Caption, info, kit::color::text_2);
        kit::gap(4.f);

        int sel_row = -1;
        for (int i = 0; i < n_total; ++i)
            if (entries[i].ti == sel_ti && entries[i].ci == sel_ci) { sel_row = i; break; }

        static int s_ll_last_row = -1;
        const float row_h = 26.f;
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {0.f, 0.f});
        ImGui::BeginChild("##line_list", {0.f, fminf(row_h * 9.f, n_total * row_h)}, false);
        ImDrawList* ldl = ImGui::GetWindowDrawList();
        for (int i = 0; i < n_total; ++i) {
            const LineEntry& e = entries[i];
            Clip& sc2          = state.tracks[e.ti].clips[e.ci];
            bool  is_sel       = (i == sel_row);
            if (is_sel && s_ll_last_row != i) ImGui::SetScrollHereY(0.5f);
            ImGui::PushID(i);
            if (ImGui::InvisibleButton("##line", {ImGui::GetContentRegionAvail().x, row_h})) {
                state.selected_track = e.ti; state.selected_clip = e.ci;
                strncpy(s_edit_buf, sc2.text.c_str(), sizeof(s_edit_buf)-1);
                s_edit_buf[sizeof(s_edit_buf)-1] = '\0';
                seek_to(state, sc2.start);
            }
            ImGui::PopID();
            if (!ImGui::IsItemVisible()) continue;
            ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
            if (is_sel || ImGui::IsItemHovered())
                ldl->AddRectFilled(a, b, is_sel ? kit::color::accent_soft : kit::color::hover, kit::radius::s);
            kit::draw_text(ldl, kit::Text::NumSmall, {a.x + 8.f, a.y}, {a.x + 56.f, b.y}, kit::color::text_3, fmt_time(sc2.start));
            if (kit::draw_text(ldl, kit::Text::Label, {a.x + 60.f, a.y}, {b.x - 8.f, b.y},
                               is_sel ? kit::color::text : kit::color::text_2, sc2.text) && ImGui::IsItemHovered())
                kit::tip(sc2.text.c_str());
        }
        s_ll_last_row = sel_row;
        ImGui::EndChild();
        ImGui::PopStyleVar();
        kit::gap(4.f);

        // Edit selected line
        if (sel_row >= 0 && sel_row < n_total) {
            Clip& sc2 = state.tracks[entries[sel_row].ti].clips[entries[sel_row].ci];
            ImGui::SetNextItemWidth(w);
            if (s_edit_focus_next) { ImGui::SetKeyboardFocusHere(); s_edit_focus_next = false; }
            if (kit::input_text("##line_text", s_edit_buf, sizeof(s_edit_buf), ImGuiInputTextFlags_EnterReturnsTrue))
                sc2.text = s_edit_buf;
            if (ImGui::IsItemDeactivated()) {
                std::string new_text = s_edit_buf;
                if (new_text != sc2.text) {
                    // Lyrics: record per-word text edits so they replay across a regen
                    // (only when the token count still matches the word list).
                    if (wanted == ClipType::Lyrics && !sc2.words.empty()) {
                        auto tokens = split_words_panel(new_text);
                        if (tokens.size() == sc2.words.size()) {
                            for (int wi = 0; wi < (int)sc2.words.size(); ++wi)
                                if (tokens[wi] != sc2.words[wi].text) {
                                    int frame = (int)(sc2.words[wi].start * (float)state.fps);
                                    state.lyrics_edits[frame] = tokens[wi];
                                    sc2.words[wi].text = tokens[wi];
                                }
                        }
                    }
                    history_push(state, wanted == ClipType::Lyrics ? "Edit lyrics text" : "Edit subtitle text");
                }
                sc2.text = new_text;
            }

            if (show_timing) {
                float ss = sc2.start, se = sc2.end;
                kit::PropEvent ev = kit::prop("Start##line_s", &ss, {.min = 0.f, .max = sc2.end - 0.01f, .def = ss, .fmt = "%.3f s"});
                if (ev.changed)   sc2.start = ss;
                kit::PropEvent ee = kit::prop("End##line_e", &se, {.min = sc2.start + 0.01f, .max = sc2.end + 60.f, .def = se, .fmt = "%.3f s"});
                if (ee.changed)   sc2.end = se;
                if (ev.committed || ee.committed) history_push(state, "Line timing");
                bool nudged = false;
                if (kit::chip("-100 ms", false)) { sc2.start-=0.1f; sc2.end-=0.1f; if(sc2.start<0.f){sc2.end-=sc2.start;sc2.start=0.f;} nudged=true; }
                ImGui::SameLine(0.f, 4.f);
                if (kit::chip("-10 ms", false)) { sc2.start-=0.01f; sc2.end-=0.01f; nudged=true; }
                ImGui::SameLine(0.f, 4.f);
                if (kit::chip("+10 ms", false)) { sc2.start+=0.01f; sc2.end+=0.01f; nudged=true; }
                ImGui::SameLine(0.f, 4.f);
                if (kit::chip("+100 ms", false)) { sc2.start+=0.1f;  sc2.end+=0.1f;  nudged=true; }
                if (nudged) history_push(state, "Nudge line");

                kit::gap(6.f);
                if (kit::button("Add line", {.icon = ico::plus})) {
                    Clip nc; nc.clip_type = wanted; nc.source_id = sc2.source_id;
                    nc.start = sc2.end; nc.end = sc2.end + 2.f;
                    Track& tgt_track = state.tracks[entries[sel_row].ti];
                    int ins = entries[sel_row].ci + 1;
                    tgt_track.clips.insert(tgt_track.clips.begin() + ins, nc);
                    state.selected_clip = ins;
                    strncpy(s_edit_buf, "", 1); s_edit_focus_next = true;
                    history_push(state, "Add line");
                }
                ImGui::SameLine(0.f, 4.f);
                if (kit::button("Delete##linedel", {.kind = kit::Kind::Ghost, .icon = ico::trash})) {
                    Track& del_track = state.tracks[entries[sel_row].ti];
                    del_track.clips.erase(del_track.clips.begin() + entries[sel_row].ci);
                    int new_row = std::min(sel_row, n_total - 2);
                    if (new_row >= 0 && new_row < n_total - 1) {
                        state.selected_track = entries[new_row].ti;
                        state.selected_clip  = entries[new_row].ci;
                        if (entries[sel_row].ti == entries[new_row].ti &&
                            entries[sel_row].ci  < entries[new_row].ci)
                            state.selected_clip--;
                        if (state.selected_clip >= 0 &&
                            state.selected_clip < (int)state.tracks[state.selected_track].clips.size()) {
                            strncpy(s_edit_buf,
                                state.tracks[state.selected_track].clips[state.selected_clip].text.c_str(),
                                sizeof(s_edit_buf)-1);
                            s_edit_buf[sizeof(s_edit_buf)-1] = '\0';
                        }
                    } else { state.selected_clip = -1; }
                    history_push(state, "Delete line");
                }
            }
        }
        kit::gap(4.f);
    }

    // Style is owned track-wide by the Typography tab so the whole track stays uniform.
    kit::gap(4.f);
    kit::text_wrapped(kit::Text::Caption, wanted == ClipType::Lyrics
        ? "Lyrics render through the typography layer (Typography tab) — it reads these same words."
        : "Font, color, position & alignment for the whole subtitle track are set in the Typography tab.", kit::color::text_2);
    kit::gap(4.f);
}

// ── Shared section helpers ────────────────────────────────────────────────────

static void section_position(AppState& state, Clip& clip) {

    // Vertical preset buttons + custom Y slider. Clicking a preset also syncs
    // the Y slider to the slot it represents, so the control always reflects the
    // text's position (Center maps exactly to 0.5; Bottom/Top use the slot's
    // nominal centre within the SAFE_TOP/SAFE_BOT margins). A preset is a static
    // choice, so any sub_pos_y keyframes are cleared.
    static constexpr float slot_y[] = {0.85f, 0.5f, 0.12f};   // bottom, center, top
    int slot = clip.sub_pos;                                   // 3 = placed by hand, nothing lit
    if (kit::segmented("##subpos", &slot, {{"Bottom"}, {"Center"}, {"Top"}})) {
        clip.sub_pos   = slot;
        clip.sub_pos_y = slot_y[slot];
        clip.ktracks.erase("sub_pos_y");
        history_push(state, "Position");
    }
    // Subtitle transform is keyframable — diamond control on each (the props are
    // in kClipKfFields and the preview + export text renderers read them via
    // eval_prop). Editing Y also flips to custom-position mode.
    int sti = state.selected_track, sci = state.selected_clip;
    if (kf_slider(state, clip, sti, sci, "sub_pos_y", "Y", &clip.sub_pos_y, 0.f, 1.f, "%.2f"))
        clip.sub_pos = 3;

    kit::gap(4.f);
    kf_slider(state, clip, sti, sci, "sub_pos_x", "X", &clip.sub_pos_x, 0.f, 1.f, "%.2f");

    kit::gap(4.f);
    kf_slider(state, clip, sti, sci, "sub_wrap_w", "Wrap width", &clip.sub_wrap_w, 0.1f, 1.f, "%.2f");

    kit::gap(4.f);
    // Font size is stored as a fraction of canvas height; expose it in output
    // PIXELS (disp = canvas height, exactly what the renderer multiplies by —
    // render.cpp: font px = font_size * out_h). The old percent display made
    // 0.2 read as "20" with no visible unit anchor. The Reset button clears
    // back to auto (0).
    float out_h = output_px_height(state);
    kf_slider(state, clip, sti, sci, "font_size", "Font size", &clip.font_size, 0.01f * out_h, 0.5f * out_h, "%.0f px", out_h);
    if (kit::chip("Automatic size##fs", clip.font_size == 0.f)) {
        clip.font_size = 0.f;
        clip.ktracks.erase("font_size");
        history_push(state, "Font size");
    }

}

// ── Palette widget ────────────────────────────────────────────────────────────
// 423 named palettes + search + category filter.
// slots[0..n_slots-1] are float[3] or float[4]; only RGB is written.
// has_alpha=true means each slot is float[4] and alpha is preserved.

#include "palette_presets.h"

void palette_widget(const char* id, float** slots, int n_slots, bool has_alpha,
                    int* ext_focus) {
    struct WidgetState {
        char search[48] = {};
        int  tag        = 0;   // index into g_palette_tags; 0 = All
        int  focus      = 0;   // which slot a single-swatch click targets
    };
    static std::unordered_map<std::string, WidgetState> s_ws;
    WidgetState& ws = s_ws[id];
    // The caller can own the focus (and show its own slot chooser); otherwise
    // we keep it internally and draw the "Apply to" chips below.
    int* focusp = ext_focus ? ext_focus : &ws.focus;
    if (*focusp >= n_slots || *focusp < 0) *focusp = 0;

    ImGui::PushID(id);
    kit::gap(6.f);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    float avail    = ImGui::GetContentRegionAvail().x;

    // ── Collapsible palette section ──────────────────────────────────────────
    bool open = kit::section("Palettes", false);

    if (!open) { ImGui::PopID(); return; }

    kit::gap(4.f);

    // ── Search box ───────────────────────────────────────────────────────────
    ImGui::SetNextItemWidth(avail);
    kit::input_text_hint("##palsearch", "Search palettes", ws.search, sizeof(ws.search));
    kit::gap(4.f);

    // ── Category pills ───────────────────────────────────────────────────────
    for (int t = 0; t < g_n_palette_tags; ++t) {
        kit::flow(g_palette_tags[t], t == 0);
        if (kit::chip(g_palette_tags[t], ws.tag == t)) ws.tag = t;
    }
    kit::gap(5.f);

    // ── Per-slot focus (multi-slot targets only) ─────────────────────────────
    // A single-swatch click lands in the focused slot; clicking a card's name
    // area still applies the whole palette across every slot. One slot needs no
    // chooser. Each chip shows the slot's current colour; the focused one is
    // ringed gold.
    if (n_slots > 1 && !ext_focus) {
        kit::text(kit::Text::Caption, "Apply to", kit::color::text_2);
        ImGui::SameLine(0.f, 8.f);
        ImDrawList* fdl = ImGui::GetWindowDrawList();
        const float chip = 18.f;
        for (int s = 0; s < n_slots; ++s) {
            ImGui::PushID(s);
            ImVec2 cp = ImGui::GetCursorScreenPos();
            ImGui::InvisibleButton("##slotfocus", {chip, chip});
            if (ImGui::IsItemClicked()) *focusp = s;
            ImU32 col = IM_COL32((int)(slots[s][0]*255), (int)(slots[s][1]*255),
                                 (int)(slots[s][2]*255), 255);
            fdl->AddRectFilled(cp, {cp.x+chip, cp.y+chip}, col, 3.f);
            bool foc = (*focusp == s);
            fdl->AddRect(cp, {cp.x+chip, cp.y+chip},
                         foc ? kit::color::accent : kit::color::line_strong,
                         3.f, 0, foc ? 2.f : 1.f);
            ImGui::PopID();
            if (s < n_slots - 1) ImGui::SameLine(0.f, 4.f);
        }
        kit::gap(5.f);
    }

    // ── Scrollable palette grid ──────────────────────────────────────────────
    const float CARD_H   = 46.f;
    const float NAME_H   = 18.f;
    const float STRIP_H  = CARD_H - NAME_H - 2.f;
    const float GAP      = 6.f;
    const float COL_W    = floorf((avail - GAP - 8.f) * 0.5f);   // room for the scrollbar

    // Build filtered list
    static std::vector<int> s_filtered;
    s_filtered.clear();
    bool has_search = ws.search[0] != '\0';
    for (int i = 0; i < g_n_palettes; ++i) {
        if (ws.tag != 0 && strcmp(g_palettes[i].tag, g_palette_tags[ws.tag]) != 0)
            continue;
        if (has_search) {
            // case-insensitive substring match
            const char* src = g_palettes[i].name;
            const char* q   = ws.search;
            bool found = false;
            for (int si = 0; src[si]; ++si) {
                bool match = true;
                for (int qi = 0; q[qi] && src[si+qi]; ++qi)
                    if (tolower((unsigned char)src[si+qi]) != tolower((unsigned char)q[qi]))
                        { match = false; break; }
                if (match && !q[0]) { found = true; break; }
                if (match) {
                    // verify full query matched
                    bool full = true;
                    for (int qi = 0; q[qi]; ++qi)
                        if (!src[si+qi] || tolower((unsigned char)src[si+qi]) != tolower((unsigned char)q[qi]))
                            { full = false; break; }
                    if (full) { found = true; break; }
                }
            }
            if (!found) continue;
        }
        s_filtered.push_back(i);
    }

    int n_rows = ((int)s_filtered.size() + 1) / 2;
    float scroll_h = fminf((float)n_rows * (CARD_H + GAP) + GAP, 260.f);

    // Contained scroll box: the palette grid scrolls INSIDE this fixed-height
    // child instead of pushing the rest of the panel down. Draw to the child's
    // own draw list (re-captured here) so cards clip to the box — the outer `dl`
    // is the parent window's and would bleed the cards past the child.
    ImGui::BeginChild("##palscroll", {avail, scroll_h}, ImGuiChildFlags_None,
                      ImGuiWindowFlags_None);
    dl = ImGui::GetWindowDrawList();

    float base_y = ImGui::GetCursorPosY();

    for (int fi = 0; fi < (int)s_filtered.size(); ++fi) {
        int pi  = s_filtered[fi];
        int col = fi % 2;
        int row = fi / 2;
        float cx = col * (COL_W + GAP);
        float cy = base_y + row * (CARD_H + GAP);

        ImGui::SetCursorPos({cx, cy});
        ImVec2 cp = ImGui::GetCursorScreenPos();

        ImGui::PushID(fi);
        ImGui::InvisibleButton("##pc", {COL_W, CARD_H});
        bool hov = ImGui::IsItemHovered();

        // Card background
        ImU32 card_bg = hov ? kit::color::hover : kit::color::raised;
        dl->AddRectFilled(cp, {cp.x+COL_W, cp.y+CARD_H}, card_bg, kit::radius::m);

        // Color strip
        const auto& pe = g_palettes[pi];
        float sw = COL_W / pe.n;

        // Which swatch is the cursor over? (the top STRIP_H band is the swatches;
        // the name row below it is the whole-palette apply target).
        int hov_sw = -1;
        if (hov) {
            ImVec2 m = ImGui::GetMousePos();
            if (m.y <= cp.y + 2.f + STRIP_H) {
                hov_sw = (int)((m.x - cp.x) / sw);
                hov_sw = hov_sw < 0 ? 0 : (hov_sw >= pe.n ? pe.n - 1 : hov_sw);
            }
        }

        for (int ci = 0; ci < pe.n; ++ci) {
            ImVec2 s0 = {cp.x + ci*sw, cp.y + 2.f};
            ImVec2 s1 = {cp.x + (ci+1)*sw, cp.y + 2.f + STRIP_H};
            ImDrawFlags rf = ImDrawFlags_RoundCornersNone;
            if (ci == 0)        rf = ImDrawFlags_RoundCornersTopLeft | ImDrawFlags_RoundCornersBottomLeft;
            if (ci == pe.n - 1) rf = ImDrawFlags_RoundCornersTopRight | ImDrawFlags_RoundCornersBottomRight;
            if (pe.n == 1)      rf = ImDrawFlags_RoundCornersAll;
            dl->AddRectFilled(s0, s1, IM_COL32(pe.c[ci][0], pe.c[ci][1], pe.c[ci][2], 255), 4.f, rf);
            if (ci == hov_sw)  // highlight the swatch under the cursor
                dl->AddRect(s0, s1, kit::hex(0xFFFFFF, 0.92f), 4.f, rf, 2.f);
        }

        kit::draw_text(dl, kit::Text::Caption, {cp.x + 8.f, cp.y + STRIP_H + 2.f}, {cp.x + COL_W - 6.f, cp.y + CARD_H},
                       hov ? kit::color::text : kit::color::text_2, pe.name);

        // Click: a single swatch → the focused slot (then auto-advance so you can
        // fill a multi-colour target swatch-by-swatch); the name row → the whole
        // palette across every slot.
        if (ImGui::IsItemClicked()) {
            (void)has_alpha;  // alpha always preserved — we never touch [3]
            if (hov_sw >= 0) {
                slots[*focusp][0] = pe.c[hov_sw][0] / 255.f;
                slots[*focusp][1] = pe.c[hov_sw][1] / 255.f;
                slots[*focusp][2] = pe.c[hov_sw][2] / 255.f;
                if (n_slots > 1) *focusp = (*focusp + 1) % n_slots;
            } else {
                for (int si = 0; si < n_slots; ++si) {
                    int ci = si < pe.n ? si : pe.n - 1;
                    slots[si][0] = pe.c[ci][0] / 255.f;
                    slots[si][1] = pe.c[ci][1] / 255.f;
                    slots[si][2] = pe.c[ci][2] / 255.f;
                }
            }
        }

        if (hov) {
            if (hov_sw >= 0 && n_slots > 1)
                ImGui::SetTooltip("%s: set color %d", pe.name, *focusp + 1);
            else if (hov_sw >= 0)
                ImGui::SetTooltip("%s: use this color", pe.name);
            else
                ImGui::SetTooltip("%s: apply the whole palette", pe.name);
        }
        ImGui::PopID();
    }

    // Advance cursor so child window knows its height
    ImGui::SetCursorPosY(base_y + n_rows * (CARD_H + GAP) + 4.f);
    kit::gap(0.f);

    ImGui::EndChild();
    ImGui::PopStyleColor();

    kit::gap(4.f);
    ImGui::PopID();
}

// Convenience: single slot (float[3] or float[4])
void palette_widget(const char* id, float* rgb) {
    float* s[1] = { rgb };
    palette_widget(id, s, 1, false);
}

static void section_color(AppState& state, Clip& clip) {
    bool own = clip.sub_color_override;
    if (kit::toggle("Own color##col_ov", &own, "Off: the clip uses the track color")) {
        clip.sub_color_override = own; history_push(state, "Color override");
    }
    if (!clip.sub_color_override) return;
    if (kit::color_field("Color##sub_col", clip.sub_color, true).committed) history_push(state, "Clip color");
    palette_widget("##pal_subcol", clip.sub_color);
}

// One slider line that records history and resets on double-click.
static bool style_slider(AppState& state, const char* label, float* v, float lo, float hi, const char* fmt, float def,
                         const char* what) {
    bool edited = kit::slider(label, v, lo, hi, fmt);
    if (ImGui::IsItemDeactivatedAfterEdit()) history_push(state, what);
    return ui_slider_home(state, v, def, what) || edited;
}

bool section_fade(AppState& state, float& fade_in, float& fade_out) {
    bool edited = style_slider(state, "Fade in##fi", &fade_in, 0.f, 4.f, "%.2f s", 0.f, "Fade in");
    edited |= style_slider(state, "Fade out##fo", &fade_out, 0.f, 4.f, "%.2f s", 0.f, "Fade out");
    return edited;
}

bool section_text_style(AppState& state, TextStyle& ts) {
    bool edited = false;
    auto on = [&](const char* label, bool& flag, const char* what) {
        bool v = flag;
        if (kit::toggle(label, &v)) { flag = v; history_push(state, what); edited = true; }
        return flag;
    };
    auto row = [&](const char* label, float* v, float lo, float hi, const char* fmt, const char* what) {
        edited |= style_slider(state, label, v, lo, hi, fmt, struct_field_default(ts, v), what);
    };
    auto col = [&](const char* label, float* rgba, const char* what) {
        kit::ColorEvent e = kit::color_field(label, rgba, true);
        edited |= e.changed;
        if (e.committed) history_push(state, what);
    };
    if (on("Shadow##ts_shad", ts.shadow_enabled, "Text shadow")) {
        row("Offset X##ts_sox", &ts.shadow_ox, -20.f, 20.f, "%.0f", "Shadow offset");
        row("Offset Y##ts_soy", &ts.shadow_oy, -20.f, 20.f, "%.0f", "Shadow offset");
        col("Color##ts_scol", ts.shadow_col, "Shadow color");
        kit::gap(kit::space::xs);
    }
    if (on("Stroke##ts_stk", ts.stroke_enabled, "Text stroke")) {
        row("Width##ts_sw", &ts.stroke_w, 0.5f, 10.f, "%.1f", "Stroke width");
        col("Color##ts_stkcol", ts.stroke_col, "Stroke color");
        kit::gap(kit::space::xs);
    }
    if (on("Glow##ts_glow", ts.glow_enabled, "Text glow")) {
        row("Radius##ts_gr", &ts.glow_r, 1.f, 30.f, "%.0f", "Glow radius");
        col("Color##ts_gcol", ts.glow_col, "Glow color");
        kit::gap(kit::space::xs);
    }
    if (on("Background##ts_bg", ts.bg_enabled, "Text background")) {
        col("Color##ts_bgcol", ts.bg_col, "Background color");
        row("Padding X##ts_bpx", &ts.bg_pad_x, 0.f, 40.f, "%.0f", "Background padding");
        row("Padding Y##ts_bpy", &ts.bg_pad_y, 0.f, 40.f, "%.0f", "Background padding");
        row("Corners##ts_bc", &ts.bg_corner, 0.f, 20.f, "%.0f", "Background corner");
    }
    return edited;
}

// Progress of the running lyrics / subtitles / vocals job, with a way out.
static void pipeline_progress(AppState& state) {
    kit::progress(ImGui::GetWindowDrawList(), ImGui::GetCursorScreenPos(), ImGui::GetContentRegionAvail().x, state.pipeline.progress);
    kit::gap(kit::space::s);
    char pct[16];
    snprintf(pct, sizeof(pct), "  %d%%", (int)(state.pipeline.progress * 100.f));
    kit::text(kit::Text::Caption, (state.pipeline.message.empty() ? std::string("Working") : state.pipeline.message) + pct,
              kit::color::text_2);
    if (!state.pipeline.raw_line.empty()) kit::text(kit::Text::Caption, state.pipeline.raw_line, kit::color::text_3);
    if (kit::button("Cancel##aipipe", {.width = -1.f})) transcribe_cancel();
}

// Full-width tool button; the explanation lives in its tooltip.
static bool tool_button(const char* label, kit::Icon icon, const char* what, bool enabled) {
    return kit::button(label, {.icon = icon, .width = -1.f, .tip = what, .disabled = !enabled});
}

// Lyrics, subtitles and vocals from a media file. `dry_vocal`: a mic take, which
// has nothing to separate.
static void speech_tools(AppState& state, const std::string& media, bool dry_vocal) {
    const bool busy = transcribe_running(), ready = !media.empty() && !busy;
    const PipelineMode mode = state.last_pipeline_mode;
    if (tool_button("Lyrics from audio##lyr", ico::microphone_stage,
                    "Turns the singing or speech into lyric clips timed word by word", ready)) {
        state.pipeline_on_done = apply_subtitle_mode;
        kick_pipeline(state, media, dry_vocal ? PipelineMode::TranscribeOnly : PipelineMode::Both);
    }
    if (busy && mode == PipelineMode::Both) pipeline_progress(state);
    if (tool_button("Subtitles from speech##subs", ico::subtitles, "Makes subtitle clips, one per line", ready)) {
        state.pipeline_on_done = apply_subtitle_pipeline;
        kick_pipeline(state, media, PipelineMode::TranscribeOnly);
    }
    if (busy && mode == PipelineMode::TranscribeOnly) pipeline_progress(state);
    if (dry_vocal) return;
    if (tool_button("Separate vocals##sep", ico::arrows_split, "Splits the audio into vocals and backing music", ready))
        kick_pipeline(state, media, PipelineMode::SeparateOnly);
    if (busy && mode == PipelineMode::SeparateOnly) pipeline_progress(state);
}

static void noise_tool(AppState& state, const std::string& media) {
    if (tool_button(state.noise_reduce_running ? "Reducing noise##nr" : "Reduce noise##nr", ico::waveform,
                    "Removes room hum, fans and microphone hiss", !media.empty() && !state.noise_reduce_running)) {
        state.noise_reduce_error.clear();
        noise_reduce_start(state, media);
    }
    if (state.noise_reduce_running) {
        float p = state.noise_reduce_progress;
        kit::progress(ImGui::GetWindowDrawList(), ImGui::GetCursorScreenPos(), ImGui::GetContentRegionAvail().x, p > 0.f ? p : -1.f);
        kit::gap(kit::space::s);
    } else if (!state.noise_reduce_error.empty()) {
        kit::notice(kit::Note::Error, state.noise_reduce_error.c_str());
    } else if (!state.noise_reduce_output.empty()) {
        kit::notice(kit::Note::Ok, "The cleaned-up audio is in use.");
    }
}

// Background removal for the video clip at (ti, ci), from its own inspector or
// from a body effect sitting over it.
static void background_tool(AppState& state, int ti, int ci) {
    Clip& vc = state.tracks[(size_t)ti].clips[(size_t)ci];
    const BgRemoveStatus status = vc.bg_remove_status;

    // Follow the matte while it is computed, return to the clip start after.
    static BgRemoveStatus s_prev = BgRemoveStatus::Idle;
    static int s_prev_ti = -1, s_prev_ci = -1;
    if (status == BgRemoveStatus::Processing && vc.bg_remove_progress > 0.f) {
        if (vc.end > vc.start) state.playhead = vc.start + fminf(vc.bg_remove_progress, 0.99f) * (vc.end - vc.start);
    } else if (status == BgRemoveStatus::Ready && s_prev == BgRemoveStatus::Processing && s_prev_ti == ti && s_prev_ci == ci) {
        seek_to(state, vc.start);
    }
    s_prev = status; s_prev_ti = ti; s_prev_ci = ci;

    auto bar = [](float p, const char* what) {
        kit::progress(ImGui::GetWindowDrawList(), ImGui::GetCursorScreenPos(), ImGui::GetContentRegionAvail().x, p);
        kit::gap(kit::space::s);
        kit::text(kit::Text::Caption, what, kit::color::text_2);
    };
    switch (status) {
        case BgRemoveStatus::WaitingForProxy: bar(-1.f, "Preparing the video"); break;
        case BgRemoveStatus::Processing: {
            char msg[64];
            snprintf(msg, sizeof(msg), "Removing the background  %d%%", (int)(vc.bg_remove_progress * 100.f));
            bar(vc.bg_remove_progress, vc.bg_remove_progress < 0.f ? "Downloading the model" : msg);
            break;
        }
        case BgRemoveStatus::Ready: {
            auto row = [&](const char* label, float* v, float lo, float hi, const char* what) {
                style_slider(state, label, v, lo, hi, "%.2f", struct_field_default(vc, v), what);
            };
            row("Edge##bgrsoft", &vc.bg_remove_softness, -1.f, 1.f, "Background edge");
            kit::tip("Left keeps more of the subject, right trims the edge tighter");
            bool box = vc.bg_remove_box_on;
            if (kit::toggle("Limit to an area##bgrbox", &box)) { vc.bg_remove_box_on = box; history_push(state, "Background area"); }
            if (vc.bg_remove_box_on) {
                row("Left##bgrl",   &vc.bg_remove_box_l, 0.f, vc.bg_remove_box_r - 0.01f, "Background area");
                row("Right##bgrr",  &vc.bg_remove_box_r, vc.bg_remove_box_l + 0.01f, 1.f, "Background area");
                row("Top##bgrt",    &vc.bg_remove_box_t, 0.f, vc.bg_remove_box_b - 0.01f, "Background area");
                row("Bottom##bgrb", &vc.bg_remove_box_b, vc.bg_remove_box_t + 0.01f, 1.f, "Background area");
            }
            if (kit::button("Run again##bgr")) bg_remove_start(state, ti, ci);
            ImGui::SameLine(0.f, kit::space::s);
            if (kit::button("Turn off##bgr", {.kind = kit::Kind::Ghost})) {
                vc.bg_remove_on     = false;
                vc.bg_remove_status = BgRemoveStatus::Idle;
                vc.bg_remove_mask_dir.clear();
                history_push(state, "Turn off background removal");
            }
            break;
        }
        default: {
            if (status == BgRemoveStatus::Error)
                kit::notice(kit::Note::Error, vc.bg_remove_error.empty() ? "Background removal failed." : vc.bg_remove_error.c_str());
            const bool proxy = !vc.text.empty() && proxy_is_ready(vc.text);
            if (tool_button(status == BgRemoveStatus::Error ? "Try again##bgr" : "Remove background##bgr", ico::person_simple,
                            proxy ? "Cuts the subject out of the video" : "Available once the video is prepared", proxy))
                bg_remove_start(state, ti, ci);
        }
    }
}

// Face filter picker + strength — shared by the camera brick's internal
// Filters tab and the top-level Filters panel tab.
static void face_filters_ui(AppState& state, Clip& clip, float bar_w) {

        kit::group_label("Face filters");
        kit::gap(6.f);
        if (!face_track_available()) {
            kit::text_wrapped(kit::Text::Caption, "Face models missing (models/face) \xe2\x80\x94 filters still "
                               "record, but the previews can't render the warp.", kit::color::text_3);
            kit::gap(6.f);
        }
        // Preview grid — each card shows the filter applied to a base face.
        {
            int pw = 0, ph = 0; face_filter_preview_dims(&pw, &ph);
            float aspect = (ph > 0) ? (float)pw / (float)ph : 0.75f;
            const int   cols = 3;
            const float gap  = 8.f;
            float cardw = (bar_w - gap * (cols - 1)) / (float)cols;
            float imgh  = cardw / aspect;
            float cardh = imgh + 20.f;
            ImDrawList* dl = ImGui::GetWindowDrawList();
            for (int fi = 0; fi < face_filter_count(); ++fi) {
                if (fi % cols) ImGui::SameLine(0.f, gap);
                ImGui::PushID(30000 + fi);
                kit::Card card{.w = cardw, .h = cardh, .title = face_filter_name(fi), .selected = clip.face_filter == fi,
                               .picture_h = imgh};
                kit::CardEvent ev = kit::card_begin("##ff", card);
                if (uintptr_t tex = face_filter_preview_texture(fi, 1.f))
                    dl->AddImageRounded((ImTextureID)tex, ev.pic_min, ev.pic_max, {0, 0}, {1, 1}, IM_COL32_WHITE, kit::radius::m);
                kit::card_end(ev, card);
                if (ev.clicked) {
                    clip.face_filter = fi;
                    history_push(state, std::string("Face filter: ") + face_filter_name(fi));
                    if (fi != 0 && !clip.text.empty()) {
                        int rq = ((int)lroundf(clip.rotation / 90.f) % 4 + 4) % 4;
                        face_cache_request(clip.text, rq);
                    }
                }
                ImGui::PopID();
            }
        }
        if (clip.face_filter != 0) {
            kit::gap(8.f);
            kit::slider("Strength##face_amt", &clip.face_filter_amt, 0.f, 1.5f, "%.2f");
            if (ImGui::IsItemDeactivatedAfterEdit())
                history_push(state, "Face filter strength");
            ui_slider_home(state, &clip.face_filter_amt,
                           struct_field_default(clip, &clip.face_filter_amt), "Face filter strength");
            if (!clip.text.empty()) {
                float fp = 0.f;
                FaceCacheStatus fst = face_cache_status(clip.text, &fp);
                if (fst == FaceCacheStatus::Building) {
                    kit::text(kit::Text::Caption, "Tracking the face in this take");
                    kit::progress(ImGui::GetWindowDrawList(), ImGui::GetCursorScreenPos(), bar_w, fp);
                    kit::gap(kit::space::s);
                } else if (fst == FaceCacheStatus::Failed) {
                    kit::text_wrapped(kit::Text::Caption, "No face found in this take.", kit::color::text_3);
                }
            }
        }
}

// Top-level Filters panel tab: resolves the selected camera brick.
void panel_face_filters(AppState& state, float w) {
    float bar_w = w;
    bool have = state.selected_track >= 0 &&
                state.selected_track < (int)state.tracks.size() &&
                state.selected_clip >= 0 &&
                state.selected_clip < (int)state.tracks[state.selected_track].clips.size();
    Clip* cl = have ? &state.tracks[state.selected_track].clips[state.selected_clip] : nullptr;
    if (!cl || cl->clip_type != ClipType::VideoRecord || cl->rec_photo) {
        kit::empty_state(ico::smiley, "Pick a camera clip", "Face filters apply to the selected camera clip.");
        return;
    }
    kit::gap(8.f);
    face_filters_ui(state, *cl, bar_w);
}

// Playback speed. Effects coupled to the clip are stretched with it.
static void speed_section(AppState& state, Clip& clip) {
    if (!kit::section("Speed")) return;
    const float before = clip.speed;
    // Logarithmic to 100x for screen recordings; most of the travel stays in
    // the everyday range.
    kit::slider("Speed##clip_spd", &clip.speed, 0.25f, 100.f, "%.2f\xc3\x97", ImGuiSliderFlags_Logarithmic);
    bool commit = ImGui::IsItemDeactivatedAfterEdit();
    ui_slider_home(state, &clip.speed, 1.f, "Speed");
    static constexpr float kPreset[] = {0.25f, 0.5f, 1.f, 2.f, 4.f, 10.f, 30.f, 100.f};
    int preset = -1;
    for (int i = 0; i < 8; ++i) if (fabsf(clip.speed - kPreset[i]) < 0.01f) preset = i;
    if (kit::segmented("##spd_presets", &preset, {{"\xc2\xbc"}, {"\xc2\xbd"}, {"1"}, {"2"}, {"4"}, {"10"}, {"30"}, {"100"}})) {
        clip.speed = kPreset[preset];
        commit = true;
    }
    if (fabsf(clip.speed - before) > 1e-5f)
        rescale_glass_bricks(state, state.selected_track, state.selected_clip, clip.speed / before);
    if (commit) history_push(state, "Speed");
}

void panel_clip(AppState& state, float w) {
    // ── Nothing selected ──────────────────────────────────────────────────────
    if (state.selected_track < 0 || state.selected_track >= (int)state.tracks.size()) {
        kit::empty_state(ico::cursor_click, "Nothing selected", "Click a clip in the timeline to edit it.");
        return;
    }

    Track& track = state.tracks[state.selected_track];

    if (state.selected_clip < 0 || state.selected_clip >= (int)track.clips.size()) {
        kit::empty_state(ico::cursor_click, "No clip selected", "Click a clip on this track to edit it.");
        return;
    }

    Clip& clip = track.clips[state.selected_clip];

    draw_clip_header(state, clip, track);
    // draw_clip_header may delete the clip (Delete button) — check again
    if (state.selected_clip < 0 || state.selected_clip >= (int)track.clips.size()) return;

    if (track.locked) {
        kit::notice(kit::Note::Info, "This track is locked. Unlock it in the timeline to edit its clips.");
        return;
    }

    kit::gap(4.f);

    // ── Keyframe slider helper (shared by transform + audio sections) ─────────
    int   sel_ti  = state.selected_track, sel_ci = state.selected_clip;

    // Keyframable row on this clip.
    auto kf_row = [&](const char* prop, const char* label, float* v, float lo, float hi, const char* fmt,
                      float disp = 1.f, const char* prop2 = nullptr) {
        return kf_slider(state, clip, sel_ti, sel_ci, prop, label, v, lo, hi, fmt, disp, prop2);
    };

    // Interp bar for whichever keyframe is selected
    auto kf_interp_bar = [&]() {
        bool sel_this = (state.kf_sel_track == sel_ti && state.kf_sel_clip == sel_ci &&
                         state.kf_sel_source < 0 &&
                         !state.kf_sel_prop.empty() && state.kf_sel_idx >= 0);
        if (!sel_this) return;
        auto it2 = clip.ktracks.find(state.kf_sel_prop);
        if (it2 == clip.ktracks.end() || state.kf_sel_idx >= (int)it2->second.keys.size()) return;
        Keyframe& kf = it2->second.keys[state.kf_sel_idx];
        kit::gap(4.f);
        struct IT { InterpType t; const char* n; };
        static constexpr IT its[] = {{InterpType::Linear,"Linear"},{InterpType::EaseIn,"In"},
                    {InterpType::EaseOut,"Out"},{InterpType::EaseBoth,"Smooth"},{InterpType::Hold,"Hold"}};
        for (auto& it3 : its) {
            kit::flow(it3.n, &it3 == its);
            if (kit::chip(it3.n, kf.interp == it3.t)) {
                kf.interp = it3.t;
                // Size keys come in scale_x/scale_y pairs — keep their easing
                // in lockstep when a twin key sits at the same time.
                const char* twin = state.kf_sel_prop == "scale_x" ? "scale_y"
                                 : state.kf_sel_prop == "scale_y" ? "scale_x" : nullptr;
                if (twin) {
                    auto tt = clip.ktracks.find(twin);
                    if (tt != clip.ktracks.end()) {
                        int k2 = tt->second.find_nearest(kf.time, 0.02f);
                        if (k2 >= 0) tt->second.keys[k2].interp = it3.t;
                    }
                }
                history_push(state, "KF interp");
            }
        }
    };

    // ═══════════════════════════════════════════════════════════════════════════
    // TEXT CLIP
    // ═══════════════════════════════════════════════════════════════════════════
    if (clip.clip_type == ClipType::Text) {
        if (kit::section("Content", true)) {
            kit::gap(4.f);
            if (s_edit_focus_next) { ImGui::SetKeyboardFocusHere(); s_edit_focus_next = false; }
            ImGui::SetNextItemWidth(w);
            if (kit::input_text("##clip_text", s_edit_buf, sizeof(s_edit_buf), ImGuiInputTextFlags_EnterReturnsTrue))
                clip.text = s_edit_buf;
            if (ImGui::IsItemDeactivated()) {
                if (clip.text != s_edit_buf) history_push(state, "Edit text");
                clip.text = s_edit_buf;
            }
            kit::gap(4.f);
        }
        if (kit::section("Position", true)) {
            kit::gap(4.f); section_position(state, clip); kit::gap(4.f);
        }
        if (kit::section("Color", false)) {
            kit::gap(4.f); section_color(state, clip); kit::gap(4.f);
        }
        if (kit::section("Fade", false)) {
            kit::gap(4.f); section_fade(state, clip.fade_in, clip.fade_out); kit::gap(4.f);
        }
        if (kit::section("Text style", false)) {
            kit::gap(4.f); section_text_style(state, clip.ts); kit::gap(4.f);
        }
    }

    // ═══════════════════════════════════════════════════════════════════════════
    // LYRICS CLIP
    // ═══════════════════════════════════════════════════════════════════════════
    else if (clip.clip_type == ClipType::Lyrics) {
        // Whole-track, text-only line editor. Timing lives on the timeline; split /
        // merge / add / delete live on the lyric brick's right-click context menu.
        draw_line_list_editor(state, clip, w, ClipType::Lyrics, /*show_timing=*/false);
    }

    // ═══════════════════════════════════════════════════════════════════════════
    // SUBTITLE CLIP
    // ═══════════════════════════════════════════════════════════════════════════
    else if (clip.clip_type == ClipType::Subtitle) {
        draw_line_list_editor(state, clip, w, ClipType::Subtitle, /*show_timing=*/true);
    }

    // ═══════════════════════════════════════════════════════════════════════════
    // VIDEO CLIP
    // ═══════════════════════════════════════════════════════════════════════════
    else if (clip.clip_type == ClipType::Video) {
        auto plain_slider = [&](const char* id, const char* label, float* v,
                                float vmin, float vmax, const char* fmt,
                                ImGuiSliderFlags flags = 0) {
            char row[96];
            snprintf(row, sizeof(row), "%s%s", label, id);
            bool ch = kit::slider(row, v, vmin, vmax, fmt, flags);
            if (ImGui::IsItemDeactivatedAfterEdit()) history_push(state, label);
            if (ui_slider_home(state, v, struct_field_default(clip, v), label)) ch = true;
            return ch;
        };

        // ── Look ─────────────────────────────────────────────────────────────
        if (kit::section("Look")) {
            kf_row("opacity", "Opacity", &clip.opacity, 0.f, 100.f, "%.0f%%", 100.f);
            kf_interp_bar();
            plain_slider("##vid_fi", "Fade in",  &clip.fade_in,  0.f, 4.f, "%.2f s");
            plain_slider("##vid_fo", "Fade out", &clip.fade_out, 0.f, 4.f, "%.2f s");
        }

        // ── Layout ───────────────────────────────────────────────────────────
        if (kit::section("Layout")) {
            kf_row("pos_x", "X", &clip.pos_x, -1.f, 2.f, "%.2f");
            kf_interp_bar();
            kf_row("pos_y", "Y", &clip.pos_y, -1.f, 2.f, "%.2f");
            kf_interp_bar();
            // Unified size — drives scale_x and scale_y together (keys included)
            float size = (clip.scale_x + clip.scale_y) * 0.5f;
            if (kf_row("scale_x", "Size", &size, 0.f, 4.f, "%.2f", 1.f, "scale_y")) {
                clip.scale_x = size; clip.scale_y = size;
            }
            kf_interp_bar();
            kf_row("rotation", "Rotation", &clip.rotation, -180.f, 180.f, "%.1f\xc2\xb0");
            kf_interp_bar();
            // Flip — mirror the content (a real UV flip, independent of size and
            // position; not the negative-scale trick that also shrinks the clip).
            if (kit::chip("Flip H", clip.flip_h)) {
                clip.flip_h = !clip.flip_h; history_push(state, "Flip horizontal");
            }
            ImGui::SameLine(0.f, 6.f);
            if (kit::chip("Flip V", clip.flip_v)) {
                clip.flip_v = !clip.flip_v; history_push(state, "Flip vertical");
            }
        }

        // ── Crop (non-destructive UV window; edit visually via Crop button) ──
        if (kit::section("Crop")) {
            // Sliders in percent; each side clamps against its opposite so a
            // sliver always stays visible (same rule as set_clip_prop).
            struct CS { const char* id; const char* lbl; float* v; float* opp; };
            CS sides[] = {{"##crop_l", "Left",   &clip.crop_l, &clip.crop_r},
                          {"##crop_r", "Right",  &clip.crop_r, &clip.crop_l},
                          {"##crop_t", "Top",    &clip.crop_t, &clip.crop_b},
                          {"##crop_b", "Bottom", &clip.crop_b, &clip.crop_t}};
            for (auto& s : sides) {
                float pct = *s.v * 100.f;
                if (plain_slider(s.id, s.lbl, &pct, 0.f, 95.f, "%.0f%%"))
                    *s.v = fmaxf(0.f, fminf(pct / 100.f, 0.95f - *s.opp));
                if (ImGui::IsItemDeactivatedAfterEdit()) history_push(state, "Crop clip");
                kit::gap(4.f);
            }
            if (clip.has_crop() && kit::button("Reset crop")) {
                clip.crop_l = clip.crop_t = clip.crop_r = clip.crop_b = 0.f;
                history_push(state, "Reset crop");
            }
        }

        // ── Speed ────────────────────────────────────────────────────────────
        speed_section(state, clip);

        // ── Sound ────────────────────────────────────────────────────────────
        if (kit::section("Sound")) {
            kf_row("volume", "Volume", &clip.volume, 0.f, 200.f, "%.0f%%", 100.f);
            kf_interp_bar();
            kf_row("pan", "Pan", &clip.pan, -1.f, 1.f, "%.2f");
            kf_interp_bar();
        }

        if (kit::section("Tools##vid_tools")) {
            background_tool(state, state.selected_track, state.selected_clip);
            speech_tools(state, clip.text, false);
            noise_tool(state, clip.text);
        }

        // ── Advanced ─────────────────────────────────────────────────────────
        // Everything keyframable lives in its own section now (Look / Layout /
        // Sound); only asymmetric scaling stays tucked away here.
        kit::gap(10.f); kit::divider(0.f, 0.f); kit::gap(6.f);
        if (kit::section("Advanced##vid_adv", false)) {
            kit::gap(4.f);
            kf_row("scale_x", "Scale X", &clip.scale_x, 0.f, 4.f, "%.2f"); kf_interp_bar();
            kf_row("scale_y", "Scale Y", &clip.scale_y, 0.f, 4.f, "%.2f"); kf_interp_bar();
        }

    }

    // ═══════════════════════════════════════════════════════════════════════════
    // AUDIO CLIP
    // ═══════════════════════════════════════════════════════════════════════════
    else if (clip.clip_type == ClipType::Audio) {
        float bar_w = w;
        auto plain_slider = [&](const char* id, const char* label, float* v,
                                float vmin, float vmax, const char* fmt,
                                ImGuiSliderFlags flags = 0) {
            char row[96];
            snprintf(row, sizeof(row), "%s%s", label, id);
            bool ch = kit::slider(row, v, vmin, vmax, fmt, flags);
            if (ImGui::IsItemDeactivatedAfterEdit()) history_push(state, label);
            if (ui_slider_home(state, v, struct_field_default(clip, v), label)) ch = true;
            return ch;
        };

        // ── Look ─────────────────────────────────────────────────────────────
        if (kit::section("Fade##aud")) {
            plain_slider("##aud_fi", "Fade in",  &clip.fade_in,  0.f, 4.f, "%.2f s");
            plain_slider("##aud_fo", "Fade out", &clip.fade_out, 0.f, 4.f, "%.2f s");
        }

        // ── Speed ────────────────────────────────────────────────────────────
        speed_section(state, clip);

        // ── Sound ────────────────────────────────────────────────────────────
        if (kit::section("Sound")) {
            kf_row("volume", "Volume", &clip.volume, 0.f, 200.f, "%.0f%%", 100.f); kf_interp_bar();
            kf_row("pan", "Pan", &clip.pan, -1.f, 1.f, "%.2f"); kf_interp_bar();
        }

        // ── Text to Speech ────────────────────────────────────────────────────
        if (kit::section("Text to speech", false)) {
            extern void import_file(AppState&, const std::string&);

            static char s_tts_text[2048] = {};
            static int  s_tts_voice      = 0;
            static TTSState s_tts_state;
            static std::string s_tts_added;

            // Engine ids, and what the menu shows.
            static const char* tts_voices[] = { "female", "male", "whisper", "narrator" };
            static const char* tts_names[]  = { "Female", "Male", "Whisper", "Narrator" };

            ImGui::SetNextItemWidth(bar_w);
            kit::input_multiline("##tts_in", s_tts_text, sizeof(s_tts_text), {bar_w, 64.f});
            kit::gap(4.f);
            ImGui::SetNextItemWidth(bar_w);
            kit::select("##tts_voice", &s_tts_voice, tts_names);
            kit::gap(6.f);

            bool tts_busy = (s_tts_state.status == TTSStatus::Running);
            if (tts_busy) {
                ImVec2 bp = ImGui::GetCursorScreenPos();
                ImDrawList* dl2 = ImGui::GetWindowDrawList();
                kit::progress(dl2, bp, bar_w, s_tts_state.progress);
                kit::gap(8.f);
                kit::text(kit::Text::Caption, "Generating…", kit::color::text_2);
            } else {
                if (s_tts_state.status == TTSStatus::Done && !s_tts_state.out_path.empty()
                    && s_tts_added != s_tts_state.out_path) {
                    kit::text(kit::Text::Caption, "Ready.", kit::color::text_2);
                    ImGui::SameLine(0.f, 8.f);
                    if (kit::button("Add to timeline##tts_add")) {
                        import_file(state, s_tts_state.out_path);
                        s_tts_added = s_tts_state.out_path;
                        s_tts_state = TTSState{};
                    }
                }
                if (!s_tts_state.error.empty()) {
                    kit::text_wrapped(kit::Text::Caption, s_tts_state.error.c_str(), kit::color::danger);
                    kit::gap(4.f);
                }
                bool can_gen = s_tts_text[0] != '\0';
                if (!can_gen) ImGui::BeginDisabled();
                if (kit::button("Generate speech##tts_go", {.icon = ico::speaker_high, .width = -1.f})) {
                    s_tts_state = TTSState{};
                    tts_generate(s_tts_text, tts_voices[s_tts_voice], s_tts_state);
                }
                if (!can_gen) ImGui::EndDisabled();
            }
            kit::gap(6.f);
        }

        if (kit::section("Tools##aud_tools")) {
            speech_tools(state, clip.text, false);
            noise_tool(state, clip.text);
        }
    }

    // ═══════════════════════════════════════════════════════════════════════════
    // RECORD BRICK — cycle recording: transport loops the brick, every pass
    // lands a take in the tray; the selected take plays like an audio clip.
    // ═══════════════════════════════════════════════════════════════════════════
    else if (clip.clip_type == ClipType::Record) {
        float bar_w = w;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        bool rec_here  = recorder_is_target(state.selected_track, state.selected_clip);

        auto plain_slider = [&](const char* id, const char* label, float* v,
                                float vmin, float vmax, const char* fmt) {
            char row[96];
            snprintf(row, sizeof(row), "%s%s", label, id);
            bool ch = kit::slider(row, v, vmin, vmax, fmt);
            if (ImGui::IsItemDeactivatedAfterEdit()) history_push(state, label);
            if (ui_slider_home(state, v, struct_field_default(clip, v), label)) ch = true;
            return ch;
        };

        // ── Transport ────────────────────────────────────────────────────────
        kit::gap(4.f);
        ImGui::PushStyleColor(ImGuiCol_Text, kit::color::text_2);
        ImGui::TextWrapped("Loops %s \xe2\x80\x93 %s while recording. Every pass "
                           "over the loop lands a take below; the newest take "
                           "plays back on the brick.",
                           fmt_time(clip.start).c_str(), fmt_time(clip.end).c_str());
        ImGui::PopStyleColor();
        kit::gap(6.f);

        if (rec_here) {
            // Pulsing stop button + live mic meter.
            char stop_lbl[64];
            snprintf(stop_lbl, sizeof(stop_lbl), "Stop (%d take%s)",
                     recorder_take_count(), recorder_take_count() == 1 ? "" : "s");
            if (kit::button(stop_lbl, {.kind = kit::Kind::Danger, .icon = ico::stop, .width = bar_w, .height = kit::metric::row_large}))
                recorder_stop(state);

            // Mic level meter
            kit::gap(4.f);
            ImVec2 mp = ImGui::GetCursorScreenPos();
            float lvl = fminf(1.f, recorder_input_level());
            dl->AddRectFilled(mp, {mp.x + bar_w, mp.y + 6.f}, kit::color::raised, 3.f);
            ImU32 lc = lvl > 0.9f ? kit::color::danger
                     : lvl > 0.7f ? kit::color::warn
                                  : kit::color::ok;
            dl->AddRectFilled(mp, {mp.x + bar_w * lvl, mp.y + 6.f}, lc, 3.f);
            kit::gap(10.f);
        } else {
            bool busy = recorder_active();   // recording a different brick
            if (busy) ImGui::BeginDisabled();
            static std::string s_rec_error;
            if (kit::button("Record", {.kind = kit::Kind::Danger, .icon = ico::record, .width = bar_w, .height = kit::metric::row_large})) {
                s_rec_error.clear();
                // Paired MIC brick: hand off to the camera side — it warms the
                // camera first, then starts this recorder in lockstep so the
                // take trays pair by pass. Solo brick records audio directly.
                int cam_ti = -1, cam_ci = -1;
                if (clip.rec_pair_id != 0 && !vrecorder_active()) {
                    for (int pti = 0; pti < (int)state.tracks.size() && cam_ti < 0; ++pti)
                        for (int pci = 0; pci < (int)state.tracks[pti].clips.size(); ++pci) {
                            Clip& pc = state.tracks[pti].clips[pci];
                            if (pc.clip_type == ClipType::VideoRecord && !pc.rec_photo &&
                                pc.rec_pair_id == clip.rec_pair_id) {
                                cam_ti = pti; cam_ci = pci;
                                break;
                            }
                        }
                }
                if (cam_ti >= 0) {
                    if (!vrecorder_start(state, cam_ti, cam_ci))
                        s_rec_error = "Could not start the paired camera.";
                } else if (!recorder_start(state, state.selected_track, state.selected_clip)) {
                    s_rec_error = "Could not open the microphone.";
                }
            }
            if (busy) ImGui::EndDisabled();
            if (!s_rec_error.empty()) {
                kit::text_wrapped(kit::Text::Caption, s_rec_error.c_str(), kit::color::danger);
            }
        }

        // ── Input ────────────────────────────────────────────────────────────
        if (kit::section("Input")) {
            // Mic picker — list refreshes when the combo opens; locked while
            // any recording runs (the device is in use).
            static std::vector<std::string> s_devs;
            static bool s_devs_init = false;
            if (!s_devs_init) { s_devs = audio_capture_devices(); s_devs_init = true; }
            bool busy_rec = recorder_active();
            int  mic_sel  = audio_capture_selected();
            const char* cur = (mic_sel >= 0 && mic_sel < (int)s_devs.size())
                              ? s_devs[mic_sel].c_str() : "System default";
            if (busy_rec) ImGui::BeginDisabled();
            ImGui::SetNextItemWidth(bar_w);
            if (kit::begin_select("##rec_mic", cur)) {
                if (ImGui::IsWindowAppearing()) s_devs = audio_capture_devices();
                if (kit::option("System default", mic_sel < 0))
                    audio_capture_select(-1);
                for (int di = 0; di < (int)s_devs.size(); ++di) {
                    ImGui::PushID(di);
                    if (kit::option(s_devs[di].c_str(), mic_sel == di))
                        audio_capture_select(di);
                    ImGui::PopID();
                }
                kit::end_select();
            }
            if (busy_rec) ImGui::EndDisabled();

            kit::gap(4.f);
            bool mon = audio_monitor_get();
            {
                bool vm = audio_vmic_get();
                if (kit::checkbox("Virtual mic (calls)", &vm)) {
                    if (vm) audio_vmic_set(true);   // silently unavailable
                    else    audio_vmic_set(false);   // without PipeWire — the
                                                     // checkbox just won't stick
                }
                kit::tip("Expose this brick's processed signal (gate, noise reduction, live FX) as a system microphone \xe2\x80\x94 pick 'Pop Maker Studio Mic' in your call app. Works with 'Hear yourself' off.");
            }
            if (kit::checkbox("Hear yourself", &mon)) {
                if (mon) {
                    // Monitoring swaps in the low-latency duplex device so
                    // you hear yourself near-instantly, before arming.
                    if (audio_capture_start()) audio_monitor_set(true);
                } else {
                    audio_monitor_set(false);
                    if (!recorder_active()) audio_capture_stop();
                }
            }
            kit::tip("Your mic plays in your headphones while you record \xe2\x80\x94 tight enough to sing against.");

            ImGui::SameLine(0.f, 12.f);
            bool gate = audio_gate_get();
            if (kit::checkbox("Reduce mic noise", &gate)) audio_gate_set(gate);
            kit::tip("Mutes the mic between phrases so hiss and room noise don't pile up.");
            if (gate) {
                kit::gap(2.f);
                ImGui::Indent(22.f);
                bool bake = audio_gate_bake_get();
                if (kit::checkbox("Apply to recordings", &bake)) audio_gate_bake_set(bake);
                kit::tip("Off: recordings keep the raw mic and only what you hear is cleaned. On: the cleanup is saved into the take itself.");
                ImGui::Unindent(22.f);
            }

            // "Hear effects": the brick's audio FX chain (autotune, reverb…)
            // applied to what YOU hear while singing. Takes stay dry.
            {
                auto segs = collect_audio_fx_segments(state, state.selected_track, clip);
                bool has_fx = !segs.empty();
                if (!has_fx) ImGui::BeginDisabled();
                bool hfx = audio_monitor_fx_get();
                if (kit::checkbox("Hear effects", &hfx)) audio_monitor_fx_set(hfx);
                if (!has_fx) ImGui::EndDisabled();
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                    ImGui::BeginTooltip();
                    if (has_fx)
                        ImGui::TextUnformatted("Sing through this brick's audio effects\n"
                                               "(autotune, reverb\xe2\x80\xa6) live in your headphones.\n"
                                               "Recordings stay dry \xe2\x80\x94 playback applies the\n"
                                               "same effects.");
                    else
                        ImGui::TextUnformatted("Drop an audio effect on this brick first \xe2\x80\x94\n"
                                               "autotune, reverb, delay\xe2\x80\xa6");
                    ImGui::EndTooltip();
                }
            }

            // Perf-mode health line: actual device latency + stalls. Only
            // shown while the duplex device runs — the numbers are honest,
            // straight from the device, not the config request.
            if (audio_perf_mode()) {
                float rt_ms = (audio_latency() + audio_capture_latency()) * 1000.f;
                uint32_t xr = audio_perf_xruns();
                kit::gap(2.f);
                char lat[64];
                if (xr == 0) snprintf(lat, sizeof(lat), "Mic delay %.0f ms", rt_ms);
                else         snprintf(lat, sizeof(lat), "Mic delay %.0f ms, %u dropouts", rt_ms, xr);
                kit::text(kit::Text::Caption, lat, xr ? kit::color::warn : kit::color::text_3);
            }
        }

        // ── Take tray ────────────────────────────────────────────────────────
        kit::gap(kit::space::m);
        kit::group_label("Takes");
        if (clip.rec_takes.empty()) {
            kit::text(kit::Text::Caption, "No takes yet \xe2\x80\x94 hit Record.", kit::color::text_3);
        }
        int   place_idx  = -1;   // deferred: placing mutates state.tracks
        int   delete_idx = -1;
        for (int i = 0; i < (int)clip.rec_takes.size(); ++i) {
            ImGui::PushID(i);
            bool sel = (clip.rec_take_sel == i);
            float dur = recorder_wav_duration(clip.rec_takes[i]);
            char lbl[80];
            snprintf(lbl, sizeof(lbl), "%s Take %d  \xc2\xb7  %s",
                     sel ? "\xe2\x96\xb6" : " ", i + 1, fmt_time_short(dur).c_str());
            if (ImGui::Selectable(lbl, sel, 0, {bar_w - 110.f, 0.f})) {
                clip.rec_take_sel = i;
                history_push(state, "Select take");
            }
            ImGui::SameLine(bar_w - 100.f);
            if (kit::button("Place")) place_idx = i;
            ImGui::SameLine(0.f, 4.f);
            if (kit::icon_button("##remove", ico::x, "Remove")) delete_idx = i;
            ImGui::PopID();
        }
        if (delete_idx >= 0) {
            // Drop the tray entry; the WAV stays in the takes dir (cheap, and
            // a placed copy of it may still be on the timeline).
            clip.rec_takes.erase(clip.rec_takes.begin() + delete_idx);
            if (clip.rec_take_sel == delete_idx) clip.rec_take_sel = -1;
            else if (clip.rec_take_sel > delete_idx) --clip.rec_take_sel;
            if (clip.rec_take_sel < 0 && !clip.rec_takes.empty())
                clip.rec_take_sel = (int)clip.rec_takes.size() - 1;
            history_push(state, "Delete take");
        }

        // ── Sound ────────────────────────────────────────────────────────────
        kit::gap(kit::space::m);
        kit::group_label("Sound");
        plain_slider("##rec_vol", "Volume", &clip.volume, 0.f, 2.f, "%.2f\xc3\x97");
        plain_slider("##rec_pan", "Pan", &clip.pan, -1.f, 1.f, "%.2f");

        // Deferred take placement — inserting a track invalidates `clip`, so
        // copy everything first and touch nothing after the insert.
        if (place_idx >= 0 && place_idx < (int)clip.rec_takes.size()) {
            std::string path  = clip.rec_takes[place_idx];
            float       start = clip.start;
            float dur = recorder_wav_duration(path);
            if (dur > 0.f) {
                float qfps = tl_fps(state);
                Clip nc;
                nc.clip_type = ClipType::Audio;
                nc.text      = path;
                nc.source_id = path;
                nc.start     = start;
                nc.end       = snap_end_to_frame(start + dur, (int)qfps);
                Track t;
                char n[48];
                snprintf(n, sizeof(n), "Take %d", place_idx + 1);
                t.name = n;
                t.clips.push_back(std::move(nc));
                state.tracks.insert(state.tracks.begin(), std::move(t));
                state.selected_track += 1;   // brick shifted down one row
                history_push(state, "Place take on track");
                return;
            }
        }

        // Extract lyrics / subtitles straight from the selected take (dry mic
        // vocal — transcribe directly, no separation).
        if (kit::section("Tools##take_tools")) {
            const bool has_take = clip.rec_take_sel >= 0 && clip.rec_take_sel < (int)clip.rec_takes.size();
            if (!has_take) kit::text(kit::Text::Caption, "Record or select a take first.", kit::color::text_3);
            speech_tools(state, has_take ? clip.rec_takes[(size_t)clip.rec_take_sel] : std::string(), true);
        }
    }

    // ═══════════════════════════════════════════════════════════════════════════
    // CAMERA BRICK — cycle video recording: transport loops the brick, every
    // pass lands a video take; the selected take plays on the brick like a
    // video clip (mirrored into clip.text).
    // ═══════════════════════════════════════════════════════════════════════════
    else if (clip.clip_type == ClipType::VideoRecord) {
        float bar_w = w;
        bool rec_here = vrecorder_is_target(state.selected_track, state.selected_clip);

        kit::gap(4.f);
        ImGui::PushStyleColor(ImGuiCol_Text, kit::color::text_2);
        if (clip.rec_photo)
            ImGui::TextWrapped("Snap a still from the webcam. Turn on the camera "
                               "preview below, frame the shot, then Capture \xe2\x80\x94 "
                               "each photo lands as a take and the selected one "
                               "shows on the brick.");
        else
            ImGui::TextWrapped("Loops %s \xe2\x80\x93 %s while recording. Every pass "
                               "over the loop lands a video take below; the newest "
                               "take plays back on the brick.",
                               fmt_time(clip.start).c_str(), fmt_time(clip.end).c_str());
        ImGui::PopStyleColor();
        kit::gap(6.f);

        if (clip.rec_photo) {
            // Photo mode: one button snaps the current live frame as a still.
            const char* cap_lbl = vrecorder_monitor_get()
                ? "Take photo" : "Take photo (turns the camera on)";
            if (kit::button(cap_lbl, {.kind = kit::Kind::Primary, .icon = ico::camera, .width = bar_w, .height = kit::metric::row_large}))
                vrecorder_capture_photo(state, state.selected_track, state.selected_clip);
            if (vrecorder_using_test_pattern()) {
                kit::text_wrapped(kit::Text::Caption, "No camera found \xe2\x80\x94 capturing the test pattern.", kit::color::warn);
            }
            kit::gap(6.f);
        } else if (rec_here) {
            char stop_lbl[64];
            if (vrecorder_warming())
                snprintf(stop_lbl, sizeof(stop_lbl), "Starting camera\xe2\x80\xa6");
            else
                snprintf(stop_lbl, sizeof(stop_lbl), "Stop (%d take%s)",
                         vrecorder_take_count(), vrecorder_take_count() == 1 ? "" : "s");
            if (kit::button(stop_lbl, {.kind = kit::Kind::Danger, .icon = ico::stop, .width = bar_w, .height = kit::metric::row_large}))
                vrecorder_stop(state);
            if (vrecorder_using_test_pattern()) {
                kit::text_wrapped(kit::Text::Caption, "No camera found \xe2\x80\x94 recording a test pattern.", kit::color::warn);
            }
            kit::gap(6.f);
        } else {
            bool busy = vrecorder_active();   // recording a different brick
            if (busy) ImGui::BeginDisabled();
            if (kit::button("Record video", {.kind = kit::Kind::Danger, .icon = ico::record, .width = bar_w, .height = kit::metric::row_large}))
                vrecorder_start(state, state.selected_track, state.selected_clip);
            if (busy) ImGui::EndDisabled();
            kit::gap(6.f);
        }
        if (!vrecorder_error().empty()) {
            kit::text_wrapped(kit::Text::Caption, vrecorder_error().c_str(), kit::color::danger);
            kit::gap(4.f);
        }

        // ── Tabs: Camera setup / Filters / Takes ──────────────────────────────
        // Lightweight button-row selector (not ImGui::BeginTabBar) so the early
        // returns in the Beauty/Takes sections can't unbalance an open tab item.
        static int s_rec_tab = 0;  // 0 = Camera, 1 = Filters, 2 = Takes
        kit::gap(10.f); kit::divider(0.f, 0.f); kit::gap(8.f);
        {
            const char* rt_names[3] = { "Camera", "Filters", "Takes" };
            for (int rt = 0; rt < 3; ++rt) {
                if (rt) ImGui::SameLine(0.f, 6.f);
                bool on = (s_rec_tab == rt);
                if (kit::chip(rt_names[rt], on)) s_rec_tab = rt;
            }
        }
        kit::gap(8.f);

        // ── Camera tab: device + layout + beauty ──────────────────────────────
        if (s_rec_tab == 0) {
        kit::group_label("Camera");
        kit::gap(6.f);
        {
            static std::vector<VCamDevice> s_cams;
            static bool s_cams_init = false;
            if (!s_cams_init) { s_cams = vrecorder_devices(); s_cams_init = true; }
            bool busy_cam = vrecorder_active() || vrecorder_monitor_get();
            int  cam_sel  = vrecorder_device_selected();
            const char* cur = s_cams.empty() ? "No camera (test pattern)"
                : (cam_sel >= 0 && cam_sel < (int)s_cams.size())
                  ? s_cams[(size_t)cam_sel].name.c_str()
                  : s_cams[0].name.c_str();
            if (busy_cam) ImGui::BeginDisabled();
            ImGui::SetNextItemWidth(bar_w);
            if (kit::begin_select("##vrec_cam", cur)) {
                if (ImGui::IsWindowAppearing()) s_cams = vrecorder_devices();
                for (int di = 0; di < (int)s_cams.size(); ++di) {
                    ImGui::PushID(di);
                    char lbl2[128];
                    snprintf(lbl2, sizeof(lbl2), "%s  (%s)",
                             s_cams[(size_t)di].name.c_str(),
                             s_cams[(size_t)di].path.c_str());
                    if (kit::option(lbl2, cam_sel == di))
                        vrecorder_device_select(di);
                    ImGui::PopID();
                }
                if (s_cams.empty()) {
                    kit::text(kit::Text::Caption, "No V4L2 capture devices", kit::color::text_3);
                }
                kit::end_select();
            }
            if (busy_cam) ImGui::EndDisabled();

            kit::gap(4.f);
            bool mon = vrecorder_monitor_get();
            if (kit::checkbox("Preview camera", &mon))
                vrecorder_monitor_set(mon);
            kit::tip("Show the live camera on the canvas before recording \xe2\x80\x94 frame yourself, check the light.");

            // Record A/V pair: audio lives on the paired MIC brick (same
            // pair id) — one Record press runs both recorders on the shared
            // loop clock, so video take N and audio take N are the same pass.
            // Mic device / monitoring / gate settings live on the MIC brick's
            // own panel. (Legacy pre-pair bricks recorded a muxed mkv; those
            // takes still play, new recordings are video-only unless paired.)
            if (!clip.rec_photo) {
                kit::gap(6.f);
                int pair_ti = -1, pair_ci = -1;
                if (clip.rec_pair_id != 0) {
                    for (int pti = 0; pti < (int)state.tracks.size() && pair_ti < 0; ++pti)
                        for (int pci = 0; pci < (int)state.tracks[pti].clips.size(); ++pci) {
                            Clip& pc = state.tracks[pti].clips[pci];
                            if (&pc != &clip && pc.clip_type == ClipType::Record &&
                                pc.rec_pair_id == clip.rec_pair_id) {
                                pair_ti = pti; pair_ci = pci;
                                break;
                            }
                        }
                }
                if (pair_ti >= 0) {
                    ImGui::PushStyleColor(ImGuiCol_Text, kit::color::ok);
                    ImGui::TextWrapped("\xe2\x9c\x93 Paired with MIC brick on '%s' \xe2\x80\x94 "
                                       "Record runs both; takes pair by pass.",
                                       state.tracks[(size_t)pair_ti].name.c_str());
                    ImGui::PopStyleColor();
                    ImGui::SameLine(0.f, 8.f);
                    if (kit::button("Select##recpair")) {
                        state.selected_track = pair_ti;
                        state.selected_clip  = pair_ci;
                        clip_flash(state, pair_ti, pair_ci, /*reveal=*/true);
                    }
                } else if (clip.rec_pair_id != 0) {
                    kit::text_wrapped(kit::Text::Caption, "Paired MIC brick was deleted \xe2\x80\x94 recording is "
                                       "video-only.", kit::color::warn);
                } else {
                    kit::text_wrapped(kit::Text::Caption, "Video-only brick \xe2\x80\x94 no paired mic.", kit::color::text_3);
                }
                // Re-create (or first-time create) the mic twin.
                if (pair_ti < 0) {
                    kit::gap(4.f);
                    if (kit::button("Add paired MIC brick")) {
                        int pid = clip.rec_pair_id;
                        if (pid == 0) {
                            for (auto& tr : state.tracks)
                                for (auto& c2 : tr.clips)
                                    if (c2.rec_pair_id > pid) pid = c2.rec_pair_id;
                            ++pid;
                            clip.rec_pair_id = pid;
                        }
                        Clip mic;
                        mic.clip_type   = ClipType::Record;
                        mic.rec_pair_id = pid;
                        mic.start       = clip.start;
                        mic.end         = clip.end;
                        // Re-created twin joins the camera's selection group
                        // (make one if the camera brick has none).
                        if (clip.group_id == 0) {
                            int gid2 = 0;
                            for (auto& tr2 : state.tracks)
                                for (auto& c3 : tr2.clips)
                                    if (c3.group_id > gid2) gid2 = c3.group_id;
                            clip.group_id = gid2 + 1;
                        }
                        mic.group_id = clip.group_id;
                        Track tm;
                        char tn[32];
                        snprintf(tn, sizeof(tn), "Cam Mic %d", (int)state.tracks.size() + 1);
                        tm.name = tn;
                        tm.clips.push_back(std::move(mic));
                        int at = state.selected_track + 1;
                        state.tracks.insert(state.tracks.begin() + at, std::move(tm));
                        history_push(state, "Add paired MIC brick");
                    }
                }
            }
        }

        // ── Layout ───────────────────────────────────────────────────────────
        if (kit::section("Layout")) {
            kit::text(kit::Text::Caption, "Rotation", kit::color::text_2);
            ImGui::SetNextItemWidth(bar_w - 70.f);
            kit::slider("##vrec_rot", &clip.rotation, -180.f, 180.f, "%.0f\xc2\xb0");
            if (ImGui::IsItemDeactivatedAfterEdit()) history_push(state, "Rotate camera");
            ui_slider_home(state, &clip.rotation, 0.f, "Rotation");
            ImGui::SameLine(0.f, 6.f);
            if (kit::button("\xe2\x9f\xb3 90\xc2\xb0")) {
                clip.rotation = fmodf(clip.rotation + 90.f + 180.f, 360.f) - 180.f;
                history_push(state, "Rotate camera");
            }
        }

        // ── Beauty presets ───────────────────────────────────────────────────
        // One-tap looks: each chip drops (or retunes) a glass Multi-FX brick
        // spanning this camera brick. The brick is a normal Multi-FX clip —
        // open it to tweak or extend the chain.
        if (kit::section("Beauty")) {
            struct BParam  { const char* param; float v; };
            struct BFx     { const char* id; FXType type; BParam ps[4]; int np; };
            struct BPreset { const char* name; BFx fx[2]; int nfx; };
            static const BPreset k_beauty[] = {
                {"No Makeup",
                 {{"skin_smooth", FXType::SkinSmooth,
                   {{"amount",0.50f},{"radius",2.5f},{"tone",0.50f}}, 3}}, 1},
                {"Soft Glam",
                 {{"skin_smooth", FXType::SkinSmooth,
                   {{"amount",0.85f},{"radius",3.5f},{"tone",0.55f}}, 3},
                  {"glow_up", FXType::GlowUp,
                   {{"glow",0.45f},{"warmth",0.20f},{"brighten",0.10f}}, 3}}, 2},
                {"Golden Hour",
                 {{"skin_smooth", FXType::SkinSmooth, {{"amount",0.70f}}, 1},
                  {"golden_hour", FXType::GoldenHour, {{"amount",0.90f}}, 1}}, 2},
            };
            kit::text_wrapped(kit::Text::Caption, "One-tap looks \xe2\x80\x94 lands a Multi-FX brick on the camera.", kit::color::text_3);
            kit::gap(4.f);
            int hit = -1;
            for (int bi = 0; bi < (int)(sizeof(k_beauty)/sizeof(k_beauty[0])); ++bi) {
                if (bi > 0) ImGui::SameLine(0.f, 6.f);
                if (kit::button(k_beauty[bi].name)) hit = bi;
            }
            if (hit >= 0) {
                const BPreset& bp = k_beauty[hit];
                std::vector<Clip> chain;
                for (int fi = 0; fi < bp.nfx; ++fi) {
                    Clip se;
                    se.clip_type = ClipType::Effect;
                    se.fx_type   = bp.fx[fi].type;
                    for (int pi = 0; pi < bp.fx[fi].np; ++pi)
                        fx_clip_set_param(se, bp.fx[fi].id,
                                          bp.fx[fi].ps[pi].param, bp.fx[fi].ps[pi].v);
                    chain.push_back(se);
                }
                Track& tr = state.tracks[state.selected_track];
                int existing = -1;
                for (int ci = 0; ci < (int)tr.clips.size(); ++ci) {
                    Clip& mc = tr.clips[(size_t)ci];
                    if (mc.clip_type == ClipType::MultiFX &&
                        mc.start < clip.end && mc.end > clip.start) { existing = ci; break; }
                }
                if (existing >= 0) {
                    tr.clips[(size_t)existing].fx_chain = std::move(chain);
                    tr.clips[(size_t)existing].fx_chain_selected = 0;
                    tr.clips[(size_t)existing].fx_coupled  = true;
                    tr.clips[(size_t)existing].fx_host_sid = fx_host_fingerprint(clip);
                } else {
                    Clip nb;
                    nb.clip_type = ClipType::MultiFX;
                    nb.start     = clip.start;
                    nb.end       = clip.end;
                    nb.fx_chain  = std::move(chain);
                    nb.fx_chain_selected = 0;
                    nb.fx_coupled  = true;
                    nb.fx_host_sid = fx_host_fingerprint(clip);
                    tr.clips.push_back(std::move(nb));   // invalidates `clip` —
                }
                history_push(state, std::string("Beauty preset: ") + bp.name);
                return;                                  // — bail out this frame
            }
        }
        }   // ── end Camera tab ──

        // ── Filters tab: face-warp picker with live previews ──────────────────
        else if (s_rec_tab == 1) {
            face_filters_ui(state, clip, bar_w);
                }   // ── end Filters tab ──

        // ── Takes tab ─────────────────────────────────────────────────────────
        else if (s_rec_tab == 2) {
        kit::group_label("Takes");
        kit::gap(6.f);
        if (clip.rec_takes.empty()) {
            kit::text(kit::Text::Caption, "No takes yet \xe2\x80\x94 hit Record.", kit::color::text_3);
        }
        int place_idx = -1, delete_idx = -1;
        for (int i = 0; i < (int)clip.rec_takes.size(); ++i) {
            ImGui::PushID(20000 + i);
            bool sel = (clip.rec_take_sel == i);
            char lbl[80];
            snprintf(lbl, sizeof(lbl), "%s Take %d",
                     sel ? "\xe2\x96\xb6" : " ", i + 1);
            if (ImGui::Selectable(lbl, sel, 0, {bar_w - 110.f, 0.f})) {
                clip.rec_take_sel = i;
                clip.text = clip.rec_takes[(size_t)i];   // mirror for draw/export
                state.proxy_scan_needed = true;
                history_push(state, "Select take");
            }
            ImGui::SameLine(bar_w - 100.f);
            if (kit::button("Place")) place_idx = i;
            ImGui::SameLine(0.f, 4.f);
            if (kit::icon_button("##remove", ico::x, "Remove")) delete_idx = i;
            ImGui::PopID();
        }
        if (delete_idx >= 0) {
            clip.rec_takes.erase(clip.rec_takes.begin() + delete_idx);
            if (clip.rec_take_sel == delete_idx) clip.rec_take_sel = -1;
            else if (clip.rec_take_sel > delete_idx) --clip.rec_take_sel;
            if (clip.rec_take_sel < 0 && !clip.rec_takes.empty())
                clip.rec_take_sel = (int)clip.rec_takes.size() - 1;
            clip.text = (clip.rec_take_sel >= 0)
                        ? clip.rec_takes[(size_t)clip.rec_take_sel] : "";
            state.proxy_scan_needed = true;
            history_push(state, "Delete take");
        }

        // Deferred placement as a plain Video clip on a new track.
        if (place_idx >= 0 && place_idx < (int)clip.rec_takes.size()) {
            std::string path  = clip.rec_takes[(size_t)place_idx];
            float       start = clip.start;
            float dur = video_probe_duration(path);
            if (dur <= 0.f) dur = clip.end - clip.start;
            float qfps = tl_fps(state);
            Clip nc;
            nc.clip_type = ClipType::Video;
            nc.text      = path;
            nc.source_id = path;
            nc.start     = start;
            nc.end       = snap_end_to_frame(start + dur, (int)qfps);
            Track t;
            char n[48];
            snprintf(n, sizeof(n), "Cam take %d", place_idx + 1);
            t.name = n;
            t.clips.push_back(std::move(nc));
            state.tracks.insert(state.tracks.begin(), std::move(t));
            state.selected_track += 1;
            history_push(state, "Place take on track");
            return;
        }

        // Extract lyrics / subtitles from the selected camera take (camera audio
        // may carry backing music, so lyrics isolate vocals first).
        if (kit::section("Tools##take_tools")) {
            const bool has_take = clip.rec_take_sel >= 0 && clip.rec_take_sel < (int)clip.rec_takes.size();
            if (!has_take) kit::text(kit::Text::Caption, "Record or select a take first.", kit::color::text_3);
            speech_tools(state, has_take ? clip.rec_takes[(size_t)clip.rec_take_sel] : std::string(), false);
        }
        }   // ── end Takes tab ──
    }

    // ═══════════════════════════════════════════════════════════════════════════
    // BUS BRICK — submixes the tracks below it (gain + audio FX chain)
    // ═══════════════════════════════════════════════════════════════════════════
    else if (clip.clip_type == ClipType::Bus) {
        float bar_w = w;
        kit::gap(4.f);
        kit::text(kit::Text::Caption, "Audio Bus", kit::color::ok);
        kit::gap(4.f);

        // What it groups: every track below, down to the next bus brick.
        int my_ti = state.selected_track;
        int grouped = 0, withaud = 0;
        for (int ti = my_ti + 1; ti < (int)state.tracks.size(); ++ti) {
            bool is_bus = false, aud = false;
            for (auto& c : state.tracks[(size_t)ti].clips) {
                if (c.clip_type == ClipType::Bus) is_bus = true;
                if (c.clip_type == ClipType::Audio || c.clip_type == ClipType::Video) aud = true;
            }
            if (is_bus) break;
            grouped++; if (aud) withaud++;
        }
        ImGui::PushStyleColor(ImGuiCol_Text, kit::color::text_2);
        ImGui::Text("Submixes %d track%s below it (%d with audio),\nwithin this brick's span on the timeline.",
                    grouped, grouped == 1 ? "" : "s", withaud);
        ImGui::PopStyleColor();

        kit::gap(10.f); kit::divider(0.f, 0.f); kit::gap(8.f);

        // ── Gain ──────────────────────────────────────────────────────────────
        kit::group_label("Gain");
        ImGui::SetNextItemWidth(bar_w);
        kit::slider("##bus_gain", &clip.volume, 0.f, 2.f, "%.2f");
        if (ImGui::IsItemDeactivatedAfterEdit()) history_push(state, "Bus gain");
        ui_slider_home(state, &clip.volume, 1.f, "Bus gain");

        // ── Audio FX chain (clip.fx_chain) ────────────────────────────────────
        kit::gap(10.f); kit::divider(0.f, 0.f); kit::gap(8.f);
        kit::group_label("Effects");
        kit::gap(4.f);
        int remove_idx = -1;
        for (int i = 0; i < (int)clip.fx_chain.size(); ++i) {
            Clip& se = clip.fx_chain[(size_t)i];
            ImGui::PushID(43000 + i);
            bool selrow = clip.fx_chain_selected == i;
            if (ImGui::Selectable(fx_type_display(se.fx_type), selrow, 0, {bar_w - 24.f, 0.f}))
                clip.fx_chain_selected = i;
            ImGui::SameLine(bar_w - 16.f);
            if (kit::icon_button("##remove", ico::x, "Remove")) remove_idx = i;
            ImGui::PopID();
        }
        if (remove_idx >= 0) {
            clip.fx_chain.erase(clip.fx_chain.begin() + remove_idx);
            if (clip.fx_chain_selected >= (int)clip.fx_chain.size())
                clip.fx_chain_selected = (int)clip.fx_chain.size() - 1;
            history_push(state, "Bus: remove effect");
        }
        static const struct { const char* lbl; FXType t; } k_addable[] = {
            {"+AT", FXType::AudioAutotune}, {"+Pitch", FXType::AudioPitch},
            {"+Form", FXType::AudioFormant}, {"+Delay", FXType::AudioDelay},
            {"+Verb", FXType::AudioReverb},
        };
        for (int i = 0; i < 5; ++i) {
            if (i) ImGui::SameLine(0.f, 4.f);
            if (kit::button(k_addable[i].lbl)) {
                Clip se;
                se.clip_type = ClipType::Effect;
                se.fx_type   = k_addable[i].t;
                switch (k_addable[i].t) {
                    case FXType::AudioAutotune: se.audio_fx.autotune_on = true; break;
                    case FXType::AudioPitch:    se.audio_fx.pitch_on    = true; break;
                    case FXType::AudioFormant:  se.audio_fx.formant_on  = true; break;
                    case FXType::AudioDelay:    se.audio_fx.delay_on    = true; break;
                    case FXType::AudioReverb:   se.audio_fx.reverb_on   = true; break;
                    default: break;
                }
                clip.fx_chain.push_back(se);
                clip.fx_chain_selected = (int)clip.fx_chain.size() - 1;
                history_push(state, "Bus: add effect");
            }
        }
        int si = clip.fx_chain_selected;
        if (si >= 0 && si < (int)clip.fx_chain.size()) {
            kit::gap(6.f);
            audio_chain_entry_params_ui(state, clip.fx_chain[(size_t)si], bar_w);
        }
    }

    // ═══════════════════════════════════════════════════════════════════════════
    // BODY FX CLIP (always glass — lives on same track as a video clip)
    // ═══════════════════════════════════════════════════════════════════════════
    else if (clip.clip_type == ClipType::BodyFX) {
        float bar_w = w;

        // ── Effect name + params ──────────────────────────────────────────────
        kit::gap(4.f);
        {
            const BodyFXInfo* info = body_fx_find_info(clip.body_fx_type);
            if (info) {
                ImGui::PushFont(kit::fonts.semibold, 0.f);
                ImGui::TextUnformatted(info->name);
                ImGui::PopFont();
                kit::text(kit::Text::Caption, info->tagline, kit::color::text_2);
            }
        }

        if (clip.body_fx_type != BodyFXType::RemoveBackground) {
            // Amount only shown for effects other than RemoveBackground
            kit::gap(6.f);
            kit::text(kit::Text::Caption, "Amount", kit::color::text_2);
            ImGui::SetNextItemWidth(bar_w);
            if (kit::slider("##bfx_amount", &clip.body_fx_amount, 0.f, 1.f, "%.2f"))
                {}
            if (ImGui::IsItemDeactivatedAfterEdit()) history_push(state, "Amount");
            ui_slider_home(state, &clip.body_fx_amount, 1.f, "Body FX amount");

            const BodyFXInfo* info = body_fx_find_info(clip.body_fx_type);
            if (info && info->n_params > 0) {
                kit::gap(4.f);
                for (int pi = 0; pi < info->n_params && pi < 4; ++pi) {
                    const BodyFXParamDef& pd = info->params[pi];
                    char id[32]; snprintf(id, sizeof(id), "##bfxp%d", pi);
                    kit::text(kit::Text::Caption, pd.label, kit::color::text_2);
                    ImGui::SetNextItemWidth(bar_w);
                    kit::slider(id, &clip.body_fx_params[pi], pd.min_val, pd.max_val, "%.3f");
                    if (ImGui::IsItemDeactivatedAfterEdit()) history_push(state, pd.label);
                    ui_slider_home(state, &clip.body_fx_params[pi], pd.default_val, pd.label);
                    kit::gap(2.f);
                }
            }
        }

        // ── Remove Background — use the sibling video clip's bg_remove UI ────
        kit::gap(kit::space::m);
        kit::group_label("Remove Background");

        // Find the video clip that overlaps this brick's time range
        int vid_ci = -1;
        for (int ci2 = 0; ci2 < (int)track.clips.size(); ++ci2) {
            Clip& vc = track.clips[ci2];
            if (vc.clip_type != ClipType::Video) continue;
            if (vc.end <= clip.start || vc.start >= clip.end) continue;
            vid_ci   = ci2;
            break;
        }

        if (vid_ci < 0) {
            kit::text_wrapped(kit::Text::Caption, "No video clip on this track. Body FX must be on the same track as a video clip.", kit::color::text_3);
        } else {
            background_tool(state, state.selected_track, vid_ci);
        }

        glass_host_layout(state, clip, w);
    }
    // ═══════════════════════════════════════════════════════════════════════════
    // SHAPE CLIP
    // ═══════════════════════════════════════════════════════════════════════════
    else if (clip.clip_type == ClipType::Shape) {
        float bar_w = w;
        float sw    = w;

        // ── Path: preset/freehand label + pen-draw entry + close toggle ──────
        if (kit::section("Path", true)) {
            kit::gap(4.f);
            kit::text(kit::Text::Caption, "Source", kit::color::text_2);
            ImGui::SameLine(0.f, 8.f);
            ImGui::TextUnformatted(clip.text.empty() ? "Freehand" : clip.text.c_str());
            kit::gap(6.f);
            // Pen tool — hands the canvas to draw_pen_mode for this clip.
            // Pressing 'P' on the canvas does the same thing.
            bool pen_on = canvas_shape_pen_active();
            if (kit::chip(pen_on ? "Drawing… (right-click / Esc to finish)"
                              : "Edit Path (Pen)", pen_on)) {
                if (!pen_on) canvas_request_shape_pen();
            }
            kit::gap(6.f);
            bool closed = clip.shape_path.closed;
            if (kit::checkbox("Closed path##sh_closed", &closed)) {
                clip.shape_path.closed = closed;
                history_push(state, "Shape close path");
            }
            ImGui::SameLine(0.f, 8.f);
            ImGui::PushStyleColor(ImGuiCol_Text, kit::color::text_2);
            ImGui::Text("%d points", clip.shape_path.size());
            ImGui::PopStyleColor();
            kit::gap(4.f);
        }

        // ── Position: transform keyframes (same props as every clip type) ─────
        if (kit::section("Position", true)) {
            kit::gap(4.f);
            kf_row("pos_x", "X", &clip.pos_x, -1.f, 2.f, "%.2f");
            kf_interp_bar();
            kf_row("pos_y", "Y", &clip.pos_y, -1.f, 2.f, "%.2f");
            kf_interp_bar();
            float size = (clip.scale_x + clip.scale_y) * 0.5f;
            if (kf_row("scale_x", "Size", &size, 0.f, 4.f, "%.2f", 1.f, "scale_y")) {
                clip.scale_x = size; clip.scale_y = size;
            }
            kf_interp_bar();
            kf_row("rotation", "Rotation", &clip.rotation, -180.f, 180.f, "%.1f\xc2\xb0");
            kf_interp_bar();
            kf_row("opacity", "Opacity", &clip.opacity, 0.f, 100.f, "%.0f%%", 100.f);
            kf_interp_bar();
        }

        // ── Shape Style: fill / stroke / gradient / glow ──────────────────────
        if (kit::section("Shape Style", true)) {
            kit::gap(4.f);
            ShapeStyle& s = clip.shape_style;

            // Colour keyframes: diamond adds/updates a key at the playhead from
            // the EVALUATED colour (so you can scrub + key like any kf_slider);
            // editing a swatch with a key at the playhead updates that key
            // instead of the static base — same auto-key rule as kf_slider.
            auto ck_button = [&](const char* prop) {
                float t_local = state.playhead - clip.start;
                auto it = clip.shape_color_tracks.find(prop);
                bool has = it != clip.shape_color_tracks.end() &&
                           it->second.find_nearest(t_local) >= 0;
                ImGui::SameLine(0.f, 4.f);
                ImGui::PushID(prop);
                if (kit::button(has ? "\xe2\x97\x86" : "\xe2\x97\x87")) {
                    ShapeStyle ev = clip.eval_style(state.playhead);
                    clip.shape_color_tracks[prop].set(
                        t_local, shape_style_color_slot(ev, prop));
                    history_push(state, "Key shape colour");
                }
                if (it != clip.shape_color_tracks.end() && !it->second.empty()) {
                    ImGui::SameLine(0.f, 2.f);
                    ImGui::PushStyleColor(ImGuiCol_Text, kit::color::text_2);
                    ImGui::Text("%d", (int)it->second.keys.size());
                    ImGui::PopStyleColor();
                }
                ImGui::PopID();
            };
            auto ck_on_edit = [&](const char* prop, const float* rgba) {
                float t_local = state.playhead - clip.start;
                auto it = clip.shape_color_tracks.find(prop);
                if (it == clip.shape_color_tracks.end()) return;
                int ki = it->second.find_nearest(t_local);
                if (ki >= 0)
                    for (int i = 0; i < 4; ++i) it->second.keys[ki].v[i] = rgba[i];
            };

            bool fill = s.fill_on;
            if (kit::checkbox("Fill##sh_fill", &fill)) {
                s.fill_on = fill; history_push(state, "Shape fill");
            }
            if (s.fill_on) {
                ImGui::SameLine(0.f, 8.f); ImGui::SetNextItemWidth(sw - 140.f);
                if (kit::color_swatch("##sh_fillcol", s.fill_col, true)) {
                    ck_on_edit("fill_col", s.fill_col);
                    history_push(state, "Shape fill color");
                }
                ck_button("fill_col");
            }

            kit::gap(2.f);
            bool stk = s.stroke_on;
            if (kit::checkbox("Stroke##sh_stk", &stk)) {
                s.stroke_on = stk; history_push(state, "Shape stroke");
            }
            if (s.stroke_on) {
                ImGui::SameLine(0.f, 8.f); ImGui::SetNextItemWidth(70.f);
                if (kit::slider("w##sh_sw", &s.stroke_width, 0.001f, 0.05f, "%.3f"))
                    history_push(state, "Shape stroke width");
                ImGui::SameLine(0.f, 4.f); ImGui::SetNextItemWidth(sw - 220.f);
                if (kit::color_swatch("##sh_stkcol", s.stroke_col, true)) {
                    ck_on_edit("stroke_col", s.stroke_col);
                    history_push(state, "Shape stroke color");
                }
                ck_button("stroke_col");
            }

            kit::gap(4.f);
            kit::text(kit::Text::Caption, "Gradient", kit::color::text_2);
            ImGui::SameLine(0.f, 8.f); ImGui::SetNextItemWidth(110.f);
            const char* grad_items[] = { "None", "Linear", "Radial", "Hue cycle" };
            int gm = s.grad_mode;
            if (kit::select("##sh_grad", &gm, grad_items)) {
                s.grad_mode = gm; history_push(state, "Shape gradient mode");
            }
            if (s.grad_mode != 0) {
                kit::gap(4.f);
                ImGui::SetNextItemWidth(sw - 56.f);
                if (kit::color_swatch("##sh_grad2", s.grad_col2, true)) {
                    ck_on_edit("grad_col2", s.grad_col2);
                    history_push(state, "Shape gradient color");
                }
                ck_button("grad_col2");
                if (s.grad_mode == 1) {  // angle only meaningful for linear
                    kit::gap(4.f);
                    ImGui::SetNextItemWidth(sw - 16.f);
                    if (kit::slider("angle##sh_ga", &s.grad_angle, 0.f, 360.f, "%.0f\xc2\xb0"))
                        history_push(state, "Shape gradient angle");
                }
            }

            kit::gap(4.f);
            bool glow = s.glow_on;
            if (kit::checkbox("Glow##sh_glow", &glow)) {
                s.glow_on = glow; history_push(state, "Shape glow");
            }
            if (s.glow_on) {
                kit::gap(4.f);
                ImGui::SetNextItemWidth(sw - 16.f);
                if (kit::slider("radius##sh_gr", &s.glow_radius, 0.f, 0.1f, "%.3f"))
                    history_push(state, "Shape glow radius");
                kit::gap(2.f);
                ImGui::SetNextItemWidth(sw - 16.f);
                if (kit::slider("intensity##sh_gi", &s.glow_intensity, 0.f, 3.f, "%.2f"))
                    history_push(state, "Shape glow intensity");
                kit::gap(2.f);
                ImGui::SetNextItemWidth(sw - 56.f);
                if (kit::color_swatch("##sh_gcol", s.glow_col, true)) {
                    ck_on_edit("glow_col", s.glow_col);
                    history_push(state, "Shape glow color");
                }
                ck_button("glow_col");
            }
            kit::gap(4.f);

            // ── Colour key list: every keyed slot, editable like morph keys ──
            {
                int total_ck = 0;
                for (auto& [p, tr] : clip.shape_color_tracks)
                    total_ck += (int)tr.keys.size();
                if (total_ck > 0) {
                    kit::text(kit::Text::Caption, "COLOUR KEYS", kit::color::text_2);
                    kit::gap(4.f);
                    bool ck_deleted = false;
                    for (int pi = 0; pi < kShapeColorPropCount && !ck_deleted; ++pi) {
                        auto it = clip.shape_color_tracks.find(kShapeColorProps[pi]);
                        if (it == clip.shape_color_tracks.end()) continue;
                        ColorPropTrack& tr = it->second;
                        for (int ki = 0; ki < (int)tr.keys.size(); ++ki) {
                            ImGui::PushID(pi * 1000 + ki);
                            ColorKeyframe& k = tr.keys[ki];
                            ImGui::ColorButton("##cksw",
                                ImVec4(k.v[0], k.v[1], k.v[2], k.v[3]),
                                ImGuiColorEditFlags_NoTooltip, {14.f, 14.f});
                            ImGui::SameLine(0.f, 6.f);
                            char lbl[64];
                            snprintf(lbl, sizeof(lbl), "%s  t=%.2fs",
                                     kShapeColorProps[pi], k.time);
                            ImGui::TextUnformatted(lbl);
                            ImGui::SameLine(bar_w - 60.f);
                            if (kit::button("Delete##ckdel")) {
                                tr.keys.erase(tr.keys.begin() + ki);
                                if (tr.keys.empty())
                                    clip.shape_color_tracks.erase(it);
                                history_push(state, "Delete shape colour key");
                                ImGui::PopID();
                                ck_deleted = true;
                                break;
                            }
                            ImGui::PopID();
                        }
                    }
                    kit::gap(4.f);
                    if (kit::button("Clear all colour keys")) {
                        clip.shape_color_tracks.clear();
                        history_push(state, "Clear shape colour keys");
                    }
                    kit::gap(4.f);
                }
            }
        }

        // ── Animation: draw-on reveal + stroke width multiplier ───────────────
        if (kit::section("Animation", true)) {
            kit::gap(4.f);
            kf_row("shape_stroke_length", "Draw-on", &clip.shape_stroke_length, 0.f, 1.f, "%.2f");
            kf_interp_bar();
            kf_row("shape_stroke_width_mul", "Stroke width", &clip.shape_stroke_width_mul, 0.1f, 5.f, "%.2f\xc3\x97");
            kf_interp_bar();
            kf_row("shape_mirror_fold", "Kaleidoscope", &clip.shape_mirror_fold, 1.f, 16.f, "%.0f\xc3\x97");
            kf_interp_bar();
            kf_row("shape_mirror_reflect", "Mirror petals", &clip.shape_mirror_reflect, 0.f, 1.f, "%.0f");
            kf_interp_bar();
        }

        // ── Path morph: full-path keyframes (eval_path resamples + lerps) ─────
        if (kit::section("Path Morph", false)) {
            kit::gap(4.f);
            if (kit::button("+ Add morph key at playhead")) {
                float t_local = state.playhead - clip.start;
                ShapePath p = clip.eval_path(state.playhead);
                clip.shape_path_keys.set(t_local, p);
                history_push(state, "Add shape morph key");
            }
            kit::gap(6.f);
            if (clip.shape_path_keys.empty()) {
                kit::text(kit::Text::Caption, "No morph keys \xe2\x80\x94 path is static.", kit::color::text_2);
            } else {
                kit::text(kit::Text::Caption, "KEYS", kit::color::text_2);
                kit::gap(4.f);
                for (int ki = 0; ki < (int)clip.shape_path_keys.keys.size(); ++ki) {
                    ImGui::PushID(ki);
                    PathKeyframe& k = clip.shape_path_keys.keys[ki];
                    char lbl[48];
                    snprintf(lbl, sizeof(lbl), "t=%.2fs  \xc2\xb7  %d pts",
                             k.time, k.path.size());
                    ImGui::TextUnformatted(lbl);
                    ImGui::SameLine(bar_w - 60.f);
                    if (kit::button("Delete##mkdel")) {
                        clip.shape_path_keys.keys.erase(
                            clip.shape_path_keys.keys.begin() + ki);
                        history_push(state, "Delete shape morph key");
                        ImGui::PopID();
                        break;
                    }
                    ImGui::PopID();
                }
                kit::gap(4.f);
                if (kit::button("Clear all morph keys")) {
                    clip.shape_path_keys.keys.clear();
                    history_push(state, "Clear shape morph keys");
                }
            }
            kit::gap(4.f);
        }

        if (kit::section("Fade", false)) {
            kit::gap(4.f);
            section_fade(state, clip.fade_in, clip.fade_out);
            kit::gap(4.f);
        }
    }
    else if (clip.clip_type == ClipType::Script) {
        float sc_bar_w = w;

        // Edit buffers re-seeded whenever the selected clip changes.
        static char s_script_path[1024] = {};
        static char s_script_params[4096] = {};
        static int s_script_last_ti = -1, s_script_last_ci = -1;
        if (s_script_last_ti != sel_ti || s_script_last_ci != sel_ci) {
            strncpy(s_script_path, clip.script_path.c_str(), sizeof(s_script_path)-1);
            s_script_path[sizeof(s_script_path)-1] = '\0';
            strncpy(s_script_params, clip.script_params.c_str(), sizeof(s_script_params)-1);
            s_script_params[sizeof(s_script_params)-1] = '\0';
            s_script_last_ti = sel_ti; s_script_last_ci = sel_ci;
        }
        const std::string script_key = script_clip_key(sel_ti, sel_ci);

        // ── Script: entry module path + params JSON ─────────────────────────
        if (kit::section("Script", true)) {
            kit::gap(4.f);
            kit::text(kit::Text::Caption, "Entry", kit::color::text_2);
            ImGui::SetNextItemWidth(sc_bar_w);
            bool path_commit = kit::input_text("##script_path", s_script_path, sizeof(s_script_path), ImGuiInputTextFlags_EnterReturnsTrue);
            if (ImGui::IsItemDeactivated() && clip.script_path != s_script_path)
                path_commit = true;
            if (path_commit) {
                clip.script_path = s_script_path;
                script_clip_invalidate(script_key);
                history_push(state, "Script path");
            }
            kit::gap(4.f);
            if (kit::button("Browse…##script_browse")) {
                std::string p = filepicker_open("Select script entry", "JS", "*.js *.mjs");
                if (!p.empty()) {
                    clip.script_path = p;
                    strncpy(s_script_path, p.c_str(), sizeof(s_script_path)-1);
                    s_script_path[sizeof(s_script_path)-1] = '\0';
                    script_clip_invalidate(script_key);
                    history_push(state, "Script path");
                }
            }
            kit::gap(6.f);
            kit::text(kit::Text::Caption, "Params (JSON)", kit::color::text_2);
            ImGui::SetNextItemWidth(sc_bar_w);
            kit::input_multiline("##script_params", s_script_params, sizeof(s_script_params), {sc_bar_w, 80.f});
            kit::gap(4.f);
            if (kit::button("Apply params##script_apply")) {
                if (clip.script_params != s_script_params) {
                    clip.script_params = s_script_params;
                    script_clip_invalidate(script_key);
                    history_push(state, "Script params");
                }
            }
            kit::gap(4.f);
        }

        // ── Errors: live script errors for this clip ────────────────────────
        if (kit::section("Errors", true)) {
            kit::gap(4.f);
            bool sc_any_err = false;
            for (const ScriptClipReport& rep : script_clip_reports(state)) {
                if (rep.key != script_key) continue;
                for (const ScriptError& er : rep.errors) {
                    sc_any_err = true;
                    char ebuf[1024];
                    if (!er.file.empty() && er.line > 0)
                        snprintf(ebuf, sizeof(ebuf), "%s \xe2\x80\x94 line %d: %s",
                            er.file.c_str(), er.line, er.message.c_str());
                    else if (!er.file.empty())
                        snprintf(ebuf, sizeof(ebuf), "%s: %s",
                            er.file.c_str(), er.message.c_str());
                    else
                        snprintf(ebuf, sizeof(ebuf), "%s", er.message.c_str());
                    kit::text_wrapped(kit::Text::Caption, ebuf, kit::color::danger);
                }
            }
            if (!sc_any_err) {
                kit::text(kit::Text::Caption, "No errors.", kit::color::text_2);
            }
            kit::gap(4.f);
        }

        // ── Position: transform keyframes (same props as every clip type) ─────
        if (kit::section("Position", true)) {
            kit::gap(4.f);
            kf_row("pos_x", "X", &clip.pos_x, -1.f, 2.f, "%.2f");
            kf_interp_bar();
            kf_row("pos_y", "Y", &clip.pos_y, -1.f, 2.f, "%.2f");
            kf_interp_bar();
            float size = (clip.scale_x + clip.scale_y) * 0.5f;
            if (kf_row("scale_x", "Size", &size, 0.f, 4.f, "%.2f", 1.f, "scale_y")) {
                clip.scale_x = size; clip.scale_y = size;
            }
            kf_interp_bar();
            kf_row("rotation", "Rotation", &clip.rotation, -180.f, 180.f, "%.1f\xc2\xb0");
            kf_interp_bar();
            kf_row("opacity", "Opacity", &clip.opacity, 0.f, 100.f, "%.0f%%", 100.f);
            kf_interp_bar();
        }

        if (kit::section("Fade", false)) {
            kit::gap(4.f);
            section_fade(state, clip.fade_in, clip.fade_out);
            kit::gap(4.f);
        }
    }
}

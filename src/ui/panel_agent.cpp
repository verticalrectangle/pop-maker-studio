// panel_agent.cpp — chat UI for the in-app agent. Rendering only: all loop
// state lives in agent_harness.cpp and is snapshotted per frame.
#include "panel_agent.h"
#include "../agent_harness.h"
#include "../globals.h"
#include "panel_media.h"
#include "kit/kit.h"
#include <imgui.h>
#include <imgui_internal.h>
#include <algorithm>
#include <cstring>
#include <string>
#include <vector>
#include <filesystem>


static char s_input[4096] = {};
static int  s_detail_row  = -1;   // row index with expanded detail, -1 = none
static size_t s_last_rows = 0;    // autoscroll when new rows arrive

// ── Drop staging tray ───────────────────────────────────────────────────────
// Files/folders dropped while the agent input is focused are added to the Bin
// and shown as removable chips above the input; on submit their exact paths are
// appended to the message so the agent never has to guess a path.
struct StagedDrop {
    std::string path;
    std::string kind;        // "video" | "image" | "audio" | "file" | "folder"
    bool        is_dir = false;
    int         dir_count = 0;  // media files added to the bin from a folder
};
static std::vector<StagedDrop> s_staged;
static bool  s_input_focused = false;  // was the input active last frame (drop routing)
static float s_drop_flash_t  = 0.f;    // seconds remaining on the just-dropped flash
static float s_input_zone_h  = 42.f;   // full input-zone height (input box + tray + padding)
static constexpr float kStageTrayH   = 64.f;  // chip-tray height (wraps + scrolls inside)
static constexpr int   kMaxInputRows = 6;     // input grows to this many rows, then scrolls

namespace fs = std::filesystem;

static void stage_drop(AppState& state, const std::string& p) {
    for (auto& s : s_staged) if (s.path == p) return;  // dedupe within the tray
    if (path_is_dir(p)) {
        auto files = dir_media_files(p);
        for (auto& f : files) bin_add(state, f);        // folder → its media into the bin
        s_staged.push_back({p, "folder", true, (int)files.size()});
    } else {
        bool media = is_media_path(p);
        if (media) bin_add(state, p);                    // non-media (scripts, etc.) stays out of the bin
        s_staged.push_back({p, media ? media_kind_label(kind_for_path(p)) : "file", false, 0});
    }
}

static std::string build_message_with_attachments(const char* text) {
    std::string body = text ? text : "";
    if (s_staged.empty()) return body;
    std::string block = "\n\n[Files just added to the project Bin — use these exact paths, do not guess:]\n";
    for (auto& s : s_staged) {
        if (s.is_dir)
            block += "- folder  " + s.path + "  (" + std::to_string(s.dir_count) +
                     " media files added to the Bin; call list_dir for the full listing)\n";
        else
            block += "- " + s.kind + "  " + s.path + "\n";
    }
    return body.empty() ? block.substr(2) : body + block;  // strip leading blank when no typed text
}

bool  agent_input_is_focused() { return s_input_focused; }
float agent_input_height()     { return s_input_zone_h; }

// Drop-target affordance strength (0..1): a gentle steady accent while the input
// is focused ("drops land here"), ramping bright on a brief flash right after a
// drop lands. GLFW gives no drag-hover event, so the steady focused accent — not
// a live drag-over highlight — is what signals the target.
float agent_drop_highlight() {
    float base  = s_input_focused ? 0.30f : 0.f;
    float flash = s_drop_flash_t > 0.f ? std::min(s_drop_flash_t / 0.6f, 1.f) : 0.f;
    return std::max(base, flash);
}

// ── Prompt history (Up/Down recalls past prompts, shell-style) ──────────────
static std::vector<std::string> s_history;
static int         s_hist_pos = -1;    // index into s_history, -1 = fresh line
static std::string s_draft;            // unsent text stashed while browsing
static bool        s_refocus  = false; // refocus the input next frame
static int         s_ctx_sel0 = 0;     // input selection captured at right-click
static int         s_ctx_sel1 = 0;     // (byte offsets into s_input)

// ── Log text selection (terminal-style drag + copy) ─────────────────────────
// Anchor/head are (row, byte offset into the row's display text). Display
// text is rebuilt every frame; offsets on a streaming row stay valid because
// its text only grows at the end.
struct VisLine { int row; int b0, b1; ImVec2 pos; };  // byte range + screen pos
static std::vector<VisLine>     s_vis;   // visual lines, rebuilt every frame
static std::vector<std::string> s_disp;  // display text per row, rebuilt every frame
static int  s_sel_ar = -1, s_sel_ao = 0; // anchor row / byte offset
static int  s_sel_hr = -1, s_sel_ho = 0; // head row / byte offset
static bool s_selecting = false;
static int  s_press_row = -1;            // row under the initial press, -1 = margin

static bool sel_has() {
    return s_sel_ar >= 0 && s_sel_hr >= 0 &&
           !(s_sel_ar == s_sel_hr && s_sel_ao == s_sel_ho);
}

static void sel_clear() {
    s_sel_ar = s_sel_hr = -1;
    s_selecting = false;
}

static void sel_norm(int& r0, int& o0, int& r1, int& o1) {
    r0 = s_sel_ar; o0 = s_sel_ao; r1 = s_sel_hr; o1 = s_sel_ho;
    if (r0 > r1 || (r0 == r1 && o0 > o1)) { std::swap(r0, r1); std::swap(o0, o1); }
}

static std::string sel_text() {
    if (s_disp.empty() || !sel_has()) return {};
    int r0, o0, r1, o1;
    sel_norm(r0, o0, r1, o1);
    r0 = std::clamp(r0, 0, (int)s_disp.size() - 1);
    r1 = std::clamp(r1, 0, (int)s_disp.size() - 1);
    std::string out;
    for (int r = r0; r <= r1; ++r) {
        const std::string& d = s_disp[(size_t)r];
        int a = (r == r0) ? std::clamp(o0, 0, (int)d.size()) : 0;
        int b = (r == r1) ? std::clamp(o1, 0, (int)d.size()) : (int)d.size();
        if (b > a) out.append(d, (size_t)a, (size_t)(b - a));
        if (r < r1) out += '\n';
    }
    return out;
}

// Map a mouse position to (row, byte offset) over this frame's visual lines.
// Returns true when the position fell exactly on a line band — used to tell a
// click on a row apart from a drag started in the margin.
static bool map_mouse(ImVec2 mp, float line_h, int* out_row, int* out_off) {
    int idx = -1;
    for (int i = 0; i < (int)s_vis.size(); ++i) {
        if (s_vis[(size_t)i].pos.y <= mp.y) idx = i;
        else break;
    }
    if (idx < 0) { *out_row = s_vis[0].row; *out_off = s_vis[0].b0; return false; }
    const VisLine& L = s_vis[(size_t)idx];
    if (mp.y >= L.pos.y + line_h) { *out_row = L.row; *out_off = L.b1; return false; }
    *out_row = L.row;
    const std::string& d = s_disp[(size_t)L.row];
    const char* base = d.c_str();
    const char* p    = base + L.b0;
    const char* end  = base + L.b1;
    float x = L.pos.x;
    int off = L.b1;
    while (p < end) {
        unsigned int c;
        int n = ImTextCharFromUtf8(&c, p, end);
        if (n <= 0) break;
        float w = ImGui::CalcTextSize(p, p + n).x;
        if (mp.x < x + w * 0.5f) { off = (int)(p - base); break; }
        x += w;
        p += n;
    }
    *out_off = off;
    return true;
}

// Draw one transcript row word-wrapped line by line. Replicates TextWrapped
// layout but records the byte range and screen position of every visual line
// so mouse selection can hit-test exact characters, and paints the selection
// highlight behind the selected byte ranges.
static void draw_row_wrapped(int row, const std::string& d, ImU32 col) {
    ImDrawList* dl     = ImGui::GetWindowDrawList();
    ImFont*     font   = ImGui::GetFont();
    const float fsize  = ImGui::GetFontSize();
    const float line_h = ImGui::GetTextLineHeight();
    const float wrap_w = std::max(ImGui::GetContentRegionAvail().x, 16.f);

    int r0 = 0, o0 = 0, r1 = 0, o1 = 0;
    const bool has = sel_has();
    if (has) sel_norm(r0, o0, r1, o1);

    ImGui::PushStyleColor(ImGuiCol_Text, col);
    // Zero spacing packs the lines at line_h intervals, like TextWrapped did.
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {0.f, 0.f});

    const char* base = d.c_str();
    const char* end  = base + d.size();
    const char* p    = base;
    for (;;) {
        const char* line_end = font->CalcWordWrapPosition(fsize, p, end, wrap_w);
        // line_end == p is legitimate for blank lines (cursor sits on '\n');
        // anything else would stall the loop, so force one codepoint.
        if (line_end == p && p < end && *p != '\n') {
            unsigned int c;
            int n = ImTextCharFromUtf8(&c, p, end);
            line_end = p + std::max(n, 1);
        }
        ImVec2 pos = ImGui::GetCursorScreenPos();
        s_vis.push_back({row, (int)(p - base), (int)(line_end - base), pos});

        if (has && row >= r0 && row <= r1) {
            int a = (row == r0) ? std::max((int)(p - base), o0) : (int)(p - base);
            int b = (row == r1) ? std::min((int)(line_end - base), o1)
                                : (int)(line_end - base);
            if (b > a) {
                float x0 = pos.x + ImGui::CalcTextSize(p, base + a).x;
                float x1 = pos.x + ImGui::CalcTextSize(p, base + b).x;
                dl->AddRectFilled({x0, pos.y}, {x1, pos.y + line_h},
                                  kit::fade(kit::color::accent, 0.35f));
            }
        }

        if (line_end > p) ImGui::TextUnformatted(p, line_end);
        else              ImGui::TextUnformatted("");  // keep blank-line height
        if (line_end >= end) break;
        p = ImTextCalcWordWrapNextLineStart(line_end, end);
        if (p >= end) break;
    }

    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
}

// Nothing said yet: what the agent is for, and a few things to start from.
static void empty_log(AppState& state) {
    using namespace kit;
    static constexpr const char* kIdeas[] = {"Cut my clips to the beat", "Put a title at the start",
                                             "Add lyrics to this song", "Make it look like an old film"};
    // Asking for the key starts a program: once, and again after Settings was open.
    static bool ready = false, stale = true;
    if (stale && !state.show_settings_modal) ready = agent_key_present();
    stale = state.show_settings_modal;
    const char* title = ready ? "Ask for an edit" : "Connect the agent";
    const char* hint  = ready ? "The agent changes the open project for you. Every step can be undone."
                              : "It edits the open project for you. It needs a key from a model provider.";
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    const float  gap_x = space::s;
    float need = 52.f + metric::row;
    gap(std::max(0.f, (avail.y - need) * 0.45f));
    auto line = [&](Text t, const char* s, ImU32 col) {
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.f, (avail.x - text_width(t, s)) * 0.5f));
        text(t, s, col);
    };
    line(Text::Strong, title, color::text);
    line(Text::Caption, hint, color::text_3);
    gap(space::s);
    const float left = ImGui::GetCursorPosX();
    if (!ready) {
        const float w = 140.f;
        ImGui::SetCursorPosX(left + (avail.x - w) * 0.5f);
        if (button("Open settings", {.kind = Kind::Primary, .width = w})) state.show_settings_modal = true;
        return;
    }
    // As many ideas as fit on one row.
    int   n = 0;
    float row = 0.f;
    for (const char* s : kIdeas) {
        float w = text_width(Text::Label, s) + 24.f;
        if (n && row + gap_x + w > avail.x) break;
        row += w + (n ? gap_x : 0.f);
        ++n;
    }
    ImGui::SetCursorPosX(left + std::max(0.f, (avail.x - row) * 0.5f));
    for (int i = 0; i < n; ++i) {
        if (i) ImGui::SameLine(0.f, gap_x);
        if (button(kIdeas[i], {.width = text_width(Text::Label, kIdeas[i]) + 24.f})) {
            snprintf(s_input, sizeof s_input, "%s", kIdeas[i]);
            s_refocus = true;
        }
    }
}

void draw_agent_log(AppState& state, float panel_w, float panel_h) {
    const kit::FontScope font(kit::Text::Body);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, kit::color::floor);
    // Padding must be pushed before BeginChild to apply to this child.
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {16.f, 8.f});
    ImGui::BeginChild("##agent_log", {panel_w, panel_h},
                      ImGuiChildFlags_AlwaysUseWindowPadding);
    ImGui::PopStyleVar();

    std::vector<AgentRow> rows = agent_rows_snapshot();
    s_vis.clear();
    s_disp.clear();
    s_disp.reserve(rows.size());
    bool mouse_in_detail = false;

    if (rows.empty() && !agent_running()) empty_log(state);
    constexpr float kGutter = 24.f;         // the icon that says who speaks
    ImGui::Indent(kGutter);

    for (int i = 0; i < (int)rows.size(); ++i) {
        const AgentRow& r = rows[i];
        ImU32 col = 0;
        kit::Icon icon = ico::check;
        std::string d;
        switch (r.role) {
            case AgentRole::User:
                col = kit::color::text;
                icon = ico::caret_right;
                d = r.text;
                break;
            case AgentRole::Assistant:
                col = kit::color::text;
                icon = ico::chat_teardrop_text;
                d = r.text;
                if (r.streaming) d += "\xe2\x96\x8d";  // ▍ caret
                break;
            case AgentRole::Tool:
                col = kit::color::text_2;
                d = r.text;
                break;
            case AgentRole::Error:
                col = kit::color::danger;
                icon = ico::warning;
                d = r.text;
                break;
            case AgentRole::Info:
                col = kit::color::text_3;
                icon = ico::clock;
                d = r.text;
                break;
            case AgentRole::Image:
                col = kit::color::text_2;
                icon = ico::image;
                d = "Looked at the picture";
                break;
        }
        s_disp.push_back(std::move(d));

        ImGui::PushID(i);
        if (r.role == AgentRole::User && i) kit::gap(kit::space::s);
        const ImVec2 at = ImGui::GetCursorScreenPos();
        kit::draw_icon(ImGui::GetWindowDrawList(), icon, {at.x - kGutter + 7.f, at.y + ImGui::GetTextLineHeight() * 0.5f}, 14.f,
                       r.role == AgentRole::Assistant || r.role == AgentRole::User ? kit::color::accent : col);
        draw_row_wrapped(i, s_disp[(size_t)i], col);
        if (!r.detail.empty() && s_detail_row == i) {
            ImGui::PushStyleColor(ImGuiCol_ChildBg, kit::color::raised);
            ImGui::BeginChild("##detail", {std::max(80.f, ImGui::GetContentRegionAvail().x), 140.f},
                              ImGuiChildFlags_AlwaysUseWindowPadding);
            const kit::FontScope small(kit::Text::Caption);
            ImGui::PushStyleColor(ImGuiCol_Text, kit::color::text_2);
            ImGui::TextWrapped("%s", r.detail.c_str());
            ImGui::PopStyleColor();
            ImGui::EndChild();
            ImGui::PopStyleColor();
            if (ImGui::IsItemHovered()) mouse_in_detail = true;
        }
        ImGui::PopID();
        kit::gap(2.f);
    }

    // "thinking" shimmer while waiting for the first token of a turn
    if (agent_running() && (rows.empty() || !rows.back().streaming)) {
        float t = (float)ImGui::GetTime();
        int a = (int)(120.f + 80.f * sinf(t * 5.f));
        ImGui::PushStyleColor(ImGuiCol_Text, kit::fade(kit::color::accent, (a) / 255.f));
        ImGui::TextUnformatted("Thinking");
        ImGui::PopStyleColor();
    }

    // ── Mouse selection: drag selects text, plain click toggles detail ──────
    {
        ImGuiIO& io = ImGui::GetIO();
        const float line_h = ImGui::GetTextLineHeight();
        const bool hovered = ImGui::IsWindowHovered();
        // Don't steal clicks that grabbed this child's scrollbar (handled in
        // BeginChild, so its ActiveId is already set by the time we run).
        ImGuiWindow* win = ImGui::GetCurrentWindow();
        const bool scrollbar_active =
            GImGui->ActiveId != 0 &&
            GImGui->ActiveId == ImGui::GetWindowScrollbarID(win, ImGuiAxis_Y);

        if (hovered && !mouse_in_detail && !scrollbar_active && !s_vis.empty() &&
            ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            bool exact = map_mouse(io.MousePos, line_h, &s_sel_ar, &s_sel_ao);
            s_sel_hr = s_sel_ar;
            s_sel_ho = s_sel_ao;
            s_selecting = true;
            s_press_row = exact ? s_sel_ar : -1;
        }
        if (s_selecting) {
            if (ImGui::IsMouseDown(ImGuiMouseButton_Left) && !s_vis.empty())
                map_mouse(io.MousePos, line_h, &s_sel_hr, &s_sel_ho);
            if (ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
                s_selecting = false;
                if (!sel_has()) {
                    sel_clear();
                    if (s_press_row >= 0 && s_press_row < (int)rows.size() &&
                        !rows[(size_t)s_press_row].detail.empty())
                        s_detail_row = (s_detail_row == s_press_row) ? -1
                                                                     : s_press_row;
                }
            }
        }

        // Right-click: context menu
        if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right))
            ImGui::OpenPopup("##agent_log_ctx");
        if (kit::menu_begin("##agent_log_ctx")) {
            ImGui::PushStyleColor(ImGuiCol_PopupBg, kit::color::overlay);
            if (kit::menu_item(ico::copy, "Copy", "Ctrl+C", sel_has())) {
                std::string t = sel_text();
                if (!t.empty()) ImGui::SetClipboardText(t.c_str());
                sel_clear();
            }
            if (kit::menu_item(ico::selection_all, "Select all", nullptr, !s_disp.empty())) {
                s_sel_ar = 0;
                s_sel_ao = 0;
                s_sel_hr = (int)s_disp.size() - 1;
                s_sel_ho = (int)s_disp.back().size();
            }
            if (kit::menu_item(ico::copy, "Copy all", nullptr, !s_disp.empty())) {
                std::string all;
                for (size_t k = 0; k < s_disp.size(); ++k) {
                    all += s_disp[k];
                    if (k + 1 < s_disp.size()) all += '\n';
                }
                ImGui::SetClipboardText(all.c_str());
            }
            ImGui::PopStyleColor();
            kit::menu_end();
        }

        // Ctrl+C / Ctrl+Shift+C copy the selection while hovering the log
        if (hovered && sel_has() && io.KeyCtrl &&
            ImGui::IsKeyPressed(ImGuiKey_C, false)) {
            std::string t = sel_text();
            if (!t.empty()) ImGui::SetClipboardText(t.c_str());
            sel_clear();
        }
    }

    if (!s_selecting &&
        (rows.size() != s_last_rows || (!rows.empty() && rows.back().streaming))) {
        ImGui::SetScrollHereY(1.f);
        s_last_rows = rows.size();
    }
    ImGui::Unindent(kGutter);
    ImGui::EndChild();
    ImGui::PopStyleColor();
}

// Up/Down cycles through past prompts; the in-progress line is stashed and
// restored when cycling back past the newest entry.
void agent_focus_input() { s_refocus = true; }   // caret into the input next draw

static int input_history_cb(ImGuiInputTextCallbackData* data) {
    if (data->EventFlag != ImGuiInputTextFlags_CallbackHistory) return 0;
    const int prev = s_hist_pos;
    if (data->EventKey == ImGuiKey_UpArrow) {
        if (s_history.empty()) return 0;
        if (s_hist_pos < 0) {
            s_draft.assign(data->Buf, (size_t)data->BufTextLen);
            s_hist_pos = (int)s_history.size() - 1;
        } else if (s_hist_pos > 0) {
            --s_hist_pos;
        }
    } else if (data->EventKey == ImGuiKey_DownArrow) {
        if (s_hist_pos < 0) return 0;
        if (++s_hist_pos >= (int)s_history.size()) s_hist_pos = -1;
    }
    if (prev != s_hist_pos) {
        const std::string& t = (s_hist_pos < 0) ? s_draft
                                                : s_history[(size_t)s_hist_pos];
        data->DeleteChars(0, data->BufTextLen);
        data->InsertChars(0, t.c_str(), t.c_str() + t.size());
    }
    return 0;
}

void draw_agent_input(AppState& state, float panel_w) {
    (void)panel_w;
    bool running = agent_running();
    const bool can_clear = !running && !s_disp.empty();
    const float send_w = 72.f, clear_w = can_clear ? 72.f : 0.f;
    const kit::FontScope font(kit::Text::Body);

    // ── Claim OS file drops while the input is focused ────────────────────────
    // Stage them into the Bin + the chip tray. The studio/terminal drop handlers
    // stand down when agent_input_is_focused() (see screen_studio), so we own it.
    if (s_drop_flash_t > 0.f) s_drop_flash_t -= ImGui::GetIO().DeltaTime;
    if (s_input_focused && !g_drop_batch.empty()) {
        for (auto& p : g_drop_batch) stage_drop(state, p);
        g_drop_batch.clear();
        g_dropped_file.clear();   // claimed — don't let it place a clip too
        s_refocus    = true;      // keep the caret in the input after a drop
        s_drop_flash_t = 0.6f;    // flash the border to confirm the drop landed
    }

    // ── Staging tray: removable chips for dropped files ───────────────────────
    // Chips wrap to new lines and the tray scrolls vertically, so a folder drop
    // of dozens of files never runs off the edge with no way to reach them.
    if (!s_staged.empty()) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, 0);
        ImGui::BeginChild("##stage_tray", ImVec2(0.f, kStageTrayH), false);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(7, 2));
        const float spacing = 4.f;
        const float avail   = ImGui::GetContentRegionAvail().x;
        const float pad2    = ImGui::GetStyle().FramePadding.x * 2.f + 2.f;
        float x = 0.f;
        int remove_idx = -1;
        for (int i = 0; i < (int)s_staged.size(); ++i) {
            const StagedDrop& s = s_staged[i];
            std::string name = fs::path(s.path).filename().string();
            if (name.size() > 18) name = name.substr(0, 17) + "…";
            std::string label = s.is_dir
                ? name + " (" + std::to_string(s.dir_count) + ")" : name;
            float cw = kit::text_width(kit::Text::Label, label) + pad2 + 22.f;   // icon
            if (x > 0.f && x + spacing + cw > avail) x = 0.f;      // wrap to next line
            if (x > 0.f) { ImGui::SameLine(0.f, spacing); x += spacing; }
            ImGui::PushID(i);
            bool remove = kit::button(label.c_str(), {.icon = s.is_dir ? ico::folder : s.kind == "video" ? ico::film_strip : s.kind == "image" ? ico::image : s.kind == "audio" ? ico::music_note : ico::file,
                                                       .height = kit::metric::row_small});
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("%s\nClick to leave it out", s.path.c_str());
            ImGui::PopID();
            x += cw;
            if (remove) remove_idx = i;
        }
        if (remove_idx >= 0) s_staged.erase(s_staged.begin() + remove_idx);
        ImGui::PopStyleVar();
        ImGui::EndChild();
        ImGui::PopStyleColor();
    }

    // Width leaves room for the buttons (6 px gaps).
    float input_w = ImGui::GetContentRegionAvail().x - send_w - clear_w - (can_clear ? 12.f : 6.f);
    // Size the box EXPLICITLY from the wrapped row count, NOT by filling the
    // remaining zone. A multiline's visible text area is its height minus its
    // frame padding, so "fill the remainder" left it a few px short of one line:
    // the editor then permanently auto-scrolled to the cursor, clipping the text
    // and jittering it up/down on every keystroke. input_h = rows*line + 2*pad
    // makes one line always fully fit; it grows to kMaxInputRows, then scrolls.
    const ImGuiStyle& st = ImGui::GetStyle();
    float line_h = ImGui::GetTextLineHeight();
    int rows;
    {
        // Trim trailing spaces/tabs for the measurement only (keep newlines) so a
        // trailing space doesn't bump the wrapped height by a phantom row.
        int n = (int)strlen(s_input);
        while (n > 0 && (s_input[n - 1] == ' ' || s_input[n - 1] == '\t')) --n;
        std::string meas(s_input, (size_t)n);
        if (meas.empty()) meas = " ";
        float wrap_w = input_w - st.FramePadding.x * 2.f;
        float th = ImGui::CalcTextSize(meas.c_str(), nullptr, false, wrap_w).y;
        rows = (int)(th / line_h + 0.5f);
        rows = rows < 1 ? 1 : (rows > kMaxInputRows ? kMaxInputRows : rows);
    }
    float input_h = rows * line_h + 2.f * st.FramePadding.y + 2.f;  // fits `rows` full lines
    // Zone height (read by agent_input_height next frame): the input box + the
    // chip tray reserved SEPARATELY + the child's window padding, so a staged
    // chip never shrinks the input below a full line.
    float tray_block = s_staged.empty() ? 0.f : (kStageTrayH + st.ItemSpacing.y);
    s_input_zone_h = 2.f * st.WindowPadding.y + tray_block + input_h;
    if (s_refocus) { ImGui::SetKeyboardFocusHere(); s_refocus = false; }
    // Multiline + word-wrap: long prompts wrap and the box grows up. Enter sends;
    // Shift+Enter / Ctrl+Enter insert a newline (CtrlEnterForNewLine).
    bool submit = ImGui::InputTextEx(
        "##agent_in", "Say what to change. Drop files here to use them.", s_input, sizeof(s_input), {input_w, input_h},
        (ImGuiInputTextFlags)ImGuiInputTextFlags_Multiline | ImGuiInputTextFlags_WordWrap | ImGuiInputTextFlags_EnterReturnsTrue |
        ImGuiInputTextFlags_CtrlEnterForNewLine | ImGuiInputTextFlags_CallbackHistory,
        input_history_cb);
    // The text widget's ID is GetID(label) in this (parent) scope — GetItemID()
    // after a multiline returns the wrapping group, so query it directly.
    const ImGuiID input_id = ImGui::GetID("##agent_in");
    // Whether the input owns keyboard focus this frame — drives drop routing
    // (read by agent_input_is_focused() next frame, and the studio drop guard).
    s_input_focused = ImGui::IsItemActive() || ImGui::IsItemFocused();

    // Right-click context menu. Selection/cursor must be captured at click
    // time: opening the popup moves focus and the live state goes stale.
    if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
        s_ctx_sel0 = s_ctx_sel1 = (int)strlen(s_input);
        if (ImGuiInputTextState* st = ImGui::GetInputTextState(input_id)) {
            if (st->HasSelection()) {
                s_ctx_sel0 = std::min(st->GetSelectionStart(), st->GetSelectionEnd());
                s_ctx_sel1 = std::max(st->GetSelectionStart(), st->GetSelectionEnd());
            } else {
                s_ctx_sel0 = s_ctx_sel1 = st->GetCursorPos();
            }
        }
        ImGui::OpenPopup("##agent_in_ctx");
    }
    if (kit::menu_begin("##agent_in_ctx")) {
        ImGui::PushStyleColor(ImGuiCol_PopupBg, kit::color::overlay);
        const int len = (int)strlen(s_input);
        int a = std::clamp(s_ctx_sel0, 0, len);
        int b = std::clamp(s_ctx_sel1, 0, len);
        if (a > b) std::swap(a, b);
        const bool has_sel = b > a;
        // Push the externally edited buffer into the (possibly still live)
        // widget state and park the cursor at 'cur'.
        auto apply = [&](int cur) {
            if (ImGuiInputTextState* st = ImGui::GetInputTextState(input_id)) {
                st->WantReloadUserBuf = true;
                st->ReloadSelectionStart = st->ReloadSelectionEnd = cur;
                s_refocus = true;
            }
        };
        if (kit::menu_item(ico::scissors, "Cut", "Ctrl+X", has_sel)) {
            std::string sub(s_input + a, (size_t)(b - a));
            ImGui::SetClipboardText(sub.c_str());
            memmove(s_input + a, s_input + b, (size_t)(len - b) + 1);
            apply(a);
        }
        if (kit::menu_item(ico::copy, "Copy", "Ctrl+C", has_sel)) {
            std::string sub(s_input + a, (size_t)(b - a));
            ImGui::SetClipboardText(sub.c_str());
        }
        const char* cb = ImGui::GetClipboardText();
        if (kit::menu_item(ico::clipboard, "Paste", "Ctrl+V", cb && *cb)) {
            std::string out(s_input, (size_t)a);
            out += cb;
            out.append(s_input + b);
            // Multi-line input: keep newlines, just drop carriage returns.
            out.erase(std::remove(out.begin(), out.end(), '\r'), out.end());
            if (out.size() >= sizeof(s_input)) out.resize(sizeof(s_input) - 1);
            memcpy(s_input, out.c_str(), out.size() + 1);
            apply(std::min(a + (int)strlen(cb), (int)out.size()));
        }
        kit::menu_line();
        if (kit::menu_item(ico::selection_all, "Select all", nullptr, len > 0)) {
            if (ImGuiInputTextState* st = ImGui::GetInputTextState(input_id)) {
                st->ReloadUserBufAndSelectAll();
                s_refocus = true;
            }
        }
        ImGui::PopStyleColor();
        kit::menu_end();
    }

    ImGui::SameLine(0.f, 6.f);
    if (running) {
        if (kit::button("Stop", {.width = send_w})) agent_stop();
    } else {
        if (kit::button("Send", {.kind = kit::Kind::Primary, .width = send_w, .disabled = !s_input[0] && s_staged.empty()})) submit = true;
    }
    if (can_clear) ImGui::SameLine(0.f, 6.f);
    if (can_clear && kit::button("Clear", {.width = clear_w})) {
        agent_clear();
        s_detail_row = -1;
        s_last_rows  = 0;
        sel_clear();
    }
    // Submit when there's typed text OR staged drops (a bare drop + Enter sends
    // just the attachment references).
    if (submit && !running && (s_input[0] || !s_staged.empty())) {
        if (s_input[0] && (s_history.empty() || s_history.back() != s_input))
            s_history.emplace_back(s_input);
        s_hist_pos = -1;
        s_draft.clear();
        agent_send(build_message_with_attachments(s_input));
        s_input[0] = '\0';
        s_staged.clear();
        s_refocus = true;
    }
}

// Text clips, and the line editor for lyrics and subtitles.
#include "inspector.h"
#include "panel_clip.h"
#include "text_styles.h"
#include "../history.h"
#include "../transcribe.h"
#include <imgui_internal.h>
#include <algorithm>
#include <cstring>
#include <filesystem>

using namespace kit;

char s_edit_buf[512] = {};
bool s_edit_focus_next = false;

static void edit_buffer(const std::string& text) { snprintf(s_edit_buf, sizeof s_edit_buf, "%s", text.c_str()); }

// ── The look of text ─────────────────────────────────────────────────────────

// Font menu with every name set in its own face.
static bool font_row(Rows& r) {
    const auto fonts = text_fonts();
    size_t cur = 0;
    for (size_t i = 0; i < fonts.size(); ++i) if (r.c.sub_font == fonts[i].id) cur = i;
    prop_label("Font");
    bool changed = false;
    if (begin_select("##font", fonts[cur].name)) {
        const char* group = nullptr;
        for (size_t i = 0; i < fonts.size(); ++i) {
            if (!group || std::strcmp(group, fonts[i].group)) { group = fonts[i].group; group_label(group); }
            ImGui::PushID((int)i);
            const float w = std::max(ImGui::GetContentRegionAvail().x, 220.f);
            const bool hit = ImGui::InvisibleButton("##row", {w, 32.f});
            const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
            ImDrawList* dl = ImGui::GetWindowDrawList();
            if (ImGui::IsItemHovered() || i == cur) dl->AddRectFilled(a, b, i == cur ? color::accent_soft : hex(0xFFFFFF, 0.08f), radius::m);
            dl->AddText(typo_font_get(fonts[i].id), 18.f, {a.x + 8.f, a.y + 6.f}, color::text, fonts[i].name);
            if (i == cur && ImGui::IsWindowAppearing()) ImGui::SetScrollHereY(0.5f);
            ImGui::PopID();
            if (hit && i != cur) { r.c.sub_font = fonts[i].id; changed = true; }
            if (hit) ImGui::CloseCurrentPopup();
        }
        end_select();
    }
    if (changed) history_push(r.s, "Edit Font");
    return changed;
}

static bool color_row(Rows& r) {
    Clip& c = r.c;
    static const float white[4] = {1.f, 1.f, 1.f, 1.f};
    float rgba[4];
    std::copy_n(c.sub_color_override ? c.sub_color : white, 4, rgba);
    ColorEvent e = color_field("Color", rgba, {.alpha = true, .def = white});
    if (e.changed) {
        std::copy_n(rgba, 4, c.sub_color);
        c.sub_color_override = !e.reset;
    }
    if (e.committed) history_push(r.s, e.reset ? "Reset Color" : "Edit Color");
    return e.changed;
}

static bool size_row(Rows& r) {
    // Stored as a part of the canvas height, 0 = the standard size.
    const float h = output_px_height(r.s);
    float v = r.c.font_size > 0.f ? r.c.font_size : 0.055f;
    if (!r.key("font_size", "Text size", &v, 0.01f * h, 0.5f * h, "%.0f px", h)) return false;
    r.c.font_size = v;
    return true;
}

static bool place_rows(Rows& r) {
    Clip& c = r.c;
    static constexpr float kSlotY[] = {0.85f, 0.5f, 0.12f};
    bool edited = false;
    int slot = c.sub_pos;                       // 3 = placed by hand, nothing lit
    prop_label("Place");
    if (segmented("##place", &slot, {{"Bottom"}, {"Middle"}, {"Top"}})) {
        c.sub_pos = slot;
        c.sub_pos_y = kSlotY[slot];
        c.ktracks.erase("sub_pos_y");
        history_push(r.s, "Edit Place");
        edited = true;
    }
    edited |= r.key_pct("sub_pos_x", "X", &c.sub_pos_x);
    if (r.key_pct("sub_pos_y", "Y", &c.sub_pos_y)) { c.sub_pos = 3; edited = true; }
    return edited;
}

static bool letters_rows(Rows& r) {
    Clip& c = r.c;
    bool e = r.choice("Align", &c.sub_anchor_h, {{nullptr, ico::text_align_left, "Left"}, {nullptr, ico::text_align_center, "Center"}, {nullptr, ico::text_align_right, "Right"}});
    e |= r.choice("Case", &c.text_case, {{"As typed"}, {"AA"}, {"aa"}});
    e |= r.value_pct("Spacing", &c.tracking, -10.f, 50.f, "Space between letters");
    e |= r.key_pct("sub_wrap_w", "Line width", &c.sub_wrap_w, 10.f, 100.f);
    return e;
}

static bool blend_rows(Rows& r) {
    Clip& c = r.c;
    static constexpr const char* kBlends[] = {"None", "Down", "Across", "Every color in turn"};
    bool e = r.pick("Blend", &c.grad_mode, kBlends);
    if (c.grad_mode == 1 || c.grad_mode == 2) {
        e |= r.color("Second color", c.grad_col2, true);
        float* slots[] = {c.sub_color, c.grad_col2};
        static constexpr const char* kSlots[] = {"First", "Second"};
        if (palette_button("text_palette", slots, kSlots)) { c.sub_color_override = true; history_push(r.s, "Text palette"); e = true; }
    }
    return e;
}

static bool motion_rows(Rows& r) {
    Clip& c = r.c;
    const auto motions = text_motions();
    static const std::vector<const char*> names = [&] {
        std::vector<const char*> v;
        for (auto& m : motions) v.push_back(m.name);
        return v;
    }();
    int m = 0;
    for (size_t i = 0; i < motions.size(); ++i) if (motions[i].style == c.clip_style) m = (int)i;
    bool e = false;
    if (r.pick("Motion", &m, names)) {
        c.clip_style = motions[(size_t)m].style;
        history_amend(r.s, "Edit Motion");
        e = true;
    }
    if (c.clip_style == AnimStyle::None || c.clip_style == AnimStyle::Block) return e;
    e |= r.choice("Moves", &c.anim_unit, {{"All"}, {"Words", 0, "One word after the other"}, {"Letters", 0, "One letter after the other"}});
    if (c.anim_unit) e |= r.value("Delay", &c.anim_stagger, 0.01f, 0.5f, "%.2f s", 1.f, "Time between one and the next");
    return e;
}

// Everything about how text looks. `everyday` rows first, the rest folded.
static bool look_rows(Rows& r) {
    bool e = font_row(r);
    e |= color_row(r);
    e |= size_row(r);
    e |= place_rows(r);
    e |= r.key("rotation", "Rotation", &r.c.rotation, -180.f, 180.f, "%.1f°");
    e |= r.key_pct("opacity", "Opacity", &r.c.opacity);
    gap(space::xs);
    if (section("Letters", false)) e |= letters_rows(r);
    if (section("Color blend", false)) e |= blend_rows(r);
    if (section("Motion", false)) e |= motion_rows(r);
    e |= section_text_style(r);
    return e;
}

void inspect_text(Rows& r) {
    Clip& c = r.c;
    static bool s_select_all = false;           // the sample words of a new title give way to typing
    if (s_edit_focus_next) { ImGui::SetKeyboardFocusHere(); s_edit_focus_next = false; s_select_all = c.text == "Your text"; }
    // Written through on every keystroke, so the canvas follows and the
    // buffer can always be refilled from the clip.
    if (ImGui::GetActiveID() != ImGui::GetID("##clip_text")) edit_buffer(c.text);
    const float w = ImGui::GetContentRegionAvail().x;
    if (input_multiline("##clip_text", s_edit_buf, sizeof s_edit_buf, {w, 56.f}, ImGuiInputTextFlags_WordWrap)) {
        c.text = s_edit_buf;
        std::replace(c.text.begin(), c.text.end(), '\n', ' ');     // lines break where they no longer fit
    }
    if (ImGui::IsItemDeactivatedAfterEdit()) history_push(r.s, "Edit text");
    if (ImGuiInputTextState* st = s_select_all ? ImGui::GetInputTextState(ImGui::GetID("##clip_text")) : nullptr) {
        st->SelectAll();
        s_select_all = false;
    }
    gap(space::xs);
    look_rows(r);
    section_fade(r);
}

// ── Lyric and subtitle lines ─────────────────────────────────────────────────

struct Line { int ti, ci; };

// Every line of the same song in time order: all lyrics of the project, or the
// subtitles made from the same file.
static std::vector<Line> lines_of(const AppState& s, const Clip& c) {
    std::vector<Line> v;
    for (int t = 0; t < (int)s.tracks.size(); ++t)
        for (int k = 0; k < (int)s.tracks[(size_t)t].clips.size(); ++k) {
            const Clip& o = s.tracks[(size_t)t].clips[(size_t)k];
            if (o.clip_type == c.clip_type && (c.clip_type == ClipType::Lyrics || c.source_id.empty() || o.source_id == c.source_id)) v.push_back({t, k});
        }
    std::sort(v.begin(), v.end(), [&](Line a, Line b) { return s.tracks[(size_t)a.ti].clips[(size_t)a.ci].start < s.tracks[(size_t)b.ti].clips[(size_t)b.ci].start; });
    return v;
}
static Clip& at(AppState& s, Line l) { return s.tracks[(size_t)l.ti].clips[(size_t)l.ci]; }

static void select_line(AppState& s, Line l) {
    s.selected_track = l.ti;
    s.selected_clip = l.ci;
    s.clip_selection.clear();
}

// New words for a line. Word timings survive when the word count is the same.
static void set_line_text(AppState& s, Clip& c, const std::string& text) {
    if (c.clip_type == ClipType::Lyrics && !c.words.empty()) {
        std::vector<std::string> words;
        for (size_t i = 0; i < text.size();) {
            while (i < text.size() && (unsigned char)text[i] <= ' ') ++i;
            size_t j = i;
            while (j < text.size() && (unsigned char)text[j] > ' ') ++j;
            if (j > i) words.push_back(text.substr(i, j - i));
            i = j;
        }
        if (words.size() == c.words.size())
            for (size_t i = 0; i < words.size(); ++i)
                if (words[i] != c.words[i].text) {
                    s.lyrics_edits[(int)(c.words[i].start * (float)s.fps)] = words[i];   // survives finding the lyrics again
                    c.words[i].text = words[i];
                }
    }
    c.text = text;
}

static void shift(Clip& c, float by) {
    by = std::max(by, -c.start);
    c.start += by;
    c.end += by;
}

static void line_list(AppState& s, const std::vector<Line>& lines, int sel) {
    static int s_last = -1;
    constexpr float row = 26.f;
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {0.f, 0.f});
    ImGui::BeginChild("##lines", {0.f, std::min(row * 8.f, row * (float)lines.size())});
    ImDrawList* dl = ImGui::GetWindowDrawList();
    for (int i = 0; i < (int)lines.size(); ++i) {
        const Clip& c = at(s, lines[(size_t)i]);
        if (i == sel && s_last != i) ImGui::SetScrollHereY(0.5f);
        ImGui::PushID(i);
        if (ImGui::InvisibleButton("##line", {ImGui::GetContentRegionAvail().x, row})) {
            select_line(s, lines[(size_t)i]);
            seek_to(s, c.start);
        }
        ImGui::PopID();
        if (!ImGui::IsItemVisible()) continue;
        const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
        if (i == sel || ImGui::IsItemHovered()) dl->AddRectFilled(a, b, i == sel ? color::accent_soft : color::hover, radius::s);
        draw_text(dl, Text::NumSmall, {a.x + 8.f, a.y}, {a.x + 56.f, b.y}, color::text_3, fmt_time(c.start));
        if (draw_text(dl, Text::Label, {a.x + 60.f, a.y}, {b.x - 8.f, b.y}, i == sel ? color::text : color::text_2, c.text)) tip(c.text.c_str());
    }
    s_last = sel;
    ImGui::EndChild();
    ImGui::PopStyleVar();
}

static void subtitle_timing(Rows& r) {
    Clip& c = r.c;
    AppState& s = r.s;
    float a = c.start, b = c.end;
    PropEvent ea = prop("Start", &a, {.min = 0.f, .max = c.end - 0.01f, .def = a, .fmt = "%.2f s"});
    if (ea.changed) c.start = a;
    PropEvent eb = prop("End", &b, {.min = c.start + 0.01f, .max = c.end + 60.f, .def = b, .fmt = "%.2f s"});
    if (eb.changed) c.end = b;
    if (ea.committed || eb.committed) history_push(s, "Subtitle timing");
    prop_label("Move (s)", "Moves the whole line, in seconds");
    static constexpr struct { const char* label; float by; } kSteps[] = {{"-0.1", -0.1f}, {"-0.01", -0.01f}, {"+0.01", 0.01f}, {"+0.1", 0.1f}};
    const float w = (ImGui::GetContentRegionAvail().x - 3.f * space::xs) / 4.f;
    for (auto& k : kSteps) {
        if (&k != kSteps) ImGui::SameLine(0.f, space::xs);
        if (chip(k.label, false, w)) { shift(c, k.by); history_push(s, "Move subtitle"); }
    }
}

void inspect_lines(Rows& r) {
    AppState& s = r.s;
    const bool lyrics = r.c.clip_type == ClipType::Lyrics;
    const std::vector<Line> lines = lines_of(s, r.c);
    int sel = -1;
    for (int i = 0; i < (int)lines.size(); ++i) if (lines[(size_t)i].ti == r.ti && lines[(size_t)i].ci == r.ci) sel = i;

    line_list(s, lines, sel);
    gap(space::xs);

    // The words of the selected line.
    if (s_edit_focus_next) { ImGui::SetKeyboardFocusHere(); s_edit_focus_next = false; }
    if (ImGui::GetActiveID() != ImGui::GetID("##line_text")) edit_buffer(r.c.text);
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
    input_text_hint("##line_text", "Words of this line", s_edit_buf, sizeof s_edit_buf);
    if (ImGui::IsItemDeactivatedAfterEdit() && r.c.text != s_edit_buf) {
        set_line_text(s, r.c, s_edit_buf);
        history_push(s, lyrics ? "Edit lyrics" : "Edit subtitle");
    }

    enum { None, Add, Delete } act = None;
    if (!lyrics) {
        subtitle_timing(r);
        if (button("Add line", {.icon = ico::plus})) act = Add;
        ImGui::SameLine(0.f, space::s);
        if (button("Delete line", {.kind = Kind::Ghost, .icon = ico::trash})) act = Delete;
    } else if (button("Lyric video styles", {.icon = ico::microphone_stage, .width = -1.f, .tip = "Animated styles for the whole song"})) {
        request_panel_view(PanelView::Typography);
    }

    char label[48];
    if (lines.size() == 1) snprintf(label, sizeof label, "Look###look");
    else snprintf(label, sizeof label, "Look of all %d lines###look", (int)lines.size());
    if (section(label, !lyrics)) {
        const uint64_t before = history_serial();
        bool edited = look_rows(r);
        if (section("Sung word", false)) {
            edited |= r.toggle("Highlight while sung", &r.c.karaoke, "Needs the word timings of the song");
            if (r.c.karaoke) {
                edited |= r.color("Highlight", r.c.karaoke_highlight_color, true);
                edited |= r.choice("Style", &r.c.karaoke_mode, {{"Color"}, {"Fill"}, {"Pop"}, {"Dot", 0, "A dot jumps from word to word"}});
            }
        }
        if (section("Fade", false)) { const Clip was = r.c; r.fades(); edited |= was.fade_in != r.c.fade_in || was.fade_out != r.c.fade_out; }
        const bool committed = history_serial() != before;
        if (edited || committed) for (Line l : lines) if (&at(s, l) != &r.c) text_look_copy(at(s, l), r.c);
        // The entry was recorded before the other lines followed.
        if (committed) history_amend(s, std::string(history_entries()[(size_t)history_pos()].action));
    }

    if (section("Find and replace", false)) {
        static std::string s_find, s_with;
        prop_label("Find");
        input_text("##find", &s_find);
        prop_label("Replace with");
        input_text("##with", &s_with);
        if (button("Replace in every line", {.width = -1.f, .disabled = s_find.empty()})) {
            int hits = 0;
            for (Line l : lines) {
                Clip& c = at(s, l);
                std::string t = c.text;
                for (size_t p = 0; (p = t.find(s_find, p)) != std::string::npos; p += s_with.size(), ++hits) t.replace(p, s_find.size(), s_with);
                if (t != c.text) set_line_text(s, c, t);
            }
            char m[64];
            snprintf(m, sizeof m, hits == 1 ? "Replaced it once" : "Replaced it %d times", hits);
            if (hits) history_push(s, "Find and replace");
            toast(hits ? Note::Ok : Note::Info, hits ? m : "No line contains that");
        }
    }
    if (!lyrics && section("Move every line", false)) {
        static float s_by = 0.f;
        prop("Move by", &s_by, {.min = -30.f, .max = 30.f, .fmt = "%.2f s", .tip = "For subtitles that are all too early or too late"});
        if (button("Move all lines", {.width = -1.f, .disabled = s_by == 0.f})) {
            for (Line l : lines) shift(at(s, l), s_by);
            history_push(s, "Move all subtitles");
        }
    }

    if (act == Add) {
        Clip n;
        n.clip_type = r.c.clip_type;
        n.source_id = r.c.source_id;
        text_look_copy(n, r.c);
        n.start = r.c.end;
        n.end = n.start + 2.f;
        auto& clips = s.tracks[(size_t)r.ti].clips;
        clips.insert(clips.begin() + r.ci + 1, std::move(n));       // r.c is gone
        select_line(s, {r.ti, r.ci + 1});
        s_edit_focus_next = true;
        history_push(s, "Add subtitle");
    } else if (act == Delete) {
        auto& clips = s.tracks[(size_t)r.ti].clips;
        clips.erase(clips.begin() + r.ci);
        const int next = sel > 0 ? sel - 1 : (int)lines.size() > 1 ? 1 : -1;
        if (next < 0) { s.selected_clip = -1; s.clip_selection.clear(); }
        else {
            Line l = lines[(size_t)next];
            if (l.ti == r.ti && l.ci > r.ci) --l.ci;
            select_line(s, l);
        }
        history_push(s, "Delete subtitle");
    }
}

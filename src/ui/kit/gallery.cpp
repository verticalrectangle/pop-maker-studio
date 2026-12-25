// `pop-maker-studio --gallery`: every component and state on one page, for
// judging changes to the kit by eye.
#include "kit_internal.h"
#include <cstdio>
#include <iterator>

namespace kit {

static void column(const char* title, float x, float w) {
    ImGui::SetCursorPos({x, 20.f});
    ImGui::BeginChild(title, {w, ImGui::GetIO().DisplaySize.y - 40.f});
    text(Text::Heading, title);
    gap(space::s);
}

static void swatches() {
    struct S { const char* name; ImU32 c; };
    static const S all[] = {
        {"floor", color::floor}, {"panel", color::panel}, {"raised", color::raised}, {"hover", color::hover}, {"active", color::active},
        {"text", color::text}, {"text_2", color::text_2}, {"text_3", color::text_3}, {"text_off", color::text_off}, {"accent", color::accent},
        {"ok", color::ok}, {"warn", color::warn}, {"danger", color::danger}, {"record", color::record}, {"key", color::key},
        {"video", color::clip_video}, {"image", color::clip_image}, {"audio", color::clip_audio}, {"text", color::clip_text}, {"lyrics", color::clip_lyrics},
        {"effect", color::clip_effect}, {"shape", color::clip_shape}, {"backdrop", color::clip_background}, {"record", color::clip_record},
    };
    Grid g(58.f, 6.f);
    for (int i = 0; i < (int)std::size(all); ++i) {
        ImGui::PushID(i);
        g.next();
        ImVec2 p = ImGui::GetCursorScreenPos();
        ImGui::Dummy({g.cell_w(), 44.f});
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(p, {p.x + g.cell_w(), p.y + 26.f}, all[i].c, radius::s);
        dl->AddRect(p, {p.x + g.cell_w(), p.y + 26.f}, color::line, radius::s);
        draw_text(dl, Text::Micro, {p.x, p.y + 27.f}, {p.x + g.cell_w(), p.y + 43.f}, color::text_3, all[i].name);
        ImGui::PopID();
    }
}

void gallery() {
    ImVec2 ds = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos({0.f, 0.f});
    ImGui::SetNextWindowSize(ds);
    ImGui::Begin("##gallery", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                       ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::GetWindowDrawList()->AddRectFilled({0, 0}, ds, color::panel);
    const float pad = 24.f, w = (ds.x - pad * 6.f) / 5.f;
    auto x = [&](int i) { return pad + (w + pad) * (float)i; };

    // ── Type and colour
    column("Type and color", x(0), w);
    text(Text::Display, "Display");
    text(Text::Title, "Title of a sheet");
    text(Text::Heading, "Panel heading");
    text(Text::Strong, "Strong body");
    text(Text::Body, "Body text for reading");
    text(Text::Label, "Label of a control", color::text_2);
    text(Text::Caption, "Caption, hint, metadata", color::text_3);
    text(Text::Micro, "Micro for the rail", color::text_3);
    text(Text::Num, "0123456789  00:12:08  -1.25", color::text);
    text(Text::Body, "日本語のテキスト  Ünïcödé");
    text(Text::Label, "A single line that is much too long for the space it was given is cut", color::text_2);
    text_wrapped(Text::Body, "Wrapped text keeps a comfortable line height and stays in its column.");
    gap(space::m);
    swatches();
    gap(space::m);
    group_label("Icons");
    static const Icon icons[] = {ico::film_strip, ico::music_notes, ico::text_t, ico::shapes, ico::gradient, ico::sparkle, ico::circles_three, ico::microphone,
                                 ico::scissors, ico::copy, ico::trash, ico::magnet_straight, ico::play, ico::pause, ico::skip_back, ico::skip_forward};
    for (float s : {14.f, 16.f, 20.f}) {
        for (Icon i : icons) { icon(i, s); ImGui::SameLine(0.f, 6.f); }
        ImGui::NewLine();
    }
    for (Icon i : icons) { icon(i, 20.f, color::text, true); ImGui::SameLine(0.f, 4.f); }
    ImGui::EndChild();

    // ── Buttons and choices
    column("Buttons and choices", x(1), w);
    static bool s_sheet = false;
    if (button("Export", {.kind = Kind::Primary, .icon = ico::export_, .tip = "Render the video", .shortcut = "Ctrl+E"})) s_sheet = true;
    ImGui::SameLine();
    button("Secondary");
    ImGui::SameLine();
    button("Ghost", {.kind = Kind::Ghost});
    ImGui::SameLine();
    button("Delete", {.kind = Kind::Danger, .icon = ico::trash});
    button("Export##off", {.kind = Kind::Primary, .disabled = true});
    ImGui::SameLine();
    button("Disabled", {.disabled = true});
    ImGui::SameLine();
    button("Working", {.busy = true});
    button("Large primary", {.kind = Kind::Primary, .width = -1.f, .height = metric::row_large});
    button("A label too long for its fixed width", {.width = 140.f});
    gap(space::s);
    group_label("Icon buttons");
    icon_button("a", ico::arrow_u_up_left, "Undo", {.shortcut = "Ctrl+Z"});
    ImGui::SameLine(0.f, 2.f);
    icon_button("b", ico::magnet_straight, "Snapping", {.selected = true});
    ImGui::SameLine(0.f, 2.f);
    icon_button("c", ico::eye_slash, "Hidden", {.disabled = true});
    ImGui::SameLine(0.f, 2.f);
    icon_button("d", ico::record, "Record", {.fill = true, .col = color::record});
    gap(space::s);
    static int seg = 1, tab = 0, seg3 = 0, sel = 1;
    segmented("ws", &seg, {{"Edit", ico::film_strip}, {"Makeup", ico::eye_closed}});
    segmented("sh", &seg3, {{"Any"}, {nullptr, ico::monitor, "Landscape"}, {nullptr, ico::device_mobile, "Portrait"}, {nullptr, ico::square, "Square", true}});
    static const char* const tab_names[] = {"Video", "Style", "Effects", "History"};
    tabs("tabs", &tab, tab_names);
    gap(space::s);
    static int c = 0;
    const char* chips[] = {"All", "Beauty", "Glitch", "Film"};
    for (int i = 0; i < 4; ++i) { if (i) ImGui::SameLine(0.f, 4.f); if (chip(chips[i], c == i)) c = i; }
    static const char* const fonts_[] = {"Inter Black", "Space Mono", "A typeface with a very long family name indeed"};
    select("font", &sel, fonts_, -1.f);
    static bool a1 = true, a2 = false, t1 = true, t2 = false;
    checkbox("Follow the beat", &a1);
    checkbox("Off", &a2);
    toggle("Shadow", &t1);
    toggle("Glow", &t2);
    ImGui::BeginDisabled();
    toggle("Disabled", &t2);
    ImGui::EndDisabled();
    gap(space::s);
    if (button("Menu", {.icon = ico::list})) ImGui::OpenPopup("menu");
    if (menu_begin("menu")) {
        menu_item(ico::scissors, "Split at playhead", "S");
        menu_item(ico::copy, "Duplicate", "Ctrl+D");
        menu_item(ico::repeat, "Loop playback", nullptr, true, true);
        if (submenu_begin(ico::layout, "View")) { menu_item(ico::rows, "Timeline"); menu_item(ico::sliders_horizontal, "Inspector"); submenu_end(); }
        menu_line();
        menu_item(ico::link_break, "Detach effects", nullptr, false);
        menu_item(ico::trash, "Delete", "Del", true, false, true);
        menu_end();
    }
    ImGui::SameLine();
    if (button("Toast")) toast(Note::Ok, "Saved as holiday_frame.png", "Show", [] {});
    ImGui::SameLine();
    if (button("Error toast")) toast(Note::Error, "Could not write the file");
    ImGui::EndChild();

    // ── Inspector
    column("Inspector", x(2), w);
    static float op = 1.f, px_ = 0.12f, sz = 1.f, rot = -12.f, sp = 1.f;
    static int fps = 30;
    if (section("Transform")) {
        prop("Opacity", &op, {.max = 100.f, .def = 1.f, .fmt = "%.0f%%", .scale = 100.f, .key = Key::Off});
        prop("Position", &px_, {.min = -1.f, .max = 1.f, .fmt = "%.2f", .key = Key::Animated});
        prop("Several", &sz, {.min = 0.1f, .max = 4.f, .def = 1.f, .mixed = true});
        prop("Size", &sz, {.min = 0.1f, .max = 4.f, .def = 1.f, .key = Key::On});
        prop("Rotation", &rot, {.min = -180.f, .max = 180.f, .fmt = "%.0f°"});
        prop("Speed", &sp, {.min = 0.1f, .max = 10.f, .def = 1.f, .fmt = "%.2f×", .log = true});
        prop("A property with a very long name", &op, {.id = "long"});
        prop_int("Frames", &fps, 1, 60, 30);
        gap(space::s);
    }
    static bool shadow = true;
    static float col[4] = {0.71f, 0.66f, 1.f, 0.8f}, col2[3] = {0.95f, 0.45f, 0.3f};
    if (section("Shadow", true, &shadow)) {
        color_field("Color", col, {.alpha = true, .key = Key::Off});
        color_field("Fill", col2);
        prop_label("Font");
        select("f2", &sel, fonts_);
        prop_label("Align");
        static int al = 0;
        segmented("al", &al, {{nullptr, ico::text_align_left, "Left"}, {nullptr, ico::text_align_center, "Center"}, {nullptr, ico::text_align_right, "Right"}});
        gap(space::s);
    }
    if (section("Drop-in controls")) {
        static float v = 0.4f, v2 = 3.f;
        ImGui::SetNextItemWidth(-1.f);
        slider("##bare", &v, 0.f, 1.f);
        slider("Labelled##s", &v, 0.f, 1.f);
        ImGui::SetNextItemWidth(72.f);
        slider("X##x", &v2, -20.f, 20.f, "%.0f");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(72.f);
        slider("Y##y", &v2, -20.f, 20.f, "%.0f");
        static float three[3][3] = {{1, .3f, .4f}, {.3f, .8f, .6f}, {.3f, .5f, 1.f}};
        for (int i = 0; i < 3; ++i) { ImGui::PushID(i); if (i) ImGui::SameLine(0.f, 6.f); color_swatch("c", three[i]); ImGui::PopID(); }
    }
    section("Closed section", false);
    ImGui::EndChild();

    // ── Entry, picker, messages
    column("Entry and messages", x(3), w);
    static std::string q, name = "My project";
    static char multi[128] = "Several lines\nof text";
    search("search", &q, "Search effects");
    ImGui::SetNextItemWidth(-1.f);
    input_text("##name", &name);
    ImGui::SetNextItemWidth(-1.f);
    input_text("##empty", &q, "Placeholder");
    input_multiline("##m", multi, sizeof multi, {-1.f, 64.f});
    gap(space::s);
    static float pick[4] = {0.35f, 0.62f, 0.9f, 1.f};
    color_picker("picker", pick, true, std::min(w, 240.f));
    gap(space::m);
    notice(Note::Info, "Select a video clip with a person in it.");
    notice(Note::Ok, "Connected.");
    notice(Note::Warn, "The source file is only 720p.");
    notice(Note::Error, "The render stopped: the disk is full.", "Try again");
    gap(space::m);
    ImVec2 p = ImGui::GetCursorScreenPos();
    progress(ImGui::GetWindowDrawList(), p, w, 0.62f);
    progress(ImGui::GetWindowDrawList(), {p.x, p.y + 14.f}, w, -1.f);
    spinner(ImGui::GetWindowDrawList(), {p.x + 12.f, p.y + 40.f}, 9.f);
    ImGui::EndChild();

    // ── Cards
    column("Cards and empty states", x(4), w);
    Grid g(108.f);
    struct K { const char* t; const char* s; const char* b; bool sel, off; ThumbState st; };
    static const K cards[] = {{"Selected", "Used 2×", "0:12", true, false, ThumbState::Missing}, {"13770946-uhd_2160_3840_24fps.mp4", "Not used", "0:24", false, false, ThumbState::Missing},
                              {"Loading", "", nullptr, false, false, ThumbState::Loading}, {"Disabled", "File missing", nullptr, false, true, ThumbState::Missing}};
    for (const K& k : cards) {
        g.next();
        Thumb t;
        t.state = k.st;
        card(k.t, {.w = g.cell_w(), .h = g.cell_w() * 0.68f + 42.f, .title = k.t, .subtitle = k.s, .badge = k.b, .placeholder = ico::film_strip,
                   .selected = k.sel, .addable = true, .disabled = k.off}, &t);
    }
    ImGui::BeginChild("##e", {w, 260.f});
    empty_state(ico::film_strip, "No media yet", "Drop files or a folder anywhere in the window.", "Import media");
    ImGui::EndChild();
    ImGui::EndChild();

    if (sheet_begin("##demo", "Export", &s_sheet, {.width = 440.f, .subtitle = "A sheet dims the app and closes with Esc."})) {
        prop_label("Format");
        segmented("fmt", &seg3, {{"MP4"}, {"GIF"}});
        sheet_footer(88.f + 8.f + 96.f);
        if (button("Cancel", {.kind = Kind::Ghost, .width = 88.f})) s_sheet = false;
        ImGui::SameLine();
        if (button("Render", {.kind = Kind::Primary, .width = 96.f})) s_sheet = false;
        sheet_end();
    }
    ImGui::End();
}

}  // namespace kit

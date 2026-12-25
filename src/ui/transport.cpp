#include "shell.h"
#include "commands.h"
#include "kit/kit.h"
#include "studio_shared.h"
#include "../history.h"
#include <cmath>
#include <cstdio>

using namespace kit;

static void timecode(char (&buf)[48], float t, float fps) {
    if (t < 0.f) t = 0.f;
    unsigned f = (unsigned)std::lround((double)t * fps), per = (unsigned)std::max(1L, std::lround(fps));
    unsigned s = f / per;
    if (s >= 3600) std::snprintf(buf, sizeof buf, "%u:%02u:%02u:%02u", s / 3600, s / 60 % 60, s % 60, f % per);
    else           std::snprintf(buf, sizeof buf, "%02u:%02u:%02u", s / 60, s % 60, f % per);
}

static void format_menu(AppState& state) {
    static const struct { OutputFormat f; const char* name; const char* ratio; Icon icon; } kinds[] = {
        {OutputFormat::Vertical, "Vertical", "9:16", ico::device_mobile},
        {OutputFormat::Horizontal, "Landscape", "16:9", ico::monitor},
        {OutputFormat::Square, "Square", "1:1", ico::square},
    };
    for (auto& k : kinds)
        if (menu_item(k.icon, k.name, k.ratio, true, state.format == k.f) && state.format != k.f) {
            state.format = k.f;
            history_push(state, std::string("Format: ") + k.name);
        }
    menu_line();
    for (int f : {24, 30, 60}) {
        char l[16];
        std::snprintf(l, sizeof l, "%d fps", f);
        if (menu_item(0, l, nullptr, true, state.fps == f)) state.fps = f;
    }
}

void transport_bar(AppState& state, ImVec2 min, ImVec2 max) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float w = max.x - min.x, cy = (min.y + max.y) * 0.5f, cx = snap_mid(min.x, max.x);
    auto at = [&](float x, float size) { ImGui::SetCursorScreenPos({x, cy - size * 0.5f}); };
    auto cmd = [&](const char* id, float x, float size = 32.f, Icon alt = 0) {
        const Command* c = command(id);
        at(x, size);
        if (icon_button(id, alt ? alt : c->icon, c->title, {.shortcut = command_keys(*c), .size = size, .icon_size = 18.f,
                        .selected = c->checked && c->checked(state), .disabled = !command_enabled(state, *c)}))
            c->run(state);
    };

    // Centre: the play button stays exactly under the middle of the picture.
    at(cx - 18.f, 36.f);
    if (ImGui::InvisibleButton("##play", {36.f, 36.f})) toggle_play(state);
    bool hov = ImGui::IsItemHovered();
    float h = anim(ImGui::GetItemID(), hov);
    dl->AddCircleFilled({cx, cy}, 17.f, mix(hex(0x2A2A30), hex(0x3A3A42), h), 40);
    draw_icon(dl, state.playing ? ico::pause : ico::play, {cx + (state.playing ? 0.f : 1.f), cy}, 18.f, color::text, true);
    tip(state.playing ? "Pause" : "Play", "Space");
    cmd("play.back", cx - 18.f - 6.f - 32.f);
    cmd("play.forward", cx + 18.f + 6.f);
    const bool wide = w > 520.f;
    if (wide) {
        cmd("play.start", cx - 18.f - 6.f - 66.f);
        cmd("play.end", cx + 18.f + 6.f + 34.f);
    }

    // Left: time.
    float fps = std::max(tl_fps(state), 1.f);
    char now[48], end[48];
    timecode(now, state.playhead, fps);
    timecode(end, state.duration, fps);
    float x = min.x + 14.f, tw = text_width(Text::Num, now);
    draw_text(dl, Text::Num, {x, min.y}, {x + tw + 1.f, max.y}, color::text, now);
    if (w > 420.f) {
        float ew = text_width(Text::Num, end);
        draw_text(dl, Text::Num, {x + tw + 8.f, min.y}, {x + tw + 9.f + ew, max.y}, color::text_3, end);
    }

    // Right: what the canvas shows.
    float r = max.x - 8.f;
    const char* ratio = state.format == OutputFormat::Vertical ? "9:16" : state.format == OutputFormat::Horizontal ? "16:9" : "1:1";
    float fw = text_width(Text::Label, ratio) + 30.f;
    r -= fw;
    at(r, 28.f);
    if (button("##format", {.kind = Kind::Ghost, .width = fw})) ImGui::OpenPopup("format");
    tip("Format and frame rate");
    draw_text(dl, Text::Label, {r + 8.f, min.y}, {r + fw - 18.f, max.y}, color::text_2, ratio);
    draw_icon(dl, ico::caret_down, {r + fw - 12.f, cy}, 11.f, color::text_3);
    if (menu_begin("format")) { format_menu(state); menu_end(); }
    if (w > 460.f) { r -= 34.f; cmd("view.snapshot", r); }
    if (w > 640.f) {
        if (state.format == OutputFormat::Vertical) { r -= 34.f; cmd("view.safe_zones", r); }
        r -= 34.f; cmd("view.meter", r);
    }
}

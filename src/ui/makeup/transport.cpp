// Under the picture: where it comes from, and its playback or the live phone.
#include "ui.h"
#include "../prefs.h"
#include <algorithm>
#include <cmath>
#include <ctime>

namespace studio {

using namespace kit;

static std::string clock_text(double t) {
    char b[24];
    snprintf(b, sizeof b, "%d:%04.1f", (int)(t / 60.0), std::fmod(t, 60.0));
    return b;
}

std::string capture_title(const makeup::CaptureInfo& c) {
    if (!c.recorded) return c.path.substr(c.path.rfind('/') + 1);
    const std::time_t t = (std::time_t)c.recorded, now = std::time(nullptr);
    std::tm a{}, b{};
    localtime_r(&t, &a);
    localtime_r(&now, &b);
    char buf[48];
    std::strftime(buf, sizeof buf, a.tm_year == b.tm_year && a.tm_yday == b.tm_yday ? "Today, %H:%M" : a.tm_year == b.tm_year ? "%-d %b, %H:%M" : "%-d %b %Y, %H:%M", &a);
    return buf;
}

static void source_menu(Session& s) {
    Ui& u = ui();
    if (s.link().state == makeup::LinkState::Connected) {
        if (menu_item(ico::device_mobile_camera, s.link().device.c_str(), nullptr, true, s.source() == Source::Live)) s.show_live();
    } else if (menu_item(ico::qr_code, "Link iPhone…")) {
        s.link_start();
        u.phone_sheet = true;
    }
    if (menu_item(ico::folder_open, "Open recording…")) open_capture_dialog(s);
    if (s.captures().empty()) return;
    menu_line();
    group_label("Recordings");
    ImGui::BeginChild("##list", {268.f, std::min(330.f, (float)s.captures().size() * 60.f)}, 0, ImGuiWindowFlags_NoBackground);
    std::string pick;
    for (const auto& c : s.captures()) {
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float w = ImGui::GetContentRegionAvail().x;
        ImGui::PushID(c.path.c_str());
        if (ImGui::InvisibleButton("##row", {w, 58.f})) pick = c.path;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const bool on = s.capture() && s.capture()->path() == c.path;
        const float h = anim(ImGui::GetItemID(), ImGui::IsItemHovered());
        if (h > 0.f || on) dl->AddRectFilled(p, {p.x + w, p.y + 58.f}, on ? color::accent_soft : fade(color::hover, h), radius::m);
        const Texture t = u.capture_pictures.get(c.path);
        const ImVec2 a{p.x + 5.f, p.y + 5.f}, b{p.x + 43.f, p.y + 53.f};
        if (t.id) {
            const float have = (float)t.w / (float)t.h, want = 38.f / 48.f, k = std::min(1.f, want / have), v = std::min(1.f, have / want);
            dl->AddImageRounded((ImTextureID)t.id, a, b, {(1.f - k) * 0.5f, (1.f - v) * 0.5f}, {(1.f + k) * 0.5f, (1.f + v) * 0.5f}, IM_COL32_WHITE, radius::s);
        } else dl->AddRectFilled(a, b, color::active, radius::s);
        draw_text(dl, Text::Label, {p.x + 54.f, p.y + 10.f}, {p.x + w - 6.f, p.y + 30.f}, on ? color::accent : color::text, capture_title(c));
        char sub[48];
        snprintf(sub, sizeof sub, "%d:%02d, %d pictures", (int)c.seconds / 60, (int)c.seconds % 60, c.frames);
        draw_text(dl, Text::Caption, {p.x + 54.f, p.y + 29.f}, {p.x + w - 6.f, p.y + 47.f}, color::text_3, sub);
        ImGui::PopID();
    }
    ImGui::EndChild();
    if (!pick.empty()) { s.open_capture(pick); ImGui::CloseCurrentPopup(); }
}

static void source_button(Session& s, float w) {
    const bool live = s.source() == Source::Live;
    std::string label = live ? (s.link().device.empty() ? "Phone" : s.link().device) : "Recording";
    if (s.capture()) {
        const auto& all = s.captures();
        const auto it = std::find_if(all.begin(), all.end(), [&](const auto& c) { return c.path == s.capture()->path(); });
        label = it != all.end() ? capture_title(*it) : s.capture()->path().substr(s.capture()->path().rfind('/') + 1);
    }
    if (button((label + "##source").c_str(), {.icon = live ? ico::device_mobile_camera : ico::film_strip, .width = w, .tip = "Choose what the makeup is shown on"})) {
        s.refresh_captures();
        ImGui::OpenPopup("source");
    }
    const ImVec2 at{ImGui::GetItemRectMin().x, ImGui::GetItemRectMin().y - 6.f};
    ImGui::SetNextWindowPos(at, ImGuiCond_Always, {0.f, 1.f});
    if (menu_begin("source")) { source_menu(s); menu_end(); }
}

static void scrubber(Session& s, ImVec2 a, float w) {
    const auto* c = s.capture();
    const auto& frames = c->frames();
    const int n = (int)frames.size();
    ImGui::SetCursorScreenPos({a.x, a.y - 14.f});
    ImGui::InvisibleButton("##scrub", {w, 28.f});
    const bool hot = ImGui::IsItemHovered() || ImGui::IsItemActive();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const double total = std::max(c->seconds(), 0.001);
    auto x_of = [&](double t) { return a.x + (float)(t / total) * w; };
    static bool s_was_playing = false;
    if (ImGui::IsItemActivated()) { s_was_playing = s.playing(); s.play(false); }
    if (ImGui::IsItemActive()) {
        const int i = c->frame_at(std::clamp((ImGui::GetIO().MousePos.x - a.x) / w, 0.f, 1.f) * total);
        if (i != s.position()) s.seek(i);
    }
    if (ImGui::IsItemDeactivated() && s_was_playing) s.play(true);

    const float now = x_of(frames[(size_t)std::clamp(s.position(), 0, n - 1)].t), th = 4.f;
    dl->AddRectFilled({a.x, a.y - th * 0.5f}, {a.x + w, a.y + th * 0.5f}, color::active, 2.f);
    dl->AddRectFilled({a.x, a.y - th * 0.5f}, {now, a.y + th * 0.5f}, color::text_2, 2.f);
    // Guided recordings change what she was asked to do: a gap at each step.
    std::string under;
    const auto& steps = c->conditions();
    if (steps.size() > 1)
        for (const auto& k : steps) {
            const float x = x_of(frames[(size_t)k.first].t);
            if (k.first > 0) dl->AddRectFilled({x - 1.5f, a.y - 5.f}, {x + 0.5f, a.y + 5.f}, color::text_3);
            const float x1 = k.last + 1 < n ? x_of(frames[(size_t)k.last + 1].t) : a.x + w;
            if (hot && ImGui::GetIO().MousePos.x >= x && ImGui::GetIO().MousePos.x < x1) under = sentence(k.name);
        }
    dl->AddCircleFilled({now, a.y}, hot ? 7.f : 5.5f, color::text, 24);
    if (hot && !under.empty()) ImGui::SetTooltip("%s", under.c_str());
}

void transport_panel(Session& s, ImVec2 size) {
    const ImVec2 o = ImGui::GetWindowPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float cy = o.y + size.y * 0.5f;
    if (s.source() == Source::None) return;
    const float sw = size.x < 660.f ? 132.f : 176.f;
    ImGui::SetCursorScreenPos({o.x + 10.f, cy - 14.f});
    source_button(s, sw);
    float x = o.x + 10.f + sw + 10.f;
    auto place = [&](float w) { ImGui::SetCursorScreenPos({x, cy - 14.f}); x += w; };

    if (s.source() == Source::Live) {
        const auto& l = s.link();
        place(30.f);
        if (icon_button("##freeze", s.frozen() ? ico::play : ico::pause, s.frozen() ? "Go on" : "Hold this picture", {.shortcut = "Space", .fill = true, .disabled = s.link_lost()}))
            s.freeze(!s.frozen());
        const bool rec = !l.recording.empty();
        place(30.f);
        if (icon_button("##record", rec ? ico::stop : ico::record, rec ? "Stop recording" : "Record the phone's picture", {.fill = true, .disabled = s.link_lost(), .col = color::record}))
            s.record(!rec);
        x += 8.f;
        if (rec) {
            char t[40];
            snprintf(t, sizeof t, "Recording, %d pictures", l.recorded);
            draw_text(dl, Text::Num, {x, o.y}, {o.x + size.x - 12.f, o.y + size.y}, color::text, t);
        } else if (s.link_lost()) {
            draw_text(dl, Text::Label, {x, o.y}, {o.x + size.x - 12.f, o.y + size.y}, color::text_3, "Not connected");
        } else {
            dl->AddCircleFilled({x + 4.f, cy}, 4.f, s.frozen() ? color::text_3 : color::ok, 16);
            char t[64];
            snprintf(t, sizeof t, "%s   %.0f pictures a second   %.0f ms behind", s.frozen() ? "Held" : "Live", l.fps, l.latency_ms);
            draw_text(dl, Text::Num, {x + 16.f, o.y}, {o.x + size.x - 12.f, o.y + size.y}, color::text_2, t);
        }
        return;
    }
    if (!s.capture() || s.capture()->frames().empty()) return;
    place(28.f);
    if (icon_button("##prev", ico::caret_left, "Previous picture", {.shortcut = ","})) s.step(-1);
    place(32.f);
    if (icon_button("##play", s.playing() ? ico::pause : ico::play, s.playing() ? "Pause" : "Play", {.shortcut = "Space", .fill = true})) s.play(!s.playing());
    place(30.f);
    if (icon_button("##next", ico::caret_right, "Next picture", {.shortcut = "."})) s.step(1);
    const float end = o.x + size.x - 10.f;
    const auto& frames = s.capture()->frames();
    const std::string time = clock_text(frames[(size_t)std::clamp(s.position(), 0, (int)frames.size() - 1)].t), total = " / " + clock_text(s.capture()->seconds());
    const float tw = text_width(Text::Num, "0:00.0 / 0:00.0") + 10.f;
    ImGui::SetCursorScreenPos({end - 28.f, cy - 14.f});
    if (icon_button("##loop", ico::repeat, prefs().makeup_loop ? "Repeats" : "Plays once", {.selected = prefs().makeup_loop})) prefs().makeup_loop = !prefs().makeup_loop;
    const float tx = end - 36.f - tw;
    draw_text(dl, Text::Num, {tx, o.y}, {tx + tw, o.y + size.y}, color::text, time);
    draw_text(dl, Text::Num, {tx + text_width(Text::Num, time), o.y}, {tx + tw, o.y + size.y}, color::text_3, total);
    x += 12.f;
    if (tx - 14.f - x > 40.f) scrubber(s, {x, cy}, tx - 14.f - x);
}

}  // namespace studio

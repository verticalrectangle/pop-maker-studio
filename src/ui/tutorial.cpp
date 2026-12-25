#include "tutorial.h"
#include "kit/kit.h"
#include "../bg_remove.h"

using namespace kit;

static bool any_clip(const AppState& s, bool (*match)(const Clip&)) {
    for (auto& t : s.tracks) for (auto& c : t.clips) if (match(c)) return true;
    return false;
}

void tutorial_draw(AppState& state) {
    struct Step { const char *title, *body; bool (*done)(const AppState&); };
    static const Step steps[] = {
        {"Add footage", "Drag a video from your files onto the timeline. It lands on its own track.",
         [](const AppState& s) { return any_clip(s, [](const Clip& c) { return clip_is_videolike_type(c.clip_type); }); }},
        {"Trim it", "Drag the ends of a clip to trim. Press S to split at the playhead.", nullptr},
        {"Find the beat", "Right-click a song in the timeline and detect its beats. Clips then snap to the marks.",
         [](const AppState& s) { return !s.beats.empty(); }},
        {"Cut out the person", "Select a video clip and press Remove background in the inspector.",
         [](const AppState& s) { return any_clip(s, [](const Clip& c) { return c.bg_remove_status == BgRemoveStatus::Ready; }); }},
        {"Export", "Press Export at the top right, pick a format and render.", nullptr},
    };
    constexpr int n = IM_COUNTOF(steps);
    if (!state.show_tutorial || state.tutorial_step >= n) return;
    const Step& st = steps[state.tutorial_step];
    if (st.done && st.done(state) && ++state.tutorial_step >= n) return;
    const Step& cur = steps[state.tutorial_step];

    ImVec2 ds = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos({ds.x - 316.f, metric::topbar + 16.f});
    ImGui::SetNextWindowSize({300.f, 0.f});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.f, 14.f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, radius::l);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, hex(0x1F1F24));
    ImGui::Begin("##tutorial", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                        ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos();
    for (int i = 0; i < n; ++i)
        dl->AddRectFilled({p.x + (float)i * 22.f, p.y + 4.f}, {p.x + (float)i * 22.f + 18.f, p.y + 7.f},
                          i <= state.tutorial_step ? color::accent : color::active, 1.5f);
    ImGui::Dummy({1.f, 10.f});
    text(Text::Strong, cur.title);
    text_wrapped(Text::Body, cur.body);
    gap(space::s);
    const bool last = state.tutorial_step == n - 1;
    if (button("Close", {.kind = Kind::Ghost})) state.show_tutorial = false;
    ImGui::SameLine();
    float w = 84.f;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - w);
    if (button(last ? "Done" : "Next", {.kind = Kind::Primary, .width = w})) {
        if (last) state.show_tutorial = false;
        else ++state.tutorial_step;
    }
    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(3);
}

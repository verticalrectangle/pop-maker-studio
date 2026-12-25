#include "screens.h"
#include "app.h"
#include "kit/kit.h"

// The name, briefly, over the home screen that is already loading behind it.
void ui_splash(AppState& state) {
    using namespace kit;
    ImVec2 ds = ImGui::GetIO().DisplaySize;
    float a = state.splash_timer < 0.18f ? state.splash_timer / 0.18f : 1.f;
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    dl->AddRectFilled({0.f, 0.f}, ds, fade(color::floor, a));
    const float cy = ds.y * 0.46f, w = text_width(Text::Display, "Pop Maker Studio");
    const float x = snap((ds.x - w - 36.f) * 0.5f);
    dl->AddRect({x, cy - 17.f}, {x + 18.f, cy + 17.f}, fade(color::text, a), 2.f, 0, 3.f);
    draw_text(dl, Text::Display, {x + 36.f, cy - 24.f}, {x + 40.f + w, cy + 24.f}, fade(color::text, a), "Pop Maker Studio");
    if (ImGui::IsMouseClicked(0)) state.splash_timer = 0.f;
}

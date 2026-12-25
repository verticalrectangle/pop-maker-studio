#include "screens.h"
#include "kit/kit.h"
#include "prefs.h"
#include "../app.h"
#include "../paths.h"
#include <filesystem>

namespace fs = std::filesystem;
using namespace kit;

const std::vector<ModelStatus>& optional_models() {
    static double s_checked = -10.0;
    static std::vector<ModelStatus> v = {
        {"Lyrics from a song", "ggml-large-v3-turbo-q5_0.bin", false},
        {"Vocal separation", "Kim_Vocal_2.onnx", false},
        {"Background removal", "rvm_mobilenetv3_fp32.onnx", false},
        {"Voice conversion", "hubert.onnx", false},
    };
    double now = ImGui::GetTime();
    if (now - s_checked > 2.0) {
        s_checked = now;
        std::error_code ec;
        for (ModelStatus& m : v) m.installed = fs::exists(fs::path(app_models_dir()) / m.file, ec);
    }
    return v;
}

bool speech_ready() {
    const auto& m = optional_models();
    return m[0].installed && m[1].installed;
}

// Shown once. The app works without any of these, so it never blocks a launch.
void ui_setup(AppState& state) {
    const auto& models = optional_models();
    bool missing = false;
    for (auto& m : models) missing |= !m.installed;
    if (!missing || prefs().setup_seen) { state.models_skipped = true; return; }

    ImVec2 ds = ImGui::GetIO().DisplaySize;
    const float w = 460.f, h = 330.f;
    ImGui::SetCursorPos({snap((ds.x - w) * 0.5f), snap((ds.y - h) * 0.45f)});
    ImGui::PushStyleColor(ImGuiCol_ChildBg, color::panel);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 12.f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(28.f, 24.f));
    ImGui::BeginChild("##setup", {w, h}, ImGuiChildFlags_AlwaysUseWindowPadding);
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
    text(Text::Title, "Ready to edit");
    text_wrapped(Text::Body, "These features need extra files that are not installed. Everything else works now, and you can add them later in Settings.");
    gap(space::m);
    for (const ModelStatus& m : models) {
        ImVec2 p = ImGui::GetCursorScreenPos();
        float iw = ImGui::GetContentRegionAvail().x;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        draw_icon(dl, m.installed ? ico::check_circle : ico::circle_dashed, {p.x + 9.f, p.y + 14.f}, 18.f, m.installed ? color::ok : color::text_3, m.installed);
        draw_text(dl, Text::Label, {p.x + 28.f, p.y}, {p.x + iw, p.y + 28.f}, color::text, m.feature);
        draw_text(dl, Text::Caption, {p.x + 180.f, p.y}, {p.x + iw, p.y + 28.f}, color::text_3, m.installed ? "Installed" : "Not installed", Align::Right);
        gap(30.f);
    }
    gap(space::m);
    ImGui::SetCursorPos({w - 28.f - 120.f, h - 24.f - metric::row_large});
    if (button("Continue", {.kind = Kind::Primary, .width = 120.f, .height = metric::row_large}) || ImGui::IsKeyPressed(ImGuiKey_Enter, false)) {
        prefs().setup_seen = true;
        state.models_skipped = true;
    }
    ImGui::EndChild();
}

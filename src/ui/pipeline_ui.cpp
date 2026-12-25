// pipeline_ui.cpp — status strips for the ML pipeline and transcript searches.
// The logic lives engine-side in src/pipeline_core.cpp; these draw its state.
#include "pipeline.h"
#include "kit/kit.h"
#include "../app.h"
#include "../transcribe.h"

static void strip(const char* id, const std::string& title, const std::string& detail, float progress, float w) {
    using namespace kit;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos();
    const float h = 32.f, cy = p.y + h * 0.5f;
    spinner(dl, {p.x + 20.f, cy}, 6.f, color::accent);
    float tw = text_width(Text::Label, title);
    draw_text(dl, Text::Label, {p.x + 36.f, p.y}, {p.x + 40.f + tw, p.y + h}, color::text, title);
    draw_text(dl, Text::Caption, {p.x + 48.f + tw, p.y}, {p.x + w - 260.f, p.y + h}, color::text_3, detail);
    kit::progress(dl, {p.x + w - 240.f, cy - 2.f}, 140.f, progress);
    ImGui::SetCursorScreenPos({p.x + w - 84.f, p.y + 4.f});
    ImGui::PushID(id);
    if (button("Cancel", {.kind = Kind::Ghost, .width = 72.f, .height = metric::row_small})) transcribe_cancel();
    ImGui::PopID();
    ImGui::SetCursorScreenPos({p.x, p.y + h});
}

bool pipeline_visible(const AppState& s) {
    return s.pipeline.stage != PipelineStage::Idle && s.pipeline.stage != PipelineStage::Done &&
           s.pipeline.stage != PipelineStage::Error;
}

void draw_pipeline_strip(AppState& state, float w) {
    if (!pipeline_visible(state)) return;
    float p = state.pipeline.progress;
    strip("pipeline", state.pipeline.message.empty() ? "Working" : state.pipeline.message, "", p > 0.001f ? p : -1.f, w);
}

void draw_search_strip(float w) {
    if (!transcribe_search_running()) return;
    SearchStatus s = transcribe_search_status();
    char range[64] = "";
    if (s.total_sec > 0.f) snprintf(range, sizeof range, "%.0f of %.0f s", s.current_sec, s.total_sec);
    strip("search", s.message.empty() ? "Searching the transcript" : s.message, range, s.progress, w);
}

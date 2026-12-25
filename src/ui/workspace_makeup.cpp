#include "workspace_makeup.h"
#include "kit/kit.h"
#include "shell.h"

void workspace_makeup(AppState&, ImVec2 pos, ImVec2 size) {
    ImGui::SetCursorScreenPos(pos);
    ImGui::BeginChild("##makeup_empty", size);
    if (kit::empty_state(ico::eye_closed, "Makeup", "Makeup effects are in the library for now, under Effects.", "Open effects"))
        shell_open_library(PanelView::LibFX);
    ImGui::EndChild();
}

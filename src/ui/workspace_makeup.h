#pragma once
#include "app.h"
#include <imgui.h>

// The Makeup workspace: full window below the top bar. `pos` and `size` are the
// area to draw in; the current ImGui window is a borderless child covering it.
// Opened by the top bar switch, Ctrl+2 or shell_show(Workspace::Makeup).
void workspace_makeup(AppState& state, ImVec2 pos, ImVec2 size);

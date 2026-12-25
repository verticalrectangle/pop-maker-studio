#pragma once
// The editor window: top bar, tool rail, library, canvas with transport,
// inspector, timeline and the agent/terminal dock. Panels fill the areas; the
// shell owns where they are, how big, and which one shows.
#include "app.h"
#include "studio_types.h"
#include <imgui.h>

// Full-window workspaces below the top bar. A workspace gets the whole area
// under the top bar and draws with the project's AppState; the top bar, menu,
// palette, sheets and toasts stay available around it.
enum class Workspace { Edit, Makeup };
void shell_show(Workspace w);
Workspace shell_workspace();

// Opens the library on a view (PanelView::LibBin … LibBFX) and makes it visible.
void shell_open_library(PanelView v);
// Shows the inspector on a view of the current selection.
void shell_inspect(PanelView v);

enum class Dock { None, Agent, Terminal };
void shell_toggle_dock(AppState& state, Dock d);

void shell_draw(AppState& state);

// Shared top bar pieces for screens outside the editor.
void shell_topbar_home(AppState& state);

// The transport under the canvas (transport.cpp).
void transport_bar(AppState& state, ImVec2 min, ImVec2 max);

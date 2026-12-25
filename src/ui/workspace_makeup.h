#pragma once
#include "app.h"
#include <imgui.h>

// The Makeup workspace: full window below the top bar. `pos` and `size` are the
// area to draw in; the current ImGui window is a borderless child covering it.
// Opened by the top bar switch, Ctrl+2 or shell_show(Workspace::Makeup).
void workspace_makeup(AppState& state, ImVec2 pos, ImVec2 size);

// Its parts of the top bar, where the editor has the project's: the look's name
// and save state between x0 and x1, and the actions left of `right`. The second
// returns the new right edge.
void workspace_makeup_title(float x0, float x1, float y);
float workspace_makeup_actions(float right, float cy);

void workspace_makeup_open(const std::string& look);   // switch to the workspace, wearing this look

void workspace_makeup_init();              // once, at startup
void workspace_makeup_shutdown();
bool workspace_makeup_busy();              // its picture is moving: keep drawing
// A file or folder dropped on the window while the workspace shows.
void workspace_makeup_drop(const std::string& path);

// Commands (commands.cpp)
bool makeup_can_undo();
bool makeup_can_redo();
void makeup_undo();
void makeup_redo();
void makeup_save(bool as_new);
void makeup_new();
void makeup_duplicate();
void makeup_play();
void makeup_step(int frames);
void makeup_compare();
void makeup_zoom(const char* part);        // "" = the whole picture
void makeup_phone();

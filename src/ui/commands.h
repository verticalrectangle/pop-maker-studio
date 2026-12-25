#pragma once
// Every action in the app, once. The menu, the shortcuts and the command
// palette are three views of this table, so a new action needs one entry.
#include "app.h"
#include "kit/icons.h"
#include <imgui.h>
#include <span>

struct Command {
    const char* id;                             // "clip.split"
    const char* title;                          // "Split at playhead"
    kit::Icon icon;
    void (*run)(AppState&);
    ImGuiKeyChord keys[2] = {};                 // first one is shown
    const char* words = "";                     // extra search terms
    bool (*enabled)(const AppState&) = nullptr; // null = always
    bool (*checked)(const AppState&) = nullptr; // null = not a toggle
};

std::span<const Command> commands();
const Command* command(const char* id);
bool command_enabled(const AppState& state, const Command& c);
const char* command_keys(const Command& c);     // "Ctrl+Shift+S", or nullptr
void command_run(AppState& state, const char* id);

void commands_shortcuts(AppState& state);       // reads the keyboard; call once per frame
void commands_menu(AppState& state);            // rows of the app menu, inside an open kit menu
bool command_item(AppState& state, const char* id, const char* label = nullptr);   // one menu row

#pragma once
// The library: everything that can be added to a project. The left panel shows
// it by group, the command palette searches it by name.
#include "app.h"
#include "kit/icons.h"
#include "studio_types.h"
#include <functional>
#include <string>
#include <vector>

// Draws the panel body for one library view (PanelView::Lib…).
void library_panel(AppState& state, PanelView view);

struct LibraryEntry {
    std::string name;
    const char* group;                          // "Effect", "Filter", "Backdrop"…
    const char* words;                          // extra search terms
    kit::Icon icon;
    std::function<void(AppState&)> add;
};
const std::vector<LibraryEntry>& library_entries(AppState& state);

// Each adds at the playhead, selects the new clip and records history.
void library_add_text(AppState& state);
void library_add_lyric(AppState& state);
void library_add_effect(AppState& state, FXType type);
void library_add_audio_effect(AppState& state, FXType type);
void library_add_background(AppState& state, const char* preset_id);
void library_add_media(AppState& state, const std::string& path);

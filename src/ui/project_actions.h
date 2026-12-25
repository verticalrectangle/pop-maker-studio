#pragma once
// What the user can do with a project file. Menus, shortcuts, the command
// palette and the home screen all go through here.
#include "app.h"
#include <functional>
#include <string>

std::string project_name(const AppState& state);        // file name, or the draft name before the first save
void project_rename(AppState& state, const std::string& name);

bool save_project(AppState& state, bool ask_where);     // false when cancelled or failed
void project_new(AppState& state, OutputFormat format);
void project_open(AppState& state);                     // file dialog
void project_open(AppState& state, const std::string& path);
void project_go_home(AppState& state);
void project_collect(AppState& state);
void project_import_media(AppState& state);
void project_export_subtitles(AppState& state);
void project_export_blender(AppState& state);

// Runs `then` now, or after asking about unsaved changes.
void project_guard(AppState& state, std::function<void(AppState&)> then);
void project_guard_draw(AppState& state);               // the question itself, and the one asked on quit

void open_file(const std::string& path);                // in the default app
void reveal_in_files(const std::string& path);          // opens the containing folder

// Posters for the home screen: rendered from the project itself, so they never
// contain editor chrome, and again whenever the project file is newer.
void posters_want(const std::string& project_path);
void posters_tick(AppState& state);                     // once per frame, GL current
bool posters_busy();

#pragma once
#include <string>
#include <vector>
struct AppState;
void ui_splash(AppState& state);
void ui_setup(AppState& state);

// Model files some features need, and whether they are in the models folder.
struct ModelStatus { const char* feature; const char* file; bool installed; };
const std::vector<ModelStatus>& optional_models();
bool speech_ready();                                   // lyrics, subtitles and vocal separation can run

// ── Home / launcher ───────────────────────────────────────────────────────────
void ui_home(AppState& state);                         // recent-projects front page
void enter_new_project(AppState& state);               // blank project → studio
std::vector<std::string> recent_projects_list();       // newest first, existing only
void recent_projects_push(const std::string& path);    // call on save / open

// ── Autosave / crash recovery ───────────────────────────────────────────────────
void autosave_tick(AppState& state, float dt);         // periodic recovery write (studio only)
void autosave_now(AppState& state);                    // the same at once, when the app is about to end
bool recovery_available(std::string* name, std::string* when); // a recovery file is waiting
void recovery_clear();                                 // drop the recovery file (clean exit / saved)

#pragma once
#include <string>
#include <vector>

// Window layout and interface preferences, remembered between runs in
// ~/.config/pop-maker-studio/ui.json. Sizes are UI units; 0 = not chosen yet,
// so the shell picks a default for the window.
#include <string>

struct Prefs {
    int   window_w = 0, window_h = 0;
    bool  window_maximized = false;
    float ui_scale = 1.f;               // on top of the display's own scale
    float library_w = 0.f, inspector_w = 0.f, timeline_h = 0.f, dock_h = 0.f;
    bool  library_open = true, inspector_open = true, timeline_open = true;
    int   library = 0;                  // LibraryGroup last shown
    bool  setup_seen = false;           // the first-run note about optional models
    std::vector<std::string> favorites; // library cards, by key ("fx:…", "text:…")
    std::vector<std::string> recent;    // library cards added last, newest first

    // Makeup studio
    float makeup_looks_w = 0.f, makeup_controls_w = 0.f;
    std::string makeup_look, makeup_capture;            // last shown
    bool  makeup_loop = true, makeup_handles = true;
    bool  makeup_link = false;          // listen for the phone when the studio opens
    bool operator==(const Prefs&) const = default;
};

Prefs& prefs();            // loaded on first use
void prefs_tick();         // writes the file shortly after something changed
void prefs_flush();

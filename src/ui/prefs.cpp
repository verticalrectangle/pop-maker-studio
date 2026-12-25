#include "prefs.h"
#include "json.hpp"
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <imgui.h>

namespace fs = std::filesystem;
using nlohmann::json;

static fs::path prefs_path() {
    const char* home = std::getenv("HOME");
    return fs::path(home ? home : "/tmp") / ".config" / "pop-maker-studio" / "ui.json";
}

static Prefs s_saved;

static json to_json(const Prefs& p) {
    return {{"window", {p.window_w, p.window_h, p.window_maximized}},
            {"ui_scale", p.ui_scale},
            {"library_w", p.library_w}, {"inspector_w", p.inspector_w},
            {"timeline_h", p.timeline_h}, {"dock_h", p.dock_h},
            {"library_open", p.library_open}, {"inspector_open", p.inspector_open},
            {"timeline_open", p.timeline_open}, {"library", p.library},
            {"setup_seen", p.setup_seen}};
}

Prefs& prefs() {
    static Prefs p = [] {
        Prefs v;
        std::ifstream f(prefs_path());
        json j = f ? json::parse(f, nullptr, false) : json();
        if (j.is_object()) {
            // Hand-edited or older files must not stop the app from starting.
            try {
                if (j.contains("window")) {
                    v.window_w = j["window"].at(0); v.window_h = j["window"].at(1); v.window_maximized = j["window"].at(2);
                }
                v.ui_scale       = std::min(2.f, std::max(0.75f, j.value("ui_scale", v.ui_scale)));
                v.library_w      = j.value("library_w", v.library_w);
                v.inspector_w    = j.value("inspector_w", v.inspector_w);
                v.timeline_h     = j.value("timeline_h", v.timeline_h);
                v.dock_h         = j.value("dock_h", v.dock_h);
                v.library_open   = j.value("library_open", v.library_open);
                v.inspector_open = j.value("inspector_open", v.inspector_open);
                v.timeline_open  = j.value("timeline_open", v.timeline_open);
                v.library        = j.value("library", v.library);
                v.setup_seen     = j.value("setup_seen", v.setup_seen);
            } catch (const json::exception&) { v = Prefs{}; }
        }
        s_saved = v;
        return v;
    }();
    return p;
}

static bool same(const Prefs& a, const Prefs& b) {
    return a.window_w == b.window_w && a.window_h == b.window_h && a.window_maximized == b.window_maximized &&
           a.ui_scale == b.ui_scale && a.library_w == b.library_w && a.inspector_w == b.inspector_w &&
           a.timeline_h == b.timeline_h && a.dock_h == b.dock_h && a.library_open == b.library_open &&
           a.inspector_open == b.inspector_open && a.timeline_open == b.timeline_open && a.library == b.library &&
           a.setup_seen == b.setup_seen;
}

void prefs_flush() {
    if (same(prefs(), s_saved)) return;
    std::error_code ec;
    fs::create_directories(prefs_path().parent_path(), ec);
    std::ofstream(prefs_path()) << to_json(prefs()).dump(2);
    s_saved = prefs();
}

void prefs_tick() {
    static double s_since = -1.0;
    if (same(prefs(), s_saved)) { s_since = -1.0; return; }
    double now = ImGui::GetTime();
    if (s_since < 0.0) s_since = now;
    else if (now - s_since > 1.0) { prefs_flush(); s_since = -1.0; }
}

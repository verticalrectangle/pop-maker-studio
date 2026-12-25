#pragma once
// ui.h — what the studio's panels share. Each panel is one .cpp; the session
// (session.h) holds the work, this holds how it is being looked at.
#include "render.h"
#include "view.h"
#include "../kit/kit.h"
#include <string>

namespace studio {

struct Ui {
    StagePicture stage;
    Cards cards;
    CapturePictures capture_pictures;
    View view;

    std::string section;           // open on the shelf, "" = none
    std::string solo;              // kept on by the section's button
    std::string solo_hover;        // shown alone while the pointer is on that button
    std::string search, tag;       // library filter; tag "" = all, "mine" = own looks
    bool bare_key = false, bare_button = false, bare_lever = false;
    bool phone_sheet = false;
    bool name_sheet = false;       // "Save as"
    std::string details_look;      // sheet with name and tags
    float stage_ms = 0.f;          // time spent drawing the stage's picture
    ImVec2 stage_min{}, stage_max{};
    // Handles on the picture, screen units, for agents driving the pointer.
    struct Grip { std::string id; int side; ImVec2 at; };
    std::vector<Grip> grips;
};
Ui& ui();

// Panels fill the box they are given.
void looks_panel(Session& s, ImVec2 size);
void controls_panel(Session& s, ImVec2 size);
void stage_panel(Session& s, ImVec2 size);
void transport_panel(Session& s, ImVec2 size);

void sheets(Session& s);           // phone pairing, save as, look details
void phone_button(Session& s);     // top bar
void look_menu(Session& s, const std::string& id);     // items of a look's menu
void save_action(Session& s);      // saves, or asks for a name first
void export_look(Session& s, const std::string& id);   // file dialogs
void save_still(Session& s, bool before_after);
bool write_still(Session& s, const std::string& path, bool before_after, int& w, int& h, std::string* err);
void open_capture_dialog(Session& s);
void import_look_dialog(Session& s);

// A product drawn as a small line icon; `key` is the schema's icon.
void product_icon(ImDrawList* dl, const std::string& key, ImVec2 center, float size, ImU32 col);

// The other looks, scrolling when there are many: true when one is picked.
bool look_choices(Session& s, const std::string& selected, std::string* picked, const std::function<bool(const std::string&)>& usable = {});

ImU32 swatch(const std::string& hex);
std::string sentence(std::string s);                   // "look_left" → "Look left"
std::string capture_title(const makeup::CaptureInfo& c);

}  // namespace studio

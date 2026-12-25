#pragma once
// Pieces shared by the library_*.cpp files.
#include "kit/kit.h"
#include "library.h"
#include "studio_shared.h"
#include "../history.h"
#include "../presets.h"
#include <string>
#include <vector>

// First empty track, or a new one on top.
int library_free_track(AppState& s, const std::string& name);
// Adds the clip, selects it, opens `view` in the inspector and records history.
void library_place(AppState& s, int track, Clip c, PanelView view, const std::string& history);
Clip* library_selected(AppState& s);

// Payload plus a small label that follows the mouse. Call after the item.
void library_drag(const char* type, const void* data, size_t n, const char* name);
inline bool library_visible(float h) { return ImGui::IsRectVisible({1.f, h}); }

// Seconds the mouse has rested on a card, for the big preview beside it.
float library_hover_time(ImGuiID id, bool hovered);
void library_popover(ImTextureID tex, float w, float h, bool flip, const char* name, const char* hint);

// Search field and category chips. "Favorites" is offered once `kind` has one.
struct LibraryFilter {
    const char* kind = "";
    std::string cat{}, query{};
    void bar(const std::vector<const char*>& cats);
    bool shows(const std::string& key, const char* cat, const char* a, const char* b = nullptr) const;
    bool plain() const { return cat.empty() && query.empty(); }     // group headings make sense
    void nothing_found(bool any) const;
};
// Favorites are kept by key: the kind, a colon and an id that never changes.
bool library_is_favorite(const std::string& key);
// Star on a card made with card_begin().
void library_star(const std::string& key, const kit::CardEvent& e, ImGuiID card_id);
// Remembers the last few added things of a kind, newest first.
void library_used(const std::string& key);
std::vector<std::string> library_recent(const char* kind);

// "Teal & Orange" -> "Teal & orange". The stored names are ids.
std::string library_title(const std::string& name);

struct LibraryRow { bool clicked, add, hovered, context; };
LibraryRow library_row(const char* id, kit::Icon ic, const char* title, const char* sub, bool addable, bool selected = false, bool disabled = false);

// Panels.
void library_project_media(AppState& s);
void library_media_browser(AppState& s, bool video);
void library_audio_files(AppState& s);
void library_video_effects(AppState& s);
void library_filters(AppState& s);
void library_body_effects(AppState& s);
void library_audio_effects(AppState& s);

struct BodyFXInfo;
void library_apply_body_effect(AppState& s, const BodyFXInfo& info);
void library_add_filter(AppState& s, const EffectPreset& p);
kit::Icon library_audio_fx_icon(FXType t);

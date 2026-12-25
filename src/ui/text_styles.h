#pragma once
// Title styles: ready-made text clips, their pictures, and the names the text
// inspector shows for fonts and motions.
#include "app.h"
#include <imgui.h>
#include <span>

struct TextPreset {
    const char* name;
    const char* group;
    const char* sample;                     // words the picture is set in
    void (*apply)(Clip& c);                 // fills the look of a text clip
};
std::span<const TextPreset> text_presets();

// A centred 4 s text clip in preset `index`, starting at `start`.
Clip text_preset_clip(int index, float start);
// Copies the look of one text clip to another: everything but words and time.
void text_look_copy(Clip& to, const Clip& from);
// The preset drawn with the clip renderer, resting, or moving while `t` >= 0.
void draw_text_preset(ImDrawList* dl, ImVec2 min, ImVec2 max, const TextPreset& p, float t);

struct NamedFont { const char* id; const char* name; const char* group; };
std::span<const NamedFont> text_fonts();    // [0] is the default face
struct NamedMotion { AnimStyle style; const char* name; };
std::span<const NamedMotion> text_motions();

// A 2 s lyric line at `start`. It belongs to no song, so finding the lyrics
// again never removes it.
Clip make_lyric_brick(AppState& state, float start);

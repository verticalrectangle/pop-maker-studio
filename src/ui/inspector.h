#pragma once
// Rows and sections shared by the inspector views. Every row records history,
// resets to what a fresh clip carries and has the keyframe column when the
// renderer can animate the value.
#include "app.h"
#include "kit/kit.h"
#include "studio_shared.h"

std::string plain(const char* label);   // the label without its "##id", for the undo history

struct Rows {
    AppState& s;
    Clip& c;                 // the clip, or one effect inside a chain
    int ti, ci;              // its place in the timeline; for an effect in a chain, the chain's
    int chain = -1;          // index in the chain, -1 for the clip itself

    // Keyframable value. `lo` and `hi` are in shown units (stored * disp);
    // `prop2` keys a second property in step with the first.
    bool key(const char* prop, const char* label, float* v, float lo, float hi, const char* fmt, float disp = 1.f, const char* prop2 = nullptr);
    bool key_pct(const char* prop, const char* label, float* v, float lo = 0.f, float hi = 100.f) { return key(prop, label, v, lo, hi, "%.0f%%", 100.f); }
    // Plain value stored inside the clip.
    bool value(const char* label, float* v, float lo, float hi, const char* fmt, float disp = 1.f, const char* tip = nullptr);
    bool value_pct(const char* label, float* v, float lo = 0.f, float hi = 100.f, const char* tip = nullptr) { return value(label, v, lo, hi, "%.0f%%", 100.f, tip); }
    // Plain value with its own default, for storage outside the clip struct.
    bool value_def(const char* label, float* v, float lo, float hi, float def, const char* fmt, float disp = 1.f, const char* tip = nullptr);
    bool toggle(const char* label, bool* v, const char* tip = nullptr);
    bool choice(const char* label, int* v, std::initializer_list<kit::Seg> items);
    bool pick(const char* label, int* v, std::span<const char* const> items);
    bool color(const char* label, float* rgb, bool alpha);
    // Colour keyed as <prefix>_r, _g and _b.
    bool key_color(const char* prefix, const char* label, float* r, float* g, float* b);

    void transform();        // Size, X, Y, Rotation
    void fades();            // Fade in, Fade out
};

// Every clip inspector starts with this: name, place, and what can be done to
// the whole clip. False when the clip can't be edited now (locked or just deleted).
bool inspector_header(AppState& s);
// Editor for several selected clips at once.
void inspector_multi(AppState& s);
bool inspector_is_multi(const AppState& s);

// Folded sections that appear on more than one kind of clip.
void section_fade(Rows& r);
void section_stretch(Rows& r);              // Width and Height separately
void section_custom_effect(Rows& r);        // effect from the user's folder, when one is applied
bool section_text_style(Rows& r);           // shadow, outline, glow, box; true when edited

// Palettes. Clicking a palette fills every slot, clicking one of its colors
// fills the slot in focus. True when a color changed; push history then.
bool palette_button(const char* id, std::span<float* const> slots, std::span<const char* const> slot_names = {});

// Clip kinds.
void inspect_text(Rows& r);
void inspect_lines(Rows& r);                // lyrics and subtitles
void inspect_shape(Rows& r);
void inspect_script(Rows& r);
void inspect_microphone(Rows& r);
void inspect_camera(Rows& r);
void face_filter_cards(Rows& r);

// Jobs that work on a clip's file. Each draws its button, progress and result.
void speech_tools(AppState& s, const std::string& media, bool dry_vocal);
void noise_tool(AppState& s, const std::string& media);
void background_tool(AppState& s, int ti, int ci);
void speech_generator(AppState& s);         // text to speech

#pragma once
// makeup.h — the makeup system's public surface (docs/MAKEUP.md).
//
// One platform-neutral core owns the look document, its parameter registry,
// the library, the baked placement masks and the per-frame geometry. Two thin
// GPU backends (GL on the desktop, Metal on iOS) run the same shaders. Every
// editor — desktop studio, iOS studio, agents over IPC — is a client of this
// header and builds its controls from schema(), never from hardcoded lists.
//
// Threading: the library is internally locked and callable from any thread.
// Renderers belong to their graphics thread.
#include "json.hpp"
#include <cstdint>
#include <string>
#include <vector>

struct ARKitFace3D;   // arkit_face.h

namespace makeup {

using json = nlohmann::json;

// ── Parameter registry ───────────────────────────────────────────────────────
// Order is display order. `path` is dotted into the look document
// ("lips.color", "shadow.crease.height_mm").
enum class ParamKind { Float, Color, Toggle, Choice };

struct ParamDesc {
    const char* path;
    const char* label;                 // "Wing length"
    ParamKind   kind = ParamKind::Float;
    float       min = 0.f, max = 1.f;
    float       def = 0.f;             // Toggle: 0/1; Choice: index
    const char* def_color = nullptr;   // Color: "#rrggbb"
    const char* unit = "";             // "", "%", "mm", "°"
    std::vector<const char*> choices;  // Choice: stored in the document as text
    bool        advanced = false;      // folded away by default in editors
    const char* hint = "";             // one plain sentence, only if needed
};

struct SectionDesc {
    const char* id;                    // "lips"
    const char* label;                 // "Lips"
    const char* icon;                  // stable icon key; each client maps it
    const char* amount;                // path of the section's main amount
    std::vector<ParamDesc> params;
};

const std::vector<SectionDesc>& schema();
json schema_json();                    // the same, for IPC and Swift

// ── Library ──────────────────────────────────────────────────────────────────
// Built-in looks ship in models/face/arkit/ and are read-only; saving an
// edited built-in creates a user look. User looks live in the app data dir.
struct LookInfo {
    std::string id, name;
    bool        builtin = false;
    bool        dirty   = false;       // has unsaved live edits
    std::vector<std::string> tags;
    std::vector<std::string> swatches; // up to 4 "#rrggbb", for cards
};

std::vector<LookInfo> list();
bool     get(const std::string& id, json& out);            // live edits included, defaults filled
bool     patch(const std::string& id, const json& merge_patch, std::string* err);  // live, unsaved
bool     put(const std::string& id, const json& doc, std::string* err);            // live, unsaved
bool     revert(const std::string& id);
// Persist live edits. `as_name` non-empty (or a built-in source) saves a new
// user look and moves the edits to it. Returns the saved id, "" on failure.
std::string save(const std::string& id, const std::string& as_name, std::string* err);
bool     rename(const std::string& id, const std::string& name);
bool     remove(const std::string& id);                    // user looks only
uint64_t revision(const std::string& id);                  // bumps on every change

// ── GL backend (desktop) ─────────────────────────────────────────────────────
struct RenderOptions {
    float  amount   = 1.f;             // 0..2, 1 = as designed
    float  split    = -1.f;            // 0..1: bare face left of this x; < 0 off
    bool   overlay  = false;           // UV checker + lash lines
    std::string solo;                  // section id: draw only that section
    double time_s   = 0.0;             // temporal filters; use the frame's time
    bool   still    = false;           // no temporal filtering (scrubbing)
};

// Draws `look_id` over src_tex (camera pixels, top row first, sRGB bytes) into
// dst_tex (RGBA8, w × h, same orientation). Saves and restores GL state.
// False with a static reason in *status when nothing was drawn.
bool gl_render(unsigned src_tex, unsigned dst_tex, int w, int h,
               const ARKitFace3D& face, const std::string& look_id,
               const RenderOptions& opt, const char** status);
void gl_shutdown();

}  // namespace makeup

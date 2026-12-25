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
#ifdef __OBJC__
@protocol MTLDevice, MTLCommandBuffer, MTLTexture;
#endif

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
    const char* toggle;                // path of its on/off switch; off keeps every value
    const char* amount;                // path of the section's main amount
    std::vector<ParamDesc> params;
};

struct Shade { const char *name, *hex; };

const std::vector<SectionDesc>& schema();
const std::vector<Shade>& shades(const std::string& section);   // ready-made colors, may be empty
json schema_json();                    // the same, for IPC and Swift

// ── Library ──────────────────────────────────────────────────────────────────
// Built-in looks are models/face/arkit/*.json, compiled into the engine, and
// read-only; saving an edited built-in creates a user look. User looks live in the app data dir.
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
bool     saved(const std::string& id, json& out);          // without the live edits; false when never saved
// A document outside the library, for rendering only: something to compare
// with. `id` starts with ':'. Never listed, never saved.
bool     hold(const std::string& id, const json& doc, std::string* err);
// Adds a look file as a new user look, unsaved. Lenient about single values,
// but it has to be a look. Returns its id, "" on failure.
std::string import_look(const std::string& text, std::string* err);

// ── On the picture ───────────────────────────────────────────────────────────
// Where things are on a wearer's frame, in its pixels, for editors that zoom
// to a part of the face and edit placement by hand.
struct PictureBox { float x0 = 0.f, y0 = 0.f, x1 = 0.f, y1 = 0.f; };
// part: "face", "eyes", "lips" or "cheeks". False without a face.
bool picture_box(const ARKitFace3D& face, const std::string& part, PictureBox& out);

// A point to drag, on each side of the face the look paints.
struct Handle {
    const char* id;                    // "blush.place"; the same on both sides
    const char* label;                 // "Position"
    int   side = 0;                    // 0 the person's right, 1 left, 2 the middle
    float x = 0.f, y = 0.f;
    const char* param[2] = {};         // the settings it moves; the second may be null
    float d[2][2] = {};                // d[k] = picture px moved per unit of param[k]
};
std::vector<Handle> handles(const ARKitFace3D& face, const std::string& look_id, const std::string& section);
// The merge patch that moves the handle (dx, dy) px, inside the settings' ranges.
json drag(const Handle& h, const std::string& look_id, float dx, float dy);

// ── Rendering ────────────────────────────────────────────────────────────────
struct RenderOptions {
    float  amount   = 1.f;             // 0..2, 1 = as designed
    float  split    = -1.f;            // 0..1: bare face left of this x; < 0 off
    bool   overlay  = false;           // UV checker + lash lines
    std::string solo;                  // section id: draw only that section
    double time_s   = 0.0;             // temporal filters; use the frame's time
    bool   still    = false;           // no temporal filtering (scrubbing)
    int    slot     = 0;               // 0..2: independent sizes, masks and filters, so views
                                       // that show different looks do not undo each other's work
};

// GL backend (desktop). Draws `look_id` over src_tex (camera pixels, top row first, sRGB bytes) into
// dst_tex (RGBA8, w × h, same orientation). Saves and restores GL state.
// False with a static reason in *status when nothing was drawn.
bool gl_render(unsigned src_tex, unsigned dst_tex, int w, int h,
               const ARKitFace3D& face, const std::string& look_id,
               const RenderOptions& opt, const char** status);
void gl_shutdown();

#ifdef __OBJC__
// Metal backend (iOS; macOS for its tests). warm_up compiles the shaders and
// measures the canonical head on a background thread, so the first frame with
// makeup does not wait for them.
void metal_warm_up(id<MTLDevice> device);
// Encodes `look_id` over `src` into `dst` (both BGRA8Unorm camera pixels, same
// size, not the same texture). False, with nothing encoded and a static reason
// in *status, when nothing is drawn: "no_face", "look_missing", "pso_failed".
// Each opt.slot is a view of its own; calls for different slots may come from
// different threads.
bool metal_encode(id<MTLCommandBuffer> cb, id<MTLTexture> src, id<MTLTexture> dst,
                  const ARKitFace3D& face, const std::string& look_id,
                  const RenderOptions& opt, const char** status);
// What slot 0 costs on this device: median and p95 over the last 120 frames.
// cpu_ms is this call, bake_ms the part of it that repaints masks (only frames
// that did), gpu_ms from the first makeup pass to the end of the last, absent
// where the GPU cannot time passes; frame_gpu_ms is the whole command buffer.
json metal_stats();
#endif

}  // namespace makeup

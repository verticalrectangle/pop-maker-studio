#pragma once
// Shared by the timeline's own .cpp files only.
//
// A frame runs in this order, so nothing that reads clip indices ever sees a
// change made in the same frame:
//   1. view: zoom, scroll, row positions            layout.cpp
//   2. the drag in progress is applied              drag.cpp and the owners of each drag
//   3. what is under the pointer                    interact.cpp
//   4. drawing                                      ruler, markers, tracks, clips, effects, transitions
//   5. presses, drops and menus                     interact.cpp, drops.cpp, menus.cpp
#include "../timeline.h"
#include "../studio_shared.h"
#include "../kit/kit.h"
#include "history.h"
#include <imgui.h>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

struct WaveformData;

namespace tl {

namespace dim {
inline constexpr float header     = 176.f;     // track names
inline constexpr float ruler      = 34.f;      // loop strip, then ticks and markers
inline constexpr float loop_strip = 11.f;
inline constexpr float bar        = 10.f;      // scrollbars
inline constexpr float pad        = 3.f;       // between a row's edge and its clips
inline constexpr float fx_bar     = 17.f;      // effects attached under a clip
inline constexpr float key_strip  = 13.f;
inline constexpr float inset      = 10.f;      // text starts clear of the trim handle
inline constexpr float toggle     = 24.f;      // opens the effect lanes, at the left of the bar
inline constexpr float lane       = 20.f;      // opened effect
inline constexpr float sub_lane   = 18.f;      // one value of an opened effect
inline constexpr float row_min    = 28.f, row_max = 220.f;
inline constexpr float add_row    = 30.f;
inline constexpr float edge       = 12.f;      // trim handle hit area, inside the clip
inline constexpr float snap       = 8.f;
inline constexpr float zoom_max   = 4000.f;
}

// Holding a drag over a target this long joins the two: effects, keyframes and
// effect-to-clip all share it.
inline constexpr double kHold = 1.0;

struct Row {
    float y = 0.f;                      // from the top of the first row
    float h = 0.f;                      // with opened lanes; 0 when folded into its group
    float body = 0.f;                   // the band clips sit in
    int   head = -1;                    // group row above it
    bool  attached = false;             // some clip here carries effects
    std::vector<int>  host;             // per clip, when attached: the clip an effect belongs to, else -1
    std::vector<char> carries;          // per clip, when attached: has effects of its own
};

struct View {
    AppState&   s;
    ImDrawList* dl = nullptr;
    ImVec2      o{};                    // top left of the timeline
    float       w = 0.f, h = 0.f;
    float       x0 = 0.f, x1 = 0.f;     // clip area
    float       y0 = 0.f, y1 = 0.f;     // rows area
    float       dur = 1.f, fps = 30.f;
    float       margin = 0.f;           // kept free after the last clip
    float       rows_h = 0.f;           // all rows and the add-track row
    ImVec2      mouse{};
    bool        popup = false;          // a menu is open: presses belong to it
    bool        over = false;           // the pointer is on the timeline and nothing covers it
    bool        in_rows = false;        // pointer over the clip area of the rows
    std::vector<Row>& rows;

    float  x(float t) const { return x0 + t * s.tl_zoom - s.tl_scroll; }
    float  t(float px) const { return (px - x0 + s.tl_scroll) / s.tl_zoom; }
    float  row_y(int ti) const;         // screen; the row count gives the end of the list
    int    row_at(float y) const;       // the row count when below all of them
    int    tracks() const { return (int)s.tracks.size(); }
    bool   click(int button = 0) const { return over && !popup && ImGui::IsMouseClicked(button); }
};

// ── Drag in progress ─────────────────────────────────────────────────────────

enum class Drag {
    None, Move, TrimStart, TrimEnd, Lyric,
    CutStart, CutEnd, CutBody,          // transition
    FxStart, FxEnd, FxBody,             // when an effect of a chain is active
    Pose, Key,                          // keyframes: all of one moment, or one value
    LoopIn, LoopOut, LoopBody, LoopNew,
    Marker, Scrub, Box, TrackOrder, TrackHeight, ScrollX, ScrollY, Pan,
};

struct Origin { int ti, ci; float start, end; };

struct DragState {
    Drag   kind = Drag::None;
    int    ti = -1, ci = -1, idx = -1;
    bool   moved = false;
    ImVec2 down{};
    float  a = 0.f, b = 0.f, c = 0.f;   // values at the press; each drag names its own
    std::vector<Origin> clips;          // Move: everything that travels, the grabbed clip included
    bool   collapse = false;            // Move: a click without a drag selects only this clip
    int    row = -1, gap = -1;          // Move, TrackOrder: where it would land
    int    entry = -1;                  // Key: chain entry of the clip, -1 = the clip itself
    int    over_ti = -1, over_ci = -1;  // Move: an effect held over a clip or another effect
    bool   attach = false;              // Move: `over` is a clip to attach to, not an effect to merge with
    double over_since = 0.0;
    float  held = -1.f, held_at = -1.f; // Move: start kept by the last snap, and the point it snapped to
    std::string prop;                   // Key
    std::vector<std::pair<std::string, int>> keys;   // Pose
    float  join_time = -1.f;            // Pose: the keyframe being held over
    double join_since = 0.0;
};
extern DragState g_drag;
inline bool dragging(Drag k) { return g_drag.kind == k; }
inline bool dragging_clip() { return g_drag.kind == Drag::Move || g_drag.kind == Drag::TrimStart || g_drag.kind == Drag::TrimEnd; }
void drag_start(const View& v, Drag kind, int ti = -1, int ci = -1, int idx = -1);
void drag_end();
// Also true on the frame of the release: the pointer may have moved since the
// last one, and the drag ends where it was let go.
inline bool drag_moving() { return ImGui::IsMouseDragging(0) || (g_drag.moved && ImGui::IsMouseReleased(0)); }
bool valid_clip(const AppState& s, int ti, int ci);

// Every drag is applied by the file that owns it. True when tracks or clips
// were added, removed or reordered, so row positions must be rebuilt.
bool drag_clips(View& v);
void drag_transition(View& v);
void drag_fx_lane(View& v);
void drag_keys(View& v);
void drag_loop(View& v);
void drag_marker(View& v);
bool drag_tracks(View& v);
void drag_scroll(View& v);
void drag_box(View& v);
void drag_scrub(View& v);

// ── View (layout.cpp) ────────────────────────────────────────────────────────

struct Box {                            // a clip on screen
    float cx0, cx1;                     // true edges, may be off screen
    float x0, x1;                       // just past the visible part, so corners stay out of view
    float y0, y1;
    float fx;                           // top of the attached effects, y1 when there are none
};
void view_begin(View& v);               // zoom, scroll, follow, auto-scroll
void view_end(View& v);
void rows_build(View& v);
void rows_scroll(View& v);              // wheel, reveal and limits, once the heights are known
bool clip_box(const View& v, int ti, int ci, Box& b);
void scrollbars(View& v);

// ── Snapping (snap.cpp) ──────────────────────────────────────────────────────

enum class SnapTo { None, Playhead, Start, End, ClipStart, ClipEnd, TakeEnd, Marker, Beat };
struct SnapPoint { float t; SnapTo to; int ti = -1, ci = -1; };
enum SnapWith : unsigned { WithPlayhead = 1, WithMarkers = 2, WithBeats = 4, WithEnd = 8, WithTakes = 16 };
// Reuses one buffer: valid until the next call.
std::vector<SnapPoint>& snap_points(const View& v, unsigned with, int skip_ti = -1, int skip_ci = -1);
float snap_time(const View& v, float t, const std::vector<SnapPoint>& pts);   // also sets the guide
void  snap_guide_set(const SnapPoint* p);
void  snap_guide_draw(const View& v);
float to_frame(const View& v, float t); // whole frames, unless Ctrl is held
float take_length(const Clip& c);       // selected take of a record clip, 0 without one

// ── Painting (paint.cpp) ─────────────────────────────────────────────────────

void  gradient(ImDrawList* dl, ImVec2 min, ImVec2 max, ImU32 from, ImU32 to, bool across = false, float r = 0.f, ImDrawFlags corners = 0);
float pill(ImDrawList* dl, ImVec2 at, std::string_view s, ImU32 bg, ImU32 fg, float align = 0.f);   // width
void  hatch(ImDrawList* dl, ImVec2 min, ImVec2 max, ImU32 col, float step);
void  hold_ring(ImDrawList* dl, ImVec2 c, double since);
void  tip(const char* fmt, ...) IM_FMTARGS(1);
std::string timecode(const View& v, float t);   // 1:02.15, frames last
const char* prop_title(const std::string& prop);
ImU32 family_color(uint32_t id);        // the same for everything in one group

// ── Clips (clips.cpp, audio.cpp) ─────────────────────────────────────────────

struct Hit;
void clips_draw(View& v, int ti, const Hit& hit);
struct ClipName { std::string text; kit::Icon icon = 0; };
ImU32 clip_tint(const Clip& c);
ClipName clip_name(const Clip& c);
void wave_draw(const View& v, const Clip& c, const std::string& path, const Box& b, float y0, float y1, ImU32 col, bool muted);
bool wave_audible(const std::string& path);      // sound was found in it
void wave_live(const View& v, const Box& b, float y0, float y1, ImU32 col);
void fade_draw(const View& v, const Clip& c, const Box& b, float y0, float y1);

// ── Effects (effects.cpp, fx_lanes.cpp) ──────────────────────────────────────

bool is_fx(const Clip& c);
bool is_chain(const Clip& c);
bool fx_opens(const AppState& s, int ti, const Clip& c);        // stands alone and has lanes of its own
bool clips_conflict(const Clip& a, const Clip& b);
void merge_fx(Clip& target, const Clip& dragged);
int  fx_host_pick(const AppState& s, int ti, int skip_ci, bool audio, float t0, float t1, float at);
int  couple_now(AppState& s, int ti, int ci, float at);
bool couple_tick(AppState& s);
void fx_joined(int ti, int ci);                                 // plays the short confirmation
std::vector<int> attached_to(const View& v, int ti, int ci);
std::string fx_title(const Clip& c);
void fx_scope_draw(View& v);                                    // under the clips
void fx_clip_draw(View& v, int ti, int ci, const Box& b, const Hit& hit);
void fx_bar_draw(View& v, int ti, int ci, const Box& b, const Hit& hit);
void fx_overlays_draw(View& v, int ti);                         // hold rings and confirmations
int  fx_bar_at(const View& v, int ti, int ci, const Box& b, float x);

struct Lane {
    enum Kind { Clip, Effect, Value } kind;
    int owner = -1, entry = -1;         // clip holding the keys, and its chain entry (-1 = the clip itself)
    const std::string* prop = nullptr;  // Value
    float t0 = 0.f, t1 = 0.f, y = 0.f, h = 0.f;     // y from the bottom of the row body
    bool can_open = false, open = false;
};
// The lanes under an opened clip: heights, drawing and hit-testing all use this.
float lanes_of(const View& v, int ti, int ci, std::vector<Lane>& out);
int   lane_count(const View& v, int ti, int ci);
void  lanes_draw(View& v, int ti, const Hit& hit);
void  lane_press(View& v, const Hit& hit);
void  lane_menu(View& v, const Hit& hit);
Clip& lane_keys(AppState& s, int ti, const Lane& l);

// ── Keyframes (keyframes.cpp) ────────────────────────────────────────────────

struct Pose { float time; int count; };                         // every key at one moment
void  poses_of(const Clip& c, std::vector<Pose>& out);
void  poses_draw(ImDrawList* dl, const std::vector<Pose>& poses, float x_start, float zoom, float x0, float x1, float y,
                 float hover, float selected, float r = 4.5f);
void  key_strip_draw(View& v, int ti, int ci, const Box& b, const Hit& hit);
bool  key_strip_hit(const View& v, int ti, int ci, const Box& b, float& time);
void  key_press(View& v, int ti, int ci, float time);           // every key of that moment
void  key_press_one(View& v, int ti, const Lane& l, float time);
void  key_tip(const Clip& c, float time);
float key_selected(const AppState& s, int ti, int ci, int source, const std::string* prop = nullptr);
void  key_menu_open(int ti, int ci, int source, float time);
void  key_menu(View& v);

// ── Transitions, ruler, markers, tracks ──────────────────────────────────────

bool transition_hit(const View& v, int ti, Hit& hit);
void transitions_draw(View& v, int ti, const Hit& hit);
void transition_press(View& v, const Hit& hit);
void transition_menu(View& v);

void ruler_draw(View& v);
void scrub_press(View& v);
void loop_strip(View& v);
void past_end_draw(View& v);
void playhead_draw(View& v);
void beats_draw(View& v);

void markers(View& v);
void marker_menu(View& v);

void track_header(View& v, int ti);
void group_band(View& v, int ti);
bool add_track_row(View& v);             // true when it was pressed: rows changed
void track_overlays(View& v);           // reorder line, new-track row
void empty_hint(View& v);
int  track_insert(AppState& s, int at, std::string name = {});
bool track_renaming();

// ── Pointer (interact.cpp) ───────────────────────────────────────────────────

struct Hit {
    enum Kind {
        None, ClipBody, ClipStart, ClipEnd, FxBar, FxToggle, Key,
        CutAdd, CutStart, CutEnd, CutBody,
        LaneBody, LaneStart, LaneEnd, LaneToggle, LaneKey,
    } kind = None;
    int   ti = -1, ci = -1;
    int   idx = -1;                     // FxBar: the attached effect clip
    float time = 0.f;                   // Key, LaneKey: relative to the clip
    Lane  lane{};
    bool is(Kind k, int t, int c) const { return kind == k && ti == t && ci == c; }
    bool on(int t, int c) const { return kind != None && kind < CutAdd && ti == t && ci == c; }
};
Hit  hit_test(const View& v);
void hover_feedback(const View& v, const Hit& hit);
void press(View& v, const Hit& hit);
void box_draw(const View& v);
bool selected(const AppState& s, int ti, int ci);
void select_only(AppState& s, int ti, int ci);
void select_none(AppState& s);
void select_groups(AppState& s);        // extends the selection to whole groups

void drag_overlays(View& v);            // drop targets, times beside the pointer
void ghost_draw(View& v, int row, float start, float end, bool ok);
void clip_press(View& v, int ti, int ci, Drag kind);
void drag_cancel(View& v);              // clips go back to where they were
void sort_row(AppState& s, int ti);     // clips in time order, effects after them; indices follow
void library_drops(View& v);
void menus(View& v);
void clip_menu_open(View& v, int ti, int ci);
void track_menu_open(int ti);
void empty_menu_open(View& v, int ti);
void fx_menu_open(int ti, int ci, int entry);         // one effect of a chain
void attached_menu_open(int ti, int ci);              // the effects under a clip

}  // namespace tl

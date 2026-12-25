#include "history.h"
#include <algorithm>

static constexpr int MAX_HISTORY = 50;

static std::vector<TimelineSnapshot> g_history;
static int g_pos = -1;

static void capture(TimelineSnapshot& snap, const AppState& state) {
    snap.tracks         = state.tracks;
    snap.selected_track = state.selected_track;
    snap.selected_clip  = state.selected_clip;
    snap.subtitle_mode  = state.subtitle_mode;
    snap.subtitle_n     = state.subtitle_n;
    snap.style          = state.style;
    snap.font_weight    = state.font_weight;
    snap.format         = state.format;
    snap.lyrics_edits   = state.lyrics_edits;
    snap.markers        = state.markers;
    snap.loop_in        = state.loop_in;
    snap.loop_out       = state.loop_out;
}

static void restore(AppState& state, const TimelineSnapshot& snap) {
    // Row heights are how the timeline is laid out, not an edit.
    std::vector<std::pair<std::string, float>> heights;
    for (auto& t : state.tracks) heights.emplace_back(t.name, t.row_h);
    const bool same_clips = std::equal(state.tracks.begin(), state.tracks.end(), snap.tracks.begin(), snap.tracks.end(),
                                       [](const Track& a, const Track& b) { return a.clips.size() == b.clips.size(); });
    state.tracks         = snap.tracks;
    for (size_t i = 0; i < std::min(heights.size(), state.tracks.size()); ++i)
        if (state.tracks[i].name == heights[i].first) state.tracks[i].row_h = heights[i].second;
    // Undoing a value keeps the clip being worked on selected; indices only
    // move when clips or tracks came or went.
    if (!same_clips) {
        state.selected_track = snap.selected_track;
        state.selected_clip  = snap.selected_clip;
        state.clip_selection.clear();
    }
    state.subtitle_mode  = snap.subtitle_mode;
    state.subtitle_n     = snap.subtitle_n;
    state.style          = snap.style;
    state.font_weight    = snap.font_weight;
    state.format         = snap.format;
    state.lyrics_edits   = snap.lyrics_edits;
    state.markers        = snap.markers;
    state.loop_in        = snap.loop_in;
    state.loop_out       = snap.loop_out;
}

static uint64_t g_serial = 0;
uint64_t history_serial() { return g_serial; }

void history_push(const AppState& state, const std::string& action) {
    ++g_serial;
    // Discard any redo branch when a new action is recorded
    if (g_pos < (int)g_history.size() - 1)
        g_history.erase(g_history.begin() + g_pos + 1, g_history.end());

    TimelineSnapshot snap;
    snap.action = action;
    capture(snap, state);
    g_history.push_back(std::move(snap));

    if ((int)g_history.size() > MAX_HISTORY)
        g_history.erase(g_history.begin());

    g_pos = (int)g_history.size() - 1;
}

void history_amend(const AppState& state, const std::string& action) {
    // Replace the newest entry instead of stacking — used when an automatic
    // follow-up (the 1.5 s coupling) completes a gesture: one undo restores
    // the state BEFORE the gesture, not the awkward halfway point.
    if (g_history.empty() || g_pos != (int)g_history.size() - 1) {
        history_push(state, action);
        return;
    }
    TimelineSnapshot snap;
    snap.action = action;
    capture(snap, state);
    g_history.back() = std::move(snap);
}

void history_undo(AppState& state) {
    if (g_pos <= 0) return;
    --g_pos;
    restore(state, g_history[g_pos]);
}

void history_redo(AppState& state) {
    if (g_pos >= (int)g_history.size() - 1) return;
    ++g_pos;
    restore(state, g_history[g_pos]);
}

bool history_can_undo() { return g_pos > 0; }
bool history_can_redo() { return g_pos < (int)g_history.size() - 1; }
int  history_pos()      { return g_pos; }

const std::vector<TimelineSnapshot>& history_entries() { return g_history; }

void history_jump(AppState& state, int idx) {
    if (idx < 0 || idx >= (int)g_history.size()) return;
    g_pos = idx;
    restore(state, g_history[g_pos]);
}

void history_clear() {
    g_history.clear();
    g_pos = -1;
}

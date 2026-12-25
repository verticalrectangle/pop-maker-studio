#pragma once
// The timeline: tracks, clips and the ruler. How it is put together:
// timeline/internal.h.
#include "studio_types.h"
#include "app.h"
#include <imgui.h>

void draw_timeline(AppState& state, ImVec2 origin, float total_w, float total_h);
bool timeline_busy();                   // pictures or waveforms are loading, or the view is still moving
bool& timeline_snapping();              // the magnet button

// Joins the effect at (ti, ci) to the clip at host_ci: single effects become a
// chain, a chain already there takes them in. Returns the index of the result.
int timeline_couple_fx_brick(AppState& state, int ti, int ci, int host_ci);

// For files dropped from outside the app.
extern int   s_tl_hover_track;          // track under the pointer, -1 = none
extern float s_drop_flash_t;            // seconds left to light up the track that received a file
extern int   s_drop_flash_track;

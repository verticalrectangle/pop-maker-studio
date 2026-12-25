#pragma once
// pipeline.h — the pipeline status strips (UI). All pipeline LOGIC moved to
// pipeline_core.h / src/pipeline_core.cpp in the engine.
#include "../pipeline_core.h"
#include "../app.h"

// Both strips are 32 px tall and draw nothing when idle.
bool pipeline_visible(const AppState& state);
void draw_pipeline_strip(AppState& state, float w);
// Transcript searches started by the agent, so they are visible while they run.
void draw_search_strip(float w);

#pragma once
// panel_animation.h — typography inspector

#include "studio_types.h"
#include "app.h"

void panel_typography(AppState& state, float w);
// Finds the lyrics of `media` and lays them out in the current style.
void make_lyric_video(AppState& state, const std::string& media);

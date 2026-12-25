#pragma once
#include "app.h"

// Command palette: finds any command, panel, effect, filter, background or
// shape by name and runs it.
void palette_open();
bool palette_visible();
void palette_draw(AppState& state);

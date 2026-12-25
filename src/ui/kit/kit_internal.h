#pragma once
// Shared by the kit's own .cpp files only.
#define IMGUI_DEFINE_MATH_OPERATORS
#include "kit.h"
#include <imgui_internal.h>

namespace kit {


// Paints the shared control background: tone by state, focus ring when `ring`.
void paint_frame(ImDrawList* dl, const ImRect& bb, ImGuiID id, bool hovered, bool held, bool ring = false,
                 float rounding = radius::m);
void paint_ring(ImDrawList* dl, const ImRect& bb, float rounding, ImU32 col = color::accent_line);

void thumbs_begin_frame();
void thumbs_shutdown();
void toasts_draw();

float pending_inset();                     // next_prop_inset() not used up yet
}  // namespace kit

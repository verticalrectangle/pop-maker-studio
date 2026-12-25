#pragma once
// Inspector for content clips.
#include "studio_types.h"
#include "app.h"

void panel_clip(AppState& state, float w);
void panel_face_filters(AppState& state, float w);

// The text field of the text inspectors. The timeline sets both to open a clip
// for typing.
extern char s_edit_buf[512];
extern bool s_edit_focus_next;

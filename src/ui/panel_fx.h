#pragma once
// panel_fx.h — inspectors for effect, filter, backdrop and audio-effect clips

#include "studio_types.h"
#include "app.h"

void panel_fx_clip(AppState& state, float w);
void panel_multifx(AppState& state, float w);
// Explicit-target variant — used by the host clip's FX tab to inspect the
// coupled brick while the content stays selected.
void panel_multifx_for(AppState& state, float w, int b_ti, int b_ci);
void panel_audio_multifx(AppState& state, float w);
void panel_audio_multifx_for(AppState& state, float w, int b_ti, int b_ci);
void audio_chain_entry_params_ui(AppState& state, Clip& se, float sw);
void panel_audio_fx_clip(AppState& state, float w);
void panel_adjustment(AppState& state, float w);
void panel_background(AppState& state, float w);

// Picture the effect previews run on: the selected clip's frame, else the
// composited canvas, else 0 for the built-in portrait. `flip` = bottom-up.
uintptr_t fx_preview_source_tex(AppState& state, bool* flip, int* w, int* h);
// Preview size for a source size, longest side capped.
void fx_render_dims(int sw, int sh, int* w, int* h);

// Layout section for glass FX bricks (Effect/MultiFX/BodyFX): edits the HOST
// clip's rotation — the brick has no transform of its own. No-op for
// non-glass bricks. b_ti = the brick's track (-1 → selected track).
void glass_host_layout(AppState& state, Clip& brick, float w, int b_ti = -1);

// FX preset helpers (used by timeline drag-drop)
#include "presets.h"
void preset_apply(Clip& clip, const EffectPreset& p);

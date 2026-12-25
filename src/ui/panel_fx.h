#pragma once
// Inspectors for effect, filter, backdrop and audio-effect clips.
#include "studio_types.h"
#include "app.h"
#include "presets.h"

struct Rows;

void panel_fx_clip(AppState& state, float w);           // effects and filters
void panel_background(AppState& state, float w);
void panel_audio_fx_clip(AppState& state, float w);
void panel_multifx(AppState& state, float w);
void panel_audio_multifx(AppState& state, float w);
// The chain at (track, clip) while the clip it is attached to stays selected.
void panel_multifx_for(AppState& state, float w, int track, int clip);
void panel_audio_multifx_for(AppState& state, float w, int track, int clip);

// Every parameter of one effect, for a clip and for an effect in a chain.
void effect_rows(Rows& r);
void body_effect_rows(Rows& r);
// Parameters of one audio effect. `start` and `end` say which clips of the
// track a voice conversion works on.
void audio_effect_rows(Rows& r, float start, float end);
// Switches on the effect a fresh audio-effect clip stands for.
void audio_effect_enable(Clip& c);
// List, add, reorder and edit the audio effects in r.c.fx_chain.
void audio_chain_editor(Rows& r);
// What an effect applies to; for one attached to a clip, that clip's rotation.
void effect_target_section(Rows& r);
// Which song makes the effect pulse.
void beat_source_section(Rows& r);

// Picture the effect previews run on: the selected clip's frame, else the
// composited canvas, else 0 for the built-in picture. `flip` = bottom-up.
uintptr_t fx_preview_source_tex(AppState& state, bool* flip, int* w, int* h);
// Preview size for a source size, longest side capped.
void fx_render_dims(int sw, int sh, int* w, int* h);

void preset_apply(Clip& clip, const EffectPreset& p);

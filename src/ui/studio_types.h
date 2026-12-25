#pragma once
// studio_types.h — shared types for the studio screen split
// All other studio_*.cpp / panel_*.cpp files include this.

#include <imgui.h>
#include <vector>
#include <string>

// ── Panel view ────────────────────────────────────────────────────────────────
enum class PanelView {
    Clip, Typography, HostFX, HostAudioFX, Project, History, // tab-bar views
    LibBG, LibText, LibLyric, LibFX, LibAdj, LibAFX, LibVID, LibIMG, LibAUD, LibBFX, // library browsers
    LibBin,                                              // project bin (this-project media)
    LibShape, LibRecord,
    OverrideFX, OverrideAdj, OverrideBG, OverrideAudioFX, OverrideMultiFX, OverrideAudioMultiFX, // clip-type overrides
    Filters,      // face filters for the selected camera brick
};

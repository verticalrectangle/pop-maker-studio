#include "fx_catalog.h"

namespace {
const FxInfo kVideo[] = {
    {FXType::ChromaKey, "Green screen", "Removes one color, so the track below shows through", "Tools"},
    {FXType::Grade, "Color adjust", "Brightness, contrast, saturation and hue", "Tools"},
    {FXType::Blur, "Blur", "Soft focus", "Tools"},
    {FXType::Vignette, "Dark corners", "Darkens toward the edges", "Tools"},
    {FXType::LUT, "Color file", "A look from a .cube file (LUT)", "Tools"},
    {FXType::Glitch, "Glitch", "Color split, torn rows and digital noise", "Glitch"},
    {FXType::Datamosh, "Melting video", "Frames melt into each other", "Glitch"},
    {FXType::ChromaMelt, "Color smear", "One color smears as it moves", "Glitch"},
    {FXType::ChromaEcho, "Color echo", "Everything but one color leaves copies behind", "Glitch"},
    {FXType::ChromaFrame, "Color delay", "Separate copies, a moment apart", "Glitch"},
    {FXType::ZoomPunch, "Beat zoom", "Zooms and shakes on every beat", "Motion"},
    {FXType::LightLeak, "Light leak", "Warm light creeping in, stronger when the music is loud", "Light"},
    {FXType::VHS, "VHS", "Worn video tape", "Film"},
#include "../generated/fx_ui_picker.h"
};
const char* const kCategories[] = {"Beauty", "Tools", "Glitch", "Color", "Film", "Light", "Warp",
                                   "Pattern", "Art", "Motion", "Trippy", "Cyberpunk", "Other"};
const FxInfo kAudio[] = {
    {FXType::AudioAutotune, "Autotune", "Pulls the voice onto the right notes", "Audio"},
    {FXType::AudioPitch, "Pitch", "Higher or lower, up to two octaves", "Audio"},
    {FXType::AudioFormant, "Voice size", "A bigger or smaller voice on the same notes", "Audio"},
    {FXType::AudioDelay, "Echo", "Repeats that fade away", "Audio"},
    {FXType::AudioReverb, "Reverb", "The sound of a room", "Audio"},
    {FXType::AudioVoiceConvert, "Other voice", "Sings with someone else's voice", "Audio"},
};
}  // namespace

std::span<const FxInfo> fx_catalog() { return kVideo; }
std::span<const char* const> fx_categories() { return kCategories; }
std::span<const FxInfo> audio_fx_catalog() { return kAudio; }

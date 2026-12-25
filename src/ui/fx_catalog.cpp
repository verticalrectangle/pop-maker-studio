#include "fx_catalog.h"
#include <vector>

namespace {
// Row format of the generated list; the colour is not used by the library.
struct Row { FXType type; const char* name; const char* tagline; ImU32 color; const char* category; };
const Row kRows[] = {
    {FXType::ChromaKey, "Chroma key", "Removes a color so the layer below shows through", 0, "Glitch"},
    {FXType::ChromaMelt, "Chroma melt", "A keyed color that smears as it moves", 0, "Glitch"},
    {FXType::ChromaEcho, "Chroma echo", "Stacks past frames of the subject", 0, "Glitch"},
    {FXType::ChromaFrame, "Chroma frame", "Separate delayed copies, can follow the beat", 0, "Glitch"},
    {FXType::Glitch, "Glitch", "Color split, torn rows and digital noise", 0, "Glitch"},
    {FXType::ZoomPunch, "Zoom punch", "Zoom and shake on every beat", 0, "Motion"},
    {FXType::LUT, "LUT", "Color grade from a .cube file", 0, "Color"},
    {FXType::LightLeak, "Light leak", "Film flares that follow the loudness", 0, "Light"},
    {FXType::VHS, "VHS", "Color bleed, grain and tracking errors", 0, "Film"},
    {FXType::Datamosh, "Datamosh", "Frames melt into each other", 0, "Glitch"},
    {FXType::Grade, "Grade", "Brightness, contrast, saturation and hue", 0, "Tools"},
    {FXType::Blur, "Blur", "Soft focus over everything below", 0, "Tools"},
    {FXType::Vignette, "Vignette", "Darker edges", 0, "Tools"},
#include "../generated/fx_ui_picker.h"
};
const char* const kCategories[] = {"Beauty", "Makeup", "Tools", "Glitch", "Color", "Film", "Light", "Warp",
                                   "Pattern", "Art", "Motion", "Trippy", "Cyberpunk", "Other"};
const FxInfo kAudio[] = {
    {FXType::AudioAutotune, "Autotune", "Snaps the voice to a scale", "Audio"},
    {FXType::AudioPitch, "Pitch shift", "Up or down by up to two octaves", "Audio"},
    {FXType::AudioFormant, "Formant", "Deeper or smaller voice, same notes", "Audio"},
    {FXType::AudioDelay, "Delay", "Echoes that repeat and fade", "Audio"},
    {FXType::AudioReverb, "Reverb", "The sound of a room", "Audio"},
    {FXType::AudioVoiceConvert, "Voice convert", "Sings with another voice", "Audio"},
};
}  // namespace

std::span<const FxInfo> fx_catalog() {
    static const std::vector<FxInfo> v = [] {
        std::vector<FxInfo> o;
        for (const Row& r : kRows) o.push_back({r.type, r.name, r.tagline, r.category});
        return o;
    }();
    return v;
}
std::span<const char* const> fx_categories() { return kCategories; }
std::span<const FxInfo> audio_fx_catalog() { return kAudio; }

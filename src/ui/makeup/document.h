#pragma once
// document.h — small operations on look documents that several panels need.
// No UI, no files, no library access.
#include "../../makeup/makeup.h"
#include <string>
#include <vector>

namespace studio {

using json = nlohmann::json;

const makeup::SectionDesc* find_section(const std::string& id);
const makeup::ParamDesc* find_param(const std::string& path);   // by "lips.color"

// The value at a dotted path of a complete document.
const json& at(const json& doc, const char* path);
// A merge patch that sets one path.
json set(const char* path, json value);

json default_value(const makeup::ParamDesc& p);
bool section_on(const json& doc, const makeup::SectionDesc& s);
// On, and with some product on the brush: the main amount or any other 0 % default is up.
bool section_worn(const json& doc, const makeup::SectionDesc& s);

// ── Copying sections between looks ───────────────────────────────────────────
struct SectionCopy {
    std::string section, from;     // section id; the look's name, for menus
    json values;                   // null = nothing copied
};
SectionCopy copy_section(const json& doc, const std::string& section);
json paste_patch(const SectionCopy& c);        // {} when there is nothing to paste
json reset_patch(const std::string& section);  // back to the defaults, switched on

// ── Colours ──────────────────────────────────────────────────────────────────
bool parse_color(const std::string& hex, float rgb[3]);
std::string color_text(const float rgb[3]);
// Every colour the look wears, most visible section first, without repeats.
std::vector<std::string> worn_colors(const json& doc);
// The document colour that reads as `pixel` on a wearer whose bare skin is
// `skin` in the same light (both sRGB 0..1): documents name colours as they
// read on the reference skin.
void pixel_to_document(const float pixel[3], const float skin[3], float out[3]);

// "Soft Glam" → "Soft Glam.look.json", without characters file systems refuse.
std::string file_name(const std::string& look_name, const char* extension);

}  // namespace studio

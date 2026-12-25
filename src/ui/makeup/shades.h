#pragma once
// shades.h — ready-made colours per product, light to deep. Like every colour
// in a look they say how the product reads on light-medium skin.
#include <span>
#include <string>

namespace studio {

struct Shade { const char* name; const char* hex; };

inline std::span<const Shade> shades(const std::string& section) {
    static constexpr Shade lips[] = {
        {"Bare rose", "#c98a80"}, {"Peach nude", "#cf8a72"}, {"Rosewood", "#b06a62"}, {"Mauve", "#a9676f"},
        {"Ballet pink", "#dc8f9a"}, {"Coral", "#df6f5c"}, {"Hot pink", "#cf3f70"}, {"Classic red", "#b3202c"},
        {"Brick", "#94382e"}, {"Berry", "#872b46"}, {"Cocoa", "#6f4036"}, {"Black cherry", "#4c1622"}};
    static constexpr Shade blush[] = {
        {"Petal", "#eda39c"}, {"Peach", "#eb9a7c"}, {"Rose", "#dc8a86"}, {"Cool pink", "#e08aa0"},
        {"Coral", "#e57f6b"}, {"Dusty rose", "#c57a78"}, {"Sunburn", "#cf6a58"}, {"Plum", "#a85a6c"}};
    static constexpr Shade shadow[] = {
        {"Ivory", "#f0d8c6"}, {"Champagne", "#e0bfa2"}, {"Rose gold", "#cf9a86"}, {"Dusty rose", "#b98078"},
        {"Terracotta", "#a9644a"}, {"Taupe", "#96796c"}, {"Bronze", "#8a5c3e"}, {"Mauve", "#83606c"},
        {"Plum", "#5e3646"}, {"Olive", "#66643f"}, {"Slate", "#555a68"}, {"Espresso", "#402a24"}};
    static constexpr Shade liner[] = {
        {"Black", "#17100f"}, {"Soft black", "#2a201e"}, {"Brown", "#4a2f24"}, {"Plum", "#43202f"},
        {"Navy", "#1c2440"}, {"Forest", "#1f3a2c"}, {"Copper", "#96562f"}, {"White", "#efe6e0"}};
    static constexpr Shade lashes[] = {
        {"Black", "#120d0d"}, {"Soft black", "#251c1b"}, {"Brown", "#3d2820"}, {"Burgundy", "#3a1620"}, {"Navy", "#18203a"}};
    static constexpr Shade brows[] = {
        {"Blonde", "#a98a68"}, {"Taupe", "#8a7362"}, {"Auburn", "#85503a"}, {"Soft brown", "#6b4d41"},
        {"Dark brown", "#4a342b"}, {"Soft black", "#2f2623"}};
    static constexpr Shade contour[] = {
        {"Cool taupe", "#b08e82"}, {"Soft brown", "#a98272"}, {"Honey", "#c8957a"}, {"Warm bronze", "#b87d5c"},
        {"Terracotta", "#a86a50"}, {"Deep", "#84594a"}};
    static constexpr Shade highlight[] = {
        {"Pearl", "#fff0e6"}, {"Champagne", "#ffe6cf"}, {"Gold", "#ffd59a"}, {"Rose", "#ffd0c8"}, {"Lilac", "#ecd8f4"},
        {"Ice", "#dcecff"}};
    static constexpr Shade freckles[] = {
        {"Light", "#c08a6c"}, {"Warm", "#ab765c"}, {"Brown", "#8a5b46"}, {"Deep", "#66402f"}};
    if (section == "lips") return lips;
    if (section == "blush") return blush;
    if (section == "shadow") return shadow;
    if (section == "liner") return liner;
    if (section == "lashes") return lashes;
    if (section == "brows") return brows;
    if (section == "contour") return contour;
    if (section == "highlight") return highlight;
    if (section == "freckles") return freckles;
    return {};
}

}  // namespace studio

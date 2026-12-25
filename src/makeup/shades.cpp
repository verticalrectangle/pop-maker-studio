// shades.cpp — ready-made colors per product, light to deep. Like every color
// in a look they say how the product reads on light-medium skin.
#include "makeup.h"
#include <map>

namespace makeup {

const std::vector<Shade>& shades(std::string_view section) {
    static const std::map<std::string, std::vector<Shade>, std::less<>> all = {
        {"lips", {{"Bare rose", "#c98a80"}, {"Peach nude", "#cf8a72"}, {"Rosewood", "#b06a62"}, {"Mauve", "#a9676f"},
         {"Ballet pink", "#dc8f9a"}, {"Coral", "#df6f5c"}, {"Hot pink", "#cf3f70"}, {"Classic red", "#b3202c"},
         {"Brick", "#94382e"}, {"Berry", "#872b46"}, {"Cocoa", "#6f4036"}, {"Black cherry", "#4c1622"}}},
        {"blush", {{"Petal", "#eda39c"}, {"Peach", "#eb9a7c"}, {"Rose", "#dc8a86"}, {"Cool pink", "#e08aa0"},
         {"Coral", "#e57f6b"}, {"Dusty rose", "#c57a78"}, {"Sunburn", "#cf6a58"}, {"Plum", "#a85a6c"}}},
        {"shadow", {{"Ivory", "#f0d8c6"}, {"Champagne", "#e0bfa2"}, {"Rose gold", "#cf9a86"}, {"Dusty rose", "#b98078"},
         {"Terracotta", "#a9644a"}, {"Taupe", "#96796c"}, {"Bronze", "#8a5c3e"}, {"Mauve", "#83606c"},
         {"Plum", "#5e3646"}, {"Olive", "#66643f"}, {"Slate", "#555a68"}, {"Espresso", "#402a24"}}},
        {"liner", {{"Black", "#17100f"}, {"Soft black", "#2a201e"}, {"Brown", "#4a2f24"}, {"Plum", "#43202f"},
         {"Navy", "#1c2440"}, {"Forest", "#1f3a2c"}, {"Copper", "#96562f"}, {"White", "#efe6e0"}}},
        {"lashes", {{"Black", "#120d0d"}, {"Soft black", "#251c1b"}, {"Brown", "#3d2820"}, {"Burgundy", "#3a1620"}, {"Navy", "#18203a"}}},
        {"brows", {{"Blonde", "#a98a68"}, {"Taupe", "#8a7362"}, {"Auburn", "#85503a"}, {"Soft brown", "#6b4d41"},
         {"Dark brown", "#4a342b"}, {"Soft black", "#2f2623"}}},
        {"contour", {{"Cool taupe", "#b08e82"}, {"Soft brown", "#a98272"}, {"Honey", "#c8957a"}, {"Warm bronze", "#b87d5c"},
         {"Terracotta", "#a86a50"}, {"Deep", "#84594a"}}},
        {"highlight", {{"Pearl", "#fff0e6"}, {"Champagne", "#ffe6cf"}, {"Gold", "#ffd59a"}, {"Rose", "#ffd0c8"}, {"Lilac", "#ecd8f4"},
         {"Ice", "#dcecff"}}},
        {"freckles", {{"Light", "#c08a6c"}, {"Warm", "#ab765c"}, {"Brown", "#8a5b46"}, {"Deep", "#66402f"}}},
    };
    static const std::vector<Shade> none;
    const auto it = all.find(section);
    return it == all.end() ? none : it->second;
}

}  // namespace makeup

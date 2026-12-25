// look.cpp — the parameter registry and the look document (docs/MAKEUP.md).
#include "look.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>

namespace makeup {
namespace {

// ── Registry ─────────────────────────────────────────────────────────────────
constexpr bool kAdvanced = true;

ParamDesc num(const char* path, const char* label, float min, float max, float def,
              const char* unit, bool advanced = false, const char* hint = "") {
    ParamDesc p;
    p.path = path; p.label = label;
    p.min = min; p.max = max; p.def = def;
    p.unit = unit; p.advanced = advanced; p.hint = hint;
    return p;
}
ParamDesc pct(const char* path, const char* label, float def, bool advanced = false,
              const char* hint = "") {
    return num(path, label, 0.f, 1.f, def, "%", advanced, hint);
}
ParamDesc color(const char* path, const char* label, const char* def, bool advanced = false) {
    ParamDesc p;
    p.path = path; p.label = label;
    p.kind = ParamKind::Color;
    p.def_color = def; p.advanced = advanced;
    return p;
}
ParamDesc choice(const char* path, const char* label, std::vector<const char*> choices, int def,
                 bool advanced = false) {
    ParamDesc p;
    p.path = path; p.label = label;
    p.kind = ParamKind::Choice;
    p.max = (float)(choices.size() - 1);
    p.def = (float)def;
    p.choices = std::move(choices); p.advanced = advanced;
    return p;
}

ParamDesc toggle(const char* path) {
    ParamDesc p;
    p.path = path; p.label = "On";
    p.kind = ParamKind::Toggle;
    p.def = 1.f;
    return p;
}

std::vector<SectionDesc> build_schema() {
    const std::vector<const char*> shadow_finish = {"matte", "satin", "shimmer", "glitter"};
    std::vector<SectionDesc> s;
    s.push_back({"base", "Skin", "skin", "base.on", "base.coverage", {
        toggle("base.on"),
        pct("base.coverage", "Coverage", 0.f, false, "Evens out tone and covers marks."),
        pct("base.smooth", "Smoothing", 0.f, false, "Softens blotches. Pores and hairs stay."),
        pct("base.concealer", "Under-eye concealer", 0.f),
        num("base.finish", "Glow", -1.f, 1.f, 0.f, "", false, "Left is matte, right is dewy."),
        pct("base.even", "Even redness", 0.f, kAdvanced),
        num("base.smooth_mm", "Smoothing size", 1.f, 5.f, 2.2f, "mm", kAdvanced),
        pct("base.brighten", "Under-eye brightness", 0.f, kAdvanced),
        num("base.lift", "Brightness", -0.3f, 0.3f, 0.f, "", kAdvanced),
    }});
    s.push_back({"contour", "Contour and bronzer", "contour", "contour.on", "contour.amount", {
        toggle("contour.on"),
        pct("contour.amount", "Contour", 0.f),
        color("contour.color", "Contour color", "#a98272"),
        pct("contour.bronzer", "Bronzer", 0.f),
        color("contour.bronzer_color", "Bronzer color", "#c8957a"),
        pct("contour.cheek", "Cheeks", 1.f),
        pct("contour.jaw", "Jaw", 0.6f),
        pct("contour.nose", "Nose", 0.4f),
        pct("contour.forehead", "Forehead", 0.5f),
        num("contour.softness_mm", "Softness", 3.f, 14.f, 7.f, "mm", kAdvanced),
        num("contour.up_mm", "Cheek height", -10.f, 10.f, 0.f, "mm", kAdvanced),
        num("contour.angle", "Cheek angle", -20.f, 20.f, 0.f, "°", kAdvanced),
    }});
    s.push_back({"blush", "Blush", "blush", "blush.on", "blush.amount", {
        toggle("blush.on"),
        pct("blush.amount", "Amount", 0.f),
        color("blush.color", "Color", "#dc8a86"),
        choice("blush.shape", "Shape", {"apples", "draped", "sun-kissed", "under-eye"}, 0),
        num("blush.size", "Size", 0.5f, 1.6f, 1.f, "×"),
        num("blush.up_mm", "Height", -15.f, 15.f, 0.f, "mm"),
        pct("blush.nose", "Nose flush", 0.f),
        num("blush.out_mm", "Outward", -12.f, 12.f, 0.f, "mm", kAdvanced),
        num("blush.angle", "Angle", -45.f, 45.f, 0.f, "°", kAdvanced),
        pct("blush.softness", "Softness", 0.6f, kAdvanced),
        pct("blush.opacity", "Opacity", 0.25f, kAdvanced, "Sheer stain at 0, creamy cover at 100."),
    }});
    s.push_back({"highlight", "Highlight", "highlight", "highlight.on", "highlight.amount", {
        toggle("highlight.on"),
        pct("highlight.amount", "Amount", 0.f),
        color("highlight.color", "Color", "#ffe6cf"),
        pct("highlight.cheekbones", "Cheekbones", 1.f),
        pct("highlight.nose", "Nose", 0.5f),
        pct("highlight.brow_bone", "Brow bone", 0.4f),
        pct("highlight.cupids_bow", "Cupid's bow", 0.4f),
        num("highlight.size", "Size", 0.5f, 1.8f, 1.f, "×", kAdvanced),
        num("highlight.roughness", "Shine spread", 0.25f, 0.7f, 0.45f, "", kAdvanced),
        pct("highlight.sheen", "Sheen", 0.5f, kAdvanced, "Glow that shows without direct light."),
    }});
    s.push_back({"shadow", "Eyeshadow", "eyeshadow", "shadow.on", "shadow.amount", {
        toggle("shadow.on"),
        pct("shadow.amount", "Amount", 0.f),
        color("shadow.lid.color", "Lid color", "#c4968a"),
        pct("shadow.lid.amount", "Lid", 0.7f),
        choice("shadow.lid.finish", "Lid finish", shadow_finish, 1),
        color("shadow.crease.color", "Crease color", "#a97c6d"),
        pct("shadow.crease.amount", "Crease", 0.6f),
        color("shadow.outer.color", "Outer corner color", "#855a4d"),
        pct("shadow.outer.amount", "Outer corner", 0.5f),
        color("shadow.lower.color", "Lower lid color", "#a97c6d"),
        pct("shadow.lower.amount", "Lower lid", 0.3f),
        color("shadow.inner.color", "Inner corner color", "#f7dcc6"),
        pct("shadow.inner.amount", "Inner corner", 0.f),
        num("shadow.lid.height_mm", "Lid height", 3.f, 14.f, 7.f, "mm", kAdvanced),
        num("shadow.crease.height_mm", "Crease height", 5.f, 16.f, 9.5f, "mm", kAdvanced),
        choice("shadow.crease.finish", "Crease finish", shadow_finish, 0, kAdvanced),
        num("shadow.outer.reach_mm", "Outer reach", 0.f, 14.f, 5.f, "mm", kAdvanced),
        choice("shadow.outer.finish", "Outer corner finish", shadow_finish, 0, kAdvanced),
        num("shadow.lower.height_mm", "Lower lid height", 1.f, 7.f, 2.6f, "mm", kAdvanced),
        pct("shadow.lower.puff", "Under-eye puff", 0.f, kAdvanced,
            "A soft line below the lower lid that makes it look fuller."),
        choice("shadow.lower.finish", "Lower lid finish", shadow_finish, 0, kAdvanced),
        num("shadow.inner.size_mm", "Inner corner size", 1.5f, 7.f, 3.5f, "mm", kAdvanced),
        choice("shadow.inner.finish", "Inner corner finish", shadow_finish, 2, kAdvanced),
        num("shadow.blend_mm", "Blending", 0.6f, 5.f, 2.6f, "mm", kAdvanced),
        pct("shadow.sparkle", "Sparkle", 0.5f, kAdvanced),
        pct("shadow.opacity", "Opacity", 0.35f, kAdvanced),
    }});
    s.push_back({"liner", "Eyeliner", "liner", "liner.on", "liner.amount", {
        toggle("liner.on"),
        pct("liner.amount", "Amount", 0.f),
        color("liner.color", "Color", "#17100f"),
        num("liner.thickness_mm", "Thickness", 0.2f, 3.f, 0.7f, "mm"),
        num("liner.wing_mm", "Wing length", 0.f, 14.f, 3.f, "mm"),
        num("liner.wing_angle", "Wing angle", -25.f, 50.f, 22.f, "°", false, "Below 0 the wing drops, for a doll eye."),
        pct("liner.lower", "Lower liner", 0.f),
        pct("liner.waterline", "Waterline", 0.f),
        num("liner.inner_point_mm", "Inner corner point", 0.f, 5.f, 0.f, "mm", kAdvanced),
        num("liner.inner_mm", "Inner thickness", 0.f, 1.5f, 0.15f, "mm", kAdvanced),
        pct("liner.softness", "Smudge", 0.1f, kAdvanced),
        num("liner.offset_mm", "Height on the lid", -0.5f, 1.5f, 0.f, "mm", kAdvanced),
        num("liner.lower_mm", "Lower thickness", 0.2f, 2.5f, 0.6f, "mm", kAdvanced),
        color("liner.waterline_color", "Waterline color", "#1c1312", kAdvanced),
    }});
    s.push_back({"lashes", "Lashes", "lashes", "lashes.on", "lashes.amount", {
        toggle("lashes.on"),
        pct("lashes.amount", "Amount", 0.f),
        color("lashes.color", "Color", "#120d0d"),
        num("lashes.length_mm", "Length", 4.f, 14.f, 8.f, "mm"),
        pct("lashes.density", "Density", 0.5f),
        num("lashes.curl", "Curl", 0.f, 90.f, 45.f, "°"),
        pct("lashes.lower", "Lower lashes", 0.4f),
        pct("lashes.inner", "Inner length", 0.45f, kAdvanced),
        pct("lashes.flare", "Outer flare", 0.4f, kAdvanced),
        pct("lashes.wisp", "Wispiness", 0.35f, kAdvanced),
        pct("lashes.clump", "Clumping", 0.35f, kAdvanced),
        num("lashes.thickness_mm", "Thickness", 0.05f, 0.3f, 0.16f, "mm", kAdvanced),
        num("lashes.lower_mm", "Lower length", 1.f, 6.f, 2.6f, "mm", kAdvanced),
    }});
    s.push_back({"brows", "Brows", "brows", "brows.on", "brows.amount", {
        toggle("brows.on"),
        pct("brows.amount", "Fill", 0.f, false, "Deepens your own brow hair."),
        color("brows.color", "Color", "#6b4d41"),
        pct("brows.tint", "Tint", 0.f, false, "Shifts the hair toward the color."),
        num("brows.reach_mm", "Reach", 0.5f, 5.f, 2.5f, "mm", kAdvanced),
    }});
    s.push_back({"lips", "Lips", "lips", "lips.on", "lips.amount", {
        toggle("lips.on"),
        pct("lips.amount", "Cover", 0.f),
        color("lips.color", "Color", "#bd6468"),
        choice("lips.finish", "Finish", {"matte", "satin", "gloss"}, 1),
        num("lips.overline_mm", "Overline", -1.f, 2.5f, 0.f, "mm"),
        pct("lips.liner", "Lip liner", 0.f),
        color("lips.liner_color", "Liner color", "#94494d"),
        pct("lips.blur", "Blurred edge", 0.f),
        pct("lips.ombre", "Ombre", 0.f),
        color("lips.ombre_color", "Center color", "#dc8f8f"),
        num("lips.liner_mm", "Liner width", 0.5f, 4.f, 1.6f, "mm", kAdvanced),
        num("lips.shine", "Shine", 0.f, 2.f, 1.f, "×", kAdvanced),
        num("lips.roughness", "Shine spread", 0.12f, 0.6f, 0.28f, "", kAdvanced),
        pct("lips.match", "Color depth", 0.85f, kAdvanced,
            "At 0 the lips keep their own brightness."),
        pct("lips.smooth", "Smooth lip lines", 0.15f, kAdvanced),
    }});
    s.push_back({"freckles", "Freckles", "freckles", "freckles.on", "freckles.amount", {
        toggle("freckles.on"),
        pct("freckles.amount", "Amount", 0.f),
        color("freckles.color", "Color", "#ab765c"),
        pct("freckles.density", "How many", 0.4f),
        num("freckles.size_mm", "Size", 0.4f, 1.6f, 0.8f, "mm"),
        pct("freckles.spread", "Spread", 0.4f, false, "From the nose out to the whole face."),
        num("freckles.pattern", "Pattern", 0.f, 99.f, 7.f, "", kAdvanced),
    }});
    return s;
}

const ParamDesc* find_param(const std::string& path) {
    static const std::map<std::string, const ParamDesc*> index = [] {
        std::map<std::string, const ParamDesc*> m;
        for (const auto& s : schema())
            for (const auto& p : s.params) m[p.path] = &p;
        return m;
    }();
    auto it = index.find(path);
    return it == index.end() ? nullptr : it->second;
}

// ── Values ───────────────────────────────────────────────────────────────────
json::json_pointer pointer(const char* path) {
    std::string p = "/";
    for (const char* c = path; *c; ++c) p += *c == '.' ? '/' : *c;
    return json::json_pointer(p);
}

bool parse_hex(const std::string& s, int rgb[3]) {
    if (s.size() != 7 || s[0] != '#') return false;
    for (int i = 0; i < 3; ++i) {
        int v = 0;
        for (int k = 0; k < 2; ++k) {
            const char c = s[(size_t)(1 + i * 2 + k)];
            const int d = c >= '0' && c <= '9' ? c - '0'
                        : c >= 'a' && c <= 'f' ? c - 'a' + 10
                        : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            if (d < 0) return false;
            v = v * 16 + d;
        }
        rgb[i] = v;
    }
    return true;
}

json default_value(const ParamDesc& p) {
    switch (p.kind) {
        case ParamKind::Color:  return p.def_color;
        case ParamKind::Toggle: return p.def > 0.5f;
        case ParamKind::Choice: return p.choices[(size_t)p.def];
        case ParamKind::Float:  break;
    }
    // Shortest decimal that reads back as the same float: 0.2, not 0.20000000298.
    char buf[32];
    snprintf(buf, sizeof(buf), "%.6g", p.def);
    return std::strtod(buf, nullptr);
}

std::string fmt(double v) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%.4g", v);
    return buf;
}

std::string accepted(const ParamDesc& p) {
    switch (p.kind) {
        case ParamKind::Color:  return "a \"#rrggbb\" color";
        case ParamKind::Toggle: return "true or false";
        case ParamKind::Choice: {
            std::string s = "one of ";
            for (size_t i = 0; i < p.choices.size(); ++i) s += (i ? ", " : "") + std::string(p.choices[i]);
            return s;
        }
        case ParamKind::Float: break;
    }
    const std::string unit = p.unit;
    return "a number from " + fmt(p.min) + " to " + fmt(p.max)
         + (unit.empty() || unit == "%" ? "" : " " + unit);
}

bool accepts(const ParamDesc& p, const json& v) {
    int rgb[3];
    switch (p.kind) {
        case ParamKind::Color:  return v.is_string() && parse_hex(v.get_ref<const std::string&>(), rgb);
        case ParamKind::Toggle: return v.is_boolean();
        case ParamKind::Choice:
            return v.is_string() && std::any_of(p.choices.begin(), p.choices.end(), [&](const char* c) {
                       return v.get_ref<const std::string&>() == c; });
        case ParamKind::Float: break;
    }
    if (!v.is_number()) return false;
    const double x = v.get<double>(), slack = 1e-5 * (p.max - p.min);
    return x >= p.min - slack && x <= p.max + slack;
}

bool set_error(std::string* err, const std::string& m) {
    if (err) *err = m;
    return false;
}

bool validate_tree(const json& node, const std::string& prefix, std::string* err) {
    for (auto it = node.begin(); it != node.end(); ++it) {
        const std::string path = prefix + it.key();
        if (const ParamDesc* p = find_param(path)) {
            if (!accepts(*p, it.value()))
                return set_error(err, path + " must be " + accepted(*p) + ", got " + it.value().dump());
            continue;
        }
        bool group = false;
        for (const auto& s : schema())
            for (const auto& q : s.params) group |= std::string(q.path).rfind(path + ".", 0) == 0;
        if (!group) return set_error(err, path + " is not a setting");
        if (!it.value().is_object()) return set_error(err, path + " must be an object");
        if (!validate_tree(it.value(), path + ".", err)) return false;
    }
    return true;
}

// ── v1 → v2 ──────────────────────────────────────────────────────────────────
float to_lin(float c) { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); }
float to_srgb(float c) { return c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.f / 2.4f) - 0.055f; }

json migrate_v1(const json& v1) {
    json out = {{"version", 2}};
    for (const char* k : {"name", "tags"})
        if (v1.contains(k)) out[k] = v1[k];

    int ref[3];
    const json ref_skin = v1.value("reference_skin", json());
    const bool has_ref = ref_skin.is_string() && parse_hex(ref_skin.get_ref<const std::string&>(), ref);
    auto section = [&](const char* k) {
        auto it = v1.find(k);
        return it != v1.end() && it->is_object() ? *it : json::object();
    };
    auto move = [&](const json& from, const char* key, const char* path) {
        if (from.contains(key)) out[pointer(path)] = from[key];
    };
    // Translucent colors were ratios over the document's own reference skin.
    auto move_ratio = [&](const json& from, const char* path) {
        int c[3];
        const json v = from.value("color", json());
        if (!v.is_string() || !parse_hex(v.get_ref<const std::string&>(), c)) return;
        if (has_ref)
            for (int i = 0; i < 3; ++i) {
                const float lin = to_lin((float)c[i] / 255.f) / std::max(to_lin((float)ref[i] / 255.f), 1e-4f)
                                * kRefSkin[i];
                c[i] = std::clamp((int)std::lround(to_srgb(std::min(lin, 1.f)) * 255.f), 0, 255);
            }
        char hex[8];
        snprintf(hex, sizeof(hex), "#%02x%02x%02x", c[0], c[1], c[2]);
        out[pointer(path)] = hex;
    };

    const json skin = section("skin");
    move(skin, "smooth", "base.smooth");
    move(skin, "smooth_mm", "base.smooth_mm");
    move(skin, "even", "base.even");
    move(skin, "lift", "base.lift");
    const json blush = section("blush");
    move_ratio(blush, "blush.color");
    move(blush, "amount", "blush.amount");
    if (!blush.empty()) out["blush"]["nose"] = 0.5;
    const json shadow = section("shadow");
    if (!shadow.empty()) {
        move(shadow, "amount", "shadow.amount");
        for (const char* zone : {"shadow.crease.color", "shadow.outer.color", "shadow.lower.color"})
            move_ratio(shadow, zone);
        out["shadow"]["lid"]["amount"] = 0.0;
        if (v1.value("inner_light", 0.0) > 0.0) out["shadow"]["inner"]["amount"] = 0.5;
    }
    const json lips = section("lips");
    move(lips, "color", "lips.color");
    move(lips, "cover", "lips.amount");
    move(lips, "overline_mm", "lips.overline_mm");
    move(lips, "match", "lips.match");
    move(lips, "roughness", "lips.roughness");
    if (lips.value("gloss", 0.0) > 0.0) {
        out["lips"]["finish"] = "gloss";
        out["lips"]["shine"] = lips["gloss"];
    }
    const json hl = section("highlight");
    if (hl.contains("amount") && hl["amount"].is_number())
        out["highlight"]["amount"] = std::min(hl["amount"].get<double>() * 0.5, 1.0);
    move(hl, "roughness", "highlight.roughness");
    const json liner = section("liner");
    move_ratio(liner, "liner.color");
    move(liner, "amount", "liner.amount");
    move(liner, "inner_mm", "liner.inner_mm");
    move(liner, "outer_mm", "liner.thickness_mm");
    move(liner, "wing_mm", "liner.wing_mm");
    move(liner, "wing_lift_deg", "liner.wing_angle");
    move(liner, "offset_mm", "liner.offset_mm");
    const json lashes = section("lashes");
    move(lashes, "color", "lashes.color");
    move(lashes, "amount", "lashes.amount");
    const json up = lashes.value("upper", json::object()), lo = lashes.value("lower", json::object());
    move(up, "len_outer_mm", "lashes.length_mm");
    move(up, "curl_deg", "lashes.curl");
    move(up, "flare", "lashes.flare");
    move(up, "wisp", "lashes.wisp");
    move(up, "clump", "lashes.clump");
    move(lo, "len_outer_mm", "lashes.lower_mm");
    const json freckles = section("freckles");
    move_ratio(freckles, "freckles.color");
    move(freckles, "amount", "freckles.amount");
    return out;
}

Rgb linear(const std::string& hex) {
    int c[3] = {0, 0, 0};
    parse_hex(hex, c);
    return {to_lin((float)c[0] / 255.f), to_lin((float)c[1] / 255.f), to_lin((float)c[2] / 255.f)};
}

}  // namespace

void take_off(Look& L, const std::string& s) {
    if (s == "base") L.base = {0.f, 0.f, 0.f, L.base.smooth_mm, 0.f, 0.f, 0.f, 0.f};
    if (s == "contour") L.contour.amount = L.contour.bronzer = 0.f;
    if (s == "blush") L.blush.amount = 0.f;
    if (s == "highlight") L.highlight.amount = 0.f;
    if (s == "shadow") L.shadow.amount = 0.f;
    if (s == "liner") L.liner.amount = L.liner.lower = L.liner.waterline = 0.f;
    if (s == "lashes") L.lashes.amount = 0.f;
    if (s == "brows") L.brows.amount = L.brows.tint = 0.f;
    if (s == "lips") L.lips.amount = L.lips.liner = 0.f;
    if (s == "freckles") L.freckles.amount = 0.f;
}

const std::vector<SectionDesc>& schema() {
    static const std::vector<SectionDesc> s = build_schema();
    return s;
}

json schema_json() {
    json sections = json::array();
    static const char* kKinds[] = {"float", "color", "toggle", "choice"};
    for (const auto& s : schema()) {
        json params = json::array();
        for (const auto& p : s.params) {
            json j = {{"path", p.path}, {"label", p.label}, {"kind", kKinds[(int)p.kind]},
                      {"default", default_value(p)}, {"advanced", p.advanced}};
            if (p.kind == ParamKind::Float) {
                j["min"] = std::strtod(fmt(p.min).c_str(), nullptr);
                j["max"] = std::strtod(fmt(p.max).c_str(), nullptr);
                j["unit"] = p.unit;
            }
            if (p.kind == ParamKind::Choice) j["choices"] = p.choices;
            if (*p.hint) j["hint"] = p.hint;
            params.push_back(std::move(j));
        }
        json ready = json::array();
        for (const Shade& c : shades(s.id)) ready.push_back({{"name", c.name}, {"hex", c.hex}});
        sections.push_back({{"id", s.id}, {"label", s.label}, {"icon", s.icon}, {"toggle", s.toggle},
                            {"amount", s.amount}, {"params", std::move(params)}, {"shades", std::move(ready)}});
    }
    return {{"sections", std::move(sections)}};
}

bool validate(const json& doc, std::string* err) {
    if (!doc.is_object()) return set_error(err, "a look must be an object");
    for (auto it = doc.begin(); it != doc.end(); ++it) {
        const std::string& k = it.key();
        const json& v = it.value();
        if (k == "version") {
            if (v != 2) return set_error(err, "version must be 2, got " + v.dump());
        } else if (k == "name") {
            if (!v.is_string() || v.get_ref<const std::string&>().empty() || v.get_ref<const std::string&>().size() > 80)
                return set_error(err, "name must be 1 to 80 characters");
        } else if (k == "tags") {
            if (!v.is_array() || v.size() > 16 || !std::all_of(v.begin(), v.end(), [](const json& t) {
                    return t.is_string() && t.get_ref<const std::string&>().size() <= 40; }))
                return set_error(err, "tags must be a list of up to 16 short words");
        } else if (k == "modified") {
            if (!v.is_number() || v.get<double>() < 0) return set_error(err, "modified must be a Unix time");
        } else if (!validate_tree(json{{k, v}}, "", err)) {
            return false;
        }
    }
    return true;
}

bool normalize(const json& doc, json& out, std::string* err) {
    if (!doc.is_object()) return set_error(err, "a look must be an object");
    const bool v1 = doc.contains("masks");   // the per-look atlases only v1 had
    const json migrated = v1 ? migrate_v1(doc) : json();
    const json& src = v1 ? migrated : doc;
    json res = {{"version", 2}, {"name", "Untitled"}, {"tags", json::array()}};
    for (const char* k : {"name", "tags", "modified"})
        if (src.contains(k) && validate(json{{k, src[k]}}, nullptr)) res[k] = src[k];
    for (const auto& s : schema())
        for (const auto& p : s.params) {
            const auto at = pointer(p.path);
            json& slot = res[at];
            slot = default_value(p);
            if (!src.contains(at)) continue;
            const json& v = src.at(at);
            if (accepts(p, v)) slot = v;
            else if (p.kind == ParamKind::Float && v.is_number())
                slot = std::clamp(v.get<double>(), (double)p.min, (double)p.max);
        }
    out = std::move(res);
    return true;
}

Look resolve(const json& d) {
    auto f = [&](const char* path) { return d.at(pointer(path)).get<float>(); };
    auto c = [&](const char* path) { return linear(d.at(pointer(path)).get_ref<const std::string&>()); };
    auto pick = [&](const char* path) {
        const std::string& v = d.at(pointer(path)).get_ref<const std::string&>();
        const auto& all = find_param(path)->choices;
        for (size_t i = 0; i < all.size(); ++i) if (v == all[i]) return (int)i;
        return 0;
    };
    Look L;
    L.base = {f("base.coverage"), f("base.even"), f("base.smooth"), f("base.smooth_mm"),
              f("base.concealer"), f("base.brighten"), f("base.finish"), f("base.lift")};
    L.contour = {f("contour.amount"), f("contour.cheek"), f("contour.jaw"), f("contour.nose"),
                 f("contour.forehead"), f("contour.softness_mm"), f("contour.up_mm"), f("contour.angle"),
                 f("contour.bronzer"), c("contour.color"), c("contour.bronzer_color")};
    L.blush = {f("blush.amount"), f("blush.size"), f("blush.up_mm"), f("blush.out_mm"), f("blush.angle"),
               f("blush.softness"), f("blush.nose"), f("blush.opacity"),
               (BlushShape)pick("blush.shape"), c("blush.color")};
    L.highlight = {f("highlight.amount"), f("highlight.cheekbones"), f("highlight.nose"),
                   f("highlight.brow_bone"), f("highlight.cupids_bow"), f("highlight.size"),
                   f("highlight.roughness"), f("highlight.sheen"), c("highlight.color")};
    auto zone = [&](const char* id, const char* size) {
        const std::string p = std::string("shadow.") + id + ".";
        ShadowZone z;
        z.color = c((p + "color").c_str());
        z.amount = f((p + "amount").c_str());
        z.size_mm = f((p + size).c_str());
        z.finish = (Finish)pick((p + "finish").c_str());
        return z;
    };
    L.shadow = {f("shadow.amount"), f("shadow.blend_mm"), f("shadow.opacity"), f("shadow.sparkle"), f("shadow.lower.puff"),
                {zone("lid", "height_mm"), zone("crease", "height_mm"), zone("outer", "reach_mm"),
                 zone("lower", "height_mm"), zone("inner", "size_mm")}};
    L.liner = {f("liner.amount"), f("liner.inner_mm"), f("liner.thickness_mm"), f("liner.wing_mm"),
               f("liner.wing_angle"), f("liner.softness"), f("liner.offset_mm"),
               f("liner.lower"), f("liner.lower_mm"), f("liner.waterline"), f("liner.inner_point_mm"),
               c("liner.color"), c("liner.waterline_color")};
    L.lashes = {f("lashes.amount"), f("lashes.length_mm"), f("lashes.inner"), f("lashes.density"),
                f("lashes.curl"), f("lashes.flare"), f("lashes.wisp"), f("lashes.clump"),
                f("lashes.thickness_mm"), f("lashes.lower"), f("lashes.lower_mm"), c("lashes.color")};
    L.brows = {f("brows.amount"), f("brows.tint"), f("brows.reach_mm"), c("brows.color")};
    L.lips = {f("lips.amount"), f("lips.liner"), f("lips.liner_mm"), f("lips.ombre"), f("lips.blur"),
              f("lips.overline_mm"), f("lips.shine"), f("lips.roughness"), f("lips.match"), f("lips.smooth"),
              (Finish)pick("lips.finish"), c("lips.color"), c("lips.liner_color"), c("lips.ombre_color")};
    L.freckles = {f("freckles.amount"), f("freckles.density"), f("freckles.size_mm"), f("freckles.spread"),
                  (int)f("freckles.pattern"), c("freckles.color")};
    for (const auto& s : schema())
        if (!d.at(pointer(s.toggle)).get<bool>()) take_off(L, s.id);
    return L;
}

void keep_only(Look& L, const std::string& section) {
    for (const auto& s : schema())
        if (section != s.id) take_off(L, s.id);
}

std::vector<std::string> swatches(const json& d) {
    std::vector<std::string> out;
    auto worn = [&](const char* section, const char* amount) {
        return d.at(pointer(section)).at("on").get<bool>() && d.at(pointer(amount)).get<float>() >= 0.05f;
    };
    auto add = [&](const char* amount, const char* color) {
        const std::string section(amount, std::string(amount).find('.'));
        if (out.size() >= 4 || !worn(section.c_str(), amount)) return;
        const std::string hex = d.at(pointer(color)).get<std::string>();
        if (std::find(out.begin(), out.end(), hex) == out.end()) out.push_back(hex);
    };
    add("lips.amount", "lips.color");
    add("blush.amount", "blush.color");
    if (worn("shadow", "shadow.amount")) {
        add("shadow.lid.amount", "shadow.lid.color");
        add("shadow.outer.amount", "shadow.outer.color");
    }
    add("liner.amount", "liner.color");
    add("highlight.amount", "highlight.color");
    add("contour.amount", "contour.color");
    return out;
}

}  // namespace makeup

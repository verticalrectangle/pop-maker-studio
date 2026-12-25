#include "document.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace studio {

static json::json_pointer pointer(const char* path) {
    std::string p = "/";
    for (const char* c = path; *c; ++c) p += *c == '.' ? '/' : *c;
    return json::json_pointer(p);
}

const makeup::SectionDesc* find_section(const std::string& id) {
    for (const auto& s : makeup::schema()) if (id == s.id) return &s;
    return nullptr;
}
const makeup::ParamDesc* find_param(const std::string& path) {
    for (const auto& s : makeup::schema())
        for (const auto& p : s.params) if (path == p.path) return &p;
    return nullptr;
}

const json& at(const json& doc, const char* path) { return doc.at(pointer(path)); }
json set(const char* path, json value) {
    json out = json::object();
    out[pointer(path)] = std::move(value);
    return out;
}

json default_value(const makeup::ParamDesc& p) {
    using K = makeup::ParamKind;
    if (p.kind == K::Color) return p.def_color;
    if (p.kind == K::Toggle) return p.def > 0.5f;
    if (p.kind == K::Choice) return p.choices[(size_t)p.def];
    char buf[32];                  // 0.2, not 0.20000000298
    std::snprintf(buf, sizeof buf, "%.6g", p.def);
    return std::strtod(buf, nullptr);
}

bool section_on(const json& doc, const makeup::SectionDesc& s) { return at(doc, s.toggle).get<bool>(); }

bool section_worn(const json& doc, const makeup::SectionDesc& s) {
    if (!section_on(doc, s)) return false;
    if (at(doc, s.amount).get<float>() > 0.f) return true;
    // Shares of the main amount default above zero; products of their own at zero.
    return std::any_of(s.params.begin(), s.params.end(), [&](const makeup::ParamDesc& p) {
        return p.kind == makeup::ParamKind::Float && !p.advanced && p.def == 0.f && p.min == 0.f &&
               !std::strcmp(p.unit, "%") && at(doc, p.path).get<float>() > 0.f;
    });
}

SectionCopy copy_section(const json& doc, const std::string& section) {
    if (!find_section(section) || !doc.contains(section)) return {};
    return {section, doc.value("name", ""), doc[section]};
}
json paste_patch(const SectionCopy& c) {
    return c.values.is_object() && find_section(c.section) ? json{{c.section, c.values}} : json::object();
}
json reset_patch(const std::string& section) {
    json out = json::object();
    if (const auto* s = find_section(section))
        for (const auto& p : s->params) out[pointer(p.path)] = default_value(p);
    return out;
}

bool parse_color(const std::string& hex, float rgb[3]) {
    unsigned v = 0;
    if (hex.size() != 7 || hex[0] != '#' || hex.find_first_not_of("0123456789abcdefABCDEF", 1) != std::string::npos ||
        std::sscanf(hex.c_str() + 1, "%x", &v) != 1)
        return false;
    for (int i = 0; i < 3; ++i) rgb[i] = (float)((v >> (16 - 8 * i)) & 0xFF) / 255.f;
    return true;
}
std::string color_text(const float rgb[3]) {
    int c[3];
    for (int i = 0; i < 3; ++i) c[i] = (int)std::lround(std::clamp(rgb[i], 0.f, 1.f) * 255.f);
    char buf[8];
    std::snprintf(buf, sizeof buf, "#%02x%02x%02x", c[0] & 0xFF, c[1] & 0xFF, c[2] & 0xFF);
    return buf;
}

std::vector<std::string> worn_colors(const json& doc) {
    std::vector<std::pair<float, const makeup::SectionDesc*>> order;
    for (const auto& s : makeup::schema())
        if (section_worn(doc, s)) order.push_back({at(doc, s.amount).get<float>(), &s});
    std::stable_sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::vector<std::string> out;
    for (const auto& [amount, s] : order)
        for (const auto& p : s->params) {
            if (p.kind != makeup::ParamKind::Color || p.advanced) continue;
            const std::string hex = at(doc, p.path).get<std::string>();
            if (std::find(out.begin(), out.end(), hex) == out.end()) out.push_back(hex);
        }
    return out;
}

void pixel_to_document(const float pixel[3], const float skin[3], float out[3]) {
    auto lin = [](float c) { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); };
    auto srgb = [](float c) { return c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.f / 2.4f) - 0.055f; };
    static constexpr float kReference[3] = {0xde / 255.f, 0xb7 / 255.f, 0xae / 255.f};   // docs/MAKEUP.md
    for (int i = 0; i < 3; ++i)
        out[i] = std::clamp(srgb(std::min(lin(pixel[i]) * lin(kReference[i]) / std::max(lin(skin[i]), 0.01f), 1.f)), 0.f, 1.f);
}

std::string file_name(const std::string& look_name, const char* extension) {
    std::string out;
    for (char c : look_name) out += (unsigned char)c < 32 || std::strchr("/\\:*?\"<>|", c) ? '-' : c;
    while (!out.empty() && (out.front() == '.' || out.front() == ' ')) out.erase(out.begin());
    return (out.empty() ? "Look" : out) + extension;
}

}  // namespace studio

#include "text_styles.h"
#include "kit/kit.h"
#include "../engine_seams.h"
#include "../text_anim.h"
#include "../text_renderer.h"
#include <algorithm>
#include <cmath>
#include <initializer_list>

namespace {

void set(float* to, std::initializer_list<float> v) { std::copy(v.begin(), v.end(), to); }

struct Look {                               // short names for the table below
    Clip& c;
    Look& font(const char* id, float size) { c.sub_font = id; c.font_size = size; return *this; }
    Look& col(float r, float g, float b) { set(c.sub_color, {r, g, b, 1.f}); c.sub_color_override = true; return *this; }
    Look& to(float r, float g, float b, int mode = 1) { set(c.grad_col2, {r, g, b, 1.f}); c.grad_mode = mode; return *this; }
    Look& upper() { c.text_case = 1; return *this; }
    Look& lower() { c.text_case = 2; return *this; }
    Look& track(float v) { c.tracking = v; return *this; }
    Look& flat() { c.ts.shadow_enabled = false; return *this; }
    Look& shadow(float x, float y, float r, float g, float b, float a) {
        c.ts.shadow_enabled = true; c.ts.shadow_ox = x; c.ts.shadow_oy = y; set(c.ts.shadow_col, {r, g, b, a}); return *this;
    }
    Look& outline(float w, float r, float g, float b) { c.ts.stroke_enabled = true; c.ts.stroke_w = w; set(c.ts.stroke_col, {r, g, b, 1.f}); return *this; }
    Look& glow(float w, float r, float g, float b, float a) { c.ts.glow_enabled = true; c.ts.glow_r = w; set(c.ts.glow_col, {r, g, b, a}); return *this; }
    Look& box(float r, float g, float b, float a, float px, float py, float corner) {
        c.ts.bg_enabled = true; set(c.ts.bg_col, {r, g, b, a}); c.ts.bg_pad_x = px; c.ts.bg_pad_y = py; c.ts.bg_corner = corner; return *this;
    }
    Look& move(AnimStyle st, int unit = 0, float each = 0.06f) { c.clip_style = st; c.anim_unit = unit; c.anim_stagger = each; return *this; }
};
constexpr int kWord = 1, kLetter = 2;

const TextPreset kPresets[] = {
    {"Plain", "Titles", "Your text", [](Clip& c) { Look{c}.font("", 0.055f); }},
    {"Headline", "Titles", "Headline", [](Clip& c) { Look{c}.font("anton", 0.09f).upper().flat().move(AnimStyle::Slide, kWord); }},
    {"Poster", "Titles", "Big News", [](Clip& c) { Look{c}.font("archivoblack", 0.075f).col(1.f, 0.86f, 0.2f).upper().shadow(7, 7, 0.07f, 0.07f, 0.1f, 1.f).move(AnimStyle::Scale); }},
    {"Clean", "Titles", "Morning light", [](Clip& c) { Look{c}.font("poppins", 0.05f).flat().move(AnimStyle::Fade); }},
    {"Wide", "Titles", "Cinema", [](Clip& c) { Look{c}.font("sora", 0.042f).upper().track(0.32f).flat().move(AnimStyle::Fade, kLetter, 0.05f); }},
    {"Tall", "Titles", "Coming soon", [](Clip& c) { Look{c}.font("bebasneue", 0.1f).track(0.04f).flat().move(AnimStyle::Fade); }},

    {"Serif", "Elegant", "Chapter one", [](Clip& c) { Look{c}.font("playfairdisplay", 0.06f).col(1.f, 0.97f, 0.9f).flat().move(AnimStyle::Fade); }},
    {"Gold", "Elegant", "Golden hour", [](Clip& c) { Look{c}.font("cinzel", 0.052f).col(1.f, 0.93f, 0.66f).to(0.78f, 0.52f, 0.17f).shadow(0, 3, 0.f, 0.f, 0.f, 0.5f).move(AnimStyle::Fade); }},
    {"Signature", "Elegant", "With love", [](Clip& c) { Look{c}.font("greatvibes", 0.082f).flat().move(AnimStyle::Fade); }},
    {"Editorial", "Elegant", "The issue", [](Clip& c) { Look{c}.font("instrumentserif", 0.075f).track(-0.02f).flat().move(AnimStyle::Fade, kWord, 0.12f); }},

    {"Caption", "Captions", "say it out loud", [](Clip& c) { Look{c}.font("poppins", 0.042f).flat().box(0.04f, 0.04f, 0.05f, 0.78f, 26, 14, 14); }},
    {"Label", "Captions", "New in", [](Clip& c) { Look{c}.font("poppins", 0.042f).col(0.08f, 0.07f, 0.1f).flat().box(1.f, 1.f, 1.f, 1.f, 24, 10, 0); }},
    {"Pop caption", "Captions", "wait for it", [](Clip& c) { Look{c}.font("archivoblack", 0.05f).upper().outline(7, 0.f, 0.f, 0.f).flat().move(AnimStyle::Scale, kWord, 0.09f); }},
    {"Marker", "Captions", "so true", [](Clip& c) { Look{c}.font("permanentmarker", 0.06f).col(1.f, 0.93f, 0.25f).outline(5, 0.f, 0.f, 0.f).flat().move(AnimStyle::Bounce); }},

    {"Neon", "Bold", "Open late", [](Clip& c) { Look{c}.font("righteous", 0.066f).col(1.f, 0.86f, 0.97f).flat().glow(22, 1.f, 0.16f, 0.7f, 0.85f).move(AnimStyle::Fade); }},
    {"Sunset", "Bold", "Summer", [](Clip& c) { Look{c}.font("bungee", 0.062f).col(1.f, 0.82f, 0.3f).to(0.96f, 0.22f, 0.5f).flat().move(AnimStyle::Bounce, kLetter, 0.05f); }},
    {"Rainbow", "Bold", "Party", [](Clip& c) { Look{c}.font("rubikmonoone", 0.062f).to(1.f, 1.f, 1.f, 3).outline(6, 1.f, 1.f, 1.f).flat().move(AnimStyle::WaveText, kLetter); }},
    {"Bubble", "Bold", "Yummy", [](Clip& c) { Look{c}.font("lobster", 0.08f).col(1.f, 0.45f, 0.62f).outline(9, 1.f, 1.f, 1.f).shadow(0, 8, 0.35f, 0.05f, 0.2f, 0.5f).move(AnimStyle::Bounce); }},

    {"Typewriter", "Retro", "Dear diary", [](Clip& c) { Look{c}.font("spacemono", 0.045f).col(0.95f, 0.93f, 0.88f).flat().move(AnimStyle::Typewriter); }},
    {"Arcade", "Retro", "Level up", [](Clip& c) { Look{c}.font("pressstart2p", 0.036f).col(0.42f, 1.f, 0.62f).shadow(6, 6, 0.05f, 0.3f, 0.2f, 1.f).move(AnimStyle::Typewriter); }},
    {"Terminal", "Retro", "> hello", [](Clip& c) { Look{c}.font("vt323", 0.07f).col(0.45f, 1.f, 0.55f).flat().glow(10, 0.2f, 1.f, 0.4f, 0.5f).move(AnimStyle::Typewriter); }},
    {"Glitch", "Retro", "No signal", [](Clip& c) { Look{c}.font("majormono", 0.052f).shadow(5, 0, 1.f, 0.1f, 0.35f, 0.9f).glow(4, 0.1f, 0.9f, 1.f, 0.6f).move(AnimStyle::Glitch); }},
};

const NamedFont kFonts[] = {
    {"", "Inter Black", "Clean"}, {"montserrat", "Montserrat", "Clean"}, {"poppins", "Poppins", "Clean"}, {"sora", "Sora", "Clean"},
    {"spacegrotesk", "Space Grotesk", "Clean"}, {"syne", "Syne", "Clean"},
    {"anton", "Anton", "Bold"}, {"archivoblack", "Archivo Black", "Bold"}, {"bebasneue", "Bebas Neue", "Bold"}, {"bungee", "Bungee", "Bold"},
    {"righteous", "Righteous", "Bold"}, {"rubikmonoone", "Rubik Mono One", "Bold"},
    {"playfairdisplay", "Playfair Display", "Serif"}, {"dmserifdisplay", "DM Serif Display", "Serif"}, {"instrumentserif", "Instrument Serif", "Serif"},
    {"fraunces", "Fraunces", "Serif"}, {"cormorant", "Cormorant", "Serif"}, {"ebgaramond", "EB Garamond", "Serif"}, {"cinzel", "Cinzel", "Serif"},
    {"caveat", "Caveat", "Handwritten"}, {"permanentmarker", "Permanent Marker", "Handwritten"}, {"homemadeapple", "Homemade Apple", "Handwritten"},
    {"dancingscript", "Dancing Script", "Handwritten"}, {"greatvibes", "Great Vibes", "Handwritten"}, {"allura", "Allura", "Handwritten"},
    {"sacramento", "Sacramento", "Handwritten"}, {"pacifico", "Pacifico", "Handwritten"}, {"lobster", "Lobster", "Handwritten"},
    {"spacemono", "Space Mono", "Retro"}, {"majormono", "Major Mono", "Retro"}, {"vt323", "VT323", "Retro"}, {"pressstart2p", "Press Start 2P", "Retro"},
    {"silkscreen", "Silkscreen", "Retro"}, {"monoton", "Monoton", "Retro"}, {"scratchl", "Scratched", "Retro"},
};

const NamedMotion kMotions[] = {
    {AnimStyle::None, "None"}, {AnimStyle::Fade, "Fade"}, {AnimStyle::Scale, "Zoom in"}, {AnimStyle::Slide, "Slide across"},
    {AnimStyle::Bounce, "Bounce"}, {AnimStyle::Typewriter, "Typewriter"}, {AnimStyle::Stack, "Stack"}, {AnimStyle::Glitch, "Glitch"},
    {AnimStyle::WaveText, "Wave"}, {AnimStyle::Jitter, "Shake"}, {AnimStyle::Explode, "Fly together"}, {AnimStyle::Gravity, "Drop in"},
    {AnimStyle::ScratchFilm, "Film scratches"}, {AnimStyle::ScratchRaw, "Scratched letters"}, {AnimStyle::Block, "On a box"},
};

}  // namespace

std::span<const TextPreset> text_presets() { return kPresets; }
std::span<const NamedFont> text_fonts() { return kFonts; }
std::span<const NamedMotion> text_motions() { return kMotions; }

Clip text_preset_clip(int index, float start) {
    const TextPreset& p = kPresets[std::clamp(index, 0, (int)std::size(kPresets) - 1)];
    Clip c;
    c.clip_type = ClipType::Text;
    c.text = "Your text";
    c.sub_pos = 1;                          // canvas centre
    c.start = start;
    c.end = start + 4.f;
    p.apply(c);
    return c;
}

void text_look_copy(Clip& to, const Clip& from) {
    to.sub_font = from.sub_font;         to.font_size = from.font_size;     to.text_case = from.text_case;   to.tracking = from.tracking;
    to.sub_color_override = from.sub_color_override;
    std::copy(std::begin(from.sub_color), std::end(from.sub_color), to.sub_color);
    std::copy(std::begin(from.grad_col2), std::end(from.grad_col2), to.grad_col2);
    to.grad_mode = from.grad_mode;       to.ts = from.ts;
    to.sub_anchor_h = from.sub_anchor_h; to.sub_pos = from.sub_pos;         to.sub_pos_x = from.sub_pos_x;   to.sub_pos_y = from.sub_pos_y;
    to.sub_wrap_w = from.sub_wrap_w;     to.rotation = from.rotation;       to.opacity = from.opacity;
    to.clip_style = from.clip_style;     to.anim_unit = from.anim_unit;     to.anim_stagger = from.anim_stagger; to.ease = from.ease;
    to.karaoke = from.karaoke;           to.karaoke_mode = from.karaoke_mode;
    std::copy(std::begin(from.karaoke_highlight_color), std::end(from.karaoke_highlight_color), to.karaoke_highlight_color);
    to.fade_in = from.fade_in;           to.fade_out = from.fade_out;
}

void draw_text_preset(ImDrawList* dl, ImVec2 min, ImVec2 max, const TextPreset& p, float t) {
    Clip c;
    p.apply(c);
    c.start = 0.f;
    c.end = 2.6f;
    // At rest the motion is over; the picture shows the look.
    const bool moving = t >= 0.f && c.clip_style != AnimStyle::None;
    const float at = moving ? std::fmod(t, 2.6f) : 1.3f;
    if (!moving && c.clip_style != AnimStyle::ScratchFilm && c.clip_style != AnimStyle::ScratchRaw) c.clip_style = AnimStyle::None;

    std::string words = p.sample;
    if (c.text_case) for (char& ch : words) ch = (char)(c.text_case == 1 ? std::toupper((unsigned char)ch) : std::tolower((unsigned char)ch));
    ImFont* font = typo_font_get(c.sub_font.c_str());
    // As large as the card allows, so every style reads at the same weight.
    const float w = max.x - min.x, h = max.y - min.y, room = w - 28.f;
    const float unit = font->CalcTextSizeA(100.f, FLT_MAX, 0.f, words.c_str()).x + 100.f * c.tracking * (float)words.size();
    const float size = std::min(h * 0.46f, room / std::max(1.f, unit) * 100.f);

    BlockAnim a;
    if (c.anim_unit == 0) a = compute_block_anim(c.clip_style, at, c.end, 0.25f, 0.25f, w, c.ease);
    TextRenderCtx r{};
    r.dl = dl; r.font = font; r.fsz = size * a.scale; r.line_h = size * a.scale * 1.25f;
    r.anim_alpha = a.alpha; r.anim_dx = a.dx; r.anim_dy = 0.f;
    r.clip = &c; r.eff_style = c.clip_style; r.anchor_h = 1;
    r.block_cx = (min.x + max.x) * 0.5f;
    r.ty = (min.y + max.y) * 0.5f - r.line_h * 0.5f + a.dy;
    r.t = at; r.rotation = 0.f;
    r.canvas_w = w; r.canvas_x0 = min.x; r.px = size / (std::max(c.font_size, 0.02f) * 1920.f);
    dl->PushClipRect(min, max, true);
    render_text_block(r, {words});
    dl->PopClipRect();
}

Clip make_lyric_brick(AppState&, float start) {
    Clip c;
    c.clip_type = ClipType::Lyrics;
    c.text = "Lyric";
    c.start = start;
    c.end = start + 2.f;
    c.sub_pos = 1;
    return c;
}

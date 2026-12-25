// The bodies of clips: pictures, sound and words first, colour second.
#include "internal.h"
#include "filmstrip.h"
#include "bg_presets.h"
#include "body_fx.h"
#include "face_cache.h"
#include "proxy.h"
#include "recorder.h"
#include "typography_script.h"
#include "video_recorder.h"
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <unordered_map>

namespace fs = std::filesystem;

namespace tl {

namespace {

// What is known about a media file, looked up a few times a second at most.
struct Media {
    double checked = -10.0;
    bool missing = false;
    bool image = false, still = false;  // an animated image is not a still
    std::string picture;                // stills: the converted copy
    ProxyJobStatus job;
};

const Media& media(const std::string& path) {
    static std::unordered_map<std::string, Media> known;
    auto [it, fresh] = known.try_emplace(path);
    Media& m = it->second;
    if (fresh) {
        m.image = is_image_path(path);
        m.still = m.image && !is_animated_image(path);
        if (m.still) m.picture = proxy_still_path(path);
    }
    const double now = ImGui::GetTime(), wait = m.job.state == ProxyJobStatus::State::Ready ? 2.0 : 0.25;
    if (now - m.checked > wait) {
        m.checked = now;
        std::error_code ec;
        m.missing = !fs::is_regular_file(path, ec);
        // Clips added by the agent or an old project never went through import.
        if (!m.missing) proxy_start(path);
        m.job = proxy_job_status(path);
    }
    return m;
}

struct Look {
    bool sel, hov;
    float r;                            // corner radius
    ImDrawFlags top;                    // corners of the part above attached effects
};

void images(View& v, const Clip& c, const std::string& path, const Box& b, float y0, float y1, const Look& k) {
    kit::Thumb t = kit::thumb(media(path).picture, 256);
    if (t.state == kit::ThumbState::Missing) t = kit::thumb(path, 256);
    if (t.state != kit::ThumbState::Ready || t.h <= 0.f) return;
    const float cw = 1.f - c.crop_l - c.crop_r, ch = std::max(0.05f, 1.f - c.crop_t - c.crop_b);
    const float w = std::max(12.f, (y1 - y0) * t.w / t.h * cw / ch);
    auto u = [&](float f) { f = c.crop_l + f * cw; return c.flip_h ? 1.f - f : f; };
    auto w_at = [&](float f) { f = c.crop_t + f * ch; return c.flip_v ? 1.f - f : f; };
    for (float x = b.cx0 + std::floor((b.x0 - b.cx0) / w) * w; x < b.x1; x += w) {
        const float a = std::max(x, b.x0), e = std::min(x + w, b.x1);
        if (e <= a) continue;
        ImDrawFlags corners = 0;
        if (a <= b.cx0 + 0.5f)       corners |= k.top & ImDrawFlags_RoundCornersLeft;
        if (e >= b.cx1 - 1.5f)       corners |= k.top & ImDrawFlags_RoundCornersRight;
        const ImVec2 uv0{u((a - x) / w), w_at(0.f)}, uv1{u((e - x) / w), w_at(1.f)};
        // Soft edges reach under the neighbours, or a seam would show.
        const float x0 = corners && a > b.cx0 + 0.5f ? a - 1.f : a, x1 = corners && e < b.cx1 - 1.5f ? e + 1.f : e;
        if (corners) v.dl->AddImageRounded(t.tex, {x0, y0}, {x1, y1}, uv0, uv1, IM_COL32_WHITE, k.r, corners);
        else         v.dl->AddImage(t.tex, {a, y0}, {e, y1}, uv0, uv1);
    }
}

void frames(View& v, const Clip& c, const std::string& path, const Box& b, float y0, float y1, const Look& k) {
    Film f{.path = &path, .clip_x0 = b.cx0, .clip_x1 = b.cx1 - kit::px(), .x0 = b.x0, .x1 = b.x1, .y0 = y0, .y1 = y1,
           .zoom = v.s.tl_zoom, .speed = c.speed, .in_point = c.in_point};
    if (c.clip_loop) f.loop_secs = c.src_duration;
    f.crop_l = c.crop_l; f.crop_t = c.crop_t; f.crop_r = c.crop_r; f.crop_b = c.crop_b;
    f.flip_h = c.flip_h; f.flip_v = c.flip_v;
    f.rounding = k.r; f.corners = k.top;
    film_draw(v.dl, f);
}

// One line that stays in view while its clip is partly scrolled away.
float label(const View& v, const Box& b, float y0, float y1, std::string_view s, ImU32 col, kit::Icon icon = 0,
            kit::Text style = kit::Text::Caption, float right = 0.f) {
    float x = std::max(b.cx0, v.x0) + dim::inset;
    const float end = std::min(b.cx1, v.x1) - 6.f - right;
    if (end - x < 10.f) return x;
    if (icon && end - x > 30.f) { kit::draw_icon(v.dl, icon, {x + 6.f, (y0 + y1) * 0.5f}, 13.f, kit::fade(col, 0.85f)); x += 17.f; }
    kit::draw_text(v.dl, style, {x, y0}, {end, y1}, col, s);
    return std::min(end, x + kit::text_width(style, s));
}

void words(View& v, const Clip& c, const Box& b, float y0, float y1) {
    using kit::Text;
    // Timed words sit where they are sung, once there is room for each.
    if (c.words.size() > 1) {
        bool fits = true;
        for (size_t i = 0; fits && i < c.words.size(); ++i) {
            const float next = i + 1 < c.words.size() ? c.words[i + 1].start : c.end;
            fits = kit::text_width(Text::Label, c.words[i].text) + 6.f <= (next - c.words[i].start) * v.s.tl_zoom;
        }
        if (fits) {
            for (auto& w : c.words) {
                const float x = std::max(v.x(w.start), b.cx0 + dim::inset);
                if (x > v.x1 || v.x(w.end) < v.x0) continue;
                if (x > b.cx0 + dim::inset + 2.f) v.dl->AddRectFilled({x - 5.f, y0 + 6.f}, {x - 4.f, y1 - 6.f}, kit::fade(kit::color::text, 0.18f));
                kit::draw_text(v.dl, Text::Label, {x, y0}, {b.cx1 - 2.f, y1}, kit::color::text, w.text);
            }
            return;
        }
    }
    std::string one = c.text;
    std::replace(one.begin(), one.end(), '\n', ' ');
    if (one.empty()) { label(v, b, y0, y1, "Empty text", kit::fade(kit::color::text, 0.5f), 0, Text::Label); return; }
    const float room = std::min(b.cx1, v.x1) - std::max(b.cx0, v.x0) - 12.f;
    const bool fits = kit::text_width(Text::Label, one) <= room;
    if (!fits && kit::text_width(Text::Micro, one) <= room) { label(v, b, y0, y1, one, kit::color::text, 0, Text::Micro); return; }
    if (!fits && room < 72.f) {
        // Dots would take the place of the few letters that fit.
        const float x = std::max(b.cx0, v.x0) + 4.f;
        v.dl->PushClipRect({x, y0}, {std::min(b.cx1, v.x1) - 2.f, y1}, true);
        kit::draw_text(v.dl, Text::Micro, {x, y0}, {x + 400.f, y1}, kit::color::text, one.substr(0, 24));
        v.dl->PopClipRect();
        return;
    }
    if (fits || y1 - y0 < 44.f) {
        label(v, b, y0, y1, one, kit::color::text, 0, Text::Label);
        return;
    }
    // Tall enough for two lines: break at the last space that fits.
    const kit::TextStyle st = kit::text_style(Text::Label);
    const char *s = one.data(), *e = s + one.size(), *cut = st.font->CalcWordWrapPosition(st.size, s, e, room);
    const float mid = (y0 + y1) * 0.5f;
    label(v, b, mid - 18.f, mid, {s, (size_t)(cut - s)}, kit::color::text, 0, Text::Label);
    while (cut < e && *cut == ' ') ++cut;
    label(v, b, mid, mid + 18.f, {cut, (size_t)(e - cut)}, kit::color::text, 0, Text::Label);
}

void take_end(View& v, const Clip& c, const Box& b, float y0, float y1) {
    const float len = take_length(c);
    if (len <= 0.05f || len >= c.end - c.start - 0.05f) return;
    const float x = b.cx0 + len * v.s.tl_zoom;
    if (x <= b.x0 || x >= b.x1) return;
    v.dl->AddRectFilled({x, y0}, {b.x1, y1}, kit::fade(kit::color::floor, 0.55f), 5.f, ImDrawFlags_RoundCornersRight);
    v.dl->AddLine({x, y0}, {x, y1}, kit::color::text_2);
}

void content(View& v, int ti, int ci, const Box& b, const Hit& hit) {
    using namespace kit;
    Track& track = v.s.tracks[(size_t)ti];
    Clip& c = track.clips[(size_t)ci];
    const float y0 = b.y0, y1 = b.fx, h = y1 - y0;
    Look k{selected(v.s, ti, ci), hit.on(ti, ci), std::min(5.f, (b.cx1 - b.cx0) / 3.f),
           b.fx < b.y1 ? ImDrawFlags_RoundCornersTop : ImDrawFlags_RoundCornersAll};
    const ImU32 tint = clip_tint(c);
    const float seen = std::min(b.cx1, v.x1) - std::max(b.cx0, v.x0);
    const ImU32 tone = mix(tint, color::floor, k.sel ? 0.42f : k.hov ? 0.48f : 0.56f);
    auto body = [&](ImU32 col) { v.dl->AddRectFilled({b.x0, y0}, {b.x1, y1}, col, k.r, k.top); };
    // Too narrow to show anything: a project seen as a whole is mostly these.
    if (seen < 8.f && b.cx1 - b.cx0 < 8.f) { body(tone); return; }
    const ClipName name = seen < 20.f ? ClipName{} : clip_name(c);
    const bool silent = track.muted || c.muted;
    const float mute_w = c.muted ? 18.f : 0.f;
    auto title_over = [&](std::string_view s, Icon icon = 0) {      // readable on any picture
        std::string line(s);
        if (std::fabs(c.speed - 1.f) > 0.005f) {
            char sp[16];
            snprintf(sp, sizeof sp, "  %.3g\xc3\x97", c.speed);
            line += sp;
        }
        const float x = std::max(b.cx0, v.x0) + dim::inset - 1.f, room = std::min(b.cx1, v.x1) - 4.f - mute_w - x;
        if (room < 22.f) return;
        const float w = std::min(room, text_width(Text::Micro, line) + 11.f + (icon ? 15.f : 0.f));
        v.dl->AddRectFilled({x, y0 + 4.f}, {x + w, y0 + 21.f}, hex(0x000000, 0.58f), radius::s);
        if (icon) draw_icon(v.dl, icon, {x + 11.f, y0 + 12.5f}, 12.f, color::text);
        draw_text(v.dl, Text::Micro, {x + (icon ? 20.f : 6.f), y0 + 4.f}, {x + w - 4.f, y0 + 21.f}, color::text, line);
    };

    switch (c.clip_type) {
        case ClipType::Video: {
            body(tone);
            if (c.text.empty()) { label(v, b, y0, y1, name.text, color::text, name.icon); break; }
            const Media& m = media(c.text);
            if (m.missing) {
                body(mix(color::clip_background, color::floor, 0.6f));
                hatch(v.dl, {b.x0, y0}, {b.x1, y1}, fade(color::warn, 0.10f), 9.f);
                title_over(name.text + ": file not found", ico::warning);
                break;
            }
            const bool still = m.still;
            if (still) images(v, c, c.text, b, y0, y1, k);
            else       frames(v, c, c.text, b, y0, y1, k);
            if (h >= 78.f && !still && wave_audible(c.text)) {
                const float top = y1 - h * 0.38f;
                gradient(v.dl, {b.x0, top}, {b.x1, y1}, hex(0x000000, 0.25f), hex(0x000000, 0.6f), false, k.r, k.top & ImDrawFlags_RoundCornersBottom);
                wave_draw(v, c, c.text, b, top + 2.f, y1 - 2.f, fade(color::text, 0.75f), silent);
            }
            title_over(name.text, still ? name.icon : 0);
            const bool making = m.job.state == ProxyJobStatus::State::Generating;
            if (making || m.job.state == ProxyJobStatus::State::Queued) {
                const float x = std::max(b.cx0, v.x0) + 4.f, w = std::min(b.cx1, v.x1) - 4.f - x;
                if (w > 8.f) progress(v.dl, {x, y1 - 6.f}, w, making ? m.job.progress : -1.f, color::text, 3.f);
            }
            break;
        }
        case ClipType::VideoRecord: {
            const bool live = vrecorder_is_target(ti, ci), take = !live && !c.text.empty() && c.rec_take_sel >= 0;
            body(live ? mix(color::record, color::floor, 0.35f) : tone);
            if (take) {
                if (c.rec_photo) images(v, c, c.text, b, y0, y1, k);
                else             frames(v, c, c.text, b, y0, y1, k);
                take_end(v, c, b, y0, y1);
                title_over(name.text, name.icon);
                float p = 0.f;
                if (c.face_filter != 0 && face_cache_status(c.text, &p) == FaceCacheStatus::Building) {
                    char s[40];
                    snprintf(s, sizeof s, "Preparing face filter, %d%%", (int)(p * 100.f));
                    label(v, b, y1 - 18.f, y1 - 1.f, s, color::text_2);
                }
            } else if (live) {
                char s[32];
                snprintf(s, sizeof s, "Recording %d", vrecorder_take_count());
                label(v, b, y0, y1, s, color::text, ico::video_camera);
            } else label(v, b, y0, y1, name.text, color::text, name.icon);
            break;
        }
        case ClipType::Audio:
        case ClipType::Record: {
            const bool rec = c.clip_type == ClipType::Record, live = rec && recorder_is_target(ti, ci);
            const std::string* path = !rec ? &c.text
                : c.rec_take_sel >= 0 && c.rec_take_sel < (int)c.rec_takes.size() ? &c.rec_takes[(size_t)c.rec_take_sel] : nullptr;
            body(live ? mix(color::record, color::floor, 0.35f) : mix(tint, color::floor, k.sel ? 0.52f : k.hov ? 0.58f : 0.66f));
            // The name has its own line when there is room, else it floats on the wave.
            const float top = h >= 40.f ? y0 + 17.f : y0 + 3.f, bottom = y1 - (c.ktracks.empty() ? 3.f : dim::key_strip);
            const ImU32 wave = mix(tint, hex(0xFFFFFF), 0.42f);
            if (live) wave_live(v, b, top, bottom, fade(color::text, 0.7f));
            else if (path) {
                wave_draw(v, c, *path, b, top, bottom, wave, silent);
                fade_draw(v, c, b, top, bottom);
                for (float beat : c.beats) {
                    const float x = b.cx0 + (beat - c.in_point) / c.speed * v.s.tl_zoom;
                    if (x < b.x0 || x > b.x1 - 1.f || c.beat_bpm <= 0.f || 60.f / c.beat_bpm / c.speed * v.s.tl_zoom < 9.f) continue;
                    v.dl->AddRectFilled({snap(x), bottom - 4.f}, {snap(x) + 1.f, bottom + 1.f}, fade(color::text, 0.55f));
                }
                if (rec) take_end(v, c, b, y0, y1);
            }
            std::string s = name.text;
            if (live) { char n[32]; snprintf(n, sizeof n, "Recording take %d", recorder_take_count() + 1); s = n; }
            const float ly1 = h >= 40.f || !path ? (path || live ? y0 + 18.f : y1) : y1;
            if (path && h < 40.f) {
                const float x = std::max(b.cx0, v.x0) + 6.f, w = std::min(text_width(Text::Caption, s) + 26.f, std::min(b.cx1, v.x1) - x - 3.f);
                if (w > 20.f) v.dl->AddRectFilled({x, y0 + 4.f}, {x + w, y1 - 4.f}, fade(mix(tint, color::floor, 0.8f), 0.8f), 4.f);
            }
            label(v, b, y0 + 1.f, ly1, s, color::text, name.icon, Text::Caption, mute_w);
            break;
        }
        case ClipType::Background: {
            // Its own colours are its picture.
            auto col = [](const float* c3) { return ImGui::ColorConvertFloat4ToU32({c3[0], c3[1], c3[2], 1.f}); };
            const float mid = (b.cx0 + b.cx1) * 0.5f, m = std::clamp(mid, b.x0, b.x1);
            body(tone);
            auto part = [&](float x0, float x1, float ca, float cb, ImU32 a, ImU32 e, ImDrawFlags f) {
                if (x1 <= x0) return;
                gradient(v.dl, {x0, y0}, {x1, y1}, mix(a, e, (x0 - ca) / (cb - ca)), mix(a, e, (x1 - ca) / (cb - ca)), true, k.r, k.top & f);
            };
            part(b.x0, std::min(m + 1.f, b.x1), b.cx0, mid, col(c.bg_c1), col(c.bg_c2), ImDrawFlags_RoundCornersLeft);
            part(m, b.x1, mid, b.cx1, col(c.bg_c2), col(c.bg_c3), ImDrawFlags_RoundCornersRight);
            body(fade(color::floor, k.sel ? 0.35f : 0.50f));
            label(v, b, y0, y1, name.text, color::text, name.icon);
            break;
        }
        case ClipType::Text: case ClipType::Lyrics: case ClipType::Subtitle:
            body(tone);
            words(v, c, b, y0, y1);
            break;
        default:
            body(tone);
            label(v, b, y0, y1, name.text, color::text, name.icon);
    }
    if (c.clip_type == ClipType::Video || c.clip_type == ClipType::VideoRecord || c.clip_type == ClipType::Text)
        if (c.fade_in > 0.f || c.fade_out > 0.f) fade_draw(v, c, b, y0, y1);

    if (c.muted && b.cx1 - b.cx0 > 24.f)
        draw_icon(v.dl, ico::speaker_slash, {std::min(b.cx1, v.x1) - 12.f, y0 + 10.f}, 14.f, color::danger, true);
    if (c.group_id != 0) {
        // Clips of one group share a colour.
        const uint32_t g = (uint32_t)c.group_id * 2654435761u;
        const float x = std::max(b.cx0, v.x0) + k.r;
        v.dl->AddRectFilled({x, y0}, {std::min(x + 16.f, b.x1), y0 + 3.f},
                            IM_COL32(120 + (g & 0x7F), 120 + ((g >> 7) & 0x7F), 120 + ((g >> 14) & 0x7F), 235), 1.5f);
    }
}

// Shared by every kind: locked and hidden tracks, selection, trim handles.
void state_marks(View& v, int ti, int ci, const Box& b, const Hit& hit) {
    using namespace kit;
    const Track& track = v.s.tracks[(size_t)ti];
    Clip& c = v.s.tracks[(size_t)ti].clips[(size_t)ci];
    const float r = std::min(5.f, (b.cx1 - b.cx0) / 3.f);
    const bool sel = selected(v.s, ti, ci);
    const ImVec2 a{b.x0, b.y0}, e{b.x1, b.y1};
    const bool leaving = dragging(Drag::Move) && g_drag.moved && g_drag.ti == ti && g_drag.row != ti;
    if (!track.visible)     v.dl->AddRectFilled(a, e, fade(color::floor, 0.66f), r);
    else if (track.locked)  v.dl->AddRectFilled(a, e, fade(color::floor, 0.30f), r);
    else if (leaving && sel) v.dl->AddRectFilled(a, e, fade(color::floor, 0.60f), r);
    if (track.locked) hatch(v.dl, a, e, hex(0xFFFFFF, 0.07f), 8.f);

    if (sel) {
        v.dl->AddRect({a.x + 2.f, a.y + 2.f}, {e.x - 2.f, e.y - 2.f}, fade(color::floor, 0.55f), std::max(0.f, r - 2.f));
        v.dl->AddRect(a, e, color::accent, r, 0, 2.f);
    } else if (hit.on(ti, ci)) {
        v.dl->AddRect(a, e, hex(0xFFFFFF, 0.30f), r);
    }

    const bool attached = c.fx_coupled && is_fx(c);
    if (track.locked || attached || b.cx1 - b.cx0 < 12.f) return;
    auto handle = [&](bool start) {
        const bool held = g_drag.ti == ti && g_drag.ci == ci && dragging(start ? Drag::TrimStart : Drag::TrimEnd);
        const bool hot = held || hit.is(start ? Hit::ClipStart : Hit::ClipEnd, ti, ci);
        if (!hot && (!sel || b.cx1 - b.cx0 < 28.f)) return;
        const float x = start ? b.cx0 : b.cx1 - px();
        if (x < v.x0 - 1.f || x > v.x1 + 1.f) return;
        const float w = hot ? 8.f : 6.f, x0 = start ? x : x - w, mid = (b.y0 + b.y1) * 0.5f, m = x0 + w * 0.5f;
        v.dl->AddRectFilled({x0, b.y0}, {x0 + w, b.y1}, hot ? color::accent_hover : color::accent, r,
                            start ? ImDrawFlags_RoundCornersLeft : ImDrawFlags_RoundCornersRight);
        const float g = std::min(6.f, (b.y1 - b.y0) * 0.2f);
        v.dl->AddRectFilled({m - 0.75f, mid - g}, {m + 0.75f, mid + g}, color::on_accent, 1.f);
    };
    handle(true);
    handle(false);

    // A clip that was just added lights up where it landed.
    constexpr float glow = 0.5f;
    if (c.glow_start < 0.0) c.glow_start = ImGui::GetTime();
    if (c.glow_start > 0.0) {
        const float left = 1.f - (float)(ImGui::GetTime() - c.glow_start) / glow;
        if (left <= 0.f) c.glow_start = 0.0;
        else {
            v.dl->AddRectFilled(a, e, fade(color::accent, 0.30f * left * left), r);
            v.dl->AddRect({a.x - 1.f, a.y - 1.f}, {e.x + 1.f, e.y + 1.f}, fade(color::accent, 0.9f * left), r, 0, 2.f);
        }
    }
}

void report(View& v, int ti, int ci, const Box& b) {
    TLGeomClip g{};
    const Clip& c = v.s.tracks[(size_t)ti].clips[(size_t)ci];
    g.track = ti; g.clip = ci;
    g.x0 = std::max(b.cx0, v.x0); g.x1 = std::min(b.cx1, v.x1);
    g.y0 = b.y0; g.y1 = b.y1;
    g.has_fx = lane_count(v, ti, ci) > 0;
    g.expanded = c.fx_expanded;
    g.disc_cx = g.x0 + 15.f;
    g.disc_cy = is_fx(c) ? (b.y0 + b.y1) * 0.5f : (b.fx + b.y1) * 0.5f;
    g_tl_geom.clips.push_back(g);
}

}  // namespace

ImU32 clip_tint(const Clip& c) {
    switch (c.clip_type) {
        case ClipType::Video:       return !c.text.empty() && media(c.text).image ? kit::color::clip_image : kit::color::clip_video;
        case ClipType::Bus:         return kit::color::clip_audio;
        case ClipType::Script:      return kit::color::clip_lyrics;
        case ClipType::Record:
        case ClipType::VideoRecord: return kit::color::clip_record;
        case ClipType::Effect: case ClipType::MultiFX: case ClipType::BodyFX: case ClipType::AudioMultiFX:
            return fx_brick_is_audio_kind(c) ? kit::color::clip_audio : kit::color::clip_effect;
        default:                    return clip_type_color(c.clip_type);
    }
}

ClipName clip_name(const Clip& c) {
    using namespace kit;
    auto stem = [](const std::string& p) { return fs::path(p).stem().string(); };
    switch (c.clip_type) {
        case ClipType::Video:
            if (media(c.text).image) return {stem(c.text), ico::image};
            return {c.text.empty() ? "Video" : stem(c.text), ico::film_strip};
        case ClipType::Audio:      return {stem(c.text), ico::music_note};
        case ClipType::Bus:        return {"Audio bus", ico::tree_structure};
        case ClipType::Background: {
            const BgPreset* p = bg_preset_by_id(c.text.c_str());
            return {p ? p->label : "Backdrop", ico::gradient};
        }
        case ClipType::Shape:      return {c.text.empty() ? "Drawing" : c.text, ico::shapes};
        case ClipType::Script: {
            if (std::string style = typography_preset_name(c.script_path); !style.empty()) return {style, ico::microphone_stage};
            return {c.script_path.empty() ? "Script" : stem(c.script_path), ico::code};
        }
        case ClipType::Record: {
            if (c.rec_take_sel >= 0 && c.rec_take_sel < (int)c.rec_takes.size())
                return {"Take " + std::to_string(c.rec_take_sel + 1), ico::microphone};
            return {c.rec_takes.empty() ? "Ready to record" : "No take selected", ico::microphone};
        }
        case ClipType::VideoRecord: {
            const Icon icon = c.rec_photo ? ico::camera : ico::video_camera;
            if (c.rec_take_sel >= 0 && c.rec_take_sel < (int)c.rec_takes.size())
                return {(c.rec_photo ? "Photo " : "Take ") + std::to_string(c.rec_take_sel + 1), icon};
            return {c.rec_photo ? "Photo" : "Camera", icon};
        }
        case ClipType::Text: case ClipType::Lyrics: case ClipType::Subtitle: {
            std::string s = c.text.empty() ? "Text" : c.text;
            std::replace(s.begin(), s.end(), '\n', ' ');
            return {s, ico::text_t};
        }
        default: return {fx_title(c), c.clip_type == ClipType::BodyFX ? ico::person_arms_spread : ico::sparkle};
    }
}

void clips_draw(View& v, int ti, const Hit& hit) {
    const auto& clips = v.s.tracks[(size_t)ti].clips;
    Box b;
    // Loose effects lie on top of the clips they were dropped on.
    for (int pass = 0; pass < 2; ++pass)
        for (int ci = 0; ci < (int)clips.size(); ++ci) {
            const Clip& c = clips[(size_t)ci];
            const Row& r = v.rows[(size_t)ti];
            if (is_fx(c) != (pass == 1) || (r.attached && r.host[(size_t)ci] >= 0) || !clip_box(v, ti, ci, b)) continue;
            if (pass) fx_clip_draw(v, ti, ci, b, hit);
            else {
                content(v, ti, ci, b, hit);
                if (b.fx < b.y1) fx_bar_draw(v, ti, ci, b, hit);
            }
            if (!c.ktracks.empty()) key_strip_draw(v, ti, ci, b, hit);
            state_marks(v, ti, ci, b, hit);
            report(v, ti, ci, b);
        }
}

}  // namespace tl

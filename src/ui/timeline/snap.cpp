// What times stick to, and the line that shows it.
#include "internal.h"
#include "recorder.h"
#include "video.h"
#include <algorithm>
#include <cmath>
#include <unordered_map>

namespace tl {

static SnapPoint s_guide{0.f, SnapTo::None};

void snap_guide_set(const SnapPoint* p) { s_guide = p ? *p : SnapPoint{0.f, SnapTo::None}; }

float to_frame(const View& v, float t) {
    return ImGui::GetIO().KeyCtrl || v.fps <= 0.f ? t : std::round(t * v.fps) / v.fps;
}

float take_length(const Clip& c) {
    if (c.rec_take_sel < 0 || c.rec_take_sel >= (int)c.rec_takes.size()) return 0.f;
    static std::unordered_map<std::string, float> known;    // a take never changes once written
    const std::string& path = c.rec_takes[(size_t)c.rec_take_sel];
    auto [it, fresh] = known.try_emplace(path, 0.f);
    if (fresh) it->second = c.clip_type == ClipType::VideoRecord ? video_probe_duration(path) : recorder_wav_duration(path);
    return it->second;
}

std::vector<SnapPoint>& snap_points(const View& v, unsigned with, int skip_ti, int skip_ci) {
    static std::vector<SnapPoint> pts;
    pts.clear();
    // Earlier points win a tie, so the playhead and the start come first.
    if (with & WithPlayhead) pts.push_back({v.s.playhead, SnapTo::Playhead});
    pts.push_back({0.f, SnapTo::Start});
    for (int ti = 0; ti < v.tracks(); ++ti) {
        const auto& clips = v.s.tracks[(size_t)ti].clips;
        for (int ci = 0; ci < (int)clips.size(); ++ci) {
            const Clip& c = clips[(size_t)ci];
            if (ti != skip_ti || ci != skip_ci) {
                pts.push_back({c.start, SnapTo::ClipStart, ti, ci});
                pts.push_back({c.end, SnapTo::ClipEnd, ti, ci});
            }
            if ((with & WithTakes) && (c.clip_type == ClipType::Record || c.clip_type == ClipType::VideoRecord))
                if (float len = take_length(c); len > 0.05f) pts.push_back({c.start + len, SnapTo::TakeEnd, ti, ci});
        }
    }
    if (with & WithMarkers)
        for (int i = 0; i < (int)v.s.markers.size(); ++i) pts.push_back({v.s.markers[(size_t)i].time, SnapTo::Marker, i});
    if (with & WithBeats)
        for (float b : v.s.beats) pts.push_back({b, SnapTo::Beat});
    if (with & WithEnd) pts.push_back({v.dur, SnapTo::End});
    return pts;
}

float snap_time(const View& v, float t, const std::vector<SnapPoint>& pts) {
    snap_guide_set(nullptr);
    if (!timeline_snapping() || ImGui::GetIO().KeyCtrl) return t;
    float best = dim::snap / v.s.tl_zoom;
    const SnapPoint* hit = nullptr;
    for (const SnapPoint& p : pts)
        if (float d = std::fabs(p.t - t); d < best) { best = d; hit = &p; }
    if (!hit) return t;
    snap_guide_set(hit);
    return hit->t;
}

void snap_guide_draw(const View& v) {
    if (s_guide.to == SnapTo::None) return;
    const float x = kit::snap(v.x(s_guide.t));
    if (x < v.x0 || x > v.x1) return;
    v.dl->AddRectFilled({x, v.o.y + dim::loop_strip}, {x + std::max(1.f, kit::px()), v.y1}, kit::color::accent);

    std::string name;
    switch (s_guide.to) {
        case SnapTo::Playhead: name = "Playhead"; break;
        case SnapTo::Start:    name = "Start"; break;
        case SnapTo::End:      name = "End of project"; break;
        case SnapTo::Beat:     name = "Beat"; break;
        case SnapTo::TakeEnd:  name = "End of take"; break;
        case SnapTo::Marker:
            name = s_guide.ti < (int)v.s.markers.size() && !v.s.markers[(size_t)s_guide.ti].label.empty()
                       ? v.s.markers[(size_t)s_guide.ti].label : "Marker";
            break;
        default:
            if (!valid_clip(v.s, s_guide.ti, s_guide.ci)) return;
            name = clip_name(v.s.tracks[(size_t)s_guide.ti].clips[(size_t)s_guide.ci]).text;
            if (name.size() > 28) {
                size_t cut = 26;
                while (cut > 0 && ((unsigned char)name[cut] & 0xC0) == 0x80) --cut;
                name = name.substr(0, cut) + "\xe2\x80\xa6";
            }
            name = (s_guide.to == SnapTo::ClipStart ? "Start of " : "End of ") + name;
    }
    const float w = kit::text_width(kit::Text::Micro, name) + 12.f;
    pill(v.dl, {std::clamp(x + 0.5f, v.x0 + w * 0.5f + 2.f, v.x1 - w * 0.5f - 2.f), v.y0 + 3.f}, name,
         kit::color::accent, kit::color::on_accent, 0.5f);
}

}  // namespace tl

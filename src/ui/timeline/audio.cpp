// Waveforms and fades inside clips.
#include "internal.h"
#include "recorder.h"
#include "waveform.h"
#include <algorithm>
#include <cmath>

namespace tl {

namespace {

struct Column { float lo = 0.f, hi = 0.f, rms = 0.f; };

// Minimum, maximum and RMS of the source between two times.
Column column(const WaveformData& w, double t0, double t1) {
    int level = 0;
    while (level + 1 < WaveformData::LEVELS && (t1 - t0) * w.level_rate(level) > 6.0) ++level;
    const double rate = w.level_rate(level), a = t0 * rate, b = t1 * rate;
    const uint32_t n = w.count[level].load(std::memory_order_acquire);
    Column c;
    if (b <= 0.0 || a >= (double)n) return c;
    if (b - a < 1.0) {
        // Closer than the data: a straight line between neighbours.
        const double m = std::max((a + b) * 0.5 - 0.5, 0.0);
        const uint32_t i = std::min((uint32_t)m, n - 1), j = std::min(i + 1, n - 1);
        const float k = (float)(m - (double)i);
        const WavePeak &p = w.at(level, i), &q = w.at(level, j);
        c.lo  = std::lerp(wave_expand(p.lo), wave_expand(q.lo), k);
        c.hi  = std::lerp(wave_expand(p.hi), wave_expand(q.hi), k);
        c.rms = std::lerp(wave_expand(p.rms), wave_expand(q.rms), k);
        return c;
    }
    const uint32_t i0 = (uint32_t)std::max(a, 0.0), i1 = std::min((uint32_t)std::ceil(b), n);
    int8_t lo = 0, hi = 0;
    float sum = 0.f;
    for (uint32_t i = i0; i < i1; ++i) {
        const WavePeak& p = w.at(level, i);
        lo = std::min(lo, p.lo);
        hi = std::max(hi, p.hi);
        const float r = wave_expand(p.rms);
        sum += r * r;
    }
    c.lo = wave_expand(lo);
    c.hi = wave_expand(hi);
    c.rms = i1 > i0 ? std::sqrt(sum / (float)(i1 - i0)) : 0.f;
    return c;
}

}  // namespace

void wave_draw(const View& v, const Clip& c, const std::string& path, const Box& b, float y0, float y1, ImU32 col, bool muted) {
    if (path.empty() || y1 - y0 < 4.f) return;
    const WaveformData& w = *waveform_get(path);
    const float mid = (y0 + y1) * 0.5f, half = (y1 - y0) * 0.5f, px = kit::px();
    const ImU32 body = muted ? kit::fade(kit::color::text, 0.28f) : col;
    const ImU32 tips = kit::fade(body, muted ? 0.6f : 0.5f);
    // Quiet recordings are lifted to fill the clip; volume and fades then show
    // relative to that.
    const float lift = 1.f / std::clamp(w.peak.load(std::memory_order_relaxed), 0.1f, 1.f);
    const bool keyed = [&] { auto k = c.ktracks.find("volume"); return k != c.ktracks.end() && !k->second.keys.empty(); }();
    const double per_px = c.speed / v.s.tl_zoom;
    const float x0 = kit::snap(b.x0), x1 = b.x1;
    const int n = (int)((x1 - x0) / px);
    if (n <= 0) return;

    const ImVec2 uv = ImGui::GetFontTexUvWhitePixel();
    v.dl->PrimReserve(n * 12, n * 8);
    int used = 0;
    float gain = c.volume, next_gain = c.volume;
    for (int i = 0; i < n; ++i) {
        const float x = x0 + (float)i * px, at = (x - b.cx0) / v.s.tl_zoom;       // seconds into the clip
        if (keyed && i % 8 == 0) {
            gain = i ? next_gain : c.eval_prop("volume", c.start + at);
            next_gain = c.eval_prop("volume", c.start + at + 8.f * px / v.s.tl_zoom);
        }
        float g = (keyed ? std::lerp(gain, next_gain, (float)(i % 8) / 8.f) : gain) * lift;
        if (c.fade_in > 0.f && at < c.fade_in) g *= std::max(at, 0.f) / c.fade_in;
        if (const float left = c.end - c.start - at; c.fade_out > 0.f && left < c.fade_out) g *= std::max(left, 0.f) / c.fade_out;
        const double t = c.in_point + (double)(x - b.cx0) * per_px;
        if (t < 0.0) continue;
        const Column q = column(w, t, t + px * per_px);
        const float thin = px * 0.5f;
        const float top = std::min(q.hi * g, 1.f) * half, bottom = std::min(-q.lo * g, 1.f) * half, r = std::min(q.rms * g, 1.f) * half;
        v.dl->PrimRectUV({x, mid - std::max(top, thin)}, {x + px, mid + std::max(bottom, thin)}, uv, uv, tips);
        v.dl->PrimRectUV({x, mid - std::max(r, thin)}, {x + px, mid + std::max(r, thin)}, uv, uv, body);
        ++used;
    }
    v.dl->PrimUnreserve((n - used) * 12, (n - used) * 8);
}

bool wave_audible(const std::string& path) {
    const WaveformData& w = *waveform_get(path);
    return w.peak.load(std::memory_order_relaxed) > 0.003f;
}

void wave_live(const View& v, const Box& b, float y0, float y1, ImU32 col) {
    static std::vector<float> peaks;
    const int n = (int)std::clamp(b.cx1 - b.cx0, 16.f, 4096.f);
    peaks.resize((size_t)n);
    if (!recorder_live_peaks(n, peaks.data())) return;
    const float mid = (y0 + y1) * 0.5f, half = (y1 - y0) * 0.5f, w = (b.cx1 - b.cx0) / (float)n;
    for (int i = std::max(0, (int)((b.x0 - b.cx0) / w)); i < n && b.cx0 + (float)i * w < b.x1; ++i) {
        if (peaks[(size_t)i] <= 0.f) continue;              // not recorded yet
        const float a = std::max(peaks[(size_t)i] * half, 0.5f), x = b.cx0 + (float)i * w;
        v.dl->AddRectFilled({x, mid - a}, {x + std::max(w, kit::px()), mid + a}, col);
    }
}

void fade_draw(const View& v, const Clip& c, const Box& b, float y0, float y1) {
    const ImU32 shade = kit::fade(kit::color::floor, 0.45f), line = kit::fade(kit::color::text, 0.55f);
    if (c.fade_in > 0.f) {
        const float x = std::min(b.cx0 + c.fade_in * v.s.tl_zoom, b.cx1);
        v.dl->AddTriangleFilled({b.cx0, y0}, {x, y0}, {b.cx0, y1}, shade);
        v.dl->AddLine({b.cx0, y1}, {x, y0}, line);
    }
    if (c.fade_out > 0.f) {
        const float x = std::max(b.cx1 - c.fade_out * v.s.tl_zoom, b.cx0);
        v.dl->AddTriangleFilled({x, y0}, {b.cx1, y0}, {b.cx1, y1}, shade);
        v.dl->AddLine({x, y0}, {b.cx1, y1}, line);
    }
}

}  // namespace tl
